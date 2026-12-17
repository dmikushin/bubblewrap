/* Python bindings for libbwrap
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

/* Sandboxes are started with bwrap_spawn(), which forks a supervisor
 * process and returns immediately, so the interpreter stays usable while
 * the sandbox runs in the background. bwrap_engine_run() is deliberately
 * not exposed: it takes over the process it runs in. */

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>

/* The magic of a tmpfs mount, which <sys/vfs.h> does not always define. */
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

/* The descriptor that tells every supervisor whether this process is still
 * alive. It is created once and never closed: the write end belongs to the
 * process, the read end is handed to each supervisor, which tears its
 * sandbox down when it sees EOF. That is what makes a sandbox die with the
 * process rather than with the thread that happened to start it -
 * PR_SET_PDEATHSIG fires when the parent thread exits. The write end is
 * close-on-exec, so a program started from here does not keep our sandboxes
 * alive. */
static int liveness_read_fd = -1;
static int liveness_write_fd = -1;

/* Set while this thread is forking a supervisor. */
static __thread int forking_supervisor;

/* Runs in a child right after fork(). The write end belongs to the process
 * that owns the sandboxes: a forked child that kept it would keep every
 * sandbox alive after that process is gone, so a child of the interpreter
 * gives up both ends and makes its own pair when it starts a sandbox of its
 * own. The supervisor we fork ourselves keeps the read end - it is the one
 * that watches it - and gives up the write end. */
static void
after_fork_child (void)
{
  if (liveness_write_fd >= 0)
    {
      close (liveness_write_fd);
      liveness_write_fd = -1;
    }

  if (forking_supervisor)
    return;

  if (liveness_read_fd >= 0)
    {
      close (liveness_read_fd);
      liveness_read_fd = -1;
    }
}

static int
module_liveness_fd (void)
{
  if (liveness_read_fd == -1)
    {
      int fds[2];

      if (pipe2 (fds, O_CLOEXEC) != 0)
        return -1;

      liveness_read_fd = fds[0];
      liveness_write_fd = fds[1];
    }

  return liveness_read_fd;
}

#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

#include "bwrap.h"
#include "bwrap-docker.h"
#include "utils.h"

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

/* The library hands back malloc()ed messages; they become the text of a
 * Python exception and are released here. */
static PyObject *
raise_lib_error (char       *error,
                 const char *fallback)
{
  PyErr_SetString (PyExc_ValueError, error != NULL ? error : fallback);
  free (error);
  return NULL;
}

static int
decode_status (int raw)
{
  if (WIFEXITED (raw))
    return WEXITSTATUS (raw);
  if (WIFSIGNALED (raw))
    return 128 + WTERMSIG (raw);
  return -1;
}

static double
monotonic_now (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
  PyObject_HEAD
  bwrap_options *opts;
} OptionsObject;

static PyTypeObject OptionsType;

static PyObject *
Options_from_pointer (bwrap_options *opts)
{
  OptionsObject *self;

  if (opts == NULL)
    return PyErr_NoMemory ();

  self = (OptionsObject *) OptionsType.tp_alloc (&OptionsType, 0);
  if (self == NULL)
    {
      bwrap_options_free (opts);
      return NULL;
    }

  self->opts = opts;
  return (PyObject *) self;
}

static PyObject *
Options_new (PyTypeObject *type,
             PyObject     *args,
             PyObject     *kwargs)
{
  OptionsObject *self = (OptionsObject *) type->tp_alloc (type, 0);

  if (self == NULL)
    return NULL;

  self->opts = bwrap_options_new ();
  if (self->opts == NULL)
    {
      Py_DECREF (self);
      return PyErr_NoMemory ();
    }

  return (PyObject *) self;
}

static void
Options_dealloc (OptionsObject *self)
{
  if (self->opts != NULL)
    {
      bwrap_options_free (self->opts);
      self->opts = NULL;
    }

  Py_TYPE (self)->tp_free ((PyObject *) self);
}

static PyObject *
opt_call (OptionsObject *self,
          int            rc,
          char          *error,
          const char    *what)
{
  if (self->opts == NULL)
    {
      free (error);
      PyErr_SetString (PyExc_RuntimeError, "the options object has been closed");
      return NULL;
    }

  if (rc != 0)
    return raise_lib_error (error, what);

  free (error);
  Py_RETURN_NONE;
}

/* Turns a Python sequence of strings into a NULL-terminated argv. The
 * strings stay owned by *keep, which the caller must release. */
static int
sequence_to_argv (PyObject        *sequence,
                  const char    ***argv_out,
                  int             *argc_out,
                  PyObject       **keep)
{
  PyObject *fast;
  PyObject **items;
  const char **argv;
  Py_ssize_t n, i;

  fast = PySequence_Fast (sequence, "expected a sequence of strings");
  if (fast == NULL)
    return -1;

  n = PySequence_Fast_GET_SIZE (fast);
  if (n > INT_MAX)
    {
      Py_DECREF (fast);
      PyErr_SetString (PyExc_OverflowError, "too many command or option arguments");
      return -1;
    }

  items = PySequence_Fast_ITEMS (fast);

  argv = PyMem_Calloc ((size_t) n + 1, sizeof (const char *));
  if (argv == NULL)
    {
      Py_DECREF (fast);
      PyErr_NoMemory ();
      return -1;
    }

  for (i = 0; i < n; i++)
    {
      if (!PyUnicode_Check (items[i]))
        {
          PyMem_Free (argv);
          Py_DECREF (fast);
          PyErr_SetString (PyExc_TypeError, "expected a sequence of strings");
          return -1;
        }

      argv[i] = PyUnicode_AsUTF8 (items[i]);
      if (argv[i] == NULL)
        {
          PyMem_Free (argv);
          Py_DECREF (fast);
          return -1;
        }
    }

  *argv_out = argv;
  *argc_out = (int) n;
  *keep = fast;
  return 0;
}

#define OPT_SELF_CHECK(self) \
  do { \
    if ((self)->opts == NULL) \
      { \
        PyErr_SetString (PyExc_RuntimeError, "the options object has been closed"); \
        return NULL; \
      } \
  } while (0)

static PyObject *
Options_set_program_name (OptionsObject *self,
                          PyObject      *args)
{
  const char *name;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "s", &name))
    return NULL;

  return opt_call (self, bwrap_options_set_program_name (self->opts, name, &error),
                   error, "set_program_name failed");
}

static PyObject *
Options_parse_argv (OptionsObject *self,
                    PyObject      *args)
{
  PyObject *sequence;
  PyObject *keep = NULL;
  const char **argv = NULL;
  int argc = 0;
  char *error = NULL;
  int rc;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "O", &sequence))
    return NULL;

  if (sequence_to_argv (sequence, &argv, &argc, &keep) != 0)
    return NULL;

  rc = bwrap_options_parse_argv (self->opts, argc, argv, &error);

  PyMem_Free (argv);
  Py_DECREF (keep);

  return opt_call (self, rc, error, "parse_argv failed");
}

static PyObject *
Options_parse_args_fd (OptionsObject *self,
                       PyObject      *args)
{
  int fd;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "i", &fd))
    return NULL;

  return opt_call (self, bwrap_options_parse_args_fd (self->opts, fd, &error),
                   error, "parse_args_fd failed");
}

static PyObject *
Options_set_command (OptionsObject *self,
                     PyObject      *args)
{
  PyObject *sequence;
  PyObject *keep = NULL;
  const char **argv = NULL;
  int argc = 0;
  char *error = NULL;
  int rc;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "O", &sequence))
    return NULL;

  if (sequence_to_argv (sequence, &argv, &argc, &keep) != 0)
    return NULL;

  rc = bwrap_options_set_command (self->opts, argc, argv, &error);

  PyMem_Free (argv);
  Py_DECREF (keep);

  return opt_call (self, rc, error, "set_command failed");
}

static PyObject *
Options_help_requested (OptionsObject *self,
                        PyObject      *Py_UNUSED (ignored))
{
  OPT_SELF_CHECK (self);

  if (bwrap_options_help_requested (self->opts))
    Py_RETURN_TRUE;
  Py_RETURN_FALSE;
}

static PyObject *
Options_version_requested (OptionsObject *self,
                           PyObject      *Py_UNUSED (ignored))
{
  OPT_SELF_CHECK (self);

  if (bwrap_options_version_requested (self->opts))
    Py_RETURN_TRUE;
  Py_RETURN_FALSE;
}

static PyObject *
Options_has_command (OptionsObject *self,
                     PyObject      *Py_UNUSED (ignored))
{
  OPT_SELF_CHECK (self);

  if (bwrap_options_has_command (self->opts))
    Py_RETURN_TRUE;
  Py_RETURN_FALSE;
}

static PyObject *
Options_unshare (OptionsObject *self,
                 PyObject      *args)
{
  unsigned int flags;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "I", &flags))
    return NULL;

  return opt_call (self, bwrap_options_unshare (self->opts, flags, &error),
                   error, "unshare failed");
}

#define OPTIONS_FD_METHOD(pyname, libname) \
static PyObject * \
pyname (OptionsObject *self, \
        PyObject      *args) \
{ \
  int fd; \
  char *error = NULL; \
  OPT_SELF_CHECK (self); \
  if (!PyArg_ParseTuple (args, "i", &fd)) \
    return NULL; \
  return opt_call (self, libname (self->opts, fd, &error), error, #libname " failed"); \
}

OPTIONS_FD_METHOD (Options_set_userns_fd, bwrap_options_set_userns_fd)
OPTIONS_FD_METHOD (Options_set_userns2_fd, bwrap_options_set_userns2_fd)
OPTIONS_FD_METHOD (Options_set_pidns_fd, bwrap_options_set_pidns_fd)
OPTIONS_FD_METHOD (Options_set_sync_fd, bwrap_options_set_sync_fd)
OPTIONS_FD_METHOD (Options_set_block_fd, bwrap_options_set_block_fd)
OPTIONS_FD_METHOD (Options_set_userns_block_fd, bwrap_options_set_userns_block_fd)
OPTIONS_FD_METHOD (Options_set_info_fd, bwrap_options_set_info_fd)
OPTIONS_FD_METHOD (Options_set_json_status_fd, bwrap_options_set_json_status_fd)
OPTIONS_FD_METHOD (Options_seccomp_fd, bwrap_options_seccomp_fd)
OPTIONS_FD_METHOD (Options_add_seccomp_fd, bwrap_options_add_seccomp_fd)

#define OPTIONS_NOARG_METHOD(pyname, libname) \
static PyObject * \
pyname (OptionsObject *self, \
        PyObject      *Py_UNUSED (ignored)) \
{ \
  char *error = NULL; \
  OPT_SELF_CHECK (self); \
  return opt_call (self, libname (self->opts, &error), error, #libname " failed"); \
}

OPTIONS_NOARG_METHOD (Options_disable_userns, bwrap_options_disable_userns)
OPTIONS_NOARG_METHOD (Options_assert_userns_disabled, bwrap_options_assert_userns_disabled)
OPTIONS_NOARG_METHOD (Options_clearenv, bwrap_options_clearenv)
OPTIONS_NOARG_METHOD (Options_new_session, bwrap_options_new_session)
OPTIONS_NOARG_METHOD (Options_die_with_parent, bwrap_options_die_with_parent)
OPTIONS_NOARG_METHOD (Options_as_pid_1, bwrap_options_as_pid_1)

#define OPTIONS_ONE_STRING_METHOD(pyname, libname) \
static PyObject * \
pyname (OptionsObject *self, \
        PyObject      *args) \
{ \
  const char *value; \
  char *error = NULL; \
  OPT_SELF_CHECK (self); \
  if (!PyArg_ParseTuple (args, "s", &value)) \
    return NULL; \
  return opt_call (self, libname (self->opts, value, &error), error, #libname " failed"); \
}

OPTIONS_ONE_STRING_METHOD (Options_set_hostname, bwrap_options_set_hostname)
OPTIONS_ONE_STRING_METHOD (Options_set_chdir, bwrap_options_set_chdir)
OPTIONS_ONE_STRING_METHOD (Options_set_exec_label, bwrap_options_set_exec_label)
OPTIONS_ONE_STRING_METHOD (Options_set_file_label, bwrap_options_set_file_label)
OPTIONS_ONE_STRING_METHOD (Options_cap_add, bwrap_options_cap_add)
OPTIONS_ONE_STRING_METHOD (Options_cap_drop, bwrap_options_cap_drop)
OPTIONS_ONE_STRING_METHOD (Options_lock_file, bwrap_options_lock_file)
OPTIONS_ONE_STRING_METHOD (Options_unsetenv, bwrap_options_unsetenv)

#define OPTIONS_DEST_METHOD(pyname, libname) \
static PyObject * \
pyname (OptionsObject *self, \
        PyObject      *args) \
{ \
  const char *dest; \
  char *error = NULL; \
  OPT_SELF_CHECK (self); \
  if (!PyArg_ParseTuple (args, "s", &dest)) \
    return NULL; \
  return opt_call (self, libname (self->opts, dest, &error), error, #libname " failed"); \
}

OPTIONS_DEST_METHOD (Options_remount_ro, bwrap_options_remount_ro)
OPTIONS_DEST_METHOD (Options_proc, bwrap_options_proc)
OPTIONS_DEST_METHOD (Options_dev, bwrap_options_dev)
OPTIONS_DEST_METHOD (Options_tmpfs, bwrap_options_tmpfs)
OPTIONS_DEST_METHOD (Options_mqueue, bwrap_options_mqueue)
OPTIONS_DEST_METHOD (Options_dir, bwrap_options_dir)

#define OPTIONS_BIND_METHOD(pyname, libname) \
static PyObject * \
pyname (OptionsObject *self, \
        PyObject      *args, \
        PyObject      *kwargs) \
{ \
  static char *keywords[] = { "source", "dest", "try", NULL }; \
  const char *source; \
  const char *dest; \
  int try_ = 0; \
  char *error = NULL; \
  OPT_SELF_CHECK (self); \
  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "ss|p", keywords, \
                                     &source, &dest, &try_)) \
    return NULL; \
  return opt_call (self, libname (self->opts, source, dest, try_, &error), \
                   error, #libname " failed"); \
}

OPTIONS_BIND_METHOD (Options_bind, bwrap_options_bind)
OPTIONS_BIND_METHOD (Options_ro_bind, bwrap_options_ro_bind)
OPTIONS_BIND_METHOD (Options_dev_bind, bwrap_options_dev_bind)

#define OPTIONS_FD_DEST_METHOD(pyname, libname) \
static PyObject * \
pyname (OptionsObject *self, \
        PyObject      *args) \
{ \
  int fd; \
  const char *dest; \
  char *error = NULL; \
  OPT_SELF_CHECK (self); \
  if (!PyArg_ParseTuple (args, "is", &fd, &dest)) \
    return NULL; \
  return opt_call (self, libname (self->opts, fd, dest, &error), error, #libname " failed"); \
}

OPTIONS_FD_DEST_METHOD (Options_file, bwrap_options_file)
OPTIONS_FD_DEST_METHOD (Options_bind_data, bwrap_options_bind_data)
OPTIONS_FD_DEST_METHOD (Options_ro_bind_data, bwrap_options_ro_bind_data)

static PyObject *
Options_symlink (OptionsObject *self,
                 PyObject      *args)
{
  const char *target;
  const char *dest;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "ss", &target, &dest))
    return NULL;

  return opt_call (self, bwrap_options_symlink (self->opts, target, dest, &error),
                   error, "symlink failed");
}

static PyObject *
Options_setenv (OptionsObject *self,
                PyObject      *args)
{
  const char *name;
  const char *value;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "ss", &name, &value))
    return NULL;

  return opt_call (self, bwrap_options_setenv (self->opts, name, value, &error),
                   error, "setenv failed");
}

