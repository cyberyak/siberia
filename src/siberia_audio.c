/* Siberia Audio. Design: docs/audio.md. Layout and rules are in the comments below. */
#include "siberia_audio.h"
#include "internal.h"
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/notify.h>
#include <servers/bootstrap.h>
#include <stdatomic.h>
#include <stdio.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KIND "siberia-audio"
#define MAGIC 0x41534253u /* "SBSA" */
#define MSG_CONNECT 0x53410001
#define MSG_CONNECTED 0x53410002
#define CACHE_LINE 128
#define RETRIES 64
#define TEXT (SIBERIA_AUDIO_LABEL_MAX + 1)
#define LAYOUT (SIBERIA_AUDIO_LAYOUT_MAX + 1)

/* The shared block: a prefix, then blocks slots of `stride` bytes each at `slots_offset`.
 * head is the sequence of the newest complete block (0 before the first). Block n lives in slot
 * (n - 1) % blocks. A slot's seq is 0 while the publisher rewrites it, else the block's sequence. */
typedef struct {
  uint32_t magic, version;
  _Atomic uint32_t closed;
  uint32_t sample_rate, channels, frames, blocks;
  uint32_t stride, slots_offset;
  int32_t pid;
  _Atomic uint32_t generation; /* odd while the publisher edits the identity text below */
  _Atomic uint32_t ready;
  char project[TEXT], tag[TEXT], layout[LAYOUT];
  _Alignas(CACHE_LINE) _Atomic uint64_t head;
  _Alignas(CACHE_LINE) _Atomic uint64_t late; /* blocks written late; publisher only */
} header;

/* One cache line per reader. pid is the publisher's (0: free); the rest is written by the reader
 * and only read by the publisher, so readers never share a line with each other or with head. */
typedef struct {
  _Alignas(CACHE_LINE) _Atomic uint32_t pid;
  _Atomic uint64_t cursor, last_read_ns, read, skipped, late;
} reader_entry;
_Static_assert(sizeof(reader_entry) == CACHE_LINE, "one reader, one cache line");

typedef struct {
  _Alignas(CACHE_LINE) header h;
  reader_entry readers[SIBERIA_AUDIO_READERS_MAX];
} prefix;

typedef struct {
  _Atomic uint64_t seq;
  _Atomic uint64_t time_ns;
  /* then frames * channels floats */
} slot;

_Static_assert(sizeof(prefix) % CACHE_LINE == 0, "slots start on a cache line");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2, "shared memory needs lock-free atomics");

typedef struct {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t token;
  uint32_t version;
  int32_t pid;
} connect_msg;

typedef struct {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t memory;
  int32_t status;
  int32_t reader;
  uint64_t size;
} connected_msg;

typedef union {
  mach_msg_header_t header;
  connect_msg connect;
  connected_msg connected;
  mach_dead_name_notification_t dead;
  char space[sizeof(connected_msg) + 256];
} any_msg;

struct siberia_audio_publisher {
  header *h;
  size_t size;
  uint32_t slots_offset, stride, blocks, frames, channels;
  uint64_t head; /* this thread's copy of h->head */
  uint64_t last_time, late_ns, late; /* previous block's time_ns, the late threshold, late count */
  pthread_mutex_t entry_lock; /* the registry file is rewritten from the app thread and the queue */
  char name[SIBERIA_NAME_MAX + 1];
  mach_port_t memory, service;
  dispatch_queue_t queue;
  dispatch_source_t source;
  dispatch_semaphore_t cancelled;
  mach_port_t tokens[SIBERIA_AUDIO_READERS_MAX]; /* touched only on the queue */
  char service_name[128];
  char path[1024];
};

struct siberia_audio_reader {
  header *h;
  size_t size;
  uint32_t slots_offset, stride, blocks, frames, channels;
  uint64_t cursor; /* the sequence wanted next; 0 before the first read */
  uint64_t skipped; /* pending, reported by the next read */
  uint64_t total_read, total_skipped, total_late, first, last, last_time, late_ns;
  mach_port_t service, token;
  dispatch_source_t source;
  dispatch_semaphore_t cancelled;
  reader_entry *me;
  _Atomic uint32_t dead;
};

