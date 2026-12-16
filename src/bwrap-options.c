/* bubblewrap sandbox description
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

#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/capability.h>

#include "utils.h"
#include "bwrap-options.h"

/* We limit the size of a tmpfs to half the architecture's address space,
 * to avoid hitting arbitrary limits in the kernel.
 * For example, on at least one x86_64 machine, the actual limit seems to be
 * 2^64 - 2^12. */
#define MAX_TMPFS_BYTES ((size_t) (SIZE_MAX >> 1))

#define CAP_TO_MASK_0(x) (1L << ((x) & 31))
#define CAP_TO_MASK_1(x) CAP_TO_MASK_0(x - 32)

/* I can't imagine a case where someone wants more than this.
 * If you do...you should be able to pass multiple files
 * via a single tmpfs and linking them there, etc.
 *
 * We're adding this hardening due to precedent from
 * http://googleprojectzero.blogspot.com/2014/08/the-poisoned-nul-byte-2014-edition.html
 *
 * I picked 9000 because the Internet told me to and it was hard to
 * resist.
 */
#define MAX_ARGS 9000

#define UNSHARE_FLAGS_ALL (BWRAP_UNSHARE_USER | BWRAP_UNSHARE_USER_TRY | \
                           BWRAP_UNSHARE_PID | BWRAP_UNSHARE_IPC | \
                           BWRAP_UNSHARE_NET | BWRAP_UNSHARE_UTS | \
                           BWRAP_UNSHARE_CGROUP | BWRAP_UNSHARE_CGROUP_TRY | \
                           BWRAP_SHARE_NET | BWRAP_UNSHARE_ALL)

__attribute__ ((format (printf, 2, 3))) static int
set_error (char       **error,
           const char  *format,
           ...)
{
  va_list args;
  char *message = NULL;
  int r;

  if (error != NULL)
    {
      va_start (args, format);
      r = vasprintf (&message, format, args);
      va_end (args);

      if (r >= 0)
        bwrap_error_store (error, message);
    }

  return -1;
}

typedef enum
{
  CONFIG_OPERATION,
  CONFIG_MODIFIER,
  CONFIG_CONTROL,
  CONFIG_SOURCE,
} ConfigOptionScope;

typedef enum
{
  OPTION_UNKNOWN = 0,
#define BWRAP_OPTION(id, name, arity, arguments, roles, scope, description) OPTION_##id,
#define BWRAP_FIELD(id, name, type, description)
#include "bwrap-config.def"
#undef BWRAP_FIELD
#undef BWRAP_OPTION
} ConfigOptionId;

typedef struct
{
  ConfigOptionId id;
  const char *name;
  int arity;
  const char *arguments;
  const char *roles;
  ConfigOptionScope scope;
  const char *description;
} ConfigOption;