static PyObject *
Options_set_uid (OptionsObject *self,
                 PyObject      *args)
{
  unsigned long uid;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "k", &uid))
    return NULL;

  return opt_call (self, bwrap_options_set_uid (self->opts, (uid_t) uid, &error),
                   error, "set_uid failed");
}

static PyObject *
Options_set_gid (OptionsObject *self,
                 PyObject      *args)
{
  unsigned long gid;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "k", &gid))
    return NULL;

  return opt_call (self, bwrap_options_set_gid (self->opts, (gid_t) gid, &error),
                   error, "set_gid failed");
}

static PyObject *
Options_chmod (OptionsObject *self,
               PyObject      *args)
{
  unsigned int perms;
  const char *path;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "Is", &perms, &path))
    return NULL;

  return opt_call (self, bwrap_options_chmod (self->opts, perms, path, &error),
                   error, "chmod failed");
}

static PyObject *
Options_next_perms (OptionsObject *self,
                    PyObject      *args)
{
  unsigned int perms;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "I", &perms))
    return NULL;

  return opt_call (self, bwrap_options_next_perms (self->opts, perms, &error),
                   error, "next_perms failed");
}

static PyObject *
Options_next_size (OptionsObject *self,
                   PyObject      *args)
{
  unsigned long long bytes;
  char *error = NULL;

  OPT_SELF_CHECK (self);

  if (!PyArg_ParseTuple (args, "K", &bytes))
    return NULL;

  return opt_call (self, bwrap_options_next_size (self->opts, (size_t) bytes, &error),
                   error, "next_size failed");
}

static PyMethodDef Options_methods[] = {
  { "set_program_name", (PyCFunction) Options_set_program_name, METH_VARARGS,
    "set_program_name(name)\n--\n\nRecord the program name used in diagnostics." },
  { "parse_argv", (PyCFunction) Options_parse_argv, METH_VARARGS,
    "parse_argv(argv)\n--\n\nParse leading command line options; the rest becomes the command." },
  { "parse_args_fd", (PyCFunction) Options_parse_args_fd, METH_VARARGS,
    "parse_args_fd(fd)\n--\n\nParse NUL-separated arguments read from fd (--args)." },
  { "set_command", (PyCFunction) Options_set_command, METH_VARARGS,
    "set_command(argv)\n--\n\nSet the command to run inside the sandbox." },
  { "help_requested", (PyCFunction) Options_help_requested, METH_NOARGS,
    "help_requested()\n--\n\nWhether --help was seen while parsing." },
  { "version_requested", (PyCFunction) Options_version_requested, METH_NOARGS,
    "version_requested()\n--\n\nWhether --version was seen while parsing." },
  { "has_command", (PyCFunction) Options_has_command, METH_NOARGS,
    "has_command()\n--\n\nWhether a command to run has been recorded." },
  { "unshare", (PyCFunction) Options_unshare, METH_VARARGS,
    "unshare(flags)\n--\n\nUnshare namespaces; flags are the BWRAP_UNSHARE_* constants." },
  { "set_userns_fd", (PyCFunction) Options_set_userns_fd, METH_VARARGS, "set_userns_fd(fd)\n--\n\nUse this user namespace." },
  { "set_userns2_fd", (PyCFunction) Options_set_userns2_fd, METH_VARARGS, "set_userns2_fd(fd)\n--\n\nSwitch to this user namespace after setup." },
  { "set_pidns_fd", (PyCFunction) Options_set_pidns_fd, METH_VARARGS, "set_pidns_fd(fd)\n--\n\nUse this pid namespace." },
  { "disable_userns", (PyCFunction) Options_disable_userns, METH_NOARGS, "disable_userns()\n--\n\nDisable further use of user namespaces inside the sandbox." },
  { "assert_userns_disabled", (PyCFunction) Options_assert_userns_disabled, METH_NOARGS, "assert_userns_disabled()\n--\n\nFail unless user namespaces are disabled inside the sandbox." },
  { "set_uid", (PyCFunction) Options_set_uid, METH_VARARGS, "set_uid(uid)\n--\n\nCustom uid inside the sandbox." },
  { "set_gid", (PyCFunction) Options_set_gid, METH_VARARGS, "set_gid(gid)\n--\n\nCustom gid inside the sandbox." },
  { "set_hostname", (PyCFunction) Options_set_hostname, METH_VARARGS, "set_hostname(name)\n--\n\nCustom hostname inside the sandbox." },
  { "set_chdir", (PyCFunction) Options_set_chdir, METH_VARARGS, "set_chdir(path)\n--\n\nChange directory inside the sandbox." },
  { "clearenv", (PyCFunction) Options_clearenv, METH_NOARGS, "clearenv()\n--\n\nUnset all environment variables inside the sandbox." },
  { "setenv", (PyCFunction) Options_setenv, METH_VARARGS, "setenv(name, value)\n--\n\nSet an environment variable inside the sandbox." },
  { "unsetenv", (PyCFunction) Options_unsetenv, METH_VARARGS, "unsetenv(name)\n--\n\nUnset an environment variable inside the sandbox." },
  { "bind", (PyCFunction) (void (*) (void)) Options_bind, METH_VARARGS | METH_KEYWORDS, "bind(source, dest, try=False)\n--\n\nBind mount source on dest." },
  { "ro_bind", (PyCFunction) (void (*) (void)) Options_ro_bind, METH_VARARGS | METH_KEYWORDS, "ro_bind(source, dest, try=False)\n--\n\nRead-only bind mount source on dest." },
  { "dev_bind", (PyCFunction) (void (*) (void)) Options_dev_bind, METH_VARARGS | METH_KEYWORDS, "dev_bind(source, dest, try=False)\n--\n\nBind mount source on dest, allowing device access." },
  { "remount_ro", (PyCFunction) Options_remount_ro, METH_VARARGS, "remount_ro(dest)\n--\n\nRemount dest read-only." },
  { "proc", (PyCFunction) Options_proc, METH_VARARGS, "proc(dest)\n--\n\nMount a new procfs on dest." },
  { "dev", (PyCFunction) Options_dev, METH_VARARGS, "dev(dest)\n--\n\nMount a new dev on dest." },
  { "tmpfs", (PyCFunction) Options_tmpfs, METH_VARARGS, "tmpfs(dest)\n--\n\nMount a new tmpfs on dest." },
  { "mqueue", (PyCFunction) Options_mqueue, METH_VARARGS, "mqueue(dest)\n--\n\nMount a new mqueue on dest." },
  { "dir", (PyCFunction) Options_dir, METH_VARARGS, "dir(dest)\n--\n\nCreate a directory at dest." },
  { "file", (PyCFunction) Options_file, METH_VARARGS, "file(fd, dest)\n--\n\nCopy the contents of fd to dest." },
  { "bind_data", (PyCFunction) Options_bind_data, METH_VARARGS, "bind_data(fd, dest)\n--\n\nCopy fd into a file bind-mounted on dest." },
  { "ro_bind_data", (PyCFunction) Options_ro_bind_data, METH_VARARGS, "ro_bind_data(fd, dest)\n--\n\nCopy fd into a read-only file bind-mounted on dest." },
  { "symlink", (PyCFunction) Options_symlink, METH_VARARGS, "symlink(target, dest)\n--\n\nCreate a symlink at dest pointing to target." },
  { "chmod", (PyCFunction) Options_chmod, METH_VARARGS, "chmod(perms, path)\n--\n\nChange the permissions of path inside the sandbox." },
  { "next_perms", (PyCFunction) Options_next_perms, METH_VARARGS, "next_perms(octal_perms)\n--\n\nPermissions of the next file-creating operation." },
  { "next_size", (PyCFunction) Options_next_size, METH_VARARGS, "next_size(bytes)\n--\n\nSize of the next tmpfs." },
  { "set_exec_label", (PyCFunction) Options_set_exec_label, METH_VARARGS, "set_exec_label(label)\n--\n\nSELinux exec label." },
  { "set_file_label", (PyCFunction) Options_set_file_label, METH_VARARGS, "set_file_label(label)\n--\n\nSELinux file label." },
  { "cap_add", (PyCFunction) Options_cap_add, METH_VARARGS, "cap_add(cap_name)\n--\n\nAdd a capability when running privileged." },
  { "cap_drop", (PyCFunction) Options_cap_drop, METH_VARARGS, "cap_drop(cap_name)\n--\n\nDrop a capability when running privileged." },
  { "lock_file", (PyCFunction) Options_lock_file, METH_VARARGS, "lock_file(dest)\n--\n\nTake a lock on dest while the sandbox runs." },
  { "new_session", (PyCFunction) Options_new_session, METH_NOARGS, "new_session()\n--\n\nCreate a new terminal session." },
  { "die_with_parent", (PyCFunction) Options_die_with_parent, METH_NOARGS, "die_with_parent()\n--\n\nKill the sandbox when its supervisor dies." },
  { "as_pid_1", (PyCFunction) Options_as_pid_1, METH_NOARGS, "as_pid_1()\n--\n\nDo not install a reaper process with pid 1." },
  { "set_sync_fd", (PyCFunction) Options_set_sync_fd, METH_VARARGS, "set_sync_fd(fd)\n--\n\nKeep fd open while the sandbox runs." },
  { "set_block_fd", (PyCFunction) Options_set_block_fd, METH_VARARGS, "set_block_fd(fd)\n--\n\nBlock on fd until data is available." },
  { "set_userns_block_fd", (PyCFunction) Options_set_userns_block_fd, METH_VARARGS, "set_userns_block_fd(fd)\n--\n\nBlock on fd until the user namespace is ready." },
  { "set_info_fd", (PyCFunction) Options_set_info_fd, METH_VARARGS, "set_info_fd(fd)\n--\n\nWrite information about the running sandbox to fd." },
  { "set_json_status_fd", (PyCFunction) Options_set_json_status_fd, METH_VARARGS, "set_json_status_fd(fd)\n--\n\nWrite sandbox status to fd as JSON documents." },
  { "seccomp_fd", (PyCFunction) Options_seccomp_fd, METH_VARARGS, "seccomp_fd(fd)\n--\n\nLoad seccomp rules from fd." },
  { "add_seccomp_fd", (PyCFunction) Options_add_seccomp_fd, METH_VARARGS, "add_seccomp_fd(fd)\n--\n\nLoad additional seccomp rules from fd." },
  { NULL, NULL, 0, NULL }
};

static PyTypeObject OptionsType = {
  PyVarObject_HEAD_INIT (NULL, 0)
  .tp_name = "bwrap.Options",
  .tp_doc = "Options()\n--\n\nA description of a sandbox: namespaces, mounts, environment, the command\n"
            "to run and the file descriptors used to interact with it. Every method\n"
            "raises ValueError with the library's message instead of terminating\n"
            "the interpreter.",
  .tp_basicsize = sizeof (OptionsObject),
  .tp_itemsize = 0,
  .tp_flags = Py_TPFLAGS_DEFAULT,
  .tp_new = Options_new,
  .tp_dealloc = (destructor) Options_dealloc,
  .tp_methods = Options_methods,
};

/* ------------------------------------------------------------------ */
/* Sandbox                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
  PyObject_HEAD
  pid_t    pid;
  int      reaped;
  int      status;
  PyObject *options; /* keeps the bwrap_options alive for the sandbox */
  /* A descriptor for the supervisor, so that a signal can never reach an
   * unrelated process that happens to own the pid by now. -1 when the
   * kernel has no pidfd support. */
  int      pidfd;
  /* The process that created this sandbox. A forked child inherits the
   * object but must never take the sandbox down: the pidfd, the pid and the
   * reaping all belong to the creating process. */
  pid_t    owner_pid;
  /* Serialises reaping: two threads waiting for the same sandbox must not
   * both call waitpid(), and the second one must see the status the first
   * one collected. */
  PyThread_type_lock lock;
  /* Interactive sandboxes only; port is -1 otherwise. */
  int      port;
  char    *host_public_key; /* owned */
  char    *workspace;       /* owned */
  /* Set when interactive() generated a client key of its own: the private
   * key to connect with, and a ready-made ssh command line. */
  char    *client_key;      /* owned */
  char    *connect_command; /* owned */
} SandboxObject;

/* True when this process is the one that created the sandbox. */
static int
sandbox_is_ours (SandboxObject *self)
{
  return self->owner_pid == getpid ();
}

static PyObject *
sandbox_not_ours (void)
{
  PyErr_SetString (PyExc_RuntimeError,
                   "this Sandbox belongs to the process that created it; "
                   "a forked child must not signal or reap it");
  return NULL;
}



static PyTypeObject SandboxType;

static void
sandbox_lock (SandboxObject *self)
{
  if (self->lock == NULL)
    return;

  /* The GIL has to go while the lock is waited for: the thread that holds
   * it needs the GIL back to finish reaping. */
  Py_BEGIN_ALLOW_THREADS
  PyThread_acquire_lock (self->lock, 1);
  Py_END_ALLOW_THREADS
}

static void
sandbox_unlock (SandboxObject *self)
{
  if (self->lock != NULL)
    PyThread_release_lock (self->lock);
}

/* Sends a signal to the supervisor. With a pidfd the signal cannot reach a
 * process that reused the pid; without one this is a plain kill(). A
 * supervisor that is already gone is not an error. */
static void
sandbox_signal (pid_t pid,
                int   pidfd,
                int   sig)
{
  if (pidfd >= 0)
    {
      if (syscall (SYS_pidfd_send_signal, pidfd, sig, NULL, 0) == 0)
        return;
      if (errno == ESRCH)
        return;
    }

  if (kill (pid, sig) != 0 && errno != ESRCH)
    {
      /* Nothing useful can be done about it here: the caller only asked
       * for a best-effort signal. */
    }
}

/* Marks the sandbox as reaped with a status nobody knows: something else
 * in the process (os.waitpid(-1), a SIGCHLD handler) collected it. */