static size_t pages(size_t n) { return (n + vm_page_size - 1) / vm_page_size * vm_page_size; }
static slot *slot_at(void *h, uint32_t offset, uint32_t stride, uint64_t seq, uint32_t blocks) {
  return (slot *)((char *)h + offset + (size_t)((seq - 1) % blocks) * stride);
}
#ifdef SIBERIA_AUDIO_TEST_YIELD
#define TEST_YIELD() sched_yield() /* widens the race the sequence recheck exists to catch */
#else
#define TEST_YIELD() ((void)0)
#endif
static uint64_t late_threshold(uint32_t frames, uint32_t rate) { return (uint64_t)frames * 1500000000ull / rate; } /* 1.5 blocks */
static float *slot_data(slot *s) { return (float *)(s + 1); }

static void *map_block(mach_port_t memory, size_t size) {
  mach_vm_address_t addr = 0;
  kern_return_t k = mach_vm_map(mach_task_self(), &addr, size, 0, VM_FLAGS_ANYWHERE, memory, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE);
  return k == KERN_SUCCESS ? (void *)addr : NULL;
}
static void unmap_block(void *p, size_t size) { if (p) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)p, size); }

/* ---- The registry: audio streams have their own folder ---- */

/* The entry: "<pid> <service>\n<ready>\n<project>\n<tag>\n<layout>\n<rate> <channels> <frames> <blocks> <readers>\n". */
static void copy_text(char *to, const char *from, size_t size) { snprintf(to, size, "%s", from ? from : ""); }
static void chomp(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0; }

static int valid_text(const char *s, size_t max, int required) {
  if (!s || !*s) return !required;
  if (strlen(s) > max) return 0;
  for (; *s; s++) if ((unsigned char)*s < 32) return 0;
  return 1;
}

static void default_layout(uint32_t channels, char *out) {
  switch (channels) {
    case 1: copy_text(out, "mono", LAYOUT); break;
    case 2: copy_text(out, "stereo", LAYOUT); break;
    case 4: copy_text(out, "quad", LAYOUT); break;
    case 8: copy_text(out, "7.1", LAYOUT); break;
    default: snprintf(out, LAYOUT, "%u ch", channels);
  }
}

static int read_info(const char *path, const char *name, siberia_audio_stream_info *out) {
  char line[256], service[128];
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  memset(out, 0, sizeof *out);
  int ok = fgets(line, sizeof line, f) && sscanf(line, "%d %127s", &out->pid, service) == 2;
  copy_text(out->name, name, sizeof out->name);
  copy_text(out->project, name, sizeof out->project); /* until the publisher writes its own */
  if (ok && fgets(line, sizeof line, f)) out->ready = atoi(line) != 0;
  if (ok && fgets(line, sizeof line, f)) { chomp(line); copy_text(out->project, line, sizeof out->project); }
  if (ok && fgets(line, sizeof line, f)) { chomp(line); copy_text(out->tag, line, sizeof out->tag); }
  if (ok && fgets(line, sizeof line, f)) { chomp(line); copy_text(out->layout, line, sizeof out->layout); }
  if (ok && fgets(line, sizeof line, f)) {
    unsigned a = 0, b = 0, c = 0, d = 0, e = 0;
    sscanf(line, "%u %u %u %u %u", &a, &b, &c, &d, &e);
    out->sample_rate = a; out->channels = b; out->frames_per_block = c; out->blocks = d; out->readers = (int)e;
  }
  fclose(f);
  return ok ? 0 : -1;
}

int siberia_audio_list(siberia_audio_stream_info *out, int max) {
  char dir[960], path[1280], name[SIBERIA_NAME_MAX + 1];
  int n = 0;
  if (!out || max <= 0 || siberia__registry_dir(KIND, dir, sizeof dir)) return 0;
  DIR *d = opendir(dir);
  if (!d) return 0;
  for (struct dirent *e; n < max && (e = readdir(d));) {
    if (e->d_name[0] == '.' || strstr(e->d_name, ".tmp")) continue;
    snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    siberia__decode_name(e->d_name, name);
    if (read_info(path, name, &out[n])) continue;
    if (!siberia__pid_alive(out[n].pid)) { unlink(path); continue; } /* left behind by a crash */
    n++;
  }
  closedir(d);
  return n;
}

/* ---- Publisher ---- */

static int count_readers(const header *h) {
  int n = 0;
  for (int r = 0; r < SIBERIA_AUDIO_READERS_MAX; r++) n += atomic_load(&((const prefix *)h)->readers[r].pid) != 0;
  return n;
}