static const ConfigOption config_options[] = {
#define BWRAP_OPTION(id, name, arity, arguments, roles, scope, description) \
  { OPTION_##id, name, arity, arguments, roles, CONFIG_##scope, description },
#define BWRAP_FIELD(id, name, type, description)
#include "bwrap-config.def"
#undef BWRAP_FIELD
#undef BWRAP_OPTION
};

static const ConfigOption *
config_option_lookup (const char *name, size_t length)
{
  size_t i;

  for (i = 0; i < sizeof (config_options) / sizeof (config_options[0]); i++)
    if (strlen (config_options[i].name) == length &&
        memcmp (config_options[i].name, name, length) == 0)
      return &config_options[i];

  return NULL;
}

BwrapOptionClass
bwrap_config_option_class (const char *name)
{
  const ConfigOption *option;
  char spelling[64];

  if (name == NULL || name[0] == '-' ||
      snprintf (spelling, sizeof (spelling), "--%s", name) >= (int) sizeof (spelling))
    return BWRAP_OPTION_CLASS_UNKNOWN;

  option = config_option_lookup (spelling, strlen (spelling));
  if (option == NULL || option->scope == CONFIG_SOURCE)
    return BWRAP_OPTION_CLASS_UNKNOWN;
  if (option->scope == CONFIG_CONTROL)
    return BWRAP_OPTION_CLASS_CONTROL;

#define BWRAP_LAYOUT(layout) if (option->id == OPTION_##layout) return BWRAP_OPTION_CLASS_LAYOUT;
#include "bwrap-layout.def"
#undef BWRAP_LAYOUT

#define BWRAP_ENVIRONMENT(environment) \
  if (option->id == OPTION_##environment) return BWRAP_OPTION_CLASS_ENVIRONMENT;
#include "bwrap-environment.def"
#undef BWRAP_ENVIRONMENT

  return BWRAP_OPTION_CLASS_PRIVILEGED;
}

static const struct
{
  const char *name;
  BwrapArgRole role;
} arg_role_names[] = {
  { "HOST_PATH", BWRAP_ARG_ROLE_HOST_PATH },
  { "SANDBOX_PATH", BWRAP_ARG_ROLE_SANDBOX_PATH },
  { "LINK_TARGET", BWRAP_ARG_ROLE_LINK_TARGET },
  { "FD", BWRAP_ARG_ROLE_FD },
  { "VALUE", BWRAP_ARG_ROLE_VALUE },
  { "NAME", BWRAP_ARG_ROLE_NAME },
  { "MODE", BWRAP_ARG_ROLE_MODE },
  { "SIZE", BWRAP_ARG_ROLE_SIZE },
  { "NUMBER", BWRAP_ARG_ROLE_NUMBER },
};

BwrapArgRole
bwrap_config_option_arg_role (const char *name, int index)
{
  const ConfigOption *option;
  const char *p;
  char spelling[64];
  int i;

  if (name == NULL || index < 0 || name[0] == '-' ||
      snprintf (spelling, sizeof (spelling), "--%s", name) >= (int) sizeof (spelling))
    return BWRAP_ARG_ROLE_NONE;

  option = config_option_lookup (spelling, strlen (spelling));
  if (option == NULL || index >= option->arity)
    return BWRAP_ARG_ROLE_NONE;

  p = option->roles;
  for (i = 0; ; i++)
    {
      const char *end = p;
      size_t len;
      size_t j;

      while (*end != '\0' && *end != ' ')
        end++;
      len = end - p;
      if (i == index)
        {
          for (j = 0; j < sizeof (arg_role_names) / sizeof (arg_role_names[0]); j++)
            if (strlen (arg_role_names[j].name) == len &&
                memcmp (arg_role_names[j].name, p, len) == 0)
              return arg_role_names[j].role;
          return BWRAP_ARG_ROLE_NONE;
        }
      if (*end == '\0')
        return BWRAP_ARG_ROLE_NONE;
      p = end + 1;
    }
}

BwrapConfigField
bwrap_config_field_id (const char *name)
{
  if (name == NULL)
    return BWRAP_CONFIG_FIELD_UNKNOWN;

#define BWRAP_OPTION(id, name, arity, arguments, roles, scope, description)
#define BWRAP_FIELD(id, spelling, type, description) \
  if (strcmp (name, spelling) == 0) return BWRAP_CONFIG_FIELD_##id;
#include "bwrap-config.def"
#undef BWRAP_FIELD
#undef BWRAP_OPTION

  return BWRAP_CONFIG_FIELD_UNKNOWN;
}

static const char docker_source_prefix[] = "docker://";

void
bwrap_source_options_clear (BwrapSourceOptions *source)
{
  free (source->owned_from);
  free (source->owned_writable);
  *source = (BwrapSourceOptions) { 0 };
}

const char *
bwrap_source_docker_image (const BwrapSourceOptions *source)
{
  if (source->from != NULL &&
      strncmp (source->from, docker_source_prefix,
               sizeof (docker_source_prefix) - 1) == 0)
    return source->from + sizeof (docker_source_prefix) - 1;

  return NULL;
}

int
bwrap_source_validate (const BwrapSourceOptions *source,
                       char                    **error)
{
  const char *image = bwrap_source_docker_image (source);

  if (image != NULL)
    {
      if (image[0] == '\0' || image[0] == '-')
        return set_error (error, "--from docker:// requires a Docker image reference");
    }
  else if (source->from != NULL && strcmp (source->from, "host") != 0)
    return set_error (error, "Invalid --from source '%s' (expected host or docker://REF)",
                      source->from);

  if (source->writable != NULL)
    {
      if (image == NULL)
        return set_error (error, "--writable requires --from docker://REF");
      if (source->writable[0] != '/')
        return set_error (error, "the writable directory must be an absolute path");
    }

  return 0;
}

int
bwrap_source_option (const char *option, const char *const *args,
                     int n_args, int *consumed, void *user_data,
                     char **error)
{
  BwrapSourceOptions *source = user_data;
  const char *equals = strchr (option, '=');
  size_t len = equals ? (size_t) (equals - option) : strlen (option);
  const ConfigOption *definition = config_option_lookup (option, len);
  const char *name;
  const char *value;
  const char **slot;
  char **owned;

  if (definition == NULL || definition->scope != CONFIG_SOURCE)
    return 1;

  name = definition->name;
  if (definition->id == OPTION_FROM)
    {
      slot = &source->from;
      owned = &source->owned_from;
    }
  else
    {
      slot = &source->writable;
      owned = &source->owned_writable;
    }

  value = equals ? equals + 1 : n_args > 0 ? args[0] : NULL;
  if (value == NULL || value[0] == '\0' || value[0] == '-')
    return set_error (error, "%s takes an argument", name);
  if (*slot != NULL)
    return set_error (error, "%s may be given only once", name);

  *owned = xstrdup (value);
  *slot = *owned;
  *consumed = equals ? 0 : 1;
  return 0;
}

static void
default_warn_handler (const char *message,
                      void       *user_data UNUSED)
{
  fprintf (stderr, "bwrap: %s\n", message);
}

void
bwrap_options_warn (bwrap_options *opts,
                    const char   *format,
                    ...)
{
  va_list args;
  char *message = NULL;
  int r;

  va_start (args, format);
  r = vasprintf (&message, format, args);
  va_end (args);

  if (r < 0)
    return;

  opts->warn_handler (message, opts->warn_user_data);
  free (message);
}

static void
warn_only_last_option (bwrap_options *opts,
                       const char   *name)
{
  bwrap_options_warn (opts, "Only the last %s option will take effect", name);
}

bwrap_options *
bwrap_options_new (void)
{
  bwrap_options *opts = xcalloc (sizeof (bwrap_options));

  opts->liveness_fd = -1;
  opts->opt_sandbox_uid = (uid_t) -1;
  opts->opt_sandbox_gid = (gid_t) -1;
  opts->opt_sync_fd = -1;
  opts->opt_block_fd = -1;
  opts->opt_userns_block_fd = -1;
  opts->opt_info_fd = -1;
  opts->opt_json_status_fd = -1;
  opts->opt_exec_fd = -1;
  opts->opt_setup_error_fd = -1;
  opts->opt_seccomp_fd = -1;
  opts->opt_userns_fd = -1;
  opts->opt_userns2_fd = -1;
  opts->opt_pidns_fd = -1;
  opts->next_perms = -1;
  opts->warn_handler = default_warn_handler;

  return opts;
}

void
bwrap_options_free (bwrap_options *opts)
{
  SetupOp *op;
  LockFile *lock;
  SeccompProgram *program;
  EnvOp *env_op;
  size_t i;

  if (opts == NULL)
    return;

  /* The options object owns the layer descriptors: whatever the engine did
   * not attach and close, we close here. */
  for (i = 0; i < opts->n_layers; i++)
    if (opts->layer_fds[i] >= 0)
      close (opts->layer_fds[i]);

  free (opts->layer_fds);
  opts->layer_fds = NULL;
  opts->n_layers = 0;
  free (opts->writable_dir);
  opts->writable_dir = NULL;
  free (opts->check_path);
  opts->check_path = NULL;

  for (op = opts->ops; op != NULL; )
    {
      SetupOp *next = op->next;

      free (op->source);
      free (op->dest);
      free (op);
      op = next;
    }

  for (lock = opts->lock_files; lock != NULL; )
    {
      LockFile *next = lock->next;

      free (lock->path);
      free (lock);
      lock = next;
    }

  for (program = opts->seccomp_programs; program != NULL; )
    {
      SeccompProgram *next = program->next;

      free (program->program.filter);
      free (program);
      program = next;
    }

  for (env_op = opts->env_ops; env_op != NULL; )
    {
      EnvOp *next = env_op->next;

      free (env_op->name);
      free (env_op->value);
      free (env_op);
      env_op = next;
    }

  strfreev (opts->command_argv);

  free (opts->add_seccomp_fds);

  free (opts->program_name);
  free (opts->opt_sandbox_hostname);
  free (opts->opt_chdir_path);
  free (opts->opt_exec_label);
  free (opts->opt_file_label);
  free (opts->opt_args_data);
  free (opts);
}

void
bwrap_options_set_warn_handler (bwrap_options *opts,
                               bwrap_warn_fn  handler,
                               void          *user_data)
{
  opts->warn_handler = handler != NULL ? handler : default_warn_handler;
  opts->warn_user_data = user_data;
}

const char *
bwrap_version_string (void)
{
  return PACKAGE_STRING;
}

void
bwrap_print_usage (FILE       *out,
                   const char *program_name)
{
  fprintf (out, "usage: %s [OPTIONS...] [--] COMMAND [ARGS...]\n"
                "       %s --check FILE\n\n",
           program_name ? program_name : "bwrap",
           program_name ? program_name : "bwrap");

  size_t i;

  for (i = 0; i < sizeof (config_options) / sizeof (config_options[0]); i++)
    {
      const ConfigOption *option = &config_options[i];

      fprintf (out, "    %s%s%s\n        %s\n",
               option->name, option->arguments[0] ? " " : "", option->arguments,
               option->description);
    }
}

bool
bwrap_options_help_requested (const bwrap_options *opts)
{
  return opts->help_requested;
}

bool
bwrap_options_version_requested (const bwrap_options *opts)
{
  return opts->version_requested;
}

bool
bwrap_options_has_command (const bwrap_options *opts)
{
  return opts->command_argc > 0;
}

bool
bwrap_options_check_requested (const bwrap_options *opts)
{
  return opts->check_requested;
}

const char *
bwrap_options_check_path (const bwrap_options *opts)
{
  return opts->check_path;
}

/* Appends a new zero-filled item to a singly linked list */
#define APPEND_NEW(opts, Type, head, tail) \
  ({ \
    Type *_append_new_item = xcalloc (sizeof (Type)); \
    \
    if ((opts)->tail != NULL) \
      (opts)->tail->next = _append_new_item; \
    else \
      (opts)->head = _append_new_item; \
    \
    (opts)->tail = _append_new_item; \
    _append_new_item; \
  })

static SetupOp *
setup_op_new (bwrap_options *opts,
              SetupOpType    type)
{
  SetupOp *op = APPEND_NEW (opts, SetupOp, ops, last_op);

  op->type = type;
  op->fd = -1;
  op->flags = 0;
  return op;
}

static LockFile *
lock_file_new (bwrap_options *opts,
               const char   *path)
{
  LockFile *lock = APPEND_NEW (opts, LockFile, lock_files, last_lock_file);

  lock->path = xstrdup (path);
  return lock;
}

static EnvOp *
env_op_new (bwrap_options *opts,
            EnvOpType      type)
{
  EnvOp *env_op = APPEND_NEW (opts, EnvOp, env_ops, last_env_op);

  env_op->type = type;
  return env_op;
}

int
bwrap_options_seccomp_load (bwrap_options *opts,
                            int           *fd,
                            char         **error)
{
  cleanup_free char *data = NULL;
  size_t len;
  SeccompProgram *self;

  data = load_file_data (*fd, &len);

  if (data == NULL)
    return set_error (error, "Can't read seccomp data: %s", strerror (errno));

  close (*fd);
  *fd = -1;

  if (len % 8 != 0)
    return set_error (error, "Invalid seccomp data, must be multiple of 8");

  self = APPEND_NEW (opts, SeccompProgram, seccomp_programs, last_seccomp_program);
  self->program.len = len / 8;
  self->program.filter = (struct sock_filter *) steal_pointer (&data);
  return 0;
}

int
bwrap_options_set_program_name (bwrap_options *opts,
                                const char   *argv0,
                                char        **error UNUSED)
{
  free (opts->program_name);
  opts->program_name = xstrdup (argv0);
  return 0;
}

int
bwrap_options_set_command (bwrap_options    *opts,
                           int               argc,
                           const char *const argv[],
                           char            **error UNUSED)
{
  int i;

  strfreev (opts->command_argv);
  opts->command_argv = NULL;
  opts->command_argc = 0;

  if (argc <= 0)
    return 0;

  opts->command_argv = xcalloc (sizeof (char *) * (argc + 1));
  for (i = 0; i < argc; i++)
    opts->command_argv[i] = xstrdup (argv[i]);

  opts->command_argc = argc;
  return 0;
}

int
bwrap_options_unshare (bwrap_options *opts,
                       unsigned       flags,
                       char         **error)
{
  if (flags & ~UNSHARE_FLAGS_ALL)
    return set_error (error, "Unknown unshare flags 0x%x", flags);

  if (flags & BWRAP_UNSHARE_ALL)
    {
      /* Keep this in order with the older (legacy) --unshare arguments,
       * we use the --try variants of user and cgroup, since we want
       * to support systems/kernels without support for those.
       */
      opts->opt_unshare_user_try = opts->opt_unshare_ipc = opts->opt_unshare_pid =
        opts->opt_unshare_uts = opts->opt_unshare_cgroup_try =
        opts->opt_unshare_net = TRUE;
    }

  /* Begin here the older individual --unshare variants */
  if (flags & BWRAP_UNSHARE_USER)
    opts->opt_unshare_user = TRUE;
  if (flags & BWRAP_UNSHARE_USER_TRY)
    opts->opt_unshare_user_try = TRUE;
  if (flags & BWRAP_UNSHARE_IPC)
    opts->opt_unshare_ipc = TRUE;
  if (flags & BWRAP_UNSHARE_PID)
    opts->opt_unshare_pid = TRUE;
  if (flags & BWRAP_UNSHARE_NET)
    opts->opt_unshare_net = TRUE;
  if (flags & BWRAP_UNSHARE_UTS)
    opts->opt_unshare_uts = TRUE;
  if (flags & BWRAP_UNSHARE_CGROUP)
    opts->opt_unshare_cgroup = TRUE;
  if (flags & BWRAP_UNSHARE_CGROUP_TRY)
    opts->opt_unshare_cgroup_try = TRUE;

  /* Begin here the newer --share variants */
  if (flags & BWRAP_SHARE_NET)
    opts->opt_unshare_net = FALSE;
  /* End --share variants, other arguments begin */

  return 0;
}

static int
set_fd_option (bwrap_options *opts,
               int           *field,
               const char    *name,
               int            fd,
               char         **error UNUSED)
{
  if (*field != -1)
    warn_only_last_option (opts, name);

  *field = fd;
  return 0;
}

int
bwrap_options_set_userns_fd (bwrap_options *opts,
                             int            fd,
                             char         **error)
{
  return set_fd_option (opts, &opts->opt_userns_fd, "--userns", fd, error);
}

int
bwrap_options_set_userns2_fd (bwrap_options *opts,
                              int            fd,
                              char         **error)
{
  return set_fd_option (opts, &opts->opt_userns2_fd, "--userns2", fd, error);
}

int
bwrap_options_set_pidns_fd (bwrap_options *opts,
                            int            fd,
                            char         **error)
{
  return set_fd_option (opts, &opts->opt_pidns_fd, "--pidns", fd, error);
}

int
bwrap_options_disable_userns (bwrap_options *opts,
                              char         **error UNUSED)
{
  opts->opt_disable_userns = TRUE;
  return 0;
}

int
bwrap_options_assert_userns_disabled (bwrap_options *opts,
                                      char         **error UNUSED)
{
  opts->opt_assert_userns_disabled = TRUE;
  return 0;
}

int
bwrap_options_set_uid (bwrap_options *opts,
                       uid_t          uid,
                       char         **error UNUSED)
{
  if (opts->opt_sandbox_uid != (uid_t) -1)
    warn_only_last_option (opts, "--uid");

  opts->opt_sandbox_uid = uid;
  return 0;
}

int
bwrap_options_set_gid (bwrap_options *opts,
                       gid_t          gid,
                       char         **error UNUSED)
{
  if (opts->opt_sandbox_gid != (gid_t) -1)
    warn_only_last_option (opts, "--gid");

  opts->opt_sandbox_gid = gid;
  return 0;
}

int
bwrap_options_set_hostname (bwrap_options *opts,
                            const char   *hostname,
                            char         **error UNUSED)
{
  SetupOp *op;

  if (opts->opt_sandbox_hostname != NULL)
    warn_only_last_option (opts, "--hostname");

  op = setup_op_new (opts, SETUP_SET_HOSTNAME);
  op->dest = xstrdup (hostname);
  op->flags = NO_CREATE_DEST;

  free (opts->opt_sandbox_hostname);
  opts->opt_sandbox_hostname = xstrdup (hostname);

  return 0;
}

int
bwrap_options_set_chdir (bwrap_options *opts,
                         const char   *path,
                         char         **error UNUSED)
{
  if (opts->opt_chdir_path != NULL)
    warn_only_last_option (opts, "--chdir");

  free (opts->opt_chdir_path);
  opts->opt_chdir_path = xstrdup (path);
  return 0;
}

int
bwrap_options_set_unknown_option_handler (bwrap_options          *opts,
                                          bwrap_unknown_option_fn handler,
                                          void                   *user_data)
{
  opts->unknown_option_handler = handler;
  opts->unknown_option_user_data = user_data;
  return 0;
}

int
bwrap_options_set_base_env (bwrap_options     *opts,
                            const char *const *entries,
                            size_t             n_entries,
                            char             **error)
{
  EnvOp *head = NULL;
  EnvOp *tail = NULL;
  size_t i;

  if (opts->base_env_set)
    return set_error (error, "the base environment was already set");

  opts->base_env_set = true;

  /* The entries go in front of everything already recorded, so that the
   * operations of the command line are applied after them. */
  for (i = 0; i <= n_entries; i++)
    {
      EnvOp *env_op = xcalloc (sizeof (EnvOp));

      if (i == 0)
        env_op->type = ENV_OP_CLEAR;
      else
        {
          const char *equals = strchr (entries[i - 1], '=');

          if (equals == NULL)
            {
              free (env_op);
              continue;
            }

          size_t name_length = (size_t) (equals - entries[i - 1]);

          env_op->type = ENV_OP_SET;
          env_op->name = xmalloc (name_length + 1);
          memcpy (env_op->name, entries[i - 1], name_length);
          env_op->name[name_length] = '\0';
          env_op->value = xstrdup (equals + 1);
        }

      if (tail == NULL)
        head = env_op;
      else
        tail->next = env_op;
      tail = env_op;
    }

  if (tail != NULL)
    {
      tail->next = opts->env_ops;
      opts->env_ops = head;
      if (opts->last_env_op == NULL)
        opts->last_env_op = tail;
    }

  (void) error;
  return 0;
}

int
bwrap_options_clearenv (bwrap_options *opts,
                        char         **error UNUSED)
{
  env_op_new (opts, ENV_OP_CLEAR);
  return 0;
}

int
bwrap_options_setenv (bwrap_options *opts,
                      const char   *name,
                      const char   *value,
                      char         **error UNUSED)
{
  EnvOp *env_op = env_op_new (opts, ENV_OP_SET);

  env_op->name = xstrdup (name);
  env_op->value = xstrdup (value);
  return 0;
}

int
bwrap_options_unsetenv (bwrap_options *opts,
                        const char   *name,
                        char         **error UNUSED)
{
  EnvOp *env_op = env_op_new (opts, ENV_OP_UNSET);

  env_op->name = xstrdup (name);
  return 0;
}

static int
add_bind_op (bwrap_options *opts,
             SetupOpType    type,
             const char   *source,
             const char   *dest,
             int            try,
             char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, type);

  op->source = xstrdup (source);
  op->dest = xstrdup (dest);
  if (try)
    op->flags = ALLOW_NOTEXIST;

  return 0;
}

int
bwrap_options_bind (bwrap_options *opts,
                    const char   *source,
                    const char   *dest,
                    int            try,
                    char         **error)
{
  return add_bind_op (opts, SETUP_BIND_MOUNT, source, dest, try, error);
}

int
bwrap_options_ro_bind (bwrap_options *opts,
                       const char   *source,
                       const char   *dest,
                       int            try,
                       char         **error)
{
  return add_bind_op (opts, SETUP_RO_BIND_MOUNT, source, dest, try, error);
}

int
bwrap_options_dev_bind (bwrap_options *opts,
                        const char   *source,
                        const char   *dest,
                        int            try,
                        char         **error)
{
  return add_bind_op (opts, SETUP_DEV_BIND_MOUNT, source, dest, try, error);
}

static int
add_dest_op (bwrap_options *opts,
             SetupOpType    type,
             const char   *dest,
             char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, type);

  op->dest = xstrdup (dest);
  return 0;
}

