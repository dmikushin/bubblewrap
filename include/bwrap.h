/* bubblewrap public C API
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

#ifndef BWRAP_H
#define BWRAP_H

#include <stdbool.h>
#include <stdio.h>
#include <sys/types.h>

/* The shared library exports these functions and nothing else: every other
 * symbol of the library (the die family, the allocators, the syscall
 * wrappers) stays internal, so that loading libbwrap cannot capture names in
 * the process that loads it. */
#if defined(__GNUC__) && __GNUC__ >= 4
#define BWRAP_API __attribute__ ((visibility ("default")))
#else
#define BWRAP_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* An opaque description of a sandbox: namespaces, mounts, environment,
 * the command to run and the file descriptors to interact with it.
 *
 * Every setter copies the strings and file descriptors it is given (the
 * file descriptors themselves are not duplicated; ownership stays with
 * the caller, except where an option is documented as taking ownership).
 *
 * Every function returning int returns 0 on success and -1 on failure;
 * on failure a malloc()ed message is stored in *error (when error is
 * not NULL) and must be released with free(). A message already in
 * *error is freed and replaced, so *error must be NULL or a message from
 * this library on entry: a caller may pass the same pointer to several
 * calls and free it once, but must set it back to NULL when it frees it
 * earlier. A function that succeeds leaves *error untouched.
 *
 * Apart from bwrap_engine_run(), whose errors are fatal (see there),
 * nothing in this API exits or signals the calling process, with one
 * exception: when the library's own allocation fails, it writes "Out of
 * memory" to stderr and calls _exit(1), as the bwrap tool does. Every
 * constructor and setter allocates this way, so a caller cannot rely on
 * surviving allocation failure. Allocation failures inside libyaml or
 * the Docker client are reported as ordinary errors, and a failure to
 * format a message may leave *error unset on a -1 return. */
typedef struct bwrap_options bwrap_options;

/* Called for non-fatal diagnostics. The default handler writes
 * "bwrap: <message>\n" to stderr. */
typedef void (*bwrap_warn_fn) (const char *message,
                               void       *user_data);

/* Flags for bwrap_options_unshare(). BWRAP_UNSHARE_ALL is equivalent to
 * --unshare-all: the "try" variants of user and cgroup, plus ipc, pid,
 * uts and net. It is a flag of its own, not a mask of the others, so that
 * asking for one namespace never asks for the rest. */
enum {
  BWRAP_UNSHARE_USER       = 1 << 0,
  BWRAP_UNSHARE_USER_TRY   = 1 << 1,
  BWRAP_UNSHARE_PID        = 1 << 2,
  BWRAP_UNSHARE_IPC        = 1 << 3,
  BWRAP_UNSHARE_NET        = 1 << 4,
  BWRAP_UNSHARE_UTS        = 1 << 5,
  BWRAP_UNSHARE_CGROUP     = 1 << 6,
  BWRAP_UNSHARE_CGROUP_TRY = 1 << 7,
  /* Keeps the network namespace; only meaningful together with
   * BWRAP_UNSHARE_ALL. */
  BWRAP_SHARE_NET          = 1 << 8,
  BWRAP_UNSHARE_ALL        = 1 << 9,
};

/* Lifetime */
BWRAP_API bwrap_options *bwrap_options_new (void);
BWRAP_API void           bwrap_options_free (bwrap_options *opts);
BWRAP_API void           bwrap_options_set_warn_handler (bwrap_options *opts,
                                               bwrap_warn_fn  handler,
                                               void          *user_data);

/* Version and usage, as printed by the command line tool */
BWRAP_API const char *bwrap_version_string (void);
BWRAP_API void        bwrap_print_usage (FILE       *out,
                               const char *program_name);

/* Parsing. bwrap_options_parse_argv() consumes the leading options of
 * argv and stores everything from the first non-option argument (or
 * after "--") as the command to run. */
BWRAP_API int bwrap_options_set_program_name (bwrap_options   *opts,
                                    const char      *argv0,
                                    char           **error);
BWRAP_API int bwrap_options_parse_argv (bwrap_options    *opts,
                              int               argc,
                              const char *const argv[],
                              char            **error);
BWRAP_API int bwrap_options_parse_args_fd (bwrap_options *opts,
                                 int            fd,
                                 char         **error);
BWRAP_API int bwrap_options_set_command (bwrap_options    *opts,
                               int               argc,
                               const char *const argv[],
                               char            **error);

