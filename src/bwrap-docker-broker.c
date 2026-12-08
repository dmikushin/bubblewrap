/* Resolves a Docker image reference to the layers containerd stores for it
 * and hands them to an unprivileged caller.
 *
 * This runs as root inside a container that has the snapshotter directory
 * mounted read-only: it reads the snapshotter metadata, opens a detached
 * mount of every layer of the image and sends those descriptors over a unix
 * socket. The caller attaches them in its own mount namespace, so nothing
 * here ever has to be privileged on the caller's side, and no layer is
 * copied or converted.
 *
 * usage: bwrap-docker-broker <metadata.db> <snapshots dir> <socket> <reference>
 */

/* Spike broker: resolve a Docker image reference to the chain of containerd
 * snapshot directories and hand their open descriptors to a caller over a
 * unix socket. Runs as root inside a container that has the snapshotter
 * directory mounted read-only; the caller stays unprivileged.
 *
 * usage: broker <metadata.db> <snapshots dir> <socket> <image reference> */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/un.h>
#include <unistd.h>

#define BOLT_MAGIC 0xED0CDAEDu
#define BRANCH_PAGE 0x01
#define LEAF_PAGE 0x02

typedef struct
{
  uint64_t id;
  uint16_t flags;
  uint16_t count;
  uint32_t overflow;
} PageHeader;

typedef struct
{
  uint32_t magic;
  uint32_t version;
  uint32_t page_size;
  uint32_t flags;
  uint64_t root_pgid;
  uint64_t root_seq;
  uint64_t freelist;
  uint64_t pgid;
  uint64_t txid;
  uint64_t checksum;
} Meta;

/* One snapshot record: its key, numeric id, parent key and labels. */
typedef struct
{
  char  *key;
  uint64_t id;
  char  *parent;
  char  *image_ref;
  char  *image_layers;
} Record;

static int db_fd;
static uint32_t page_size;
static Record *records;
static size_t n_records;
static size_t records_capacity;

static void *
read_page (uint64_t pgid)
{
  PageHeader header;
  size_t total;
  void *page;

  if (pread (db_fd, &header, sizeof (header), (off_t) pgid * page_size) !=
      (ssize_t) sizeof (header))
    return NULL;

  total = (size_t) page_size * (1 + header.overflow);
  page = malloc (total);
  if (page == NULL)
    return NULL;

  if (pread (db_fd, page, total, (off_t) pgid * page_size) != (ssize_t) total)
    {
      free (page);
      return NULL;
    }

  return page;
}

static uint64_t
decode_varint (const unsigned char *bytes, uint32_t size)
{
  uint64_t value = 0;
  uint32_t i;
  unsigned shift = 0;

  for (i = 0; i < size && shift < 64; i++)
    {
      value |= (uint64_t) (bytes[i] & 0x7f) << shift;
      if ((bytes[i] & 0x80) == 0)
        break;
      shift += 7;
    }

  return value;
}

static char *
dup_bytes (const unsigned char *bytes, uint32_t size)
{
  char *copy = malloc ((size_t) size + 1);

  if (copy == NULL)
    return NULL;
  memcpy (copy, bytes, size);
  copy[size] = '\0';
  return copy;
}

/* The labels of a record are a blob in which every label key is followed by
 * its value. All keys of the containerd snapshotter start with
 * "containerd.io/", which is enough to tell where a value ends. */
static char *
label_value (const unsigned char *blob, uint32_t size, const char *key)
{
  const char *needle = key;
  size_t needle_len = strlen (needle);
  uint32_t i;

  for (i = 0; i + needle_len < size; i++)
    {
      uint32_t start, end;

      if (memcmp (blob + i, needle, needle_len) != 0)
        continue;

      start = i + (uint32_t) needle_len;
      end = start;
      while (end < size && !(end + 13 <= size && memcmp (blob + end, "containerd.io/", 13) == 0))
        end++;

      while (end > start && (blob[end - 1] < 0x20 || blob[end - 1] == 0x7f))
        end--;

      return dup_bytes (blob + start, end - start);
    }

  return NULL;
}

