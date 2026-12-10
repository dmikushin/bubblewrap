/* SPDX-License-Identifier: LGPL-2.0-or-later */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yaml.h>

#include "config-yaml.h"
#include "utils.h"

#define CONFIG_MAX_BYTES (1024 * 1024)

typedef struct
{
  yaml_parser_t parser;
  yaml_event_t event;
  const char *path;
  char **error;
} ConfigReader;

static int
config_error (ConfigReader *reader, yaml_mark_t mark, const char *reason)
{
  *reader->error = xasprintf ("%s:%zu:%zu: %s", reader->path,
                             mark.line + 1, mark.column + 1, reason);
  return -1;
}

static int
next_event (ConfigReader *reader)
{
  yaml_event_t *event = &reader->event;

  yaml_event_delete (event);
  if (!yaml_parser_parse (&reader->parser, event))
    return config_error (reader, reader->parser.problem_mark,
                         reader->parser.problem ? reader->parser.problem : "invalid YAML");

  if (event->type == YAML_ALIAS_EVENT ||
      (event->type == YAML_SCALAR_EVENT &&
       (event->data.scalar.anchor || event->data.scalar.tag)) ||
      (event->type == YAML_MAPPING_START_EVENT &&
       (event->data.mapping_start.anchor || event->data.mapping_start.tag)) ||
      (event->type == YAML_SEQUENCE_START_EVENT &&
       (event->data.sequence_start.anchor || event->data.sequence_start.tag)))
    return config_error (reader, event->start_mark,
                         "YAML aliases, anchors and explicit tags are not supported");

  if (event->type == YAML_SCALAR_EVENT &&
      memchr (event->data.scalar.value, '\0', event->data.scalar.length))
    return config_error (reader, event->start_mark, "NUL in configuration string");

  return 0;
}

static int
expect (ConfigReader *reader, yaml_event_type_t type, const char *reason)
{
  if (next_event (reader) != 0)
    return -1;
  if (reader->event.type != type)
    return config_error (reader, reader->event.start_mark, reason);
  return 0;
}

typedef struct
{
  char **args;
  int count;
  int capacity;
} ArgList;

static void
clear_args (ArgList *list)
{
  int i;

  for (i = 0; i < list->count; i++)
    free (list->args[i]);
  free (list->args);
}

static int
read_args (ConfigReader *reader, ArgList *list)
{
  if (expect (reader, YAML_SEQUENCE_START_EVENT, "expected a sequence of arguments") != 0)
    return -1;

  for (;;)
    {
      if (next_event (reader) != 0)
        return -1;
      if (reader->event.type == YAML_SEQUENCE_END_EVENT)
        return 0;
      if (reader->event.type != YAML_SCALAR_EVENT)
        return config_error (reader, reader->event.start_mark, "expected a scalar argument");

      if (list->count == list->capacity)
        {
          list->capacity = list->capacity ? list->capacity * 2 : 8;
          list->args = xrealloc (list->args, sizeof (char *) * (size_t) list->capacity);
        }
      list->args[list->count++] = xstrdup ((const char *) reader->event.data.scalar.value);
    }
}

static int
read_options (ConfigReader *reader, bwrap_options *opts)
{
  if (expect (reader, YAML_SEQUENCE_START_EVENT, "options must be a sequence") != 0)
    return -1;

  for (;;)
    {
      cleanup_free char *name = NULL;
      cleanup_free char *error = NULL;
      yaml_mark_t mark;
      ArgList args = { 0 };
      int status;

      if (next_event (reader) != 0)
        return -1;
      if (reader->event.type == YAML_SEQUENCE_END_EVENT)
        return 0;
      if (reader->event.type != YAML_MAPPING_START_EVENT)
        return config_error (reader, reader->event.start_mark,
                             "expected a single-entry option mapping");
      if (expect (reader, YAML_SCALAR_EVENT, "expected an option name") != 0)
        return -1;

      mark = reader->event.start_mark;
      name = xstrdup ((const char *) reader->event.data.scalar.value);
      if (strcmp (name, "from") == 0 || strcmp (name, "writable") == 0)
        return config_error (reader, mark, "'from' and 'writable' must be top-level keys");
      status = read_args (reader, &args);
      if (status == 0)
        status = expect (reader, YAML_MAPPING_END_EVENT, "expected exactly one entry per option");
      if (status == 0 &&
          bwrap_options_apply_config_option (opts, name, args.count,
                                              (const char *const *) args.args, &error) != 0)
        status = config_error (reader, mark, error ? error : "invalid option");
      clear_args (&args);
      if (status != 0)
        return -1;
    }
}

