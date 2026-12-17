/* SPDX-License-Identifier: LGPL-2.0-or-later */
/* Configuration documents: the mapping of `from`, `writable`, ordered
 * `options` and `command` that the YAML file, the Python mapping and an
 * embedding launcher share (docs/configuration.md). One reader validates
 * them, without applying anything, so every frontend refuses the same
 * document with the same message; applying is a separate step. */

#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yaml.h>

#include "bwrap.h"
#include "utils.h"

#define CONFIG_MAX_BYTES (1024 * 1024)

typedef struct
{
  char  *name;
  char **args;     /* NULL-terminated */
  int    n_args;
  size_t line;     /* 1-based position in the source text; 0 when built */
  size_t column;
} ConfigOperation;

struct BwrapConfigDocument
{
  char            *from;
  char            *writable;
  char            *name;
  ConfigOperation *options;
  size_t           n_options;
  char           **command;  /* NULL-terminated, or NULL when absent */
  int              n_command;
  size_t           command_line;
  size_t           command_column;
};

__attribute__ ((format (printf, 2, 3))) static int
document_error (char       **error,
                const char  *format,
                ...)
{
  va_list args;

  if (error != NULL)
    {
      char *message = NULL;

      va_start (args, format);
      if (vasprintf (&message, format, args) < 0)
        message = NULL;
      va_end (args);
      if (message != NULL)
        bwrap_error_store (error, message);
    }
  return -1;
}

static char **
copy_args (int argc, const char *const argv[])
{
  char **copy = xcalloc (sizeof (char *) * ((size_t) argc + 1));
  int i;

  for (i = 0; i < argc; i++)
    copy[i] = xstrdup (argv[i]);
  return copy;
}

static void
free_args (char **args)
{
  char **arg;

  if (args == NULL)
    return;
  for (arg = args; *arg != NULL; arg++)
    free (*arg);
  free (args);
}

BwrapConfigDocument *
bwrap_config_document_new (void)
{
  return xcalloc (sizeof (BwrapConfigDocument));
}

void
bwrap_config_document_free (BwrapConfigDocument *doc)
{
  size_t i;

  if (doc == NULL)
    return;
  for (i = 0; i < doc->n_options; i++)
    {
      free (doc->options[i].name);
      free_args (doc->options[i].args);
    }
  free (doc->options);
  free_args (doc->command);
  free (doc->from);
  free (doc->writable);
  free (doc->name);
  free (doc);
}

static int
set_scalar_field (char **slot, const char *key, const char *value, char **error)
{
  if (*slot != NULL)
    return document_error (error, "duplicate '%s' key", key);
  if (value == NULL)
    return document_error (error, "'%s' must be a string", key);
  *slot = xstrdup (value);
  return 0;
}

int
bwrap_config_document_set_from (BwrapConfigDocument *doc,
                                const char          *from,
                                char               **error)
{
  return set_scalar_field (&doc->from, "from", from, error);
}

int
bwrap_config_document_set_writable (BwrapConfigDocument *doc,
                                    const char          *writable,
                                    char               **error)
{
  return set_scalar_field (&doc->writable, "writable", writable, error);
}

int
bwrap_config_document_set_name (BwrapConfigDocument *doc,
                                const char          *name,
                                char               **error)
{
  return set_scalar_field (&doc->name, "name", name, error);
}

static int
add_option_at (BwrapConfigDocument *doc,
               const char          *name,
               int                  argc,
               const char *const    argv[],
               size_t               line,
               size_t               column,
               char               **error)
{
  ConfigOperation *operation;
  int status;

  if (name == NULL)
    return document_error (error, "Invalid configuration option name (expected a name without -- or =)");

  /* The source selectors are fields of the document, not operations in its
   * ordered stream: they would otherwise read as an unknown option. */
  switch (bwrap_config_field_id (name))
    {
    case BWRAP_CONFIG_FIELD_FROM:
    case BWRAP_CONFIG_FIELD_WRITABLE:
    case BWRAP_CONFIG_FIELD_NAME:
      return document_error (error, "Unknown option --%s: 'from', 'writable' and 'name' must be top-level keys", name);
    case BWRAP_CONFIG_FIELD_OPTIONS:
    case BWRAP_CONFIG_FIELD_COMMAND:
    case BWRAP_CONFIG_FIELD_UNKNOWN:
    default:
      break;
    }

  status = bwrap_config_validate_option (name, argc, argv, error);
  if (status < 0)
    return -1;
  if (status > 0)
    return document_error (error, "Unknown option --%s", name);

  doc->options = xrealloc (doc->options, sizeof (ConfigOperation) * (doc->n_options + 1));
  operation = &doc->options[doc->n_options++];
  operation->name = xstrdup (name);
  operation->args = copy_args (argc, argv);
  operation->n_args = argc;
  operation->line = line;
  operation->column = column;
  return 0;
}