static void
add_record (const char *key,
            const unsigned char *id_value, uint32_t id_size,
            const unsigned char *parent_value, uint32_t parent_size,
            const unsigned char *labels, uint32_t labels_size)
{
  Record *record;

  if (n_records == records_capacity)
    {
      size_t capacity = records_capacity ? records_capacity * 2 : 256;
      Record *grown = realloc (records, capacity * sizeof (Record));

      if (grown == NULL)
        return;
      records = grown;
      records_capacity = capacity;
    }

  record = &records[n_records++];
  memset (record, 0, sizeof (*record));
  record->key = strdup (key);
  record->id = decode_varint (id_value, id_size);
  if (parent_value != NULL)
    record->parent = dup_bytes (parent_value, parent_size);
  if (labels != NULL)
    {
      record->image_ref = label_value (labels, labels_size,
                                       "containerd.io/snapshot/cri.image-ref");
      record->image_layers = label_value (labels, labels_size,
                                          "containerd.io/snapshot/cri.image-layers");
    }
}

/* Collects the fields of one snapshot record, which lives either in its own
 * bucket or inline in the value of its entry. */
static void
collect_fields (const char *snapshot_key,
                const unsigned char *page, uint32_t page_size_bytes)
{
  PageHeader header;
  const unsigned char *elements;
  const unsigned char *id_value = NULL, *parent_value = NULL, *labels = NULL;
  uint32_t id_size = 0, parent_size = 0, labels_size = 0;
  uint16_t i;

  if (page_size_bytes < sizeof (header))
    return;

  memcpy (&header, page, sizeof (header));
  if (!(header.flags & LEAF_PAGE))
    return;

  elements = page + sizeof (PageHeader);
  for (i = 0; i < header.count; i++)
    {
      const unsigned char *element = elements + (size_t) i * 16;
      uint32_t pos, ksize, vsize;
      const unsigned char *key, *value;

      memcpy (&pos, element + 4, 4);
      memcpy (&ksize, element + 8, 4);
      memcpy (&vsize, element + 12, 4);
      key = element + pos;
      value = key + ksize;

      if (ksize == 2 && memcmp (key, "id", 2) == 0)
        {
          id_value = value;
          id_size = vsize;
        }
      else if (ksize == 6 && memcmp (key, "parent", 6) == 0)
        {
          parent_value = value;
          parent_size = vsize;
        }
      else if (ksize == 6 && memcmp (key, "labels", 6) == 0)
        {
          labels = value;
          labels_size = vsize;
        }
    }

  if (id_value != NULL)
    add_record (snapshot_key, id_value, id_size, parent_value, parent_size,
                labels, labels_size);
}

static void
walk_record_bucket (const char *snapshot_key, uint64_t root_pgid, int depth)
{
  unsigned char *page = read_page (root_pgid);
  PageHeader header;
  const unsigned char *elements;
  uint16_t i;

  if (page == NULL || depth > 4)
    {
      free (page);
      return;
    }

  memcpy (&header, page, sizeof (header));
  if (header.flags & LEAF_PAGE)
    {
      collect_fields (snapshot_key, page, page_size);
      free (page);
      return;
    }

  if (header.flags & BRANCH_PAGE)
    {
      elements = page + sizeof (PageHeader);
      for (i = 0; i < header.count; i++)
        {
          uint64_t child;

          memcpy (&child, elements + (size_t) i * 16 + 8, 8);
          walk_record_bucket (snapshot_key, child, depth + 1);
        }
    }

  free (page);
}