static void
sandbox_mark_reaped_unknown (SandboxObject *self)
{
  /* Two threads may wait for the same sandbox: one collects the real exit
   * status, the other then gets ECHILD. The one that got ECHILD must not
   * overwrite what the other one found. */
  if (self->reaped)
    return;

  self->reaped = 1;
  self->status = -1;
}


static int
sandbox_try_reap (SandboxObject *self,
                  int           *raw_status)
{
  pid_t rc;
  int status = 0;

  sandbox_lock (self);

  if (self->reaped)
    {
      sandbox_unlock (self);
      return 1;
    }

  Py_BEGIN_ALLOW_THREADS
  rc = waitpid (self->pid, &status, WNOHANG);
  Py_END_ALLOW_THREADS

  if (rc == 0)
    {
      sandbox_unlock (self);
      return 0;
    }

  if (rc < 0)
    {
      if (errno == ECHILD)
        {
          sandbox_mark_reaped_unknown (self);
          sandbox_unlock (self);
          return 1;
        }

      PyErr_SetFromErrno (PyExc_OSError);
      sandbox_unlock (self);
      return -1;
    }

  self->reaped = 1;
  self->status = decode_status (status);
  if (raw_status != NULL)
    *raw_status = status;

  sandbox_unlock (self);
  return 1;
}

/* Opens a descriptor for the supervisor, or -1 when the kernel does not
 * support pidfd_open. */
static int
sandbox_open_pidfd (pid_t pid)
{
  int pidfd = (int) syscall (SYS_pidfd_open, pid, 0);

  return pidfd < 0 ? -1 : pidfd;
}

/* Blocks until the supervisor is gone. Returns 1 when the sandbox is
 * reaped, -1 on error. */
static int
sandbox_reap_blocking (SandboxObject *self)
{
  int status = 0;
  pid_t rc;

  sandbox_lock (self);

  if (self->reaped)
    {
      sandbox_unlock (self);
      return 1;
    }

  Py_BEGIN_ALLOW_THREADS
  do
    rc = waitpid (self->pid, &status, 0);
  while (rc < 0 && errno == EINTR);
  Py_END_ALLOW_THREADS

  if (rc < 0)
    {
      if (errno == ECHILD)
        {
          sandbox_mark_reaped_unknown (self);
          sandbox_unlock (self);
          return 1;
        }

      PyErr_SetFromErrno (PyExc_OSError);
      sandbox_unlock (self);
      return -1;
    }

  self->reaped = 1;
  self->status = decode_status (status);

  sandbox_unlock (self);
  return 1;
}

/* Takes the sandbox down and reaps it: used when the Sandbox object goes
 * away, so that no sandbox is left running that nothing can reach. */
static void
sandbox_take_down (SandboxObject *self)
{
  struct timespec pause = { 0, 10000000 }; /* 10 ms */
  int status = 0;
  pid_t rc;
  int i;

  sandbox_lock (self);

  if (self->reaped)
    {
      sandbox_unlock (self);
      return;
    }

  rc = waitpid (self->pid, &status, WNOHANG);

  if (rc == 0)
    {
      /* The signal goes through the pidfd where there is one, so it cannot
       * reach a process that reused the pid. */
      sandbox_signal (self->pid, self->pidfd, SIGKILL);

      /* A destructor must not block the interpreter: poll for a bounded
       * two seconds instead of waiting forever. */
      for (i = 0; i < 200 && rc == 0; i++)
        {
          nanosleep (&pause, NULL);
          rc = waitpid (self->pid, &status, WNOHANG);
        }
    }
  else if (rc < 0 && errno == ECHILD)
    {
      /* Not our child any more, so it cannot be reaped - but it can still
       * be killed through the pidfd. */
      if (self->pidfd >= 0)
        sandbox_signal (self->pid, self->pidfd, SIGKILL);
    }

  if (rc > 0)
    {
      self->reaped = 1;
      self->status = decode_status (status);
    }
  else if (rc < 0)
    {
      sandbox_mark_reaped_unknown (self);
    }
  /* rc == 0 after the bounded wait: the supervisor is still on its way out
   * and will be collected by the operating system. */

  sandbox_unlock (self);
}

static PyObject *
Sandbox_pid_get (SandboxObject *self,
                 void          *Py_UNUSED (closure))
{
  return PyLong_FromLong ((long) self->pid);
}

static PyObject *
Sandbox_poll (SandboxObject *self,
              PyObject      *Py_UNUSED (ignored))
{
  if (!sandbox_is_ours (self))
    return sandbox_not_ours ();

  int rc = sandbox_try_reap (self, NULL);

  if (rc < 0)
    return NULL;

  if (rc == 0)
    Py_RETURN_NONE;

  return PyLong_FromLong (self->status);
}

/* Returns 1 when the sandbox was reaped, 0 on timeout, -1 on error. */
static int
sandbox_wait_timeout (SandboxObject *self,
                      double         timeout)
{
  int rc;

  if (self->pidfd >= 0)
    {
      struct pollfd pfd;
      int timeout_ms;

      pfd.fd = self->pidfd;
      pfd.events = POLLIN;
      pfd.revents = 0;

      if (timeout >= (double) INT_MAX / 1000.0)
        timeout_ms = -1;
      else
        timeout_ms = (int) (timeout * 1000.0);

      Py_BEGIN_ALLOW_THREADS
      rc = poll (&pfd, 1, timeout_ms);
      Py_END_ALLOW_THREADS

      if (rc == 0)
        return 0;

      if (rc < 0)
        {
          PyErr_SetFromErrno (PyExc_OSError);
          return -1;
        }

      return sandbox_reap_blocking (self);
    }

  /* No pidfd support: check periodically instead of spinning. */
  {
    double deadline = monotonic_now () + timeout;
    struct timespec pause = { 0, 1000000 }; /* 1 ms */

    for (;;)
      {
        int reaped = sandbox_try_reap (self, NULL);

        if (reaped != 0)
          return reaped;

        if (monotonic_now () >= deadline)
          return 0;

        Py_BEGIN_ALLOW_THREADS
        nanosleep (&pause, NULL);
        Py_END_ALLOW_THREADS
      }
  }
}

static PyObject *
Sandbox_wait (SandboxObject *self,
              PyObject      *args,
              PyObject      *kwargs)
{
  if (!sandbox_is_ours (self))
    return sandbox_not_ours ();

  static char *keywords[] = { "timeout", NULL };
  PyObject *timeout_obj = Py_None;
  int rc;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "|O", keywords, &timeout_obj))
    return NULL;

  if (self->reaped)
    return PyLong_FromLong (self->status);

  if (timeout_obj == Py_None)
    {
      rc = sandbox_reap_blocking (self);
      if (rc < 0)
        return NULL;

      return PyLong_FromLong (self->status);
    }

  {
    double timeout = PyFloat_AsDouble (timeout_obj);

    if (timeout == -1.0 && PyErr_Occurred ())
      return NULL;

    if (timeout < 0)
      {
        PyErr_SetString (PyExc_ValueError, "timeout must not be negative");
        return NULL;
      }

    rc = sandbox_wait_timeout (self, timeout);
    if (rc < 0)
      return NULL;

    if (rc == 0)
      Py_RETURN_NONE;

    return PyLong_FromLong (self->status);
  }
}

/* Only the supervisor is signalled. Every sandbox this module starts has
 * its own pid namespace and --die-with-parent, so when the supervisor dies
 * the kernel kills the sandbox init and then every process of the namespace
 * with it - including processes that have daemonized themselves and would
 * no longer be visible to a scan of /proc. The supervisor itself goes away
 * when the process that started it closes the liveness descriptor, not
 * through PR_SET_PDEATHSIG, which would tie it to the starting thread. */
static PyObject *
Sandbox_terminate (SandboxObject *self,
                   PyObject      *Py_UNUSED (ignored))
{
  if (!sandbox_is_ours (self))
    return sandbox_not_ours ();

  if (!self->reaped)
    sandbox_signal (self->pid, self->pidfd, SIGTERM);

  Py_RETURN_NONE;
}

static PyObject *
Sandbox_kill (SandboxObject *self,
              PyObject      *Py_UNUSED (ignored))
{
  if (!sandbox_is_ours (self))
    return sandbox_not_ours ();

  if (!self->reaped)
    sandbox_signal (self->pid, self->pidfd, SIGKILL);

  Py_RETURN_NONE;
}

#ifdef BWRAP_HAVE_SSH

/* ------------------------------------------------------------------ */
/* interactive sandboxes: an SSH server as the init process            */
/* ------------------------------------------------------------------ */

/* One connection attempt to 127.0.0.1:port, giving up after attempt_ms.
 * Returns 1 when the server accepted the connection, 0 when nothing is
 * listening yet, -1 on an unexpected error. */
/* The inodes of the listening sockets that can accept a connection to
 * 127.0.0.1:port. Comparing the port number alone is not enough: a socket
 * bound to another address (127.0.0.2, say) has the same port and would be
 * taken for the server of the sandbox. IPv6 sockets are read as well. */
#define MAX_LISTENING_INODES 8

static int
address_serves_loopback (const char *address)
{
  /* /proc/net/tcp writes an IPv4 address as 8 hex digits in the byte order
   * of the machine, /proc/net/tcp6 as 16 bytes, four per word. */
  static const char *const candidates[] = {
    "0100007F",                             /* 127.0.0.1 */
    "00000000",                             /* 0.0.0.0, every IPv4 address */
    "0000000000000000FFFF00000100007F",     /* ::ffff:127.0.0.1 */
    "00000000000000000000000000000000",     /* ::, every address */
  };
  size_t i;

  for (i = 0; i < sizeof (candidates) / sizeof (candidates[0]); i++)
    if (strcasecmp (address, candidates[i]) == 0)
      return 1;

  return 0;
}

static int
collect_listening_inodes (const char     *path,
                          int             port,
                          unsigned long  *inodes,
                          int             max_inodes,
                          int             n_inodes)
{
  FILE *tcp = fopen (path, "r");
  char line[512];

  if (tcp == NULL)
    return n_inodes;

  /* Skip the header. */
  if (fgets (line, sizeof (line), tcp) == NULL)
    {
      fclose (tcp);
      return n_inodes;
    }

  while (n_inodes < max_inodes && fgets (line, sizeof (line), tcp) != NULL)
    {
      char local[64];
      char state[8];
      unsigned long entry_inode = 0;
      char *colon;
      int entry_port;

      /* The columns are: sl, local_address, rem_address, st, tx:rx,
       * tr:tm, retrnsmt, uid, timeout, inode. Several of them contain
       * colons, so the line is split by whitespace rather than scanned
       * field by field. */
      if (sscanf (line, "%*s %63s %*s %7s %*s %*s %*s %*s %*s %lu",
                  local, state, &entry_inode) != 3)
        continue;

      if (strcmp (state, "0A") != 0) /* TCP_LISTEN */
        continue;

      colon = strchr (local, ':');
      if (colon == NULL)
        continue;

      *colon = '\0';
      entry_port = (int) strtoul (colon + 1, NULL, 16);

      if (entry_port != port || !address_serves_loopback (local))
        continue;

      inodes[n_inodes++] = entry_inode;
    }

  fclose (tcp);
  return n_inodes;
}

static int
listening_socket_inodes (int            port,
                         unsigned long *inodes,
                         int            max_inodes)
{
  int n_inodes = 0;

  n_inodes = collect_listening_inodes ("/proc/net/tcp", port, inodes,
                                       max_inodes, n_inodes);
  n_inodes = collect_listening_inodes ("/proc/net/tcp6", port, inodes,
                                       max_inodes, n_inodes);
  return n_inodes;
}

/* Whether pid is ancestor's child, grandchild and so on. */
static int
is_descendant_of (pid_t pid,
                  pid_t ancestor)
{
  int depth;

  for (depth = 0; depth < 64; depth++)
    {
      char path[64];
      char stat_line[512];
      FILE *stat_file;
      char *after_comm;
      long ppid;

      if (pid <= 1)
        return 0;

      snprintf (path, sizeof (path), "/proc/%d/stat", (int) pid);
      stat_file = fopen (path, "r");
      if (stat_file == NULL)
        return 0;

      if (fgets (stat_line, sizeof (stat_line), stat_file) == NULL)
        {
          fclose (stat_file);
          return 0;
        }
      fclose (stat_file);

      /* The command line may contain spaces and parentheses; the fields
       * after it start after the last ')'. */
      after_comm = strrchr (stat_line, ')');
      if (after_comm == NULL)
        return 0;

      if (sscanf (after_comm + 1, " %*c %ld", &ppid) != 1)
        return 0;

      if ((pid_t) ppid == ancestor)
        return 1;

      pid = (pid_t) ppid;
    }

  return 0;
}

/* Whether the process listening on a loopback port belongs to the sandbox
 * whose supervisor is supervisor_pid. A banner proves that something speaks
 * SSH on that port; this proves that it is our sandbox and not a stranger
 * that happened to take the port first. */
static int
port_is_served_by_sandbox (int   port,
                           pid_t supervisor_pid)
{
  unsigned long inodes[MAX_LISTENING_INODES];
  int n_inodes;
  int i;
  DIR *proc;
  struct dirent *entry;
  int served = 0;

  n_inodes = listening_socket_inodes (port, inodes, MAX_LISTENING_INODES);
  if (n_inodes == 0)
    return 0;

  proc = opendir ("/proc");
  if (proc == NULL)
    return 0;

  while (!served && (entry = readdir (proc)) != NULL)
    {
      char fd_dir[64];
      DIR *fds;
      struct dirent *fd_entry;

      if (entry->d_name[0] < '1' || entry->d_name[0] > '9')
        continue;

      snprintf (fd_dir, sizeof (fd_dir), "/proc/%s/fd", entry->d_name);
      fds = opendir (fd_dir);
      if (fds == NULL)
        continue;

      while (!served && (fd_entry = readdir (fds)) != NULL)
        {
          char link_path[128];
          char target[64];
          ssize_t len;

          if (fd_entry->d_name[0] == '.')
            continue;

          snprintf (link_path, sizeof (link_path), "%s/%s", fd_dir, fd_entry->d_name);
          len = readlink (link_path, target, sizeof (target) - 1);
          if (len <= 0)
            continue;
          target[len] = '\0';

          unsigned long inode;

          if (strncmp (target, "socket:[", 8) != 0)
            continue;

          inode = strtoul (target + 8, NULL, 10);
          for (i = 0; i < n_inodes; i++)
            if (inodes[i] == inode &&
                is_descendant_of ((pid_t) strtol (entry->d_name, NULL, 10),
                                  supervisor_pid))
              served = 1;
        }

      closedir (fds);
    }

  closedir (proc);
  return served;
}

/* A connection alone proves nothing: anything may listen on that port.
 * The server of an interactive sandbox announces itself with an SSH banner,
 * so wait for it and accept only a connection that sends one. Returns 1
 * when the banner arrived, 0 when it did not yet (the caller retries), -1
 * on an unexpected error. Takes ownership of fd. */
