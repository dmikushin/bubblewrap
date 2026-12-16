/* The conversation between bwrap and bwrap-docker-broker over the broker
 * socket, shared by both so that they frame it the same way.
 *
 * Every message is one line of text ending in '\n', with descriptors
 * attached to its first byte:
 *
 *   bwrap  -> broker   "userns\n" + the user namespace to idmap the layers
 *                      with, or "error <reason>\n" when there is none
 *   broker -> bwrap    "locked <n>\n" + n layer mounts, top-most first, each
 *                      idmapped and locked read-only (MNT_LOCK_READONLY)
 *
 * A stream socket may deliver a line in pieces, so a line is read until its
 * newline, within a deadline: neither side ever waits for the other without
 * one, and a side that gives up closes the connection, which the other side
 * sees at once. */

#pragma once

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* The most layers an image root may have, on both sides. Docker itself
 * stops at 127. */
#define BWRAP_DOCKER_MAX_LAYERS 128

/* How long the broker waits for bwrap's namespace. bwrap sends it as soon as
 * the broker has connected, so this only bounds a caller that never will. */
#define BWRAP_DOCKER_PEER_TIMEOUT_MS 30000

static inline long
bwrap_docker_now_ms (void)
{
  struct timespec now;

  clock_gettime (CLOCK_MONOTONIC, &now);
  return (long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Sends one line, with n_fds descriptors attached to its first byte.
 * Returns 0, or -1 with errno set. */
static inline int
bwrap_docker_send_line (int         sock,
                        const char *line,
                        const int  *fds,
                        size_t      n_fds)
{
  union
  {
    char buf[CMSG_SPACE (sizeof (int) * BWRAP_DOCKER_MAX_LAYERS)];
    struct cmsghdr align;
  } control;
  size_t length = strlen (line);
  size_t done = 0;

  if (n_fds > BWRAP_DOCKER_MAX_LAYERS || length == 0)
    {
      errno = EINVAL;
      return -1;
    }

  while (done < length)
    {
      struct msghdr message;
      struct iovec iov;
      ssize_t n;

      memset (&message, 0, sizeof (message));
      iov.iov_base = (char *) line + done;
      iov.iov_len = length - done;
      message.msg_iov = &iov;
      message.msg_iovlen = 1;

      if (done == 0 && n_fds > 0)
        {
          struct cmsghdr *cmsg;

          memset (&control, 0, sizeof (control));
          message.msg_control = control.buf;
          message.msg_controllen = CMSG_SPACE (sizeof (int) * n_fds);
          cmsg = CMSG_FIRSTHDR (&message);
          cmsg->cmsg_level = SOL_SOCKET;
          cmsg->cmsg_type = SCM_RIGHTS;
          cmsg->cmsg_len = CMSG_LEN (sizeof (int) * n_fds);
          memcpy (CMSG_DATA (cmsg), fds, sizeof (int) * n_fds);
        }

      n = sendmsg (sock, &message, MSG_NOSIGNAL);
      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      done += (size_t) n;
    }

  return 0;
}

/* Reads one line into buf (without its newline, NUL-terminated) and every
 * descriptor that came with it, at most max_fds, within timeout_ms.
 *
 * Returns 0; or -1 with errno set and no descriptor left open: ETIMEDOUT
 * when the line did not arrive in time, ECONNRESET when the peer closed
 * before ending it (ENODATA if it sent nothing at all), EMSGSIZE for a line
 * longer than buf, E2BIG for more descriptors than max_fds. */
static inline int
bwrap_docker_recv_line (int     sock,
                        char   *buf,
                        size_t  size,
                        int    *fds,
                        size_t  max_fds,
                        size_t *n_fds,
                        int     timeout_ms)
{
  union
  {
    char buf[CMSG_SPACE (sizeof (int) * BWRAP_DOCKER_MAX_LAYERS)];
    struct cmsghdr align;
  } control;
  long deadline = bwrap_docker_now_ms () + timeout_ms;
  size_t used = 0;
  int failure = 0;
  size_t i;

  *n_fds = 0;

  for (;;)
    {
      struct pollfd pfd = { sock, POLLIN, 0 };
      struct msghdr message;
      struct iovec iov;
      struct cmsghdr *cmsg;
      long left = deadline - bwrap_docker_now_ms ();
      char *newline;
      ssize_t n;
      int ready;

      if (left <= 0)
        {
          failure = ETIMEDOUT;
          break;
        }

      ready = poll (&pfd, 1, (int) left);
      if (ready < 0)
        {
          if (errno == EINTR)
            continue;
          failure = errno;
          break;
        }
      if (ready == 0)
        continue;

      if (used + 1 >= size)
        {
          failure = EMSGSIZE;
          break;
        }

      memset (&message, 0, sizeof (message));
      memset (&control, 0, sizeof (control));
      iov.iov_base = buf + used;
      iov.iov_len = size - used - 1;
      message.msg_iov = &iov;
      message.msg_iovlen = 1;
      message.msg_control = control.buf;
      message.msg_controllen = sizeof (control.buf);

      n = recvmsg (sock, &message, MSG_CMSG_CLOEXEC);
      if (n < 0)
        {
          if (errno == EINTR || errno == EAGAIN)
            continue;
          failure = errno;
          break;
        }

      for (cmsg = CMSG_FIRSTHDR (&message); cmsg != NULL; cmsg = CMSG_NXTHDR (&message, cmsg))
        {
          size_t count;

          if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
            continue;
          count = (cmsg->cmsg_len - CMSG_LEN (0)) / sizeof (int);
          for (i = 0; i < count; i++)
            {
              int fd;

              memcpy (&fd, (char *) CMSG_DATA (cmsg) + i * sizeof (int), sizeof (int));
              if (*n_fds < max_fds)
                fds[(*n_fds)++] = fd;
              else
                {
                  close (fd);
                  failure = E2BIG;
                }
            }
        }

      if ((message.msg_flags & MSG_CTRUNC) != 0 && failure == 0)
        failure = E2BIG;
      if (failure != 0)
        break;

      if (n == 0)
        {
          failure = used == 0 ? ENODATA : ECONNRESET;
          break;
        }

      used += (size_t) n;
      buf[used] = '\0';
      newline = memchr (buf, '\n', used);
      if (newline != NULL)
        {
          *newline = '\0';
          return 0;
        }
    }

  for (i = 0; i < *n_fds; i++)
    close (fds[i]);
  *n_fds = 0;
  buf[used < size ? used : size - 1] = '\0';
  errno = failure;
  return -1;
}