static void
walk_snapshots (uint64_t root_pgid, int depth)
{
  unsigned char *page = read_page (root_pgid);
  PageHeader header;
  const unsigned char *elements;
  uint16_t i;

  if (page == NULL || depth > 4)
    {
      free (page);
      return;
    }

  memcpy (&header, page, sizeof (header));
  elements = page + sizeof (PageHeader);

  if (header.flags & LEAF_PAGE)
    {
      for (i = 0; i < header.count; i++)
        {
          const unsigned char *element = elements + (size_t) i * 16;
          uint32_t pos, ksize, vsize;
          const unsigned char *key, *value;
          uint64_t record_root;
          char *snapshot_key;

          memcpy (&pos, element + 4, 4);
          memcpy (&ksize, element + 8, 4);
          memcpy (&vsize, element + 12, 4);
          key = element + pos;
          value = key + ksize;

          if (vsize < 16)
            continue;

          memcpy (&record_root, value, 8);
          snapshot_key = dup_bytes (key, ksize);
          if (snapshot_key == NULL)
            continue;

          if (record_root == 0)
            /* inline bucket: a page follows the 16 byte header */
            collect_fields (snapshot_key, value + 16, vsize - 16);
          else
            walk_record_bucket (snapshot_key, record_root, 0);

          free (snapshot_key);
        }
      free (page);
      return;
    }

  if (header.flags & BRANCH_PAGE)
    {
      for (i = 0; i < header.count; i++)
        {
          uint64_t child;

          memcpy (&child, elements + (size_t) i * 16 + 8, 8);
          walk_snapshots (child, depth + 1);
        }
    }

  free (page);
}

/* The bucket holding the snapshots is v1/snapshots. */
static void
find_snapshots_bucket (uint64_t root_pgid, int depth, int in_v1)
{
  unsigned char *page = read_page (root_pgid);
  PageHeader header;
  const unsigned char *elements;
  uint16_t i;

  if (page == NULL || depth > 4)
    {
      free (page);
      return;
    }

  memcpy (&header, page, sizeof (header));
  elements = page + sizeof (PageHeader);

  if (header.flags & LEAF_PAGE)
    {
      for (i = 0; i < header.count; i++)
        {
          const unsigned char *element = elements + (size_t) i * 16;
          uint32_t pos, ksize, vsize;
          const unsigned char *key, *value;
          uint64_t sub_root;

          memcpy (&pos, element + 4, 4);
          memcpy (&ksize, element + 8, 4);
          memcpy (&vsize, element + 12, 4);
          key = element + pos;
          value = key + ksize;

          if (vsize < 16)
            continue;
          memcpy (&sub_root, value, 8);
          if (sub_root == 0)
            continue;

          if (!in_v1 && ksize == 2 && memcmp (key, "v1", 2) == 0)
            find_snapshots_bucket (sub_root, depth + 1, 1);
          else if (in_v1 && ksize == 9 && memcmp (key, "snapshots", 9) == 0)
            walk_snapshots (sub_root, 0);
        }
      free (page);
      return;
    }

  if (header.flags & BRANCH_PAGE)
    {
      for (i = 0; i < header.count; i++)
        {
          uint64_t child;

          memcpy (&child, elements + (size_t) i * 16 + 8, 8);
          find_snapshots_bucket (child, depth + 1, in_v1);
        }
    }

  free (page);
}

static const Record *
find_record (const char *key)
{
  size_t i;

  for (i = 0; i < n_records; i++)
    if (strcmp (records[i].key, key) == 0)
      return &records[i];

  return NULL;
}

static size_t
count_layers (const char *layers)
{
  size_t count = 1;
  const char *p;

  if (layers == NULL)
    return 0;
  for (p = layers; *p != '\0'; p++)
    if (*p == ',')
      count++;

  return count;
}