static void write_entry(siberia_audio_publisher *p) {
  char tmp[1100];
  pthread_mutex_lock(&p->entry_lock);
  if (p->path[0]) {
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", p->path, getpid());
    FILE *f = fopen(tmp, "w");
    if (f) {
      fprintf(f, "%d %s\n%u\n%s\n%s\n%s\n%u %u %u %u %d\n", getpid(), p->service_name, atomic_load(&p->h->ready), p->h->project, p->h->tag, p->h->layout,
              p->h->sample_rate, p->channels, p->frames, p->blocks, count_readers(p->h));
      fclose(f);
      if (rename(tmp, p->path)) unlink(tmp); /* atomic, so a lister sees the old file or the new one */
    }
  }
  pthread_mutex_unlock(&p->entry_lock);
}

static void drop_reader(siberia_audio_publisher *p, mach_port_t token) {
  for (int i = 0; i < SIBERIA_AUDIO_READERS_MAX; i++) {
    if (p->tokens[i] != token) continue;
    atomic_store(&((prefix *)p->h)->readers[i].pid, 0);
    p->tokens[i] = MACH_PORT_NULL;
    mach_port_deallocate(mach_task_self(), token);
  }
  mach_port_deallocate(mach_task_self(), token); /* the notification's own reference */
  write_entry(p);
}

static void answer_connect(siberia_audio_publisher *p, connect_msg *in) {
  int reader = -1, status = SIBERIA_OK;
  mach_port_t token = in->token.name, previous = MACH_PORT_NULL;
  if (in->version != SIBERIA_AUDIO_VERSION) status = SIBERIA_ERR_VERSION;
  else {
    for (int i = 0; i < SIBERIA_AUDIO_READERS_MAX; i++) if (p->tokens[i] == MACH_PORT_NULL) { reader = i; break; }
    if (reader < 0) status = SIBERIA_ERR_FULL;
  }
  /* Tells us when this reader's token dies, by closing or by crashing. It's the only cleanup path. */
  if (status == SIBERIA_OK && mach_port_request_notification(mach_task_self(), token, MACH_NOTIFY_DEAD_NAME, 1, p->service, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) != KERN_SUCCESS) status = SIBERIA_ERR_SYSTEM;
  if (status == SIBERIA_OK) {
    reader_entry *e = &((prefix *)p->h)->readers[reader];
    atomic_store(&e->cursor, 0); atomic_store(&e->last_read_ns, 0); atomic_store(&e->read, 0); atomic_store(&e->skipped, 0); atomic_store(&e->late, 0);
    atomic_store(&e->pid, (uint32_t)in->pid);
    p->tokens[reader] = token;
    write_entry(p);
  } else mach_port_deallocate(mach_task_self(), token);

  connected_msg out;
  memset(&out, 0, sizeof out);
  out.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX;
  out.header.msgh_size = sizeof out;
  out.header.msgh_remote_port = in->header.msgh_remote_port;
  out.header.msgh_id = MSG_CONNECTED;
  out.body.msgh_descriptor_count = 1;
  out.memory.type = MACH_MSG_PORT_DESCRIPTOR;
  out.memory.disposition = MACH_MSG_TYPE_COPY_SEND;
  out.memory.name = status == SIBERIA_OK ? p->memory : MACH_PORT_NULL;
  out.status = status;
  out.reader = reader;
  out.size = p->size;
  if (mach_msg(&out.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof out, 0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) != MACH_MSG_SUCCESS) mach_msg_destroy(&out.header);
}

static void publisher_messages(void *ctx) {
  siberia_audio_publisher *p = ctx;
  any_msg m;
  while (mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, p->service, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS) {
    if (m.header.msgh_id == MSG_CONNECT && m.header.msgh_size >= sizeof(connect_msg)) answer_connect(p, &m.connect);
    else if (m.header.msgh_id == MACH_NOTIFY_DEAD_NAME) drop_reader(p, m.dead.not_port);
    else mach_msg_destroy(&m.header);
  }
}

static void signal_cancelled_publisher(void *ctx) { dispatch_semaphore_signal(((siberia_audio_publisher *)ctx)->cancelled); }

