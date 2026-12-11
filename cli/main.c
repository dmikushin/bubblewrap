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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bwrap.h"
#include "config-yaml.h"
#ifdef BWRAP_DOCKER
#include "bwrap-docker.h"
#endif

static bool
is_config_path (const char *arg)
{
  const char *suffix = strrchr (arg, '.');

  return arg[0] != '-' && suffix != NULL &&
         (strcmp (suffix, ".yml") == 0 || strcmp (suffix, ".yaml") == 0);
}

/* --check: parse the named document through the same reader, catalog and
 * source validation a launch uses, and stop there. Nothing of the document
 * is applied to the host and nothing is started, so a document a launch would
 * refuse for a static reason is refused here with the same message. */
static int
check_config (const char *program_name, const char *path, char **error)
{
  bwrap_options *document = bwrap_options_new ();
  BwrapSourceOptions source = { 0 };
  int status = -1;

  bwrap_options_set_program_name (document, program_name, NULL);

  if (bwrap_parse_yaml_config (document, &source, path, error) != 0)
    goto out;

  if (!bwrap_options_has_command (document))
    {
      fprintf (stderr, "bwrap: Configuration requires a non-empty command\n");
      goto out;
    }

  /* An image source is checked, never resolved: --check must not contact
   * Docker. A build without Docker support would refuse it at launch, so the
   * check refuses it with the launch's message. */
#ifndef BWRAP_DOCKER
  if (bwrap_source_docker_image (&source) != NULL)
    {
      fprintf (stderr, "bwrap: --from docker://REF requires Docker support, which was not built in\n");
      goto out;
    }
#endif

  status = 0;

out:
  bwrap_source_options_clear (&source);
  bwrap_options_free (document);
  return status;
}

int
main (int argc, char **argv)
{
  bwrap_options *opts;
  char *error = NULL;
  int status = 1;
  int parsed;
  bool config_file = argc == 2 && is_config_path (argv[1]);
  bool elevated = geteuid () != getuid () || getegid () != getgid ();
  BwrapSourceOptions source = { 0 };

  if (config_file && elevated)
    {
      fprintf (stderr, "bwrap: YAML configuration is not available when bwrap runs with elevated privileges\n");
      return 1;
    }

  opts = bwrap_options_new ();
  bwrap_options_set_program_name (opts, argv[0], NULL);
  if (config_file)
    parsed = bwrap_parse_yaml_config (opts, &source, argv[1], &error);
  else
    {
      bwrap_options_set_unknown_option_handler (opts, bwrap_source_option, &source);
      parsed = bwrap_options_parse_argv (opts, argc - 1, (const char *const *) argv + 1, &error);
      bwrap_options_set_unknown_option_handler (opts, NULL, NULL);
    }

  if (parsed != 0)
    goto out;

  if (bwrap_options_check_requested (opts))
    {
      if (elevated)
        {
          fprintf (stderr, "bwrap: YAML configuration is not available when bwrap runs with elevated privileges\n");
          goto out;
        }

      if (check_config (argv[0], bwrap_options_check_path (opts), &error) != 0)
        goto out;

      status = 0;
      goto out;
    }

  if (bwrap_options_version_requested (opts))
    {
      printf ("%s\n", bwrap_version_string ());
      status = 0;
      goto out;
    }

  if (bwrap_options_help_requested (opts))
    {
      bwrap_print_usage (stdout, argv[0]);
      status = 0;
      goto out;
    }

  if (!bwrap_options_has_command (opts))
    {
      fprintf (stderr, "bwrap: Configuration requires a non-empty command\n");
      goto out;
    }

  if (!config_file && bwrap_source_validate (&source, &error) != 0)
    goto out;

  if (bwrap_source_docker_image (&source) != NULL)
    {
#ifdef BWRAP_DOCKER
      if (!elevated)
        bwrap_docker_install_interrupt_cleanup ();
      if (bwrap_docker_source_apply (&source, opts, &error) != 0)
        goto out;
#else
      fprintf (stderr, "bwrap: --from docker://REF requires Docker support, which was not built in\n");
      goto out;
#endif
    }

  status = bwrap_engine_run (opts);

out:
  if (error != NULL)
    {
      int report = bwrap_options_get_setup_error_fd (opts);
      fprintf (stderr, "bwrap: %s\n", error);
      if (report != -1)
        dprintf (report, "%s\n", error);
    }
  free (error);
  bwrap_source_options_clear (&source);
  bwrap_options_free (opts);
  return status;
}