static int
read_ssh_banner (int fd,
                 int attempt_ms)
{
  static const char prefix[] = "SSH-2.0-";
  const size_t prefix_len = sizeof (prefix) - 1;
  struct pollfd pfd;
  char banner[16];
  ssize_t n;
  int rc;

  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;

  Py_BEGIN_ALLOW_THREADS
  rc = poll (&pfd, 1, attempt_ms);
  Py_END_ALLOW_THREADS

  if (rc == 0)
    {
      close (fd);
      return 0;
    }

  if (rc < 0)
    {
      int saved = errno;

      close (fd);
      errno = saved;
      return -1;
    }

  n = read (fd, banner, sizeof (banner) - 1);
  close (fd);

  if (n < 0)
    {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return 0;
      return -1;
    }

  if (n == 0)
    return 0;

  banner[n] = '\0';

  return strncmp (banner, prefix, prefix_len) == 0 ? 1 : 0;
}

static int
try_connect (int port,
             int attempt_ms)
{
  struct sockaddr_in address;
  struct pollfd pfd;
  int fd;
  int rc;
  int error = 0;
  socklen_t error_len = sizeof (error);

  fd = socket (AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;

  memset (&address, 0, sizeof (address));
  address.sin_family = AF_INET;
  address.sin_port = htons ((uint16_t) port);
  address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

  rc = connect (fd, (struct sockaddr *) &address, sizeof (address));
  if (rc == 0)
    return read_ssh_banner (fd, attempt_ms);

  if (errno != EINPROGRESS)
    {
      close (fd);
      return errno == ECONNREFUSED ? 0 : -1;
    }

  pfd.fd = fd;
  pfd.events = POLLOUT;
  pfd.revents = 0;

  Py_BEGIN_ALLOW_THREADS
  rc = poll (&pfd, 1, attempt_ms);
  Py_END_ALLOW_THREADS

  if (rc == 0)
    {
      close (fd);
      return 0;
    }

  if (rc < 0)
    {
      int saved = errno;

      close (fd);
      errno = saved;
      return -1;
    }

  if (getsockopt (fd, SOL_SOCKET, SO_ERROR, &error, &error_len) != 0)
    {
      close (fd);
      return -1;
    }

  if (error != 0)
    {
      close (fd);
      return error == ECONNREFUSED ? 0 : -1;
    }

  return read_ssh_banner (fd, attempt_ms);
}

static PyObject *
Sandbox_port_get (SandboxObject *self,
                  void          *Py_UNUSED (closure))
{
  return PyLong_FromLong ((long) self->port);
}

static PyObject *
Sandbox_host_public_key_get (SandboxObject *self,
                             void          *Py_UNUSED (closure))
{
  if (self->host_public_key == NULL)
    Py_RETURN_NONE;

  return PyUnicode_FromString (self->host_public_key);
}

static PyObject *
Sandbox_client_key_get (SandboxObject *self,
                        void          *Py_UNUSED (closure))
{
  if (self->client_key == NULL)
    Py_RETURN_NONE;

  return PyUnicode_FromString (self->client_key);
}

static PyObject *
Sandbox_connect_command_get (SandboxObject *self,
                             void          *Py_UNUSED (closure))
{
  if (self->connect_command == NULL)
    Py_RETURN_NONE;

  return PyUnicode_FromString (self->connect_command);
}

static PyObject *
Sandbox_workspace_get (SandboxObject *self,
                       void          *Py_UNUSED (closure))
{
  if (self->workspace == NULL)
    Py_RETURN_NONE;

  return PyUnicode_FromString (self->workspace);
}

static PyObject *
Sandbox_wait_ready (SandboxObject *self,
                    PyObject      *args,
                    PyObject      *kwargs)
{
  if (!sandbox_is_ours (self))
    return sandbox_not_ours ();

  static char *keywords[] = { "timeout", NULL };
  double timeout = 30.0;
  double deadline;
  struct timespec pause = { 0, 50000000 }; /* 50 ms */

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "|d", keywords, &timeout))
    return NULL;

  if (timeout < 0)
    {
      PyErr_SetString (PyExc_ValueError, "timeout must not be negative");
      return NULL;
    }

  if (self->port < 0)
    {
      PyErr_SetString (PyExc_ValueError, "the sandbox is not interactive");
      return NULL;
    }

  deadline = monotonic_now () + timeout;

  for (;;)
    {
      int attempt;
      int reaped;

      reaped = sandbox_try_reap (self, NULL);
      if (reaped < 0)
        return NULL;
      if (reaped > 0)
        Py_RETURN_FALSE;

      attempt = try_connect (self->port, 200);
      if (attempt < 0)
        return PyErr_SetFromErrno (PyExc_OSError);
      if (attempt > 0 && port_is_served_by_sandbox (self->port, self->pid))
        Py_RETURN_TRUE;

      if (monotonic_now () >= deadline)
        Py_RETURN_FALSE;

      Py_BEGIN_ALLOW_THREADS
      nanosleep (&pause, NULL);
      Py_END_ALLOW_THREADS
    }
}

#endif /* BWRAP_HAVE_SSH */

static PyMethodDef Sandbox_methods[] = {
  { "poll", (PyCFunction) Sandbox_poll, METH_NOARGS,
    "poll()\n--\n\nReturn None while the sandbox is running, its exit status otherwise." },
  { "wait", (PyCFunction) (void (*) (void)) Sandbox_wait, METH_VARARGS | METH_KEYWORDS,
    "wait(timeout=None)\n--\n\nWait for the sandbox and return its exit status; with a\n"
    "timeout in seconds, return None if the sandbox is still running." },
  { "terminate", (PyCFunction) Sandbox_terminate, METH_NOARGS,
    "terminate()\n--\n\nSend SIGTERM to the supervisor of the sandbox. The sandbox has its own\n"
    "pid namespace and dies with its supervisor, so everything inside it goes away too." },
  { "kill", (PyCFunction) Sandbox_kill, METH_NOARGS,
    "kill()\n--\n\nSend SIGKILL to the supervisor of the sandbox, and with it to everything\n"
    "inside it." },
#ifdef BWRAP_HAVE_SSH
  { "wait_ready", (PyCFunction) (void (*) (void)) Sandbox_wait_ready, METH_VARARGS | METH_KEYWORDS,
    "wait_ready(timeout=30.0)\n--\n\nWait until the SSH server of an interactive sandbox accepts\n"
    "connections on its port. Returns True when it does, False if the timeout expires\n"
    "or the sandbox is gone; a timeout is not an error, exactly like wait(timeout)." },
#endif
  { NULL, NULL, 0, NULL }
};

static PyGetSetDef Sandbox_getset[] = {
  { "pid", (getter) Sandbox_pid_get, NULL,
    "Process id of the sandbox supervisor.", NULL },
#ifdef BWRAP_HAVE_SSH
  { "port", (getter) Sandbox_port_get, NULL,
    "TCP port of the SSH server of an interactive sandbox on the host loopback.", NULL },
  { "host_public_key", (getter) Sandbox_host_public_key_get, NULL,
    "The ssh-ed25519 public key of the host key generated for this sandbox; put it in\n"
    "known_hosts as \"[127.0.0.1]:<port> <key>\" to pin it.", NULL },
  { "workspace", (getter) Sandbox_workspace_get, NULL,
    "Host directory bind-mounted writable at ~/work inside the sandbox.", NULL },
  { "client_key", (getter) Sandbox_client_key_get, NULL,
    "Private key to connect with, when interactive() generated one itself because no\n"
    "public_key was given; None otherwise. It lives in the workspace, so this is a\n"
    "convenience for tests and experiments, not a security boundary.", NULL },
  { "connect_command", (getter) Sandbox_connect_command_get, NULL,
    "A ready-made ssh command line that connects to this sandbox with client_key and\n"
    "pins its host key; None when interactive() was given a public_key.", NULL },
#endif
  { NULL, NULL, NULL, NULL, NULL }
};

static void
Sandbox_dealloc (SandboxObject *self)
{
  /* A sandbox nobody holds a handle for can never be reached again, so it
   * goes away with its Sandbox: reaped if it has already finished, killed
   * and reaped otherwise. Keep a reference for as long as the sandbox
   * should run.
   *
   * This also runs at interpreter exit, for every Sandbox that is still
   * alive: those sandboxes are killed too. The kill is followed by a
   * bounded wait, never an unbounded one, so a sandbox that is slow to
   * die cannot hang the interpreter. */
  if (sandbox_is_ours (self))
    sandbox_take_down (self);

  if (self->pidfd >= 0)
    {
      close (self->pidfd);
      self->pidfd = -1;
    }

  if (self->lock != NULL)
    {
      PyThread_free_lock (self->lock);
      self->lock = NULL;
    }

  Py_XDECREF (self->options);
  self->options = NULL;

  free (self->host_public_key);
  self->host_public_key = NULL;
  free (self->workspace);
  self->workspace = NULL;
  free (self->client_key);
  self->client_key = NULL;
  free (self->connect_command);
  self->connect_command = NULL;

  Py_TYPE (self)->tp_free ((PyObject *) self);
}

static PyTypeObject SandboxType = {
  PyVarObject_HEAD_INIT (NULL, 0)
  .tp_name = "bwrap.Sandbox",
  .tp_doc = "Sandbox(pid, options)\n--\n\nA sandbox running in the background. Created by bwrap.spawn()\n"
            "and bwrap.run_script(); it never waits on its own.\n\n"
            "When the Sandbox object is garbage collected the sandbox is taken down with\n"
            "it: reaped if it has already finished, killed and reaped otherwise. Keep a\n"
            "reference for as long as the sandbox should run.",
  .tp_basicsize = sizeof (SandboxObject),
  .tp_itemsize = 0,
  .tp_flags = Py_TPFLAGS_DEFAULT,
  .tp_dealloc = (destructor) Sandbox_dealloc,
  .tp_methods = Sandbox_methods,
  .tp_getset = Sandbox_getset,
};

/* ------------------------------------------------------------------ */
/* module functions                                                    */
/* ------------------------------------------------------------------ */

/* The default sandbox: the directories of the host system a program needs
 * to run, read-only, with a private /tmp, /proc and /dev. The root of the
 * sandbox is otherwise empty.
 *
 * Binding the whole host root read-only would drag in whatever is mounted
 * under it, and remounting a submount that is being changed at that moment
 * (an overlayfs upper directory, say) fails with EINVAL, which makes the
 * sandbox fail to start. Binding the directories one by one keeps the
 * sandbox independent of what else happens on the host. */
static PyObject *
default_options (void)
{
  static const char *const host_directories[] = {
    "/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc"
  };
  bwrap_options *opts = bwrap_options_new ();
  char *error = NULL;
  PyObject *result;
  size_t i;
  int failed = 0;

  if (opts == NULL)
    return PyErr_NoMemory ();

  for (i = 0; i < sizeof (host_directories) / sizeof (host_directories[0]); i++)
    if (bwrap_options_ro_bind (opts, host_directories[i], host_directories[i],
                               1, &error) != 0)
      {
        failed = 1;
        break;
      }

  if (failed ||
      bwrap_options_tmpfs (opts, "/tmp", &error) != 0 ||
      bwrap_options_proc (opts, "/proc", &error) != 0 ||
      bwrap_options_dev (opts, "/dev", &error) != 0 ||
      /* The sandbox gets its own pid namespace and dies with its
       * supervisor: killing the supervisor then tears down everything
       * inside, including processes that have daemonized themselves. */
      bwrap_options_unshare (opts, BWRAP_UNSHARE_PID, &error) != 0 ||
      bwrap_options_die_with_parent (opts, &error) != 0)
    {
      PyObject *exception = raise_lib_error (error, "the default sandbox could not be built");

      bwrap_options_free (opts);
      return exception;
    }

  result = Options_from_pointer (opts);
  return result;
}

/* Takes the options reference, including on failure. */
static PyObject *
spawn_prepared (PyObject *options_obj)
{
  OptionsObject *opts = (OptionsObject *) options_obj;
  int liveness_fd;
  char *error = NULL;
  pid_t pid = -1;
  SandboxObject *sandbox;
  int rc;

  liveness_fd = module_liveness_fd ();
  if (liveness_fd < 0)
    {
      PyErr_SetFromErrno (PyExc_OSError);
      Py_DECREF (options_obj);
      return NULL;
    }

  Py_BEGIN_ALLOW_THREADS
  forking_supervisor = 1;
  rc = bwrap_spawn_with_liveness (opts->opts, liveness_fd, &pid, &error);
  forking_supervisor = 0;
  Py_END_ALLOW_THREADS

  if (rc != 0)
    {
      PyObject *exception = raise_lib_error (error, "the sandbox could not be started");

      Py_DECREF (options_obj);
      return exception;
    }

  sandbox = (SandboxObject *) SandboxType.tp_alloc (&SandboxType, 0);
  if (sandbox == NULL)
    {
      kill (pid, SIGKILL);
      while (waitpid (pid, NULL, 0) == -1 && errno == EINTR)
        ;
      Py_DECREF (options_obj);
      return NULL;
    }

  sandbox->pid = pid;
  sandbox->owner_pid = getpid ();
  sandbox->reaped = 0;
  sandbox->status = -1;
  sandbox->port = -1; /* not an interactive sandbox */
  sandbox->host_public_key = NULL;
  sandbox->workspace = NULL;
  sandbox->client_key = NULL;
  sandbox->connect_command = NULL;
  sandbox->options = options_obj; /* steals the reference */
  sandbox->pidfd = sandbox_open_pidfd (pid);
  sandbox->lock = PyThread_allocate_lock ();

  if (sandbox->lock == NULL)
    {
      Py_DECREF (sandbox); /* takes the sandbox down with it */
      return PyErr_NoMemory ();
    }

  return (PyObject *) sandbox;
}

static PyObject *
spawn_with_command (PyObject *command,
                    PyObject *options)
{
  PyObject *options_obj;
  PyObject *keep = NULL;
  const char **argv = NULL;
  int argc = 0;
  char *error = NULL;
  int rc;

  if (options == NULL || options == Py_None)
    {
      options_obj = default_options ();
      if (options_obj == NULL)
        return NULL;
    }
  else
    {
      if (!PyObject_TypeCheck (options, &OptionsType))
        {
          PyErr_SetString (PyExc_TypeError, "options must be a bwrap.Options instance");
          return NULL;
        }

      Py_INCREF (options);
      options_obj = options;
    }

  if (sequence_to_argv (command, &argv, &argc, &keep) != 0)
    {
      Py_DECREF (options_obj);
      return NULL;
    }

  rc = bwrap_options_finish_config (((OptionsObject *) options_obj)->opts,
                                    argc, argv, &error);
  PyMem_Free (argv);
  Py_DECREF (keep);

  if (rc != 0)
    {
      Py_DECREF (options_obj);
      return raise_lib_error (error, "the command could not be set");
    }

  return spawn_prepared (options_obj);
}