int
bwrap_config_document_add_option (BwrapConfigDocument *doc,
                                  const char          *name,
                                  int                  argc,
                                  const char *const    argv[],
                                  char               **error)
{
  return add_option_at (doc, name, argc, argv, 0, 0, error);
}

int
bwrap_config_document_set_command (BwrapConfigDocument *doc,
                                   int                  argc,
                                   const char *const    argv[],
                                   char               **error)
{
  if (doc->command != NULL)
    return document_error (error, "duplicate 'command' key");
  if (bwrap_config_validate_command (argc, argv, error) != 0)
    return -1;
  doc->command = copy_args (argc, argv);
  doc->n_command = argc;
  return 0;
}

int
bwrap_config_document_finish (BwrapConfigDocument *doc,
                              unsigned             flags,
                              char               **error)
{
  BwrapSourceOptions source = { .from = doc->from, .writable = doc->writable };

  switch (flags & BWRAP_CONFIG_COMMAND_MASK)
    {
    case BWRAP_CONFIG_COMMAND_REQUIRED:
      if (doc->command == NULL)
        return document_error (error, "missing 'command' key: the configuration requires command");
      break;
    case BWRAP_CONFIG_COMMAND_FORBIDDEN:
      if (doc->command != NULL)
        return document_error (error, "the configuration may not name a 'command': the launcher supplies it");
      break;
    case BWRAP_CONFIG_COMMAND_OPTIONAL:
      break;
    default:
      return document_error (error, "invalid configuration command rule %u", flags & BWRAP_CONFIG_COMMAND_MASK);
    }
  if (flags & ~(unsigned) BWRAP_CONFIG_COMMAND_MASK)
    return document_error (error, "unknown configuration flags 0x%x", flags & ~(unsigned) BWRAP_CONFIG_COMMAND_MASK);

  return bwrap_source_validate (&source, error);
}

const char *
bwrap_config_document_from (const BwrapConfigDocument *doc)
{
  return doc->from;
}

const char *
bwrap_config_document_writable (const BwrapConfigDocument *doc)
{
  return doc->writable;
}

const char *
bwrap_config_document_name (const BwrapConfigDocument *doc)
{
  return doc->name;
}

size_t
bwrap_config_document_n_options (const BwrapConfigDocument *doc)
{
  return doc->n_options;
}

const char *
bwrap_config_document_option_name (const BwrapConfigDocument *doc,
                                   size_t                     index)
{
  return index < doc->n_options ? doc->options[index].name : NULL;
}

int
bwrap_config_document_option_n_args (const BwrapConfigDocument *doc,
                                     size_t                     index)
{
  return index < doc->n_options ? doc->options[index].n_args : -1;
}

const char *const *
bwrap_config_document_option_args (const BwrapConfigDocument *doc,
                                   size_t                     index)
{
  return index < doc->n_options ? (const char *const *) doc->options[index].args : NULL;
}

bool
bwrap_config_document_has_command (const BwrapConfigDocument *doc)
{
  return doc->command != NULL;
}

int
bwrap_config_document_command_n_args (const BwrapConfigDocument *doc)
{
  return doc->n_command;
}

const char *const *
bwrap_config_document_command_args (const BwrapConfigDocument *doc)
{
  return (const char *const *) doc->command;
}

/* A failure of one record is reported where the record came from: at its
 * line and column for a parsed document, by its index for a built one. */
static int
located (char **error, size_t line, size_t column, const char *what, size_t index)
{
  if (error == NULL || *error == NULL)
    return -1;
  /* Storing frees the inner message, which the new one has copied. */
  if (line > 0)
    bwrap_error_store (error, xasprintf ("%zu:%zu: %s", line, column, *error));
  else if (what != NULL)
    bwrap_error_store (error, xasprintf ("%s[%zu]: %s", what, index, *error));
  return -1;
}

int
bwrap_options_apply_config_document (bwrap_options             *opts,
                                     const BwrapConfigDocument *doc,
                                     BwrapSourceOptions        *source,
                                     char                     **error)
{
  size_t i;

  for (i = 0; i < doc->n_options; i++)
    {
      const ConfigOperation *operation = &doc->options[i];

      if (bwrap_options_apply_config_option (opts, operation->name, operation->n_args,
                                             (const char *const *) operation->args, error) != 0)
        return located (error, operation->line, operation->column, "options", i);
    }

  if (doc->command != NULL &&
      bwrap_options_finish_config (opts, doc->n_command, (const char *const *) doc->command,
                                   error) != 0)
    return located (error, doc->command_line, doc->command_column, NULL, 0);

  if (source != NULL)
    {
      bwrap_source_options_clear (source);
      if (doc->from != NULL)
        source->from = source->owned_from = xstrdup (doc->from);
      if (doc->writable != NULL)
        source->writable = source->owned_writable = xstrdup (doc->writable);
    }
  return 0;
}