int
bwrap_options_remount_ro (bwrap_options *opts,
                          const char   *dest,
                          char         **error)
{
  return add_dest_op (opts, SETUP_REMOUNT_RO_NO_RECURSIVE, dest, error);
}

int
bwrap_options_proc (bwrap_options *opts,
                    const char   *dest,
                    char         **error)
{
  return add_dest_op (opts, SETUP_MOUNT_PROC, dest, error);
}

int
bwrap_options_dev (bwrap_options *opts,
                   const char   *dest,
                   char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, SETUP_MOUNT_DEV);

  op->dest = xstrdup (dest);
  opts->opt_needs_devpts = TRUE;
  return 0;
}

int
bwrap_options_tmpfs (bwrap_options *opts,
                     const char   *dest,
                     char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, SETUP_MOUNT_TMPFS);

  op->dest = xstrdup (dest);

  /* We historically hard-coded the mode of a tmpfs as 0755. */
  if (opts->next_perms >= 0)
    op->perms = opts->next_perms;
  else
    op->perms = 0755;

  opts->next_perms = -1;

  /* If the option is unset, next_size_arg is zero, which results in
   * the default tmpfs size. This is exactly what we want. */
  op->size = opts->next_size_arg;

  opts->next_size_arg = 0;
  return 0;
}