static int
config_argv (PyObject *value, const char ***argv, int *argc, PyObject **keep)
{
  Py_ssize_t i;

  if (!PySequence_Check (value) || PyUnicode_Check (value) ||
      PyBytes_Check (value) || PyByteArray_Check (value))
    {
      PyErr_SetString (PyExc_TypeError, "configuration arguments must be a sequence of strings");
      return -1;
    }

  if (sequence_to_argv (value, argv, argc, keep) != 0)
    return -1;

  for (i = 0; i < *argc; i++)
    {
      Py_ssize_t length;

      PyUnicode_AsUTF8AndSize (PySequence_Fast_GET_ITEM (*keep, i), &length);
      if (memchr ((*argv)[i], '\0', (size_t) length) != NULL)
        {
          PyErr_SetString (PyExc_ValueError, "configuration arguments cannot contain NUL bytes");
          return -1;
        }
    }

  return 0;
}

static PyObject *
config_mapping_items (PyObject *mapping, const char *message)
{
  PyObject *items = PyMapping_Check (mapping) ? PyMapping_Items (mapping) : NULL;

  if (items == NULL && (!PyErr_Occurred () || PyErr_ExceptionMatches (PyExc_AttributeError)))
    PyErr_SetString (PyExc_TypeError, message);

  return items;
}

static int
config_source_string (PyObject *value, const char *key, const char **out)
{
  Py_ssize_t length;

  if (value == NULL)
    return 0;

  if (!PyUnicode_Check (value))
    {
      PyErr_Format (PyExc_TypeError, "configuration %s must be a string", key);
      return -1;
    }

  *out = PyUnicode_AsUTF8AndSize (value, &length);
  if (*out == NULL)
    return -1;

  if (memchr (*out, '\0', (size_t) length) != NULL)
    {
      PyErr_Format (PyExc_ValueError, "configuration %s cannot contain NUL bytes", key);
      return -1;
    }

  return 0;
}

/* Decode a mapping into a library document. Python's own concerns stay
 * here - the types of the decoded objects - while names, syntax, arity, the
 * command and the source are validated by the library's document builder,
 * the reader the YAML file goes through. */
static BwrapConfigDocument *
decode_config (PyObject *mapping, unsigned flags)
{
  PyObject *items = NULL, *options = NULL, *command = NULL;
  PyObject *from = NULL, *writable = NULL, *sandbox_name = NULL;
  PyObject *entries = NULL, *operation = NULL, *keep = NULL;
  BwrapConfigDocument *doc = NULL, *result = NULL;
  const char *text = NULL;
  const char **argv = NULL;
  int argc = 0;
  Py_ssize_t i;
  char *error = NULL;

  items = config_mapping_items (mapping, "configuration must be a mapping");
  if (items == NULL)
    goto out;

  for (i = 0; i < PyList_GET_SIZE (items); i++)
    {
      PyObject *pair = PyList_GET_ITEM (items, i);
      PyObject *key;
      PyObject **field = NULL;
      const char *name;
      Py_ssize_t length;

      if (!PyTuple_Check (pair) || PyTuple_GET_SIZE (pair) != 2 ||
          !PyUnicode_Check (key = PyTuple_GET_ITEM (pair, 0)))
        {
          PyErr_SetString (PyExc_TypeError, "configuration keys must be strings");
          goto out;
        }

      name = PyUnicode_AsUTF8AndSize (key, &length);
      if (name == NULL)
        goto out;
      if (memchr (name, '\0', (size_t) length) == NULL)
        switch (bwrap_config_field_id (name))
          {
          case BWRAP_CONFIG_FIELD_OPTIONS: field = &options; break;
          case BWRAP_CONFIG_FIELD_COMMAND: field = &command; break;
          case BWRAP_CONFIG_FIELD_FROM: field = &from; break;
          case BWRAP_CONFIG_FIELD_WRITABLE: field = &writable; break;
          case BWRAP_CONFIG_FIELD_NAME: field = &sandbox_name; break;
          case BWRAP_CONFIG_FIELD_UNKNOWN: break;
          }

      if (field == NULL || *field != NULL)
        {
          PyErr_Format (PyExc_ValueError, "unknown or duplicate configuration key %R", key);
          goto out;
        }
      *field = PyTuple_GET_ITEM (pair, 1);
    }

  doc = bwrap_config_document_new ();

  if (options != NULL)
    {
      if (!PySequence_Check (options) || PyUnicode_Check (options) ||
          PyBytes_Check (options) || PyByteArray_Check (options))
        {
          PyErr_SetString (PyExc_TypeError, "configuration options must be a sequence of mappings");
          goto out;
        }

      /* Snapshot the sequence: a custom mapping's items() may mutate it. */
      entries = PySequence_Tuple (options);
      if (entries == NULL)
        goto out;

      for (i = 0; i < PyTuple_GET_SIZE (entries); i++)
        {
          PyObject *pair, *key;
          const char *name;
          Py_ssize_t length;

          operation = config_mapping_items (PyTuple_GET_ITEM (entries, i),
                                            "each configuration option must be a mapping");
          if (operation == NULL)
            goto out;

          if (PyList_GET_SIZE (operation) != 1)
            {
              PyErr_Format (PyExc_ValueError, "options[%zd] must contain one option", i);
              goto out;
            }

          pair = PyList_GET_ITEM (operation, 0);
          if (!PyTuple_Check (pair) || PyTuple_GET_SIZE (pair) != 2 ||
              !PyUnicode_Check (key = PyTuple_GET_ITEM (pair, 0)))
            {
              PyErr_Format (PyExc_TypeError, "options[%zd] must have a string key", i);
              goto out;
            }

          name = PyUnicode_AsUTF8AndSize (key, &length);
          if (name == NULL)
            goto out;
          if (memchr (name, '\0', (size_t) length) != NULL)
            {
              PyErr_Format (PyExc_ValueError, "options[%zd] name cannot contain NUL bytes", i);
              goto out;
            }

          if (config_argv (PyTuple_GET_ITEM (pair, 1), &argv, &argc, &keep) != 0)
            goto out;

          if (bwrap_config_document_add_option (doc, name, argc, argv, &error) != 0)
            {
              PyErr_Format (PyExc_ValueError, "options[%zd]: %s", i,
                            error != NULL ? error : "invalid option");
              goto out;
            }

          PyMem_Free (argv);
          argv = NULL;
          Py_CLEAR (keep);
          Py_CLEAR (operation);
        }
    }

  if (command != NULL)
    {
      if (config_argv (command, &argv, &argc, &keep) != 0)
        goto out;
      if (bwrap_config_document_set_command (doc, argc, argv, &error) != 0)
        {
          PyErr_SetString (PyExc_ValueError, error != NULL ? error : "invalid configuration command");
          goto out;
        }
    }

  if (config_source_string (from, "from", &text) != 0)
    goto out;
  if (text != NULL && bwrap_config_document_set_from (doc, text, &error) != 0)
    {
      PyErr_SetString (PyExc_ValueError, error != NULL ? error : "invalid sandbox source");
      goto out;
    }
  text = NULL;
  if (config_source_string (writable, "writable", &text) != 0)
    goto out;
  if (text != NULL && bwrap_config_document_set_writable (doc, text, &error) != 0)
    {
      PyErr_SetString (PyExc_ValueError, error != NULL ? error : "invalid sandbox source");
      goto out;
    }
  text = NULL;
  if (config_source_string (sandbox_name, "name", &text) != 0)
    goto out;
  if (text != NULL && bwrap_config_document_set_name (doc, text, &error) != 0)
    {
      PyErr_SetString (PyExc_ValueError, error != NULL ? error : "invalid sandbox name");
      goto out;
    }

  if (bwrap_config_document_finish (doc, flags, &error) != 0)
    {
      PyErr_SetString (PyExc_ValueError, error != NULL ? error : "invalid configuration");
      goto out;
    }

  result = doc;
  doc = NULL;

out:
  free (error);
  PyMem_Free (argv);
  Py_XDECREF (keep);
  Py_XDECREF (operation);
  Py_XDECREF (entries);
  Py_XDECREF (items);
  bwrap_config_document_free (doc);
  return result;
}

static PyObject *
string_list (const char *const *args)
{
  PyObject *list = PyList_New (0);

  for (; list != NULL && *args != NULL; args++)
    {
      PyObject *item = PyUnicode_FromString (*args);

      if (item == NULL || PyList_Append (list, item) != 0)
        Py_CLEAR (list);
      Py_XDECREF (item);
    }
  return list;
}

/* The normalized mapping of a document: from and writable when present,
 * the ordered options, and the command when present. */
static PyObject *
document_mapping (const BwrapConfigDocument *doc)
{
  PyObject *result = PyDict_New ();
  PyObject *options = PyList_New (0);
  PyObject *value = NULL;
  size_t i;

  if (result == NULL || options == NULL)
    goto fail;

  for (i = 0; i < bwrap_config_document_n_options (doc); i++)
    {
      PyObject *record = PyDict_New ();
      int added = -1;

      value = record != NULL ? string_list (bwrap_config_document_option_args (doc, i)) : NULL;
      if (value != NULL &&
          PyDict_SetItemString (record, bwrap_config_document_option_name (doc, i), value) == 0)
        added = PyList_Append (options, record);
      Py_XDECREF (record);
      Py_CLEAR (value);
      if (added != 0)
        goto fail;
    }

  if ((bwrap_config_document_from (doc) != NULL &&
       ((value = PyUnicode_FromString (bwrap_config_document_from (doc))) == NULL ||
        PyDict_SetItemString (result, "from", value) != 0)))
    goto fail;
  Py_CLEAR (value);
  if ((bwrap_config_document_writable (doc) != NULL &&
       ((value = PyUnicode_FromString (bwrap_config_document_writable (doc))) == NULL ||
        PyDict_SetItemString (result, "writable", value) != 0)))
    goto fail;
  Py_CLEAR (value);
  if ((bwrap_config_document_name (doc) != NULL &&
       ((value = PyUnicode_FromString (bwrap_config_document_name (doc))) == NULL ||
        PyDict_SetItemString (result, "name", value) != 0)))
    goto fail;
  Py_CLEAR (value);
  if (PyDict_SetItemString (result, "options", options) != 0)
    goto fail;
  if (bwrap_config_document_has_command (doc) &&
      ((value = string_list (bwrap_config_document_command_args (doc))) == NULL ||
       PyDict_SetItemString (result, "command", value) != 0))
    goto fail;

  Py_XDECREF (value);
  Py_DECREF (options);
  return result;

fail:
  Py_XDECREF (value);
  Py_XDECREF (options);
  Py_XDECREF (result);
  return NULL;
}

static PyObject *
module_parse_config (PyObject *Py_UNUSED (self), PyObject *mapping)
{
  BwrapConfigDocument *doc = decode_config (mapping, BWRAP_CONFIG_COMMAND_OPTIONAL);
  PyObject *result;

  if (doc == NULL)
    return NULL;
  result = document_mapping (doc);
  bwrap_config_document_free (doc);
  return result;
}

static PyObject *
module_spawn_config (PyObject *Py_UNUSED (self), PyObject *mapping)
{
  BwrapConfigDocument *doc = decode_config (mapping, BWRAP_CONFIG_COMMAND_REQUIRED);
  PyObject *options_obj, *result = NULL;
  int rc;
  char *error = NULL;
  bwrap_options *opts = NULL;
  BwrapSourceOptions source = { 0 };

  if (doc == NULL)
    return NULL;

  opts = bwrap_options_new ();
  if (bwrap_options_apply_config_document (opts, doc, &source, &error) != 0)
    {
      PyErr_SetString (PyExc_ValueError, error != NULL ? error : "invalid configuration");
      goto out;
    }

#ifdef BWRAP_HAVE_DOCKER
  Py_BEGIN_ALLOW_THREADS
  rc = bwrap_docker_source_apply (&source, opts, &error);
  Py_END_ALLOW_THREADS
  if (rc != 0)
    {
      PyErr_SetString (rc == -2 ? PyExc_OSError : PyExc_ValueError,
                       error != NULL ? error : "Docker configuration failed");
      goto out;
    }
  if (PyErr_CheckSignals () != 0)
    goto out;
#else
  (void) rc;
  if (bwrap_source_docker_image (&source) != NULL)
    {
      PyErr_SetString (PyExc_ValueError, "Docker source is unavailable in this build");
      goto out;
    }
#endif

  options_obj = Options_from_pointer (opts);
  opts = NULL;
  if (options_obj != NULL)
    result = spawn_prepared (options_obj);

out:
  free (error);
  bwrap_options_free (opts);
  bwrap_source_options_clear (&source);
  bwrap_config_document_free (doc);
  return result;
}

static PyObject *
module_spawn (PyObject *Py_UNUSED (self),
              PyObject *args,
              PyObject *kwargs)
{
  static char *keywords[] = { "command", "options", NULL };
  PyObject *command;
  PyObject *options = Py_None;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "O|O", keywords, &command, &options))
    return NULL;

  return spawn_with_command (command, options);
}

static PyObject *
module_run_script (PyObject *Py_UNUSED (self),
                   PyObject *args,
                   PyObject *kwargs)
{
  static char *keywords[] = { "script", "options", NULL };
  const char *script;
  PyObject *options = Py_None;
  PyObject *command;
  PyObject *result;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "s|O", keywords, &script, &options))
    return NULL;

  command = Py_BuildValue ("[sss]", "/bin/sh", "-c", script);
  if (command == NULL)
    return NULL;

  result = spawn_with_command (command, options);
  Py_DECREF (command);

  return result;
}

#ifdef BWRAP_HAVE_SSH

/* Runs a program directly, without a shell, and returns its exit status,
 * or -1 if it could not be run. */
static int
run_program (const char  *path,
             char *const  argv[])
{
  pid_t pid;
  int status = 0;

  pid = fork ();
  if (pid < 0)
    return -1;

  if (pid == 0)
    {
      int devnull = open ("/dev/null", O_RDWR);

      if (devnull >= 0)
        {
          dup2 (devnull, STDOUT_FILENO);
          dup2 (devnull, STDERR_FILENO);
          if (devnull > 2)
            close (devnull);
        }

      execv (path, argv);
      _exit (127);
    }

  while (waitpid (pid, &status, 0) == -1)
    {
      if (errno != EINTR)
        return -1;
    }

  return WIFEXITED (status) ? WEXITSTATUS (status) : -1;
}

/* Runs a program directly, without a shell, and returns its exit status, or
 * -1 if it could not be run. Its standard output is collected into
 * *output, a malloc()ed NUL-terminated string, or NULL when the program
 * printed nothing. */
