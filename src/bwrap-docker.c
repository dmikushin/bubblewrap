/* Resolving a Docker image reference to the layers containerd stores for it.
 *
 * The layers live in directories only root can read, so they are fetched
 * through the Docker daemon, which this user is already allowed to use: a
 * broker runs in a container with the snapshotter directory mounted
 * read-only, opens a detached mount of every layer and sends the
 * descriptors over a unix socket. Nothing is copied, extracted or
 * converted, and the caller stays unprivileged.
 *
 * Every failure is reported with what was actually checked; there is no
 * fallback to another way of reaching the layers. */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bwrap-docker.h"
#include "utils.h"

#define DOCKER_SOCKET_DEFAULT "/var/run/docker.sock"
#define SNAPSHOTTER_DEFAULT \
  "/var/lib/containerd/io.containerd.snapshotter.v1.overlayfs"
#define BROKER_TIMEOUT_MS 120000

#ifndef BWRAP_DOCKER_BROKER_BUILD_PATH
#define BWRAP_DOCKER_BROKER_BUILD_PATH ""
#endif
#ifndef BWRAP_DOCKER_BROKER_INSTALL_PATH
#define BWRAP_DOCKER_BROKER_INSTALL_PATH ""
#endif

static int
set_error (char      **error,
           const char *format,
           ...)
{
  va_list args;
  char *message = NULL;
  int r;

  if (error == NULL)
    return -1;

  va_start (args, format);
  r = vasprintf (&message, format, args);
  va_end (args);

  if (r < 0)
    {
      *error = strdup ("out of memory");
      return -1;
    }

  *error = message;
  return -1;
}

/* The reference as containerd records it: fully qualified. */
static char *
qualify_reference (const char *reference)
{
  const char *slash = strchr (reference, '/');

  if (strstr (reference, "@sha256:") != NULL || strchr (reference, '@') != NULL)
    return strdup (reference);

  if (slash == NULL)
    return strconcat ("docker.io/library/", reference);

  {
    char *first = strndup (reference, (size_t) (slash - reference));

    if (first == NULL)
      return NULL;

    if (strchr (first, '.') == NULL && strchr (first, ':') == NULL)
      {
        char *qualified = strconcat ("docker.io/", reference);

        free (first);
        return qualified;
      }

    free (first);
  }

  return strdup (reference);
}

static char *
url_encode (const char *value)
{
  size_t i;
  size_t used = 0;
  char *out = xcalloc (strlen (value) * 3 + 1);

  for (i = 0; value[i] != '\0'; i++)
    {
      unsigned char c = (unsigned char) value[i];

      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
        out[used++] = (char) c;
      else
        used += (size_t) sprintf (out + used, "%%%02X", c);
    }

  return out;
}

static const char *
docker_socket_path (void)
{
  const char *host = getenv ("DOCKER_HOST");

  if (host != NULL && strncmp (host, "unix://", 7) == 0 && host[7] != '\0')
    return host + 7;

  return DOCKER_SOCKET_DEFAULT;
}

static int
in_group (gid_t gid)
{
  gid_t *groups = NULL;
  int n_groups;
  int i;
  int found = 0;

  if (getegid () == gid)
    return 1;

  n_groups = getgroups (0, NULL);
  if (n_groups < 0)
    return 0;

  groups = xcalloc (sizeof (gid_t) * (size_t) (n_groups + 1));
  n_groups = getgroups (n_groups, groups);

  for (i = 0; i < n_groups; i++)
    if (groups[i] == gid)
      {
        found = 1;
        break;
      }

  free (groups);
  return found;
}

/* One request over the unix socket; returns the HTTP status code, or -1
 * with a message in *error. Every request gets a connection of its own:
 * the daemon closes the connection after answering, and a second write to
 * it would raise SIGPIPE. */