int siberia_audio_create(const char *name, const siberia_audio_format *f, siberia_audio_publisher **out) {
  static _Atomic uint32_t counter;
  siberia_audio_format fmt = { SIBERIA_AUDIO_RATE_DEFAULT, 2, SIBERIA_AUDIO_FRAMES_DEFAULT, SIBERIA_AUDIO_BLOCKS_DEFAULT };
  if (f) {
    if (f->sample_rate) fmt.sample_rate = f->sample_rate;
    if (f->channels) fmt.channels = f->channels;
    if (f->frames_per_block) fmt.frames_per_block = f->frames_per_block;
    if (f->blocks) fmt.blocks = f->blocks;
  }
  if (!out || !siberia__valid_name(name) || fmt.sample_rate < 8000 || fmt.sample_rate > 384000 || fmt.channels > SIBERIA_AUDIO_CHANNELS_MAX ||
      fmt.frames_per_block < SIBERIA_AUDIO_FRAMES_MIN || fmt.frames_per_block > SIBERIA_AUDIO_FRAMES_MAX ||
      fmt.blocks < SIBERIA_AUDIO_BLOCKS_MIN || fmt.blocks > SIBERIA_AUDIO_BLOCKS_MAX) return SIBERIA_ERR_ARGUMENT;
  siberia_audio_publisher *p = calloc(1, sizeof *p);
  if (!p) return SIBERIA_ERR_SYSTEM;
  mach_port_t task = mach_task_self();
  int status = SIBERIA_ERR_SYSTEM;
  pthread_mutex_init(&p->entry_lock, NULL);
  p->channels = fmt.channels;
  p->frames = fmt.frames_per_block;
  p->blocks = fmt.blocks;
  p->stride = (uint32_t)((sizeof(slot) + (size_t)p->frames * p->channels * sizeof(float) + CACHE_LINE - 1) / CACHE_LINE * CACHE_LINE);
  p->size = pages(sizeof(prefix) + (size_t)p->stride * p->blocks);
  memory_object_size_t size = p->size;
  if (mach_make_memory_entry_64(task, &size, 0, MAP_MEM_NAMED_CREATE | VM_PROT_DEFAULT, &p->memory, MACH_PORT_NULL) != KERN_SUCCESS) goto fail;
  if (!(p->h = map_block(p->memory, p->size))) goto fail;
  p->h->magic = MAGIC;
  p->h->version = SIBERIA_AUDIO_VERSION;
  p->h->pid = getpid();
  p->h->sample_rate = fmt.sample_rate;
  p->h->channels = p->channels;
  p->h->frames = p->frames;
  p->h->blocks = p->blocks;
  p->h->stride = p->stride;
  p->h->slots_offset = (uint32_t)sizeof(prefix);
  p->slots_offset = (uint32_t)sizeof(prefix);
  p->late_ns = late_threshold(p->frames, fmt.sample_rate);
  copy_text(p->name, name, sizeof p->name);
  copy_text(p->h->project, name, TEXT);
  default_layout(p->channels, p->h->layout);
  if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &p->service) != KERN_SUCCESS) goto fail;
  if (mach_port_insert_right(task, p->service, p->service, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) goto fail;
  snprintf(p->service_name, sizeof p->service_name, "com.cyberyak.siberia-audio.%d.%u.%llu", getpid(), atomic_fetch_add(&counter, 1), siberia_now_ns());
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  if (bootstrap_register(bootstrap_port, p->service_name, p->service) != KERN_SUCCESS) goto fail;
#pragma clang diagnostic pop
  if (siberia__entry_path(KIND, name, p->path, sizeof p->path)) goto fail;
  if ((status = siberia__claim_name(p->path, p->service_name)) != SIBERIA_OK) { p->path[0] = 0; goto fail; }
  write_entry(p);
  p->queue = dispatch_queue_create("siberia.audio", DISPATCH_QUEUE_SERIAL);
  p->cancelled = dispatch_semaphore_create(0);
  p->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, p->service, 0, p->queue);
  dispatch_set_context(p->source, p);
  dispatch_source_set_event_handler_f(p->source, publisher_messages);
  dispatch_source_set_cancel_handler_f(p->source, signal_cancelled_publisher);
  dispatch_activate(p->source);
  *out = p;
  return SIBERIA_OK;
fail:
  siberia_audio_destroy(p);
  return status;
}