/* Apply one structured option record using the CLI parser. The name is
 * the long option without its leading --, and argv contains only that
 * record's arguments. Apply records in order and then finish with the
 * separate command vector. Discard opts after an error: the parser can
 * change options before reporting a failure. */
BWRAP_API int bwrap_options_apply_config_option (bwrap_options    *opts,
                                               const char       *name,
                                               int               argc,
                                               const char *const argv[],
                                               char            **error);
BWRAP_API int bwrap_options_finish_config (bwrap_options    *opts,
                                         int               argc,
                                         const char *const argv[],
                                         char            **error);

/* Recognize a top-level field in a structured configuration. */
typedef enum
{
  BWRAP_CONFIG_FIELD_UNKNOWN = 0,
  BWRAP_CONFIG_FIELD_FROM,
  BWRAP_CONFIG_FIELD_WRITABLE,
  BWRAP_CONFIG_FIELD_NAME,
  BWRAP_CONFIG_FIELD_OPTIONS,
  BWRAP_CONFIG_FIELD_COMMAND,
} BwrapConfigField;

/* How a launcher may treat an option of a configuration mapping, named as
 * in `options` (without leading dashes). LAYOUT options only arrange what
 * the sandbox sees (src/bwrap-layout.def); ENVIRONMENT options shape the
 * sandbox's environment without setting the launcher's identity or
 * lifetime (src/bwrap-environment.def); PRIVILEGED ones set identity,
 * privilege, namespaces or descriptors, and any other option not listed in
 * those two files is privileged as well, including options added later;
 * CONTROL ones are invocation controls, not operations. UNKNOWN: no such
 * option, including the top-level source selectors (--from, --writable),
 * which are fields rather than entries of `options`. */
typedef enum
{
  BWRAP_OPTION_CLASS_UNKNOWN = 0,
  BWRAP_OPTION_CLASS_LAYOUT,
  BWRAP_OPTION_CLASS_PRIVILEGED,
  BWRAP_OPTION_CLASS_CONTROL,
  BWRAP_OPTION_CLASS_ENVIRONMENT,
} BwrapOptionClass;

BWRAP_API BwrapOptionClass bwrap_config_option_class (const char *name);

BWRAP_API BwrapConfigField bwrap_config_field_id (const char *name);

/* Typed role of one argument of an option of a configuration mapping,
 * named as in `options` (without leading dashes). The role says how the
 * launcher may treat the argument: HOST_PATH names a path resolved on the
 * host by bwrap's own setup process, so a magic link such as
 * /proc/self/fd/N refers to bwrap's descriptor table rather than the
 * launcher's and a launcher that reserves host paths must refuse or
 * pre-resolve such arguments (for example a bind source, a writable layer
 * directory, a checked file); SANDBOX_PATH names a location in the
 * sandbox's file system (destinations, mount points, chdir); LINK_TARGET
 * is a symlink's target; FD is a descriptor in the invoking process; VALUE
 * is a literal value (environment value, hostname, labels); NAME is an
 * identifier (environment variable or capability name); MODE is an octal
 * mode; SIZE is a byte count; NUMBER is a uid or gid. NONE is returned for
 * a flag, an out-of-range index, an unknown option, or a malformed name. */
typedef enum
{
  BWRAP_ARG_ROLE_NONE = 0,
  BWRAP_ARG_ROLE_HOST_PATH,
  BWRAP_ARG_ROLE_SANDBOX_PATH,
  BWRAP_ARG_ROLE_LINK_TARGET,
  BWRAP_ARG_ROLE_FD,
  BWRAP_ARG_ROLE_VALUE,
  BWRAP_ARG_ROLE_NAME,
  BWRAP_ARG_ROLE_MODE,
  BWRAP_ARG_ROLE_SIZE,
  BWRAP_ARG_ROLE_NUMBER,
} BwrapArgRole;

BWRAP_API BwrapArgRole bwrap_config_option_arg_role (const char *name,
                                                     int         index);

/* Validate configuration syntax without applying operations or accessing
 * resources. The option validator returns 1 for an unknown option name so
 * a frontend can check its own options. Both return 0 on success and -1
 * with an error message for invalid syntax. */
BWRAP_API int bwrap_config_validate_option (const char       *name,
                                            int               argc,
                                            const char *const argv[],
                                            char            **error);
BWRAP_API int bwrap_config_validate_command (int               argc,
                                             const char *const argv[],
                                             char            **error);