int
bwrap_options_mqueue (bwrap_options *opts,
                      const char   *dest,
                      char         **error)
{
  return add_dest_op (opts, SETUP_MOUNT_MQUEUE, dest, error);
}

int
bwrap_options_dir (bwrap_options *opts,
                   const char   *dest,
                   char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, SETUP_MAKE_DIR);

  op->dest = xstrdup (dest);

  /* We historically hard-coded the mode of a --dir as 0755. */
  if (opts->next_perms >= 0)
    op->perms = opts->next_perms;
  else
    op->perms = 0755;

  opts->next_perms = -1;
  return 0;
}

static int
add_fd_op (bwrap_options *opts,
           SetupOpType    type,
           int            fd,
           const char   *dest,
           int            default_perms,
           char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, type);

  op->fd = fd;
  op->dest = xstrdup (dest);

  if (opts->next_perms >= 0)
    op->perms = opts->next_perms;
  else
    op->perms = default_perms;

  opts->next_perms = -1;
  return 0;
}

int
bwrap_options_file (bwrap_options *opts,
                    int            fd,
                    const char   *dest,
                    char         **error)
{
  /* We historically hard-coded the mode of a --file as 0666. */
  return add_fd_op (opts, SETUP_MAKE_FILE, fd, dest, 0666, error);
}