/* The YAML reader. It accepts one document of up to 1 MiB, without aliases,
 * anchors or explicit tags, and hands every field and option to the builder
 * above, so it validates exactly what a built document validates. JSON is
 * accepted, being YAML. */

typedef struct
{
  yaml_parser_t parser;
  yaml_event_t  event;
  char        **error;
} ConfigReader;

static int
reader_error (ConfigReader *reader, yaml_mark_t mark, const char *reason)
{
  return document_error (reader->error, "%zu:%zu: %s", mark.line + 1, mark.column + 1, reason);
}

/* Prefix a builder's message with the position of what it refused. */
static int
reader_refused (ConfigReader *reader, yaml_mark_t mark)
{
  return located (reader->error, mark.line + 1, mark.column + 1, NULL, 0);
}

static int
next_event (ConfigReader *reader)
{
  yaml_event_t *event = &reader->event;

  yaml_event_delete (event);
  if (!yaml_parser_parse (&reader->parser, event))
    return reader_error (reader, reader->parser.problem_mark,
                         reader->parser.problem ? reader->parser.problem : "invalid YAML");

  if (event->type == YAML_ALIAS_EVENT ||
      (event->type == YAML_SCALAR_EVENT &&
       (event->data.scalar.anchor || event->data.scalar.tag)) ||
      (event->type == YAML_MAPPING_START_EVENT &&
       (event->data.mapping_start.anchor || event->data.mapping_start.tag)) ||
      (event->type == YAML_SEQUENCE_START_EVENT &&
       (event->data.sequence_start.anchor || event->data.sequence_start.tag)))
    return reader_error (reader, event->start_mark,
                         "YAML aliases, anchors and explicit tags are not supported");

  if (event->type == YAML_SCALAR_EVENT &&
      memchr (event->data.scalar.value, '\0', event->data.scalar.length))
    return reader_error (reader, event->start_mark, "NUL in configuration string");

  return 0;
}

static int
expect (ConfigReader *reader, yaml_event_type_t type, const char *reason)
{
  if (next_event (reader) != 0)
    return -1;
  if (reader->event.type != type)
    return reader_error (reader, reader->event.start_mark, reason);
  return 0;
}

typedef struct
{
  char **args;
  int    count;
  int    capacity;
} ArgList;

static void
clear_args (ArgList *list)
{
  int i;

  for (i = 0; i < list->count; i++)
    free (list->args[i]);
  free (list->args);
  *list = (ArgList) { 0 };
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
        return reader_error (reader, reader->event.start_mark, "expected a scalar argument");

      if (list->count == list->capacity)
        {
          list->capacity = list->capacity ? list->capacity * 2 : 8;
          list->args = xrealloc (list->args, sizeof (char *) * (size_t) list->capacity);
        }
      list->args[list->count++] = xstrdup ((const char *) reader->event.data.scalar.value);
    }
}

static int
read_options (ConfigReader *reader, BwrapConfigDocument *doc)
{
  if (expect (reader, YAML_SEQUENCE_START_EVENT, "options must be a sequence") != 0)
    return -1;

  for (;;)
    {
      cleanup_free char *name = NULL;
      yaml_mark_t mark;
      ArgList args = { 0 };
      int status;

      if (next_event (reader) != 0)
        return -1;
      if (reader->event.type == YAML_SEQUENCE_END_EVENT)
        return 0;
      if (reader->event.type != YAML_MAPPING_START_EVENT)
        return reader_error (reader, reader->event.start_mark,
                             "expected a single-entry option mapping");
      if (expect (reader, YAML_SCALAR_EVENT, "expected an option name") != 0)
        return -1;

      mark = reader->event.start_mark;
      name = xstrdup ((const char *) reader->event.data.scalar.value);
      status = read_args (reader, &args);
      if (status == 0)
        status = expect (reader, YAML_MAPPING_END_EVENT, "expected exactly one entry per option");
      if (status == 0 &&
          add_option_at (doc, name, args.count, (const char *const *) args.args,
                         mark.line + 1, mark.column + 1, reader->error) != 0)
        status = reader_refused (reader, mark);
      clear_args (&args);
      if (status != 0)
        return -1;
    }
}