/* Where paths are resolved, for a launcher that checks them.
 *
 * A source of --bind, --ro-bind, --dev-bind and their -try forms is a host
 * path. Bwrap resolves it with realpath() in its own setup process, against
 * the invoking working directory, before any mount; a -try source that does
 * not exist skips the operation. The setup process has its own descriptor
 * table, so a magic link such as /proc/self/fd/N or /dev/fd/N names one of
 * bwrap's descriptors, not the launcher's: a launcher that checks the host
 * paths it passes must refuse such links or pass the path they resolve to.
 *
 * Every destination, and every symlink met while resolving one, resolves
 * inside the sandbox: ".." stops at its root and an absolute link target is
 * taken from its root, as when the sandbox runs. A destination therefore
 * never resolves outside the sandbox's root; it reaches the host's file
 * system only through what an operation has bound there from the host.
 *
 * Within the sandbox, though, destinations are resolved at the time of
 * their operation, through every symlink the earlier operations created:
 * the target of --symlink (a link target, not a host path) is as relevant
 * as its destination. After `--symlink /run /x --symlink /etc /x/agent`, a
 * later `--tmpfs /run/agent` mounts on /etc. A launcher that adds its own
 * mounts after a user's operations cannot rely on that position to place
 * them: it must keep the user's operations from creating a symlink at or
 * above its reserved destinations, and treat --symlink's target as a path
 * in its checks. */

/* Called when the parser meets an option it does not know. Return 0 when
 * the option was handled, with *consumed set to the number of arguments
 * that follow it and belong to it; return 1 when the option is not the
 * caller's own, so that the parser reports it as unknown; return -1 with a
 * message in *error on failure. */
typedef int (*bwrap_unknown_option_fn) (const char        *option,
                                        const char *const *args,
                                        int                n_args,
                                        int               *consumed,
                                        void              *user_data,
                                        char             **error);

/* Lets the embedding program handle options of its own inside the parsing
 * loop, which is the only place that knows how many arguments the other
 * options take. */
BWRAP_API int bwrap_options_set_unknown_option_handler (bwrap_options          *opts,
                                                        bwrap_unknown_option_fn handler,
                                                        void                   *user_data);

/* Source selection for frontends. Zero-initialize before use. Values assigned
 * directly are borrowed and must stay alive until application. The CLI
 * callback makes its own copies; release them with bwrap_source_options_clear.
 * A NULL from value means host. */
typedef struct
{
  const char *from;
  const char *writable;
  char *owned_from;
  char *owned_writable;
} BwrapSourceOptions;

BWRAP_API void bwrap_source_options_clear (BwrapSourceOptions *source);

BWRAP_API int bwrap_source_validate (const BwrapSourceOptions *source,
                                     char                    **error);
/* Returns the Docker reference for a validated source, or NULL for host. */
BWRAP_API const char *bwrap_source_docker_image (const BwrapSourceOptions *source);
BWRAP_API int bwrap_source_option (const char *option, const char *const *args,
                                   int n_args, int *consumed, void *user_data,
                                   char **error);

/* Configuration documents (docs/configuration.md): `from`, `writable`, the
 * ordered `options` and `command`, read and validated without applying
 * anything. The YAML file, the Python mapping and an embedding launcher go
 * through this one reader, so a document is refused by every frontend with
 * the same message. Validation checks names, syntax, arity, the command and
 * the source; it does not access descriptors or paths, contact Docker or
 * check the order of --perms and --size, which applying checks. It does not
 * authorize anything: a launcher decides which operations it accepts
 * (bwrap_config_option_class).
 *
 * The command rule says what the `command` field may be: a launch requires
 * it, an inspecting reader accepts either, and a launcher that runs its own
 * program forbids it. */
typedef enum
{
  BWRAP_CONFIG_COMMAND_REQUIRED  = 0,
  BWRAP_CONFIG_COMMAND_OPTIONAL  = 1,
  BWRAP_CONFIG_COMMAND_FORBIDDEN = 2,
  BWRAP_CONFIG_COMMAND_MASK      = 3,
} BwrapConfigCommandRule;

typedef struct BwrapConfigDocument BwrapConfigDocument;

/* Parse one YAML document (JSON is YAML) of at most 1 MiB, without aliases,
 * anchors or explicit tags. flags holds a command rule. On success *out owns
 * a document for bwrap_config_document_free; on failure *out is NULL and
 * *error says "LINE:COLUMN: reason". */
BWRAP_API int bwrap_config_document_parse (const char           *text,
                                           size_t                length,
                                           unsigned              flags,
                                           BwrapConfigDocument **out,
                                           char                **error);

