/* Resolving a Docker image reference to the layers containerd stores for it.
 *
 * This is deliberately not part of libbwrap: the library only knows about
 * layers (see bwrap_options_set_rootfs_layers()), and this is the piece
 * that asks Docker for them. */

#ifndef BWRAP_DOCKER_H
#define BWRAP_DOCKER_H

#include <stddef.h>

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
int bwrap_docker_resolve_layers (const char *reference,
                                 int        *layer_fds,
                                 size_t      max_layers,
                                 size_t     *n_layers,
                                 char      **error);

#endif /* BWRAP_DOCKER_H */