void siberia_audio_destroy(siberia_audio_publisher *p) {
  if (!p) return;
  mach_port_t task = mach_task_self();
  if (p->h) atomic_store(&p->h->closed, 1);
  if (p->source) {
    dispatch_source_cancel(p->source);
    dispatch_semaphore_wait(p->cancelled, DISPATCH_TIME_FOREVER);
    dispatch_release(p->source);
    dispatch_release(p->queue);
    dispatch_release(p->cancelled);
  }
  if (p->path[0]) unlink(p->path);
  for (int i = 0; i < SIBERIA_AUDIO_READERS_MAX; i++) if (p->tokens[i]) mach_port_deallocate(task, p->tokens[i]);
  if (p->service) { mach_port_mod_refs(task, p->service, MACH_PORT_RIGHT_RECEIVE, -1); mach_port_deallocate(task, p->service); }
  unmap_block(p->h, p->size);
  if (p->memory) mach_port_deallocate(task, p->memory);
  pthread_mutex_destroy(&p->entry_lock);
  free(p);
}

/* Atomic loads and stores only. The slot is marked 0 while it is rewritten, then given its
 * sequence, and only then does head move, so a reader never trusts a half-written block. */
int siberia_audio_write(siberia_audio_publisher *p, const float *frames, uint32_t count, uint64_t time_ns) {
  if (!p || !frames || count != p->frames) return SIBERIA_ERR_ARGUMENT;
  uint64_t n = p->head + 1;
  slot *s = slot_at(p->h, p->slots_offset, p->stride, n, p->blocks);
  atomic_store_explicit(&s->seq, 0, memory_order_relaxed);
  atomic_thread_fence(memory_order_release); /* the invalidation is visible before any new sample */
  memcpy(slot_data(s), frames, (size_t)count * p->channels * sizeof(float));
  atomic_store_explicit(&s->time_ns, time_ns, memory_order_relaxed);
  atomic_store_explicit(&s->seq, n, memory_order_release);
  atomic_store_explicit(&p->h->head, n, memory_order_release);
  if (n > 1 && time_ns > p->last_time && time_ns - p->last_time > p->late_ns) atomic_store_explicit(&p->h->late, ++p->late, memory_order_relaxed);
  p->last_time = time_ns;
  p->head = n;
  return SIBERIA_OK;
}

int siberia_audio_readers(const siberia_audio_publisher *p) {
  int n = 0;
  if (p) for (int r = 0; r < SIBERIA_AUDIO_READERS_MAX; r++) n += atomic_load(&((prefix *)p->h)->readers[r].pid) != 0;
  return n;
}

void siberia_audio_publisher_stats(const siberia_audio_publisher *p, siberia_audio_publisher_counts *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!p) return;
  out->blocks_written = atomic_load(&p->h->head);
  out->late_blocks = atomic_load(&p->h->late);
  for (int i = 0; i < SIBERIA_AUDIO_READERS_MAX; i++) {
    reader_entry *e = &((prefix *)p->h)->readers[i];
    uint32_t pid = atomic_load(&e->pid);
    if (!pid) continue;
    siberia_audio_reader_counts *s =&out->reader[out->readers++];
    s->pid = pid;
    s->cursor = atomic_load(&e->cursor); s->last_read_ns = atomic_load(&e->last_read_ns);
    s->read = atomic_load(&e->read); s->skipped = atomic_load(&e->skipped); s->late = atomic_load(&e->late);
    out->read += s->read; out->skipped += s->skipped;
  }
}

/* ---- Identity: project, tag, ready and layout, as for CV banks ---- */

static void begin_edit(siberia_audio_publisher *p) { atomic_fetch_add(&p->h->generation, 1); }
static void end_edit(siberia_audio_publisher *p) { atomic_fetch_add(&p->h->generation, 1); }

/* The tag for a project: none if no other stream has it open untagged, else the lowest free number. */
static void choose_tag(const siberia_audio_publisher *p, const char *project, char *tag) {
  siberia_audio_stream_info all[64];
  int n = siberia_audio_list(all, 64), used_plain = 0;
  uint64_t used = 0; /* bit i: tag "i" taken */
  for (int i = 0; i < n; i++) {
    if (!strcmp(all[i].name, p->name) || strcmp(all[i].project, project)) continue;
    if (!all[i].tag[0]) used_plain = 1;
    else { int t = atoi(all[i].tag); char back[16]; snprintf(back, sizeof back, "%d", t); if (t > 1 && t < 64 && !strcmp(back, all[i].tag)) used |= 1ull << t; }
  }
  tag[0] = 0;
  if (!used_plain) return;
  for (int t = 2; t < 64; t++) if (!(used >> t & 1)) { snprintf(tag, TEXT, "%d", t); return; }
}