/* Build a document from already decoded data (the Python mapping). Each
 * call validates what it adds as the parser does; finish applies the command
 * rule and validates the source. */
BWRAP_API BwrapConfigDocument *bwrap_config_document_new (void);
BWRAP_API int bwrap_config_document_set_from (BwrapConfigDocument *doc,
                                              const char          *from,
                                              char               **error);
BWRAP_API int bwrap_config_document_set_writable (BwrapConfigDocument *doc,
                                                  const char          *writable,
                                                  char               **error);
BWRAP_API int bwrap_config_document_set_name (BwrapConfigDocument *doc,
                                              const char          *name,
                                              char               **error);
BWRAP_API int bwrap_config_document_add_option (BwrapConfigDocument *doc,
                                                const char          *name,
                                                int                  argc,
                                                const char *const    argv[],
                                                char               **error);
BWRAP_API int bwrap_config_document_set_command (BwrapConfigDocument *doc,
                                                 int                  argc,
                                                 const char *const    argv[],
                                                 char               **error);
BWRAP_API int bwrap_config_document_finish (BwrapConfigDocument *doc,
                                            unsigned             flags,
                                            char               **error);
BWRAP_API void bwrap_config_document_free (BwrapConfigDocument *doc);

/* Read access. from and writable are NULL when absent; option indexes run
 * from 0 to n_options - 1, and argument vectors are NULL-terminated. */
BWRAP_API const char *bwrap_config_document_from (const BwrapConfigDocument *doc);
BWRAP_API const char *bwrap_config_document_writable (const BwrapConfigDocument *doc);
BWRAP_API const char *bwrap_config_document_name (const BwrapConfigDocument *doc);
BWRAP_API size_t bwrap_config_document_n_options (const BwrapConfigDocument *doc);
BWRAP_API const char *bwrap_config_document_option_name (const BwrapConfigDocument *doc,
                                                         size_t                     index);
BWRAP_API int bwrap_config_document_option_n_args (const BwrapConfigDocument *doc,
                                                   size_t                     index);
BWRAP_API const char *const *bwrap_config_document_option_args (const BwrapConfigDocument *doc,
                                                                size_t                     index);
BWRAP_API bool bwrap_config_document_has_command (const BwrapConfigDocument *doc);
BWRAP_API int bwrap_config_document_command_n_args (const BwrapConfigDocument *doc);
BWRAP_API const char *const *bwrap_config_document_command_args (const BwrapConfigDocument *doc);

/* Apply a document's options in order and, when it has a command, finish
 * with it (bwrap_options_finish_config); without one the caller finishes.
 * source, if not NULL, receives copies of from and writable (clear it with
 * bwrap_source_options_clear). A failure names the record: its LINE:COLUMN
 * for a parsed document, options[INDEX] for a built one. Discard opts after
 * an error. */
BWRAP_API int bwrap_options_apply_config_document (bwrap_options             *opts,
                                                   const BwrapConfigDocument *doc,
                                                   BwrapSourceOptions        *source,
                                                   char                     **error);

/* Records environment entries - each "NAME=value" - that are applied before
 * everything the command line records, so that --setenv, --unsetenv and
 * --clearenv still win over them. The environment is cleared first. May be
 * called once per options object; a second call is an error. */
BWRAP_API int bwrap_options_set_base_env (bwrap_options     *opts,
                                          const char *const *entries,
                                          size_t             n_entries,
                                          char             **error);

/* Whether --help, --version or --check was seen while parsing */
BWRAP_API bool bwrap_options_help_requested (const bwrap_options *opts);
BWRAP_API bool bwrap_options_version_requested (const bwrap_options *opts);
BWRAP_API bool bwrap_options_has_command (const bwrap_options *opts);

/* Whether --check FILE was seen, and the FILE it names. The caller validates
 * that document instead of starting a sandbox; parsing stops at --check, as
 * it does at --help and --version. */
BWRAP_API bool bwrap_options_check_requested (const bwrap_options *opts);
BWRAP_API const char *bwrap_options_check_path (const bwrap_options *opts);

/* Namespaces and identity */
BWRAP_API int bwrap_options_unshare (bwrap_options *opts,
                           unsigned       flags,
                           char         **error);
BWRAP_API int bwrap_options_set_userns_fd (bwrap_options *opts,
                                 int            fd,
                                 char         **error);
BWRAP_API int bwrap_options_set_userns2_fd (bwrap_options *opts,
                                  int            fd,
                                  char         **error);
