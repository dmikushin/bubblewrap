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
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

#include "bwrap.h"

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
  /* Interactive sandboxes only; port is -1 otherwise. */
  int      port;
  char    *host_public_key; /* owned */
  char    *workspace;       /* owned */
} SandboxObject;

static PyTypeObject SandboxType;

static int
sandbox_try_reap (SandboxObject *self,
                  int           *raw_status)
{
  pid_t rc;
  int status = 0;

  if (self->reaped)
    return 1;

  Py_BEGIN_ALLOW_THREADS
  rc = waitpid (self->pid, &status, WNOHANG);
  Py_END_ALLOW_THREADS

  if (rc == 0)
    return 0;

  if (rc < 0)
    {
      PyErr_SetFromErrno (PyExc_OSError);
      return -1;
    }

  self->reaped = 1;
  self->status = decode_status (status);
  if (raw_status != NULL)
    *raw_status = status;
  return 1;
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
  int pidfd;
  int status = 0;
  int rc;

  pidfd = (int) syscall (SYS_pidfd_open, self->pid, 0);
  if (pidfd >= 0)
    {
      struct pollfd pfd;
      int timeout_ms;

      pfd.fd = pidfd;
      pfd.events = POLLIN;
      pfd.revents = 0;

      if (timeout >= (double) INT_MAX / 1000.0)
        timeout_ms = -1;
      else
        timeout_ms = (int) (timeout * 1000.0);

      Py_BEGIN_ALLOW_THREADS
      rc = poll (&pfd, 1, timeout_ms);
      Py_END_ALLOW_THREADS

      close (pidfd);

      if (rc == 0)
        return 0;

      if (rc < 0)
        {
          PyErr_SetFromErrno (PyExc_OSError);
          return -1;
        }

      Py_BEGIN_ALLOW_THREADS
      rc = bwrap_wait (self->pid, &status);
      Py_END_ALLOW_THREADS

      if (rc != 0)
        {
          PyErr_SetString (PyExc_OSError, "the sandbox could not be waited for");
          return -1;
        }

      self->reaped = 1;
      self->status = status;
      return 1;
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
  static char *keywords[] = { "timeout", NULL };
  PyObject *timeout_obj = Py_None;
  int status = 0;
  int rc;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "|O", keywords, &timeout_obj))
    return NULL;

  if (self->reaped)
    return PyLong_FromLong (self->status);

  if (timeout_obj == Py_None)
    {
      Py_BEGIN_ALLOW_THREADS
      rc = bwrap_wait (self->pid, &status);
      Py_END_ALLOW_THREADS

      if (rc != 0)
        {
          PyErr_SetString (PyExc_OSError, "the sandbox could not be waited for");
          return NULL;
        }

      self->reaped = 1;
      self->status = status;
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
 * its own pid namespace and PR_SET_PDEATHSIG (--die-with-parent), so when
 * the supervisor dies the kernel kills the sandbox init and then every
 * process of the namespace with it - including processes that have
 * daemonized themselves and would no longer be visible to a scan of
 * /proc. */
static PyObject *
Sandbox_terminate (SandboxObject *self,
                   PyObject      *Py_UNUSED (ignored))
{
  if (!self->reaped)
    kill (self->pid, SIGTERM);

  Py_RETURN_NONE;
}

static PyObject *
Sandbox_kill (SandboxObject *self,
              PyObject      *Py_UNUSED (ignored))
{
  if (!self->reaped)
    kill (self->pid, SIGKILL);

  Py_RETURN_NONE;
}

#ifdef BWRAP_HAVE_SSH

/* ------------------------------------------------------------------ */
/* interactive sandboxes: an SSH server as the init process            */
/* ------------------------------------------------------------------ */

/* One connection attempt to 127.0.0.1:port, giving up after attempt_ms.
 * Returns 1 when the server accepted the connection, 0 when nothing is
 * listening yet, -1 on an unexpected error. */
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
    {
      close (fd);
      return 1;
    }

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

  close (fd);

  if (error == 0)
    return 1;

  return error == ECONNREFUSED ? 0 : -1;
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
      if (attempt > 0)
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
#endif
  { NULL, NULL, NULL, NULL, NULL }
};

