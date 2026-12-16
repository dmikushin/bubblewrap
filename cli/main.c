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
#ifdef BWRAP_DOCKER
#include "bwrap-docker.h"
#endif

/* The library refuses a longer document; reading one byte more lets it say so. */
#define CONFIG_MAX_BYTES (1024 * 1024)

static bool
is_config_path (const char *arg)
{
  const char *suffix = strrchr (arg, '.');

  return arg[0] != '-' && suffix != NULL &&
         (strcmp (suffix, ".yml") == 0 || strcmp (suffix, ".yaml") == 0);
}

/* "PATH:LINE:COLUMN: reason" for a located refusal, "PATH: reason" otherwise. */
static void
name_file (char **error, const char *path, char *reason)
{
  const char *text = reason != NULL ? reason : "invalid configuration";
  const char *separator = text[0] >= '0' && text[0] <= '9' ? ":" : ": ";

  if (asprintf (error, "%s%s%s", path, separator, text) < 0)
    *error = NULL;
  free (reason);
}

/* Read the YAML document at path through the library's reader; a refusal
 * names the file, the line and the column. */
static int
read_config (const char *path, BwrapConfigDocument **doc, char **error)
{
  char *contents;
  char *reason = NULL;
  size_t length;
  FILE *file;
  int status;

  file = fopen (path, "re");
  if (file == NULL)
    {
      if (asprintf (error, "opening YAML configuration %s: %s", path, strerror (errno)) < 0)
        *error = NULL;
      return -1;
    }
  contents = malloc (CONFIG_MAX_BYTES + 1);
  if (contents == NULL)
    {
      fclose (file);
      *error = strdup ("out of memory");
      return -1;
    }
  length = fread (contents, 1, CONFIG_MAX_BYTES + 1, file);
  if (ferror (file))
    {
      if (asprintf (error, "reading YAML configuration %s: %s", path, strerror (errno)) < 0)
        *error = NULL;
      fclose (file);
      free (contents);
      return -1;
    }
  fclose (file);

  status = bwrap_config_document_parse (contents, length, BWRAP_CONFIG_COMMAND_REQUIRED,
                                        doc, &reason);
  free (contents);
  if (status != 0)
    name_file (error, path, reason);
  return status;
}

/* Apply a document read from path to opts; a refusal names the file. */
static int
apply_config (bwrap_options *opts, const char *path, const BwrapConfigDocument *doc,
              BwrapSourceOptions *source, char **error)
{
  char *reason = NULL;

  if (bwrap_options_apply_config_document (opts, doc, source, &reason) == 0)
    return 0;
  name_file (error, path, reason);
  return -1;
}

/* --check: parse the named document through the same reader, catalog and
 * source validation a launch uses, apply it to options that are never run
 * (which checks the order of --perms and --size), and stop there. Nothing is
 * started, so a document a launch would refuse for a static reason is
 * refused here with the same message. */
static int
check_config (const char *program_name, const char *path, char **error)
{
  bwrap_options *document = bwrap_options_new ();
  BwrapConfigDocument *doc = NULL;
  BwrapSourceOptions source = { 0 };
  int status = -1;

  bwrap_options_set_program_name (document, program_name, NULL);

  if (read_config (path, &doc, error) != 0 ||
      apply_config (document, path, doc, &source, error) != 0)
    goto out;

  /* An image source is checked, never resolved: --check must not contact
   * Docker. A build without Docker support would refuse it at launch, so the
   * check refuses it with the launch's message. */
#ifndef BWRAP_DOCKER
  if (bwrap_source_docker_image (&source) != NULL)
    {
      *error = strdup ("--from docker://REF requires Docker support, which was not built in");
      goto out;
    }
#endif

  status = 0;

out:
  bwrap_config_document_free (doc);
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
    {
      BwrapConfigDocument *doc = NULL;

      parsed = read_config (argv[1], &doc, &error);
      if (parsed == 0)
        parsed = apply_config (opts, argv[1], doc, &source, &error);
      bwrap_config_document_free (doc);
    }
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
      error = strdup ("Configuration requires a non-empty command");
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
      error = strdup ("--from docker://REF requires Docker support, which was not built in");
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