int siberia_audio_project(siberia_audio_publisher *p, const char *project, const char *tag, char *tag_out) {
  if (!p || !valid_text(project, SIBERIA_AUDIO_LABEL_MAX, 1) || !valid_text(tag, SIBERIA_AUDIO_LABEL_MAX, 0)) return SIBERIA_ERR_ARGUMENT;
  char chosen[TEXT];
  if (tag && tag[0]) copy_text(chosen, tag, TEXT);
  else choose_tag(p, project, chosen);
  begin_edit(p);
  atomic_store(&p->h->ready, 0);
  copy_text(p->h->project, project, TEXT);
  copy_text(p->h->tag, chosen, TEXT);
  end_edit(p);
  write_entry(p);
  if (tag_out) copy_text(tag_out, chosen, TEXT);
  return SIBERIA_OK;
}

void siberia_audio_ready(siberia_audio_publisher *p) {
  if (!p) return;
  begin_edit(p);
  atomic_store(&p->h->ready, 1);
  end_edit(p);
  write_entry(p);
}

int siberia_audio_layout(siberia_audio_publisher *p, const char *layout) {
  if (!p || !valid_text(layout, SIBERIA_AUDIO_LAYOUT_MAX, 0)) return SIBERIA_ERR_ARGUMENT;
  begin_edit(p);
  if (layout && layout[0]) copy_text(p->h->layout, layout, LAYOUT);
  else default_layout(p->channels, p->h->layout);
  end_edit(p);
  write_entry(p);
  return SIBERIA_OK;
}

/* ---- Reader ---- */

static void signal_cancelled_reader(void *ctx) { dispatch_semaphore_signal(((siberia_audio_reader *)ctx)->cancelled); }

static void reader_messages(void *ctx) {
  siberia_audio_reader *r = ctx;
  any_msg m;
  while (mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, r->token, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS) {
    if (m.header.msgh_id == MACH_NOTIFY_DEAD_NAME) { atomic_store(&r->dead, 1); mach_port_deallocate(mach_task_self(), m.dead.not_port); }
    else mach_msg_destroy(&m.header);
  }
}