BWRAP_API int bwrap_options_set_pidns_fd (bwrap_options *opts,
                                int            fd,
                                char         **error);
BWRAP_API int bwrap_options_disable_userns (bwrap_options *opts,
                                  char         **error);
BWRAP_API int bwrap_options_assert_userns_disabled (bwrap_options *opts,
                                          char         **error);
BWRAP_API int bwrap_options_set_uid (bwrap_options *opts,
                           uid_t          uid,
                           char         **error);
BWRAP_API int bwrap_options_set_gid (bwrap_options *opts,
                           gid_t          gid,
                           char         **error);
BWRAP_API int bwrap_options_set_hostname (bwrap_options *opts,
                                const char   *hostname,
                                char         **error);
BWRAP_API int bwrap_options_set_chdir (bwrap_options *opts,
                             const char   *path,
                             char         **error);

/* Environment. The operations are recorded in the order they are given
 * and applied inside the sandbox, never in the calling process. */
BWRAP_API int bwrap_options_clearenv (bwrap_options *opts,
                            char         **error);
BWRAP_API int bwrap_options_setenv (bwrap_options *opts,
                          const char   *name,
                          const char   *value,
                          char         **error);
BWRAP_API int bwrap_options_unsetenv (bwrap_options *opts,
                            const char   *name,
                            char         **error);

/* Mounts and filesystem setup */
BWRAP_API int bwrap_options_bind (bwrap_options *opts,
                        const char   *source,
                        const char   *dest,
                        int           if_exists,
                        char         **error);
BWRAP_API int bwrap_options_ro_bind (bwrap_options *opts,
                           const char   *source,
                           const char   *dest,
                           int           if_exists,
                           char         **error);
BWRAP_API int bwrap_options_dev_bind (bwrap_options *opts,
                            const char   *source,
                            const char   *dest,
                            int           if_exists,
                            char         **error);
BWRAP_API int bwrap_options_remount_ro (bwrap_options *opts,
                              const char   *dest,
                              char         **error);
BWRAP_API int bwrap_options_proc (bwrap_options *opts,
                        const char   *dest,
                        char         **error);
BWRAP_API int bwrap_options_dev (bwrap_options *opts,
                       const char   *dest,
                       char         **error);
BWRAP_API int bwrap_options_tmpfs (bwrap_options *opts,
                         const char   *dest,
                         char         **error);
BWRAP_API int bwrap_options_mqueue (bwrap_options *opts,
                          const char   *dest,
                          char         **error);
BWRAP_API int bwrap_options_dir (bwrap_options *opts,
                       const char   *dest,
                       char         **error);
BWRAP_API int bwrap_options_file (bwrap_options *opts,
                        int            fd,
                        const char   *dest,
                        char         **error);
BWRAP_API int bwrap_options_bind_data (bwrap_options *opts,
                             int            fd,
                             const char   *dest,
                             char         **error);
BWRAP_API int bwrap_options_ro_bind_data (bwrap_options *opts,
                                int            fd,
                                const char   *dest,
                                char         **error);
BWRAP_API int bwrap_options_symlink (bwrap_options *opts,
                           const char   *target,
                           const char   *dest,
                           char         **error);
BWRAP_API int bwrap_options_chmod (bwrap_options *opts,
                         unsigned       perms,
                         const char   *path,
                         char         **error);
/* Modifiers for the next operation that creates a file or a tmpfs */
BWRAP_API int bwrap_options_next_perms (bwrap_options *opts,
                              unsigned       octal_perms,
                              char         **error);
BWRAP_API int bwrap_options_next_size (bwrap_options *opts,
                             size_t         bytes,
                             char         **error);

/* Labels, capabilities and lifecycle */
BWRAP_API int bwrap_options_set_exec_label (bwrap_options *opts,
                                  const char   *label,
                                  char         **error);
BWRAP_API int bwrap_options_set_file_label (bwrap_options *opts,
                                  const char   *label,
                                  char         **error);
BWRAP_API int bwrap_options_cap_add (bwrap_options *opts,
                           const char   *cap_name,
                           char         **error);
BWRAP_API int bwrap_options_cap_drop (bwrap_options *opts,
                            const char   *cap_name,
                            char         **error);
BWRAP_API int bwrap_options_lock_file (bwrap_options *opts,
                             const char   *dest,
                             char         **error);
BWRAP_API int bwrap_options_new_session (bwrap_options *opts,
                               char         **error);
BWRAP_API int bwrap_options_die_with_parent (bwrap_options *opts,
                                   char         **error);
