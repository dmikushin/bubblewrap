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

#include "bwrap.h"

int
main (int    argc,
      char **argv)
{
  bwrap_options *opts;
  char *error = NULL;
  int status;

  opts = bwrap_options_new ();
  bwrap_options_set_program_name (opts, argv[0], NULL);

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

  status = bwrap_engine_run (opts);
  bwrap_options_free (opts);

  return status;
}