static void
Sandbox_dealloc (SandboxObject *self)
{
  /* An un-reaped sandbox is left to the caller: waiting here would block
   * the interpreter in a destructor. */
  Py_XDECREF (self->options);
  self->options = NULL;

  free (self->host_public_key);
  self->host_public_key = NULL;
  free (self->workspace);
  self->workspace = NULL;

  Py_TYPE (self)->tp_free ((PyObject *) self);
}

static PyTypeObject SandboxType = {
  PyVarObject_HEAD_INIT (NULL, 0)
  .tp_name = "bwrap.Sandbox",
  .tp_doc = "Sandbox(pid, options)\n--\n\nA sandbox running in the background. Created by bwrap.spawn()\n"
            "and bwrap.run_script(); it never waits on its own.",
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

static PyObject *
spawn_with_command (PyObject *command,
                    PyObject *options)
{
  PyObject *options_obj;
  OptionsObject *opts;
  PyObject *keep = NULL;
  const char **argv = NULL;
  int argc = 0;
  char *error = NULL;
  pid_t pid = -1;
  SandboxObject *sandbox;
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

  opts = (OptionsObject *) options_obj;

  if (sequence_to_argv (command, &argv, &argc, &keep) != 0)
    {
      Py_DECREF (options_obj);
      return NULL;
    }

  rc = bwrap_options_set_command (opts->opts, argc, argv, &error);

  PyMem_Free (argv);
  Py_DECREF (keep);

  if (rc != 0)
    {
      PyObject *exception = raise_lib_error (error, "the command could not be set");

      Py_DECREF (options_obj);
      return exception;
    }

  Py_BEGIN_ALLOW_THREADS
  rc = bwrap_spawn (opts->opts, &pid, &error);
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
      Py_DECREF (options_obj);
      return NULL;
    }

  sandbox->pid = pid;
  sandbox->reaped = 0;
  sandbox->status = -1;
  sandbox->port = -1; /* not an interactive sandbox */
  sandbox->options = options_obj; /* steals the reference */

  return (PyObject *) sandbox;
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

  if (pipe (pipe_fds) != 0)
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

static const char *
resolve_tool (const char *parameter,
              const char *build_path,
              const char *install_path)
{
  if (parameter != NULL && parameter[0] != '\0')
    return parameter;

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

/* Where the host key is generated: the per-user runtime directory, which is
 * normally a tmpfs, so that the key never touches a persistent file system
 * even for the moment before it is read into a descriptor. */
static char *
choose_key_parent (const char *workspace)
{
  const char *runtime_dir = getenv ("XDG_RUNTIME_DIR");
  struct stat info;
  char path[64];

  if (runtime_dir != NULL && runtime_dir[0] == '/' &&
      stat (runtime_dir, &info) == 0 && S_ISDIR (info.st_mode))
    return strdup (runtime_dir);

  snprintf (path, sizeof (path), "/run/user/%u", (unsigned) getuid ());
  if (stat (path, &info) == 0 && S_ISDIR (info.st_mode))
    return strdup (path);

  return parent_dir (workspace);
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
static PyObject *
module_interactive (PyObject *Py_UNUSED (self),
                    PyObject *args,
                    PyObject *kwargs)
{
  static char *keywords[] = {
    "public_key", "workspace", "port", "init_path", "keygen_path", NULL
  };
  static const char *const host_directories[] = {
    "/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc"
  };
  const char *public_key = NULL;
  const char *workspace_arg = NULL;
  PyObject *port_obj = Py_None;
  const char *init_arg = NULL;
  const char *keygen_arg = NULL;
  const char *init_path;
  const char *keygen_path;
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
  int host_key_fd = -1;
  int keys_fd = -1;
  int port = -1;
  pid_t pid = -1;
  int rc;
  size_t i;
  PyObject *result = NULL;
  SandboxObject *sandbox = NULL;

  if (!PyArg_ParseTupleAndKeywords (args, kwargs, "ss|Ozz", keywords,
                                    &public_key, &workspace_arg, &port_obj,
                                    &init_arg, &keygen_arg))
    return NULL;

  if (public_key[0] == '\0')
    {
      PyErr_SetString (PyExc_ValueError, "public_key must not be empty");
      return NULL;
    }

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

  init_path = resolve_tool (init_arg, BWRAP_SSH_INIT_BUILD_PATH, BWRAP_SSH_INIT_INSTALL_PATH);
  keygen_path = resolve_tool (keygen_arg, BWRAP_DROPBEARKEY_BUILD_PATH,
                             BWRAP_DROPBEARKEY_INSTALL_PATH);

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
    size_t len = strlen (public_key);
    char *line = malloc (len + 2);
    size_t written = 0;

    if (line == NULL)
      {
        PyErr_NoMemory ();
        goto fail;
      }

    memcpy (line, public_key, len);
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
    const char *command[] = {
      "/run/bwrap-ssh/init", "-F", "-E", "-s",
      "-p", port_argument,
      "-r", "/run/bwrap-ssh/hostkey"
    };

    INTERACTIVE_STEP (bwrap_options_set_command (opts, 8, command, &error));
  }

  Py_BEGIN_ALLOW_THREADS
  rc = bwrap_spawn (opts, &pid, &error);
  Py_END_ALLOW_THREADS

  if (rc != 0)
    goto fail;

  sandbox = (SandboxObject *) SandboxType.tp_alloc (&SandboxType, 0);
  if (sandbox == NULL)
    goto fail;

  sandbox->pid = pid;
  sandbox->reaped = 0;
  sandbox->status = -1;
  sandbox->port = port;
  {
    PyObject *options_obj = Options_from_pointer (opts);

    opts = NULL; /* the Options object owns it from here on */
    if (options_obj == NULL)
      {
        Py_DECREF (sandbox);
        goto fail;
      }
    sandbox->options = options_obj;
  }

  sandbox->host_public_key = host_public_key;
  sandbox->workspace = workspace;
  host_public_key = NULL;
  workspace = NULL;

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
  return result;

fail:
  if (pid > 0 && result == NULL)
    kill (pid, SIGKILL); /* the sandbox was started but could not be handed back */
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

static PyMethodDef module_methods[] = {
  { "spawn", (PyCFunction) (void (*) (void)) module_spawn, METH_VARARGS | METH_KEYWORDS,
    "spawn(command, options=None)\n--\n\nStart a sandbox running command in the background and\n"
    "return a Sandbox immediately, without waiting for it." },
  { "run_script", (PyCFunction) (void (*) (void)) module_run_script, METH_VARARGS | METH_KEYWORDS,
    "run_script(script, options=None)\n--\n\nStart a background sandbox that runs the script\n"
    "text through /bin/sh -c and return a Sandbox immediately." },
#ifdef BWRAP_HAVE_SSH
  { "interactive", (PyCFunction) (void (*) (void)) module_interactive, METH_VARARGS | METH_KEYWORDS,
    "interactive(public_key, workspace, port=None, init_path=None, keygen_path=None)\n--\n\n"
    "Start a background sandbox whose init process is an SSH server, reachable on\n"
    "127.0.0.1:port, and return a Sandbox immediately. public_key is the authorized_keys\n"
    "line of the caller; the login user is the calling user. workspace is a host directory\n"
    "the sandbox may write to; it is created when missing and never removed by the module.\n"
    "Nothing else is left on the host: the host key and authorized_keys exist only as\n"
    "descriptors. The Sandbox has .port, .host_public_key, .workspace and\n"
    ".wait_ready(timeout=30.0)." },
#endif
  { "version", (PyCFunction) module_version, METH_NOARGS,
    "version()\n--\n\nThe version of bubblewrap this module was built against." },
  { "usage", (PyCFunction) module_usage, METH_VARARGS,
    "usage(program_name='bwrap')\n--\n\nPrint the command line usage to stdout." },
  { NULL, NULL, 0, NULL }
};

static struct PyModuleDef bwrap_module = {
  PyModuleDef_HEAD_INIT,
  "bwrap",
  "Python bindings for libbwrap: background sandboxes built from an Options object.",
  -1,
  module_methods,
  NULL,
  NULL,
  NULL,
  NULL
};

PyMODINIT_FUNC
PyInit_bwrap (void)
{
  PyObject *module;

  if (PyType_Ready (&OptionsType) < 0)
    return NULL;

  if (PyType_Ready (&SandboxType) < 0)
    return NULL;

  module = PyModule_Create (&bwrap_module);
  if (module == NULL)
    return NULL;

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