static int
run_program_capture (const char  *path,
                     char *const  argv[],
                     char        **output)
{
  int pipe_fds[2];
  pid_t pid;
  int status = 0;
  char *buffer = NULL;
  size_t len = 0;
  size_t capacity = 0;

  *output = NULL;

  /* O_CLOEXEC: a child started concurrently by another thread must not
   * inherit the write end and keep the reader waiting. dup2() in the child
   * clears the flag on the descriptor it targets. */
  if (pipe2 (pipe_fds, O_CLOEXEC) != 0)
    return -1;

  pid = fork ();
  if (pid < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }

  if (pid == 0)
    {
      int devnull = open ("/dev/null", O_RDWR);

      close (pipe_fds[0]);
      dup2 (pipe_fds[1], STDOUT_FILENO);
      if (devnull >= 0)
        {
          dup2 (devnull, STDERR_FILENO);
          if (devnull > 2)
            close (devnull);
        }
      if (pipe_fds[1] > 2)
        close (pipe_fds[1]);

      execv (path, argv);
      _exit (127);
    }

  close (pipe_fds[1]);

  for (;;)
    {
      char chunk[512];
      ssize_t n = read (pipe_fds[0], chunk, sizeof (chunk));

      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          break;
        }
      if (n == 0)
        break;

      if (len + (size_t) n + 1 > capacity)
        {
          size_t new_capacity = capacity == 0 ? 1024 : capacity * 2;
          char *grown;

          while (len + (size_t) n + 1 > new_capacity)
            new_capacity *= 2;

          grown = realloc (buffer, new_capacity);
          if (grown == NULL)
            break;

          buffer = grown;
          capacity = new_capacity;
        }

      memcpy (buffer + len, chunk, (size_t) n);
      len += (size_t) n;
      buffer[len] = '\0';
    }

  close (pipe_fds[0]);

  while (waitpid (pid, &status, 0) == -1)
    {
      if (errno != EINTR)
        break;
    }

  *output = buffer;
  return WIFEXITED (status) ? WEXITSTATUS (status) : -1;
}

/* The ssh-ed25519 line of dropbearkey -y output, as a malloc()ed string, or
 * NULL when the output has no such line. */
static char *
extract_public_key_line (const char *output)
{
  const char *line = output;

  while (line != NULL && *line != '\0')
    {
      const char *end = strchr (line, '\n');
      size_t len = end != NULL ? (size_t) (end - line) : strlen (line);

      while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\r' ||
                         line[len - 1] == '\t'))
        len--;

      if (len > strlen ("ssh-ed25519 ") &&
          strncmp (line, "ssh-ed25519 ", strlen ("ssh-ed25519 ")) == 0)
        {
          char *key = malloc (len + 1);

          if (key == NULL)
            {
              PyErr_NoMemory ();
              return NULL;
            }

          memcpy (key, line, len);
          key[len] = '\0';
          return key;
        }

      line = end != NULL ? end + 1 : NULL;
    }

  return NULL;
}

/* A port that is free right now on the host loopback. The port is released
 * again immediately, so another process may take it before the sandbox
 * binds it; pass an explicit port when that matters. */
