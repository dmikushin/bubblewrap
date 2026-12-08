/* bubblewrap command line tool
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
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>

#include "bwrap.h"
#include "bwrap-docker.h"
#include "utils.h"

#define MAX_LAYERS 128

/* The Docker options are handled here rather than by the option parser of
 * the library: libbwrap knows about layers, not about Docker, and resolving
 * an image needs the daemon. */
static int
extract_docker_options (int          argc,
                        char       **argv,
                        const char **image,
                        const char **writable,
                        char       **filtered,
                        int         *filtered_argc)
{
  int i;
  int out = 0;

  filtered[out++] = argv[0];

  for (i = 1; i < argc; i++)
    {
      const char *arg = argv[i];

      if (strcmp (arg, "--") == 0 || arg[0] != '-')
        break;

      if (strcmp (arg, "--docker-image") == 0 || strcmp (arg, "--docker-writable") == 0)
        {
          const char **target = strcmp (arg, "--docker-image") == 0 ? image : writable;

          if (i + 1 >= argc)
            {
              fprintf (stderr, "bwrap: %s takes an argument\n", arg);
              return -1;
            }

          *target = argv[++i];
          continue;
        }

      if (strncmp (arg, "--docker-image=", 15) == 0)
        {
          *image = arg + 15;
          continue;
        }

      if (strncmp (arg, "--docker-writable=", 18) == 0)
        {
          *writable = arg + 18;
          continue;
        }

      filtered[out++] = arg;
    }

  /* everything from the first non-option argument on is the command */
  for (; i < argc; i++)
    filtered[out++] = argv[i];

  filtered[out] = NULL;
  *filtered_argc = out;
  return 0;
}

int
main (int    argc,
      char **argv)
{
  bwrap_options *opts;
  char *error = NULL;
  const char *image = NULL;
  const char *writable = NULL;
  char **filtered;
  int filtered_argc = 0;
  int layer_fds[MAX_LAYERS];
  size_t n_layers = 0;
  int status;

  filtered = calloc ((size_t) argc + 1, sizeof (char *));
  if (filtered == NULL)
    {
      fprintf (stderr, "bwrap: out of memory\n");
      return 1;
    }

  if (extract_docker_options (argc, argv, &image, &writable,
                              filtered, &filtered_argc) != 0)
    {
      free (filtered);
      return 1;
    }

  if (image == NULL && writable != NULL)
    {
      fprintf (stderr, "bwrap: --docker-writable only makes sense together with --docker-image\n");
      free (filtered);
      return 1;
    }

  opts = bwrap_options_new ();
  bwrap_options_set_program_name (opts, argv[0], NULL);

  if (image != NULL)
    {
      if (bwrap_docker_resolve_layers (image, layer_fds, MAX_LAYERS, &n_layers, &error) != 0)
        {
          fprintf (stderr, "bwrap: %s\n", error);
          free (error);
          bwrap_options_free (opts);
          free (filtered);
          return 1;
        }

      if (writable != NULL && mkdir_with_parents (writable, 0755, TRUE) != 0)
        {
          fprintf (stderr, "bwrap: the writable directory %s could not be created: %s\n",
                   writable, strerror (errno));
          bwrap_options_free (opts);
          free (filtered);
          return 1;
        }

      if (bwrap_options_set_rootfs_layers (opts, layer_fds, n_layers, writable, &error) != 0)
        {
          fprintf (stderr, "bwrap: %s\n", error);
          free (error);
          bwrap_options_free (opts);
          free (filtered);
          return 1;
        }

      /* The image brings its own environment; options given on the command
       * line afterwards still apply on top of it. */
      if (bwrap_docker_apply_image_env (image, opts, &error) != 0)
        {
          fprintf (stderr, "bwrap: %s\n", error);
          free (error);
          bwrap_options_free (opts);
          free (filtered);
          return 1;
        }
    }

  if (bwrap_options_parse_argv (opts, filtered_argc - 1,
                                (const char *const *) filtered + 1, &error) != 0)
    {
      fprintf (stderr, "bwrap: %s\n", error);
      free (error);
      bwrap_options_free (opts);
      free (filtered);
      return 1;
    }

  if (bwrap_options_version_requested (opts))
    {
      printf ("%s\n", bwrap_version_string ());
      bwrap_options_free (opts);
      free (filtered);
      return 0;
    }

  if (bwrap_options_help_requested (opts))
    {
      bwrap_print_usage (stdout, argv[0]);
      bwrap_options_free (opts);
      free (filtered);
      return 0;
    }

  status = bwrap_engine_run (opts);
  bwrap_options_free (opts);
  free (filtered);

  return status;
}
