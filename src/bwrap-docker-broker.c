/* Resolves a Docker image reference to the layers containerd stores for it
 * and hands them to an unprivileged caller.
 *
 * This runs as root inside a container that has the snapshotter directory
 * mounted read-only: it reads the snapshotter metadata, opens a detached
 * mount of every layer of the image, idmaps each with the user namespace
 * the caller sends (the image's root becomes the caller) and sends those
 * descriptors back over the unix socket. The caller attaches them in its
 * own mount namespace, so nothing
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
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sched.h>
#include <unistd.h>

#include "bwrap-docker-protocol.h"

/* open_tree(2) has a glibc wrapper and <sys/mount.h> constants only since
 * glibc 2.36; the syscall is Linux 5.2. Called directly, the broker builds
 * on the oldest supported system (Ubuntu 22.04, glibc 2.35). */
#ifndef OPEN_TREE_CLONE
#define OPEN_TREE_CLONE 1
#endif
#ifndef OPEN_TREE_CLOEXEC
#define OPEN_TREE_CLOEXEC O_CLOEXEC
#endif

/* mount_setattr(2) is Linux 5.12 and has no glibc wrapper; its argument is
 * declared here rather than through <linux/mount.h>, which clashes with
 * <sys/mount.h> on some glibc versions. */
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif
#define BROKER_MOUNT_ATTR_RDONLY 0x00000001
#define BROKER_MOUNT_ATTR_IDMAP 0x00100000
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif
#ifndef SYS_move_mount
#define SYS_move_mount 429
#endif
#ifndef NS_GET_NSTYPE
#define NS_GET_NSTYPE _IO (0xb7, 0x3)
#endif

