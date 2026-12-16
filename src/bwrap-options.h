/* bubblewrap sandbox description: internal interface
 * Copyright (C) 2016 Alexander Larsson
 * SPDX-License-Identifier: LGPL-2.0-or-later
 *
 * This library is free software; you can redistribute it and/or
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

#ifndef BWRAP_OPTIONS_H
#define BWRAP_OPTIONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/filter.h>
#include <sys/types.h>

#include "bwrap.h"

typedef enum {
  SETUP_BIND_MOUNT,
  SETUP_RO_BIND_MOUNT,
  SETUP_DEV_BIND_MOUNT,
  SETUP_MOUNT_PROC,
  SETUP_MOUNT_DEV,
  SETUP_MOUNT_TMPFS,
  SETUP_MOUNT_MQUEUE,
  SETUP_MAKE_DIR,
  SETUP_MAKE_FILE,
  SETUP_MAKE_BIND_FILE,
  SETUP_MAKE_RO_BIND_FILE,
  SETUP_MAKE_SYMLINK,
  SETUP_REMOUNT_RO_NO_RECURSIVE,
  SETUP_SET_HOSTNAME,
  SETUP_CHMOD,
} SetupOpType;

typedef enum {
  NO_CREATE_DEST = (1 << 0),
  ALLOW_NOTEXIST = (2 << 0),
  SOURCE_MISSING = (1 << 2), /* set by the engine: an ALLOW_NOTEXIST source is absent */
} SetupOpFlag;

typedef struct _SetupOp SetupOp;

struct _SetupOp
{
  SetupOpType type;
  char       *source; /* owned */
  char       *dest;   /* owned */
  int         fd;
  SetupOpFlag flags;
  int         perms;
  size_t      size;  /* number of bytes, zero means unset/default */
  SetupOp    *next;
};

typedef struct _LockFile LockFile;

struct _LockFile
{
  char      *path; /* owned */
  int        fd;
  LockFile  *next;
};

typedef struct _SeccompProgram SeccompProgram;

struct _SeccompProgram
{
  struct sock_fprog  program;
  SeccompProgram    *next;
};

typedef enum {
  ENV_OP_CLEAR,
  ENV_OP_SET,
  ENV_OP_UNSET,
} EnvOpType;

typedef struct _EnvOp EnvOp;

struct _EnvOp
{
  EnvOpType  type;
  char      *name;  /* owned */
  char      *value; /* owned */
  EnvOp     *next;
};

struct bwrap_options
{
  char *program_name; /* argv[0] of the tool using the library */

  /* namespaces */
  bool opt_unshare_user;
  bool opt_unshare_user_try;
  bool opt_unshare_pid;
  bool opt_unshare_ipc;
  bool opt_unshare_net;
  bool opt_unshare_uts;
  bool opt_unshare_cgroup;
  bool opt_unshare_cgroup_try;
  bool opt_disable_userns;
  bool opt_assert_userns_disabled;
  int  opt_userns_fd;
  int  opt_userns2_fd;
  int  opt_pidns_fd;

  /* identity and paths */
  uid_t opt_sandbox_uid;
  gid_t opt_sandbox_gid;
  char *opt_sandbox_hostname;
  char *opt_chdir_path;

  /* SELinux labels */
  char *opt_exec_label;
  char *opt_file_label;

  /* capabilities */
  bool     opt_cap_add_or_drop_used;
  uint32_t requested_caps[2];

  /* file descriptors */
  int liveness_fd; /* watched by the supervisor, see bwrap_spawn_with_liveness() */
  int opt_sync_fd;
  int opt_block_fd;
  int opt_userns_block_fd;
  int opt_info_fd;
  int opt_json_status_fd;
  int opt_exec_fd;
  int opt_setup_error_fd;
  int opt_seccomp_fd;
  /* File descriptors given with --add-seccomp-fd, read by the engine */
  int   *add_seccomp_fds;
  size_t n_add_seccomp_fds;

  /* lifecycle */
  bool opt_as_pid_1;
  bool opt_needs_devpts;
  bool opt_new_session;
  bool opt_die_with_parent;

  /* setup operations, in the order they were requested */
  SetupOp        *ops;
  SetupOp        *last_op;
  LockFile       *lock_files;
  LockFile       *last_lock_file;
  SeccompProgram *seccomp_programs;
  SeccompProgram *last_seccomp_program;
  EnvOp          *env_ops;
  EnvOp          *last_env_op;

  /* modifiers for the next operation that creates a file or a tmpfs */
  int    next_perms;
  size_t next_size_arg;
  bool   size_option_used;

  /* Root file system built from layers: each descriptor is a detached mount
   * of one layer, the first one being the top-most layer. */
  int   *layer_fds;
  size_t n_layers;
  /* Host directory that receives the writable layer, or NULL for an
   * ephemeral one on tmpfs. */
  char  *writable_dir; /* owned */

  /* the command to run inside the sandbox */
  int    command_argc;
  char **command_argv;

  char *opt_args_data; /* owned, backing store for --args */

  /* An option the parser does not know is handed to this handler. */
  bwrap_unknown_option_fn unknown_option_handler;
  void                   *unknown_option_user_data;

  /* bwrap_options_set_base_env() may be called once per options object. */
  bool base_env_set;

  bool help_requested;
  bool version_requested;
  bool check_requested;
  char *check_path; /* owned, the document --check names */

  bwrap_warn_fn warn_handler;
  void         *warn_user_data;
};

/* Reads the seccomp program from *fd, appends it to the list of programs
 * to apply and closes *fd (setting it to -1). Returns 0, or -1 with a
 * malloc()ed message in *error. */
int bwrap_options_seccomp_load (bwrap_options *opts,
                                int           *fd,
                                char         **error);

/* Emits a warning through the handler of opts (stderr by default). */
void bwrap_options_warn (bwrap_options *opts,
                         const char   *format,
                         ...) __attribute__ ((format (printf, 2, 3)));

/* Collects every file descriptor recorded in opts: the option fds and the
 * fds of the operations that create files from an fd. fds must have room
 * for max_fds entries; *n_fds is set to the number collected. */
void bwrap_options_collect_fds (const bwrap_options *opts,
                                int                 *fds,
                                size_t               max_fds,
                                size_t              *n_fds);

#endif /* BWRAP_OPTIONS_H */