static int
pick_free_port (void)
{
  struct sockaddr_in address;
  socklen_t len = sizeof (address);
  int fd;
  int port = -1;

  fd = socket (AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;

  memset (&address, 0, sizeof (address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
  address.sin_port = 0;

  if (bind (fd, (struct sockaddr *) &address, sizeof (address)) == 0 &&
      getsockname (fd, (struct sockaddr *) &address, &len) == 0)
    port = ntohs (address.sin_port);

  close (fd);
  return port;
}

#endif /* BWRAP_HAVE_SSH */

/* Where the wheel keeps its SSH helper programs. */
#ifdef BWRAP_HAVE_SSH
static char helper_dir[PATH_MAX];
#endif

static PyObject *
module_set_helper_dir (PyObject *Py_UNUSED (self),
                       PyObject *args)
{
  const char *path = NULL;

  if (!PyArg_ParseTuple (args, "s", &path))
    return NULL;

#ifdef BWRAP_HAVE_SSH
  snprintf (helper_dir, sizeof (helper_dir), "%s", path);
#endif
#ifdef BWRAP_HAVE_DOCKER
  bwrap_docker_set_helper_dir (path);
#endif

  Py_RETURN_NONE;
}

#ifdef BWRAP_HAVE_SSH
/* A tool of the given name in the package directory, or NULL. The caller
 * owns the buffer: two tools are resolved one after the other, and a shared
 * buffer would make the second path overwrite the first. */
static const char *
helper_dir_tool (const char *name,
                 char       *buffer,
                 size_t      size)
{
  if (helper_dir[0] == '\0')
    return NULL;

  snprintf (buffer, size, "%s/%s", helper_dir, name);

  return access (buffer, X_OK) == 0 ? buffer : NULL;
}

static const char *
resolve_tool (const char *parameter,
              const char *name,
              const char *build_path,
              const char *install_path,
              char       *buffer,
              size_t      buffer_size)
{
  const char *shipped = helper_dir_tool (name, buffer, buffer_size);

  if (parameter != NULL && parameter[0] != '\0')
    return parameter;

  if (shipped != NULL)
    return shipped;

  if (build_path != NULL && build_path[0] != '\0' && access (build_path, X_OK) == 0)
    return build_path;

  return install_path;
}

/* Creates a private directory below parent, named prefix + random suffix.
 * Returns a malloc()ed path, or NULL with a Python exception set. */
static char *
make_private_dir (const char *parent,
                  const char *prefix)
{
  size_t len = strlen (parent) + 1 + strlen (prefix) + 6 + 1;
  char *path = malloc (len);

  if (path == NULL)
    {
      PyErr_NoMemory ();
      return NULL;
    }

  snprintf (path, len, "%s/%sXXXXXX", parent, prefix);

  if (mkdtemp (path) == NULL)
    {
      PyErr_SetFromErrnoWithFilename (PyExc_OSError, path);
      free (path);
      return NULL;
    }

  return path;
}

static char *
join_path (const char *first,
           const char *second)
{
  size_t len = strlen (first) + 1 + strlen (second) + 1;
  char *path = malloc (len);

  if (path == NULL)
    {
      PyErr_NoMemory ();
      return NULL;
    }

  snprintf (path, len, "%s/%s", first, second);
  return path;
}

/* The directory containing path, as a malloc()ed string. */
static char *
parent_dir (const char *path)
{
  const char *slash = strrchr (path, '/');
  char *parent;
  size_t len;

  if (slash == NULL)
    return strdup (".");

  len = slash == path ? 1 : (size_t) (slash - path);
  parent = malloc (len + 1);
  if (parent == NULL)
    {
      PyErr_NoMemory ();
      return NULL;
    }

  memcpy (parent, path, len);
  parent[len] = '\0';
  return parent;
}

/* Whether path is a directory on a tmpfs that this user may write to. */
static bool
is_tmpfs_directory (const char *path)
{
  struct statfs info;

  if (statfs (path, &info) != 0)
    return false;

  if ((unsigned long) info.f_type != (unsigned long) TMPFS_MAGIC)
    return false;

  /* A tmpfs that belongs to somebody else, /run for instance, is no use
   * here, and failing on it instead of trying the next candidate would
   * make the caller pay for a directory it never chose. */
  return access (path, W_OK | X_OK) == 0;
}

/* Where the host key is generated: a per-user directory on a tmpfs, so that
 * the key never touches a persistent file system even for the moment before
 * it is read into a descriptor. */
static char *
choose_key_parent (const char *Py_UNUSED (workspace))
{
  const char *runtime_dir = getenv ("XDG_RUNTIME_DIR");
  char path[64];

  /* A directory on a tmpfs only: the private key must not reach a
   * persistent file system, however briefly, so a runtime directory that
   * happens to live on a disk is not good enough. */
  if (runtime_dir != NULL && is_tmpfs_directory (runtime_dir))
    return strdup (runtime_dir);

  snprintf (path, sizeof (path), "/run/user/%u", (unsigned) getuid ());
  if (is_tmpfs_directory (path))
    return strdup (path);

  if (is_tmpfs_directory ("/dev/shm"))
    return strdup ("/dev/shm");

  PyErr_Format (PyExc_OSError,
                "no directory on a tmpfs for the host key: tried $XDG_RUNTIME_DIR (%s), "
                "/run/user/%u and /dev/shm; set XDG_RUNTIME_DIR to a directory on a tmpfs",
                runtime_dir != NULL ? runtime_dir : "unset", (unsigned) getuid ());
  return NULL;
}

/* Removes the host key, the public key file dropbearkey writes next to it
 * and the directory that held them. */
static void
remove_key_dir (const char *key_dir,
                const char *host_key)
{
  if (host_key != NULL)
    {
      size_t len = strlen (host_key) + sizeof (".pub");
      char *public_key_file = malloc (len);

      if (public_key_file != NULL)
        {
          snprintf (public_key_file, len, "%s.pub", host_key);
          unlink (public_key_file);
          free (public_key_file);
        }

      unlink (host_key);
    }

  if (key_dir != NULL)
    rmdir (key_dir);
}

#define INTERACTIVE_STEP(call) \
  do { \
    if ((call) != 0) \
      goto fail; \
  } while (0)


/* Looks an executable up in PATH, so that a caller does not have to know
 * where ssh-keygen lives. */
static char *
find_in_path (const char *name)
{
  const char *path = getenv ("PATH");
  const char *cursor;

  if (path == NULL)
    return NULL;

  for (cursor = path; *cursor != '\0'; )
    {
      const char *end = strchr (cursor, ':');
      size_t len = end != NULL ? (size_t) (end - cursor) : strlen (cursor);
      char *candidate = malloc (len + 1 + strlen (name) + 1);

      if (candidate == NULL)
        return NULL;

      memcpy (candidate, cursor, len);
      candidate[len] = '/';
      strcpy (candidate + len + 1, name);

      if (access (candidate, X_OK) == 0)
        return candidate;

      free (candidate);
      if (end == NULL)
        break;
      cursor = end + 1;
    }

  return NULL;
}


/* Removes a client key directory that interactive() created itself. Only
 * called on a failure path: on success the key belongs to the caller. */
static void
remove_client_key_dir (const char *dir,
                       const char *key)
{
  if (key != NULL)
    {
      cleanup_free char *public_key_path = xasprintf ("%s.pub", key);

      unlink (key);
      unlink (public_key_path);
    }

  if (dir != NULL)
    rmdir (dir);
}

static PyObject *interactive_start (const char *public_key,
                                      const char *workspace_arg,
                                      PyObject   *port_obj,
                                      const char *init_arg,
                                      const char *keygen_arg,
                                      int        *port_unavailable,
                                      int        *used_port);

static PyObject *
module_interactive (PyObject *Py_UNUSED (self),
                    PyObject *args,
                    PyObject *kwargs)
{
  static char *keywords[] = {
    "public_key", "workspace", "port", "init_path", "keygen_path", NULL
  };
  PyObject *public_key_obj = Py_None;
  const char *public_key = NULL;
  const char *workspace_arg = NULL;
  PyObject *port_obj = Py_None;
  const char *init_arg = NULL;
  const char *keygen_arg = NULL;
  int port_unavailable = 0;
  int used_port = -1;
  int attempts = 0;
  PyObject *result = NULL;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "Os|Ozz", keywords,
                                    &public_key_obj, &workspace_arg, &port_obj,
                                    &init_arg, &keygen_arg))
    return NULL;

  if (public_key_obj != Py_None)
    {
      if (!PyUnicode_Check (public_key_obj))
        {
          PyErr_SetString (PyExc_TypeError, "public_key must be a string or None");
          return NULL;
        }

      public_key = PyUnicode_AsUTF8 (public_key_obj);
      if (public_key == NULL)
        return NULL;
    }

  for (attempts = 1; attempts <= 3; attempts++)
    {
      result = interactive_start (public_key, workspace_arg, port_obj,
                                  init_arg, keygen_arg,
                                  &port_unavailable, &used_port);

      /* A port the caller asked for is never retried: it is either free or
       * it is not. A port we picked ourselves may have been taken between
       * the probe and the bind, so try another one. */
      if (result != NULL || !port_unavailable || port_obj != Py_None)
        break;
    }

  if (result == NULL && port_unavailable && !PyErr_Occurred ())
    {
      if (port_obj != Py_None)
        PyErr_Format (PyExc_OSError,
                      "the SSH server could not listen on 127.0.0.1:%d: the sandbox "
                      "exited before it was ready, so the port is most likely in use",
                      used_port);
      else
        PyErr_Format (PyExc_OSError,
                      "the SSH server could not listen on any of %d free ports on "
                      "127.0.0.1: the sandbox exited before it was ready every time",
                      attempts);
    }

  return result;
}

/* interactive(public_key, workspace, port=None, init_path=None,
 *              keygen_path=None)
 *
 * Starts a sandbox whose init process IS an SSH server (dropbear linked into
 * bwrap-ssh-init), reachable on the host loopback. The server must not run
 * as root: an unprivileged user namespace denies setgroups(), so the login
 * user is the calling user and the server runs as that same uid.
 *
 * Nothing is left on the host file system when this returns: the host key is
 * generated in a private directory, read into a descriptor and the directory
 * removed before the sandbox starts, and authorized_keys never touches the
 * disk at all. The workspace belongs to the caller: it is created when it
 * does not exist and is never removed here. */
/* How the start-up of an interactive sandbox went. */
enum {
  STARTUP_READY,    /* the SSH server answered with its banner */
  STARTUP_STARTING, /* still alive, not answering yet */
  STARTUP_DIED      /* the supervisor is gone, so the server never listened */
};

/* Watches a freshly started interactive sandbox for a short while: an SSH
 * server that cannot bind its port (it is taken by someone else) makes
 * dropbear exit at once, and that has to be told apart from a server that
 * is merely slow. */
static int
sandbox_startup_state (pid_t pid,
                       int   port)
{
  struct timespec pause = { 0, 20000000 }; /* 20 ms */
  double deadline = monotonic_now () + 2.0;

  for (;;)
    {
      int status = 0;
      pid_t rc;
      int attempt;

      rc = waitpid (pid, &status, WNOHANG);
      if (rc > 0 || (rc < 0 && errno == ECHILD))
        return STARTUP_DIED;

      attempt = try_connect (port, 100);
      if (attempt > 0)
        {
          /* A banner from a stranger on our port is not readiness. */
          if (port_is_served_by_sandbox (port, pid))
            return STARTUP_READY;

          rc = waitpid (pid, &status, WNOHANG);
          if (rc > 0 || (rc < 0 && errno == ECHILD))
            return STARTUP_DIED;
        }

      if (monotonic_now () >= deadline)
        return STARTUP_STARTING;

      Py_BEGIN_ALLOW_THREADS
      nanosleep (&pause, NULL);
      Py_END_ALLOW_THREADS
    }
}

/* One attempt at starting an interactive sandbox. Sets *port_unavailable
 * when the sandbox died before its SSH server was ready, and *used_port to
 * the port it was given. Returns NULL with an exception set for every
 * other failure. */
static PyObject *
interactive_start (const char *public_key,
                   const char *workspace_arg,
                   PyObject   *port_obj,
                   const char *init_arg,
                   const char *keygen_arg,
                   int        *port_unavailable,
                   int        *used_port)
{
  int liveness_fd;
  static const char *const host_directories[] = {
    "/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc"
  };
  const char *public_key_line = NULL; /* public_key without trailing space */
  size_t public_key_len = 0;
  const char *init_path;
  const char *keygen_path;  char init_buffer[PATH_MAX + 64];
  char keygen_buffer[PATH_MAX + 64];

  const char *home;
  struct passwd *pw;
  bwrap_options *opts = NULL;
  char *error = NULL;
  char *workspace = NULL;
  char *key_parent = NULL;
  char *key_dir = NULL;
  char *host_key = NULL;
  char *host_public_key = NULL;
  char *ssh_dir = NULL;
  char *keys_dest = NULL;
  char *work_mount = NULL;
  char *port_argument = NULL;
  char *generated_public_key = NULL;
  char *client_keys_dir = NULL;
  char *client_key = NULL;
  char *connect_command = NULL;
  char *ssh_keygen = NULL;
  int host_key_fd = -1;
  int keys_fd = -1;
  int port = -1;
  pid_t pid = -1;
  int rc;
  size_t i;
  PyObject *result = NULL;
  SandboxObject *sandbox = NULL;

  *port_unavailable = 0;
  *used_port = -1;

  if (workspace_arg[0] == '\0')
    {
      PyErr_SetString (PyExc_ValueError, "workspace must not be empty");
      return NULL;
    }

  pw = getpwuid (getuid ());
  if (pw == NULL || pw->pw_dir == NULL || pw->pw_name == NULL)
    {
      PyErr_SetString (PyExc_OSError, "the calling user is unknown to the system");
      return NULL;
    }

  home = pw->pw_dir;

  if (port_obj != Py_None)
    {
      long value = PyLong_AsLong (port_obj);

      if (value == -1 && PyErr_Occurred ())
        return NULL;
      if (value <= 0 || value > 65535)
        {
          PyErr_SetString (PyExc_ValueError, "port must be between 1 and 65535");
          return NULL;
        }
      port = (int) value;
    }
  else
    {
      port = pick_free_port ();
      if (port < 0)
        return PyErr_SetFromErrno (PyExc_OSError);
    }

  *used_port = port;

  init_path = resolve_tool (init_arg, "bwrap-ssh-init", BWRAP_SSH_INIT_BUILD_PATH,
                            BWRAP_SSH_INIT_INSTALL_PATH,
                            init_buffer, sizeof (init_buffer));
  keygen_path = resolve_tool (keygen_arg, "dropbearkey", BWRAP_DROPBEARKEY_BUILD_PATH,
                             BWRAP_DROPBEARKEY_INSTALL_PATH,
                             keygen_buffer, sizeof (keygen_buffer));

  if (access (init_path, X_OK) != 0)
    {
      PyErr_Format (PyExc_OSError, "the sandbox init %s is not executable", init_path);
      return NULL;
    }

  if (access (keygen_path, X_OK) != 0)
    {
      PyErr_Format (PyExc_OSError, "dropbearkey %s is not executable", keygen_path);
      return NULL;
    }

  /* The workspace is the caller's directory; the module never creates one
   * of its own and never removes one. */
  {
    struct stat info;

    if (mkdir (workspace_arg, 0700) != 0 && errno != EEXIST)
      {
        PyErr_SetFromErrnoWithFilename (PyExc_OSError, workspace_arg);
        return NULL;
      }

    if (stat (workspace_arg, &info) != 0)
      {
        PyErr_SetFromErrnoWithFilename (PyExc_OSError, workspace_arg);
        return NULL;
      }

    if (!S_ISDIR (info.st_mode))
      {
        PyErr_Format (PyExc_OSError, "%s is not a directory", workspace_arg);
        return NULL;
      }

    workspace = strdup (workspace_arg);
    if (workspace == NULL)
      return PyErr_NoMemory ();
  }

  /* Without a public key of the caller, generate a throw-away pair inside
   * the workspace and authorize it. It keeps a test or a quick experiment
   * free of key juggling; it is not a security boundary, since the private
   * key sits in the workspace next to the sandbox. */
  if (public_key == NULL)
    {
      char template[PATH_MAX];
      ssh_keygen = find_in_path ("ssh-keygen");
      if (ssh_keygen == NULL)
        {
          PyErr_SetString (PyExc_OSError,
                           "no public_key was given and ssh-keygen is not installed");
          goto fail;
        }

      if ((size_t) snprintf (template, sizeof (template), "%s/.bwrap-client-key-XXXXXX",
                             workspace_arg) >= sizeof (template))
        {
          PyErr_SetString (PyExc_ValueError, "the workspace path is too long");
          goto fail;
        }

      {
        /* mkdtemp() returns the buffer it was given, which lives on this
         * stack frame; keep a copy of it. */
        char *made = mkdtemp (template);

        if (made == NULL)
          {
            PyErr_SetFromErrnoWithFilename (PyExc_OSError, template);
            goto fail;
          }

        client_keys_dir = strdup (made);
        if (client_keys_dir == NULL)
          {
            PyErr_NoMemory ();
          goto fail;
          }
      }

      client_key = xasprintf ("%s/client", client_keys_dir);

      {
        char *const keygen_argv[] = {
          ssh_keygen, "-q", "-t", "ed25519", "-N", "", "-f", client_key, NULL
        };

        Py_BEGIN_ALLOW_THREADS
        rc = run_program (ssh_keygen, keygen_argv);
        Py_END_ALLOW_THREADS

        if (rc != 0)
          {
            PyErr_Format (PyExc_OSError, "ssh-keygen could not create %s", client_key);
            goto fail;
          }
      }

      {
        cleanup_free char *public_key_path = xasprintf ("%s.pub", client_key);
        cleanup_free char *contents = NULL;
        size_t size = 0;
        int fd = open (public_key_path, O_RDONLY | O_CLOEXEC);

        if (fd < 0)
          {
            PyErr_SetFromErrnoWithFilename (PyExc_OSError, public_key_path);
            goto fail;
          }

        contents = load_file_data (fd, &size);
        close (fd);

        if (contents == NULL)
          {
            PyErr_SetFromErrnoWithFilename (PyExc_OSError, public_key_path);
            goto fail;
          }

        generated_public_key = strdup (contents);
        if (generated_public_key == NULL)
          {
            PyErr_NoMemory ();
            goto fail;
          }
      }

      public_key = generated_public_key;
    }

  {
    size_t len = strlen (public_key);

    while (len > 0 && (public_key[len - 1] == '\n' || public_key[len - 1] == '\r' ||
                       public_key[len - 1] == ' ' || public_key[len - 1] == '\t'))
      len--;

    if (len == 0)
      {
        PyErr_SetString (PyExc_ValueError, "public_key must not be empty");
        goto fail;
      }

    if (memchr (public_key, '\n', len) != NULL || memchr (public_key, '\r', len) != NULL)
      {
        PyErr_SetString (PyExc_ValueError,
                         "public_key must be a single authorized_keys line");
        goto fail;
      }

    public_key_line = public_key;
    public_key_len = len;
  }

  key_parent = choose_key_parent (workspace);
  if (key_parent == NULL)
    {
      if (!PyErr_Occurred ())
        PyErr_NoMemory ();
      goto fail;
    }

  key_dir = make_private_dir (key_parent, "bwrap-ssh-");
  if (key_dir == NULL)
    goto fail;

  host_key = join_path (key_dir, "hostkey");
  if (host_key == NULL)
    goto fail;

  {
    char *const keygen_argv[] = {
      (char *) keygen_path, "-t", "ed25519", "-f", host_key, NULL
    };

    Py_BEGIN_ALLOW_THREADS
    rc = run_program (keygen_path, keygen_argv);
    Py_END_ALLOW_THREADS

    if (rc != 0)
      {
        PyErr_Format (PyExc_OSError, "%s could not generate a host key", keygen_path);
        goto fail;
      }
  }

  {
    char *const pubkey_argv[] = {
      (char *) keygen_path, "-y", "-f", host_key, NULL
    };
    char *output = NULL;

    Py_BEGIN_ALLOW_THREADS
    rc = run_program_capture (keygen_path, pubkey_argv, &output);
    Py_END_ALLOW_THREADS

    if (rc != 0 || output == NULL)
      {
        free (output);
        PyErr_Format (PyExc_OSError, "%s could not print the public key of the host key",
                      keygen_path);
        goto fail;
      }

    host_public_key = extract_public_key_line (output);
    free (output);

    if (host_public_key == NULL)
      {
        if (!PyErr_Occurred ())
          PyErr_Format (PyExc_OSError, "%s printed no ssh-ed25519 public key", keygen_path);
        goto fail;
      }
  }

  host_key_fd = open (host_key, O_RDONLY | O_CLOEXEC);
  if (host_key_fd < 0)
    {
      PyErr_SetFromErrnoWithFilename (PyExc_OSError, host_key);
      goto fail;
    }

  /* The descriptor keeps the key; nothing of it stays on the host. */
  remove_key_dir (key_dir, host_key);
  free (host_key);
  host_key = NULL;
  free (key_dir);
  key_dir = NULL;
  free (key_parent);
  key_parent = NULL;

  /* authorized_keys exists only in memory. */
  keys_fd = memfd_create ("authorized_keys", MFD_CLOEXEC);
  if (keys_fd < 0)
    {
      PyErr_SetFromErrno (PyExc_OSError);
      goto fail;
    }

  {
    size_t len = public_key_len;
    char *line = malloc (len + 2);
    size_t written = 0;

    if (line == NULL)
      {
        PyErr_NoMemory ();
        goto fail;
      }

    memcpy (line, public_key_line, len);
    line[len] = '\n';
    line[len + 1] = '\0';

    while (written < len + 1)
      {
        ssize_t n = write (keys_fd, line + written, len + 1 - written);

        if (n < 0)
          {
            if (errno == EINTR)
              continue;
            free (line);
            PyErr_SetFromErrno (PyExc_OSError);
            goto fail;
          }

        written += (size_t) n;
      }

    free (line);

    if (lseek (keys_fd, 0, SEEK_SET) < 0)
      {
        PyErr_SetFromErrno (PyExc_OSError);
        goto fail;
      }
  }

  ssh_dir = join_path (home, ".ssh");
  work_mount = join_path (home, "work");
  if (ssh_dir == NULL || work_mount == NULL)
    goto fail;

  keys_dest = join_path (ssh_dir, "authorized_keys");
  if (keys_dest == NULL)
    goto fail;

  {
    size_t len = sizeof ("127.0.0.1:") + 16;

    port_argument = malloc (len);
    if (port_argument == NULL)
      {
        PyErr_NoMemory ();
        goto fail;
      }
    snprintf (port_argument, len, "127.0.0.1:%d", port);
  }

  opts = bwrap_options_new ();
  if (opts == NULL)
    {
      PyErr_NoMemory ();
      goto fail;
    }

  INTERACTIVE_STEP (bwrap_options_unshare (opts, BWRAP_UNSHARE_PID, &error));
  INTERACTIVE_STEP (bwrap_options_as_pid_1 (opts, &error));
  /* Without this the sandbox init would outlive its supervisor and keep
   * the port bound. */
  INTERACTIVE_STEP (bwrap_options_die_with_parent (opts, &error));
  for (i = 0; i < sizeof (host_directories) / sizeof (host_directories[0]); i++)
    INTERACTIVE_STEP (bwrap_options_ro_bind (opts, host_directories[i],
                                             host_directories[i], 1, &error));
  INTERACTIVE_STEP (bwrap_options_tmpfs (opts, "/tmp", &error));
  INTERACTIVE_STEP (bwrap_options_proc (opts, "/proc", &error));
  INTERACTIVE_STEP (bwrap_options_dev (opts, "/dev", &error));
  INTERACTIVE_STEP (bwrap_options_tmpfs (opts, home, &error));
  INTERACTIVE_STEP (bwrap_options_dir (opts, ssh_dir, &error));
  INTERACTIVE_STEP (bwrap_options_ro_bind_data (opts, keys_fd, keys_dest, &error));
  INTERACTIVE_STEP (bwrap_options_bind (opts, workspace, work_mount, 0, &error));
  INTERACTIVE_STEP (bwrap_options_tmpfs (opts, "/run", &error));
  INTERACTIVE_STEP (bwrap_options_dir (opts, "/run/bwrap-ssh", &error));
  INTERACTIVE_STEP (bwrap_options_ro_bind_data (opts, host_key_fd,
                                                "/run/bwrap-ssh/hostkey", &error));
  INTERACTIVE_STEP (bwrap_options_ro_bind (opts, init_path, "/run/bwrap-ssh/init", 0, &error));

  {
    /* -E sends the log of the server to stderr, which is the stderr of the
     * caller: every connection attempt - including the readiness probes of
     * this module - would show up there. Keep it quiet unless the caller
     * asks for the log with BWRAP_SSH_LOG. */
    const char *quiet_command[] = {
      "/run/bwrap-ssh/init", "-F", "-s",
      "-p", port_argument,
      "-r", "/run/bwrap-ssh/hostkey"
    };
    const char *verbose_command[] = {
      "/run/bwrap-ssh/init", "-F", "-E", "-s",
      "-p", port_argument,
      "-r", "/run/bwrap-ssh/hostkey"
    };
    int verbose = getenv ("BWRAP_SSH_LOG") != NULL;

    INTERACTIVE_STEP (bwrap_options_set_command (opts, verbose ? 8 : 7,
                                                 verbose ? verbose_command
                                                         : quiet_command,
                                                 &error));
  }

  liveness_fd = module_liveness_fd ();
  if (liveness_fd < 0)
    {
      PyErr_SetFromErrno (PyExc_OSError);
      goto fail;
    }

  Py_BEGIN_ALLOW_THREADS
  forking_supervisor = 1;
  rc = bwrap_spawn_with_liveness (opts, liveness_fd, &pid, &error);
  forking_supervisor = 0;
  Py_END_ALLOW_THREADS

  if (rc != 0)
    goto fail;

  if (sandbox_startup_state (pid, port) == STARTUP_DIED)
    {
      /* Already reaped by the probe above; the caller reports it. */
      pid = -1;
      *port_unavailable = 1;
      goto fail;
    }

  sandbox = (SandboxObject *) SandboxType.tp_alloc (&SandboxType, 0);
  if (sandbox == NULL)
    goto fail;

  sandbox->pid = pid;
  sandbox->owner_pid = getpid ();
  sandbox->reaped = 0;
  sandbox->status = -1;
  sandbox->pidfd = sandbox_open_pidfd (pid);
  sandbox->lock = PyThread_allocate_lock ();
  pid = -1; /* the Sandbox object owns the supervisor from here on */

  if (sandbox->lock == NULL)
    {
      /* The Sandbox object owns the supervisor now: dropping the reference
       * takes the sandbox down and reaps it. */
      PyErr_NoMemory ();
      Py_DECREF (sandbox);
      goto fail;
    }
  sandbox->port = port;
  {
    PyObject *options_obj = Options_from_pointer (opts);

    opts = NULL; /* the Options object owns it from here on */
    if (options_obj == NULL)
      {
        sandbox->options = NULL;
        Py_DECREF (sandbox); /* takes the sandbox down with it */
        goto fail;
      }
    sandbox->options = options_obj;
  }

  if (client_key != NULL)
    {
      /* A known_hosts file with the host key of this sandbox, so that the
       * command below can pin it. */
      cleanup_free char *known_hosts = xasprintf ("%s/known_hosts", client_keys_dir);
      FILE *hosts = fopen (known_hosts, "w");

      if (hosts == NULL)
        {
          /* A command that pins a file we could not write can never
           * connect; say so instead of handing it back. */
          PyErr_SetFromErrnoWithFilename (PyExc_OSError, known_hosts);
          goto fail;
        }

      fprintf (hosts, "[127.0.0.1]:%d %s\n", port, host_public_key);
      if (fclose (hosts) != 0)
        {
          PyErr_SetFromErrnoWithFilename (PyExc_OSError, known_hosts);
          goto fail;
        }

      connect_command = xasprintf ("ssh -i %s -o StrictHostKeyChecking=yes"
                                   " -o UserKnownHostsFile=%s -p %d %s@127.0.0.1",
                                   client_key, known_hosts, port, pw->pw_name);
    }

  sandbox->host_public_key = host_public_key;
  sandbox->workspace = workspace;
  sandbox->client_key = client_key;
  sandbox->connect_command = connect_command;
  host_public_key = NULL;
  workspace = NULL;
  client_key = NULL;
  connect_command = NULL;

  result = (PyObject *) sandbox;

  /* The sandboxed processes have their own copy of the descriptors. */
  close (keys_fd);
  keys_fd = -1;
  close (host_key_fd);
  host_key_fd = -1;
  free (port_argument);
  free (ssh_dir);
  free (keys_dest);
  free (work_mount);
  free (ssh_keygen);
  free (generated_public_key);
  free (client_keys_dir);
  return result;

fail:
  if (pid > 0)
    {
      /* The sandbox was started but could not be handed back: take it down
       * and reap it, so that no supervisor is left behind. */
      kill (pid, SIGKILL);
      while (waitpid (pid, NULL, 0) == -1 && errno == EINTR)
        ;
    }
  if (keys_fd >= 0)
    close (keys_fd);
  if (host_key_fd >= 0)
    close (host_key_fd);
  if (opts != NULL)
    bwrap_options_free (opts);
  remove_key_dir (key_dir, host_key);
  free (port_argument);
  free (ssh_dir);
  free (keys_dest);
  free (work_mount);
  free (host_key);
  free (key_dir);
  free (key_parent);
  free (host_public_key);
  free (workspace);
  remove_client_key_dir (client_keys_dir, client_key);
  free (ssh_keygen);
  free (generated_public_key);
  free (client_keys_dir);
  free (client_key);
  free (connect_command);

  if (error != NULL)
    return raise_lib_error (error, "the interactive sandbox could not be built");

  return NULL;
}

#undef INTERACTIVE_STEP

#endif /* BWRAP_HAVE_SSH */

static PyObject *
module_version (PyObject *Py_UNUSED (self),
                PyObject *Py_UNUSED (ignored))
{
  return PyUnicode_FromString (bwrap_version_string ());
}

static PyObject *
module_usage (PyObject *Py_UNUSED (self),
              PyObject *args)
{
  const char *program_name = "bwrap";

  if (!PyArg_ParseTuple (args, "|s", &program_name))
    return NULL;

  bwrap_print_usage (stdout, program_name);
  fflush (stdout);

  Py_RETURN_NONE;
}


#ifdef BWRAP_HAVE_DOCKER

#define MAX_DOCKER_LAYERS 128

/* bwrap.docker_image(image, command, workspace=None, writable=None)
 *
 * A sandbox whose root file system is the layers of a locally pulled Docker
 * image, used exactly as containerd stores them. The image must be present
 * locally; nothing is fetched, converted or copied. */
static PyObject *
module_docker_image (PyObject *Py_UNUSED (self),
                     PyObject *args,
                     PyObject *kwargs)
{
  static char *keywords[] = { "image", "command", "workspace", "writable", NULL };
  const char *image = NULL;
  PyObject *command = NULL;
  const char *workspace_arg = NULL;
  const char *writable_arg = NULL;
  int layer_fds[MAX_DOCKER_LAYERS];
  size_t n_layers = 0;
  size_t i;
  int rc;
  char *error = NULL;
  bwrap_options *opts = NULL;
  PyObject *options_obj = NULL;
  PyObject *result = NULL;
  int layers_owned = 0;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "sO|zz", keywords,
                                    &image, &command, &workspace_arg,
                                    &writable_arg))
    return NULL;

  /* Both calls fork, exec and wait for docker; none of them touches a
   * Python object, so the interpreter must not be frozen meanwhile. */
  Py_BEGIN_ALLOW_THREADS
  rc = bwrap_docker_resolve_layers (image, layer_fds, MAX_DOCKER_LAYERS,
                                    &n_layers, &error);
  Py_END_ALLOW_THREADS

  if (rc != 0)
    return raise_lib_error (error, "the image could not be resolved");

  opts = bwrap_options_new ();
  if (opts == NULL)
    {
      for (i = 0; i < n_layers; i++)
        close (layer_fds[i]);
      return PyErr_NoMemory ();
    }

  /* Checked before anything is created: a rejected argument must not leave
   * a directory behind. */
  if (writable_arg != NULL && writable_arg[0] != '/')
    {
      PyErr_Format (PyExc_ValueError,
                    "the writable directory must be an absolute path: %s", writable_arg);
      goto fail;
    }

  if (writable_arg != NULL && mkdir_with_parents (writable_arg, 0755, TRUE) != 0)
    {
      PyErr_Format (PyExc_OSError, "the writable directory %s could not be created: %s",
                    writable_arg, strerror (errno));
      goto fail;
    }

  /* A successful call hands the layer descriptors to the options object,
   * which closes whatever the engine did not attach. A rejected call leaves
   * them with us. */
  if (bwrap_options_set_rootfs_layers (opts, layer_fds, n_layers, writable_arg,
                                       &error) != 0)
    {
      raise_lib_error (error, "the layers could not be used");
      goto fail;
    }

  layers_owned = 1;

  /* The environment of the image, and nothing of the caller's: an image
   * root file system has its own PATH, and a variable of the caller has no
   * business being visible to the code of an image. */
  Py_BEGIN_ALLOW_THREADS
  rc = bwrap_docker_apply_image_env (image, opts, &error);
  Py_END_ALLOW_THREADS

  if (rc != 0)
    {
      raise_lib_error (error, "the environment of the image could not be applied");
      goto fail;
    }

  /* What an image root file system lacks and a program needs. */
  if (bwrap_options_proc (opts, "/proc", &error) != 0 ||
      bwrap_options_dev (opts, "/dev", &error) != 0 ||
      bwrap_options_tmpfs (opts, "/tmp", &error) != 0 ||
      bwrap_options_unshare (opts, BWRAP_UNSHARE_PID, &error) != 0 ||
      bwrap_options_die_with_parent (opts, &error) != 0)
    {
      raise_lib_error (error, "the sandbox could not be built");
      goto fail;
    }

  if (workspace_arg != NULL)
    {
      struct stat info;

      if (stat (workspace_arg, &info) != 0 || !S_ISDIR (info.st_mode))
        {
          PyErr_Format (PyExc_OSError, "%s is not a directory", workspace_arg);
          goto fail;
        }

      if (bwrap_options_dir (opts, "/workspace", &error) != 0 ||
          bwrap_options_bind (opts, workspace_arg, "/workspace", 0, &error) != 0)
        {
          raise_lib_error (error, "the workspace could not be shared");
          goto fail;
        }
    }

  options_obj = Options_from_pointer (opts);
  opts = NULL; /* owned by the Options object from here on */
  if (options_obj == NULL)
    return NULL;

  result = spawn_with_command (command, options_obj);
  Py_DECREF (options_obj);
  return result;