int
bwrap_options_bind_data (bwrap_options *opts,
                         int            fd,
                         const char   *dest,
                         char         **error)
{
  /* This is consistent with previous bubblewrap behaviour:
   * before implementing --perms, we took the permissions
   * given to us by mkstemp(), which are documented to be 0600. */
  return add_fd_op (opts, SETUP_MAKE_BIND_FILE, fd, dest, 0600, error);
}

int
bwrap_options_ro_bind_data (bwrap_options *opts,
                            int            fd,
                            const char   *dest,
                            char         **error)
{
  /* This is consistent with previous bubblewrap behaviour:
   * before implementing --perms, we took the permissions
   * given to us by mkstemp(), which are documented to be 0600. */
  return add_fd_op (opts, SETUP_MAKE_RO_BIND_FILE, fd, dest, 0600, error);
}

int
bwrap_options_symlink (bwrap_options *opts,
                       const char   *target,
                       const char   *dest,
                       char         **error UNUSED)
{
  SetupOp *op = setup_op_new (opts, SETUP_MAKE_SYMLINK);

  op->source = xstrdup (target);
  op->dest = xstrdup (dest);
  return 0;
}

int
bwrap_options_chmod (bwrap_options *opts,
                     unsigned       perms,
                     const char   *path,
                     char         **error)
{
  SetupOp *op;

  if (perms > 07777)
    return set_error (error, "--chmod takes an octal argument <= 07777");

  op = setup_op_new (opts, SETUP_CHMOD);
  op->flags = NO_CREATE_DEST;
  op->perms = (int) perms;
  op->dest = xstrdup (path);
  return 0;
}

static int
next_perms_check_twice (bwrap_options *opts,
                        char         **error)
{
  if (opts->next_perms != -1)
    return set_error (error, "--perms given twice for the same action");

  return 0;
}

static int
next_perms_apply (bwrap_options *opts,
                  unsigned long  perms,
                  char         **error)
{
  if (perms > 07777)
    return set_error (error, "--perms takes an octal argument <= 07777");

  opts->next_perms = (int) perms;
  return 0;
}

int
bwrap_options_next_perms (bwrap_options *opts,
                          unsigned       octal_perms,
                          char         **error)
{
  if (next_perms_check_twice (opts, error) != 0)
    return -1;

  return next_perms_apply (opts, octal_perms, error);
}

int
bwrap_options_next_size (bwrap_options *opts,
                         size_t         bytes,
                         char         **error)
{
  if (opts->next_size_arg != 0)
    return set_error (error, "--size given twice for the same action");

  if (bytes == 0)
    return set_error (error, "--size takes a non-zero number of bytes");

  if (bytes > MAX_TMPFS_BYTES)
    return set_error (error, "--size (for tmpfs) is limited to %zu", MAX_TMPFS_BYTES);

  opts->next_size_arg = bytes;
  opts->size_option_used = TRUE;
  return 0;
}

int
bwrap_options_set_exec_label (bwrap_options *opts,
                              const char   *label,
                              char         **error)
{
  if (opts->opt_exec_label != NULL)
    warn_only_last_option (opts, "--exec-label");

  if (label_validate (label, error) != 0)
    return -1;

  free (opts->opt_exec_label);
  opts->opt_exec_label = xstrdup (label);
  return 0;
}

int
bwrap_options_set_file_label (bwrap_options *opts,
                              const char   *label,
                              char         **error)
{
  if (opts->opt_file_label != NULL)
    warn_only_last_option (opts, "--file-label");

  if (label_validate (label, error) != 0)
    return -1;

  free (opts->opt_file_label);
  opts->opt_file_label = xstrdup (label);
  return 0;
}

int
bwrap_options_cap_add (bwrap_options *opts,
                       const char   *cap_name,
                       char         **error)
{
  cap_value_t cap;

  opts->opt_cap_add_or_drop_used = TRUE;

  if (strcasecmp (cap_name, "ALL") == 0)
    {
      opts->requested_caps[0] = opts->requested_caps[1] = 0xFFFFFFFF;
      return 0;
    }

  if (cap_from_name (cap_name, &cap) < 0)
    return set_error (error, "unknown cap: %s", cap_name);

  if (cap < 32)
    opts->requested_caps[0] |= CAP_TO_MASK_0 (cap);
  else
    opts->requested_caps[1] |= CAP_TO_MASK_1 (cap - 32);

  return 0;
}

int
bwrap_options_cap_drop (bwrap_options *opts,
                        const char   *cap_name,
                        char         **error)
{
  cap_value_t cap;

  opts->opt_cap_add_or_drop_used = TRUE;

  if (strcasecmp (cap_name, "ALL") == 0)
    {
      opts->requested_caps[0] = opts->requested_caps[1] = 0;
      return 0;
    }

  if (cap_from_name (cap_name, &cap) < 0)
    return set_error (error, "unknown cap: %s", cap_name);

  if (cap < 32)
    opts->requested_caps[0] &= ~CAP_TO_MASK_0 (cap);
  else
    opts->requested_caps[1] &= ~CAP_TO_MASK_1 (cap - 32);

  return 0;
}

int
bwrap_options_lock_file (bwrap_options *opts,
                         const char   *dest,
                         char         **error UNUSED)
{
  (void) lock_file_new (opts, dest);
  return 0;
}

int
bwrap_options_new_session (bwrap_options *opts,
                           char         **error UNUSED)
{
  opts->opt_new_session = TRUE;
  return 0;
}

int
bwrap_options_die_with_parent (bwrap_options *opts,
                               char         **error UNUSED)
{
  opts->opt_die_with_parent = TRUE;
  return 0;
}

int
bwrap_options_as_pid_1 (bwrap_options *opts,
                        char         **error UNUSED)
{
  opts->opt_as_pid_1 = TRUE;
  return 0;
}

int
bwrap_options_set_sync_fd (bwrap_options *opts,
                           int            fd,
                           char         **error)
{
  return set_fd_option (opts, &opts->opt_sync_fd, "--sync-fd", fd, error);
}

int
bwrap_options_set_block_fd (bwrap_options *opts,
                            int            fd,
                            char         **error)
{
  return set_fd_option (opts, &opts->opt_block_fd, "--block-fd", fd, error);
}

int
bwrap_options_set_userns_block_fd (bwrap_options *opts,
                                   int            fd,
                                   char         **error)
{
  return set_fd_option (opts, &opts->opt_userns_block_fd, "--userns-block-fd", fd, error);
}

int
bwrap_options_set_info_fd (bwrap_options *opts,
                           int            fd,
                           char         **error)
{
  return set_fd_option (opts, &opts->opt_info_fd, "--info-fd", fd, error);
}

int
bwrap_options_set_json_status_fd (bwrap_options *opts,
                                  int            fd,
                                  char         **error)
{
  return set_fd_option (opts, &opts->opt_json_status_fd, "--json-status-fd", fd, error);
}

int
bwrap_options_set_exec_fd (bwrap_options *opts,
                           int            fd,
                           char         **error)
{
  return set_fd_option (opts, &opts->opt_exec_fd, "--exec-fd", fd, error);
}

