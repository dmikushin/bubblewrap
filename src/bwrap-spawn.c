/* bubblewrap sandbox supervision from a long-lived process
 * Copyright (C) 2016 Alexander Larsson
 * SPDX-License-Identifier: LGPL-2.0-or-later
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bwrap.h"
#include "bwrap-options.h"
#include "utils.h"

/* The engine takes over the process it runs in: it becomes the supervisor
 * of the sandbox, closes every file descriptor it does not need, blocks
 * SIGCHLD and reaps every child it finds. None of that is acceptable in a
 * process that has a life of its own, such as a Python interpreter, so
 * bwrap_spawn() forks a process whose only purpose is to run the engine,
 * and hands that process back to the caller as an ordinary child. */

#define MAX_KEEP_FDS 256

typedef struct
{
  int fds[MAX_KEEP_FDS + 1];
  int n_fds;
} KeepFds;

static int
close_unwanted_fd (void *data,
                   int   fd)
{
  KeepFds *keep = data;
  int i;

  if (fd <= 2)
    return 0;

  for (i = 0; i < keep->n_fds; i++)
    if (fd == keep->fds[i])
      return 0;

  close (fd);
  return 0;
}

/* Everything the embedding process installed for its own purposes must be
 * gone before the engine runs: signal handlers (Python installs several),
 * a blocked signal mask, and file descriptors that have nothing to do with
 * the sandbox. */
static void
prepare_supervisor (bwrap_options *opts)
{
  KeepFds keep;
  struct sigaction sa;
  int sig;
  int proc_fd;
  sigset_t empty;

  memset (&sa, 0, sizeof (sa));
  sa.sa_handler = SIG_DFL;
  for (sig = 1; sig < NSIG; sig++)
    sigaction (sig, &sa, NULL);

  sigemptyset (&empty);
  sigprocmask (SIG_SETMASK, &empty, NULL);

  size_t n_fds = 0;

  bwrap_options_collect_fds (opts, keep.fds, MAX_KEEP_FDS, &n_fds);
  keep.n_fds = (int) n_fds;
  keep.fds[keep.n_fds] = -1;

  proc_fd = open ("/proc", O_PATH | O_CLOEXEC);
  if (proc_fd == -1)
    return;

  fdwalk (proc_fd, close_unwanted_fd, &keep);
  close (proc_fd);
}

int
bwrap_spawn (bwrap_options *opts,
             pid_t         *pid,
             char         **error)
{
  return bwrap_spawn_with_liveness (opts, -1, pid, error);
}

int
bwrap_spawn_with_liveness (bwrap_options *opts,
                           int            liveness_fd,
                           pid_t         *pid,
                           char         **error)
{
  pid_t child;

  opts->liveness_fd = liveness_fd;

  child = fork ();

  if (child == -1)
    {
      if (error != NULL)
        bwrap_error_store (error, xasprintf ("Can't fork sandbox supervisor: %s", strerror (errno)));
      return -1;
    }

  if (child == 0)
    {
      int status;

      prepare_supervisor (opts);
      status = bwrap_engine_run (opts);

      /* Never return into the embedding process: its atexit handlers,
       * its buffered output and its interpreter state are not ours. */
      fflush (stderr);
      _exit (status);
    }

  *pid = child;
  return 0;
}

int
bwrap_wait (pid_t pid,
            int  *exit_status)
{
  int status;

  while (waitpid (pid, &status, 0) == -1)
    {
      if (errno != EINTR)
        return -1;
    }

  if (WIFEXITED (status))
    *exit_status = WEXITSTATUS (status);
  else if (WIFSIGNALED (status))
    *exit_status = 128 + WTERMSIG (status);
  else
    *exit_status = -1;

  return 0;
}