int siberia_audio_connect(const char *name, siberia_audio_reader **out) {
  if (!out || !siberia__valid_name(name)) return SIBERIA_ERR_ARGUMENT;
  char path[1024], service[128];
  int pid, status = SIBERIA_ERR_SYSTEM;
  mach_port_t task = mach_task_self(), reply = MACH_PORT_NULL, previous = MACH_PORT_NULL;
  if (siberia__entry_path(KIND, name, path, sizeof path)) return SIBERIA_ERR_SYSTEM;
  if (siberia__read_entry(path, &pid, service, sizeof service) || !siberia__pid_alive(pid)) return SIBERIA_ERR_NOT_FOUND;
  siberia_audio_reader *r = calloc(1, sizeof *r);
  if (!r) return SIBERIA_ERR_SYSTEM;
  if (bootstrap_look_up(bootstrap_port, service, &r->service) != KERN_SUCCESS) { status = SIBERIA_ERR_NOT_FOUND; goto fail; }
  if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &r->token) != KERN_SUCCESS) goto fail;
  if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS) goto fail;

  connect_msg m;
  memset(&m, 0, sizeof m);
  m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) | MACH_MSGH_BITS_COMPLEX;
  m.header.msgh_size = sizeof m;
  m.header.msgh_remote_port = r->service;
  m.header.msgh_local_port = reply;
  m.header.msgh_id = MSG_CONNECT;
  m.body.msgh_descriptor_count = 1;
  m.token.type = MACH_MSG_PORT_DESCRIPTOR;
  m.token.disposition = MACH_MSG_TYPE_MAKE_SEND;
  m.token.name = r->token;
  m.version = SIBERIA_AUDIO_VERSION;
  m.pid = getpid();
  if (mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, MACH_PORT_NULL, 2000, MACH_PORT_NULL) != MACH_MSG_SUCCESS) { status = SIBERIA_ERR_NOT_FOUND; goto fail; }
  any_msg in;
  if (mach_msg(&in.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof in, reply, 3000, MACH_PORT_NULL) != MACH_MSG_SUCCESS) goto fail;
  if (in.header.msgh_id != MSG_CONNECTED) { mach_msg_destroy(&in.header); goto fail; }
  if (in.connected.status != SIBERIA_OK) { status = in.connected.status; mach_msg_destroy(&in.header); goto fail; }
  r->size = (size_t)in.connected.size;
  r->h = r->size >= sizeof(prefix) ? map_block(in.connected.memory.name, r->size) : NULL;
  mach_port_deallocate(task, in.connected.memory.name);
  if (!r->h) goto fail;
  if (r->h->magic != MAGIC || r->h->version != SIBERIA_AUDIO_VERSION) { status = SIBERIA_ERR_VERSION; goto fail; }
  r->frames = r->h->frames; r->channels = r->h->channels; r->blocks = r->h->blocks; r->stride = r->h->stride; r->slots_offset = r->h->slots_offset;
  /* The header is the publisher's word: hold it to the limits create enforces, so consumers can size buffers from it. */
  if (r->channels < 1 || r->channels > SIBERIA_AUDIO_CHANNELS_MAX || r->frames < SIBERIA_AUDIO_FRAMES_MIN || r->frames > SIBERIA_AUDIO_FRAMES_MAX ||
      r->blocks < SIBERIA_AUDIO_BLOCKS_MIN || r->blocks > SIBERIA_AUDIO_BLOCKS_MAX || r->h->sample_rate < 8000 || r->h->sample_rate > 384000 ||
      r->stride != (uint32_t)((sizeof(slot) + (size_t)r->frames * r->channels * sizeof(float) + CACHE_LINE - 1) / CACHE_LINE * CACHE_LINE) ||
      r->slots_offset != sizeof(prefix)) { status = SIBERIA_ERR_VERSION; goto fail; }
  if (r->slots_offset + (size_t)r->stride * r->blocks > r->size || in.connected.reader < 0 || in.connected.reader >= SIBERIA_AUDIO_READERS_MAX) goto fail;
  r->me = &((prefix *)r->h)->readers[in.connected.reader];
  r->late_ns = late_threshold(r->frames, r->h->sample_rate);

  r->cancelled = dispatch_semaphore_create(0);
  r->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, r->token, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
  dispatch_set_context(r->source, r);
  dispatch_source_set_event_handler_f(r->source, reader_messages);
  dispatch_source_set_cancel_handler_f(r->source, signal_cancelled_reader);
  dispatch_activate(r->source);
  /* Notifies us if the publisher crashes. */
  if (mach_port_request_notification(task, r->service, MACH_NOTIFY_DEAD_NAME, 1, r->token, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) != KERN_SUCCESS) atomic_store(&r->dead, 1);
  mach_port_mod_refs(task, reply, MACH_PORT_RIGHT_RECEIVE, -1);
  *out = r;
  return SIBERIA_OK;
fail:
  if (reply) mach_port_mod_refs(task, reply, MACH_PORT_RIGHT_RECEIVE, -1);
  siberia_audio_close(r);
  return status;
}

#ifdef SIBERIA_AUDIO_TEST_YIELD
/* Test only: lets a test play a publisher that writes a bad header. */
void siberia_audio_test_header(siberia_audio_publisher *p, const char *field, uint32_t value) {
  if (!strcmp(field, "channels")) p->h->channels = value;
  else if (!strcmp(field, "frames")) p->h->frames = value;
  else if (!strcmp(field, "blocks")) p->h->blocks = value;
  else if (!strcmp(field, "stride")) p->h->stride = value;
  else if (!strcmp(field, "slots_offset")) p->h->slots_offset = value;
}
#endif

void siberia_audio_close(siberia_audio_reader *r) {
  if (!r) return;
  mach_port_t task = mach_task_self();
  if (r->source) {
    dispatch_source_cancel(r->source);
    dispatch_semaphore_wait(r->cancelled, DISPATCH_TIME_FOREVER);
    dispatch_release(r->source);
    dispatch_release(r->cancelled);
  }
  if (r->token) mach_port_mod_refs(task, r->token, MACH_PORT_RIGHT_RECEIVE, -1); /* tells the publisher */
  if (r->service) mach_port_deallocate(task, r->service);
  unmap_block(r->h, r->size);
  free(r);
}

void siberia_audio_format_of(const siberia_audio_reader *r, siberia_audio_format *out) {
  if (!r || !out) return;
  out->sample_rate = r->h->sample_rate;
  out->channels = r->channels;
  out->frames_per_block = r->frames;
  out->blocks = r->blocks;
}

