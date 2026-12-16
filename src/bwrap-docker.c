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

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>

/* The magic of a tmpfs mount, which <sys/vfs.h> does not always define. */
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bwrap-docker.h"
#include "utils.h"

#define DOCKER_SOCKET_DEFAULT "/var/run/docker.sock"
#define SNAPSHOTTER_DEFAULT \
  "/var/lib/containerd/io.containerd.snapshotter.v1.overlayfs"
#define BROKER_TIMEOUT_MS 120000
#define MAX_IMAGE_LAYERS 128

#ifndef BWRAP_DOCKER_BROKER_BUILD_PATH
#define BWRAP_DOCKER_BROKER_BUILD_PATH ""
#endif
#ifndef BWRAP_DOCKER_BROKER_INSTALL_PATH
#define BWRAP_DOCKER_BROKER_INSTALL_PATH ""
#endif

__attribute__ ((format (printf, 2, 3))) static int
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

  bwrap_error_store (error, r < 0 ? strdup ("out of memory") : message);
  return -1;
}

int
bwrap_docker_source_apply (const BwrapSourceOptions *source,
                           bwrap_options *opts, char **error)
{
  const char *image;
  int layer_fds[MAX_IMAGE_LAYERS];
  size_t n_layers = 0;
  size_t i;
  int status;

  if (bwrap_source_validate (source, error) != 0)
    return -1;

  image = bwrap_source_docker_image (source);
  if (image == NULL)
    return 0;

  if (geteuid () != getuid () || getegid () != getgid ())
    return set_error (error, "--from docker://REF is not available when bwrap runs with elevated privileges (it is installed setuid)");

  if (bwrap_docker_apply_image_env (image, opts, error) != 0 ||
      bwrap_docker_resolve_layers (image, layer_fds, MAX_IMAGE_LAYERS,
                                   &n_layers, error) != 0)
    return -2;

  if (source->writable != NULL && mkdir_with_parents (source->writable, 0755, TRUE) != 0)
    {
      set_error (error, "the writable directory %s could not be created: %s",
                 source->writable, strerror (errno));
      status = -2;
    }
  else
    status = bwrap_options_set_rootfs_layers (opts, layer_fds, n_layers,
                                              source->writable, error);

  if (status != 0)
    for (i = 0; i < n_layers; i++)
      close (layer_fds[i]);

  return status;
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

/* Whether two paths are the same socket: a symlink to the default socket is
 * the default socket, and a different socket is a different daemon. */
static bool
same_socket (const char *a,
             const char *b)
{
  struct stat info_a;
  struct stat info_b;

  if (stat (a, &info_a) != 0 || stat (b, &info_b) != 0)
    return false;

  if (!S_ISSOCK (info_a.st_mode) || !S_ISSOCK (info_b.st_mode))
    return false;

  return info_a.st_dev == info_b.st_dev && info_a.st_ino == info_b.st_ino;
}

/* The socket of the daemon to talk to. DOCKER_HOST selects it; anything but
 * a unix socket is refused rather than quietly answered from the default
 * daemon, which is not the one the caller asked for. */
static int
docker_socket_path (const char **path,
                    char       **error)
{
  const char *host = getenv ("DOCKER_HOST");

  if (host == NULL || host[0] == '\0')
    {
      *path = DOCKER_SOCKET_DEFAULT;
      return 0;
    }

  if (strncmp (host, "unix://", 7) == 0 && host[7] != '\0')
    {
      *path = host + 7;
      return 0;
    }

  return set_error (error,
                    "DOCKER_HOST is set to \"%s\", and only unix:// sockets are "
                    "supported; %s was not contacted",
                    host, DOCKER_SOCKET_DEFAULT);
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
static int docker_request_full (const char *method,
                                const char *path,
                                const char *body,
                                char      **response_body,
                                char      **error);

static int
docker_request (const char *path,
                char      **error)
{
  return docker_request_full ("GET", path, NULL, NULL, error);
}

static int
docker_request_full (const char *method,
                     const char *path,
                     const char *body,
                     char      **response_body,
                     char      **error)
{
  const char *socket_path = NULL;
  struct sockaddr_un address;
  char request[2048];
  char *response = NULL;
  size_t capacity = 16384;
  size_t used = 0;
  ssize_t n;
  int status = -1;
  int sock;

  if (docker_socket_path (&socket_path, error) != 0)
    return -1;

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

  if (body != NULL)
    snprintf (request, sizeof (request),
              "%s %s HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
              "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
              method, path, strlen (body), body);
  else
    snprintf (request, sizeof (request),
              "%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
              method, path);

  if (send (sock, request, strlen (request), MSG_NOSIGNAL) < 0)
    {
      int saved = errno;

      close (sock);
      return set_error (error, "writing %s to the Docker socket failed: %s",
                        path, strerror (saved));
    }

  response = xmalloc (capacity);
  for (;;)
    {
      if (used + 1 >= capacity)
        {
          capacity *= 2;
          response = xrealloc (response, capacity);
        }

      n = read (sock, response + used, capacity - used - 1);
      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          free (response);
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
    {
      free (response);
      return set_error (error, "the Docker daemon answered %s with something that is not HTTP",
                        path);
    }

  if (response_body != NULL)
    {
      const char *body_start = strstr (response, "\r\n\r\n");

      *response_body = strdup (body_start != NULL ? body_start + 4 : "");
    }

  free (response);
  return status;
}

/* The diff ids of the image, base layer first, as the daemon reports them
 * for this reference right now. They are what the layers are named after. */
static int
image_diff_ids (const char  *reference,
                char       **diff_ids,
                size_t      *n_diff_ids,
                char       **error)
{
  cleanup_free char *encoded = NULL;
  cleanup_free char *request = NULL;
  cleanup_free char *answer = NULL;
  const char *layers;
  char *out;
  size_t count = 0;
  size_t length = 0;
  int status;

  encoded = url_encode (reference);
  request = strconcat3 ("/images/", encoded, "/json");

  status = docker_request_full ("GET", request, NULL, &answer, error);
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

  layers = answer != NULL ? strstr (answer, "\"Layers\":[") : NULL;
  if (layers == NULL)
    return set_error (error, "the Docker daemon did not report the layers of %s",
                      reference);

  layers += strlen ("\"Layers\":[");

  out = xcalloc (strlen (layers) + 1);

  while (*layers != '\0' && *layers != ']')
    {
      const char *start;
      const char *end;

      if (*layers != '"')
        {
          layers++;
          continue;
        }

      start = ++layers;
      end = strchr (start, '"');
      if (end == NULL)
        break;

      if (length > 0)
        out[length++] = ' ';

      memcpy (out + length, start, (size_t) (end - start));
      length += (size_t) (end - start);
      count++;
      layers = end + 1;
    }

  if (count == 0)
    {
      free (out);
      return set_error (error, "the image %s has no layers", reference);
    }

  *diff_ids = out;
  *n_diff_ids = count;
  return 0;
}

static int
check_docker (const char *reference,
              char      **error)
{
  const char *path = NULL;
  struct stat info;
  int status;
  cleanup_free char *encoded = NULL;
  cleanup_free char *request = NULL;

  if (docker_socket_path (&path, error) != 0)
    return -1;

  if (stat (path, &info) != 0)
    return set_error (error,
                      "the Docker socket %s is not there (%s); "
                      "a Docker image cannot be used without the daemon",
                      path, strerror (errno));

  if (!S_ISSOCK (info.st_mode))
    return set_error (error, "%s is not a socket", path);

  if (geteuid () != 0 && info.st_uid != geteuid () && !in_group (info.st_gid))
    {
      struct group *group = getgrgid (info.st_gid);
      struct passwd *owner = getpwuid (info.st_uid);

      return set_error (error,
                        "the Docker socket %s belongs to %s (uid %u, group %s, mode %04o), "
                        "and this user (uid %u) is neither its owner nor a member of that group",
                        path, owner != NULL ? owner->pw_name : "?",
                        (unsigned) info.st_uid,
                        group != NULL ? group->gr_name : "?",
                        (unsigned) (info.st_mode & 07777),
                        (unsigned) geteuid ());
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
      struct statfs fs_info;

      if (candidates[i] == NULL || candidates[i][0] != '/')
        continue;
      if (stat (candidates[i], &info) != 0 || !S_ISDIR (info.st_mode))
        continue;
      if (access (candidates[i], W_OK | X_OK) != 0)
        continue;
      /* A tmpfs only: the socket must not outlive a crash, and flock on a
       * network file system is emulated with locks that need a descriptor
       * opened for writing. */
      if (statfs (candidates[i], &fs_info) != 0 ||
          (unsigned long) fs_info.f_type != (unsigned long) TMPFS_MAGIC)
        continue;

      /* A hidden name: the directory is renamed to its visible name only
       * after it is locked, so a sweep never sees an unlocked one. */
      template = xasprintf ("%s/.bwrap-docker-tmp-XXXXXX", candidates[i]);
      if (mkdtemp (template) != NULL)
        return template;

      free (template);
    }

  set_error (error, "no directory on a tmpfs to put the broker socket in: tried "
             "$XDG_RUNTIME_DIR (%s) and /run/user/%u; a persistent file system "
             "is not used on purpose, because the socket would outlive a crash",
             getenv ("XDG_RUNTIME_DIR") != NULL ? getenv ("XDG_RUNTIME_DIR") : "unset",
             (unsigned) getuid ());
  return NULL;
}


/* Removes the socket directories of runs that were interrupted before their
 * broker connected. A directory belongs to a live run exactly while it is
 * locked: every run takes an flock on its directory before the directory
 * becomes visible under its final name, so a sweep that can take the lock
 * knows the run is gone. Locks work across network namespaces and need no
 * parsing of /proc, which a listing such as /proc/net/unix would.
 *
 * The runtime directory may be a shared tmpfs such as /dev/shm, where other
 * users can create entries. Nothing is therefore removed through a path: the
 * entry is opened without following symlinks, has to be a directory owned by
 * this user, has to be the same inode it was when it was opened, and is
 * emptied and removed through descriptors. A hidden directory is only
 * considered once it is older than ten seconds, which no live run reaches,
 * and its age is checked before the lock is taken so that a sweep cannot
 * make a run fail while it is creating its directory. */
static void
remove_stale_socket_dirs (void)
{
  const char *bases[] = { getenv ("XDG_RUNTIME_DIR"), NULL };
  cleanup_free char *run_user = xasprintf ("/run/user/%u", (unsigned) getuid ());
  size_t i;

  bases[1] = run_user;

  for (i = 0; i < sizeof (bases) / sizeof (bases[0]); i++)
    {
      DIR *dir;
      struct dirent *entry;
      int base_fd;

      if (bases[i] == NULL || bases[i][0] != '/')
        continue;

      dir = opendir (bases[i]);
      if (dir == NULL)
        continue;

      base_fd = dirfd (dir);

      while ((entry = readdir (dir)) != NULL)
        {
          static const char hidden_prefix[] = ".bwrap-docker-tmp-";
          static const char visible_prefix[] = "bwrap-docker-";
          bool hidden = strncmp (entry->d_name, hidden_prefix,
                                 sizeof (hidden_prefix) - 1) == 0;
          cleanup_free char *path = NULL;
          struct stat info;
          struct stat entry_info;
          int dir_fd;

          if (strncmp (entry->d_name, visible_prefix,
                       sizeof (visible_prefix) - 1) != 0 && !hidden)
            continue;

          path = xasprintf ("%s/%s", bases[i], entry->d_name);

          /* A symlink is not ours, and neither is anything else that is not
           * a directory. */
          dir_fd = open (path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
          if (dir_fd < 0)
            continue;

          if (fstat (dir_fd, &info) != 0 || !S_ISDIR (info.st_mode) ||
              info.st_uid != getuid ())
            {
              close (dir_fd);
              continue;
            }

          if (hidden && time (NULL) - info.st_mtime < 10)
            {
              close (dir_fd);
              continue;
            }

          if (flock (dir_fd, LOCK_EX | LOCK_NB) != 0)
            {
              /* somebody holds it: the run is alive */
              close (dir_fd);
              continue;
            }

          /* the entry must still be the directory we hold, and not something
           * that was swapped in after we opened it */
          if (fstatat (base_fd, entry->d_name, &entry_info,
                       AT_SYMLINK_NOFOLLOW) != 0 ||
              entry_info.st_dev != info.st_dev ||
              entry_info.st_ino != info.st_ino)
            {
              close (dir_fd);
              continue;
            }

          unlinkat (dir_fd, "broker.sock", 0);
          unlinkat (base_fd, entry->d_name, AT_REMOVEDIR);
          close (dir_fd);
        }

      closedir (dir);
    }
}

/* Where the package keeps the programs it ships, set by the Python package
 * so that a wheel finds its broker next to itself. */
static char helper_dir[PATH_MAX];

void
bwrap_docker_set_helper_dir (const char *dir)
{
  snprintf (helper_dir, sizeof (helper_dir), "%s", dir != NULL ? dir : "");
}

static const char *
broker_path (void)
{
  const char *from_env = getenv ("BWRAP_DOCKER_BROKER");
  static char shipped[PATH_MAX + 64];

  if (from_env != NULL && from_env[0] != '\0')
    return from_env;

  if (helper_dir[0] != '\0')
    {
      snprintf (shipped, sizeof (shipped), "%s/bwrap-docker-broker", helper_dir);

      if (access (shipped, X_OK) == 0)
        return shipped;
    }

  /* An installed program uses the installed broker, even on a machine where
   * a build tree is still lying around; the build tree is the fallback for
   * running from it. */
  if (BWRAP_DOCKER_BROKER_INSTALL_PATH[0] != '\0' &&
      access (BWRAP_DOCKER_BROKER_INSTALL_PATH, X_OK) == 0)
    return BWRAP_DOCKER_BROKER_INSTALL_PATH;

  if (BWRAP_DOCKER_BROKER_BUILD_PATH[0] != '\0' &&
      access (BWRAP_DOCKER_BROKER_BUILD_PATH, X_OK) == 0)
    return BWRAP_DOCKER_BROKER_BUILD_PATH;

  return BWRAP_DOCKER_BROKER_INSTALL_PATH[0] != '\0'
           ? BWRAP_DOCKER_BROKER_INSTALL_PATH
           : BWRAP_DOCKER_BROKER_BUILD_PATH;
}

static int
write_file (const char *path,
            const char *text)
{
  int fd = open (path, O_WRONLY | O_CLOEXEC);
  ssize_t n;
  int saved;

  if (fd < 0)
    return -1;
  n = write (fd, text, strlen (text));
  saved = errno;
  close (fd);
  errno = saved;
  return n == (ssize_t) strlen (text) ? 0 : -1;
}

/* A user namespace that maps uid 0 and gid 0 to the caller's effective uid
 * and gid, as a descriptor. The broker idmaps the image layers with it, so
 * that what the image owns as root is owned by the caller in the sandbox:
 * the overlay over the layers then lets the sandbox's setup create mount
 * points under any of the image's directories, and the sandbox's processes
 * use the image's root-owned tree as their own (writes go to the upper
 * layer). Files the image gives to other users keep an owner the sandbox
 * cannot map, as before.
 *
 * Any process may create such a namespace: it maps only its own ids. A
 * child is needed because a namespace is named by a process, and the
 * calling process must not change its own. */
static int
make_idmap_userns (char **error)
{
  int ready[2] = { -1, -1 };
  int hold[2] = { -1, -1 };
  char path[64];
  char map[64];
  char byte;
  pid_t child;
  uid_t uid = geteuid ();
  gid_t gid = getegid ();
  int ns = -1;
  int status;

  if (pipe2 (ready, O_CLOEXEC) != 0 || pipe2 (hold, O_CLOEXEC) != 0)
    {
      set_error (error, "creating a pipe failed: %s", strerror (errno));
      goto out;
    }

  child = fork ();
  if (child < 0)
    {
      set_error (error, "forking for the idmapping namespace failed: %s", strerror (errno));
      goto out;
    }

  if (child == 0)
    {
      char result = unshare (CLONE_NEWUSER) == 0 ? 'y' : 'n';

      close (ready[0]);
      close (hold[1]);
      if (write (ready[1], &result, 1) != 1)
        _exit (1);
      /* Lives until the parent has opened the namespace. */
      while (read (hold[0], &byte, 1) < 0 && errno == EINTR)
        ;
      _exit (0);
    }

  close (ready[1]);
  ready[1] = -1;
  close (hold[0]);
  hold[0] = -1;

  if (read (ready[0], &byte, 1) != 1 || byte != 'y')
    {
      set_error (error, "creating the user namespace that idmaps the image layers failed "
                 "(unprivileged user namespaces are needed for image roots)");
    }
  else
    {
      snprintf (path, sizeof (path), "/proc/%d/uid_map", (int) child);
      snprintf (map, sizeof (map), "0 %u 1\n", (unsigned) uid);
      if (write_file (path, map) != 0)
        set_error (error, "writing %s failed: %s", path, strerror (errno));
      else
        {
          snprintf (path, sizeof (path), "/proc/%d/setgroups", (int) child);
          if (write_file (path, "deny") != 0)
            set_error (error, "writing %s failed: %s", path, strerror (errno));
          else
            {
              snprintf (path, sizeof (path), "/proc/%d/gid_map", (int) child);
              snprintf (map, sizeof (map), "0 %u 1\n", (unsigned) gid);
              if (write_file (path, map) != 0)
                set_error (error, "writing %s failed: %s", path, strerror (errno));
              else
                {
                  snprintf (path, sizeof (path), "/proc/%d/ns/user", (int) child);
                  ns = open (path, O_RDONLY | O_CLOEXEC);
                  if (ns < 0)
                    set_error (error, "opening %s failed: %s", path, strerror (errno));
                }
            }
        }
    }

  close (hold[1]);
  hold[1] = -1;
  while (waitpid (child, &status, 0) < 0 && errno == EINTR)
    ;

out:
  if (ready[0] >= 0)
    close (ready[0]);
  if (ready[1] >= 0)
    close (ready[1]);
  if (hold[0] >= 0)
    close (hold[0]);
  if (hold[1] >= 0)
    close (hold[1]);
  return ns;
}

/* Gives the broker the namespace to idmap the layers with. */
static int
send_idmap_userns (int     connection,
                   char  **error)
{
  union
  {
    char buf[CMSG_SPACE (sizeof (int))];
    struct cmsghdr align;
  } control;
  struct msghdr message;
  struct iovec iov;
  struct cmsghdr *cmsg;
  char payload[] = "userns\n";
  int ns = make_idmap_userns (error);
  ssize_t sent;
  int saved;

  if (ns < 0)
    return -1;

  memset (&message, 0, sizeof (message));
  memset (&control, 0, sizeof (control));
  iov.iov_base = payload;
  iov.iov_len = strlen (payload);
  message.msg_iov = &iov;
  message.msg_iovlen = 1;
  message.msg_control = control.buf;
  message.msg_controllen = sizeof (control.buf);
  cmsg = CMSG_FIRSTHDR (&message);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN (sizeof (int));
  memcpy (CMSG_DATA (cmsg), &ns, sizeof (int));

  sent = sendmsg (connection, &message, MSG_NOSIGNAL);
  saved = errno;
  close (ns);
  if (sent < 0)
    return set_error (error, "sending the idmapping namespace to the broker failed: %s",
                      strerror (saved));
  return 0;
}

static int
receive_layers (int     listen_fd,
                int     stderr_fd,
                char  **socket_dir,
                char  **socket_path,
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
  int sent_userns;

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

  /* The broker is connected, so the socket and its directory can go now:
   * nothing has to survive until the end of the call. */
  if (*socket_path != NULL)
    {
      unlink (*socket_path);
      free (*socket_path);
      *socket_path = NULL;
    }

  if (*socket_dir != NULL)
    {
      rmdir (*socket_dir);
      free (*socket_dir);
      *socket_dir = NULL;
    }

  /* A failure to send is reported only if the broker has no answer of
   * its own: an older broker sends its layers without waiting for the
   * namespace and closes, and its answer says more than the broken pipe. */
  sent_userns = send_idmap_userns (connection, error) == 0;

  memset (&message, 0, sizeof (message));
  iov.iov_base = payload;
  iov.iov_len = sizeof (payload) - 1;
  message.msg_iov = &iov;
  message.msg_iovlen = 1;
  message.msg_control = control.buf;
  message.msg_controllen = sizeof (control.buf);

  {
    ssize_t received = recvmsg (connection, &message, MSG_CMSG_CLOEXEC);
    int saved = errno;

    if (received < 0)
      {
        close (connection);
        if (!sent_userns)
          return -1;
        return set_error (error, "receiving the layers failed: %s", strerror (saved));
      }
    payload[(size_t) received < sizeof (payload) ? (size_t) received : sizeof (payload) - 1] = '\0';
  }

  /* A broker that does not idmap the layers would boot a root whose
   * directories the sandbox cannot add mount points to; one installed
   * beside an older bwrap answers with a bare count. */
  if (!sent_userns || strncmp (payload, "idmapped ", 9) != 0)
    {
      cmsg = CMSG_FIRSTHDR (&message);
      if (cmsg != NULL && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS)
        for (i = 0; i < (size_t) (cmsg->cmsg_len - CMSG_LEN (0)) / sizeof (int); i++)
          {
            int extra;

            memcpy (&extra, (char *) CMSG_DATA (cmsg) + i * sizeof (int), sizeof (int));
            close (extra);
          }
      close (connection);
      if (payload[0] == '\0')
        return sent_userns ? set_error (error, "the broker sent no layers") : -1;
      if (!sent_userns && strncmp (payload, "idmapped ", 9) == 0)
        return -1;
      return set_error (error, "the broker did not idmap the layers (it answered \"%.*s\"); "
                        "it is older than this bwrap, install the matching bwrap-docker-broker",
                        (int) strcspn (payload, "\n"), payload);
    }

  count = (size_t) strtoul (payload + 9, NULL, 10);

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

/* The directory of the broker socket and the docker command that uses it.
 * A program that owns its process - the command line tool - may ask for
 * them to be taken down when it is interrupted; a library must not touch
 * the signal dispositions of the process it runs in, and a program with
 * several threads cannot share one slot per process anyway. */
static char signal_socket_dir[PATH_MAX];
static char signal_socket_path[PATH_MAX];
static volatile pid_t signal_child = -1;
static struct sigaction saved_signal_actions[3];
static int cleanup_armed;
static const int cleanup_signals[] = { SIGINT, SIGTERM, SIGHUP };

static void
remove_socket_dir_on_signal (int signo)
{
  int attempt;

  /* kill, waitpid, unlink, rmdir and nanosleep are all safe to call from a
   * signal handler. The docker command has to go first: while it lives, the
   * daemon may still be setting up the bind mount of this directory and
   * would create it again right after we removed it. */
  if (signal_child > 0)
    {
      kill (signal_child, SIGKILL);
      while (waitpid (signal_child, NULL, 0) == -1 && errno == EINTR)
        ;
    }

  if (signal_socket_path[0] != '\0')
    unlink (signal_socket_path);

  for (attempt = 0; attempt < 20 && signal_socket_dir[0] != '\0'; attempt++)
    {
      struct timespec pause = { 0, 10 * 1000 * 1000 }; /* 10 ms */

      if (rmdir (signal_socket_dir) == 0 || errno == ENOENT)
        break;

      nanosleep (&pause, NULL);
    }

  _exit (128 + signo);
}

void
bwrap_docker_install_interrupt_cleanup (void)
{
  struct sigaction action;
  size_t i;

  memset (&action, 0, sizeof (action));
  action.sa_handler = remove_socket_dir_on_signal;
  sigemptyset (&action.sa_mask);

  for (i = 0; i < sizeof (cleanup_signals) / sizeof (cleanup_signals[0]); i++)
    sigaction (cleanup_signals[i], &action, &saved_signal_actions[i]);

  cleanup_armed = 1;
}

static void
disarm_socket_dir_cleanup (void)
{
  size_t i;

  if (!cleanup_armed)
    return;

  for (i = 0; i < sizeof (cleanup_signals) / sizeof (cleanup_signals[0]); i++)
    sigaction (cleanup_signals[i], &saved_signal_actions[i], NULL);

  cleanup_armed = 0;
  signal_socket_dir[0] = '\0';
  signal_socket_path[0] = '\0';
}

/* Remembers what an interrupt has to take down; harmless when nobody
 * installed the handler. */
static void
note_socket_dir (const char *dir,
                 const char *path)
{
  snprintf (signal_socket_dir, sizeof (signal_socket_dir), "%s",
            dir != NULL ? dir : "");
  snprintf (signal_socket_path, sizeof (signal_socket_path), "%s",
            path != NULL ? path : "");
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


/* Runs docker with the given arguments and returns its standard output. */
static int
docker_capture (const char *const *argv,
                const char        *command,
                char             **output,
                char             **error)
{
  int out_pipe[2];
  int err_pipe[2];
  int exec_pipe[2];
  pid_t child;
  cleanup_free char *buffer = NULL;
  cleanup_free char *diagnostics = NULL;
  size_t used = 0;
  size_t diagnostics_used = 0;
  int status = 0;
  int exec_errno = 0;
  int reaped = 0;
  pid_t parent_pid = getpid ();
  size_t i;
  ssize_t got;
  struct pollfd fds[2];
  int open_fds = 2;

  out_pipe[0] = out_pipe[1] = -1;
  err_pipe[0] = err_pipe[1] = -1;
  exec_pipe[0] = exec_pipe[1] = -1;

  if (pipe2 (out_pipe, O_CLOEXEC) != 0)
    return set_error (error, "pipe2: %s", strerror (errno));

  if (pipe2 (err_pipe, O_CLOEXEC) != 0)
    {
      close (out_pipe[0]);
      close (out_pipe[1]);
      return set_error (error, "pipe2: %s", strerror (errno));
    }

  if (pipe2 (exec_pipe, O_CLOEXEC) != 0)
    {
      close (out_pipe[0]);
      close (out_pipe[1]);
      close (err_pipe[0]);
      close (err_pipe[1]);
      return set_error (error, "pipe2: %s", strerror (errno));
    }

  child = fork ();
  if (child == -1)
    {
      close (out_pipe[0]); close (out_pipe[1]);
      close (err_pipe[0]); close (err_pipe[1]);
      close (exec_pipe[0]); close (exec_pipe[1]);
      return set_error (error, "fork: %s", strerror (errno));
    }

  if (child == 0)
    {
      /* This child must not act for its parent, and must not outlive it:
       * an interrupt in a hung docker inspect would otherwise leave it
       * behind. */
      signal_child = -1;
      signal_socket_dir[0] = '\0';
      signal_socket_path[0] = '\0';
      for (i = 0; i < sizeof (cleanup_signals) / sizeof (cleanup_signals[0]); i++)
        signal (cleanup_signals[i], SIG_DFL);

      prctl (PR_SET_PDEATHSIG, SIGKILL);
      if (getppid () != parent_pid)
        _exit (1);

      close (out_pipe[0]);
      close (err_pipe[0]);
      close (exec_pipe[0]);
      dup2 (out_pipe[1], STDOUT_FILENO);
      dup2 (err_pipe[1], STDERR_FILENO);
      close (out_pipe[1]);
      close (err_pipe[1]);
      execvp (argv[0], (char *const *) argv);
      /* The write end is close-on-exec: if it is still open here, exec
       * failed and the parent can tell that from the errno we send. */
      {
        int saved = errno;

        if (write (exec_pipe[1], &saved, sizeof (saved)) < 0)
          _exit (127);

        _exit (127);
      }
    }

  close (out_pipe[1]);
  close (err_pipe[1]);
  close (exec_pipe[1]);

  got = read (exec_pipe[0], &exec_errno, sizeof (exec_errno));
  close (exec_pipe[0]);

  /* Both pipes are drained in one loop: a child that fills the stderr pipe
   * while its stdout is still open would block forever if we read one to
   * EOF first. Once docker itself has exited, whatever a descendant of it
   * still holds open must not keep us waiting either: the loop then takes
   * what is there and stops. */
  fds[0].fd = out_pipe[0];
  fds[0].events = POLLIN;
  fds[1].fd = err_pipe[0];
  fds[1].events = POLLIN;

  while (open_fds > 0)
    {
      int ready;
      int exited;

      if (reaped == 0)
        {
          pid_t got_pid = waitpid (child, &status, WNOHANG);

          if (got_pid == child)
            reaped = 1;
        }

      exited = reaped != 0;

      /* A bounded wait, not an endless one: SIGCHLD is ignored by default,
       * so the exit of docker does not interrupt poll() - the kernel
       * restarts it - and a descendant that keeps the pipes open would
       * otherwise hold us until it exits. Re-checking whether docker is
       * gone every few milliseconds is what ends the wait. */
      ready = poll (fds, 2, exited ? 0 : 50);
      if (ready == -1)
        {
          if (errno == EINTR)
            continue;
          break;
        }

      if (ready == 0 && exited)
        break;

      for (i = 0; i < 2; i++)
        {
          char chunk[4096];
          char **target;
          size_t *target_used;

          if (fds[i].fd == -1 || fds[i].revents == 0)
            continue;

          if (i == 0)
            {
              target = &buffer;
              target_used = &used;
            }
          else
            {
              target = &diagnostics;
              target_used = &diagnostics_used;
            }

          got = read (fds[i].fd, chunk, sizeof (chunk));
          if (got == -1)
            {
              if (errno == EINTR)
                continue;

              close (fds[i].fd);
              fds[i].fd = -1;
              open_fds--;
              continue;
            }

          if (got == 0)
            {
              close (fds[i].fd);
              fds[i].fd = -1;
              open_fds--;
              continue;
            }

          *target = xrealloc (*target, *target_used + (size_t) got + 1);
          memcpy (*target + *target_used, chunk, (size_t) got);
          *target_used += (size_t) got;
          (*target)[*target_used] = '\0';
        }
    }

  if (fds[0].fd != -1)
    close (fds[0].fd);
  if (fds[1].fd != -1)
    close (fds[1].fd);

  if (reaped == 0)
    while (waitpid (child, &status, 0) == -1 && errno == EINTR)
      ;

  if (exec_errno != 0)
    return set_error (error, "%s could not be started: %s", argv[0],
                      strerror (exec_errno));

  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      /* What docker itself said belongs in the message: the caller of this
       * library has no other way to see it. */
      while (diagnostics_used > 0 &&
             (diagnostics[diagnostics_used - 1] == '\n' ||
              diagnostics[diagnostics_used - 1] == '\r'))
        diagnostics[--diagnostics_used] = '\0';

      if (WIFSIGNALED (status))
        return set_error (error, "docker %s was killed by signal %d", command,
                          WTERMSIG (status));

      if (diagnostics != NULL && diagnostics[0] != '\0')
        return set_error (error, "docker %s failed: %s", command, diagnostics);

      return set_error (error, "docker %s failed with status %d", command,
                        WEXITSTATUS (status));
    }

  /* A command that succeeded and printed nothing still has to give the
   * caller something to read. */
  if (buffer == NULL)
    buffer = xstrdup ("");

  *output = buffer;
  buffer = NULL;
  return 0;
}

/* Decodes one JSON string starting at *cursor, which must point at the
 * opening quote, and advances *cursor past the closing quote. */
static char *
json_string (const char **cursor)
{
  const char *in = *cursor + 1;
  char *out = xmalloc (strlen (in) + 1);
  size_t used = 0;

  while (*in != '\0' && *in != '"')
    {
      if (*in != '\\')
        {
          out[used++] = *in++;
          continue;
        }

      in++;
      switch (*in)
        {
        case '"': out[used++] = '"'; in++; break;
        case '\\': out[used++] = '\\'; in++; break;
        case '/': out[used++] = '/'; in++; break;
        case 'b': out[used++] = '\b'; in++; break;
        case 'f': out[used++] = '\f'; in++; break;
        case 'n': out[used++] = '\n'; in++; break;
        case 'r': out[used++] = '\r'; in++; break;
        case 't': out[used++] = '\t'; in++; break;
        case 'u':
          {
            unsigned code = 0;
            int digits;

            in++;
            for (digits = 0; digits < 4 && *in != '\0'; digits++, in++)
              code = code * 16 + (unsigned) (*in >= '0' && *in <= '9' ? *in - '0'
                                 : (*in | 0x20) - 'a' + 10);

            /* UTF-8 encode; surrogate pairs are not expected in an
             * environment variable and are passed through as-is. */
            if (code < 0x80)
              out[used++] = (char) code;
            else if (code < 0x800)
              {
                out[used++] = (char) (0xc0 | (code >> 6));
                out[used++] = (char) (0x80 | (code & 0x3f));
              }
            else
              {
                out[used++] = (char) (0xe0 | (code >> 12));
                out[used++] = (char) (0x80 | ((code >> 6) & 0x3f));
                out[used++] = (char) (0x80 | (code & 0x3f));
              }
            break;
          }
        default:
          out[used++] = *in++;
          break;
        }
    }

  out[used] = '\0';
  if (*in == '"')
    in++;
  *cursor = in;
  return out;
}

/* The environment of the image, as the daemon reports it for its Config.
 * The same socket as the layers is used: a docker context of the user must
 * not make the environment come from another daemon. */
static int
image_env (const char  *reference,
           char       ***env_out,
           size_t      *n_out,
           char       **error)
{
  const char *argv[] = {
    "docker", "--host", NULL, "image", "inspect",
    "--format", "{{json .Config.Env}}", NULL, NULL
  };
  cleanup_free char *host = NULL;
  cleanup_free char *answer = NULL;
  const char *socket_path = NULL;
  const char *cursor;
  char **env = NULL;
  size_t n = 0;
  size_t capacity = 0;

  if (docker_socket_path (&socket_path, error) != 0)
    return -1;

  host = strconcat ("unix://", socket_path);
  argv[2] = host;
  argv[7] = reference;

  if (docker_capture (argv, "image inspect", &answer, error) != 0)
    return -1;

  cursor = answer;
  while (*cursor != '\0' && *cursor != '[')
    cursor++;

  if (*cursor == '[')
    cursor++;

  while (*cursor != '\0' && *cursor != ']')
    {
      char *entry;

      if (*cursor != '"')
        {
          cursor++;
          continue;
        }

      entry = json_string (&cursor);

      if (n == capacity)
        {
          size_t grown = capacity == 0 ? 8 : capacity * 2;
          char **bigger = realloc (env, grown * sizeof (char *));

          if (bigger == NULL)
            {
              free (entry);
              while (n > 0)
                free (env[--n]);
              free (env);
              return set_error (error, "out of memory");
            }

          env = bigger;
          capacity = grown;
        }

      env[n++] = entry;
    }

  *env_out = env;
  *n_out = n;
  return 0;
}

int
bwrap_docker_apply_image_env (const char    *reference,
                              bwrap_options *opts,
                              char         **error)
{
  static const char default_path[] =
    "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
  char **env = NULL;
  size_t n = 0;
  size_t i;
  int has_path = 0;

  if (geteuid () != getuid ())
    return set_error (error,
                      "Docker images cannot be used when bwrap runs with elevated "
                      "privileges (it is installed setuid)");

  /* The same checks the resolver makes, so that a missing daemon, a socket
   * this user cannot use and an image that is not present are each named
   * as what they are, and not as a failed docker command. */
  if (check_docker (reference, error) != 0)
    return -1;

  if (image_env (reference, &env, &n, error) != 0)
    return -1;

  for (i = 0; i < n; i++)
    if (strncmp (env[i], "PATH=", 5) == 0)
      has_path = 1;

  if (!has_path)
    {
      char *entry = xasprintf ("PATH=%s", default_path);
      char **bigger = realloc (env, (n + 1) * sizeof (char *));

      if (bigger == NULL)
        {
          free (entry);
          goto fail;
        }

      env = bigger;
      env[n++] = entry;
    }

  /* In front of whatever the command line recorded, so that --setenv,
   * --unsetenv and --clearenv still win. */
  if (bwrap_options_set_base_env (opts, (const char *const *) env, n, error) != 0)
    goto fail;

  for (i = 0; i < n; i++)
    free (env[i]);
  free (env);
  return 0;

fail:
  for (i = 0; i < n; i++)
    free (env[i]);
  free (env);
  return -1;
}

int
bwrap_docker_resolve_layers (const char *reference,
                             int        *layer_fds,
                             size_t      max_layers,
                             size_t     *n_layers,
                             char      **error)
{
  cleanup_free char *diff_ids = NULL;
  size_t n_diff_ids = 0;
  cleanup_free char *socket_dir = NULL;
  cleanup_free char *socket_path = NULL;
  int lock_fd = -1;
  cleanup_free char *host_argument = NULL;
  cleanup_free char *mount_snapshotter = NULL;
  cleanup_free char *mount_socket = NULL;
  cleanup_free char *mount_broker = NULL;
  const char *broker = broker_path ();
  const char *snapshotter = getenv ("BWRAP_DOCKER_SNAPSHOTTER");
  const char *daemon_socket = NULL;
  struct sockaddr_un address;
  int listen_fd = -1;
  pid_t child = -1;
  pid_t parent_pid = getpid ();
  int attempt;
  struct stat info;
  int status = 0;
  int stderr_pipe[2] = {-1, -1};
  int exec_pipe[2] = {-1, -1};
  int exec_errno = 0;
  char broker_log[4096];
  size_t log_used = 0;
  int rc = -1;

  if (reference == NULL || reference[0] == '\0')
    return set_error (error, "no image reference was given");

  /* Talking to Docker means running a program of the caller's choosing as
   * root; that must never happen with elevated privileges. */
  if (geteuid () != getuid ())
    return set_error (error,
                      "Docker images cannot be used when bwrap runs with elevated "
                      "privileges (it is installed setuid)");

  if (broker == NULL || broker[0] == '\0')
    return set_error (error,
                      "the layer broker is not installed: set BWRAP_DOCKER_BROKER to its path");

  if (access (broker, X_OK) != 0)
    return set_error (error, "the layer broker %s is not executable: %s",
                      broker, strerror (errno));

  if (check_docker (reference, error) != 0)
    return -1;

  if (docker_socket_path (&daemon_socket, error) != 0)
    return -1;

  host_argument = strconcat ("unix://", daemon_socket);

  /* The layers are read from the containerd store of this machine. Another
   * daemon - a rootless one, say - keeps its snapshots elsewhere, and
   * reading the system store for it would either fail or, worse, compose
   * layers of a different image. The variable has to be consulted before
   * the default is applied, or the check could never fire. */
  if ((snapshotter == NULL || snapshotter[0] == '\0') &&
      !same_socket (daemon_socket, "/var/run/docker.sock"))
    return set_error (error,
                      "the daemon socket is %s and not the default /var/run/docker.sock, "
                      "so its snapshots are not the ones this build reads; "
                      "set BWRAP_DOCKER_SNAPSHOTTER to the snapshot directory of that daemon",
                      daemon_socket);

  if (snapshotter == NULL || snapshotter[0] == '\0')
    snapshotter = SNAPSHOTTER_DEFAULT;

  if (image_diff_ids (reference, &diff_ids, &n_diff_ids, error) != 0)
    return -1;

  remove_stale_socket_dirs ();

  /* Locked while it still carries its hidden name, then renamed: a sweep
   * never sees a directory of a live run that it could lock. The rename
   * must not replace a directory that is already there - it could be the
   * directory of another run in the moment between its own rename and its
   * bind - so a collision starts over with a new hidden name. */
  for (attempt = 0; attempt < 5; attempt++)
    {
      const char *slash;
      cleanup_free char *visible = NULL;
      int renamed;

      socket_dir = make_socket_dir (error);
      if (socket_dir == NULL)
        return -1;

      note_socket_dir (socket_dir, NULL);

      lock_fd = open (socket_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (lock_fd < 0 || flock (lock_fd, LOCK_EX | LOCK_NB) != 0)
        {
          set_error (error, "locking the broker socket directory failed: %s",
                     strerror (errno));
          if (lock_fd >= 0)
            close (lock_fd);
          lock_fd = -1;
          goto out;
        }

      slash = strrchr (socket_dir, '/');
      if (slash == NULL)
        {
          set_error (error, "the broker socket directory has no parent");
          goto out;
        }

      visible = xasprintf ("%.*s/bwrap-docker-%s", (int) (slash - socket_dir),
                           socket_dir, slash + 1 + strlen (".bwrap-docker-tmp-"));

      renamed = renameat2 (AT_FDCWD, socket_dir, AT_FDCWD, visible,
                           RENAME_NOREPLACE) == 0;

      if (!renamed && (errno == ENOSYS || errno == EINVAL))
        {
          /* No renameat2 here: refuse to replace anything, and say that the
           * name is taken rather than that the call is missing. */
          if (lstat (visible, &info) == 0)
            errno = EEXIST;
          else if (errno == ENOENT)
            renamed = rename (socket_dir, visible) == 0;
        }

      if (renamed)
        {
          free (socket_dir);
          socket_dir = visible;
          visible = NULL;
          break;
        }

      if (errno != EEXIST)
        {
          set_error (error, "renaming the broker socket directory failed: %s",
                     strerror (errno));
          goto out;
        }

      /* the visible name is taken: drop this attempt and try another */
      rmdir (socket_dir);
      free (socket_dir);
      socket_dir = NULL;
      close (lock_fd);
      lock_fd = -1;
      note_socket_dir (NULL, NULL);
    }

  if (socket_dir == NULL)
    {
      set_error (error, "five attempts to name the broker socket directory collided "
                 "with existing directories");
      return -1;
    }

  socket_path = strconcat (socket_dir, "/broker.sock");
  note_socket_dir (socket_dir, socket_path);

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

  if (pipe2 (exec_pipe, O_CLOEXEC) != 0)
    {
      set_error (error, "creating the exec pipe failed: %s", strerror (errno));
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
      static const char *const fixed_arguments[] = {
        "docker", "--host", NULL /* the socket we validated */,
        "run", "--rm", "--cap-add", "SYS_ADMIN",
        /* The image may set a USER of its own, and the broker has to read a
         * root-only directory. */
        "--user", "0:0",
        /* Without an explicit entrypoint the image would run its own
         * program as root, with CAP_SYS_ADMIN and read access to the layers
         * of every image on the host. */
        "--entrypoint", "/bwrap-docker-broker",
        "-v", NULL /* snapshotter */, "-v", NULL /* socket */, "-v", NULL /* broker */,
        NULL /* image */,
        "/snap/metadata.db", "/snap/snapshots", "/sock/broker.sock"
      };
      size_t n_fixed = sizeof (fixed_arguments) / sizeof (fixed_arguments[0]);
      char **argv = xcalloc (sizeof (char *) * (n_fixed + n_diff_ids + 1));
      const char *cursor = diff_ids;
      size_t i;

      for (i = 0; i < n_fixed; i++)
        argv[i] = (char *) fixed_arguments[i];

      argv[2] = host_argument;
      argv[12] = mount_snapshotter;
      argv[14] = mount_socket;
      argv[16] = mount_broker;
      argv[17] = (char *) reference;

      for (i = 0; i < n_diff_ids; i++)
        {
          const char *end = strchr (cursor, ' ');
          size_t length = end != NULL ? (size_t) (end - cursor) : strlen (cursor);

          argv[n_fixed + i] = strndup (cursor, length);
          cursor += length + (end != NULL ? 1 : 0);
        }

      /* This child must not act for its parent: an interrupt that arrives
       * before exec would otherwise run the handler and remove the socket
       * directory the parent is still waiting on. */
      signal_child = -1;
      signal_socket_dir[0] = '\0';
      signal_socket_path[0] = '\0';
      close (exec_pipe[0]);
      for (i = 0; i < sizeof (cleanup_signals) / sizeof (cleanup_signals[0]); i++)
        signal (cleanup_signals[i], SIG_DFL);

      close (listen_fd);
      close (stderr_pipe[0]);
      dup2 (stderr_pipe[1], STDERR_FILENO);
      if (stderr_pipe[1] > 2)
        close (stderr_pipe[1]);

      /* The command must not outlive the process that started it; this is
       * the library, so no signal handler is involved. */
      prctl (PR_SET_PDEATHSIG, SIGKILL);
      if (getppid () != parent_pid)
        _exit (1);

      execvp ("docker", argv);
      {
        int saved = errno;

        if (write (exec_pipe[1], &saved, sizeof (saved)) < 0)
          _exit (127);

        _exit (127);
      }
    }

  close (stderr_pipe[1]);
  stderr_pipe[1] = -1;
  close (exec_pipe[1]);
  exec_pipe[1] = -1;
  signal_child = child;

  {
    ssize_t got = read (exec_pipe[0], &exec_errno, sizeof (exec_errno));

    (void) got;
  }
  close (exec_pipe[0]);
  exec_pipe[0] = -1;

  rc = receive_layers (listen_fd, stderr_pipe[0], &socket_dir, &socket_path,
                       broker_log, sizeof (broker_log),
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

  signal_child = -1;
  while (waitpid (child, &status, 0) == -1 && errno == EINTR)
    ;
  child = -1;

  if (rc != 0)
    {
      /* Some messages already carry what the broker said; add it only when
       * they do not, so that it is never printed twice. */
      if (error != NULL && *error != NULL && log_used > 0 &&
          strstr (*error, broker_log) == NULL)
        {
          bwrap_error_store (error, xasprintf ("%s (the broker said: %s)", *error, broker_log));
        }
      goto out;
    }

  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      size_t i;

      for (i = 0; i < *n_layers; i++)
        close (layer_fds[i]);
      *n_layers = 0;

      if (exec_errno != 0)
        set_error (error, "docker could not be started: %s", strerror (exec_errno));
      else if (WIFEXITED (status) && WEXITSTATUS (status) == 127)
        set_error (error, "docker exited with status 127: %s",
                   log_used > 0 ? broker_log : "no output");
      else
        set_error (error, "the layer broker failed: %s",
                   log_used > 0 ? broker_log : "no output");
      rc = -1;
    }

out:
  if (exec_pipe[0] >= 0)
    close (exec_pipe[0]);
  if (exec_pipe[1] >= 0)
    close (exec_pipe[1]);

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

  signal_child = -1;
  remove_socket_dir (socket_dir, socket_path);
  if (lock_fd >= 0)
    close (lock_fd);
  disarm_socket_dir_cleanup ();
  return rc;
}
