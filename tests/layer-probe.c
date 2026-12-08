/* A program that runs inside a root file system built from layers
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

/* tests/test-rootfs-layers.c copies this binary into one of its layers and
 * runs it from there, with nothing else of the host bound into the sandbox.
 * It is what proves that a root file system made of layers is executable on
 * its own: a shell would come from the host and prove nothing.
 *
 * It writes what it found to /out, which the test binds from the host:
 *   /out/result.txt   the contents of /from-top, /from-bottom and /shared
 *   /out/listing.txt  the entries of /
 * and creates /created in the root itself. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
append_file (FILE *out,
             const char *path)
{
  FILE *in = fopen (path, "r");
  char buffer[4096];
  size_t n;

  if (in == NULL)
    return -1;

  while ((n = fread (buffer, 1, sizeof (buffer), in)) > 0)
    fwrite (buffer, 1, n, out);

  fclose (in);
  return 0;
}

static int
list_root (const char *path)
{
  DIR *dir = opendir ("/");
  struct dirent *entry;
  FILE *out = fopen (path, "w");

  if (dir == NULL || out == NULL)
    return -1;

  while ((entry = readdir (dir)) != NULL)
    fprintf (out, "%s\n", entry->d_name);

  closedir (dir);
  fclose (out);
  return 0;
}

int
main (void)
{
  FILE *result = fopen ("/out/result.txt", "w");
  int fd;

  if (result == NULL)
    {
      fprintf (stderr, "layer-probe: /out/result.txt: %s\n", strerror (errno));
      return 1;
    }

  if (append_file (result, "/from-top") != 0 ||
      append_file (result, "/from-bottom") != 0 ||
      append_file (result, "/shared") != 0)
    {
      fprintf (stderr, "layer-probe: reading the layer files: %s\n", strerror (errno));
      fclose (result);
      return 1;
    }

  fclose (result);

  fd = open ("/created", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0 || write (fd, "mine\n", 5) != 5)
    {
      fprintf (stderr, "layer-probe: /created: %s\n", strerror (errno));
      if (fd >= 0)
        close (fd);
      return 1;
    }
  close (fd);

  if (list_root ("/out/listing.txt") != 0)
    {
      fprintf (stderr, "layer-probe: /out/listing.txt: %s\n", strerror (errno));
      return 1;
    }

  return 0;
}
