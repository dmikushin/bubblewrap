/* Resolving a Docker image reference to the layers containerd stores for it.
 *
 * This is deliberately not part of libbwrap: the library only knows about
 * layers (see bwrap_options_set_rootfs_layers()), and this is the piece
 * that asks Docker for them. */

#ifndef BWRAP_DOCKER_H
#define BWRAP_DOCKER_H

#include <stddef.h>

#include "bwrap.h"

/* Resolves reference - a Docker image reference such as "ubuntu:24.04" - to
 * the layers of the locally stored image and stores a detached mount of
 * every layer in layer_fds, top-most layer first.
 *
 * Returns 0 and sets *n_layers, or -1 with a malloc()ed message in *error.
 * The message names exactly what was checked, so that a failure is never a
 * guess: the Docker socket, whether this user may use it, whether the
 * daemon answers, whether the image is present locally.
 *
 * The caller owns the descriptors and must keep them open until the sandbox
 * has been started. */
/* Lets a program that owns its process take the broker socket directory and
 * the docker command down when it is interrupted. A library must not change
 * the signal dispositions of the process it runs in, so nothing calls this
 * except the command line tool. */
void bwrap_docker_install_interrupt_cleanup (void);

/* Where the package keeps the programs it ships; the broker is looked for
 * there before the installed and the build-tree paths. */
void bwrap_docker_set_helper_dir (const char *dir);

int bwrap_docker_resolve_layers (const char *reference,
                                 int        *layer_fds,
                                 size_t      max_layers,
                                 size_t     *n_layers,
                                 char      **error);

/* Gives the sandbox the environment of the image and nothing of the
 * caller's: the variables of the image configuration, in the order the
 * image lists them, and a plain PATH when the configuration has none.
 *
 * Returns 0, or -1 with a malloc()ed message in *error. */
int bwrap_docker_apply_image_env (const char     *reference,
                                  bwrap_options  *opts,
                                  char          **error);

typedef struct
{
  char *image;
  char *writable;
} BwrapDockerOptions;

int bwrap_docker_option (const char *option, const char *const *args,
                         int n_args, int *consumed, void *user_data,
                         char **error);
/* Returns 0 on success, -1 for invalid options, -2 for runtime failures. */
int bwrap_docker_options_apply (BwrapDockerOptions *docker, bwrap_options *opts,
                                char **error);
void bwrap_docker_options_clear (BwrapDockerOptions *docker);

#endif /* BWRAP_DOCKER_H */
