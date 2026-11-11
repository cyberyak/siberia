/* Siberia Bus shared-memory transport, low level (docs/bus-spec.md, "Shared memory, on one Mac").
 *
 * Included by siberia_bus.c only. Pure helpers, no bus state:
 *  - a per-user, per-port directory holding a registry file, one segment file per peer and one wake-up socket per peer;
 *  - the registry lists the peers (id, pid, host id) so they find each other without any UDP;
 *  - a segment is a multi-producer single-consumer ring of fixed slots that the owner reads and every other peer writes;
 *  - a writer that finds the owner asleep sends one byte to its unix datagram socket, so a message arrives in tens of microseconds.
 * Files are mapped MAP_SHARED, so the pages are shared memory; the directory is mode 0700, so only the same user connects. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/un.h>

#define SHM_MAGIC 0x53425348u
#define SHM_VERSION 1u
#define SHM_SLOTS 256
#define SHM_REG 64

typedef struct { _Atomic uint32_t ticket; uint16_t len; uint8_t data[SBUS_MAX_MSG]; } shm_slot;
typedef struct {
  uint32_t magic, version; uint64_t id;
  _Atomic uint32_t sleeping;           /* 1 while the owner waits in poll(): writers then kick the socket */
  _Atomic uint64_t head, tail, dropped; /* head: next slot to claim; tail: next to read; dropped: ring full */
  shm_slot slots[SHM_SLOTS];
} shm_seg;
typedef struct { _Atomic uint64_t id; _Atomic uint32_t pid; uint32_t pad; _Atomic uint64_t host; } shm_regent;
typedef struct { shm_regent ent[SHM_REG]; } shm_reg;

static int shm_pid_alive(uint32_t pid) { return pid && (kill((pid_t)pid, 0) == 0 || errno == EPERM); }

static void shm_path(char *out, size_t n, const char *dir, uint64_t id, const char *ext) {
  /* The wake-up socket path must fit sockaddr_un (104 bytes), so it uses the low 32 bits of the id; a clash only disables shm for that peer. */
  if (ext[0] == 'k') snprintf(out, n, "%s/%08x.k", dir, (unsigned)id);
  else snprintf(out, n, "%s/%016llx.%s", dir, (unsigned long long)id, ext);
}

/* Directory for this port: SBUS_SHM_DIR, else the user's temp dir, else /tmp. 0 when it cannot be made. */
static int shm_dir(char *out, size_t n, uint16_t port) {
  const char *base = getenv("SBUS_SHM_DIR"); char tmp[256];
  if (!base || !*base) {
    size_t c = confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof tmp);
    base = (c > 0 && c < sizeof tmp) ? tmp : "/tmp";
  }
  size_t l = strlen(base);
  if (snprintf(out, n, "%s%ssbus-%u", base, (l && base[l - 1] == '/') ? "" : "/", (unsigned)port) >= (int)n) return 0;
  if (mkdir(out, 0700) < 0 && errno != EEXIST) return 0;
  struct stat st; if (stat(out, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) return 0;
  return 1;
}

static void *shm_map(const char *path, size_t size, int create) {
  int fd = open(path, create ? (O_RDWR | O_CREAT | O_EXCL) : O_RDWR, 0600);
  if (fd < 0) return NULL;
  struct stat st;
  if (create) { if (ftruncate(fd, (off_t)size) < 0) { close(fd); unlink(path); return NULL; } }
  else if (fstat(fd, &st) < 0 || (size_t)st.st_size < size) { close(fd); return NULL; }
  void *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  return m == MAP_FAILED ? NULL : m;
}

/* Registry file: created by whoever comes first; the size is fixed, so racing creators agree. */
static shm_reg *shm_reg_open(const char *dir) {
  char path[300]; snprintf(path, sizeof path, "%s/registry", dir);
  int fd = open(path, O_RDWR | O_CREAT, 0600); if (fd < 0) return NULL;
  struct stat st;
  if (fstat(fd, &st) < 0 || ((size_t)st.st_size < sizeof(shm_reg) && ftruncate(fd, (off_t)sizeof(shm_reg)) < 0)) { close(fd); return NULL; }
  void *m = mmap(NULL, sizeof(shm_reg), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  return m == MAP_FAILED ? NULL : (shm_reg *)m;
}

/* Claim a registry slot (empty, or left by a dead process, whose files are removed). Returns the slot or -1. */
static int shm_reg_claim(shm_reg *r, const char *dir, uint64_t id, uint32_t pid, uint64_t host) {
  for (int i = 0; i < SHM_REG; i++) {
    shm_regent *e = &r->ent[i]; uint64_t old = atomic_load(&e->id);
    if (old != 0) {
      if (shm_pid_alive(atomic_load(&e->pid))) continue;
      char p[300]; shm_path(p, sizeof p, dir, old, "seg"); unlink(p); shm_path(p, sizeof p, dir, old, "k"); unlink(p);
    }
    if (atomic_compare_exchange_strong(&e->id, &old, id)) {
      atomic_store(&e->pid, pid); atomic_store(&e->host, host); return i;
    }
  }
  return -1;
}

static int shm_ring_write(shm_seg *s, const uint8_t *buf, size_t len) {
  if (len > SBUS_MAX_MSG) return 0;
  for (;;) {
    uint64_t h = atomic_load(&s->head), t = atomic_load(&s->tail);
    if (h - t >= SHM_SLOTS) { atomic_fetch_add(&s->dropped, 1); return 0; }
    if (!atomic_compare_exchange_weak(&s->head, &h, h + 1)) continue;
    shm_slot *sl = &s->slots[h % SHM_SLOTS];
    memcpy(sl->data, buf, len); sl->len = (uint16_t)len;
    atomic_store_explicit(&sl->ticket, (uint32_t)(h + 1), memory_order_release);
    return 1;
  }
}
static int shm_ring_nonempty(shm_seg *s) {
  uint64_t t = atomic_load(&s->tail);
  return atomic_load_explicit(&s->slots[t % SHM_SLOTS].ticket, memory_order_acquire) == (uint32_t)(t + 1);
}
/* Owner only. Returns the length or 0 when empty. */
static size_t shm_ring_read(shm_seg *s, uint8_t *out) {
  uint64_t t = atomic_load(&s->tail); shm_slot *sl = &s->slots[t % SHM_SLOTS];
  if (atomic_load_explicit(&sl->ticket, memory_order_acquire) != (uint32_t)(t + 1)) return 0;
  size_t n = sl->len; if (n > SBUS_MAX_MSG) n = 0;
  memcpy(out, sl->data, n);
  atomic_store_explicit(&s->tail, t + 1, memory_order_release);
  return n;
}