int siberia_audio_read(siberia_audio_reader *r, float *out, uint32_t capacity_frames, siberia_audio_block *info) {
  if (!r || !out || !info || capacity_frames < r->frames) return SIBERIA_ERR_ARGUMENT;
  if (atomic_load_explicit(&r->dead, memory_order_relaxed) || atomic_load_explicit(&r->h->closed, memory_order_relaxed)) return SIBERIA_CLOSED;
  for (int attempt = 0; attempt < RETRIES; attempt++) {
    uint64_t head = atomic_load_explicit(&r->h->head, memory_order_acquire);
    if (!r->cursor) r->cursor = head >= r->blocks ? head - r->blocks + 2 : 1; /* the oldest block that is safe to read */
    if (!r->first) r->first = r->cursor;
    if (r->cursor > head) return SIBERIA_NO_NEW_FRAME;
    /* Block head + 1 may be rewriting the slot of head + 1 - blocks, so at most blocks - 1 are safe. */
    if (head + 1 - r->cursor >= r->blocks) { r->skipped += head - r->cursor; r->cursor = head; }
    slot *s = slot_at(r->h, r->slots_offset, r->stride, r->cursor, r->blocks);
#ifndef SIBERIA_AUDIO_TEST_NO_RECHECK
    if (atomic_load_explicit(&s->seq, memory_order_acquire) != r->cursor) continue; /* overwritten: look again */
#endif
    memcpy(out, slot_data(s), (size_t)r->frames * r->channels * sizeof(float));
    TEST_YIELD();
    uint64_t time_ns = atomic_load_explicit(&s->time_ns, memory_order_relaxed);
#ifndef SIBERIA_AUDIO_TEST_NO_RECHECK
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&s->seq, memory_order_relaxed) != r->cursor) continue; /* torn: it was overwritten during the copy */
#endif
    uint64_t sequence = r->cursor++;
    info->sequence = sequence;
    info->time_ns = time_ns;
    info->frames = r->frames;
    info->skipped = r->skipped;
    if (r->last && r->last == sequence - 1 && time_ns > r->last_time && time_ns - r->last_time > r->late_ns) r->total_late++;
    r->last = sequence; r->last_time = time_ns;
    r->total_read++; r->total_skipped += r->skipped;
    r->skipped = 0;
    atomic_store_explicit(&r->me->cursor, r->cursor, memory_order_relaxed);
    atomic_store_explicit(&r->me->last_read_ns, siberia_now_ns(), memory_order_relaxed);
    atomic_store_explicit(&r->me->read, r->total_read, memory_order_relaxed);
    atomic_store_explicit(&r->me->skipped, r->total_skipped, memory_order_relaxed);
    atomic_store_explicit(&r->me->late, r->total_late, memory_order_relaxed);
    return SIBERIA_OK;
  }
  return SIBERIA_NO_NEW_FRAME;
}

int siberia_audio_reader_stream(siberia_audio_reader *r, siberia_audio_stream_info *out) {
  if (!r || !out) return SIBERIA_ERR_ARGUMENT;
  memset(out, 0, sizeof *out);
  const header *h = r->h;
  for (int i = 0; i < RETRIES; i++) {
    uint32_t g = atomic_load_explicit(&h->generation, memory_order_acquire);
    if (g & 1) { sched_yield(); continue; }
    memcpy(out->project, h->project, TEXT); memcpy(out->tag, h->tag, TEXT); memcpy(out->layout, h->layout, LAYOUT);
    out->ready = (int)atomic_load_explicit(&h->ready, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&h->generation, memory_order_relaxed) == g) break;
  }
  out->project[TEXT - 1] = out->tag[TEXT - 1] = out->layout[LAYOUT - 1] = 0;
  out->pid = h->pid;
  out->sample_rate = h->sample_rate; out->channels = r->channels; out->frames_per_block = r->frames; out->blocks = r->blocks;
  out->readers = count_readers(h);
  out->blocks_written = atomic_load(&h->head);
  out->late_blocks = atomic_load(&h->late);
  return SIBERIA_OK;
}

int siberia_audio_stats(const siberia_audio_reader *r, siberia_audio_counts *out) {
  if (!r || !out) return SIBERIA_ERR_ARGUMENT;
  uint64_t head = atomic_load(&r->h->head);
  out->read = r->total_read;
  out->skipped = r->total_skipped;
  out->late = r->total_late;
  out->first_sequence = r->first;
  out->last_sequence = r->last;
  out->published = r->first && head >= r->first ? head - r->first + 1 : 0;
  return SIBERIA_OK;
}