int
bwrap_options_set_setup_error_fd (bwrap_options *opts,
                                  int            fd,
                                  char         **error)
{
  return set_fd_option (opts, &opts->opt_setup_error_fd, "--setup-error-fd", fd, error);
}

int
bwrap_options_get_setup_error_fd (const bwrap_options *opts)
{
  return opts->opt_setup_error_fd;
}

int
bwrap_options_seccomp_fd (bwrap_options *opts,
                          int            fd,
                          char         **error)
{
  if (opts->n_add_seccomp_fds > 0)
    return set_error (error, "--seccomp cannot be combined with --add-seccomp-fd");

  return set_fd_option (opts, &opts->opt_seccomp_fd, "--seccomp", fd, error);
}

int
bwrap_options_add_seccomp_fd (bwrap_options *opts,
                              int            fd,
                              char         **error)
{
  int *fds;

  if (opts->opt_seccomp_fd != -1)
    return set_error (error, "--add-seccomp-fd cannot be combined with --seccomp");

  fds = xcalloc (sizeof (int) * (opts->n_add_seccomp_fds + 1));
  if (opts->n_add_seccomp_fds > 0)
    memcpy (fds, opts->add_seccomp_fds, sizeof (int) * opts->n_add_seccomp_fds);

  fds[opts->n_add_seccomp_fds] = fd;
  free (opts->add_seccomp_fds);
  opts->add_seccomp_fds = fds;
  opts->n_add_seccomp_fds++;

  return 0;
}

static int
parse_fd (const char *str,
          int        *fd,
          char      **error)
{
  char *endptr;
  long the_fd;

  the_fd = strtol (str, &endptr, 10);
  if (str[0] == 0 || endptr[0] != 0 || the_fd < 0)
    return set_error (error, "Invalid fd: %s", str);

  *fd = (int) the_fd;
  return 0;
}

static int
parse_id (const char *str,
          const char *what,
          long       *id,
          char      **error)
{
  char *endptr;
  long the_id;

  the_id = strtol (str, &endptr, 10);
  if (str[0] == 0 || endptr[0] != 0 || the_id < 0)
    return set_error (error, "Invalid %s: %s", what, str);

  *id = the_id;
  return 0;
}

static int
parse_octal (const char    *str,
             const char    *option_name,
             unsigned long *perms,
             char         **error)
{
  char *endptr = NULL;

  *perms = strtoul (str, &endptr, 8);

  if (str[0] == '\0'
      || endptr == NULL
      || *endptr != '\0'
      || *perms > 07777)
    return set_error (error, "%s takes an octal argument <= 07777", option_name);

  return 0;
}

static int parse_args_recurse (bwrap_options  *opts,
                               int            *argcp,
                               const char  ***argvp,
                               bool            in_file,
                               bool            single_option,
                               int            *total_parsed_argc_p,
                               char          **error);

int
bwrap_options_parse_args_fd (bwrap_options *opts,
                             int            fd,
                             char         **error)
{
  const char *p, *data_end;
  size_t data_len;
  cleanup_free const char **data_argv = NULL;
  const char **data_argv_copy;
  int data_argc = 0;
  int total_parsed_argc = 0;
  int i;

  /* opt_args_data is essentially a recursive argv array, which we must
   * keep allocated until exit time, since its argv entries get used
   * by the other cases in parse_args_recurse() when we recurse. */
  free (opts->opt_args_data);
  opts->opt_args_data = load_file_data (fd, &data_len);
  if (opts->opt_args_data == NULL)
    return set_error (error, "Can't read --args data: %s", strerror (errno));

  (void) close (fd);

  data_end = opts->opt_args_data + data_len;

  p = opts->opt_args_data;
  while (p != NULL && p < data_end)
    {
      data_argc++;
      total_parsed_argc++;
      if (total_parsed_argc > MAX_ARGS)
        return set_error (error, "Exceeded maximum number of arguments %u", MAX_ARGS);
      p = memchr (p, 0, data_end - p);
      if (p != NULL)
        p++;
    }

  data_argv = xcalloc (sizeof (char *) * (data_argc + 1));

  i = 0;
  p = opts->opt_args_data;
  while (p != NULL && p < data_end)
    {
      /* Note: load_file_data always adds a nul terminator, so this is safe
       * even for the last string. */
      data_argv[i++] = p;
      p = memchr (p, 0, data_end - p);
      if (p != NULL)
        p++;
    }

  data_argv_copy = data_argv; /* Don't change data_argv, we need to free it */
  return parse_args_recurse (opts, &data_argc, &data_argv_copy, TRUE, FALSE,
                             &total_parsed_argc, error);
}

