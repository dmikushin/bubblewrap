/* Tests for a root file system built from layers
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

/* No Docker here: two directories stand in for the layers of an image. The
 * test has to run under "unshare -rm", because turning a directory into a
 * detached mount needs CAP_SYS_ADMIN; everything else is the unprivileged
 * path a caller takes. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bwrap.h"

static int failures;
static int checks;

static void
check (bool        condition,
       const char *what)
{
  checks++;
  printf ("%s - %s\n", condition ? "ok" : "not ok", what);
  if (!condition)
    failures++;
}

static char base[] = "/var/tmp/bwrap-layers-XXXXXX";

static char *
path_in_base (const char *relative)
{
  char *path = NULL;

  if (asprintf (&path, "%s/%s", base, relative) < 0)
    return NULL;

  return path;
}

static int
write_file (const char *relative,
            const char *contents)
{
  char *path = path_in_base (relative);
  int fd;
  ssize_t written;

  fd = open (path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  free (path);
  if (fd < 0)
    return -1;

  written = write (fd, contents, strlen (contents));
  close (fd);

  return written < 0 ? -1 : 0;
}

static char *
read_file (const char *path)
{
  FILE *f = fopen (path, "r");
  char *contents = NULL;
  long size;

  if (f == NULL)
    return NULL;

  fseek (f, 0, SEEK_END);
  size = ftell (f);
  fseek (f, 0, SEEK_SET);

  contents = calloc ((size_t) size + 1, 1);
  if (contents != NULL && fread (contents, 1, (size_t) size, f) != (size_t) size)
    {
      free (contents);
      contents = NULL;
    }

  fclose (f);
  return contents;
}

static bool
has_entry (const char *directory,
           const char *name)
{
  DIR *dir = opendir (directory);
  struct dirent *entry;
  bool found = false;

  if (dir == NULL)
    return false;

  while ((entry = readdir (dir)) != NULL)
    if (strcmp (entry->d_name, name) == 0)
      found = true;

  closedir (dir);
  return found;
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
      char *child;

      if (strcmp (entry->d_name, ".") == 0 || strcmp (entry->d_name, "..") == 0)
        continue;

      if (asprintf (&child, "%s/%s", path, entry->d_name) < 0)
        continue;

      remove_tree (child);
      free (child);
    }

  closedir (dir);
  rmdir (path);
}

static int
copy_file (const char *from,
           const char *relative,
           mode_t      mode)
{
  char *path = path_in_base (relative);
  int in, out;
  char buffer[65536];
  ssize_t n;

  in = open (from, O_RDONLY);
  if (in < 0)
    {
      free (path);
      return -1;
    }

  out = open (path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  free (path);
  if (out < 0)
    {
      close (in);
      return -1;
    }

  while ((n = read (in, buffer, sizeof (buffer))) > 0)
    if (write (out, buffer, (size_t) n) != n)
      {
        close (in);
        close (out);
        return -1;
      }

  close (in);
  close (out);
  return n < 0 ? -1 : 0;
}

int
main (int    argc,
      char **argv)
{
  /* The program the layer-only sandbox runs: it is copied into a layer, so
   * that the root file system of the sandbox is executable without anything
   * of the host bound into it. */
  const char *probe = argc > 1 ? argv[1] : NULL;
  const char *layer_command[] = { "/layer-probe" };
  const char *host_command[] = {
    "/bin/sh", "-c",
    "cat /from-top /from-bottom /shared > /out/result2.txt; "
    "echo ok > /out/host.txt"
  };
  const char *host_directories[] = { "/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc" };
  int layer_fds[2];
  bwrap_options *opts = NULL;
  bwrap_options *host_opts = NULL;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  size_t i;
  char *top = NULL, *bottom = NULL, *out = NULL, *writable = NULL;
  char *result = NULL, *listing = NULL, *result2 = NULL;

  if (mkdtemp (base) == NULL)
    {
      fprintf (stderr, "Can't create a temporary directory: %s\n", strerror (errno));
      return 1;
    }

  if (probe == NULL)
    {
      fprintf (stderr, "usage: %s <path of the layer-probe binary>\n", argv[0]);
      goto done;
    }

  top = path_in_base ("top");
  bottom = path_in_base ("bottom");
  out = path_in_base ("out");
  writable = path_in_base ("writable");

  if (mkdir (top, 0755) != 0 || mkdir (bottom, 0755) != 0 ||
      mkdir (out, 0755) != 0 || mkdir (writable, 0755) != 0)
    {
      fprintf (stderr, "Can't create the test directories: %s\n", strerror (errno));
      failures++;
      goto done;
    }

  if (write_file ("top/from-top", "top\n") != 0 ||
      write_file ("bottom/from-bottom", "bottom\n") != 0 ||
      write_file ("bottom/shared", "bottom\n") != 0)
    {
      fprintf (stderr, "Can't write the layer files: %s\n", strerror (errno));
      failures++;
      goto done;
    }

  if (copy_file (probe, "top/layer-probe", 0755) != 0)
    {
      fprintf (stderr, "Can't copy %s into the top layer: %s\n", probe, strerror (errno));
      failures++;
      goto done;
    }

  opts = bwrap_options_new ();

  check (bwrap_options_set_rootfs_layers (opts, NULL, 0, NULL, &error) == -1,
         "an empty layer list is refused");
  free (error);
  error = NULL;

  layer_fds[0] = open_tree (AT_FDCWD, top, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
  layer_fds[1] = open_tree (AT_FDCWD, bottom, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
  check (layer_fds[0] >= 0 && layer_fds[1] >= 0,
         "the layers become detached mounts");

  if (layer_fds[0] < 0 || layer_fds[1] < 0)
    {
      printf ("not ok - open_tree failed: %s\n", strerror (errno));
      failures++;
      goto done;
    }

  check (bwrap_options_set_rootfs_layers (opts, layer_fds, 2, writable, &error) == 0,
         "the layers are accepted as the root file system");
  if (error != NULL)
    {
      printf ("# %s\n", error);
      free (error);
      error = NULL;
    }

  check (bwrap_options_bind (opts, out, "/out", 0, &error) == 0,
         "a directory of the host can be bound into the layer root");

  check (bwrap_options_set_command (opts, 1, layer_command, &error) == 0,
         "the command is set");

  /* Nothing of the host is bound except /out: the program the sandbox runs
   * exists only in a layer. */
  check (bwrap_spawn (opts, &pid, &error) == 0, "the sandbox is spawned");
  if (pid > 0)
    check (bwrap_wait (pid, &status) == 0 && status == 0,
           "a program that exists only in the layers runs and exits successfully");

  {
    char *path = path_in_base ("out/result.txt");

    result = read_file (path);
    free (path);
  }
  check (result != NULL && strcmp (result, "top\nbottom\nbottom\n") == 0,
         "the sandbox sees the files of both layers, the lower one where they overlap");

  {
    char *path = path_in_base ("out/listing.txt");

    listing = read_file (path);
    free (path);
  }
  check (listing != NULL && strstr (listing, "created") != NULL,
         "a file created in the sandbox is part of its root");
  check (listing != NULL && strstr (listing, "usr") == NULL,
         "nothing of the host is in the root of the layer-only sandbox");

  {
    char *upper = path_in_base ("writable/upper/created");

    check (access (upper, F_OK) == 0,
           "the writable layer of the caller received the new file");
    free (upper);
  }

  check (!has_entry (top, "created") && !has_entry (bottom, "created"),
         "the layers themselves are untouched");

  /* The same root file system, this time with the host directories bound
   * into it: the shell comes from the host. */
  host_opts = bwrap_options_new ();
  layer_fds[0] = open_tree (AT_FDCWD, top, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
  layer_fds[1] = open_tree (AT_FDCWD, bottom, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);

  if (layer_fds[0] < 0 || layer_fds[1] < 0 ||
      bwrap_options_set_rootfs_layers (host_opts, layer_fds, 2, NULL, &error) != 0)
    {
      printf ("not ok - the second sandbox could not be built: %s\n",
              error != NULL ? error : strerror (errno));
      failures++;
      free (error);
      error = NULL;
      goto done;
    }

  for (i = 0; i < sizeof (host_directories) / sizeof (host_directories[0]); i++)
    {
      int rc = bwrap_options_ro_bind (host_opts, host_directories[i],
                                      host_directories[i], 1, &error);

      check (rc == 0, "a directory of the host binds read-only into the layer root");
      if (rc != 0)
        {
          printf ("# %s\n", error != NULL ? error : "?");
          free (error);
          error = NULL;
        }
    }

  check (bwrap_options_bind (host_opts, out, "/out", 0, &error) == 0 &&
         bwrap_options_set_command (host_opts, 3, host_command, &error) == 0,
         "the second sandbox is configured");

  pid = -1;
  status = -1;
  check (bwrap_spawn (host_opts, &pid, &error) == 0, "the second sandbox is spawned");
  if (pid > 0)
    check (bwrap_wait (pid, &status) == 0 && status == 0,
           "the shell of the host runs in the layer root");

  {
    char *path = path_in_base ("out/result2.txt");

    result2 = read_file (path);
    free (path);
  }
  check (result2 != NULL && strcmp (result2, "top\nbottom\nbottom\n") == 0,
         "the layer files are visible to the host shell as well");

done:
  free (result);
  free (listing);
  free (result2);
  free (top);
  free (bottom);
  free (out);
  free (writable);
  if (opts != NULL)
    bwrap_options_free (opts);
  if (host_opts != NULL)
    bwrap_options_free (host_opts);
  remove_tree (base);

  printf ("1..%d\n", checks);

  if (failures > 0)
    {
      fprintf (stderr, "%d check(s) failed\n", failures);
      return 1;
    }

  return 0;
}