struct broker_mount_attr
{
  uint64_t attr_set;
  uint64_t attr_clr;
  uint64_t propagation;
  uint64_t userns_fd;
};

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
free_records (void)
{
  size_t i;

  for (i = 0; i < n_records; i++)
    {
      free (records[i].key);
      free (records[i].parent);
      free (records[i].image_ref);
      free (records[i].image_layers);
    }

  n_records = 0;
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


/* SHA-256, needed to turn the diff ids of an image into the chain ids that
 * containerd names its snapshots after. */
typedef struct
{
  uint32_t state[8];
  unsigned char buffer[64];
  size_t buffered;
} Sha256;

static const uint32_t sha256_k[64] = {
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
  0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
  0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
  0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
  0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
  0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
  0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
  0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
  0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static uint32_t
rotate_right (uint32_t value, unsigned bits)
{
  return (value >> bits) | (value << (32 - bits));
}

static void
sha256_block (Sha256 *sha, const unsigned char *block)
{
  uint32_t w[64];
  uint32_t a, b, c, d, e, f, g, h;
  int i;

  for (i = 0; i < 16; i++)
    w[i] = ((uint32_t) block[i * 4] << 24) | ((uint32_t) block[i * 4 + 1] << 16) |
           ((uint32_t) block[i * 4 + 2] << 8) | (uint32_t) block[i * 4 + 3];

  for (i = 16; i < 64; i++)
    {
      uint32_t s0 = rotate_right (w[i - 15], 7) ^ rotate_right (w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotate_right (w[i - 2], 17) ^ rotate_right (w[i - 2], 19) ^ (w[i - 2] >> 10);

      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

  a = sha->state[0]; b = sha->state[1]; c = sha->state[2]; d = sha->state[3];
  e = sha->state[4]; f = sha->state[5]; g = sha->state[6]; h = sha->state[7];

  for (i = 0; i < 64; i++)
    {
      uint32_t s1 = rotate_right (e, 6) ^ rotate_right (e, 11) ^ rotate_right (e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
      uint32_t s0 = rotate_right (a, 2) ^ rotate_right (a, 13) ^ rotate_right (a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = s0 + maj;

      h = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }

  sha->state[0] += a; sha->state[1] += b; sha->state[2] += c; sha->state[3] += d;
  sha->state[4] += e; sha->state[5] += f; sha->state[6] += g; sha->state[7] += h;
}

static void
sha256_hex (const char *data, size_t length, char *out /* 65 bytes */)
{
  static const uint32_t initial[8] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
  };
  Sha256 sha;
  unsigned char tail[128];
  size_t tail_length;
  uint64_t bits = (uint64_t) length * 8;
  size_t i;

  memcpy (sha.state, initial, sizeof (initial));
  sha.buffered = 0;

  for (i = 0; i + 64 <= length; i += 64)
    sha256_block (&sha, (const unsigned char *) data + i);

  tail_length = length - i;
  memcpy (tail, (const unsigned char *) data + i, tail_length);
  tail[tail_length++] = 0x80;

  while (tail_length % 64 != 56)
    tail[tail_length++] = 0;

  for (i = 0; i < 8; i++)
    tail[tail_length++] = (unsigned char) (bits >> (56 - i * 8));

  for (i = 0; i < tail_length; i += 64)
    sha256_block (&sha, tail + i);

  for (i = 0; i < 8; i++)
    snprintf (out + i * 8, 9, "%08x", sha.state[i]);

  out[64] = '\0';
}


/* The checksum bolt stores in a meta page: FNV-1a over everything before
 * the checksum field. */
static uint64_t
meta_checksum (const Meta *meta)
{
  const unsigned char *bytes = (const unsigned char *) meta;
  uint64_t hash = 14695981039346656037ull;
  size_t i;

  for (i = 0; i < offsetof (Meta, checksum); i++)
    {
      hash ^= bytes[i];
      hash *= 1099511628211ull;
    }

  return hash;
}

/* Bolt keeps two meta pages and writes them alternately; the valid one is
 * the one with the higher transaction id and a correct checksum. Reading
 * only page 0 can walk a root whose pages containerd has already freed. */
static int
read_meta_page (int   fd,
                off_t offset,
                Meta *meta)
{
  unsigned char page[4096];

  if (pread (fd, page, sizeof (page), offset) != (ssize_t) sizeof (page))
    return -1;

  memcpy (meta, page + sizeof (PageHeader), sizeof (*meta));

  if (meta->magic != BOLT_MAGIC || meta->version != 2)
    return -1;

  if (meta_checksum (meta) != meta->checksum)
    return -1;

  return 0;
}

static int
read_meta (int   fd,
           Meta *meta_out)
{
  Meta first;
  Meta second;
  int have_first;
  int have_second;

  /* The second meta page is page 1, which starts at the page size of the
   * database - 4096 on most hosts, but 16 KiB or 64 KiB on others. Take the
   * page size from page 0 even when only its magic and version are sound. */
  if (pread (fd, &first, sizeof (first), (off_t) sizeof (PageHeader)) !=
      (ssize_t) sizeof (first))
    return -1;

  have_first = first.magic == BOLT_MAGIC && first.version == 2 &&
               meta_checksum (&first) == first.checksum;

  if (first.magic != BOLT_MAGIC || first.page_size < 512 ||
      first.page_size > 1024 * 1024)
    {
      /* Page 0 is damaged, so the page size is unknown; page 1 can still be
       * found at one of the page sizes a bolt database is created with. */
      static const uint32_t candidates[] = { 4096, 16384, 65536 };
      size_t c;

      for (c = 0; c < sizeof (candidates) / sizeof (candidates[0]); c++)
        {
          if (read_meta_page (fd, (off_t) candidates[c], &second) != 0)
            continue;

          if (second.page_size != candidates[c])
            continue;

          *meta_out = second;
          return 0;
        }

      return have_first ? (*meta_out = first, 0) : -1;
    }

  have_second = read_meta_page (fd, (off_t) first.page_size, &second) == 0;

  if (!have_first && !have_second)
    return -1;

  if (have_first && (!have_second || first.txid >= second.txid))
    *meta_out = first;
  else
    *meta_out = second;

  return 0;
}

/* Why the user namespace cannot idmap the layers, or NULL: it must map a uid
 * and a gid, and the kernel reports a namespace without them only as EINVAL
 * from mount_setattr, the same answer as a file system without idmapped
 * mounts. A child enters it and reads its maps. */
static const char *
userns_unmapped (int userns)
{
  pid_t child = fork ();
  int status;

  if (child < 0)
    return "could not be checked (fork failed)";

  if (child == 0)
    {
      static const char *const maps[] = { "/proc/self/uid_map", "/proc/self/gid_map" };
      size_t i;

      if (setns (userns, CLONE_NEWUSER) != 0)
        _exit (3);
      for (i = 0; i < 2; i++)
        {
          char text[64];
          int fd = open (maps[i], O_RDONLY | O_CLOEXEC);
          ssize_t n;

          if (fd < 0)
            _exit (3);
          do
            n = read (fd, text, sizeof (text));
          while (n < 0 && errno == EINTR);
          close (fd);
          if (n < 0)
            _exit (3);
          if (n == 0)
            _exit ((int) i + 1);
        }
      _exit (0);
    }

  for (;;)
    {
      pid_t reaped = waitpid (child, &status, 0);

      if (reaped == child)
        break;
      if (reaped < 0 && errno != EINTR)
        return "could not be checked (waitpid failed)";
    }
  if (!WIFEXITED (status) || WEXITSTATUS (status) == 3)
    return "could not be entered to read its maps";
  if (WEXITSTATUS (status) == 1)
    return "maps no uid (its uid_map is empty)";
  if (WEXITSTATUS (status) == 2)
    return "maps no gid (its gid_map is empty)";
  return NULL;
}

int
main (int argc, char **argv)
{
  unsigned char meta_page[4096];
  PageHeader header;
  Meta meta;
  struct sockaddr_un address;
  int sock;
  const Record *chain[BWRAP_DOCKER_MAX_LAYERS];
  const Record *chain_ids[BWRAP_DOCKER_MAX_LAYERS];
  size_t chain_length = 0;
  size_t i;
  int attempt;
  int resolved = 0;
  int meta_failed = 0;
  size_t missing_layer = 0;
  char missing_chain_id[128] = "";
  int fds[BWRAP_DOCKER_MAX_LAYERS];
  char path[PATH_MAX];

  if (argc < 5)
    {
      fprintf (stderr,
               "usage: %s <metadata.db> <snapshots dir> <socket> <diff id> [<diff id>...]\n",
               argv[0]);
      return 2;
    }

  db_fd = open (argv[1], O_RDONLY);
  if (db_fd < 0)
    {
      fprintf (stderr, "open %s: %s\n", argv[1], strerror (errno));
      return 1;
    }

  if (read_meta (db_fd, &meta) != 0)
    {
      fprintf (stderr, "%s has no valid bolt meta page\n", argv[1]);
      return 1;
    }

  page_size = meta.page_size;
  (void) header;
  (void) meta_page;

  /* containerd may be writing while we read: a walk over a root that was
   * just replaced can come back empty or partial, so the whole resolution -
   * meta page, walk and chain lookup - is tried again before the image is
   * blamed for not being unpacked. */
  for (attempt = 0; attempt < 5; attempt++)
    {
      size_t n_diff_ids = (size_t) (argc - 4);
      size_t layer;
      char chain_id[128];
      char digest[65];

      resolved = 1;

      if (attempt > 0)
        {
          struct timespec pause = { 0, 50 * 1000 * 1000 }; /* 50 ms */

          nanosleep (&pause, NULL);
          free_records ();

          /* A meta page that cannot be read is the torn write these retries
           * exist for; try again rather than give up with what we have. */
          if (read_meta (db_fd, &meta) != 0)
            {
              meta_failed = 1;
              continue;
            }

          meta_failed = 0;

          page_size = meta.page_size;
        }

      n_records = 0;
      find_snapshots_bucket (meta.root_pgid, 0, 0);
      fprintf (stderr, "broker: %zu snapshot records\n", n_records);

      if (n_diff_ids == 0 || n_diff_ids > BWRAP_DOCKER_MAX_LAYERS)
        {
          fprintf (stderr, "broker: the image has %zu layers; between 1 and %d are supported\n",
                   n_diff_ids, BWRAP_DOCKER_MAX_LAYERS);
          return 2;
        }

      chain_length = 0;
      snprintf (chain_id, sizeof (chain_id), "%s", argv[4]);

      for (layer = 0; layer < n_diff_ids && chain_length < BWRAP_DOCKER_MAX_LAYERS; layer++)
        {
          const char *diff_id = argv[4 + layer];
          const Record *record = NULL;
          size_t wanted_length;

          if (layer > 0)
            {
              char material[256];

              snprintf (material, sizeof (material), "%s %s", chain_id, diff_id);
              sha256_hex (material, strlen (material), digest);
              snprintf (chain_id, sizeof (chain_id), "sha256:%s", digest);
            }
          else
            {
              snprintf (chain_id, sizeof (chain_id), "%s", diff_id);
            }

          wanted_length = strlen (chain_id);

          for (i = 0; i < n_records && record == NULL; i++)
            {
              size_t key_length = strlen (records[i].key);

              if (key_length < wanted_length)
                continue;
              if (strcmp (records[i].key + key_length - wanted_length, chain_id) != 0)
                continue;
              if (key_length > wanted_length &&
                  records[i].key[key_length - wanted_length - 1] != '/')
                continue;

              record = &records[i];
            }

          if (record == NULL)
            {
              resolved = 0;
              missing_layer = layer;
              snprintf (missing_chain_id, sizeof (missing_chain_id), "%s", chain_id);
              break;
            }

          /* the top-most layer has to come first */
          memmove (&chain_ids[1], &chain_ids[0], chain_length * sizeof (chain_ids[0]));
          chain_ids[0] = record;
          chain_length++;
        }

      if (resolved)
        break;
    }

  if (meta_failed)
    {
      fprintf (stderr,
               "broker: the metadata of the snapshot database could not be read "
               "again after %d attempts; it is being written, or it is damaged\n",
               attempt);
      return 3;
    }

  if (n_records == 0)
    {
      fprintf (stderr,
               "broker: the snapshot database could not be walked (page size %u, root page %"
               PRIu64 "); the image is not at fault\n",
               page_size, meta.root_pgid);
      return 3;
    }

  /* Never continue with a partial chain: a sandbox booted from the base
   * layer of an image without its upper layers would be silently wrong. */
  if (!resolved)
    {
      fprintf (stderr,
               "broker: no snapshot for layer %zu of the image (chain id %s); "
               "no snapshot of the daemon matches it: the layers of the image are not unpacked\n"
               "(run \"docker create <image>\" once), or the daemon names its snapshots differently\n",
               missing_layer, missing_chain_id);
      return 3;
    }

  for (i = 0; i < chain_length; i++)
    chain[i] = chain_ids[i];

  fprintf (stderr, "broker: %zu layers, top-most first\n", chain_length);

  for (i = 0; i < chain_length; i++)
    {
      snprintf (path, sizeof (path), "%s/%" PRIu64 "/fs", argv[2], chain[i]->id);
      fds[i] = syscall (SYS_open_tree, AT_FDCWD, path, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
      if (fds[i] < 0)
        {
          fprintf (stderr, "broker: open_tree %s: %s\n", path, strerror (errno));
          return 1;
        }
      fprintf (stderr, "broker: layer %zu is %s (snapshot %s)\n", i, path, chain[i]->key);
    }

  sock = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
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

  /* The caller sends a user namespace mapping root to itself, or says why
   * it has none; it is waited for within a deadline only, so the broker -
   * and its container - never outlive a caller that went away or that
   * speaks an older protocol. */
  {
    char line[512];
    int received[BWRAP_DOCKER_MAX_LAYERS];
    size_t n_received = 0;
    int userns;
    int type;

    if (bwrap_docker_recv_line (sock, line, sizeof (line), received,
                                BWRAP_DOCKER_MAX_LAYERS, &n_received,
                                BWRAP_DOCKER_PEER_TIMEOUT_MS) != 0)
      {
        int saved = errno;

        fprintf (stderr, "broker: no idmapping namespace from the caller: %s\n",
                 saved == ETIMEDOUT ? "it sent nothing within the deadline "
                                      "(a bwrap older than this broker?)"
                 : saved == ENODATA ? "it closed the connection"
                 : strerror (saved));
        return 1;
      }

    if (strncmp (line, "error ", 6) == 0)
      {
        /* The caller reports the reason itself; repeating it here would
         * print it twice in the caller's message. */
        fprintf (stderr, "broker: the caller sent no idmapping namespace\n");
        return 1;
      }

    if (strcmp (line, "userns") != 0 || n_received != 1)
      {
        fprintf (stderr, "broker: the caller sent \"%s\" with %zu descriptors, "
                 "not a user namespace\n", line, n_received);
        return 1;
      }
    userns = received[0];

    type = ioctl (userns, NS_GET_NSTYPE);
    if (type != CLONE_NEWUSER)
      {
        fprintf (stderr, "broker: the descriptor the caller sent is not a user namespace (%s)\n",
                 type < 0 ? strerror (errno) : "another kind of namespace");
        return 1;
      }

    {
      const char *missing = userns_unmapped (userns);

      if (missing != NULL)
        {
          fprintf (stderr, "broker: the user namespace the caller sent %s\n", missing);
          return 1;
        }
    }

    /* Idmapped with it, what the image owns as root is the caller's in
     * the sandbox, so the sandbox can add mount points anywhere in the
     * image. The layers are made read-only in the same step, explicitly
     * rather than by the snapshot directory's bind, because the next step
     * locks exactly that flag. */
    for (i = 0; i < chain_length; i++)
      {
        struct broker_mount_attr attr;

        memset (&attr, 0, sizeof (attr));
        attr.attr_set = BROKER_MOUNT_ATTR_IDMAP | BROKER_MOUNT_ATTR_RDONLY;
        attr.userns_fd = (uint64_t) userns;
        if (syscall (SYS_mount_setattr, fds[i], "", AT_EMPTY_PATH, &attr, sizeof (attr)) != 0)
          {
            int saved = errno;

            fprintf (stderr, "broker: idmapping layer %zu failed: %s%s\n", i, strerror (saved),
                     saved == ENOSYS ? " (mount_setattr needs Linux 5.12)"
                     : saved == EINVAL ? " (the file system of the containerd snapshots does "
                                         "not support idmapped mounts, or the kernel is older "
                                         "than 5.19)"
                     : "");
            return 1;
          }
      }

    /* The descriptors must not let anyone make the layers writable: an
     * idmapped layer remounted read-write would write into the snapshot
     * store as root, for every container that shares it. A mount is
     * locked read-only only when it is copied into a mount namespace that
     * belongs to a less privileged user namespace, so the layers are
     * attached here, copied into a new mount namespace owned by the
     * caller's user namespace, and cloned from there. The clones keep the
     * lock (MNT_LOCK_READONLY): nobody who receives them can clear the
     * flag, by remount or by mount_setattr. */
    /* The container's root is the image's: a /bwrap-layers the image
     * brings - a symlink to the snapshots, say - would decide where the
     * layers are attached. The broker uses only a directory it has just
     * created itself. */
    if (mkdir ("/bwrap-layers", 0700) != 0)
      {
        fprintf (stderr, "broker: mkdir /bwrap-layers: %s%s\n", strerror (errno),
                 errno == EEXIST ? " (the image has it; the broker does not use a path "
                                   "the image provides)" : "");
        return 1;
      }
    if (mount ("tmpfs", "/bwrap-layers", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0700") != 0 ||
        mount (NULL, "/bwrap-layers", NULL, MS_PRIVATE, NULL) != 0)
      {
        fprintf (stderr, "broker: preparing /bwrap-layers: %s\n", strerror (errno));
        return 1;
      }

    for (i = 0; i < chain_length; i++)
      {
        snprintf (path, sizeof (path), "/bwrap-layers/%zu", i);
        if (mkdir (path, 0700) != 0 ||
            syscall (SYS_move_mount, fds[i], "", AT_FDCWD, path, MOVE_MOUNT_F_EMPTY_PATH) != 0)
          {
            fprintf (stderr, "broker: attaching layer %zu at %s: %s\n", i, path, strerror (errno));
            return 1;
          }
        close (fds[i]);
        fds[i] = -1;
      }

    if (setns (userns, CLONE_NEWUSER) != 0 || unshare (CLONE_NEWNS) != 0)
      {
        fprintf (stderr, "broker: entering the caller's user namespace to lock the layers: %s\n",
                 strerror (errno));
        return 1;
      }
    close (userns);

    for (i = 0; i < chain_length; i++)
      {
        snprintf (path, sizeof (path), "/bwrap-layers/%zu", i);
        fds[i] = syscall (SYS_open_tree, AT_FDCWD, path, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
        if (fds[i] < 0)
          {
            fprintf (stderr, "broker: cloning the locked layer %zu: %s\n", i, strerror (errno));
            return 1;
          }
      }
  }

  {
    char line[64];

    /* "locked" is the guarantee: idmapped, and read-only for good. */
    snprintf (line, sizeof (line), "locked %zu\n", chain_length);
    if (bwrap_docker_send_line (sock, line, fds, chain_length) != 0)
      {
        fprintf (stderr, "broker: sending the layers: %s\n", strerror (errno));
        return 1;
      }
  }

  close (sock);
  fprintf (stderr, "broker: sent %zu descriptors\n", chain_length);
  return 0;
}
