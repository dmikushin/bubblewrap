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
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bwrap.h"
#include "bwrap-docker.h"
#include "utils.h"

#define MAX_LAYERS 128

/* The Docker options are handled here rather than by the option parser of
 * the library: libbwrap knows about layers, not about Docker, and resolving
 * an image needs the daemon. The parser hands them over because only it
 * knows how many arguments the other options take. */
typedef struct
{
  const char *image;
  const char *writable;
} DockerOptions;

static int
docker_option (const char        *option,
               const char *const *args,
               int                n_args,
               int               *consumed,
               void              *user_data,
               char             **error)
{
  DockerOptions *docker = user_data;
  const char *value = NULL;

  if (strcmp (option, "--docker-image") == 0 ||
      strcmp (option, "--docker-writable") == 0)
    {
      if (n_args < 1)
        {
          /* The caller of the parser may pass no error pointer. */
          if (error != NULL)
            *error = xasprintf ("%s takes an argument", option);

          return -1;
        }

      if (args[0][0] == '-')
        {
          /* An image reference or a directory never starts with a dash;
           * taking the next option as the value would turn a typo into a
           * request to the daemon. */
          if (error != NULL)
            *error = xasprintf ("%s takes an argument", option);

          return -1;
        }

      value = args[0];
      *consumed = 1;
    }
  else if (strncmp (option, "--docker-image=", 15) == 0 ||
           strncmp (option, "--docker-writable=", 18) == 0)
    {
      value = strchr (option, '=') + 1;
      *consumed = 0;

      if (value[0] == '-')
        {
          if (error != NULL)
            *error = xasprintf ("%.*s takes an argument",
                                (int) (strchr (option, '=') - option), option);

          return -1;
        }
    }
  else
    return 1; /* not ours: the parser reports it as unknown */

  if (strncmp (option, "--docker-image", 14) == 0)
    {
      if (docker->image != NULL)
        {
          if (error != NULL)
            *error = xasprintf ("--docker-image may be given only once");

          return -1;
        }

      docker->image = value;
    }
  else
    {
      if (docker->writable != NULL)
        {
          if (error != NULL)
            *error = xasprintf ("--docker-writable may be given only once");

          return -1;
        }

      docker->writable = value;
    }

  return 0;
}

int
main (int    argc,
      char **argv)
{
  bwrap_options *opts;
  DockerOptions docker = { NULL, NULL };
  char *error = NULL;
  int layer_fds[MAX_LAYERS];
  size_t n_layers = 0;
  int status;

  opts = bwrap_options_new ();
  bwrap_options_set_program_name (opts, argv[0], NULL);
  bwrap_options_set_unknown_option_handler (opts, docker_option, &docker);

  if (bwrap_options_parse_argv (opts, argc - 1,
                                (const char *const *) argv + 1, &error) != 0)
    {
      fprintf (stderr, "bwrap: %s\n", error);
      free (error);
      bwrap_options_free (opts);
      return 1;
    }

  if (bwrap_options_version_requested (opts))
    {
      printf ("%s\n", bwrap_version_string ());
      bwrap_options_free (opts);
      return 0;
    }

  if (bwrap_options_help_requested (opts))
    {
      bwrap_print_usage (stdout, argv[0]);
      bwrap_options_free (opts);
      return 0;
    }

  if (docker.image == NULL && docker.writable != NULL)
    {
      fprintf (stderr, "bwrap: --docker-writable only makes sense together with --docker-image\n");
      bwrap_options_free (opts);
      return 1;
    }

  if (docker.image != NULL)
    {
      if (geteuid () != getuid ())
        {
          fprintf (stderr,
                   "bwrap: --docker-image is not available when bwrap runs with elevated "
                   "privileges (it is installed setuid)\n");
          bwrap_options_free (opts);
          return 1;
        }

      bwrap_docker_install_interrupt_cleanup ();

      /* The environment of the image goes in front of the operations the
       * command line recorded, so that --setenv still wins. */
      if (bwrap_docker_apply_image_env (docker.image, opts, &error) != 0)
        {
          fprintf (stderr, "bwrap: %s\n", error);
          free (error);
          bwrap_options_free (opts);
          return 1;
        }

      if (bwrap_docker_resolve_layers (docker.image, layer_fds, MAX_LAYERS,
                                       &n_layers, &error) != 0)
        {
          fprintf (stderr, "bwrap: %s\n", error);
          free (error);
          bwrap_options_free (opts);
          return 1;
        }

      if (docker.writable != NULL &&
          mkdir_with_parents (docker.writable, 0755, TRUE) != 0)
        {
          fprintf (stderr, "bwrap: the writable directory %s could not be created: %s\n",
                   docker.writable, strerror (errno));
          bwrap_options_free (opts);
          return 1;
        }

      if (bwrap_options_set_rootfs_layers (opts, layer_fds, n_layers,
                                           docker.writable, &error) != 0)
        {
          fprintf (stderr, "bwrap: %s\n", error);
          free (error);
          bwrap_options_free (opts);
          return 1;
        }
    }

  status = bwrap_engine_run (opts);
  bwrap_options_free (opts);

  return status;
}