int
main (int argc, char **argv)
{
  unsigned char meta_page[4096];
  PageHeader header;
  Meta meta;
  struct sockaddr_un address;
  int sock;
  const Record *top = NULL;
  const Record *chain[512];
  size_t chain_length = 0;
  size_t i;
  int fds[512];
  char path[PATH_MAX];
  struct msghdr message;
  struct iovec iov;
  char payload[64];
  union
  {
    char buf[CMSG_SPACE (sizeof (int) * 512)];
    struct cmsghdr align;
  } control;

  if (argc != 5)
    {
      fprintf (stderr, "usage: %s <metadata.db> <snapshots dir> <socket> <image reference>\n",
               argv[0]);
      return 2;
    }

  db_fd = open (argv[1], O_RDONLY);
  if (db_fd < 0)
    {
      fprintf (stderr, "open %s: %s\n", argv[1], strerror (errno));
      return 1;
    }

  if (pread (db_fd, meta_page, sizeof (meta_page), 0) != (ssize_t) sizeof (meta_page))
    {
      fprintf (stderr, "read: %s\n", strerror (errno));
      return 1;
    }

  memcpy (&meta, meta_page + sizeof (PageHeader), sizeof (meta));
  if (meta.magic != BOLT_MAGIC)
    {
      fprintf (stderr, "%s is not a bolt database\n", argv[1]);
      return 1;
    }
  page_size = meta.page_size;
  (void) header;

  find_snapshots_bucket (meta.root_pgid, 0, 0);
  fprintf (stderr, "broker: %zu snapshot records\n", n_records);

  /* The snapshot of the image itself is the one that mentions the most
   * layers; the others are the parents it was built from. */
  for (i = 0; i < n_records; i++)
    if (records[i].image_ref != NULL && strcmp (records[i].image_ref, argv[4]) == 0)
      if (top == NULL || count_layers (records[i].image_layers) >
                         count_layers (top->image_layers))
        top = &records[i];

  if (top == NULL)
    {
      fprintf (stderr, "broker: no snapshot for image reference %s\n", argv[4]);
      return 3;
    }

  fprintf (stderr, "broker: image %s -> snapshot %s (id %" PRIu64 ", %zu layers)\n",
           argv[4], top->key, top->id, count_layers (top->image_layers));

  for (const Record *record = top; record != NULL && chain_length < 512; )
    {
      chain[chain_length++] = record;
      record = record->parent != NULL ? find_record (record->parent) : NULL;
    }

  for (i = 0; i < chain_length; i++)
    {
      snprintf (path, sizeof (path), "%s/%" PRIu64 "/fs", argv[2], chain[i]->id);
      fds[i] = open_tree (AT_FDCWD, path, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
      if (fds[i] < 0)
        {
          fprintf (stderr, "broker: open_tree %s: %s\n", path, strerror (errno));
          return 1;
        }
      fprintf (stderr, "broker: layer %zu is %s (snapshot %s)\n", i, path, chain[i]->key);
    }

  sock = socket (AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0)
    {
      fprintf (stderr, "socket: %s\n", strerror (errno));
      return 1;
    }

  memset (&address, 0, sizeof (address));
  address.sun_family = AF_UNIX;
  snprintf (address.sun_path, sizeof (address.sun_path), "%s", argv[3]);

  if (connect (sock, (struct sockaddr *) &address, sizeof (address)) != 0)
    {
      fprintf (stderr, "connect %s: %s\n", argv[3], strerror (errno));
      return 1;
    }

  snprintf (payload, sizeof (payload), "%zu\n", chain_length);

  memset (&message, 0, sizeof (message));
  iov.iov_base = payload;
  iov.iov_len = strlen (payload);
  message.msg_iov = &iov;
  message.msg_iovlen = 1;
  message.msg_control = control.buf;
  message.msg_controllen = CMSG_SPACE (sizeof (int) * chain_length);

  {
    struct cmsghdr *cmsg = CMSG_FIRSTHDR (&message);

    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN (sizeof (int) * chain_length);
    memcpy (CMSG_DATA (cmsg), fds, sizeof (int) * chain_length);
  }

  if (sendmsg (sock, &message, 0) < 0)
    {
      fprintf (stderr, "sendmsg: %s\n", strerror (errno));
      return 1;
    }

  close (sock);
  fprintf (stderr, "broker: sent %zu descriptors\n", chain_length);
  return 0;
}
