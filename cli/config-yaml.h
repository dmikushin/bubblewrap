/* SPDX-License-Identifier: LGPL-2.0-or-later */
#ifndef BWRAP_CONFIG_YAML_H
#define BWRAP_CONFIG_YAML_H

#include "bwrap.h"

int bwrap_parse_yaml_config (bwrap_options *opts, const char *path, char **error);

#endif
