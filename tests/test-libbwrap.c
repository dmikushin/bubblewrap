/* Tests for the libbwrap embedding API
 * Copyright (C) 2016 Alexander Larsson
 * SPDX-License-Identifier: LGPL-2.0-or-later
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

/* These tests cover what the embedding API promises and the command line
 * tool cannot show: that building a sandbox never terminates or disturbs
 * the calling process, and that bwrap_spawn() hands back a sandbox running
 * in the background. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bwrap.h"

static int failures = 0;
static int checks = 0;
static char tmpdir[] = "/var/tmp/bwrap-libtest.XXXXXX";
static char atexit_marker[sizeof (tmpdir) + 32];
static char parent_only[sizeof (tmpdir) + 32];
static char fd_listing[sizeof (tmpdir) + 32];

static void
check (bool        condition,
       const char *what)
{
  checks++;
  printf ("%s - %s\n", condition ? "ok" : "not ok", what);
  if (!condition)
    failures++;
}

/* Runs in the supervisor process too if that process is careless enough to
 * return into the C runtime instead of calling _exit(). */
static void
mark_atexit (void)
{
  int fd = open (atexit_marker, O_CREAT | O_WRONLY, 0600);

  if (fd >= 0)
    close (fd);
}

static double
now (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static void
remove_tree (const char *path)
{
  DIR *dir = opendir (path);
  struct dirent *entry;

  if (dir == NULL)
    {
      unlink (path);
      return;
    }

  while ((entry = readdir (dir)) != NULL)
    {
      char child[4096];

      if (strcmp (entry->d_name, ".") == 0 || strcmp (entry->d_name, "..") == 0)
        continue;

      if ((size_t) snprintf (child, sizeof (child), "%s/%s", path, entry->d_name) >=
          sizeof (child))
        continue;

      remove_tree (child);
    }

  closedir (dir);
  rmdir (path);
}

static bwrap_options *
minimal_sandbox (char **error)
{
  /* The host directories a program needs, read-only, on an otherwise
   * empty root. Binding the whole host root would pull in whatever is
   * mounted under it, and a submount that changes while it is being
   * remounted read-only makes the sandbox fail to start. */
  static const char *const host_directories[] = {
    "/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc"
  };
  bwrap_options *opts = bwrap_options_new ();
  size_t i;

  if (opts == NULL)
    return NULL;

  for (i = 0; i < sizeof (host_directories) / sizeof (host_directories[0]); i++)
    if (bwrap_options_ro_bind (opts, host_directories[i], host_directories[i],
                               1, error) != 0)
      {
        bwrap_options_free (opts);
        return NULL;
      }

  if (bwrap_options_dir (opts, "/var/tmp", error) != 0 ||
      bwrap_options_tmpfs (opts, "/tmp", error) != 0 ||
      bwrap_options_proc (opts, "/proc", error) != 0 ||
      bwrap_options_dev (opts, "/dev", error) != 0)
    {
      bwrap_options_free (opts);
      return NULL;
    }

  return opts;
}

static void
test_parse_errors_are_returned (void)
{
  const char *argv[] = { "--no-such-option" };
  bwrap_options *opts = bwrap_options_new ();
  char *error = NULL;

  check (bwrap_options_parse_argv (opts, 1, argv, &error) == -1,
         "an unknown option is reported as an error");
  check (error != NULL && strstr (error, "--no-such-option") != NULL,
         "the error names the offending option");
  free (error);
  bwrap_options_free (opts);

  opts = bwrap_options_new ();
  error = NULL;
  {
    const char *bad_size[] = { "--size", "1024", "--ro-bind", "/", "/", "true" };
    const char *bad_perms[] = { "--perms", "0700", "--ro-bind", "/", "/", "true" };

    check (bwrap_options_parse_argv (opts, 6, bad_size, &error) == -1,
           "--size in front of an option that has no size is reported");
    free (error);
    error = NULL;
    bwrap_options_free (opts);
    opts = bwrap_options_new ();

    check (bwrap_options_parse_argv (opts, 6, bad_perms, &error) == -1,
           "--perms in front of an option that creates no file is reported");
  }
  free (error);
  bwrap_options_free (opts);
}

static void
test_parsing_leaves_the_caller_alone (void)
{
  const char *argv[] = { "--clearenv", "--setenv", "A", "B", "true" };
  bwrap_options *opts = bwrap_options_new ();
  char *error = NULL;

  setenv ("BWRAP_LIBTEST_MARKER", "keep", 1);

  check (bwrap_options_parse_argv (opts, 5, argv, &error) == 0,
         "a valid command line is accepted");
  check (getenv ("BWRAP_LIBTEST_MARKER") != NULL &&
         strcmp (getenv ("BWRAP_LIBTEST_MARKER"), "keep") == 0,
         "--clearenv does not touch the environment of the caller");
  check (getenv ("A") == NULL,
         "--setenv does not touch the environment of the caller");
  check (bwrap_options_has_command (opts),
         "the command to run is recorded");

  free (error);
  bwrap_options_free (opts);
}

static void
test_spawn_does_not_wait (void)
{
  const char *command[] = { "/bin/sh", "-c", "sleep 1; exit 3" };
  bwrap_options *opts;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  double started, elapsed;

  opts = minimal_sandbox (&error);
  if (opts == NULL)
    {
      printf ("not ok - could not build the sandbox: %s\n", error ? error : "?");
      failures++;
      free (error);
      return;
    }

  if (bwrap_options_set_command (opts, 3, command, &error) != 0)
    {
      printf ("not ok - could not set the command: %s\n", error ? error : "?");
      failures++;
      free (error);
      bwrap_options_free (opts);
      return;
    }

  started = now ();
  check (bwrap_spawn (opts, &pid, &error) == 0, "the sandbox is spawned");
  elapsed = now () - started;
  check (elapsed < 0.5,
         "bwrap_spawn() returns while the sandbox is still running");

  check (bwrap_wait (pid, &status) == 0, "the sandbox can be waited for");
  check (status == 3, "the exit status of the sandbox is reported");

  free (error);
  bwrap_options_free (opts);
}

static void
test_sandbox_is_isolated_from_the_caller (void)
{
  const char *command[] = {
    "/bin/sh", "-c",
    "readlink /proc/self/fd/* > /var/tmp/fds.txt 2>/dev/null; exit 0"
  };
  bwrap_options *opts;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  int leaked = 0;
  int parent_fd;
  FILE *listing;
  char line[4096];
  char resolved[4096];

  parent_fd = open (parent_only, O_CREAT | O_RDWR, 0600);
  check (parent_fd >= 0, "the caller holds a file descriptor of its own");
  if (parent_fd < 0)
    return;

  opts = minimal_sandbox (&error);
  if (opts == NULL ||
      bwrap_options_bind (opts, tmpdir, "/var/tmp", 0, &error) != 0 ||
      bwrap_options_set_command (opts, 3, command, &error) != 0 ||
      bwrap_spawn (opts, &pid, &error) != 0 ||
      bwrap_wait (pid, &status) != 0)
    {
      printf ("not ok - could not run the sandbox: %s\n", error ? error : "?");
      failures++;
      free (error);
      bwrap_options_free (opts);
      close (parent_fd);
      return;
    }

  check (status == 0, "the sandbox ran");

  if (realpath (parent_only, resolved) == NULL)
    strcpy (resolved, parent_only);

  listing = fopen (fd_listing, "r");
  check (listing != NULL, "the sandbox could write to the shared directory");
  if (listing != NULL)
    {
      while (fgets (line, sizeof (line), listing) != NULL)
        {
          line[strcspn (line, "\n")] = 0;
          if (strcmp (line, resolved) == 0)
            leaked = 1;
        }
      fclose (listing);
    }

  check (!leaked,
         "a file descriptor of the caller does not leak into the sandbox");
  check (access (atexit_marker, F_OK) != 0,
         "the supervisor never runs the atexit handlers of the caller");

  close (parent_fd);
  free (error);
  bwrap_options_free (opts);
}


/* Runs a sandbox with the given unshare flags and reports whether it ended
 * up in the network namespace of the caller. Asking for one namespace must
 * never silently ask for the others. */
static bool
sandbox_shares_our_netns (unsigned flags)
{
  const char *command[] = {
    "/bin/sh", "-c",
    "readlink /proc/self/ns/net > /var/tmp/netns.txt 2>/dev/null; exit 0"
  };
  char netns_file[sizeof (tmpdir) + 32];
  char ours[64] = { 0 };
  char theirs[64] = { 0 };
  bwrap_options *opts;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  FILE *f;
  bool same = false;

  snprintf (netns_file, sizeof (netns_file), "%s/netns.txt", tmpdir);

  opts = minimal_sandbox (&error);
  if (opts == NULL ||
      bwrap_options_unshare (opts, flags, &error) != 0 ||
      bwrap_options_bind (opts, tmpdir, "/var/tmp", 0, &error) != 0 ||
      bwrap_options_set_command (opts, 3, command, &error) != 0 ||
      bwrap_spawn (opts, &pid, &error) != 0 ||
      bwrap_wait (pid, &status) != 0)
    {
      printf ("not ok - could not run the sandbox: %s\n", error ? error : "?");
      failures++;
      free (error);
      bwrap_options_free (opts);
      return false;
    }

  if (readlink ("/proc/self/ns/net", ours, sizeof (ours) - 1) < 0)
    ours[0] = 0;

  f = fopen (netns_file, "r");
  if (f != NULL)
    {
      if (fgets (theirs, sizeof (theirs), f) != NULL)
        theirs[strcspn (theirs, "\n")] = 0;
      fclose (f);
    }

  same = ours[0] != 0 && strcmp (ours, theirs) == 0;

  free (error);
  bwrap_options_free (opts);
  return same;
}

static void
test_unshare_flags_are_individual (void)
{
  check (sandbox_shares_our_netns (BWRAP_UNSHARE_PID),
         "asking for a pid namespace keeps the network namespace");
  check (sandbox_shares_our_netns (BWRAP_UNSHARE_IPC),
         "asking for an ipc namespace keeps the network namespace");
  check (!sandbox_shares_our_netns (BWRAP_UNSHARE_NET),
         "asking for a network namespace creates one");
  check (!sandbox_shares_our_netns (BWRAP_UNSHARE_ALL),
         "--unshare-all creates a network namespace");
  check (sandbox_shares_our_netns (BWRAP_UNSHARE_ALL | BWRAP_SHARE_NET),
         "--unshare-all with --share-net keeps the network namespace");
}

static void
test_option_classes (void)
{
  check (bwrap_config_option_class ("bind") == BWRAP_OPTION_CLASS_LAYOUT, "bind is layout");
  check (bwrap_config_option_class ("ro-bind-try") == BWRAP_OPTION_CLASS_LAYOUT, "ro-bind-try is layout");
  check (bwrap_config_option_class ("perms") == BWRAP_OPTION_CLASS_LAYOUT, "the perms modifier is layout");
  check (bwrap_config_option_class ("setenv") == BWRAP_OPTION_CLASS_LAYOUT, "setenv is layout");
  check (bwrap_config_option_class ("uid") == BWRAP_OPTION_CLASS_PRIVILEGED, "uid is privileged");
  check (bwrap_config_option_class ("cap-add") == BWRAP_OPTION_CLASS_PRIVILEGED, "cap-add is privileged");
  check (bwrap_config_option_class ("seccomp") == BWRAP_OPTION_CLASS_PRIVILEGED, "seccomp is privileged");
  check (bwrap_config_option_class ("unshare-pid") == BWRAP_OPTION_CLASS_PRIVILEGED, "unshare-pid is privileged");
  check (bwrap_config_option_class ("dev-bind") == BWRAP_OPTION_CLASS_ENVIRONMENT, "dev-bind is environment");
  check (bwrap_config_option_class ("dev-bind-try") == BWRAP_OPTION_CLASS_ENVIRONMENT, "dev-bind-try is environment");
  check (bwrap_config_option_class ("chdir") == BWRAP_OPTION_CLASS_ENVIRONMENT, "chdir is environment");
  check (bwrap_config_option_class ("share-net") == BWRAP_OPTION_CLASS_ENVIRONMENT, "share-net is environment");
  check (bwrap_config_option_class ("unshare-net") == BWRAP_OPTION_CLASS_ENVIRONMENT, "unshare-net is environment");
  check (bwrap_config_option_class ("hostname") == BWRAP_OPTION_CLASS_ENVIRONMENT, "hostname is environment");
  check (bwrap_config_option_class ("mqueue") == BWRAP_OPTION_CLASS_ENVIRONMENT, "mqueue is environment");
  check (bwrap_config_option_class ("unshare-user-try") == BWRAP_OPTION_CLASS_PRIVILEGED, "namespace flags are privileged");
  check (bwrap_config_option_class ("bind-data") == BWRAP_OPTION_CLASS_PRIVILEGED, "descriptor options are privileged");
  check (bwrap_config_option_class ("exec-fd") == BWRAP_OPTION_CLASS_PRIVILEGED, "exec-fd is privileged");
  check (bwrap_config_option_class ("args") == BWRAP_OPTION_CLASS_CONTROL, "args is a control");
  check (bwrap_config_option_class ("from") == BWRAP_OPTION_CLASS_UNKNOWN, "a source selector is not an option");
  check (bwrap_config_option_class ("--bind") == BWRAP_OPTION_CLASS_UNKNOWN, "names carry no dashes");
  check (bwrap_config_option_class ("no-such-option") == BWRAP_OPTION_CLASS_UNKNOWN, "unknown names are unknown");
  check (bwrap_config_option_class (NULL) == BWRAP_OPTION_CLASS_UNKNOWN, "NULL is unknown");
}

static void
test_argument_roles (void)
{
  check (bwrap_config_option_arg_role ("bind", 0) == BWRAP_ARG_ROLE_HOST_PATH,
         "bind's source is a host path");
  check (bwrap_config_option_arg_role ("bind", 1) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "bind's destination is a sandbox path");
  check (bwrap_config_option_arg_role ("symlink", 0) == BWRAP_ARG_ROLE_LINK_TARGET,
         "symlink's target is a link target");
  check (bwrap_config_option_arg_role ("symlink", 1) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "symlink's destination is a sandbox path");
  check (bwrap_config_option_arg_role ("setenv", 0) == BWRAP_ARG_ROLE_NAME,
         "setenv's variable name is a name");
  check (bwrap_config_option_arg_role ("setenv", 1) == BWRAP_ARG_ROLE_VALUE,
         "setenv's value is a value");
  check (bwrap_config_option_arg_role ("tmpfs", 0) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "tmpfs's mount point is a sandbox path");
  check (bwrap_config_option_arg_role ("file", 0) == BWRAP_ARG_ROLE_FD,
         "file's descriptor is a descriptor");
  check (bwrap_config_option_arg_role ("file", 1) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "file's destination is a sandbox path");
  check (bwrap_config_option_arg_role ("chmod", 0) == BWRAP_ARG_ROLE_MODE,
         "chmod's mode is a mode");
  check (bwrap_config_option_arg_role ("chmod", 1) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "chmod's path is a sandbox path");
  check (bwrap_config_option_arg_role ("dev-bind", 0) == BWRAP_ARG_ROLE_HOST_PATH,
         "dev-bind's source is a host path");
  check (bwrap_config_option_arg_role ("dev-bind", 1) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "dev-bind's destination is a sandbox path");
  check (bwrap_config_option_arg_role ("chdir", 0) == BWRAP_ARG_ROLE_SANDBOX_PATH,
         "chdir's directory is a sandbox path");
  check (bwrap_config_option_arg_role ("hostname", 0) == BWRAP_ARG_ROLE_VALUE,
         "hostname is a value");
  check (bwrap_config_option_arg_role ("uid", 0) == BWRAP_ARG_ROLE_NUMBER,
         "uid is a number");
  check (bwrap_config_option_arg_role ("cap-add", 0) == BWRAP_ARG_ROLE_NAME,
         "cap-add's capability is a name");
  check (bwrap_config_option_arg_role ("perms", 0) == BWRAP_ARG_ROLE_MODE,
         "perms is a mode");
  check (bwrap_config_option_arg_role ("size", 0) == BWRAP_ARG_ROLE_SIZE,
         "size is a size");
  check (bwrap_config_option_arg_role ("check", 0) == BWRAP_ARG_ROLE_HOST_PATH,
         "check's file is a host path");
  check (bwrap_config_option_arg_role ("writable", 0) == BWRAP_ARG_ROLE_HOST_PATH,
         "writable's directory is a host path");
  check (bwrap_config_option_arg_role ("bind", 2) == BWRAP_ARG_ROLE_NONE,
         "an index past the arity has no role");
  check (bwrap_config_option_arg_role ("bind", -1) == BWRAP_ARG_ROLE_NONE,
         "a negative index has no role");
  check (bwrap_config_option_arg_role ("help", 0) == BWRAP_ARG_ROLE_NONE,
         "a flag takes no role");
  check (bwrap_config_option_arg_role ("--bind", 0) == BWRAP_ARG_ROLE_NONE,
         "names carry no dashes");
  check (bwrap_config_option_arg_role ("no-such-option", 0) == BWRAP_ARG_ROLE_NONE,
         "an unknown option has no role");
  check (bwrap_config_option_arg_role (NULL, 0) == BWRAP_ARG_ROLE_NONE,
         "NULL has no role");
}

typedef struct
{
  const char *name;
  int arity;
  BwrapArgRole roles[2];
} ExpectedOptionRoles;

static const char *
arg_role_name (BwrapArgRole role)
{
  switch (role)
    {
    case BWRAP_ARG_ROLE_NONE:
      return "NONE";
    case BWRAP_ARG_ROLE_HOST_PATH:
      return "HOST_PATH";
    case BWRAP_ARG_ROLE_SANDBOX_PATH:
      return "SANDBOX_PATH";
    case BWRAP_ARG_ROLE_LINK_TARGET:
      return "LINK_TARGET";
    case BWRAP_ARG_ROLE_FD:
      return "FD";
    case BWRAP_ARG_ROLE_VALUE:
      return "VALUE";
    case BWRAP_ARG_ROLE_NAME:
      return "NAME";
    case BWRAP_ARG_ROLE_MODE:
      return "MODE";
    case BWRAP_ARG_ROLE_SIZE:
      return "SIZE";
    case BWRAP_ARG_ROLE_NUMBER:
      return "NUMBER";
    default:
      return "NONE";
    }

  return "NONE";
}

static const char *
skip_catalog_space (const char *p)
{
  while (*p == ' ' || *p == '\t')
    p++;
  return p;
}

static const char *
skip_catalog_quoted (const char *p, char *out, size_t out_size)
{
  size_t length = 0;

  if (*p != '"')
    return NULL;
  p++;
  while (*p != '\0' && *p != '"')
    {
      char c = *p++;

      if (c == '\\' && *p != '\0')
        c = *p++;
      if (out != NULL)
        {
          if (length + 1 >= out_size)
            return NULL;
          out[length++] = c;
        }
    }
  if (*p != '"')
    return NULL;
  if (out != NULL)
    out[length] = '\0';
  return p + 1;
}

/* Parses one BWRAP_OPTION row of src/bwrap-config.def completely, so that a
 * row with an unexpected shape is rejected instead of skipped. */
static bool
parse_catalog_option (const char *line, char *name, size_t name_size,
                      int *arity, char *roles, size_t roles_size)
{
  const char *p;
  const char *q;
  char quoted[256];
  char *end;
  long value;
  size_t length;

  if (strncmp (line, "BWRAP_OPTION", strlen ("BWRAP_OPTION")) != 0)
    return false;
  p = skip_catalog_space (line + strlen ("BWRAP_OPTION"));
  if (*p != '(')
    return false;
  p = skip_catalog_space (p + 1);

  /* Identifier */
  q = p;
  while ((*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_')
    q++;
  if (q == p)
    return false;
  p = skip_catalog_space (q);
  if (*p != ',')
    return false;
  p = skip_catalog_space (p + 1);

  /* Name, without leading dashes */
  p = skip_catalog_quoted (p, quoted, sizeof (quoted));
  if (p == NULL)
    return false;
  if (strlen (quoted) < 3 || quoted[0] != '-' || quoted[1] != '-' ||
      strlen (quoted + 2) >= name_size)
    return false;
  strcpy (name, quoted + 2);
  p = skip_catalog_space (p);
  if (*p != ',')
    return false;
  p = skip_catalog_space (p + 1);

  /* Arity */
  value = strtol (p, &end, 10);
  if (end == p || value < 0 || value > 100)
    return false;
  *arity = (int) value;
  p = skip_catalog_space (end);
  if (*p != ',')
    return false;
  p = skip_catalog_space (p + 1);

  /* Human argument kinds */
  p = skip_catalog_quoted (p, NULL, 0);
  if (p == NULL)
    return false;
  p = skip_catalog_space (p);
  if (*p != ',')
    return false;
  p = skip_catalog_space (p + 1);

  /* Argument roles */
  p = skip_catalog_quoted (p, roles, roles_size);
  if (p == NULL)
    return false;
  p = skip_catalog_space (p);
  if (*p != ',')
    return false;
  p = skip_catalog_space (p + 1);

  /* Scope */
  q = p;
  while ((*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_')
    q++;
  length = (size_t) (q - p);
  if (length == 0)
    return false;
  p = skip_catalog_space (q);
  if (*p != ',')
    return false;
  p = skip_catalog_space (p + 1);

  /* Reference description */
  p = skip_catalog_quoted (p, NULL, 0);
  if (p == NULL)
    return false;
  p = skip_catalog_space (p);
  if (*p != ')')
    return false;
  p = skip_catalog_space (p + 1);
  return *p == '\0' || *p == '\n' || *p == '\r';
}

/* Every option in the catalog must match this explicit table: exact arity,
 * one role token per argument, and the exact role for every argument. */
static void
test_all_option_arguments_have_roles (void)
{
  static const ExpectedOptionRoles expected[] = {
    { "help",                   0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "version",                0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "args",                   1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "check",                  1, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_NONE } },
    { "unshare-all",            0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "share-net",              0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-user",           0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-user-try",       0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-ipc",            0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-pid",            0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-net",            0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-uts",            0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-cgroup",         0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "unshare-cgroup-try",     0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "userns",                 1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "userns2",                1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "disable-userns",         0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "assert-userns-disabled", 0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "pidns",                  1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "uid",                    1, { BWRAP_ARG_ROLE_NUMBER, BWRAP_ARG_ROLE_NONE } },
    { "gid",                    1, { BWRAP_ARG_ROLE_NUMBER, BWRAP_ARG_ROLE_NONE } },
    { "hostname",               1, { BWRAP_ARG_ROLE_VALUE, BWRAP_ARG_ROLE_NONE } },
    { "chdir",                  1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "clearenv",               0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "setenv",                 2, { BWRAP_ARG_ROLE_NAME, BWRAP_ARG_ROLE_VALUE } },
    { "unsetenv",               1, { BWRAP_ARG_ROLE_NAME, BWRAP_ARG_ROLE_NONE } },
    { "lock-file",              1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "sync-fd",                1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "bind",                   2, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "bind-try",               2, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "dev-bind",               2, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "dev-bind-try",           2, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "ro-bind",                2, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "ro-bind-try",            2, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "remount-ro",             1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "exec-label",             1, { BWRAP_ARG_ROLE_VALUE, BWRAP_ARG_ROLE_NONE } },
    { "file-label",             1, { BWRAP_ARG_ROLE_VALUE, BWRAP_ARG_ROLE_NONE } },
    { "proc",                   1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "dev",                    1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "tmpfs",                  1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "mqueue",                 1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "dir",                    1, { BWRAP_ARG_ROLE_SANDBOX_PATH, BWRAP_ARG_ROLE_NONE } },
    { "file",                   2, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "bind-data",              2, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "ro-bind-data",           2, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "symlink",                2, { BWRAP_ARG_ROLE_LINK_TARGET, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "seccomp",                1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "add-seccomp-fd",         1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "block-fd",               1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "userns-block-fd",        1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "info-fd",                1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "exec-fd",                1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "setup-error-fd",         1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "json-status-fd",         1, { BWRAP_ARG_ROLE_FD, BWRAP_ARG_ROLE_NONE } },
    { "new-session",            0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "die-with-parent",        0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "as-pid-1",               0, { BWRAP_ARG_ROLE_NONE, BWRAP_ARG_ROLE_NONE } },
    { "cap-add",                1, { BWRAP_ARG_ROLE_NAME, BWRAP_ARG_ROLE_NONE } },
    { "cap-drop",               1, { BWRAP_ARG_ROLE_NAME, BWRAP_ARG_ROLE_NONE } },
    { "perms",                  1, { BWRAP_ARG_ROLE_MODE, BWRAP_ARG_ROLE_NONE } },
    { "size",                   1, { BWRAP_ARG_ROLE_SIZE, BWRAP_ARG_ROLE_NONE } },
    { "chmod",                  2, { BWRAP_ARG_ROLE_MODE, BWRAP_ARG_ROLE_SANDBOX_PATH } },
    { "from",                   1, { BWRAP_ARG_ROLE_VALUE, BWRAP_ARG_ROLE_NONE } },
    { "writable",               1, { BWRAP_ARG_ROLE_HOST_PATH, BWRAP_ARG_ROLE_NONE } },
  };
  const size_t n_expected = sizeof (expected) / sizeof (expected[0]);
  bool matched[sizeof (expected) / sizeof (expected[0])] = { false };
  FILE *f;
  char line[8192];
  char path[4096];
  char what[192];
  int rows = 0;
  int unparsable = 0;
  int unmatched = 0;
  int duplicates = 0;
  int missing = 0;
  size_t i;

  snprintf (path, sizeof (path), "%s/src/bwrap-config.def", BWRAP_SOURCE_DIR);
  f = fopen (path, "r");
  check (f != NULL, "the option catalog can be opened");
  if (f == NULL)
    return;

  while (fgets (line, sizeof (line), f) != NULL)
    {
      const char *p = line;
      char name[64];
      char roles[64];
      int arity = 0;
      int role_count = 0;
      size_t j;
      int a;

      while (*p == ' ' || *p == '\t')
        p++;
      if (strncmp (p, "BWRAP_OPTION", strlen ("BWRAP_OPTION")) != 0)
        continue;
      rows++;
      if (!parse_catalog_option (p, name, sizeof (name), &arity,
                                 roles, sizeof (roles)))
        {
          unparsable++;
          printf ("# unparsable catalog row: %s", p);
          continue;
        }

      for (j = 0; j < n_expected; j++)
        if (strcmp (expected[j].name, name) == 0)
          break;
      if (j == n_expected)
        {
          unmatched++;
          printf ("# catalog option %s has no expected entry\n", name);
          continue;
        }
      if (matched[j])
        {
          duplicates++;
          printf ("# catalog option %s appears more than once\n", name);
          continue;
        }
      matched[j] = true;

      snprintf (what, sizeof (what), "%s has arity %d", name, expected[j].arity);
      check (arity == expected[j].arity, what);
      if (arity != expected[j].arity)
        continue;

      {
        const char *q = roles;

        while (*q != '\0')
          {
            while (*q == ' ')
              q++;
            if (*q == '\0')
              break;
            role_count++;
            while (*q != '\0' && *q != ' ')
              q++;
          }
      }
      snprintf (what, sizeof (what), "%s lists one role per argument", name);
      check (role_count == arity, what);

      for (a = 0; a < expected[j].arity; a++)
        {
          const char *q = roles;
          const char *token_start;
          const char *token_end;
          const char *expected_name = arg_role_name (expected[j].roles[a]);
          int index;

          for (index = 0; index < a; index++)
            {
              while (*q != '\0' && *q != ' ')
                q++;
              while (*q == ' ')
                q++;
            }
          token_start = q;
          while (*q != '\0' && *q != ' ')
            q++;
          token_end = q;

          snprintf (what, sizeof (what),
                    "%s argument %d is %s in the roles string", name, a, expected_name);
          check ((size_t) (token_end - token_start) == strlen (expected_name) &&
                 memcmp (token_start, expected_name, strlen (expected_name)) == 0,
                 what);
          snprintf (what, sizeof (what), "%s argument %d has role %s", name, a, expected_name);
          check (bwrap_config_option_arg_role (name, a) == expected[j].roles[a], what);
        }
    }

  for (i = 0; i < n_expected; i++)
    if (!matched[i])
      {
        missing++;
        printf ("# expected option %s is not in the catalog\n", expected[i].name);
      }

  fclose (f);
  check (unparsable == 0, "every catalog option row parses");
  check (rows == 64, "the catalog contains exactly 64 options");
  check (n_expected == 64, "the expected table contains 64 options");
  check (unmatched == 0, "every catalog option has an expected entry");
  check (duplicates == 0, "no catalog option appears twice");
  check (missing == 0, "every expected option is in the catalog");
}

/* Parses text with a command rule and returns the refusal, or NULL when the
 * document was accepted (and then freed). */
static char *
document_refusal (const char *text, unsigned flags)
{
  BwrapConfigDocument *doc = NULL;
  char *error = NULL;

  if (bwrap_config_document_parse (text, strlen (text), flags, &doc, &error) == 0)
    {
      bwrap_config_document_free (doc);
      free (error);
      return NULL;
    }
  if (error == NULL)
    error = strdup ("(no message)");
  return error;
}

static void
check_refusal (const char *text, unsigned flags, const char *expected, const char *what)
{
  char *error = document_refusal (text, flags);

  check (error != NULL && strstr (error, expected) != NULL, what);
  if (error != NULL && strstr (error, expected) == NULL)
    printf ("# refusal was: %s\n", error);
  free (error);
}

static bool
args_equal (const char *const *args, const char *const *expected)
{
  for (; *expected != NULL; args++, expected++)
    if (*args == NULL || strcmp (*args, *expected) != 0)
      return false;
  return *args == NULL;
}

static void
test_config_documents (void)
{
  static const char yaml[] =
    "from: host\n"
    "name: test-sandbox\n"
    "options:\n"
    "  - ro-bind: [/usr, /usr]\n"
    "  - setenv: [GREETING, 'hello world']\n"
    "  - unshare-pid: []\n"
    "command: [/bin/sh, -c, 'echo $GREETING']\n";
  static const char json[] =
    "{\"name\": \"image-sandbox\", \"from\": \"docker://ubuntu:24.04\", \"writable\": \"/var/tmp/layer\","
    " \"options\": [{\"bind\": [\"/srv\", \"/work\"]}, {\"chdir\": [\"/work\"]}]}";
  static const char *const ro_bind_args[] = { "/usr", "/usr", NULL };
  static const char *const setenv_args[] = { "GREETING", "hello world", NULL };
  static const char *const no_args[] = { NULL };
  static const char *const command_args[] = { "/bin/sh", "-c", "echo $GREETING", NULL };
  static const char *const bind_args[] = { "/srv", "/work", NULL };
  BwrapConfigDocument *doc = NULL;
  char *error = NULL;

  check (bwrap_config_document_parse (yaml, strlen (yaml), BWRAP_CONFIG_COMMAND_REQUIRED,
                                      &doc, &error) == 0 && doc != NULL,
         "a YAML document is parsed from a buffer");
  if (doc != NULL)
    {
      check (strcmp (bwrap_config_document_from (doc), "host") == 0, "the source is kept");
      check (bwrap_config_document_writable (doc) == NULL, "an absent writable layer is NULL");
      check (strcmp (bwrap_config_document_name (doc), "test-sandbox") == 0, "the name is kept");
      check (bwrap_config_document_n_options (doc) == 3, "every option is kept");
      check (strcmp (bwrap_config_document_option_name (doc, 0), "ro-bind") == 0 &&
             bwrap_config_document_option_n_args (doc, 0) == 2 &&
             args_equal (bwrap_config_document_option_args (doc, 0), ro_bind_args),
             "options keep their names and arguments");
      check (strcmp (bwrap_config_document_option_name (doc, 1), "setenv") == 0 &&
             args_equal (bwrap_config_document_option_args (doc, 1), setenv_args),
             "options keep their order and quoted text");
      check (bwrap_config_document_option_n_args (doc, 2) == 0 &&
             args_equal (bwrap_config_document_option_args (doc, 2), no_args),
             "a flag has an empty argument vector");
      check (bwrap_config_document_option_name (doc, 3) == NULL &&
             bwrap_config_document_option_n_args (doc, 3) == -1,
             "an index past the options names nothing");
      check (bwrap_config_document_has_command (doc) &&
             bwrap_config_document_command_n_args (doc) == 3 &&
             args_equal (bwrap_config_document_command_args (doc), command_args),
             "the command is kept");
    }
  bwrap_config_document_free (doc);
  doc = NULL;
  free (error);
  error = NULL;

  check (bwrap_config_document_parse (json, strlen (json), BWRAP_CONFIG_COMMAND_FORBIDDEN,
                                      &doc, &error) == 0 && doc != NULL,
         "a JSON document is parsed as YAML");
  if (doc != NULL)
    {
      check (strcmp (bwrap_config_document_from (doc), "docker://ubuntu:24.04") == 0 &&
             strcmp (bwrap_config_document_writable (doc), "/var/tmp/layer") == 0 &&
             strcmp (bwrap_config_document_name (doc), "image-sandbox") == 0,
             "a Docker source, its writable layer and name are kept, not resolved");
      check (bwrap_config_document_n_options (doc) == 2 &&
             args_equal (bwrap_config_document_option_args (doc, 0), bind_args),
             "the JSON options are kept in order");
      check (!bwrap_config_document_has_command (doc) &&
             bwrap_config_document_command_args (doc) == NULL,
             "a document without a command has none");
    }
  bwrap_config_document_free (doc);
  doc = NULL;
  free (error);
  error = NULL;

  /* The command rule. */
  check_refusal ("options: []\n", BWRAP_CONFIG_COMMAND_REQUIRED, "missing 'command' key",
                 "a launch requires a command");
  check (document_refusal ("options: []\n", BWRAP_CONFIG_COMMAND_OPTIONAL) == NULL,
         "an inspecting reader accepts a document without a command");
  check (document_refusal ("command: [/bin/true]\n", BWRAP_CONFIG_COMMAND_OPTIONAL) == NULL,
         "an inspecting reader accepts a document with a command");
  check_refusal ("command: [/bin/true]\n", BWRAP_CONFIG_COMMAND_FORBIDDEN,
                 "may not name a 'command'",
                 "a launcher that runs its own program refuses a command");
  check_refusal ("command: []\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "requires a non-empty command", "an empty command is refused");
  check_refusal ("{}\n", 7, "invalid configuration command rule",
                 "an unknown command rule is refused");

  /* What the reader refuses, located. */
  check_refusal ("volumes: []\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "1:1: unknown configuration key", "an unknown key is refused where it is");
  check_refusal ("options:\n  - no-such-option: []\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "2:5: Unknown option --no-such-option", "an unknown option is refused where it is");
  check_refusal ("options:\n  - bind: [/only-one]\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "--bind takes two arguments", "a wrong argument count is refused");
  check_refusal ("options:\n  - from: [host]\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "must be top-level keys", "a source selector is not an option");
  check_refusal ("options:\n  - args: ['0']\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "Configuration does not support --args", "an invocation control is not an option");
  check_refusal ("from: host\nfrom: host\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "2:1: duplicate 'from' key", "a duplicate field is refused");
  check_refusal ("options: []\noptions: []\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "duplicate 'options' key", "a duplicate options field is refused");
  check_refusal ("from: somewhere\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "Invalid --from source", "an invalid source is refused");
  check_refusal ("from: host\nwritable: /layer\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "--writable requires", "a writable layer needs an image");
  check_refusal ("options: &a []\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "aliases, anchors and explicit tags", "anchors are refused");
  check_refusal ("options: []\n---\noptions: []\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "exactly one YAML document", "a second document is refused");
  check_refusal ("- bind\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "configuration must be a mapping", "a document is a mapping");
  check_refusal ("options: {bind: [/a, /b]}\n", BWRAP_CONFIG_COMMAND_OPTIONAL,
                 "options must be a sequence", "options are a sequence");

  {
    size_t length = 1024 * 1024 + 1;
    char *big = malloc (length);

    memset (big, ' ', length);
    check (big != NULL &&
           bwrap_config_document_parse (big, length, BWRAP_CONFIG_COMMAND_OPTIONAL,
                                        &doc, &error) == -1 &&
           doc == NULL && error != NULL && strstr (error, "exceeds") != NULL,
           "a document over 1 MiB is refused");
    free (big);
    free (error);
    error = NULL;
  }

  /* Building validates what parsing validates. */
  {
    const char *bind[] = { "/srv", "/work" };
    const char *one[] = { "/only-one" };
    const char *command[] = { "/bin/true" };

    doc = bwrap_config_document_new ();
    check (bwrap_config_document_add_option (doc, "bind", 2, bind, &error) == 0,
           "a built document accepts a valid option");
    check (bwrap_config_document_add_option (doc, "bind", 1, one, &error) == -1 &&
           error != NULL && strstr (error, "--bind takes two arguments") != NULL,
           "a built document refuses an option a parsed one refuses");
    free (error);
    error = NULL;
    check (bwrap_config_document_add_option (doc, "writable", 1, one, &error) == -1 &&
           error != NULL && strstr (error, "top-level") != NULL,
           "a built document refuses a source selector as an option");
    free (error);
    error = NULL;
    check (bwrap_config_document_set_from (doc, "host", &error) == 0 &&
           bwrap_config_document_set_name (doc, "built", &error) == 0 &&
           bwrap_config_document_set_name (doc, "again", &error) == -1 &&
           bwrap_config_document_set_from (doc, "host", &error) == -1,
           "a built document refuses a second source and a second name");
    free (error);
    error = NULL;
    check (bwrap_config_document_finish (doc, BWRAP_CONFIG_COMMAND_REQUIRED, &error) == -1,
           "a built document applies the command rule");
    free (error);
    error = NULL;
    check (bwrap_config_document_set_command (doc, 1, command, &error) == 0 &&
           bwrap_config_document_finish (doc, BWRAP_CONFIG_COMMAND_REQUIRED, &error) == 0,
           "a built document with a command finishes");
    check (bwrap_config_document_n_options (doc) == 1, "a refused option is not recorded");
    bwrap_config_document_free (doc);
    doc = NULL;
    free (error);
    error = NULL;
  }
}

/* A parsed document applied to options runs as the command line would, and
 * a refusal at application names the record. */
static void
test_config_document_runs (void)
{
  char text[1024];
  char result_path[sizeof (tmpdir) + 32];
  BwrapConfigDocument *doc = NULL;
  BwrapSourceOptions source = { 0 };
  bwrap_options *opts = NULL;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  FILE *result;
  char line[64] = "";

  snprintf (result_path, sizeof (result_path), "%s/document-result", tmpdir);
  snprintf (text, sizeof (text),
            "from: host\n"
            "options:\n"
            "  - ro-bind-try: [/usr, /usr]\n"
            "  - ro-bind-try: [/bin, /bin]\n"
            "  - ro-bind-try: [/lib, /lib]\n"
            "  - ro-bind-try: [/lib64, /lib64]\n"
            "  - bind: [%s, /out]\n"
            "  - setenv: [VALUE, first]\n"
            "  - setenv: [VALUE, second]\n"
            "command: [/bin/sh, -c, 'printf %%s \"$VALUE\" > /out/document-result']\n",
            tmpdir);

  check (bwrap_config_document_parse (text, strlen (text), BWRAP_CONFIG_COMMAND_REQUIRED,
                                      &doc, &error) == 0,
         "a runnable document is parsed");
  opts = bwrap_options_new ();
  check (doc != NULL &&
         bwrap_options_apply_config_document (opts, doc, &source, &error) == 0,
         "the document applies to options");
  check (source.from != NULL && strcmp (source.from, "host") == 0 && source.owned_from != NULL,
         "applying copies the source out");
  check (bwrap_options_has_command (opts), "applying sets the document's command");
  if (error == NULL && bwrap_spawn (opts, &pid, &error) == 0)
    {
      bwrap_wait (pid, &status);
      result = fopen (result_path, "re");
      if (result != NULL)
        {
          if (fgets (line, sizeof (line), result) == NULL)
            line[0] = '\0';
          fclose (result);
        }
    }
  check (status == 0 && strcmp (line, "second") == 0,
         "the sandbox runs the document's options in order");
  bwrap_source_options_clear (&source);
  bwrap_options_free (opts);
  bwrap_config_document_free (doc);
  doc = NULL;
  free (error);
  error = NULL;

  {
    static const char dangling[] = "options:\n  - perms: ['0700']\n  - bind: [/usr, /usr]\n";

    check (bwrap_config_document_parse (dangling, strlen (dangling),
                                        BWRAP_CONFIG_COMMAND_FORBIDDEN, &doc, &error) == 0,
           "a dangling --perms passes the static reader");
    opts = bwrap_options_new ();
    check (doc != NULL &&
           bwrap_options_apply_config_document (opts, doc, NULL, &error) == -1 &&
           error != NULL && strncmp (error, "3:5: ", 5) == 0 &&
           strstr (error, "--perms must be followed") != NULL,
           "applying refuses it at the line and column of the record");
    if (error != NULL && strncmp (error, "3:5: ", 5) != 0)
      printf ("# refusal was: %s\n", error);
    check (!bwrap_options_has_command (opts),
           "applying a document without a command leaves the command to the caller");
    bwrap_options_free (opts);
    bwrap_config_document_free (doc);
    free (error);
  }
}

/* One error pointer passed to several failing calls - an options setter,
 * the document parser, the builder and applying - holds the last message,
 * and freeing it once releases everything (ASan's leak check, which the
 * tests run under, would report the earlier messages otherwise). A call that
 * succeeds leaves it alone. */
static void
test_error_pointer_is_recycled (void)
{
  static const char bad_document[] = "volumes: []\n";
  static const char dangling[] = "options:\n  - size: ['4096']\n  - dir: [/d]\n";
  const char *one[] = { "/only-one" };
  const char *bind[] = { "/srv", "/work" };
  bwrap_options *opts = bwrap_options_new ();
  BwrapConfigDocument *doc = NULL;
  char *error = NULL;
  char *kept;

  {
    bwrap_options *scratch = bwrap_options_new ();

    check (bwrap_options_next_perms (scratch, 0700, &error) == 0 && error == NULL &&
           bwrap_options_next_perms (scratch, 0700, &error) == -1 && error != NULL,
           "a setter fails into a fresh pointer");
    bwrap_options_free (scratch);
  }
  check (bwrap_config_document_parse (bad_document, strlen (bad_document),
                                      BWRAP_CONFIG_COMMAND_OPTIONAL, &doc, &error) == -1 &&
         error != NULL && strstr (error, "unknown configuration key") != NULL,
         "the parser replaces a message already in the pointer");

  doc = bwrap_config_document_new ();
  check (bwrap_config_document_add_option (doc, "bind", 1, one, &error) == -1 &&
         error != NULL && strstr (error, "--bind takes two arguments") != NULL,
         "the builder replaces it");
  kept = error;
  check (bwrap_config_document_add_option (doc, "bind", 2, bind, &error) == 0 && error == kept,
         "a call that succeeds leaves the pointer untouched");
  bwrap_config_document_free (doc);

  check (bwrap_config_document_parse (dangling, strlen (dangling),
                                      BWRAP_CONFIG_COMMAND_FORBIDDEN, &doc, &error) == 0,
         "a document parses with a message still in the pointer");
  check (doc != NULL &&
         bwrap_options_apply_config_document (opts, doc, NULL, &error) == -1 &&
         error != NULL && strstr (error, "3:5: --size must be followed") != NULL,
         "applying replaces it, located");
  check (bwrap_options_finish_config (opts, 0, NULL, &error) == -1 && error != NULL,
         "finishing replaces it");

  free (error);
  bwrap_config_document_free (doc);
  bwrap_options_free (opts);
}

/* A sandbox started with a liveness descriptor must be torn down as soon as
 * the last copy of the write end is closed, and must keep running while it
 * is open. */
static void
test_liveness_descriptor (void)
{
  const char *command[] = { "/bin/sh", "-c", "sleep 300" };
  int pipe_fds[2];
  bwrap_options *opts;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  int reaped;

  if (pipe (pipe_fds) != 0)
    {
      printf ("not ok - pipe: %s\n", strerror (errno));
      failures++;
      return;
    }

  opts = minimal_sandbox (&error);
  if (opts == NULL ||
      bwrap_options_set_command (opts, 3, command, &error) != 0 ||
      bwrap_spawn_with_liveness (opts, pipe_fds[0], &pid, &error) != 0)
    {
      printf ("not ok - could not start the sandbox: %s\n", error ? error : "?");
      failures++;
      free (error);
      bwrap_options_free (opts);
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return;
    }

  close (pipe_fds[0]); /* the supervisor holds its own copy */

  /* An implementation that took the sandbox down would need a moment to do
   * it; checking right after spawn() could never fail. */
  usleep (300 * 1000);
  reaped = waitpid (pid, &status, WNOHANG);
  check (reaped == 0,
         "the sandbox is still running 300 ms later, while the descriptor is open");

  close (pipe_fds[1]);

  check (bwrap_wait (pid, &status) == 0, "the sandbox can be waited for");
  check (status == 128 + SIGKILL,
         "closing the descriptor takes the sandbox down");

  free (error);
  bwrap_options_free (opts);
}

int
main (void)
{
  if (mkdtemp (tmpdir) == NULL)
    {
      fprintf (stderr, "Can't create a temporary directory: %s\n", strerror (errno));
      return 1;
    }

  snprintf (atexit_marker, sizeof (atexit_marker), "%s/atexit-ran", tmpdir);
  snprintf (parent_only, sizeof (parent_only), "%s/parent-only", tmpdir);
  snprintf (fd_listing, sizeof (fd_listing), "%s/fds.txt", tmpdir);

  atexit (mark_atexit);

  test_parse_errors_are_returned ();
  test_parsing_leaves_the_caller_alone ();
  test_spawn_does_not_wait ();
  test_sandbox_is_isolated_from_the_caller ();
  test_unshare_flags_are_individual ();
  test_option_classes ();
  test_argument_roles ();
  test_all_option_arguments_have_roles ();
  test_config_documents ();
  test_config_document_runs ();
  test_error_pointer_is_recycled ();
  test_liveness_descriptor ();

  printf ("1..%d\n", checks);

  /* The directory is ours; nothing of it stays on the host. */
  remove_tree (tmpdir);

  if (failures > 0)
    {
      fprintf (stderr, "%d check(s) failed\n", failures);
      return 1;
    }

  return 0;
}