static int
docker_request (const char *path,
                char      **error)
{
  const char *socket_path = docker_socket_path ();
  struct sockaddr_un address;
  char request[1024];
  char response[4096];
  size_t used = 0;
  ssize_t n;
  int status = -1;
  int sock;

  sock = socket (AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0)
    return set_error (error, "creating a socket failed: %s", strerror (errno));

  memset (&address, 0, sizeof (address));
  address.sun_family = AF_UNIX;
  snprintf (address.sun_path, sizeof (address.sun_path), "%s", socket_path);

  if (connect (sock, (struct sockaddr *) &address, sizeof (address)) != 0)
    {
      int saved = errno;

      close (sock);
      return set_error (error, "connecting to the Docker socket %s failed: %s",
                        socket_path, strerror (saved));
    }

  snprintf (request, sizeof (request),
            "GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);

  if (send (sock, request, strlen (request), MSG_NOSIGNAL) < 0)
    {
      int saved = errno;

      close (sock);
      return set_error (error, "writing %s to the Docker socket failed: %s",
                        path, strerror (saved));
    }

  while (used + 1 < sizeof (response))
    {
      n = read (sock, response + used, sizeof (response) - used - 1);
      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          return set_error (error, "reading the answer to %s failed: %s",
                            path, strerror (errno));
        }
      if (n == 0)
        break;
      used += (size_t) n;
    }

  response[used] = '\0';

  close (sock);

  if (sscanf (response, "HTTP/%*d.%*d %d", &status) != 1)
    return set_error (error, "the Docker daemon answered %s with something that is not HTTP",
                      path);

  return status;
}

static int
check_docker (const char *reference,
              char      **error)
{
  const char *path = docker_socket_path ();
  struct stat info;
  int status;
  cleanup_free char *encoded = NULL;
  cleanup_free char *request = NULL;

  if (stat (path, &info) != 0)
    return set_error (error,
                      "the Docker socket %s is not there (%s); "
                      "a Docker image cannot be used without the daemon",
                      path, strerror (errno));

  if (!S_ISSOCK (info.st_mode))
    return set_error (error, "%s is not a socket", path);

  if (geteuid () != 0 && !in_group (info.st_gid))
    {
      struct group *group = getgrgid (info.st_gid);

      return set_error (error,
                        "the Docker socket %s belongs to group %s, and this user is not a member of it",
                        path, group != NULL ? group->gr_name : "?");
    }

  status = docker_request ("/_ping", error);
  if (status < 0)
    return -1;
  if (status != 200)
    return set_error (error, "the Docker daemon on %s answered /_ping with status %d",
                      path, status);

  encoded = url_encode (reference);
  request = strconcat ("/images/", encoded);
  {
    cleanup_free char *full = strconcat (request, "/json");

    status = docker_request (full, error);
  }

  if (status < 0)
    return -1;

  if (status == 404)
    return set_error (error,
                      "the image %s is not present locally; "
                      "fetch it first, for example with \"docker pull %s\"",
                      reference, reference);

  if (status != 200)
    return set_error (error, "the Docker daemon answered for image %s with status %d",
                      reference, status);

  return 0;
}

/* A directory the broker container can reach, for the socket they talk over. */
static char *
make_socket_dir (char **error)
{
  const char *candidates[] = {
    getenv ("XDG_RUNTIME_DIR"),
    NULL /* /run/user/<uid>, filled in below */
  };
  cleanup_free char *run_user = NULL;
  size_t i;

  run_user = xasprintf ("/run/user/%u", (unsigned) getuid ());
  candidates[1] = run_user;

  for (i = 0; i < sizeof (candidates) / sizeof (candidates[0]); i++)
    {
      char *template;
      struct stat info;

      if (candidates[i] == NULL || candidates[i][0] != '/')
        continue;
      if (stat (candidates[i], &info) != 0 || !S_ISDIR (info.st_mode))
        continue;
      if (access (candidates[i], W_OK) != 0)
        continue;

      template = xasprintf ("%s/bwrap-docker-XXXXXX", candidates[i]);
      if (mkdtemp (template) != NULL)
        return template;

      free (template);
    }

  set_error (error, "no directory to put the broker socket in: tried "
             "$XDG_RUNTIME_DIR and /run/user/%u; a persistent file system is "
             "not used on purpose, because the socket would outlive a crash",
             (unsigned) getuid ());
  return NULL;
}

static const char *
broker_path (void)
{
  const char *from_env = getenv ("BWRAP_DOCKER_BROKER");

  if (from_env != NULL && from_env[0] != '\0')
    return from_env;

  if (BWRAP_DOCKER_BROKER_BUILD_PATH[0] != '\0' &&
      access (BWRAP_DOCKER_BROKER_BUILD_PATH, X_OK) == 0)
    return BWRAP_DOCKER_BROKER_BUILD_PATH;

  return BWRAP_DOCKER_BROKER_INSTALL_PATH;
}

