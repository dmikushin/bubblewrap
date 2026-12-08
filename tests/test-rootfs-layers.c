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

int
main (void)
{
  const char *command[] = {
    "/bin/sh", "-c",
    "cat /from-top /from-bottom /shared > /out/result.txt; "
    "echo mine > /created; ls / > /out/listing.txt"
  };
  const char *host_directories[] = { "/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc" };
  int layer_fds[2];
  bwrap_options *opts;
  char *error = NULL;
  pid_t pid = -1;
  int status = -1;
  size_t i;
  char *top = NULL, *bottom = NULL, *out = NULL, *writable = NULL;
  char *result = NULL, *listing = NULL;

  if (mkdtemp (base) == NULL)
    {
      fprintf (stderr, "Can't create a temporary directory: %s\n", strerror (errno));
      return 1;
    }

  top = path_in_base ("top");
  bottom = path_in_base ("bottom");
  out = path_in_base ("out");
  writable = path_in_base ("writable");

  if (mkdir (top, 0755) != 0 || mkdir (bottom, 0755) != 0 ||
      mkdir (out, 0755) != 0 || mkdir (writable, 0755) != 0)
    {
      fprintf (stderr, "Can't create the test directories: %s\n", strerror (errno));
      return 1;
    }

  if (write_file ("top/from-top", "top\n") != 0 ||
      write_file ("bottom/from-bottom", "bottom\n") != 0 ||
      write_file ("bottom/shared", "bottom\n") != 0)
    {
      fprintf (stderr, "Can't write the layer files: %s\n", strerror (errno));
      return 1;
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

  for (i = 0; i < sizeof (host_directories) / sizeof (host_directories[0]); i++)
    bwrap_options_ro_bind (opts, host_directories[i], host_directories[i], 1, &error);

  check (bwrap_options_bind (opts, out, "/out", 0, &error) == 0,
         "a directory of the host can be bound into the layer root");

  check (bwrap_options_set_command (opts, 3, command, &error) == 0,
         "the command is set");

  check (bwrap_spawn (opts, &pid, &error) == 0, "the sandbox is spawned");
  if (pid > 0)
    check (bwrap_wait (pid, &status) == 0 && status == 0,
           "the sandbox ran and exited successfully");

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

  {
    char *upper = path_in_base ("writable/upper/created");

    check (access (upper, F_OK) == 0,
           "the writable layer of the caller received the new file");
    free (upper);
  }

  check (!has_entry (top, "created") && !has_entry (bottom, "created"),
         "the layers themselves are untouched");

done:
  free (result);
  free (listing);
  free (top);
  free (bottom);
  free (out);
  free (writable);
  bwrap_options_free (opts);
  remove_tree (base);

  printf ("1..%d\n", checks);

  if (failures > 0)
    {
      fprintf (stderr, "%d check(s) failed\n", failures);
      return 1;
    }

  return 0;
}