fail:
  if (opts != NULL)
    bwrap_options_free (opts);

  if (!layers_owned)
    for (i = 0; i < n_layers; i++)
      if (layer_fds[i] >= 0)
        close (layer_fds[i]);

  return NULL;
}

#endif /* BWRAP_HAVE_DOCKER */

static PyMethodDef module_methods[] = {
#ifdef BWRAP_HAVE_DOCKER
  { "docker_image", (PyCFunction) (void (*) (void)) module_docker_image,
    METH_VARARGS | METH_KEYWORDS,
    "docker_image(image, command, workspace=None, writable=None)\n--\n\n"
    "Start a background sandbox whose root file system is the layers of a locally\n"
    "pulled Docker image, used exactly as they are stored, and return a Sandbox\n"
    "immediately. command is the argument vector to run inside it; workspace is a\n"
    "host directory shared at /workspace; writable is a host directory that keeps\n"
    "the changes the sandbox makes (by default they live on a tmpfs and are gone\n"
    "with the sandbox). The image must be present locally: nothing is fetched." },
#endif
  { "spawn", (PyCFunction) (void (*) (void)) module_spawn, METH_VARARGS | METH_KEYWORDS,
    "spawn(command, options=None)\n--\n\nStart a sandbox running command in the background and\n"
    "return a Sandbox immediately, without waiting for it. The sandbox is taken down\n"
    "when the returned Sandbox object is garbage collected, so keep a reference to\n"
    "it for as long as the sandbox should run." },
  { "parse_config", module_parse_config, METH_O,
    "parse_config(mapping, /)\n--\n\nReturn independent ordered options and the command, if supplied.\n"
    "Validate syntax without applying options or accessing sandbox resources.\n"
    "See docs/configuration.md for the configuration reference." },
  { "spawn_config", module_spawn_config, METH_O,
    "spawn_config(mapping, /)\n--\n\nStart a sandbox from a decoded bwrap configuration.\n"
    "Return a Sandbox without waiting for the command to exit.\n"
    "See docs/configuration.md for the configuration reference." },
  { "run_script", (PyCFunction) (void (*) (void)) module_run_script, METH_VARARGS | METH_KEYWORDS,
    "run_script(script, options=None)\n--\n\nStart a background sandbox that runs the script\n"
    "text through /bin/sh -c and return a Sandbox immediately. The sandbox is taken\n"
    "down when the returned Sandbox object is garbage collected." },
#ifdef BWRAP_HAVE_SSH
  { "interactive", (PyCFunction) (void (*) (void)) module_interactive, METH_VARARGS | METH_KEYWORDS,
    "interactive(public_key, workspace, port=None, init_path=None, keygen_path=None)\n--\n\n"
    "Start a background sandbox whose init process is an SSH server, reachable on\n"
    "127.0.0.1:port, and return a Sandbox immediately. public_key is the authorized_keys\n"
    "line of the caller; the login user is the calling user. workspace is a host directory\n"
    "the sandbox may write to; it is created when missing and never removed by the module.\n"
    "Nothing else is left on the host: the host key and authorized_keys exist only as\n"
    "descriptors. The Sandbox has .port, .host_public_key, .workspace and\n"
    ".wait_ready(timeout=30.0), and it is taken down when the Sandbox object is\n"
    "garbage collected." },
#endif
  { "version", (PyCFunction) module_version, METH_NOARGS,
    "version()\n--\n\nThe version of bubblewrap this module was built against." },
  { "_set_helper_dir", module_set_helper_dir, METH_VARARGS,
    "_set_helper_dir(path)\n--\n\nTell the module where the package keeps the programs it\n"
    "ships: bwrap-ssh-init, dropbearkey and bwrap-docker-broker." },
  { "usage", (PyCFunction) module_usage, METH_VARARGS,
    "usage(program_name='bwrap')\n--\n\nPrint the command line usage to stdout." },
  { NULL, NULL, 0, NULL }
};

static struct PyModuleDef bwrap_module = {
  PyModuleDef_HEAD_INIT,
  "bwrap._bwrap",
  "Python bindings for libbwrap: background sandboxes built from an Options object.",
  -1,
  module_methods,
  NULL,
  NULL,
  NULL,
  NULL
};

PyMODINIT_FUNC
PyInit__bwrap (void)
{
  PyObject *module;

  if (PyType_Ready (&OptionsType) < 0)
    return NULL;

  if (PyType_Ready (&SandboxType) < 0)
    return NULL;

  module = PyModule_Create (&bwrap_module);
  if (module == NULL)
    return NULL;

  if (module_liveness_fd () < 0)
    {
      PyErr_SetFromErrno (PyExc_OSError);
      Py_DECREF (module);
      return NULL;
    }

  pthread_atfork (NULL, NULL, after_fork_child);

  Py_INCREF (&OptionsType);
  if (PyModule_AddObject (module, "Options", (PyObject *) &OptionsType) < 0)
    {
      Py_DECREF (&OptionsType);
      Py_DECREF (module);
      return NULL;
    }

  Py_INCREF (&SandboxType);
  if (PyModule_AddObject (module, "Sandbox", (PyObject *) &SandboxType) < 0)
    {
      Py_DECREF (&SandboxType);
      Py_DECREF (module);
      return NULL;
    }

  PyModule_AddIntConstant (module, "UNSHARE_USER", BWRAP_UNSHARE_USER);
  PyModule_AddIntConstant (module, "UNSHARE_USER_TRY", BWRAP_UNSHARE_USER_TRY);
  PyModule_AddIntConstant (module, "UNSHARE_PID", BWRAP_UNSHARE_PID);
  PyModule_AddIntConstant (module, "UNSHARE_IPC", BWRAP_UNSHARE_IPC);
  PyModule_AddIntConstant (module, "UNSHARE_NET", BWRAP_UNSHARE_NET);
  PyModule_AddIntConstant (module, "UNSHARE_UTS", BWRAP_UNSHARE_UTS);
  PyModule_AddIntConstant (module, "UNSHARE_CGROUP", BWRAP_UNSHARE_CGROUP);
  PyModule_AddIntConstant (module, "UNSHARE_CGROUP_TRY", BWRAP_UNSHARE_CGROUP_TRY);
  PyModule_AddIntConstant (module, "UNSHARE_ALL", BWRAP_UNSHARE_ALL);
  PyModule_AddIntConstant (module, "SHARE_NET", BWRAP_SHARE_NET);

  return module;
}
