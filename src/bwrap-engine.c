/* bubblewrap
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
 *
 */

#include "config.h"

#include <poll.h>
#include <sched.h>
#include <pwd.h>
#include <grp.h>
#include <ctype.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/eventfd.h>
#include <sys/fsuid.h>
#include <sys/signalfd.h>
#include <sys/capability.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

/* move_mount(2) has a glibc wrapper and <sys/mount.h> constants only since
 * glibc 2.36; the syscall and its flag are older (Linux 5.2). Calling it
 * directly builds on the oldest supported system (Ubuntu 22.04, glibc 2.35),
 * where <linux/mount.h> cannot be included beside <sys/mount.h>. */
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif
#include <fcntl.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <linux/filter.h>

#include "utils.h"
#include "network.h"
#include "bind-mount.h"
#include "bwrap-options.h"

#ifndef CLONE_NEWCGROUP
#define CLONE_NEWCGROUP 0x02000000 /* New cgroup namespace */
#endif

#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(expression) \
  (__extension__                                                              \
    ({ long int __result;                                                     \
       do __result = (long int) (expression);                                 \
       while (__result == -1L && errno == EINTR);                             \
       __result; }))
#endif

/* We limit the size of a tmpfs to half the architecture's address space,
 * to avoid hitting arbitrary limits in the kernel.
 * For example, on at least one x86_64 machine, the actual limit seems to be
 * 2^64 - 2^12. */
#define MAX_TMPFS_BYTES ((size_t) (SIZE_MAX >> 1))

/* Globals to avoid having to use getuid(), since the uid/gid changes during runtime */
static uid_t real_uid;
static gid_t real_gid;
static uid_t overflow_uid;
static gid_t overflow_gid;
static bool is_privileged; /* See acquire_privs() */
static const char *host_tty_dev;
static int proc_fd = -1;
static pid_t supervisor_pid = -1;

/* The supervisor keeps the read end, the sandbox the write end: once the
 * supervisor is gone there is no reader left and poll() on the write end
 * reports POLLERR, which is how a sandbox that has not armed PDEATHSIG yet
 * learns that nobody is left to take it down. */
static int supervisor_pipe[2] = { -1, -1 };

/* The sandbox we are setting up. The engine runs in a process dedicated to
 * it, so a single options object per process is all we need. */
static bwrap_options *opts;

typedef struct _NsInfo NsInfo;

struct _NsInfo {
  const char *name;
  bool       *do_unshare;
  ino_t       id;
};

static NsInfo ns_infos[] = {
  {"cgroup", NULL, 0},
  {"ipc",    NULL, 0},
  {"mnt",    NULL, 0},
  {"net",    NULL, 0},
  {"pid",    NULL, 0},
  /* user namespace info omitted because it
   * is not (yet) valid when we obtain the
   * namespace info (get un-shared later) */
  {"uts",    NULL, 0},
  {NULL,     NULL, 0}
};

static void
ns_infos_init (void)
{
  ns_infos[0].do_unshare = &opts->opt_unshare_cgroup;
  ns_infos[1].do_unshare = &opts->opt_unshare_ipc;
  ns_infos[3].do_unshare = &opts->opt_unshare_net;
  ns_infos[4].do_unshare = &opts->opt_unshare_pid;
  ns_infos[5].do_unshare = &opts->opt_unshare_uts;
}

/* Applies the environment operations recorded while parsing, in order */
static void
apply_env_ops (void)
{
  EnvOp *env_op;

  for (env_op = opts->env_ops; env_op != NULL; env_op = env_op->next)
    {
      switch (env_op->type)
        {
        case ENV_OP_CLEAR:
          xclearenv ();
          break;

        case ENV_OP_SET:
          xsetenv (env_op->name, env_op->value, 1);
          break;

        case ENV_OP_UNSET:
          xunsetenv (env_op->name);
          break;

        default:
          die ("Unknown environment operation %d", env_op->type);
        }
    }
}



enum {
  PRIV_SEP_OP_DONE,
  PRIV_SEP_OP_BIND_MOUNT,
  PRIV_SEP_OP_PROC_MOUNT,
  PRIV_SEP_OP_TMPFS_MOUNT,
  PRIV_SEP_OP_DEVPTS_MOUNT,
  PRIV_SEP_OP_MQUEUE_MOUNT,
  PRIV_SEP_OP_REMOUNT_RO_NO_RECURSIVE,
  PRIV_SEP_OP_SET_HOSTNAME,
};

typedef struct
{
  uint32_t op;
  uint32_t flags;
  uint32_t perms;
  size_t   size_arg;
  uint32_t arg1_offset;
  uint32_t arg2_offset;
} PrivSepOp;


static void
seccomp_programs_apply (void)
{
  SeccompProgram *program;

  for (program = opts->seccomp_programs; program != NULL; program = program->next)
    {
      if (prctl (PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program->program) != 0)
        {
          if (errno == EINVAL)
            die ("Unable to set up system call filtering as requested: "
                 "prctl(PR_SET_SECCOMP) reported EINVAL. "
                 "(Hint: this requires a kernel configured with "
                 "CONFIG_SECCOMP and CONFIG_SECCOMP_FILTER.)");

          die_with_error ("prctl(PR_SET_SECCOMP)");
        }
    }
}


/* The pid of the process that created us, when it matters: the kernel
 * delivers PR_SET_PDEATHSIG only for a parent that is still alive at the
 * moment it is armed. A supervisor that was killed before the sandbox got
 * that far would never be heard of again, and the sandbox would run on as
 * an orphan, so every place that arms the signal also checks that the
 * parent is still the one we started with. */
static pid_t expected_parent = -1;

/* A descriptor whose other end only the supervisor holds: the write end of
 * the pipe the sandbox reports on. Once the supervisor is gone there is no
 * reader left and poll() reports POLLERR on it. Unlike getppid(), this
 * works inside a new pid namespace, where the parent is not visible. */
static int parent_probe_fd = -1;

