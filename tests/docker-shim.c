/* Preloaded into bwrap to make its side of the broker conversation fail the
 * ways the tests need, selected by BWRAP_TEST_SHIM:
 *
 *   no-userns   unshare(CLONE_NEWUSER) fails with EPERM, as on a host that
 *               forbids unprivileged user namespaces
 *   silent      the namespace is never sent, as by a bwrap older than the
 *               broker; the broker must give up on its own
 *   unmapped    the namespace's uid map is never written, so the broker
 *               gets a namespace that maps no uid */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static int
shim_is (const char *mode)
{
  const char *value = getenv ("BWRAP_TEST_SHIM");

  return value != NULL && strcmp (value, mode) == 0;
}

int
unshare (int flags)
{
  static int (*real) (int);

  if ((flags & CLONE_NEWUSER) && shim_is ("no-userns"))
    {
      errno = EPERM;
      return -1;
    }
  if (real == NULL)
    real = (int (*) (int)) dlsym (RTLD_NEXT, "unshare");
  return real (flags);
}

ssize_t
sendmsg (int                  sock,
         const struct msghdr *message,
         int                  flags)
{
  static ssize_t (*real) (int, const struct msghdr *, int);

  if (shim_is ("silent") && message->msg_iovlen > 0 &&
      message->msg_iov[0].iov_len >= 6 &&
      memcmp (message->msg_iov[0].iov_base, "userns", 6) == 0)
    return (ssize_t) message->msg_iov[0].iov_len;
  if (real == NULL)
    real = (ssize_t (*) (int, const struct msghdr *, int)) dlsym (RTLD_NEXT, "sendmsg");
  return real (sock, message, flags);
}

int
open (const char *path,
      int         flags,
      ...)
{
  static int (*real) (const char *, int, ...);
  size_t length = strlen (path);
  mode_t mode = 0;

  if (flags & O_CREAT)
    {
      va_list args;

      va_start (args, flags);
      mode = va_arg (args, mode_t);
      va_end (args);
    }
  if (real == NULL)
    real = (int (*) (const char *, int, ...)) dlsym (RTLD_NEXT, "open");
  if (shim_is ("unmapped") && length > 8 && strcmp (path + length - 8, "/uid_map") == 0)
    return real ("/dev/null", O_WRONLY | O_CLOEXEC);
  return real (path, flags, mode);
}