BWRAP_API int bwrap_options_as_pid_1 (bwrap_options *opts,
                            char         **error);

/* File descriptors used to interact with the sandbox */
BWRAP_API int bwrap_options_set_sync_fd (bwrap_options *opts,
                               int            fd,
                               char         **error);
BWRAP_API int bwrap_options_set_block_fd (bwrap_options *opts,
                                int            fd,
                                char         **error);
BWRAP_API int bwrap_options_set_userns_block_fd (bwrap_options *opts,
                                       int            fd,
                                       char         **error);
BWRAP_API int bwrap_options_set_info_fd (bwrap_options *opts,
                               int            fd,
                               char         **error);
BWRAP_API int bwrap_options_set_json_status_fd (bwrap_options *opts,
                                      int            fd,
                                      char         **error);
/* Run the command by execveat(fd, "", AT_EMPTY_PATH) rather than by
 * searching for argv[0]. */
BWRAP_API int bwrap_options_set_exec_fd (bwrap_options *opts,
                                         int            fd,
                                         char         **error);
/* Also write a setup failure's message to fd; bwrap's copies are closed once
 * the command runs, so end of file without data means the command started. */
BWRAP_API int bwrap_options_set_setup_error_fd (bwrap_options *opts,
                                                int            fd,
                                                char         **error);
BWRAP_API int bwrap_options_get_setup_error_fd (const bwrap_options *opts);
BWRAP_API int bwrap_options_seccomp_fd (bwrap_options *opts,
                              int            fd,
                              char         **error);
BWRAP_API int bwrap_options_add_seccomp_fd (bwrap_options *opts,
                                  int            fd,
                                  char         **error);

/* Builds the root file system of the sandbox from layers.
 *
 * layer_fds are detached mounts (as returned by open_tree() with
 * OPEN_TREE_CLONE) of the directories that make up the image, the first
 * one being the top-most layer; they are attached inside the sandbox and
 * combined into an overlay file system. writable_dir is a host directory
 * that receives the writable layer, or NULL for an ephemeral one that lives
 * on a tmpfs and disappears with the sandbox.
 *
 * The descriptors are not duplicated: they must stay open until the
 * sandbox has been started, and the sandbox takes them over. */
BWRAP_API int bwrap_options_set_rootfs_layers (bwrap_options *opts,
                                     const int     *layer_fds,
                                     size_t          n_layers,
                                     const char     *writable_dir,
                                     char          **error);

/* Runs the sandbox in the calling process: it becomes the supervisor of
 * the sandbox, closes every file descriptor it does not need, blocks
 * SIGCHLD and returns the exit status of the sandbox. Errors are fatal
 * and terminate the process, so this must only be called from a process
 * dedicated to running the sandbox. */
BWRAP_API int bwrap_engine_run (bwrap_options *opts);

/* Runs the sandbox in a process of its own, forked by this call, and
 * returns its pid immediately: the sandbox keeps running in the
 * background. The forked process is a supervisor whose only job is to run
 * the engine, so the calling process keeps its file descriptors, its
 * signal handling and its children. The options object must stay alive
 * until the sandbox has been reaped with bwrap_wait(). */
BWRAP_API int bwrap_spawn (bwrap_options *opts,
                 pid_t         *pid,
                 char         **error);

/* Like bwrap_spawn(), but the supervisor also watches liveness_fd: as soon
 * as that descriptor reports EOF or a hang-up - which is what happens when
 * the last copy of its write end is closed, that is, when the process that
 * created the sandbox is gone - the sandbox is torn down.
 *
 * Use this when the caller is a long-lived, multithreaded process.
 * --die-with-parent binds the supervisor to the *thread* that created it
 * (PR_SET_PDEATHSIG fires when the parent thread exits), so a sandbox
 * started from a worker thread would die with that thread; a descriptor
 * belongs to the process, not to a thread. The descriptor is not inherited
 * by the sandbox itself, and the sandbox still dies with its supervisor. */
BWRAP_API int bwrap_spawn_with_liveness (bwrap_options *opts,
                               int            liveness_fd,
                               pid_t         *pid,
                               char         **error);

/* Waits for a sandbox started with bwrap_spawn() and stores its exit
 * status in *exit_status (128 + signal number if it was killed).
 * Returns 0, or -1 if the sandbox could not be waited for. */
BWRAP_API int bwrap_wait (pid_t pid,
                int  *exit_status);

#ifdef __cplusplus
}
#endif

#endif /* BWRAP_H */
