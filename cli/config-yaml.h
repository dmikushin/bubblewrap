/* SPDX-License-Identifier: LGPL-2.0-or-later */
#ifndef BWRAP_CONFIG_YAML_H
#define BWRAP_CONFIG_YAML_H

#include "bwrap.h"

/* The caller clears source with bwrap_source_options_clear even on failure. */
int bwrap_parse_yaml_config (bwrap_options *opts, BwrapSourceOptions *source,
                             const char *path, char **error);

#endif