static int
read_config (ConfigReader *reader, bwrap_options *opts, ArgList *command,
             BwrapSourceOptions *source)
{
  bool have_options = false;
  bool have_command = false;
  cleanup_free char *error = NULL;
  yaml_mark_t command_mark = { 0 };

  if (expect (reader, YAML_STREAM_START_EVENT, "expected a YAML stream") != 0 ||
      expect (reader, YAML_DOCUMENT_START_EVENT, "expected a YAML document") != 0 ||
      expect (reader, YAML_MAPPING_START_EVENT, "configuration must be a mapping") != 0)
    return -1;

  for (;;)
    {
      if (next_event (reader) != 0)
        return -1;
      if (reader->event.type == YAML_MAPPING_END_EVENT)
        break;
      if (reader->event.type != YAML_SCALAR_EVENT)
        return config_error (reader, reader->event.start_mark, "expected a configuration key");

      switch (bwrap_config_field_id ((const char *) reader->event.data.scalar.value))
        {
        case BWRAP_CONFIG_FIELD_OPTIONS:
          if (have_options)
            return config_error (reader, reader->event.start_mark, "duplicate 'options' key");
          have_options = true;
          if (read_options (reader, opts) != 0)
            return -1;
          break;

        case BWRAP_CONFIG_FIELD_COMMAND:
          if (have_command)
            return config_error (reader, reader->event.start_mark, "duplicate 'command' key");
          have_command = true;
          command_mark = reader->event.start_mark;
          if (read_args (reader, command) != 0)
            return -1;
          break;

        case BWRAP_CONFIG_FIELD_FROM:
          if (source->from != NULL)
            return config_error (reader, reader->event.start_mark, "duplicate 'from' key");
          if (expect (reader, YAML_SCALAR_EVENT, "'from' must be a scalar") != 0)
            return -1;
          source->owned_from = xstrdup ((const char *) reader->event.data.scalar.value);
          source->from = source->owned_from;
          break;

        case BWRAP_CONFIG_FIELD_WRITABLE:
          if (source->writable != NULL)
            return config_error (reader, reader->event.start_mark, "duplicate 'writable' key");
          if (expect (reader, YAML_SCALAR_EVENT, "'writable' must be a scalar") != 0)
            return -1;
          source->owned_writable = xstrdup ((const char *) reader->event.data.scalar.value);
          source->writable = source->owned_writable;
          break;

        case BWRAP_CONFIG_FIELD_UNKNOWN:
        default:
          return config_error (reader, reader->event.start_mark, "unknown configuration key");
        }
    }

  if (!have_command)
    return config_error (reader, reader->event.start_mark, "missing 'command' key");
  if (expect (reader, YAML_DOCUMENT_END_EVENT, "expected end of document") != 0 ||
      expect (reader, YAML_STREAM_END_EVENT, "expected exactly one YAML document") != 0)
    return -1;
  if (bwrap_options_finish_config (opts, command->count, (const char *const *) command->args,
                                   &error) != 0)
    return config_error (reader, command_mark, error ? error : "invalid command");
  if (bwrap_source_validate (source, &error) != 0)
    return config_error (reader, reader->event.start_mark, error ? error : "invalid sandbox source");
  return 0;
}

int
bwrap_parse_yaml_config (bwrap_options *opts, BwrapSourceOptions *source,
                        const char *path, char **error)
{
  cleanup_free unsigned char *contents = NULL;
  ConfigReader reader = { .path = path, .error = error };
  ArgList command = { 0 };
  FILE *file;
  size_t length;
  int status;

  file = fopen (path, "re");
  if (file == NULL)
    {
      *error = xasprintf ("opening YAML configuration %s: %s", path, strerror (errno));
      return -1;
    }
  contents = xmalloc (CONFIG_MAX_BYTES + 1);
  length = fread (contents, 1, CONFIG_MAX_BYTES + 1, file);
  if (ferror (file))
    {
      *error = xasprintf ("reading YAML configuration %s: %s", path, strerror (errno));
      fclose (file);
      return -1;
    }
  fclose (file);

  if (length > CONFIG_MAX_BYTES)
    {
      *error = xasprintf ("YAML configuration %s exceeds %u bytes", path, CONFIG_MAX_BYTES);
      return -1;
    }
  if (!yaml_parser_initialize (&reader.parser))
    {
      *error = xasprintf ("initializing YAML parser for %s: out of memory", path);
      return -1;
    }
  yaml_parser_set_input_string (&reader.parser, contents, length);
  status = read_config (&reader, opts, &command, source);
  clear_args (&command);
  yaml_event_delete (&reader.event);
  yaml_parser_delete (&reader.parser);
  return status;
}
