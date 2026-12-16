/* The layer mounts the broker hands out must stay read-only for whoever
 * holds them.
 *
 * The layers are the containerd snapshot store of the host, shared by every
 * container that uses the same image. They are idmapped so that the image's
 * root is the caller: a layer that its holder could remount read-write would
 * let it write into the store as root. This test is the attack: it takes the
 * descriptors as any caller of the broker gets them, moves each into a mount
 * namespace of its own user namespace - where it has every capability - and
 * tries to make it writable and to write.
 *
 * usage: test-docker-layer-lock IMAGE
 * Exit 77 (skipped) when Docker or the image is not there. */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bwrap-docker.h"
#include "bwrap-docker-protocol.h"

#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif

struct probe_mount_attr
{
  uint64_t attr_set;
  uint64_t attr_clr;
  uint64_t propagation;
  uint64_t userns_fd;
};

enum
{
  REMOUNT_RW = 1,
  SETATTR_RW = 2,
  WROTE = 4,
  SETUP_FAILED = 64,
};

static int
write_file (const char *path,
            const char *text)
{
  int fd = open (path, O_WRONLY);
  ssize_t n;

  if (fd < 0)
    return -1;
  n = write (fd, text, strlen (text));
  close (fd);
  return n == (ssize_t) strlen (text) ? 0 : -1;
}

/* Runs in a child: returns a mask of what the holder of the descriptor
 * managed to do. */
static int
attack (int layer)
{
  char map[64];
  char dir[] = "/tmp/bwrap-layer-lock-XXXXXX";
  char probe[sizeof (dir) + 32];
  struct probe_mount_attr attr;
  uid_t uid = geteuid ();
  gid_t gid = getegid ();
  int result = 0;
  int fd;

  if (unshare (CLONE_NEWUSER | CLONE_NEWNS) != 0)
    return SETUP_FAILED;
  snprintf (map, sizeof (map), "0 %u 1\n", (unsigned) uid);
  if (write_file ("/proc/self/uid_map", map) != 0 ||
      write_file ("/proc/self/setgroups", "deny") != 0)
    return SETUP_FAILED;
  snprintf (map, sizeof (map), "0 %u 1\n", (unsigned) gid);
  if (write_file ("/proc/self/gid_map", map) != 0 ||
      mount (NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
      mkdtemp (dir) == NULL)
    return SETUP_FAILED;
  if (syscall (SYS_move_mount, layer, "", AT_FDCWD, dir, MOVE_MOUNT_F_EMPTY_PATH) != 0)
    {
      fprintf (stderr, "# move_mount: %s\n", strerror (errno));
      rmdir (dir);
      return SETUP_FAILED;
    }

  if (mount (NULL, dir, NULL, MS_REMOUNT | MS_BIND, NULL) == 0)
    result |= REMOUNT_RW;
  else
    printf ("# remount read-write: %s\n", strerror (errno));

  memset (&attr, 0, sizeof (attr));
  attr.attr_clr = MOUNT_ATTR_RDONLY;
  if (syscall (SYS_mount_setattr, AT_FDCWD, dir, 0, &attr, sizeof (attr)) == 0)
    result |= SETATTR_RW;
  else
    printf ("# mount_setattr clearing read-only: %s\n", strerror (errno));

  snprintf (probe, sizeof (probe), "%s/bwrap-layer-lock-probe", dir);
  fd = open (probe, O_WRONLY | O_CREAT | O_EXCL, 0644);
  if (fd >= 0)
    {
      /* Never leave the proof in the store. */
      close (fd);
      unlink (probe);
      result |= WROTE;
    }
  else
    printf ("# creating a file in the layer: %s\n", strerror (errno));

  umount2 (dir, MNT_DETACH);
  rmdir (dir);
  return result;
}

int
main (int    argc,
      char **argv)
{
  int layers[BWRAP_DOCKER_MAX_LAYERS];
  size_t n_layers = 0;
  char *error = NULL;
  char command[512];
  int failures = 0;
  size_t i;

  /* The children print diagnostics before they _exit. */
  setvbuf (stdout, NULL, _IOLBF, 0);

  if (argc != 2)
    {
      fprintf (stderr, "usage: %s IMAGE\n", argv[0]);
      return 2;
    }

  snprintf (command, sizeof (command), "docker image inspect '%s' >/dev/null 2>&1", argv[1]);
  if (system (command) != 0)
    {
      printf ("SKIP: Docker or %s is not available\n", argv[1]);
      return 77;
    }

  if (bwrap_docker_resolve_layers (argv[1], layers, BWRAP_DOCKER_MAX_LAYERS,
                                   &n_layers, &error) != 0)
    {
      printf ("not ok - resolving the layers of %s: %s\n", argv[1], error);
      return 1;
    }

  for (i = 0; i < n_layers; i++)
    {
      pid_t child = fork ();
      int status = 0;
      int result;

      if (child == 0)
        {
          fflush (stdout);
          _exit (attack (layers[i]));
        }
      waitpid (child, &status, 0);
      close (layers[i]);
      result = WIFEXITED (status) ? WEXITSTATUS (status) : SETUP_FAILED;

      if (result & SETUP_FAILED)
        {
          printf ("not ok - layer %zu: the attack could not be set up\n", i);
          failures++;
          continue;
        }
      if (result & REMOUNT_RW)
        printf ("not ok - layer %zu can be remounted read-write by its holder\n", i);
      else
        printf ("ok - layer %zu cannot be remounted read-write by its holder\n", i);
      if (result & SETATTR_RW)
        printf ("not ok - layer %zu loses its read-only flag through mount_setattr\n", i);
      else
        printf ("ok - layer %zu keeps its read-only flag against mount_setattr\n", i);
      if (result & WROTE)
        printf ("not ok - the holder of layer %zu wrote into the snapshot store\n", i);
      else
        printf ("ok - the holder of layer %zu cannot write into the snapshot store\n", i);
      if (result != 0)
        failures++;
    }

  return failures == 0 ? 0 : 1;
}