static int
receive_layers (int     listen_fd,
                int     stderr_fd,
                char    *log,
                size_t  log_size,
                size_t *log_used,
                int    *layer_fds,
                size_t  max_layers,
                size_t *n_layers,
                char  **error)
{
  union
  {
    char buf[CMSG_SPACE (sizeof (int) * 256)];
    struct cmsghdr align;
  } control;
  struct msghdr message;
  struct iovec iov;
  char payload[64];
  struct cmsghdr *cmsg;
  size_t count;
  size_t i;
  int connection;
  struct pollfd pfds[2];
  int ready;
  int stderr_open = stderr_fd >= 0;

  pfds[0].fd = listen_fd;
  pfds[0].events = POLLIN;
  pfds[1].fd = stderr_fd;
  pfds[1].events = POLLIN;

  for (;;)
    {
      int poll_count = stderr_open ? 2 : 1;

      pfds[0].revents = 0;
      pfds[1].revents = 0;

      do
        ready = poll (pfds, poll_count, BROKER_TIMEOUT_MS);
      while (ready < 0 && errno == EINTR);

      if (ready == 0)
        return set_error (error, "the broker did not connect within %d seconds",
                          BROKER_TIMEOUT_MS / 1000);
      if (ready < 0)
        return set_error (error, "waiting for the broker failed: %s", strerror (errno));

      if (pfds[0].revents & POLLIN)
        break;

      if (stderr_open && pfds[1].revents != 0)
        {
          ssize_t n = read (stderr_fd, log + *log_used, log_size - *log_used - 1);

          if (n > 0)
            *log_used += (size_t) n;
          else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN))
            {
              /* docker has nothing more to say: it is gone, and it never
               * connected. Waiting for the timeout would only hide why. */
              log[*log_used] = '\0';
              return set_error (error, "the broker did not start: %s",
                                *log_used > 0 ? log : "no output from docker");
            }
        }
    }

  connection = accept (listen_fd, NULL, NULL);
  if (connection < 0)
    return set_error (error, "accepting the broker connection failed: %s",
                      strerror (errno));

  memset (&message, 0, sizeof (message));
  iov.iov_base = payload;
  iov.iov_len = sizeof (payload) - 1;
  message.msg_iov = &iov;
  message.msg_iovlen = 1;
  message.msg_control = control.buf;
  message.msg_controllen = sizeof (control.buf);

  if (recvmsg (connection, &message, 0) < 0)
    {
      int saved = errno;

      close (connection);
      return set_error (error, "receiving the layers failed: %s", strerror (saved));
    }

  payload[iov.iov_len < sizeof (payload) ? iov.iov_len : sizeof (payload) - 1] = '\0';
  count = (size_t) strtoul (payload, NULL, 10);

  if (count == 0 || count > max_layers)
    {
      close (connection);
      return set_error (error, "the broker sent %zu layers, at most %zu are supported",
                        count, max_layers);
    }

  cmsg = CMSG_FIRSTHDR (&message);
  if (cmsg == NULL || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
      (size_t) (cmsg->cmsg_len - CMSG_LEN (0)) < count * sizeof (int))
    {
      close (connection);
      return set_error (error, "the broker did not send the layer descriptors");
    }

  memcpy (layer_fds, CMSG_DATA (cmsg), count * sizeof (int));
  close (connection);

  /* Any descriptor beyond the announced count is not ours to keep. */
  for (i = count; i < (size_t) (cmsg->cmsg_len - CMSG_LEN (0)) / sizeof (int); i++)
    {
      int extra;

      memcpy (&extra, (char *) CMSG_DATA (cmsg) + i * sizeof (int), sizeof (int));
      close (extra);
    }

  *n_layers = count;
  return 0;
}

static void
remove_socket_dir (const char *dir,
                   const char *socket_path)
{
  if (socket_path != NULL)
    unlink (socket_path);
  if (dir != NULL)
    rmdir (dir);
}