static void
die_if_parent_is_gone (void)
{
  if (!opts->opt_die_with_parent)
    return;

  if (parent_probe_fd != -1)
    {
      struct pollfd pfd = { .fd = parent_probe_fd, .events = 0, .revents = 0 };

      if (poll (&pfd, 1, 0) > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
        _exit (1);

      return;
    }

  /* No descriptor to ask: fall back to the pid, which is only meaningful
   * when our parent is in our own pid namespace. */
  if (expected_parent != -1 && getpid () != 1 && getppid () != expected_parent)
    _exit (1);
}

/* If --die-with-parent was specified, use PDEATHSIG to ensure SIGKILL
 * is sent to the current process when our parent dies.
 */
static void
handle_die_with_parent (void)
{
  if (!opts->opt_die_with_parent)
    return;

  if (prctl (PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
    die_with_error ("prctl");

  die_if_parent_is_gone ();
}

static void
block_sigchild (void)
{
  sigset_t mask;
  int status;

  sigemptyset (&mask);
  sigaddset (&mask, SIGCHLD);

  if (sigprocmask (SIG_BLOCK, &mask, NULL) == -1)
    die_with_error ("sigprocmask");

  /* Reap any outstanding zombies that we may have inherited */
  while (waitpid (-1, &status, WNOHANG) > 0)
    ;
}

static void
unblock_sigchild (void)
{
  sigset_t mask;

  sigemptyset (&mask);
  sigaddset (&mask, SIGCHLD);

  if (sigprocmask (SIG_UNBLOCK, &mask, NULL) == -1)
    die_with_error ("sigprocmask");
}

/* Closes all fd:s except 0,1,2 and the passed in array of extra fds */
static int
close_extra_fds (void *data, int fd)
{
  int *extra_fds = (int *) data;
  int i;

  for (i = 0; extra_fds[i] != -1; i++)
    if (fd == extra_fds[i])
      return 0;

  if (fd <= 2)
    return 0;

  close (fd);
  return 0;
}

static int
propagate_exit_status (int status)
{
  if (WIFEXITED (status))
    return WEXITSTATUS (status);

  /* The process died of a signal, we can't really report that, but we
   * can at least be bash-compatible. The bash manpage says:
   *   The return value of a simple command is its
   *   exit status, or 128+n if the command is
   *   terminated by signal n.
   */
  if (WIFSIGNALED (status))
    return 128 + WTERMSIG (status);

  /* Weird? */
  return 255;
}

/* A child in a nested PID namespace can be reparented to the outer
 * namespace's init, bypassing our subreaper. Keep each parent in the
 * fork chain alive to relay the status back to the supervisor. */
static void
fork_pidns_child (void)
{
  int dont_close[] = { -1 };
  int status;
  pid_t child = fork ();

  if (child < 0)
    die_with_error ("Can't fork for --pidns");

  if (child == 0)
    {
      handle_die_with_parent ();
      return;
    }

  fdwalk (proc_fd, close_extra_fds, dont_close);
  if (TEMP_FAILURE_RETRY (waitpid (child, &status, 0)) < 0)
    die_with_error ("Can't wait for --pidns child");

  _exit (propagate_exit_status (status));
}

static void
dump_info (int fd, const char *output, bool exit_on_error)
{
  size_t len = strlen (output);
  if (write_to_fd (fd, output, len))
    {
      if (exit_on_error)
        die_with_error ("Write to info_fd");
    }
}

static void
report_child_exit_status (int exitc, int setup_finished_fd)
{
  ssize_t s;
  char data[2];
  cleanup_free char *output = NULL;
  if (opts->opt_json_status_fd == -1 || setup_finished_fd == -1)
    return;

  s = TEMP_FAILURE_RETRY (read (setup_finished_fd, data, sizeof data));
  if (s == -1 && errno != EAGAIN)
    die_with_error ("read eventfd");
  if (s != 1) // Is 0 if pipe closed before exec, is 2 if closed after exec.
    return;

  output = xasprintf ("{ \"exit-code\": %i }\n", exitc);
  dump_info (opts->opt_json_status_fd, output, FALSE);
  close (opts->opt_json_status_fd);
  opts->opt_json_status_fd = -1;
  close (setup_finished_fd);
}

/* This stays around for as long as the initial process in the app does
 * and when that exits it exits, propagating the exit status. We do this
 * by having pid 1 in the sandbox detect this exit and tell the monitor
 * the exit status via a eventfd. We also track the exit of the sandbox
 * pid 1 via a signalfd for SIGCHLD, and exit with an error in this case.
 * This is to catch e.g. problems during setup. */
static int
monitor_child (int event_fd, pid_t wait_pid, int setup_finished_fd)
{
  int res;
  uint64_t val;
  ssize_t s;
  int signal_fd;
  sigset_t mask;
  struct pollfd fds[3];
  int num_fds;
  int liveness_index = -1;
  struct signalfd_siginfo fdsi;
  int dont_close[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
  unsigned int j = 0;
  int exitc;
  pid_t died_pid;
  int died_status;

  /* Close all extra fds in the monitoring process.
     Any passed in fds have been passed on to the child anyway. */
  if (event_fd != -1)
    dont_close[j++] = event_fd;
  if (opts->opt_json_status_fd != -1)
    dont_close[j++] = opts->opt_json_status_fd;
  if (setup_finished_fd != -1)
    dont_close[j++] = setup_finished_fd;
  if (opts->liveness_fd != -1)
    dont_close[j++] = opts->liveness_fd;
  if (supervisor_pipe[0] != -1)
    dont_close[j++] = supervisor_pipe[0];
  assert (j < sizeof(dont_close)/sizeof(*dont_close));
  fdwalk (proc_fd, close_extra_fds, dont_close);

  sigemptyset (&mask);
  sigaddset (&mask, SIGCHLD);

  signal_fd = signalfd (-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
  if (signal_fd == -1)
    die_with_error ("Can't create signalfd");

  num_fds = 1;
  fds[0].fd = signal_fd;
  fds[0].events = POLLIN;
  if (event_fd != -1)
    {
      fds[1].fd = event_fd;
      fds[1].events = POLLIN;
      num_fds++;
    }
  if (opts->liveness_fd != -1)
    {
      /* The descriptor of the process that started this sandbox: readable
       * or hung up once that process is gone. */
      liveness_index = num_fds;
      fds[num_fds].fd = opts->liveness_fd;
      fds[num_fds].events = POLLIN;
      num_fds++;
    }

  while (1)
    {
      int i;

      for (i = 0; i < num_fds; i++)
        fds[i].revents = 0;
      res = poll (fds, num_fds, -1);
      if (res == -1 && errno != EINTR)
        die_with_error ("poll");

      /* Always read from the eventfd first, if pid 2 died then pid 1 often
       * dies too, and we could race, reporting that first and we'd lose
       * the real exit status. */
      if (event_fd != -1)
        {
          s = read (event_fd, &val, 8);
          if (s == -1 && errno != EINTR && errno != EAGAIN)
            die_with_error ("read eventfd");
          else if (s == 8)
            {
              exitc = (int) val - 1;
              report_child_exit_status (exitc, setup_finished_fd);
              return exitc;
            }
        }

      /* The process that started this sandbox is gone: take the sandbox
       * down with it. The sandbox has PR_SET_PDEATHSIG relative to this
       * monitor, so it dies as soon as we exit; killing it here makes that
       * independent of the order of the two events. */
      if (liveness_index != -1 && fds[liveness_index].revents != 0)
        {
          kill (wait_pid, SIGKILL);
          return 128 + SIGKILL;
        }

      /* We need to read the signal_fd, or it will keep polling as read,
       * however we ignore the details as we get them from waitpid
       * below anyway */
      s = read (signal_fd, &fdsi, sizeof (struct signalfd_siginfo));
      if (s == -1 && errno != EINTR && errno != EAGAIN)
        die_with_error ("read signalfd");

      /* We may actually get several sigchld compressed into one
         SIGCHLD, so we have to handle all of them. */
      while ((died_pid = waitpid (-1, &died_status, WNOHANG)) > 0)
        {
          /* We may be getting sigchild from other children too. For instance if
             someone created a child process, and then exec:ed bubblewrap. Ignore them */
          if (died_pid == wait_pid)
            {
              exitc = propagate_exit_status (died_status);
              report_child_exit_status (exitc, setup_finished_fd);
              return exitc;
            }
        }
    }

  die ("Should not be reached");

  return 0;
}

/* This is pid 1 in the app sandbox. It is needed because we're using
 * pid namespaces, and someone has to reap zombies in it. We also detect
 * when the initial process (pid 2) dies and report its exit status to
 * the monitor so that it can return it to the original spawner.
 *
 * When there are no other processes in the sandbox the wait will return
 * ECHILD, and we then exit pid 1 to clean up the sandbox. */
static int
do_init (int event_fd, pid_t initial_pid)
{
  int initial_exit_status = 1;
  LockFile *lock;

  for (lock = opts->lock_files; lock != NULL; lock = lock->next)
    {
      int fd = open (lock->path, O_RDONLY | O_CLOEXEC);
      if (fd == -1)
        die_with_error ("Unable to open lock file %s", lock->path);

      struct flock l = {
        .l_type = F_RDLCK,
        .l_whence = SEEK_SET,
        .l_start = 0,
        .l_len = 0
      };

      if (fcntl (fd, F_SETLK, &l) < 0)
        die_with_error ("Unable to lock file %s", lock->path);

      /* Keep fd open to hang on to lock */
      lock->fd = fd;
    }

  /* Optionally bind our lifecycle to that of the caller */
  handle_die_with_parent ();

  /* The check has run; the descriptor has no business in the sandbox. */
  if (parent_probe_fd != -1)
    {
      close (parent_probe_fd);
      parent_probe_fd = -1;
    }

  seccomp_programs_apply ();

  while (TRUE)
    {
      pid_t child;
      int status;

      child = wait (&status);
      if (child == initial_pid)
        {
          initial_exit_status = propagate_exit_status (status);

          if(event_fd != -1)
            {
              uint64_t val;
              int res UNUSED;

              val = initial_exit_status + 1;
              res = write (event_fd, &val, 8);
              /* Ignore res, if e.g. the parent died and closed event_fd
                 we don't want to error out here */
            }
        }

      if (child == -1 && errno != EINTR)
        {
          if (errno != ECHILD)
            die_with_error ("init wait()");
          break;
        }
    }

  /* Close FDs. */
  for (lock = opts->lock_files; lock != NULL; lock = lock->next)
    {
      if (lock->fd >= 0)
        {
          close (lock->fd);
          lock->fd = -1;
        }
    }

  return initial_exit_status;
}

#define CAP_TO_MASK_0(x) (1L << ((x) & 31))
#define CAP_TO_MASK_1(x) CAP_TO_MASK_0(x - 32)


/* low 32bit caps needed */
/* CAP_SYS_PTRACE is needed to dereference the symlinks in /proc/<pid>/ns/, see namespaces(7) */
#define REQUIRED_CAPS_0 (CAP_TO_MASK_0 (CAP_SYS_ADMIN) | CAP_TO_MASK_0 (CAP_SYS_CHROOT) | CAP_TO_MASK_0 (CAP_NET_ADMIN) | CAP_TO_MASK_0 (CAP_SETUID) | CAP_TO_MASK_0 (CAP_SETGID) | CAP_TO_MASK_0 (CAP_SYS_PTRACE))
/* high 32bit caps needed */
#define REQUIRED_CAPS_1 0

static void
set_required_caps (void)
{
  struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
  struct __user_cap_data_struct data[2] = { { 0 } };

  /* Drop all non-require capabilities */
  data[0].effective = REQUIRED_CAPS_0;
  data[0].permitted = REQUIRED_CAPS_0;
  data[0].inheritable = 0;
  data[1].effective = REQUIRED_CAPS_1;
  data[1].permitted = REQUIRED_CAPS_1;
  data[1].inheritable = 0;
  if (capset (&hdr, data) < 0)
    die_with_error ("capset failed");
}

static void
drop_all_caps (bool keep_requested_caps)
{
  struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
  struct __user_cap_data_struct data[2] = { { 0 } };

  if (keep_requested_caps)
    {
      /* Avoid calling capset() unless we need to; currently
       * systemd-nspawn at least is known to install a seccomp
       * policy denying capset() for dubious reasons.
       * <https://github.com/projectatomic/bubblewrap/pull/122>
       */
      if (!opts->opt_cap_add_or_drop_used && real_uid == 0)
        {
          assert (!is_privileged);
          return;
        }
      data[0].effective = opts->requested_caps[0];
      data[0].permitted = opts->requested_caps[0];
      data[0].inheritable = opts->requested_caps[0];
      data[1].effective = opts->requested_caps[1];
      data[1].permitted = opts->requested_caps[1];
      data[1].inheritable = opts->requested_caps[1];
    }

  if (capset (&hdr, data) < 0)
    {
      /* While the above logic ensures we don't call capset() for the primary
       * process unless configured to do so, we still try to drop privileges for
       * the init process unconditionally. Since due to the systemd seccomp
       * filter that will fail, let's just ignore it.
       */
      if (errno == EPERM && real_uid == 0 && !is_privileged)
        return;
      else
        die_with_error ("capset failed");
    }
}

static bool
has_caps (void)
{
  struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
  struct __user_cap_data_struct data[2] = { { 0 } };

  if (capget (&hdr, data)  < 0)
    die_with_error ("capget failed");

  return data[0].permitted != 0 || data[1].permitted != 0;
}

/* Most of the code here is used both to add caps to the ambient capabilities
 * and drop caps from the bounding set.  Handle both cases here and add
 * drop_cap_bounding_set/set_ambient_capabilities wrappers to facilitate its usage.
 */
static void
prctl_caps (uint32_t *caps, bool do_cap_bounding, bool do_set_ambient)
{
  unsigned long cap;

  /* We ignore both EINVAL and EPERM, as we are actually relying
   * on PR_SET_NO_NEW_PRIVS to ensure the right capabilities are
   * available.  EPERM in particular can happen with old, buggy
   * kernels.  See:
   *  https://github.com/projectatomic/bubblewrap/pull/175#issuecomment-278051373
   *  https://git.kernel.org/cgit/linux/kernel/git/torvalds/linux.git/commit/security/commoncap.c?id=160da84dbb39443fdade7151bc63a88f8e953077
   */
  for (cap = 0; cap <= CAP_LAST_CAP; cap++)
    {
      bool keep = FALSE;
      if (cap < 32)
        {
          if (CAP_TO_MASK_0 (cap) & caps[0])
            keep = TRUE;
        }
      else
        {
          if (CAP_TO_MASK_1 (cap) & caps[1])
            keep = TRUE;
        }

      if (keep && do_set_ambient)
        {
#ifdef PR_CAP_AMBIENT
          int res = prctl (PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, cap, 0, 0);
          if (res == -1 && !(errno == EINVAL || errno == EPERM))
            die_with_error ("Adding ambient capability %ld", cap);
#else
          /* We ignore the EINVAL that results from not having PR_CAP_AMBIENT
           * in the current kernel at runtime, so also ignore not having it
           * in the current kernel headers at compile-time */
#endif
        }

      if (!keep && do_cap_bounding)
        {
          int res = prctl (PR_CAPBSET_DROP, cap, 0, 0, 0);
          if (res == -1 && !(errno == EINVAL || errno == EPERM))
            die_with_error ("Dropping capability %ld from bounds", cap);
        }
    }
}

static void
drop_cap_bounding_set (bool drop_all)
{
  if (!drop_all)
    prctl_caps (opts->requested_caps, TRUE, FALSE);
  else
    {
      uint32_t no_caps[2] = {0, 0};
      prctl_caps (no_caps, TRUE, FALSE);
    }
}

static void
set_ambient_capabilities (void)
{
  if (is_privileged)
    return;
  prctl_caps (opts->requested_caps, FALSE, TRUE);
}

/* This acquires the privileges that the bwrap will need it to work.
 * If bwrap is not setuid, then this does nothing, and it relies on
 * unprivileged user namespaces to be used. This case is
 * "is_privileged = FALSE".
 *
 * If bwrap is setuid, then we do things in phases.
 * The first part is run as euid 0, but with fsuid as the real user.
 * The second part, inside the child, is run as the real user but with
 * capabilities.
 * And finally we drop all capabilities.
 * The reason for the above dance is to avoid having the setup phase
 * being able to read files the user can't, while at the same time
 * working around various kernel issues. See below for details.
 */
static void
acquire_privs (void)
{
  uid_t euid, new_fsuid;

  euid = geteuid ();

  /* Are we setuid ? */
  if (real_uid != euid)
    {
      if (euid != 0)
        die ("Unexpected setuid user %d, should be 0", euid);

      is_privileged = TRUE;
      /* We want to keep running as euid=0 until at the clone()
       * operation because doing so will make the user namespace be
       * owned by root, which makes it not ptrace:able by the user as
       * it otherwise would be. After that we will run fully as the
       * user, which is necessary e.g. to be able to read from a fuse
       * mount from the user.
       *
       * However, we don't want to accidentally mis-use euid=0 for
       * escalated filesystem access before the clone(), so we set
       * fsuid to the uid.
       */
      if (setfsuid (real_uid) < 0)
        die_with_error ("Unable to set fsuid");

      /* setfsuid can't properly report errors, check that it worked (as per manpage) */
      new_fsuid = setfsuid (-1);
      if (new_fsuid != real_uid)
        die ("Unable to set fsuid (was %d)", (int)new_fsuid);

      /* We never need capabilities after execve(), so lets drop everything from the bounding set */
      drop_cap_bounding_set (TRUE);

      /* Keep only the required capabilities for setup */
      set_required_caps ();
    }
  else if (real_uid != 0 && has_caps ())
    {
      /* We have some capabilities in the non-setuid case, which should not happen.
         Probably caused by the binary being setcap instead of setuid which we
         don't support anymore */
      die ("Unexpected capabilities but not setuid, old file caps config?");
    }
  else if (real_uid == 0)
    {
      /* If our uid is 0, default to inheriting all caps; the caller
       * can drop them via --cap-drop.  This is used by at least rpm-ostree.
       * Note this needs to happen before the argument parsing of --cap-drop.
       */
      struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
      struct __user_cap_data_struct data[2] = { { 0 } };

      if (capget (&hdr, data) < 0)
        die_with_error ("capget (for uid == 0) failed");

      opts->requested_caps[0] = data[0].effective;
      opts->requested_caps[1] = data[1].effective;
    }

  /* Else, we try unprivileged user namespaces */
}

/* This is called once we're inside the namespace */
static void
switch_to_user_with_privs (void)
{
  /* If we're in a new user namespace, we got back the bounding set, clear it again */
  if (opts->opt_unshare_user || opts->opt_userns_fd != -1)
    drop_cap_bounding_set (FALSE);

  /* If we switched to a new user namespace it may allow other uids/gids, so switch to the target one */
  if (opts->opt_userns_fd != -1)
    {
      if (opts->opt_sandbox_uid != real_uid && setuid (opts->opt_sandbox_uid) < 0)
        die_with_error ("unable to switch to uid %d", opts->opt_sandbox_uid);

      if (opts->opt_sandbox_gid != real_gid && setgid (opts->opt_sandbox_gid) < 0)
        die_with_error ("unable to switch to gid %d", opts->opt_sandbox_gid);
    }

  if (!is_privileged)
    return;

  /* Tell kernel not clear capabilities when later dropping root uid */
  if (prctl (PR_SET_KEEPCAPS, 1, 0, 0, 0) < 0)
    die_with_error ("prctl(PR_SET_KEEPCAPS) failed");

  if (setuid (opts->opt_sandbox_uid) < 0)
    die_with_error ("unable to drop root uid");

  /* Regain effective required capabilities from permitted */
  set_required_caps ();
}

/* Call setuid() and use capset() to adjust capabilities */
static void
drop_privs (bool keep_requested_caps,
            bool already_changed_uid)
{
  assert (!keep_requested_caps || !is_privileged);
  /* Drop root uid */
  if (is_privileged && !already_changed_uid &&
      setuid (opts->opt_sandbox_uid) < 0)
    die_with_error ("unable to drop root uid");

  drop_all_caps (keep_requested_caps);

  /* We don't have any privs now, so mark us dumpable which makes /proc/self be owned by the user instead of root */
  if (prctl (PR_SET_DUMPABLE, 1, 0, 0, 0) != 0)
    die_with_error ("can't set dumpable");
}

/* The most symlinks one path may traverse, as the kernel's MAXSYMLINKS. */
#define MAX_SETUP_SYMLINKS 40

/* Resolve PATH, a path in the sandbox, to where it is during setup.
 *
 * Setup runs in the base tmpfs, where the new root is /newroot and the
 * host's root is /oldroot. Handing "/newroot/PATH" to the kernel would let
 * a "..", an absolute symlink, or a symlink an earlier --symlink created
 * resolve against the base tmpfs and so reach /oldroot: --chmod, --dir and
 * --symlink would change the host. Here every symlink found is read and
 * interpreted with /newroot as its root, and ".." stops at /newroot, the
 * way the path resolves once the sandbox runs. Every component is looked
 * up, also after one that does not exist: a ".." can climb back out of a
 * missing directory into an existing one, where a symlink must be read
 * again. The result is "/newroot/" followed by a path whose existing
 * components are not symlinks; the components that do not exist yet are
 * kept, ".." among them applied lexically, for the caller to create. An
 * empty symlink resolves to nothing (ENOENT), as in the kernel. FOLLOW_LAST
 * says whether a symlink
 * in the last component is followed: every operation acts on its target
 * except --symlink, which creates the link itself.
 *
 * Returns NULL with errno set on failure. */
static char *
resolve_newroot_path (const char *path,
                      bool        follow_last)
{
  cleanup_free char *resolved = xstrdup ("");
  cleanup_free char *pending = xstrdup (path);
  size_t pos = 0;
  int links = 0;

  for (;;)
    {
      cleanup_free char *component = NULL;
      cleanup_free char *next = NULL;
      const char *rest;
      size_t len;

      while (pending[pos] == '/')
        pos++;
      if (pending[pos] == '\0')
        break;

      len = strcspn (pending + pos, "/");
      component = xcalloc (len + 1);
      memcpy (component, pending + pos, len);
      pos += len;
      rest = pending + pos;

      if (strcmp (component, ".") == 0)
        continue;

      if (strcmp (component, "..") == 0)
        {
          char *slash = strrchr (resolved, '/');

          if (slash != NULL)
            *slash = '\0';
          continue;
        }

      next = strconcat3 (resolved, "/", component);

      {
        cleanup_free char *location = strconcat ("/newroot", next);
        bool last = rest[strspn (rest, "/")] == '\0';
        struct stat st;

        if (lstat (location, &st) != 0)
          {
            /* Not there (yet): kept for the caller to create. */
            if (errno != ENOENT && errno != ENOTDIR)
              return NULL;
          }
        else if (S_ISLNK (st.st_mode) && (follow_last || !last))
          {
            cleanup_free char *target = NULL;
            char *expanded;

            if (++links > MAX_SETUP_SYMLINKS)
              {
                errno = ELOOP;
                return NULL;
              }

            target = readlink_malloc (location);
            if (target == NULL)
              return NULL;

            if (target[0] == '\0')
              {
                errno = ENOENT;
                return NULL;
              }

            if (target[0] == '/')
              resolved[0] = '\0';

            expanded = strconcat (target, rest);
            free (pending);
            pending = expanded;
            pos = 0;
            continue;
          }
      }

      free (resolved);
      resolved = steal_pointer (&next);
    }

  return strconcat ("/newroot/", resolved[0] == '/' ? resolved + 1 : resolved);
}

static void
write_uid_gid_map (uid_t sandbox_uid,
                   uid_t parent_uid,
                   uid_t sandbox_gid,
                   uid_t parent_gid,
                   pid_t pid,
                   bool  deny_groups,
                   bool  map_root)
{
  cleanup_free char *uid_map = NULL;
  cleanup_free char *gid_map = NULL;
  cleanup_free char *dir = NULL;
  cleanup_fd int dir_fd = -1;
  uid_t old_fsuid = (uid_t)-1;

  if (pid == -1)
    dir = xstrdup ("self");
  else
    dir = xasprintf ("%d", pid);

  dir_fd = openat (proc_fd, dir, O_PATH);
  if (dir_fd < 0)
    die_with_error ("open /proc/%s failed", dir);

  if (map_root && parent_uid != 0 && sandbox_uid != 0)
    uid_map = xasprintf ("0 %d 1\n"
                         "%d %d 1\n", overflow_uid, sandbox_uid, parent_uid);
  else
    uid_map = xasprintf ("%d %d 1\n", sandbox_uid, parent_uid);

  if (map_root && parent_gid != 0 && sandbox_gid != 0)
    gid_map = xasprintf ("0 %d 1\n"
                         "%d %d 1\n", overflow_gid, sandbox_gid, parent_gid);
  else
    gid_map = xasprintf ("%d %d 1\n", sandbox_gid, parent_gid);

  /* We have to be root to be allowed to write to the uid map
   * for setuid apps, so temporary set fsuid to 0 */
  if (is_privileged)
    old_fsuid = setfsuid (0);

  if (write_file_at (dir_fd, "uid_map", uid_map) != 0)
    die_with_error ("setting up uid map");

  if (deny_groups &&
      write_file_at (dir_fd, "setgroups", "deny\n") != 0)
    {
      /* If /proc/[pid]/setgroups does not exist, assume we are
       * running a linux kernel < 3.19, i.e. we live with the
       * vulnerability known as CVE-2014-8989 in older kernels
       * where setgroups does not exist.
       */
      if (errno != ENOENT)
        die_with_error ("error writing to setgroups");
    }

  if (write_file_at (dir_fd, "gid_map", gid_map) != 0)
    die_with_error ("setting up gid map");

  if (is_privileged)
    {
      setfsuid (old_fsuid);
      if ((uid_t) setfsuid (-1) != real_uid)
        die ("Unable to re-set fsuid");
    }
}

static void
privileged_op (int         privileged_op_socket,
               uint32_t    op,
               uint32_t    flags,
               uint32_t    perms,
               size_t      size_arg,
               const char *arg1,
               const char *arg2)
{
  bind_mount_result bind_result;
  char *failing_path = NULL;

  if (privileged_op_socket != -1)
    {
      uint32_t buffer[2048];  /* 8k, but is int32 to guarantee nice alignment */
      PrivSepOp *op_buffer = (PrivSepOp *) buffer;
      size_t buffer_size = sizeof (PrivSepOp);
      uint32_t arg1_offset = 0, arg2_offset = 0;

      /* We're unprivileged, send this request to the privileged part */

      if (arg1 != NULL)
        {
          arg1_offset = buffer_size;
          buffer_size += strlen (arg1) + 1;
        }
      if (arg2 != NULL)
        {
          arg2_offset = buffer_size;
          buffer_size += strlen (arg2) + 1;
        }

      if (buffer_size >= sizeof (buffer))
        die ("privilege separation operation to large");

      op_buffer->op = op;
      op_buffer->flags = flags;
      op_buffer->perms = perms;
      op_buffer->size_arg = size_arg;
      op_buffer->arg1_offset = arg1_offset;
      op_buffer->arg2_offset = arg2_offset;
      if (arg1 != NULL)
        strcpy ((char *) buffer + arg1_offset, arg1);
      if (arg2 != NULL)
        strcpy ((char *) buffer + arg2_offset, arg2);

      if (write (privileged_op_socket, buffer, buffer_size) != (ssize_t)buffer_size)
        die ("Can't write to privileged_op_socket");

      if (read (privileged_op_socket, buffer, 1) != 1)
        die ("Can't read from privileged_op_socket");

      return;
    }

  /*
   * This runs a privileged request for the unprivileged setup
   * code. Note that since the setup code is unprivileged it is not as
   * trusted, so we need to verify that all requests only affect the
   * child namespace as set up by the privileged parts of the setup,
   * and that all the code is very careful about handling input.
   *
   * This means:
   *  * Bind mounts are safe, since we always use filesystem namespace. They
   *     must be recursive though, as otherwise you can use a non-recursive bind
   *     mount to access an otherwise over-mounted mountpoint.
   *  * Mounting proc, tmpfs, mqueue, devpts in the child namespace is assumed to
   *    be safe.
   *  * Remounting RO (even non-recursive) is safe because it decreases privileges.
   *  * sethostname() is safe only if we set up a UTS namespace
   */
  switch (op)
    {
    case PRIV_SEP_OP_DONE:
      break;

    case PRIV_SEP_OP_REMOUNT_RO_NO_RECURSIVE:
      bind_result = bind_mount (proc_fd, NULL, arg2, BIND_READONLY, &failing_path);

      if (bind_result != BIND_MOUNT_SUCCESS)
        die_with_bind_result (bind_result, errno, failing_path,
                              "Can't remount readonly on %s", arg2);

      assert (failing_path == NULL);    /* otherwise we would have died */
      break;

    case PRIV_SEP_OP_BIND_MOUNT:
      /* We always bind directories recursively, otherwise this would let us
         access files that are otherwise covered on the host */
      bind_result = bind_mount (proc_fd, arg1, arg2, BIND_RECURSIVE | flags, &failing_path);

      if (bind_result != BIND_MOUNT_SUCCESS)
        die_with_bind_result (bind_result, errno, failing_path,
                              "Can't bind mount %s on %s", arg1, arg2);

      assert (failing_path == NULL);    /* otherwise we would have died */
      break;

    case PRIV_SEP_OP_PROC_MOUNT:
      if (mount ("proc", arg1, "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0)
        die_with_error ("Can't mount proc on %s", arg1);
      break;

    case PRIV_SEP_OP_TMPFS_MOUNT:
      {
        cleanup_free char *mode = NULL;

        /* This check should be unnecessary since we checked this when parsing
         * the --size option as well. However, better be safe than sorry. */
        if (size_arg > MAX_TMPFS_BYTES)
          die_with_error ("Specified tmpfs size too large (%zu > %zu)", size_arg, MAX_TMPFS_BYTES);

        if (size_arg != 0)
          mode = xasprintf ("mode=%#o,size=%zu", perms, size_arg);
        else
          mode = xasprintf ("mode=%#o", perms);

        cleanup_free char *opt = label_mount (mode, opts->opt_file_label);
        if (mount ("tmpfs", arg1, "tmpfs", MS_NOSUID | MS_NODEV, opt) != 0)
          die_with_error ("Can't mount tmpfs on %s", arg1);
        break;
      }

    case PRIV_SEP_OP_DEVPTS_MOUNT:
      if (mount ("devpts", arg1, "devpts", MS_NOSUID | MS_NOEXEC,
                 "newinstance,ptmxmode=0666,mode=620") != 0)
        die_with_error ("Can't mount devpts on %s", arg1);
      break;

    case PRIV_SEP_OP_MQUEUE_MOUNT:
      if (mount ("mqueue", arg1, "mqueue", 0, NULL) != 0)
        die_with_error ("Can't mount mqueue on %s", arg1);
      break;

    case PRIV_SEP_OP_SET_HOSTNAME:
      /* This is checked at the start, but lets verify it here in case
         something manages to send hacked priv-sep operation requests. */
      if (!opts->opt_unshare_uts)
        die ("Refusing to set hostname in original namespace");
      if (sethostname (arg1, strlen(arg1)) != 0)
        die_with_error ("Can't set hostname to %s", arg1);
      break;

    default:
      die ("Unexpected privileged op %d", op);
    }
}

/* This is run unprivileged in the child namespace but can request
 * some privileged operations (also in the child namespace) via the
 * privileged_op_socket.
 */

/* Attaches the layer descriptors and mounts the overlay file system that
 * becomes the root of the sandbox.
 *
 * The layers are attached next to /newroot, not inside it: an overlay
 * lowerdir must stay reachable, and everything under /newroot would be
 * shadowed by the overlay itself. They disappear together with the base
 * tmpfs when the sandbox pivots into /newroot. */
static void
setup_rootfs_layers (void)
{
  cleanup_free char *options = NULL;
  size_t used = 0;
  size_t i;

  if (mkdir ("layers", 0755) != 0)
    die_with_error ("Creating the layers directory failed");

  for (i = 0; i < opts->n_layers; i++)
    {
      char path[64];

      snprintf (path, sizeof (path), "layers/%zu", i);
      if (mkdir (path, 0755) != 0)
        die_with_error ("Creating %s failed", path);

      if (syscall (SYS_move_mount, opts->layer_fds[i], "", AT_FDCWD, path,
                   MOVE_MOUNT_F_EMPTY_PATH) != 0)
        die_with_error ("Can't attach layer %zu", i);

      close (opts->layer_fds[i]);
      opts->layer_fds[i] = -1;
    }

  if (mkdir ("writable", 0755) != 0)
    die_with_error ("Creating the writable directory failed");

  if (opts->writable_dir != NULL)
    {
      cleanup_free char *source = get_oldroot_path (opts->writable_dir);

      if (mount (source, "writable", NULL,
                 MS_SILENT | MS_MGC_VAL | MS_BIND | MS_REC, NULL) != 0)
        die_with_error ("Can't bind the writable directory %s", opts->writable_dir);
    }
  else if (mount ("tmpfs", "writable", "tmpfs", MS_NODEV | MS_NOSUID, NULL) != 0)
    {
      die_with_error ("Can't mount the writable layer");
    }

  /* A directory kept with --writable is reused from one sandbox to
   * the next, so the two directories may already be there. */
  if ((mkdir ("writable/upper", 0755) != 0 && errno != EEXIST) ||
      (mkdir ("writable/work", 0755) != 0 && errno != EEXIST))
    die_with_error ("Creating the writable layer failed");

  options = xcalloc (1);
  for (i = 0; i < opts->n_layers; i++)
    {
      size_t need = used + 128;

      options = xrealloc (options, need);
      used += (size_t) snprintf (options + used, need - used, "%slayers/%zu",
                                 i > 0 ? ":" : "lowerdir=", i);
    }

  {
    size_t need = used + 128;

    options = xrealloc (options, need);
    used += (size_t) snprintf (options + used, need - used,
                               ",upperdir=writable/upper,workdir=writable/work");
  }

  if (mount ("overlay", "newroot", "overlay", MS_SILENT, options) != 0)
    die_with_error ("Can't mount the layer file system on /newroot");
}

static void
setup_newroot (bool unshare_pid,
               int  privileged_op_socket)
{
  SetupOp *op;

  for (op = opts->ops; op != NULL; op = op->next)
    {
      cleanup_free char *source = NULL;
      cleanup_free char *dest = NULL;
      int source_mode = 0;
      unsigned int i;

      if (op->flags & SOURCE_MISSING)
        continue; /* A -try bind whose source does not exist */

      if (op->source &&
          op->type != SETUP_MAKE_SYMLINK)
        {
          source = get_oldroot_path (op->source);
          source_mode = get_file_mode (source);
          if (source_mode < 0)
            {
              if (op->flags & ALLOW_NOTEXIST && errno == ENOENT)
                continue; /* Ignore and move on */
              die_with_error("Can't get type of source %s", op->source);
            }
        }

      /* The hostname operation keeps its name in dest; it is not a path. */
      if (op->dest && op->type != SETUP_SET_HOSTNAME)
        {
          dest = resolve_newroot_path (op->dest, op->type != SETUP_MAKE_SYMLINK);
          if (dest == NULL)
            die_with_error ("Can't resolve %s in the sandbox", op->dest);
        }

      if (dest != NULL &&
          (op->flags & NO_CREATE_DEST) == 0)
        {
          unsigned parent_mode = 0755;

          /* If we're creating a file that is inaccessible by the owning group,
           * try to achieve least-astonishment by creating parents also
           * inaccessible by that group. */
          if (op->perms >= 0 &&
              (op->perms & 0070) == 0)
            parent_mode &= ~0050U;

          /* The same, but for users other than the owner and group. */
          if (op->perms >= 0 &&
              (op->perms & 0007) == 0)
            parent_mode &= ~0005U;

          if (mkdir_with_parents (dest, parent_mode, FALSE) != 0)
            die_with_error ("Can't mkdir parents for %s", op->dest);
        }

      switch (op->type)
        {
        case SETUP_RO_BIND_MOUNT:
        case SETUP_DEV_BIND_MOUNT:
        case SETUP_BIND_MOUNT:
          if (source_mode == S_IFDIR)
            {
              if (ensure_dir (dest, 0755) != 0)
                die_with_error ("Can't mkdir %s", op->dest);
            }
          else if (ensure_file (dest, 0444) != 0)
            die_with_error ("Can't create file at %s", op->dest);

          privileged_op (privileged_op_socket,
                         PRIV_SEP_OP_BIND_MOUNT,
                         (op->type == SETUP_RO_BIND_MOUNT ? BIND_READONLY : 0) |
                         (op->type == SETUP_DEV_BIND_MOUNT ? BIND_DEVICES : 0),
                         0, 0, source, dest);
          break;

        case SETUP_REMOUNT_RO_NO_RECURSIVE:
          privileged_op (privileged_op_socket,
                         PRIV_SEP_OP_REMOUNT_RO_NO_RECURSIVE, 0, 0, 0, NULL, dest);
          break;

        case SETUP_MOUNT_PROC:
          if (ensure_dir (dest, 0755) != 0)
            die_with_error ("Can't mkdir %s", op->dest);

          if (unshare_pid || opts->opt_pidns_fd != -1)
            {
              /* Our own procfs */
              privileged_op (privileged_op_socket,
                             PRIV_SEP_OP_PROC_MOUNT, 0, 0, 0,
                             dest, NULL);
            }
          else
            {
              /* Use system procfs, as we share pid namespace anyway */
              privileged_op (privileged_op_socket,
                             PRIV_SEP_OP_BIND_MOUNT, 0, 0, 0,
                             "oldroot/proc", dest);
            }

          /* There are a bunch of weird old subdirs of /proc that could potentially be
             problematic (for instance /proc/sysrq-trigger lets you shut down the machine
             if you have write access). We should not have access to these as a non-privileged
             user, but lets cover them anyway just to make sure */
          static const char * const cover_proc_dirs[] = { "sys", "sysrq-trigger", "irq", "bus" };
          for (i = 0; i < N_ELEMENTS (cover_proc_dirs); i++)
            {
              cleanup_free char *subdir = strconcat3 (dest, "/", cover_proc_dirs[i]);
              if (access (subdir, W_OK) < 0)
                {
                  /* The file is already read-only or doesn't exist.  */
                  if (errno == EACCES || errno == ENOENT || errno == EROFS)
                    continue;

                  die_with_error ("Can't access %s", subdir);
                }

              privileged_op (privileged_op_socket,
                             PRIV_SEP_OP_BIND_MOUNT, BIND_READONLY, 0, 0,
                             subdir, subdir);
            }

          break;

        case SETUP_MOUNT_DEV:
          if (ensure_dir (dest, 0755) != 0)
            die_with_error ("Can't mkdir %s", op->dest);

          privileged_op (privileged_op_socket,
                         PRIV_SEP_OP_TMPFS_MOUNT, 0, 0755, 0,
                         dest, NULL);

          static const char *const devnodes[] = { "null", "zero", "full", "random", "urandom", "tty" };
          for (i = 0; i < N_ELEMENTS (devnodes); i++)
            {
              cleanup_free char *node_dest = strconcat3 (dest, "/", devnodes[i]);
              cleanup_free char *node_src = strconcat ("/oldroot/dev/", devnodes[i]);
              if (create_file (node_dest, 0444, NULL) != 0)
                die_with_error ("Can't create file %s/%s", op->dest, devnodes[i]);
              privileged_op (privileged_op_socket,
                             PRIV_SEP_OP_BIND_MOUNT, BIND_DEVICES, 0, 0,
                             node_src, node_dest);
            }

          static const char *const stdionodes[] = { "stdin", "stdout", "stderr" };
          for (i = 0; i < N_ELEMENTS (stdionodes); i++)
            {
              cleanup_free char *target = xasprintf ("/proc/self/fd/%d", i);
              cleanup_free char *node_dest = strconcat3 (dest, "/", stdionodes[i]);
              if (symlink (target, node_dest) < 0)
                die_with_error ("Can't create symlink %s/%s", op->dest, stdionodes[i]);
            }

          /* /dev/fd and /dev/core - legacy, but both nspawn and docker do these */
          { cleanup_free char *dev_fd = strconcat (dest, "/fd");
            if (symlink ("/proc/self/fd", dev_fd) < 0)
              die_with_error ("Can't create symlink %s", dev_fd);
          }
          { cleanup_free char *dev_core = strconcat (dest, "/core");
            if (symlink ("/proc/kcore", dev_core) < 0)
              die_with_error ("Can't create symlink %s", dev_core);
          }

          {
            cleanup_free char *pts = strconcat (dest, "/pts");
            cleanup_free char *ptmx = strconcat (dest, "/ptmx");
            cleanup_free char *shm = strconcat (dest, "/shm");

            if (mkdir (shm, 0755) == -1)
              die_with_error ("Can't create %s/shm", op->dest);

            if (mkdir (pts, 0755) == -1)
              die_with_error ("Can't create %s/devpts", op->dest);
            privileged_op (privileged_op_socket,
                           PRIV_SEP_OP_DEVPTS_MOUNT, 0, 0, 0, pts, NULL);

            if (symlink ("pts/ptmx", ptmx) != 0)
              die_with_error ("Can't make symlink at %s/ptmx", op->dest);
          }

          /* If stdout is a tty, that means the sandbox can write to the
             outside-sandbox tty. In that case we also create a /dev/console
             that points to this tty device. This should not cause any more
             access than we already have, and it makes ttyname() work in the
             sandbox. */
          if (host_tty_dev != NULL && *host_tty_dev != 0)
            {
              cleanup_free char *src_tty_dev = strconcat ("/oldroot", host_tty_dev);
              cleanup_free char *dest_console = strconcat (dest, "/console");

              if (create_file (dest_console, 0444, NULL) != 0)
                die_with_error ("creating %s/console", op->dest);

              privileged_op (privileged_op_socket,
                             PRIV_SEP_OP_BIND_MOUNT, BIND_DEVICES, 0, 0,
                             src_tty_dev, dest_console);
            }

          break;

        case SETUP_MOUNT_TMPFS:
          assert (dest != NULL);
          assert (op->perms >= 0);
          assert (op->perms <= 07777);

          if (ensure_dir (dest, 0755) != 0)
            die_with_error ("Can't mkdir %s", op->dest);

          privileged_op (privileged_op_socket,
                         PRIV_SEP_OP_TMPFS_MOUNT, 0, op->perms, op->size,
                         dest, NULL);
          break;

        case SETUP_MOUNT_MQUEUE:
          if (ensure_dir (dest, 0755) != 0)
            die_with_error ("Can't mkdir %s", op->dest);

          privileged_op (privileged_op_socket,
                         PRIV_SEP_OP_MQUEUE_MOUNT, 0, 0, 0,
                         dest, NULL);
          break;

        case SETUP_MAKE_DIR:
          assert (dest != NULL);
          assert (op->perms >= 0);
          assert (op->perms <= 07777);

          if (ensure_dir (dest, op->perms) != 0)
            die_with_error ("Can't mkdir %s", op->dest);

          break;

        case SETUP_CHMOD:
          assert (dest != NULL);
          assert (op->perms >= 0);
          assert (op->perms <= 07777);

          if (chmod (dest, op->perms) != 0)
            die_with_error ("Can't chmod %#o %s", op->perms, op->dest);

          break;

        case SETUP_MAKE_FILE:
          {
            cleanup_fd int dest_fd = -1;

            assert (dest != NULL);
            assert (op->perms >= 0);
            assert (op->perms <= 07777);

            dest_fd = creat (dest, op->perms);
            if (dest_fd == -1)
              die_with_error ("Can't create file %s", op->dest);

            if (copy_file_data (op->fd, dest_fd) != 0)
              die_with_error ("Can't write data to file %s", op->dest);

            close (op->fd);
            op->fd = -1;
          }
          break;

        case SETUP_MAKE_BIND_FILE:
        case SETUP_MAKE_RO_BIND_FILE:
          {
            cleanup_fd int dest_fd = -1;
            char tempfile[] = "/bindfileXXXXXX";

            assert (dest != NULL);
            assert (op->perms >= 0);
            assert (op->perms <= 07777);

            dest_fd = mkstemp (tempfile);
            if (dest_fd == -1)
              die_with_error ("Can't create tmpfile for %s", op->dest);

            if (fchmod (dest_fd, op->perms) != 0)
              die_with_error ("Can't set mode %#o on file to be used for %s",
                              op->perms, op->dest);

            if (copy_file_data (op->fd, dest_fd) != 0)
              die_with_error ("Can't write data to file %s", op->dest);

            close (op->fd);
            op->fd = -1;

            assert (dest != NULL);

            if (ensure_file (dest, 0444) != 0)
              die_with_error ("Can't create file at %s", op->dest);

            privileged_op (privileged_op_socket,
                           PRIV_SEP_OP_BIND_MOUNT,
                           (op->type == SETUP_MAKE_RO_BIND_FILE ? BIND_READONLY : 0),
                           0, 0, tempfile, dest);

            /* Remove the file so we're sure the app can't get to it in any other way.
               Its outside the container chroot, so it shouldn't be possible, but lets
               make it really sure. */
            unlink (tempfile);
          }
          break;

        case SETUP_MAKE_SYMLINK:
          assert (op->source != NULL);  /* guaranteed by the constructor */
          if (symlink (op->source, dest) != 0)
            die_with_error ("Can't make symlink at %s", op->dest);
          break;

        case SETUP_SET_HOSTNAME:
          assert (op->dest != NULL);  /* guaranteed by the constructor */
          privileged_op (privileged_op_socket,
                         PRIV_SEP_OP_SET_HOSTNAME, 0, 0, 0,
                         op->dest, NULL);
          break;

        default:
          die ("Unexpected type %d", op->type);
        }
    }
  privileged_op (privileged_op_socket,
                 PRIV_SEP_OP_DONE, 0, 0, 0, NULL, NULL);
}

/* Do not leak file descriptors already used by setup_newroot () */
static void
close_ops_fd (void)
{
  SetupOp *op;

  for (op = opts->ops; op != NULL; op = op->next)
    {
      if (op->fd != -1)
        {
          (void) close (op->fd);
          op->fd = -1;
        }
    }
}

/* We need to resolve relative symlinks in the sandbox before we
   chroot so that absolute symlinks are handled correctly. We also
   need to do this after we've switched to the real uid so that
   e.g. paths on fuse mounts work */
static void
resolve_symlinks_in_ops (void)
{
  SetupOp *op;

  for (op = opts->ops; op != NULL; op = op->next)
    {
      char *old_source;

      switch (op->type)
        {
        case SETUP_RO_BIND_MOUNT:
        case SETUP_DEV_BIND_MOUNT:
        case SETUP_BIND_MOUNT:
          old_source = op->source;
          op->source = realpath (old_source, NULL);
          if (op->source == NULL)
            {
              if (op->flags & ALLOW_NOTEXIST && errno == ENOENT)
                {
                  /* Nothing to bind, so the operation is skipped. Keeping
                     the string would let setup resolve a relative one
                     against the host's root (/oldroot/etc for "etc")
                     rather than the invoking directory. */
                  free (old_source);
                  op->flags |= SOURCE_MISSING;
                }
              else
                die_with_error("Can't find source path %s", old_source);
            }
          else
            {
              free (old_source);
            }
          break;

        case SETUP_MOUNT_PROC:
        case SETUP_MOUNT_DEV:
        case SETUP_MOUNT_TMPFS:
        case SETUP_MOUNT_MQUEUE:
        case SETUP_MAKE_DIR:
        case SETUP_MAKE_FILE:
        case SETUP_MAKE_BIND_FILE:
        case SETUP_MAKE_RO_BIND_FILE:
        case SETUP_MAKE_SYMLINK:
        case SETUP_REMOUNT_RO_NO_RECURSIVE:
        case SETUP_SET_HOSTNAME:
        case SETUP_CHMOD:
        default:
          break;
        }
    }
}


static const char *
resolve_string_offset (void    *buffer,
                       size_t   buffer_size,
                       uint32_t offset)
{
  if (offset == 0)
    return NULL;

  if (offset > buffer_size)
    die ("Invalid string offset %d (buffer size %zd)", offset, buffer_size);

  return (const char *) buffer + offset;
}

static uint32_t
read_priv_sec_op (int          read_socket,
                  void        *buffer,
                  size_t       buffer_size,
                  uint32_t    *flags,
                  uint32_t    *perms,
                  size_t      *size_arg,
                  const char **arg1,
                  const char **arg2)
{
  const PrivSepOp *op = (const PrivSepOp *) buffer;
  ssize_t rec_len;

  do
    rec_len = read (read_socket, buffer, buffer_size - 1);
  while (rec_len == -1 && errno == EINTR);

  if (rec_len < 0)
    die_with_error ("Can't read from unprivileged helper");

  if (rec_len == 0)
    _exit (1); /* Privileged helper died and printed error, so exit silently */

  if ((size_t)rec_len < sizeof (PrivSepOp))
    die ("Invalid size %zd from unprivileged helper", rec_len);

  /* Guarantee zero termination of any strings */
  ((char *) buffer)[rec_len] = 0;

  *flags = op->flags;
  *perms = op->perms;
  *size_arg = op->size_arg;
  *arg1 = resolve_string_offset (buffer, rec_len, op->arg1_offset);
  *arg2 = resolve_string_offset (buffer, rec_len, op->arg2_offset);

  return op->op;
}




static void
read_overflowids (void)
{
  cleanup_free char *uid_data = NULL;
  cleanup_free char *gid_data = NULL;

  uid_data = load_file_at (AT_FDCWD, "/proc/sys/kernel/overflowuid");
  if (uid_data == NULL)
    die_with_error ("Can't read /proc/sys/kernel/overflowuid");

  overflow_uid = strtol (uid_data, NULL, 10);
  if (overflow_uid == 0)
    die ("Can't parse /proc/sys/kernel/overflowuid");

  gid_data = load_file_at (AT_FDCWD, "/proc/sys/kernel/overflowgid");
  if (gid_data == NULL)
    die_with_error ("Can't read /proc/sys/kernel/overflowgid");

  overflow_gid = strtol (gid_data, NULL, 10);
  if (overflow_gid == 0)
    die ("Can't parse /proc/sys/kernel/overflowgid");
}

static void
namespace_ids_read (pid_t  pid)
{
  cleanup_free char *dir = NULL;
  cleanup_fd int ns_fd = -1;
  NsInfo *info;

  dir = xasprintf ("%d/ns", pid);
  ns_fd = openat (proc_fd, dir, O_PATH);

  if (ns_fd < 0)
    die_with_error ("open /proc/%s/ns failed", dir);

  for (info = ns_infos; info->name; info++)
    {
      bool *do_unshare = info->do_unshare;
      struct stat st;
      int r;

      /* if we don't unshare this ns, ignore it */
      if (do_unshare && *do_unshare == FALSE)
        continue;

      r = fstatat (ns_fd, info->name, &st, 0);

      /* if we can't get the information, ignore it */
      if (r != 0)
        continue;

      info->id = st.st_ino;
    }
}

static void
namespace_ids_write (int    fd,
                     bool   in_json)
{
  NsInfo *info;

  for (info = ns_infos; info->name; info++)
    {
      cleanup_free char *output = NULL;
      const char *indent;
      uintmax_t nsid;

      nsid = (uintmax_t) info->id;

      /* if we don't have the information, we don't write it */
      if (nsid == 0)
        continue;

      indent = in_json ? " " : "\n    ";
      output = xasprintf (",%s\"%s-namespace\": %ju",
                          indent, info->name, nsid);

      dump_info (fd, output, TRUE);
    }
}

int
bwrap_engine_run (bwrap_options *options)
{
  mode_t old_umask;
  const char *base_path = NULL;
  int clone_flags;
  char *old_cwd = NULL;
  pid_t pid;
  int event_fd = -1;
  int child_wait_fd = -1;
  int setup_finished_pipe[] = {-1, -1};
  const char *new_cwd;
  uid_t ns_uid;
  gid_t ns_gid;
  struct stat sbuf;
  uint64_t val;
  int res UNUSED;
  int intermediate_pids_sockets[2] = {-1, -1};
  size_t i;

  opts = options;
  ns_infos_init ();

  /* Both descriptors belong to bwrap alone: the command must not inherit
   * them, and the exec that starts it is what closes the error channel. */
  if (opts->opt_setup_error_fd != -1)
    {
      if (fcntl (opts->opt_setup_error_fd, F_SETFD, FD_CLOEXEC) != 0)
        die_with_error ("--setup-error-fd");
      setup_error_fd = opts->opt_setup_error_fd;
    }
  if (opts->opt_exec_fd != -1 && fcntl (opts->opt_exec_fd, F_SETFD, FD_CLOEXEC) != 0)
    die_with_error ("--exec-fd");

  real_uid = getuid ();
  real_gid = getgid ();

  /* Get the (optional) privileges we need */
  acquire_privs ();

  /* The privilege separation protocol hands mount operations to a
   * privileged helper; a root file system built from layers cannot be
   * expressed in it, and a setuid bwrap must not build one. */
  if (opts->n_layers > 0 && is_privileged)
    die ("A root file system built from layers is not supported when bwrap is privileged");

  /* Never gain any more privs during exec */
  if (prctl (PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0)
    die_with_error ("prctl(PR_SET_NO_NEW_PRIVS) failed");

  /* The initial code is run with high permissions
     (i.e. CAP_SYS_ADMIN), so take lots of care. */

  read_overflowids ();

  if (isatty (1))
    host_tty_dev = ttyname (1);

  if (opts->size_option_used && is_privileged)
    die ("The --size option is not permitted in setuid mode");

  /* The environment and the SELinux file creation context were set up
   * while parsing the command line; do it here, in the process that is
   * going to run the sandbox. */
  apply_env_ops ();

  if (opts->opt_file_label != NULL && label_create_file (opts->opt_file_label))
    die_with_error ("--file-label setup failed");

  if ((opts->requested_caps[0] || opts->requested_caps[1]) && is_privileged)
    die ("--cap-add in setuid mode can be used only by root");

  if (opts->opt_userns_block_fd != -1 && !opts->opt_unshare_user)
    die ("--userns-block-fd requires --unshare-user");

  if (opts->opt_userns_block_fd != -1 && opts->opt_info_fd == -1)
    die ("--userns-block-fd requires --info-fd");

  if (opts->opt_userns_fd != -1 && opts->opt_unshare_user)
    die ("--userns not compatible --unshare-user");

  if (opts->opt_userns_fd != -1 && opts->opt_unshare_user_try)
    die ("--userns not compatible --unshare-user-try");

  if (opts->opt_disable_userns && !opts->opt_unshare_user)
    die ("--disable-userns requires --unshare-user");

  if (opts->opt_disable_userns && opts->opt_userns_block_fd != -1)
    die ("--disable-userns is not compatible with  --userns-block-fd");

  /* Technically using setns() is probably safe even in the privileged
   * case, because we got passed in a file descriptor to the
   * namespace, and that can only be gotten if you have ptrace
   * permissions against the target, and then you could do whatever to
   * the namespace anyway.
   *
   * However, for practical reasons this isn't possible to use,
   * because (as described in acquire_privs()) setuid bwrap causes
   * root to own the namespaces that it creates, so you will not be
   * able to access these namespaces anyway. So, best just not support
   * it anyway.
   */
  if (opts->opt_userns_fd != -1 && is_privileged)
    die ("--userns doesn't work in setuid mode");

  if (opts->opt_userns2_fd != -1 && is_privileged)
    die ("--userns2 doesn't work in setuid mode");

  /* We have to do this if we weren't installed setuid (and we're not
   * root), so let's just DWIM */
  if (!is_privileged && getuid () != 0 && opts->opt_userns_fd == -1)
    opts->opt_unshare_user = TRUE;

#ifdef ENABLE_REQUIRE_USERNS
  /* In this build option, we require userns. */
  if (is_privileged && getuid () != 0 && opts->opt_userns_fd == -1)
    opts->opt_unshare_user = TRUE;
#endif

  if (opts->opt_unshare_user_try &&
      stat ("/proc/self/ns/user", &sbuf) == 0)
    {
      bool disabled = FALSE;

      /* RHEL7 has a kernel module parameter that lets you enable user namespaces */
      if (stat ("/sys/module/user_namespace/parameters/enable", &sbuf) == 0)
        {
          cleanup_free char *enable = NULL;
          enable = load_file_at (AT_FDCWD, "/sys/module/user_namespace/parameters/enable");
          if (enable != NULL && enable[0] == 'N')
            disabled = TRUE;
        }

      /* Check for max_user_namespaces */
      if (stat ("/proc/sys/user/max_user_namespaces", &sbuf) == 0)
        {
          cleanup_free char *max_user_ns = NULL;
          max_user_ns = load_file_at (AT_FDCWD, "/proc/sys/user/max_user_namespaces");
          if (max_user_ns != NULL && strcmp(max_user_ns, "0\n") == 0)
            disabled = TRUE;
        }

      /* Debian lets you disable *unprivileged* user namespaces. However this is not
         a problem if we're privileged, and if we're not opts->opt_unshare_user is TRUE
         already, and there is not much we can do, its just a non-working setup. */

      if (!disabled)
        opts->opt_unshare_user = TRUE;
    }

  if (!bwrap_options_has_command (opts))
    {
      bwrap_print_usage (stderr, opts->program_name);
      fflush (stderr);
      _exit (EXIT_FAILURE);
    }

  __debug__ (("Creating root mount point\n"));

  if (opts->opt_sandbox_uid == (uid_t)-1)
    opts->opt_sandbox_uid = real_uid;
  if (opts->opt_sandbox_gid == (gid_t)-1)
    opts->opt_sandbox_gid = real_gid;

  if (!opts->opt_unshare_user && opts->opt_userns_fd == -1 && opts->opt_sandbox_uid != real_uid)
    die ("Specifying --uid requires --unshare-user or --userns");

  if (!opts->opt_unshare_user && opts->opt_userns_fd == -1 && opts->opt_sandbox_gid != real_gid)
    die ("Specifying --gid requires --unshare-user or --userns");

  if (!opts->opt_unshare_uts && opts->opt_sandbox_hostname != NULL)
    die ("Specifying --hostname requires --unshare-uts");

  if (opts->opt_as_pid_1 && !opts->opt_unshare_pid)
    die ("Specifying --as-pid-1 requires --unshare-pid");

  if (opts->opt_as_pid_1 && opts->lock_files != NULL)
    die ("Specifying --as-pid-1 and --lock-file is not permitted");

  /* We need to read stuff from proc during the pivot_root dance, etc.
     Lets keep a fd to it open */
  proc_fd = open ("/proc", O_PATH);
  if (proc_fd == -1)
    die_with_error ("Can't open /proc");

  /* We need *some* mountpoint where we can mount the root tmpfs.
   * Because we use pivot_root, it won't appear to be mounted from
   * the perspective of the sandboxed process, so we can use anywhere
   * that is sure to exist, that is sure to not be a symlink controlled
   * by someone malicious, and that we won't immediately need to
   * access ourselves. */
  base_path = "/tmp";

  __debug__ (("creating new namespace\n"));

  if (opts->opt_unshare_pid && !opts->opt_as_pid_1)
    {
      event_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
      if (event_fd == -1)
        die_with_error ("eventfd()");
    }

  /* We block sigchild here so that we can use signalfd in the monitor. */
  block_sigchild ();

  clone_flags = SIGCHLD | CLONE_NEWNS;
  if (opts->opt_unshare_user)
    clone_flags |= CLONE_NEWUSER;
  if (opts->opt_unshare_pid && opts->opt_pidns_fd == -1)
    clone_flags |= CLONE_NEWPID;
  if (opts->opt_unshare_net)
    clone_flags |= CLONE_NEWNET;
  if (opts->opt_unshare_ipc)
    clone_flags |= CLONE_NEWIPC;
  if (opts->opt_unshare_uts)
    clone_flags |= CLONE_NEWUTS;
  if (opts->opt_unshare_cgroup)
    {
      if (stat ("/proc/self/ns/cgroup", &sbuf))
        {
          if (errno == ENOENT)
            die ("Cannot create new cgroup namespace because the kernel does not support it");
          else
            die_with_error ("stat on /proc/self/ns/cgroup failed");
        }
      clone_flags |= CLONE_NEWCGROUP;
    }
  if (opts->opt_unshare_cgroup_try)
    {
      opts->opt_unshare_cgroup = !stat ("/proc/self/ns/cgroup", &sbuf);
      if (opts->opt_unshare_cgroup)
        clone_flags |= CLONE_NEWCGROUP;
    }

  child_wait_fd = eventfd (0, EFD_CLOEXEC);
  if (child_wait_fd == -1)
    die_with_error ("eventfd()");

  if (pipe2 (supervisor_pipe, O_CLOEXEC) != 0)
    die_with_error ("pipe2()");

  /* Track whether pre-exec setup finished if we're reporting process exit */
  if (opts->opt_json_status_fd != -1)
    {
      int ret;
      ret = pipe2 (setup_finished_pipe, O_CLOEXEC);
      if (ret == -1)
        die_with_error ("pipe2()");
    }

  /* Switch to the custom user ns before the clone, gets us privs in that ns (assuming its a child of the current and thus allowed) */
  if (opts->opt_userns_fd > 0 && setns (opts->opt_userns_fd, CLONE_NEWUSER) != 0)
    {
      if (errno == EINVAL)
        die ("Joining the specified user namespace failed, it might not be a descendant of the current user namespace.");
      die_with_error ("Joining specified user namespace failed");
    }

  /* Sometimes we have uninteresting intermediate pids during the setup, set up code to pass the real pid down */
  if (opts->opt_pidns_fd != -1)
    create_pid_socketpair (intermediate_pids_sockets);

  supervisor_pid = getpid ();

  pid = raw_clone (clone_flags, NULL);
  if (pid == -1)
    {
      if (opts->opt_unshare_user)
        {
          if (errno == EINVAL)
            die ("Creating new namespace failed, likely because the kernel does not support user namespaces.  bwrap must be installed setuid on such systems.");
          else if (errno == EPERM && !is_privileged)
            die ("No permissions to creating new namespace, likely because the kernel does not allow non-privileged user namespaces. On e.g. debian this can be enabled with 'sysctl kernel.unprivileged_userns_clone=1'.");
        }

      if (errno == ENOSPC)
        die ("Creating new namespace failed: nesting depth or /proc/sys/user/max_*_namespaces exceeded (ENOSPC)");

      die_with_error ("Creating new namespace failed");
    }

  ns_uid = opts->opt_sandbox_uid;
  ns_gid = opts->opt_sandbox_gid;

  if (pid != 0)
    {
      /* Parent, outside sandbox, privileged (initially) */
      pid_t wait_pid = pid;

      if (intermediate_pids_sockets[0] != -1)
        {
          close (intermediate_pids_sockets[1]);
          pid = read_pid_from_socket (intermediate_pids_sockets[0]);
          close (intermediate_pids_sockets[0]);
        }

      /* Discover namespace ids before we drop privileges */
      namespace_ids_read (pid);

      if (is_privileged && opts->opt_unshare_user && opts->opt_userns_block_fd == -1)
        {
          /* We're running as euid 0, but the uid we want to map is
           * not 0. This means we're not allowed to write this from
           * the child user namespace, so we do it from the parent.
           *
           * Also, we map uid/gid 0 in the namespace (to overflowuid)
           * if opt_needs_devpts is true, because otherwise the mount
           * of devpts fails due to root not being mapped.
           */
          write_uid_gid_map (ns_uid, real_uid,
                             ns_gid, real_gid,
                             pid, TRUE, opts->opt_needs_devpts);
        }

      /* Initial launched process, wait for pid 1 or exec:ed command to exit */

      if (opts->opt_userns2_fd > 0 && setns (opts->opt_userns2_fd, CLONE_NEWUSER) != 0)
        die_with_error ("Setting userns2 failed");

      /* We don't need any privileges in the launcher, drop them immediately. */
      drop_privs (FALSE, FALSE);

      /* Optionally bind our lifecycle to that of the parent. When the
       * library started us with a liveness descriptor, the caller is
       * watched through that descriptor instead: PR_SET_PDEATHSIG fires
       * when the parent *thread* exits, which would take the sandbox down
       * whenever a thread that spawned it finished. */
      if (opts->liveness_fd == -1)
        handle_die_with_parent ();

      if (opts->opt_info_fd != -1)
        {
          cleanup_free char *output = xasprintf ("{\n    \"child-pid\": %i", pid);
          dump_info (opts->opt_info_fd, output, TRUE);
          namespace_ids_write (opts->opt_info_fd, FALSE);
          dump_info (opts->opt_info_fd, "\n}\n", TRUE);
          close (opts->opt_info_fd);
        }
      if (opts->opt_json_status_fd != -1)
        {
          cleanup_free char *output = xasprintf ("{ \"child-pid\": %i", pid);
          dump_info (opts->opt_json_status_fd, output, TRUE);
          namespace_ids_write (opts->opt_json_status_fd, TRUE);
          dump_info (opts->opt_json_status_fd, " }\n", TRUE);
        }

      if (opts->opt_userns_block_fd != -1)
        {
          char b[1];
          (void) TEMP_FAILURE_RETRY (read (opts->opt_userns_block_fd, b, 1));
          close (opts->opt_userns_block_fd);
        }

      /* Let child run now that the uid maps are set up */
      val = 1;
      res = write (child_wait_fd, &val, 8);
      /* Ignore res, if e.g. the child died and closed child_wait_fd we don't want to error out here */
      close (child_wait_fd);

      /* The sandbox holds its own copy and reports its setup failures;
         the end of file the launcher waits for is the command's exec. */
      if (setup_error_fd != -1)
        {
          close (setup_error_fd);
          setup_error_fd = -1;
        }

      return monitor_child (event_fd, wait_pid, setup_finished_pipe[0]);
    }

  /* We are the sandbox: our parent must still be the supervisor that
   * created us, otherwise it was killed before we could arm PDEATHSIG and
   * nobody is left to take us down. */
  expected_parent = supervisor_pid;
  parent_probe_fd = supervisor_pipe[1];
  if (supervisor_pipe[0] != -1)
    close (supervisor_pipe[0]);
  /* Arm it before anything else: every step from here on can block on the
   * supervisor, and a supervisor that dies in between must still take the
   * sandbox with it. */
  handle_die_with_parent ();
  die_if_parent_is_gone ();

  /* The descriptor that tells the supervisor whether the process that
   * started it is still alive belongs to the supervisor only. */
  if (opts->liveness_fd != -1)
    {
      close (opts->liveness_fd);
      opts->liveness_fd = -1;
    }

  if (opts->opt_pidns_fd != -1)
    {
      if (setns (opts->opt_pidns_fd, CLONE_NEWPID) != 0)
        die_with_error ("Setting pidns failed");

      /* setns() and unshare() change the namespace of future children. */
      fork_pidns_child ();

      if (opts->opt_unshare_pid)
        {
          if (unshare (CLONE_NEWPID))
            die_with_error ("unshare pid ns");

          fork_pidns_child ();
        }

      /* We're back, either in a child or grandchild, so message the actual pid to the monitor */

      close (intermediate_pids_sockets[0]);
      send_pid_on_socket (intermediate_pids_sockets[1]);
      close (intermediate_pids_sockets[1]);
    }

  /* Child, in sandbox, privileged in the parent or in the user namespace (if --unshare-user).
   *
   * Note that for user namespaces we run as euid 0 during clone(), so
   * the child user namespace is owned by euid 0., This means that the
   * regular user namespace parent (with uid != 0) doesn't have any
   * capabilities in it, which is nice as we can't exploit those. In
   * particular the parent user namespace doesn't have CAP_PTRACE
   * which would otherwise allow the parent to hijack of the child
   * after this point.
   *
   * Unfortunately this also means you can't ptrace the final
   * sandboxed process from outside the sandbox either.
   */

  if (opts->opt_info_fd != -1)
    close (opts->opt_info_fd);

  if (opts->opt_json_status_fd != -1)
    close (opts->opt_json_status_fd);

  /* Wait for the parent to init uid/gid maps and drop caps */
  {
    struct pollfd wait_fds[2];
    int wait_count = 1;

    wait_fds[0].fd = child_wait_fd;
    wait_fds[0].events = POLLIN;
    if (parent_probe_fd != -1)
      {
        wait_fds[1].fd = parent_probe_fd;
        wait_fds[1].events = 0;
        wait_count = 2;
      }

    for (;;)
      {
        int ready = poll (wait_fds, wait_count, -1);

        if (ready < 0)
          {
            if (errno == EINTR)
              continue;
            die_with_error ("waiting for the parent failed");
          }

        if (parent_probe_fd != -1 && wait_fds[1].revents != 0)
          _exit (1); /* the supervisor is gone */

        if (wait_fds[0].revents & POLLIN)
          break;

        if (wait_fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
          _exit (1); /* nobody will ever give the go-ahead */
      }
  }

  res = read (child_wait_fd, &val, 8);
  close (child_wait_fd);

  /* At this point we can completely drop root uid, but retain the
   * required permitted caps. This allow us to do full setup as
   * the user uid, which makes e.g. fuse access work.
   */
  switch_to_user_with_privs ();

  if (opts->opt_unshare_net)
    loopback_setup (); /* Will exit if unsuccessful */

  ns_uid = opts->opt_sandbox_uid;
  ns_gid = opts->opt_sandbox_gid;
  if (!is_privileged && opts->opt_unshare_user && opts->opt_userns_block_fd == -1)
    {
      /* In the unprivileged case we have to write the uid/gid maps in
       * the child, because we have no caps in the parent */

      if (opts->opt_needs_devpts)
        {
          /* This is a bit hacky, but we need to first map the real uid/gid to
             0, otherwise we can't mount the devpts filesystem because root is
             not mapped. Later we will create another child user namespace and
             map back to the real uid */
          ns_uid = 0;
          ns_gid = 0;
        }

      write_uid_gid_map (ns_uid, real_uid,
                         ns_gid, real_gid,
                         -1, TRUE, FALSE);
    }

  old_umask = umask (0);

  /* Need to do this before the chroot, but after we're the real uid */
  resolve_symlinks_in_ops ();

  /* Mark everything as slave, so that we still
   * receive mounts from the real root, but don't
   * propagate mounts to the real root. */
  if (mount (NULL, "/", NULL, MS_SILENT | MS_SLAVE | MS_REC, NULL) < 0)
    die_with_error ("Failed to make / slave");

  /* Create a tmpfs which we will use as / in the namespace */
  if (mount ("tmpfs", base_path, "tmpfs", MS_NODEV | MS_NOSUID, NULL) != 0)
    die_with_error ("Failed to mount tmpfs");

  old_cwd = get_current_dir_name ();

  /* Chdir to the new root tmpfs mount. This will be the CWD during
     the entire setup. Access old or new root via "oldroot" and "newroot". */
  if (chdir (base_path) != 0)
    die_with_error ("chdir base_path");

  /* We create a subdir "$base_path/newroot" for the new root, that
   * way we can pivot_root to base_path, and put the old root at
   * "$base_path/oldroot". This avoids problems accessing the oldroot
   * dir if the user requested to bind mount something over / (or
   * over /tmp, now that we use that for base_path). */

  if (mkdir ("newroot", 0755))
    die_with_error ("Creating newroot failed");

  if (mount ("newroot", "newroot", NULL, MS_SILENT | MS_MGC_VAL | MS_BIND | MS_REC, NULL) < 0)
    die_with_error ("setting up newroot bind");

  if (mkdir ("oldroot", 0755))
    die_with_error ("Creating oldroot failed");

#define ROOT_MODE_CHROOT 0
#define ROOT_MODE_PIVOT 1

  int root_mode = ROOT_MODE_PIVOT;
  if (pivot_root (base_path, "oldroot"))
    {
      warn ("pivot_root() failed, falling back to chroot() with limitations");
      root_mode = ROOT_MODE_CHROOT;

      if (mount ("/", "oldroot", NULL, MS_SILENT | MS_MGC_VAL | MS_BIND | MS_REC, NULL) < 0)
        die_with_error ("setting up newroot bind");

      if (chroot (base_path))
        die_with_error ("chroot");
    }

  if (chdir ("/") != 0)
    die_with_error ("chdir / (base path)");

  if (opts->n_layers > 0)
    setup_rootfs_layers ();

  if (is_privileged)
    {
      pid_t child;
      int privsep_sockets[2];

      if (socketpair (AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, privsep_sockets) != 0)
        die_with_error ("Can't create privsep socket");

      child = fork ();
      if (child == -1)
        die_with_error ("Can't fork unprivileged helper");

      if (child == 0)
        {
          /* Unprivileged setup process */
          drop_privs (FALSE, TRUE);
          close (privsep_sockets[0]);
          setup_newroot (opts->opt_unshare_pid, privsep_sockets[1]);
          _exit (0);
        }
      else
        {
          int status;
          uint32_t buffer[2048];  /* 8k, but is int32 to guarantee nice alignment */
          uint32_t op, flags, perms;
          size_t size_arg;
          const char *arg1, *arg2;
          cleanup_fd int unpriv_socket = -1;

          unpriv_socket = privsep_sockets[0];
          close (privsep_sockets[1]);

          do
            {
              op = read_priv_sec_op (unpriv_socket, buffer, sizeof (buffer),
                                     &flags, &perms, &size_arg, &arg1, &arg2);
              privileged_op (-1, op, flags, perms, size_arg, arg1, arg2);
              if (write (unpriv_socket, buffer, 1) != 1)
                die ("Can't write to op_socket");
            }
          while (op != PRIV_SEP_OP_DONE);

          waitpid (child, &status, 0);
          /* Continue post setup */
        }
    }
  else
    {
      setup_newroot (opts->opt_unshare_pid, -1);
    }

  close_ops_fd ();

  /* The old root better be rprivate or we will send unmount events to the parent namespace */
  if (mount ("oldroot", "oldroot", NULL, MS_SILENT | MS_REC | MS_PRIVATE, NULL) != 0)
    die_with_error ("Failed to make old root rprivate");

  if (umount2 ("oldroot", MNT_DETACH))
    die_with_error ("unmount old root");

  /* This is our second pivot. It's like we're a Silicon Valley startup flush
   * with cash but short on ideas!
   *
   * We're aiming to make /newroot the real root, and get rid of /oldroot. To do
   * that we need a temporary place to store it before we can unmount it.
   */
  if (root_mode == ROOT_MODE_PIVOT)
    {
      cleanup_fd int oldrootfd = open ("/", O_DIRECTORY | O_RDONLY);
      if (oldrootfd < 0)
        die_with_error ("can't open /");
      if (chdir ("/newroot") != 0)
        die_with_error ("chdir /newroot");
      /* While the documentation claims that put_old must be underneath
       * new_root, it is perfectly fine to use the same directory as the
       * kernel checks only if old_root is accessible from new_root.
       *
       * Both runc and LXC are using this "alternative" method for
       * setting up the root of the container:
       *
       * https://github.com/opencontainers/runc/blob/HEAD/libcontainer/rootfs_linux.go#L671
       * https://github.com/lxc/lxc/blob/HEAD/src/lxc/conf.c#L1121
       */
      if (pivot_root (".", ".") != 0)
        die_with_error ("pivot_root(/newroot)");
      if (fchdir (oldrootfd) < 0)
        die_with_error ("fchdir to oldroot");
      if (umount2 (".", MNT_DETACH) < 0)
        die_with_error ("umount old root");
      if (chdir ("/") != 0)
        die_with_error ("chdir /");
    }

  if (opts->opt_userns2_fd > 0 && setns (opts->opt_userns2_fd, CLONE_NEWUSER) != 0)
    die_with_error ("Setting userns2 failed");

  if (opts->opt_unshare_user && opts->opt_userns_block_fd == -1 &&
      (ns_uid != opts->opt_sandbox_uid || ns_gid != opts->opt_sandbox_gid ||
       opts->opt_disable_userns))
    {
      /* Here we create a second level userns inside the first one. This is
         used for one or more of these reasons:

         * The 1st level namespace has a different uid/gid than the
           requested due to requirements of beeing root in the first
           level due for mounting devpts (opts->opt_needs_devpts).

         * To disable user namespaces we set max_user_namespaces and then
           create the second namespace so that the sandbox cannot undo this
           change.
      */

      if (opts->opt_disable_userns)
        {
          cleanup_fd int sysctl_fd = -1;

          sysctl_fd = openat (proc_fd, "sys/user/max_user_namespaces", O_WRONLY);

          if (sysctl_fd < 0)
            die_with_error ("cannot open /proc/sys/user/max_user_namespaces");

          if (write_to_fd (sysctl_fd, "1", 1) < 0)
            die_with_error ("sysctl user.max_user_namespaces = 1");
        }

      if (root_mode == ROOT_MODE_PIVOT)
        {
          if (unshare (CLONE_NEWUSER))
            die_with_error ("unshare user ns");
        }

      /* We're in a new user namespace, we got back the bounding set, clear it again */
      drop_cap_bounding_set (FALSE);

      if (root_mode == ROOT_MODE_PIVOT)
        write_uid_gid_map (opts->opt_sandbox_uid, ns_uid,
                           opts->opt_sandbox_gid, ns_gid,
                           -1, FALSE, FALSE);
    }

  if (opts->opt_disable_userns || opts->opt_assert_userns_disabled)
    {
      /* Verify that we can't make a new userns again */
      res = unshare (CLONE_NEWUSER);

      if (res == 0)
        die ("creation of new user namespaces was not disabled as requested");
    }

  if (root_mode == ROOT_MODE_CHROOT)
    {
      /* Now make /newroot the real root */
      if (chdir ("/newroot") != 0)
        die_with_error ("chdir newroot");
      if (chroot ("/newroot") != 0)
        die_with_error ("chroot /newroot");
      if (chdir ("/") != 0)
        die_with_error ("chdir /");
    }

  /* All privileged ops are done now, so drop caps we don't need */
  drop_privs (!is_privileged, TRUE);

  if (opts->opt_block_fd != -1)
    {
      char b[1];
      (void) TEMP_FAILURE_RETRY (read (opts->opt_block_fd, b, 1));
      close (opts->opt_block_fd);
    }

  if (opts->opt_seccomp_fd != -1)
    {
      char *error = NULL;

      assert (opts->seccomp_programs == NULL);
      /* takes ownership of fd */
      if (bwrap_options_seccomp_load (opts, &opts->opt_seccomp_fd, &error) != 0)
        die ("%s", error);
    }

  for (i = 0; i < opts->n_add_seccomp_fds; i++)
    {
      char *error = NULL;
      int seccomp_fd = opts->add_seccomp_fds[i];

      /* takes ownership of fd */
      if (bwrap_options_seccomp_load (opts, &seccomp_fd, &error) != 0)
        die ("%s", error);
    }

  umask (old_umask);

  new_cwd = "/";
  if (opts->opt_chdir_path)
    {
      if (chdir (opts->opt_chdir_path))
        die_with_error ("Can't chdir to %s", opts->opt_chdir_path);
      new_cwd = opts->opt_chdir_path;
    }
  else if (chdir (old_cwd) == 0)
    {
      /* If the old cwd is mapped in the sandbox, go there */
      new_cwd = old_cwd;
    }
  else
    {
      /* If the old cwd is not mapped, go to home */
      const char *home = getenv ("HOME");
      if (home != NULL &&
          chdir (home) == 0)
        new_cwd = home;
    }
  xsetenv ("PWD", new_cwd, 1);
  free (old_cwd);

  if (opts->opt_new_session &&
      setsid () == (pid_t) -1)
    die_with_error ("setsid");

  if (label_exec (opts->opt_exec_label) == -1)
    die_with_error ("label_exec %s", opts->command_argv[0]);

  __debug__ (("forking for child\n"));

  if (!opts->opt_as_pid_1 && (opts->opt_unshare_pid || opts->lock_files != NULL || opts->opt_sync_fd != -1))
    {
      /* We have to have a pid 1 in the pid namespace, because
       * otherwise we'll get a bunch of zombies as nothing reaps
       * them. Alternatively if we're using sync_fd or lock_files we
       * need some process to own these.
       */

      {
        pid_t forking_pid = getpid ();
        pid_t our_parent = expected_parent;

        pid = fork ();
        if (pid == -1)
          die_with_error ("Can't fork for pid 1");

        /* The child must still see the process that forked it; we keep
         * our own parent. */
        expected_parent = pid == 0 ? forking_pid : our_parent;
      }

      die_if_parent_is_gone ();

      if (pid != 0)
        {
          drop_all_caps (FALSE);

          /* Close fds in pid 1, except stdio and optionally event_fd
             (for syncing pid 2 lifetime with monitor_child) and
             opts->opt_sync_fd (for syncing sandbox lifetime with outside
             process).
             Any other fds will been passed on to the child though. */
          {
            int dont_close[4];
            int j = 0;
            if (event_fd != -1)
              dont_close[j++] = event_fd;
            if (opts->opt_sync_fd != -1)
              dont_close[j++] = opts->opt_sync_fd;
            /* do_init() still has to learn whether the supervisor is
               there when it arms PDEATHSIG. */
            if (parent_probe_fd != -1)
              dont_close[j++] = parent_probe_fd;
            dont_close[j++] = -1;
            fdwalk (proc_fd, close_extra_fds, dont_close);
          }

          return do_init (event_fd, pid);
        }
    }

  __debug__ (("launch executable %s\n", opts->command_argv[0]));

  if (proc_fd != -1)
    close (proc_fd);

  /* If we are using --as-pid-1 leak the sync fd into the sandbox.
     --sync-fd will still work unless the container process doesn't close this file.  */
  if (!opts->opt_as_pid_1)
    {
      if (opts->opt_sync_fd != -1)
        close (opts->opt_sync_fd);
    }

  /* We want sigchild in the child */
  unblock_sigchild ();

  /* Optionally bind our lifecycle */
  handle_die_with_parent ();

  if (parent_probe_fd != -1)
    {
      close (parent_probe_fd);
      parent_probe_fd = -1;
    }

  if (!is_privileged)
    set_ambient_capabilities ();

  /* Should be the last thing before execve() so that filters don't
   * need to handle anything above */
  seccomp_programs_apply ();

  if (setup_finished_pipe[1] != -1)
    {
      char data = 0;
      res = write_to_fd (setup_finished_pipe[1], &data, 1);
      /* Ignore res, if e.g. the parent died and closed setup_finished_pipe[0]
         we don't want to error out here */
    }

  if (opts->opt_exec_fd != -1)
    syscall (SYS_execveat, opts->opt_exec_fd, "", opts->command_argv, environ, AT_EMPTY_PATH);
  else
    execvp (opts->command_argv[0], opts->command_argv);

  /* Only reached when the exec failed. */
  if (setup_finished_pipe[1] != -1)
    {
      int saved_errno = errno;
      char data = 0;
      res = write_to_fd (setup_finished_pipe[1], &data, 1);
      errno = saved_errno;
      /* Ignore res, if e.g. the parent died and closed setup_finished_pipe[0]
         we don't want to error out here */
    }
  die_with_error ("execute %s", opts->command_argv[0]);

  return 0;
}