static int
parse_args_recurse (bwrap_options  *opts,
                    int            *argcp,
                    const char  ***argvp,
                    bool            in_file,
                    bool            single_option,
                    int            *total_parsed_argc_p,
                    char          **error)
{
  /* A NULL options object checks syntax without applying anything. */
  const bool apply = opts != NULL;
  int argc = *argcp;
  const char **argv = *argvp;

  if (*total_parsed_argc_p > MAX_ARGS)
    return set_error (error, "Exceeded maximum number of arguments %u", MAX_ARGS);

  while (argc > 0)
    {
      const char *arg = argv[0];
      int the_fd;
      long the_id;
      unsigned long perms;

      const ConfigOption *definition = config_option_lookup (arg, strlen (arg));
      ConfigOptionId id = definition != NULL ? definition->id : OPTION_UNKNOWN;
      int consumed = definition != NULL ? definition->arity : 0;

      if (strcmp (arg, "--") == 0)
        {
          argv++;
          argc--;
          break;
        }
      if (*arg != '-')
        break;

      if (definition != NULL && definition->scope == CONFIG_CONTROL && single_option)
        return set_error (error, "Configuration does not support %s", arg);
      if (id == OPTION_ARGS && in_file)
        return set_error (error, "--args not supported in arguments file");
      if (id == OPTION_CHECK && in_file)
        return set_error (error, "--check not supported in arguments file");
      if (definition != NULL && definition->scope != CONFIG_SOURCE && argc <= consumed)
        {
          if (consumed == 2)
            return set_error (error, "%s takes two arguments", arg);
          if (id == OPTION_CHDIR)
            return set_error (error, "--chdir takes one argument");
          return set_error (error, "%s takes an argument", arg);
        }

      switch (id)
        {
        case OPTION_HELP:
          opts->help_requested = TRUE;
          *argcp = 0;
          *argvp = argv;
          return 0;
        case OPTION_VERSION:
          opts->version_requested = TRUE;
          *argcp = 0;
          *argvp = argv;
          return 0;
        case OPTION_CHECK:
          /* --check names the document in place of a command line, so the
           * invocation ends there: anything after the file is a mistake. */
          if (argc != 1 + consumed)
            return set_error (error, "%s takes exactly one file", arg);
          opts->check_requested = TRUE;
          opts->check_path = xstrdup (argv[1]);
          *argcp = 0;
          *argvp = argv;
          return 0;
        case OPTION_ARGS:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_parse_args_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_ALL:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_ALL, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_USER:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_USER, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_USER_TRY:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_USER_TRY, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_IPC:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_IPC, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_PID:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_PID, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_NET:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_NET, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_UTS:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_UTS, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_CGROUP:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_CGROUP, error) != 0)
            return -1;
          break;
        case OPTION_UNSHARE_CGROUP_TRY:
          if (apply && bwrap_options_unshare (opts, BWRAP_UNSHARE_CGROUP_TRY, error) != 0)
            return -1;
          break;
        case OPTION_SHARE_NET:
          if (apply && bwrap_options_unshare (opts, BWRAP_SHARE_NET, error) != 0)
            return -1;
          break;
        case OPTION_CHDIR:
          if (apply && bwrap_options_set_chdir (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_DISABLE_USERNS:
          if (apply && bwrap_options_disable_userns (opts, error) != 0)
            return -1;
          break;
        case OPTION_ASSERT_USERNS_DISABLED:
          if (apply && bwrap_options_assert_userns_disabled (opts, error) != 0)
            return -1;
          break;
        case OPTION_REMOUNT_RO:
          if (apply && bwrap_options_remount_ro (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_BIND:
        case OPTION_BIND_TRY:
          if (apply && bwrap_options_bind (opts, argv[1], argv[2],
                                  id == OPTION_BIND_TRY, error) != 0)
            return -1;
          break;
        case OPTION_RO_BIND:
        case OPTION_RO_BIND_TRY:
          if (apply && bwrap_options_ro_bind (opts, argv[1], argv[2],
                                     id == OPTION_RO_BIND_TRY, error) != 0)
            return -1;
          break;
        case OPTION_DEV_BIND:
        case OPTION_DEV_BIND_TRY:
          if (apply && bwrap_options_dev_bind (opts, argv[1], argv[2],
                                      id == OPTION_DEV_BIND_TRY, error) != 0)
            return -1;
          break;
        case OPTION_PROC:
          if (apply && bwrap_options_proc (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_EXEC_LABEL:
          if (apply && bwrap_options_set_exec_label (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_FILE_LABEL:
          if (apply && bwrap_options_set_file_label (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_DEV:
          if (apply && bwrap_options_dev (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_TMPFS:
          if (apply && bwrap_options_tmpfs (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_MQUEUE:
          if (apply && bwrap_options_mqueue (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_DIR:
          if (apply && bwrap_options_dir (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_FILE:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_file (opts, the_fd, argv[2], error) != 0)
            return -1;
          break;
        case OPTION_BIND_DATA:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_bind_data (opts, the_fd, argv[2], error) != 0)
            return -1;
          break;
        case OPTION_RO_BIND_DATA:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_ro_bind_data (opts, the_fd, argv[2], error) != 0)
            return -1;
          break;
        case OPTION_SYMLINK:
          if (apply && bwrap_options_symlink (opts, argv[1], argv[2], error) != 0)
            return -1;
          break;
        case OPTION_LOCK_FILE:
          if (apply && bwrap_options_lock_file (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_EXEC_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_exec_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_SETUP_ERROR_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_setup_error_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_SYNC_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_sync_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_BLOCK_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_block_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_USERNS_BLOCK_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_userns_block_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_INFO_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_info_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_JSON_STATUS_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_json_status_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_SECCOMP:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_seccomp_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_ADD_SECCOMP_FD:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_add_seccomp_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_USERNS:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_userns_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_USERNS2:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_userns2_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_PIDNS:
          if (parse_fd (argv[1], &the_fd, error) != 0)
            return -1;

          if (apply && bwrap_options_set_pidns_fd (opts, the_fd, error) != 0)
            return -1;
          break;
        case OPTION_CLEARENV:
          if (apply && bwrap_options_clearenv (opts, error) != 0)
            return -1;
          break;
        case OPTION_SETENV:
          if (apply && bwrap_options_setenv (opts, argv[1], argv[2], error) != 0)
            return -1;
          break;
        case OPTION_UNSETENV:
          if (apply && bwrap_options_unsetenv (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_UID:
          if (parse_id (argv[1], "uid", &the_id, error) != 0)
            return -1;

          if (apply && bwrap_options_set_uid (opts, (uid_t) the_id, error) != 0)
            return -1;
          break;
        case OPTION_GID:
          if (parse_id (argv[1], "gid", &the_id, error) != 0)
            return -1;

          if (apply && bwrap_options_set_gid (opts, (gid_t) the_id, error) != 0)
            return -1;
          break;
        case OPTION_HOSTNAME:
          if (apply && bwrap_options_set_hostname (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_NEW_SESSION:
          if (apply && bwrap_options_new_session (opts, error) != 0)
            return -1;
          break;
        case OPTION_DIE_WITH_PARENT:
          if (apply && bwrap_options_die_with_parent (opts, error) != 0)
            return -1;
          break;
        case OPTION_AS_PID_1:
          if (apply && bwrap_options_as_pid_1 (opts, error) != 0)
            return -1;
          break;
        case OPTION_CAP_ADD:
          if (apply && bwrap_options_cap_add (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_CAP_DROP:
          if (apply && bwrap_options_cap_drop (opts, argv[1], error) != 0)
            return -1;
          break;
        case OPTION_PERMS:
          if (apply && next_perms_check_twice (opts, error) != 0)
            return -1;

          if (parse_octal (argv[1], "--perms", &perms, error) != 0)
            return -1;

          if (apply && next_perms_apply (opts, perms, error) != 0)
            return -1;
          break;
        case OPTION_SIZE:
          {
            unsigned long long size;
            char *endptr = NULL;

            errno = 0;  /* reset errno so we can detect ERANGE from strtoull */

            size = strtoull (argv[1], &endptr, 0);

            /* isdigit: Not only check that the first digit is not '\0', but
             * simultaneously guard against negative numbers or preceding
             * spaces. */
            if (errno != 0  /* from strtoull */
                || !isdigit (argv[1][0])
                || endptr == NULL
                || *endptr != '\0'
                || size == 0)
              return set_error (error, "--size takes a non-zero number of bytes");

            if (apply && bwrap_options_next_size (opts, (size_t) size, error) != 0)
              return -1;
          }
          break;
        case OPTION_CHMOD:
          if (parse_octal (argv[1], "--chmod", &perms, error) != 0)
            return -1;

          if (apply && bwrap_options_chmod (opts, (unsigned) perms, argv[2], error) != 0)
            return -1;
          break;
        case OPTION_FROM:
        case OPTION_WRITABLE:
        case OPTION_UNKNOWN:
        default:
          if (!apply)
            return 1; /* Frontends may recognize additional options. */
          if (opts->unknown_option_handler == NULL)
            return set_error (error, "Unknown option %s", arg);

          consumed = 0;
          {
            int handled = opts->unknown_option_handler (arg, argv + 1, argc - 1,
                                                        &consumed,
                                                        opts->unknown_option_user_data,
                                                        error);

            if (handled < 0)
              return -1;
            if (handled > 0 || consumed < 0 || consumed > argc - 1)
              return set_error (error, "Unknown option %s", arg);
          }
          break;
        }

      /* Source selectors are top-level configuration, not entries in the
       * ordered operation stream. Unknown extension options still form a
       * barrier unless the preceding modifier was consumed. */
      if (apply && (definition == NULL ||
                    (definition->scope != CONFIG_MODIFIER && definition->scope != CONFIG_SOURCE)))
        {
          if (opts->next_perms >= 0)
            return set_error (error, "--perms must be followed by an option that creates a file");
          if (opts->next_size_arg != 0)
            return set_error (error, "--size must be followed by --tmpfs");
        }

      argv += 1 + consumed;
      argc -= 1 + consumed;
      if (single_option)
        break;
    }

  *argcp = argc;
  *argvp = argv;
  return 0;
}

int
bwrap_options_parse_argv (bwrap_options    *opts,
                          int               argc,
                          const char *const argv[],
                          char            **error)
{
  int total_parsed_argc = argc;
  const char **argvp = (const char **) argv;

  if (parse_args_recurse (opts, &argc, &argvp, FALSE, FALSE,
                          &total_parsed_argc, error) != 0)
    return -1;

  if (opts->help_requested || opts->version_requested || opts->check_requested)
    return 0;

  /* Embedders can parse just the options and supply the command later. */
  if (argc == 0)
    return bwrap_options_set_command (opts, 0, NULL, error);

  return bwrap_options_finish_config (opts, argc, (const char *const *) argvp, error);
}

static int
config_option (bwrap_options    *opts,
               const char       *name,
               int               argc,
               const char *const argv[],
               char            **error)
{
  cleanup_free char *option = NULL;
  cleanup_free const char **tokens = NULL;
  const char **cursor;
  int remaining;
  int total;
  int status;
  int i;

  if (name == NULL || name[0] == '\0' || name[0] == '-' || strchr (name, '=') != NULL)
    return set_error (error, "Invalid configuration option name (expected a name without -- or =)");

  if (argc < 0 || argc >= MAX_ARGS || (argc > 0 && argv == NULL))
    return set_error (error, "Invalid argument count for configuration option --%s", name);

  for (i = 0; i < argc; i++)
    if (argv[i] == NULL)
      return set_error (error, "Configuration option --%s has a missing argument", name);

  option = xasprintf ("--%s", name);
  tokens = xcalloc (sizeof (*tokens) * (argc + 2));
  tokens[0] = option;
  for (i = 0; i < argc; i++)
    tokens[i + 1] = argv[i];

  remaining = total = argc + 1;
  cursor = tokens;
  status = parse_args_recurse (opts, &remaining, &cursor, FALSE, TRUE, &total, error);
  if (status != 0)
    return status;
  if (remaining != 0)
    return set_error (error, "Configuration option --%s has %d extra argument(s)", name, remaining);

  return 0;
}

int
bwrap_options_apply_config_option (bwrap_options    *opts,
                                   const char       *name,
                                   int               argc,
                                   const char *const argv[],
                                   char            **error)
{
  return config_option (opts, name, argc, argv, error);
}

int
bwrap_config_validate_option (const char       *name,
                              int               argc,
                              const char *const argv[],
                              char            **error)
{
  return config_option (NULL, name, argc, argv, error);
}

int
bwrap_config_validate_command (int               argc,
                               const char *const argv[],
                               char            **error)
{
  int i;

  if (argc <= 0 || argv == NULL || argv[0] == NULL || argv[0][0] == '\0')
    return set_error (error, "Configuration requires a non-empty command");
  if (argc > MAX_ARGS)
    return set_error (error, "Exceeded maximum number of arguments %u", MAX_ARGS);
  for (i = 1; i < argc; i++)
    if (argv[i] == NULL)
      return set_error (error, "Configuration command has a missing argument");

  return 0;
}

int
bwrap_options_finish_config (bwrap_options    *opts,
                             int               argc,
                             const char *const argv[],
                             char            **error)
{
  if (opts->next_perms >= 0)
    return set_error (error, "--perms must be followed by an option that creates a file");
  if (opts->next_size_arg != 0)
    return set_error (error, "--size must be followed by --tmpfs");

  if (bwrap_config_validate_command (argc, argv, error) != 0)
    return -1;

  if (bwrap_options_unshare (opts, BWRAP_UNSHARE_PID, error) != 0 ||
      bwrap_options_die_with_parent (opts, error) != 0)
    return -1;

  return bwrap_options_set_command (opts, argc, argv, error);
}

int
bwrap_options_set_rootfs_layers (bwrap_options *opts,
                                 const int     *layer_fds,
                                 size_t          n_layers,
                                 const char     *writable_dir,
                                 char          **error)
{
  size_t i;

  if (n_layers == 0)
    return set_error (error, "at least one layer is needed");

  for (i = 0; i < n_layers; i++)
    if (layer_fds[i] < 0)
      return set_error (error, "layer %zu is not a descriptor", i);

  if (writable_dir != NULL && writable_dir[0] != '/')
    return set_error (error, "the writable directory must be an absolute path");

  if (opts->layer_fds != NULL)
    {
      for (i = 0; i < opts->n_layers; i++)
        if (opts->layer_fds[i] >= 0)
          close (opts->layer_fds[i]);

      free (opts->layer_fds);
      opts->layer_fds = NULL;
      opts->n_layers = 0;
    }

  free (opts->writable_dir);
  opts->writable_dir = NULL;

  opts->layer_fds = xcalloc (sizeof (int) * n_layers);
  memcpy (opts->layer_fds, layer_fds, sizeof (int) * n_layers);
  opts->n_layers = n_layers;

  if (writable_dir != NULL)
    opts->writable_dir = xstrdup (writable_dir);

  return 0;
}

static void
collect_fd (int    *fds,
            size_t  max_fds,
            size_t *n_fds,
            int     fd)
{
  if (fd >= 0 && *n_fds < max_fds)
    fds[(*n_fds)++] = fd;
}

void
bwrap_options_collect_fds (const bwrap_options *opts,
                           int                 *fds,
                           size_t               max_fds,
                           size_t              *n_fds)
{
  const SetupOp *op;
  size_t i;

  *n_fds = 0;

  collect_fd (fds, max_fds, n_fds, opts->liveness_fd);
  for (i = 0; i < opts->n_layers; i++)
    collect_fd (fds, max_fds, n_fds, opts->layer_fds[i]);
  collect_fd (fds, max_fds, n_fds, opts->opt_userns_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_userns2_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_pidns_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_sync_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_block_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_userns_block_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_info_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_json_status_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_exec_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_setup_error_fd);
  collect_fd (fds, max_fds, n_fds, opts->opt_seccomp_fd);

  for (i = 0; i < opts->n_add_seccomp_fds; i++)
    collect_fd (fds, max_fds, n_fds, opts->add_seccomp_fds[i]);

  for (op = opts->ops; op != NULL; op = op->next)
    collect_fd (fds, max_fds, n_fds, op->fd);
}
