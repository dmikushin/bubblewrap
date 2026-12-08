/* init process of an interactive bubblewrap sandbox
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
 */

/* The SSH server of an interactive sandbox is not a daemon started next to
 * the init process: it IS the init process. This binary is the command of
 * the sandbox, it runs as pid 1 inside it, and the Dropbear server is
 * linked into it, so there is exactly one process to supervise and its
 * lifetime is the lifetime of the sandbox.
 *
 * The arguments are the dropbear(8) options, for example:
 *   bwrap-ssh-init -F -E -s -p 127.0.0.1:2222 -r /run/bwrap-ssh/hostkey
 *
 * Dropbear reaps the children of every connection from its own SIGCHLD
 * handler with waitpid(-1, ...), which as pid 1 also covers the orphans
 * those sessions leave behind. */

#include <stddef.h>

#include "dropbear_server.h"

int
main (int    argc,
      char **argv)
{
  return dropbear_main (argc, argv, NULL);
}