static int
read_scalar_field (ConfigReader *reader, BwrapConfigDocument *doc, BwrapConfigField field)
{
  yaml_mark_t mark = reader->event.start_mark;
  const char *key = field == BWRAP_CONFIG_FIELD_FROM ? "from"
                    : field == BWRAP_CONFIG_FIELD_WRITABLE ? "writable" : "name";
  char **slot = field == BWRAP_CONFIG_FIELD_FROM ? &doc->from
                : field == BWRAP_CONFIG_FIELD_WRITABLE ? &doc->writable : &doc->name;
  cleanup_free char *reason = NULL;
  int status;

  if (*slot != NULL)
    {
      reason = xasprintf ("duplicate '%s' key", key);
      return reader_error (reader, mark, reason);
    }
  if (next_event (reader) != 0)
    return -1;
  if (reader->event.type != YAML_SCALAR_EVENT)
    {
      reason = xasprintf ("'%s' must be a scalar", key);
      return reader_error (reader, reader->event.start_mark, reason);
    }
  status = field == BWRAP_CONFIG_FIELD_FROM
    ? bwrap_config_document_set_from (doc, (const char *) reader->event.data.scalar.value, reader->error)
    : field == BWRAP_CONFIG_FIELD_WRITABLE
      ? bwrap_config_document_set_writable (doc, (const char *) reader->event.data.scalar.value, reader->error)
      : bwrap_config_document_set_name (doc, (const char *) reader->event.data.scalar.value, reader->error);
  return status != 0 ? reader_refused (reader, mark) : 0;
}

static int
read_document (ConfigReader *reader, BwrapConfigDocument *doc, unsigned flags)
{
  bool have_options = false;
  yaml_mark_t end_mark;

  if (expect (reader, YAML_STREAM_START_EVENT, "expected a YAML stream") != 0 ||
      expect (reader, YAML_DOCUMENT_START_EVENT, "expected a YAML document") != 0 ||
      expect (reader, YAML_MAPPING_START_EVENT, "configuration must be a mapping") != 0)
    return -1;

  for (;;)
    {
      BwrapConfigField field;

      if (next_event (reader) != 0)
        return -1;
      if (reader->event.type == YAML_MAPPING_END_EVENT)
        break;
      if (reader->event.type != YAML_SCALAR_EVENT)
        return reader_error (reader, reader->event.start_mark, "expected a configuration key");

      field = bwrap_config_field_id ((const char *) reader->event.data.scalar.value);
      switch (field)
        {
        case BWRAP_CONFIG_FIELD_OPTIONS:
          if (have_options)
            return reader_error (reader, reader->event.start_mark, "duplicate 'options' key");
          have_options = true;
          if (read_options (reader, doc) != 0)
            return -1;
          break;

        case BWRAP_CONFIG_FIELD_COMMAND:
          {
            yaml_mark_t mark = reader->event.start_mark;
            ArgList command = { 0 };
            int status;

            if (doc->command != NULL)
              return reader_error (reader, mark, "duplicate 'command' key");
            status = read_args (reader, &command);
            if (status == 0 &&
                bwrap_config_document_set_command (doc, command.count,
                                                   (const char *const *) command.args,
                                                   reader->error) != 0)
              status = reader_refused (reader, mark);
            clear_args (&command);
            if (status != 0)
              return -1;
            doc->command_line = mark.line + 1;
            doc->command_column = mark.column + 1;
          }
          break;

        case BWRAP_CONFIG_FIELD_FROM:
        case BWRAP_CONFIG_FIELD_WRITABLE:
        case BWRAP_CONFIG_FIELD_NAME:
          if (read_scalar_field (reader, doc, field) != 0)
            return -1;
          break;

        case BWRAP_CONFIG_FIELD_UNKNOWN:
        default:
          return reader_error (reader, reader->event.start_mark, "unknown configuration key");
        }
    }

  end_mark = reader->event.start_mark;
  if (expect (reader, YAML_DOCUMENT_END_EVENT, "expected end of document") != 0 ||
      expect (reader, YAML_STREAM_END_EVENT, "expected exactly one YAML document") != 0)
    return -1;
  if (bwrap_config_document_finish (doc, flags, reader->error) != 0)
    return reader_refused (reader, end_mark);
  return 0;
}

int
bwrap_config_document_parse (const char           *text,
                             size_t                length,
                             unsigned              flags,
                             BwrapConfigDocument **out,
                             char                **error)
{
  ConfigReader reader = { .error = error };
  BwrapConfigDocument *doc;
  int status;

  *out = NULL;
  if (text == NULL && length > 0)
    return document_error (error, "no configuration text");
  if (length > CONFIG_MAX_BYTES)
    return document_error (error, "configuration exceeds %u bytes", CONFIG_MAX_BYTES);
  if (!yaml_parser_initialize (&reader.parser))
    return document_error (error, "initializing the YAML parser: out of memory");

  doc = bwrap_config_document_new ();
  yaml_parser_set_input_string (&reader.parser, (const unsigned char *) (text ? text : ""), length);
  status = read_document (&reader, doc, flags);
  yaml_event_delete (&reader.event);
  yaml_parser_delete (&reader.parser);
  if (status != 0)
    {
      bwrap_config_document_free (doc);
      return -1;
    }
  *out = doc;
  return 0;
}