int
bwrap_docker_resolve_layers (const char *reference,
                             int        *layer_fds,
                             size_t      max_layers,
                             size_t     *n_layers,
                             char      **error)
{
  cleanup_free char *qualified = NULL;
  cleanup_free char *socket_dir = NULL;
  cleanup_free char *socket_path = NULL;
  cleanup_free char *mount_snapshotter = NULL;
  cleanup_free char *mount_socket = NULL;
  cleanup_free char *mount_broker = NULL;
  const char *broker = broker_path ();
  const char *snapshotter = getenv ("BWRAP_DOCKER_SNAPSHOTTER");
  struct sockaddr_un address;
  int listen_fd = -1;
  pid_t child = -1;
  int status = 0;
  int stderr_pipe[2] = {-1, -1};
  char broker_log[4096];
  size_t log_used = 0;
  int rc = -1;

  if (reference == NULL || reference[0] == '\0')
    return set_error (error, "no image reference was given");

  if (broker == NULL || broker[0] == '\0')
    return set_error (error,
                      "the layer broker is not installed: set BWRAP_DOCKER_BROKER to its path");

  if (access (broker, X_OK) != 0)
    return set_error (error, "the layer broker %s is not executable: %s",
                      broker, strerror (errno));

  if (snapshotter == NULL || snapshotter[0] == '\0')
    snapshotter = SNAPSHOTTER_DEFAULT;

  if (check_docker (reference, error) != 0)
    return -1;

  qualified = qualify_reference (reference);
  if (qualified == NULL)
    return set_error (error, "out of memory");

  socket_dir = make_socket_dir (error);
  if (socket_dir == NULL)
    return -1;

  socket_path = strconcat (socket_dir, "/broker.sock");

  listen_fd = socket (AF_UNIX, SOCK_STREAM, 0);
  if (listen_fd < 0)
    {
      set_error (error, "creating the broker socket failed: %s", strerror (errno));
      goto out;
    }

  memset (&address, 0, sizeof (address));
  address.sun_family = AF_UNIX;
  snprintf (address.sun_path, sizeof (address.sun_path), "%s", socket_path);

  if (bind (listen_fd, (struct sockaddr *) &address, sizeof (address)) != 0 ||
      listen (listen_fd, 1) != 0)
    {
      set_error (error, "the broker socket %s could not be set up: %s",
                 socket_path, strerror (errno));
      goto out;
    }

  mount_snapshotter = strconcat (snapshotter, ":/snap:ro");
  mount_socket = strconcat (socket_dir, ":/sock");
  mount_broker = strconcat (broker, ":/bwrap-docker-broker:ro");

  if (pipe (stderr_pipe) != 0)
    {
      set_error (error, "creating a pipe failed: %s", strerror (errno));
      goto out;
    }

  child = fork ();
  if (child < 0)
    {
      set_error (error, "forking the broker failed: %s", strerror (errno));
      goto out;
    }

  if (child == 0)
    {
      char *const argv[] = {
        (char *) "docker", "run", "--rm", "--cap-add", "SYS_ADMIN",
        /* Without an explicit entrypoint the image would run its own
         * program as root, with CAP_SYS_ADMIN and read access to the layers
         * of every image on the host. */
        "--entrypoint", "/bwrap-docker-broker",
        "-v", mount_snapshotter,
        "-v", mount_socket,
        "-v", mount_broker,
        (char *) reference,
        "/snap/metadata.db", "/snap/snapshots", "/sock/broker.sock",
        qualified,
        NULL
      };

      close (listen_fd);
      close (stderr_pipe[0]);
      dup2 (stderr_pipe[1], STDERR_FILENO);
      if (stderr_pipe[1] > 2)
        close (stderr_pipe[1]);

      execvp ("docker", argv);
      _exit (127);
    }

  close (stderr_pipe[1]);
  stderr_pipe[1] = -1;

  rc = receive_layers (listen_fd, stderr_pipe[0], broker_log, sizeof (broker_log),
                       &log_used, layer_fds, max_layers, n_layers, error);

  /* Whatever the broker said is the explanation of a failure. */
  for (;;)
    {
      ssize_t n = read (stderr_pipe[0], broker_log + log_used,
                        sizeof (broker_log) - log_used - 1);

      if (n <= 0)
        break;
      log_used += (size_t) n;
    }
  broker_log[log_used] = '\0';

  while (waitpid (child, &status, 0) == -1 && errno == EINTR)
    ;
  child = -1;

  if (rc != 0)
    {
      /* keep the first message, add what the broker reported */
      if (error != NULL && *error != NULL && log_used > 0)
        {
          char *combined = xasprintf ("%s (the broker said: %s)", *error, broker_log);

          free (*error);
          *error = combined;
        }
      goto out;
    }

  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      size_t i;

      for (i = 0; i < *n_layers; i++)
        close (layer_fds[i]);
      *n_layers = 0;

      if (WIFEXITED (status) && WEXITSTATUS (status) == 127)
        set_error (error, "the docker command was not found in PATH");
      else
        set_error (error, "the layer broker failed: %s",
                   log_used > 0 ? broker_log : "no output");
      rc = -1;
    }

out:
  if (child > 0)
    {
      kill (child, SIGKILL);
      while (waitpid (child, &status, 0) == -1 && errno == EINTR)
        ;
    }

  if (stderr_pipe[0] >= 0)
    close (stderr_pipe[0]);
  if (stderr_pipe[1] >= 0)
    close (stderr_pipe[1]);
  if (listen_fd >= 0)
    close (listen_fd);

  remove_socket_dir (socket_dir, socket_path);
  return rc;
}
