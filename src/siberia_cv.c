/* Siberia CV. Design: docs/cv.md. Layout and rules are in the comments below. */
#include "siberia_cv.h"
#include "internal.h"
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/notify.h>
#include <sched.h>
#include <servers/bootstrap.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KIND "siberia-cv"
#define MAGIC 0x56434253u /* "SBCV" */
#define MSG_CONNECT 0x53430001
#define MSG_CONNECTED 0x53430002
#define CACHE_LINE 128
#define TEXT (SIBERIA_CV_LABEL_MAX + 1)
#define USED 1u
#define SHARED 2u
#define RELAYED 4u
#define MASK_WORDS (SIBERIA_CV_MAX / 64)
#define RETRIES 100000

/* The catalogue and the header's text change only while generation is odd, and readers copy
 * them, then check generation again: the same recheck as a frame claim. */
typedef struct {
  uint32_t magic, version;
  _Atomic uint32_t closed;
  _Atomic uint32_t ready;
  _Atomic uint32_t generation;
  _Atomic uint32_t count; /* entries in use or once used, from index 0 */
  int32_t pid;
  char project[TEXT];
  char tag[TEXT];
} header;

typedef struct {
  char key[SIBERIA_CV_KEY_MAX + 1];
  char label[TEXT];
  _Atomic uint32_t flags; /* read alone by siberia_cv_read, so it is atomic */
  uint8_t group;          /* 0 for none, else index + 1 */
  uint8_t range, kind, unused;
  uint32_t rate_milli;
  uint8_t pad[20];
} entry;

typedef struct {
  char label[TEXT];
  char type[TEXT];
} group;

/* state is sequence << 32 | float bits, so one load gives a value and its sequence together. */
typedef struct {
  _Atomic uint64_t state;
  _Atomic uint64_t time_ns;
  _Atomic uint32_t edges;
  uint32_t pad[3];
} value;

typedef struct {
  _Alignas(CACHE_LINE) _Atomic uint32_t pid; /* 0: free */
  _Atomic uint64_t mask[MASK_WORDS];         /* the CVs this reader uses */
} reader_entry;

typedef struct {
  _Alignas(CACHE_LINE) header h;
  _Alignas(CACHE_LINE) entry entries[SIBERIA_CV_MAX];
  group groups[SIBERIA_CV_GROUPS_MAX];
  _Alignas(CACHE_LINE) value values[SIBERIA_CV_MAX];
  reader_entry readers[SIBERIA_CV_READERS_MAX];
} block;

_Static_assert(sizeof(entry) == 128, "an entry is 128 bytes");
_Static_assert(sizeof(value) == 32, "a value is 32 bytes");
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
} connected_msg;

typedef union {
  mach_msg_header_t header;
  connect_msg connect;
  connected_msg connected;
  mach_dead_name_notification_t dead;
  char space[sizeof(connected_msg) + 256];
} any_msg;

struct siberia_cv_bank {
  block *b;
  mach_port_t memory, service;
  dispatch_queue_t queue;
  dispatch_source_t source;
  dispatch_semaphore_t cancelled;
  mach_port_t tokens[SIBERIA_CV_READERS_MAX]; /* touched only on the queue */
  uint8_t range[SIBERIA_CV_MAX], kind[SIBERIA_CV_MAX];
  char name[SIBERIA_NAME_MAX + 1];
  char service_name[128];
  char path[1024];
};

struct siberia_cv_reader {
  block *b;
  mach_port_t service, token;
  dispatch_source_t source;
  dispatch_semaphore_t cancelled;
  reader_entry *me;
  _Atomic uint32_t dead;
  char name[SIBERIA_NAME_MAX + 1];
};

static size_t block_size(void) { return (sizeof(block) + vm_page_size - 1) / vm_page_size * vm_page_size; }

static block *map_block(mach_port_t memory) {
  mach_vm_address_t addr = 0;
  kern_return_t k = mach_vm_map(mach_task_self(), &addr, block_size(), 0, VM_FLAGS_ANYWHERE, memory, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE);
  return k == KERN_SUCCESS ? (block *)addr : NULL;
}

static void unmap_block(block *b) { if (b) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)b, block_size()); }

static void copy_text(char *dst, const char *src, size_t size) {
  size_t n = src ? strnlen(src, size - 1) : 0;
  memcpy(dst, src ? src : "", n);
  memset(dst + n, 0, size - n);
}

static int valid_text(const char *s, size_t max, int required) {
  if (!s) return !required;
  size_t n = strnlen(s, max + 1);
  return n <= max && (n > 0 || !required);
}

#ifdef SIBERIA_CV_TEST_YIELD
#define TEST_YIELD() sched_yield() /* widens the race the generation recheck exists to catch */
#else
#define TEST_YIELD() ((void)0)
#endif

/* ---- Catalogue edits: generation odd while they happen ---- */

static void begin_edit(siberia_cv_bank *k) { atomic_fetch_add(&k->b->h.generation, 1); }
static void end_edit(siberia_cv_bank *k) { atomic_fetch_add(&k->b->h.generation, 1); }

/* A reader's side of the recheck. Returns the generation to copy under, or waits out an edit. */
static uint32_t read_begin(const block *b) {
  for (int i = 0;; i++) {
    uint32_t g = atomic_load_explicit(&b->h.generation, memory_order_acquire);
#ifdef SIBERIA_CV_TEST_NO_RECHECK
    return g;
#endif
    if (!(g & 1) || i >= RETRIES) return g;
    sched_yield();
  }
}
static int read_retry(const block *b, uint32_t g) {
#ifdef SIBERIA_CV_TEST_NO_RECHECK
  (void)b; (void)g;
  return 0;
#else
  atomic_thread_fence(memory_order_acquire);
  uint32_t now = atomic_load_explicit(&b->h.generation, memory_order_relaxed);
  return (g & 1) || now != g;
#endif
}

/* ---- The registry entry: "<pid> <service>\n<ready>\n<project>\n<tag>\n" ---- */

static void write_entry(siberia_cv_bank *k) {
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.%d.tmp", k->path, getpid());
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  fprintf(f, "%d %s\n%u\n%s\n%s\n", getpid(), k->service_name, atomic_load(&k->b->h.ready), k->b->h.project, k->b->h.tag);
  fclose(f);
  if (rename(tmp, k->path)) unlink(tmp); /* atomic, so a reader sees the old file or the new one */
}

static void chomp(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0; }

static int read_info(const char *path, const char *name, siberia_cv_bank_info *out) {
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
  fclose(f);
  return ok ? 0 : -1;
}

int siberia_cv_list(siberia_cv_bank_info *out, int max) {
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

static void drop_reader(siberia_cv_bank *k, mach_port_t token) {
  for (int i = 0; i < SIBERIA_CV_READERS_MAX; i++) {
    if (k->tokens[i] != token) continue;
    reader_entry *r = &k->b->readers[i];
    for (int w = 0; w < MASK_WORDS; w++) atomic_store(&r->mask[w], 0);
    atomic_store(&r->pid, 0);
    k->tokens[i] = MACH_PORT_NULL;
    mach_port_deallocate(mach_task_self(), token);
  }
  mach_port_deallocate(mach_task_self(), token); /* the notification's own reference */
}

static void answer_connect(siberia_cv_bank *k, connect_msg *in) {
  int reader = -1, status = SIBERIA_OK;
  mach_port_t token = in->token.name, previous = MACH_PORT_NULL;
  if (in->version != SIBERIA_CV_VERSION) status = SIBERIA_ERR_VERSION;
  else {
    for (int i = 0; i < SIBERIA_CV_READERS_MAX; i++) if (k->tokens[i] == MACH_PORT_NULL) { reader = i; break; }
    if (reader < 0) status = SIBERIA_ERR_FULL;
  }
  /* Tells us when this reader's token dies, by closing or by crashing. It's the only cleanup path. */
  if (status == SIBERIA_OK && mach_port_request_notification(mach_task_self(), token, MACH_NOTIFY_DEAD_NAME, 1, k->service, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) != KERN_SUCCESS) status = SIBERIA_ERR_SYSTEM;
  if (status == SIBERIA_OK) {
    reader_entry *r = &k->b->readers[reader];
    for (int w = 0; w < MASK_WORDS; w++) atomic_store(&r->mask[w], 0);
    atomic_store(&r->pid, (uint32_t)in->pid);
    k->tokens[reader] = token;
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
  out.memory.name = status == SIBERIA_OK ? k->memory : MACH_PORT_NULL;
  out.status = status;
  out.reader = reader;
  if (mach_msg(&out.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof out, 0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) != MACH_MSG_SUCCESS) mach_msg_destroy(&out.header);
}

static void bank_messages(void *ctx) {
  siberia_cv_bank *k = ctx;
  any_msg m;
  while (mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, k->service, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS) {
    if (m.header.msgh_id == MSG_CONNECT && m.header.msgh_size >= sizeof(connect_msg)) answer_connect(k, &m.connect);
    else if (m.header.msgh_id == MACH_NOTIFY_DEAD_NAME) drop_reader(k, m.dead.not_port);
    else mach_msg_destroy(&m.header);
  }
}

static void signal_cancelled_bank(void *ctx) { dispatch_semaphore_signal(((siberia_cv_bank *)ctx)->cancelled); }

int siberia_cv_bank_create(const char *name, siberia_cv_bank **out) {
  static _Atomic uint32_t counter;
  if (!out || !siberia__valid_name(name)) return SIBERIA_ERR_ARGUMENT;
  siberia_cv_bank *k = calloc(1, sizeof *k);
  if (!k) return SIBERIA_ERR_SYSTEM;
  mach_port_t task = mach_task_self();
  memory_object_size_t size = block_size();
  int status = SIBERIA_ERR_SYSTEM;
  copy_text(k->name, name, sizeof k->name);
  if (mach_make_memory_entry_64(task, &size, 0, MAP_MEM_NAMED_CREATE | VM_PROT_DEFAULT, &k->memory, MACH_PORT_NULL) != KERN_SUCCESS) goto fail;
  if (!(k->b = map_block(k->memory))) goto fail;
  k->b->h.magic = MAGIC;
  k->b->h.version = SIBERIA_CV_VERSION;
  k->b->h.pid = getpid();
  copy_text(k->b->h.project, name, TEXT);
  atomic_store(&k->b->h.ready, 1);
  if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &k->service) != KERN_SUCCESS) goto fail;
  if (mach_port_insert_right(task, k->service, k->service, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) goto fail;
  snprintf(k->service_name, sizeof k->service_name, "com.cyberyak.siberia-cv.%d.%u.%llu", getpid(), atomic_fetch_add(&counter, 1), siberia_now_ns());
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  if (bootstrap_register(bootstrap_port, k->service_name, k->service) != KERN_SUCCESS) goto fail;
#pragma clang diagnostic pop
  if (siberia__entry_path(KIND, name, k->path, sizeof k->path)) goto fail;
  if ((status = siberia__claim_name(k->path, k->service_name)) != SIBERIA_OK) { k->path[0] = 0; goto fail; }
  write_entry(k);
  k->queue = dispatch_queue_create("siberia.cv", DISPATCH_QUEUE_SERIAL);
  k->cancelled = dispatch_semaphore_create(0);
  k->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, k->service, 0, k->queue);
  dispatch_set_context(k->source, k);
  dispatch_source_set_event_handler_f(k->source, bank_messages);
  dispatch_source_set_cancel_handler_f(k->source, signal_cancelled_bank);
  dispatch_activate(k->source);
  *out = k;
  return SIBERIA_OK;
fail:
  siberia_cv_bank_destroy(k);
  return status;
}

void siberia_cv_bank_destroy(siberia_cv_bank *k) {
  if (!k) return;
  mach_port_t task = mach_task_self();
  if (k->b) atomic_store(&k->b->h.closed, 1);
  if (k->source) {
    dispatch_source_cancel(k->source);
    dispatch_semaphore_wait(k->cancelled, DISPATCH_TIME_FOREVER);
    dispatch_release(k->source);
    dispatch_release(k->queue);
    dispatch_release(k->cancelled);
  }
  if (k->path[0]) unlink(k->path);
  for (int i = 0; i < SIBERIA_CV_READERS_MAX; i++) if (k->tokens[i]) mach_port_deallocate(task, k->tokens[i]);
  if (k->service) { mach_port_mod_refs(task, k->service, MACH_PORT_RIGHT_RECEIVE, -1); mach_port_deallocate(task, k->service); }
  unmap_block(k->b);
  if (k->memory) mach_port_deallocate(task, k->memory);
  free(k);
}

/* The tag for a project: none if no other bank has it open untagged, else the lowest free number. */
static void choose_tag(const siberia_cv_bank *k, const char *project, char *tag) {
  siberia_cv_bank_info banks[64];
  int n = siberia_cv_list(banks, 64), used_plain = 0;
  uint64_t used = 0; /* bit i: tag "i" taken */
  for (int i = 0; i < n; i++) {
    if (!strcmp(banks[i].name, k->name) || strcmp(banks[i].project, project)) continue;
    if (!banks[i].tag[0]) used_plain = 1;
    else { int t = atoi(banks[i].tag); char back[16]; snprintf(back, sizeof back, "%d", t); if (t > 1 && t < 64 && !strcmp(back, banks[i].tag)) used |= 1ull << t; }
  }
  tag[0] = 0;
  if (!used_plain) return;
  for (int t = 2; t < 64; t++) if (!(used >> t & 1)) { snprintf(tag, TEXT, "%d", t); return; }
}

int siberia_cv_bank_project(siberia_cv_bank *k, const char *project, const char *tag, char *tag_out) {
  if (!k || !valid_text(project, SIBERIA_CV_LABEL_MAX, 1) || !valid_text(tag, SIBERIA_CV_LABEL_MAX, 0)) return SIBERIA_ERR_ARGUMENT;
  char chosen[TEXT];
  if (tag && tag[0]) copy_text(chosen, tag, TEXT);
  else choose_tag(k, project, chosen);
  begin_edit(k);
  atomic_store(&k->b->h.ready, 0);
  copy_text(k->b->h.project, project, TEXT);
  TEST_YIELD();
  copy_text(k->b->h.tag, chosen, TEXT);
  end_edit(k);
  write_entry(k);
  if (tag_out) copy_text(tag_out, chosen, TEXT);
  return SIBERIA_OK;
}

void siberia_cv_bank_ready(siberia_cv_bank *k) {
  if (!k) return;
  begin_edit(k);
  atomic_store(&k->b->h.ready, 1);
  end_edit(k);
  write_entry(k);
}

static int find_key(const block *b, const char *key) {
  uint32_t n = atomic_load(&b->h.count);
  if (n > SIBERIA_CV_MAX) n = SIBERIA_CV_MAX; /* a reader must not trust the shared counter */
  for (uint32_t i = 0; i < n; i++) if ((atomic_load(&b->entries[i].flags) & USED) && !strncmp(b->entries[i].key, key, SIBERIA_CV_KEY_MAX + 1)) return (int)i;
  return SIBERIA_ERR_NOT_FOUND;
}

/* A group with this label and type, or a free one. Only called during an edit. */
static int find_group(siberia_cv_bank *k, const char *label, const char *type) {
  block *b = k->b;
  if (!label || !label[0]) return 0;
  int free_slot = -1;
  for (int g = 0; g < SIBERIA_CV_GROUPS_MAX; g++) {
    if (!b->groups[g].label[0]) { if (free_slot < 0) free_slot = g; continue; }
    if (!strcmp(b->groups[g].label, label) && !strcmp(b->groups[g].type, type ? type : "")) return g + 1;
  }
  if (free_slot < 0) { /* reclaim groups no CV uses any more */
    uint8_t refs[SIBERIA_CV_GROUPS_MAX] = { 0 };
    uint32_t n = atomic_load(&b->h.count);
    for (uint32_t i = 0; i < n; i++) if ((atomic_load(&b->entries[i].flags) & USED) && b->entries[i].group) refs[b->entries[i].group - 1] = 1;
    for (int g = 0; g < SIBERIA_CV_GROUPS_MAX; g++) if (!refs[g]) { b->groups[g].label[0] = 0; if (free_slot < 0) free_slot = g; }
  }
  if (free_slot < 0) return -1;
  copy_text(b->groups[free_slot].label, label, TEXT);
  copy_text(b->groups[free_slot].type, type, TEXT);
  return free_slot + 1;
}

/* Whether a CV already has these details, so adding it again would change nothing. */
static int same_details(const block *b, int i, const siberia_cv_info *info) {
  const entry *e = &b->entries[i];
  uint32_t want = USED | (info->shared ? SHARED : 0) | (info->relayed ? RELAYED : 0);
  const char *group = e->group ? b->groups[e->group - 1].label : "", *type = e->group ? b->groups[e->group - 1].type : "";
  return atomic_load(&e->flags) == want && !strcmp(e->label, info->label) && e->range == info->range && e->kind == info->kind && e->rate_milli == info->rate_milli &&
         !strcmp(group, info->group) && !strcmp(type, info->group[0] ? info->group_type : "");
}

int siberia_cv_add(siberia_cv_bank *k, const siberia_cv_info *info) {
  if (!k || !info || !valid_text(info->key, SIBERIA_CV_KEY_MAX, 1) || !valid_text(info->label, SIBERIA_CV_LABEL_MAX, 0)) return SIBERIA_ERR_ARGUMENT;
  if (!valid_text(info->group, SIBERIA_CV_LABEL_MAX, 0) || !valid_text(info->group_type, SIBERIA_CV_LABEL_MAX, 0)) return SIBERIA_ERR_ARGUMENT;
  if (info->range > SIBERIA_CV_BIPOLAR || info->kind > SIBERIA_CV_TRIGGER) return SIBERIA_ERR_ARGUMENT;
  block *b = k->b;
  int i = find_key(b, info->key), fresh = i < 0;
  uint32_t n = atomic_load(&b->h.count);
  if (fresh && n < SIBERIA_CV_MAX) i = (int)n; /* new slots first, so a removed one isn't reused at once */
  else if (fresh) for (uint32_t j = 0; j < n && i < 0; j++) if (!(atomic_load(&b->entries[j].flags) & USED)) i = (int)j;
  if (i < 0) return SIBERIA_ERR_FULL;
  if (!fresh && same_details(b, i, info)) return i; /* nothing to tell readers */
  begin_edit(k);
  int g = find_group(k, info->group, info->group_type);
  if (g < 0) { end_edit(k); return SIBERIA_ERR_FULL; }
  entry *e = &b->entries[i];
  copy_text(e->key, info->key, sizeof e->key);
  copy_text(e->label, info->label, sizeof e->label);
  TEST_YIELD();
  e->group = (uint8_t)g;
  e->range = info->range;
  e->kind = info->kind;
  e->rate_milli = info->rate_milli;
  k->range[i] = info->range;
  k->kind[i] = info->kind;
  if (fresh) { /* starts at zero, keeping its sequence rising so no reader mistakes it for old */
    value *v = &b->values[i];
    uint64_t old = atomic_load_explicit(&v->state, memory_order_relaxed);
    float zero = 0;
    uint32_t bits;
    memcpy(&bits, &zero, 4);
    atomic_store_explicit(&v->state, (old & 0xffffffff00000000ull) | bits, memory_order_relaxed);
  }
  atomic_store(&e->flags, USED | (info->shared ? SHARED : 0) | (info->relayed ? RELAYED : 0));
  if ((uint32_t)i >= n) atomic_store(&b->h.count, (uint32_t)i + 1);
  end_edit(k);
  return i;
}

static int live_index(const siberia_cv_bank *k, int index) {
  return k && index >= 0 && (uint32_t)index < atomic_load(&k->b->h.count) && (atomic_load(&k->b->entries[index].flags) & USED);
}

int siberia_cv_remove(siberia_cv_bank *k, int index) {
  if (!live_index(k, index)) return SIBERIA_ERR_ARGUMENT;
  begin_edit(k);
  atomic_store(&k->b->entries[index].flags, 0);
  end_edit(k);
  return SIBERIA_OK;
}

int siberia_cv_set_shared(siberia_cv_bank *k, int index, int shared) {
  if (!live_index(k, index)) return SIBERIA_ERR_ARGUMENT;
  begin_edit(k);
  uint32_t f = atomic_load(&k->b->entries[index].flags);
  atomic_store(&k->b->entries[index].flags, shared ? f | SHARED : f & ~SHARED);
  end_edit(k);
  return SIBERIA_OK;
}

static float bits_float(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }

void siberia_cv_write(siberia_cv_bank *k, int index, float x, uint64_t time_ns) {
  if (!k || index < 0 || index >= SIBERIA_CV_MAX) return;
  float lo = k->range[index] == SIBERIA_CV_BIPOLAR ? -1.0f : 0.0f;
  if (!(x >= lo)) x = lo; /* NaN lands here too */
  if (x > 1) x = 1;
  value *v = &k->b->values[index];
  uint64_t old = atomic_load_explicit(&v->state, memory_order_relaxed); /* only this thread writes it */
  uint32_t seq = (uint32_t)(old >> 32) + 1, bits;
  if (!seq) seq = 1;
  memcpy(&bits, &x, 4);
  if (k->kind[index] != SIBERIA_CV_CONTINUOUS && bits_float((uint32_t)old) < 0.5f && x >= 0.5f) atomic_fetch_add_explicit(&v->edges, 1, memory_order_relaxed);
  atomic_store_explicit(&v->time_ns, time_ns, memory_order_relaxed);
  atomic_store_explicit(&v->state, (uint64_t)seq << 32 | bits, memory_order_release);
}

void siberia_cv_write_many(siberia_cv_bank *k, int first, const float *values, int count, uint64_t time_ns) {
  if (!values) return;
  for (int i = 0; i < count; i++) siberia_cv_write(k, first + i, values[i], time_ns);
}

void siberia_cv_edge(siberia_cv_bank *k, int index) {
  if (!k || index < 0 || index >= SIBERIA_CV_MAX) return;
  value *v = &k->b->values[index];
  atomic_fetch_add_explicit(&v->edges, 1, memory_order_relaxed);
  uint64_t old = atomic_load_explicit(&v->state, memory_order_relaxed);
  uint32_t seq = (uint32_t)(old >> 32) + 1;
  if (!seq) seq = 1;
  atomic_store_explicit(&v->time_ns, siberia_now_ns(), memory_order_relaxed);
  atomic_store_explicit(&v->state, (uint64_t)seq << 32 | (old & 0xffffffffu), memory_order_release); /* so readers see something new */
}

int siberia_cv_wanted(const siberia_cv_bank *k, int index) {
  if (!k || index < 0 || index >= SIBERIA_CV_MAX) return 0;
  for (int r = 0; r < SIBERIA_CV_READERS_MAX; r++) {
    const reader_entry *e = &k->b->readers[r];
    if (atomic_load_explicit(&e->pid, memory_order_acquire) && (atomic_load_explicit(&e->mask[index / 64], memory_order_relaxed) >> (index % 64) & 1)) return 1;
  }
  return 0;
}

int siberia_cv_readers(const siberia_cv_bank *k) {
  int n = 0;
  if (k) for (int r = 0; r < SIBERIA_CV_READERS_MAX; r++) n += atomic_load(&k->b->readers[r].pid) != 0;
  return n;
}

/* ---- Reader ---- */

static void signal_cancelled_reader(void *ctx) { dispatch_semaphore_signal(((siberia_cv_reader *)ctx)->cancelled); }

static void reader_messages(void *ctx) {
  siberia_cv_reader *r = ctx;
  any_msg m;
  while (mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, r->token, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS) {
    if (m.header.msgh_id == MACH_NOTIFY_DEAD_NAME) { atomic_store(&r->dead, 1); mach_port_deallocate(mach_task_self(), m.dead.not_port); }
    else mach_msg_destroy(&m.header);
  }
}

int siberia_cv_connect(const char *name, siberia_cv_reader **out) {
  if (!out || !siberia__valid_name(name)) return SIBERIA_ERR_ARGUMENT;
  char path[1024], service[128];
  int pid, status = SIBERIA_ERR_SYSTEM;
  mach_port_t task = mach_task_self(), reply = MACH_PORT_NULL, previous = MACH_PORT_NULL;
  if (siberia__entry_path(KIND, name, path, sizeof path)) return SIBERIA_ERR_SYSTEM;
  if (siberia__read_entry(path, &pid, service, sizeof service) || !siberia__pid_alive(pid)) return SIBERIA_ERR_NOT_FOUND;
  siberia_cv_reader *r = calloc(1, sizeof *r);
  if (!r) return SIBERIA_ERR_SYSTEM;
  copy_text(r->name, name, sizeof r->name);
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
  m.version = SIBERIA_CV_VERSION;
  m.pid = getpid();
  if (mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, MACH_PORT_NULL, 2000, MACH_PORT_NULL) != MACH_MSG_SUCCESS) { status = SIBERIA_ERR_NOT_FOUND; goto fail; }
  any_msg in;
  if (mach_msg(&in.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof in, reply, 3000, MACH_PORT_NULL) != MACH_MSG_SUCCESS) goto fail;
  if (in.header.msgh_id != MSG_CONNECTED) { mach_msg_destroy(&in.header); goto fail; }
  if (in.connected.status != SIBERIA_OK) { status = in.connected.status; mach_msg_destroy(&in.header); goto fail; }
  r->b = map_block(in.connected.memory.name);
  mach_port_deallocate(task, in.connected.memory.name);
  if (!r->b) goto fail;
  if (r->b->h.magic != MAGIC || r->b->h.version != SIBERIA_CV_VERSION) { status = SIBERIA_ERR_VERSION; goto fail; }
  if (in.connected.reader < 0 || in.connected.reader >= SIBERIA_CV_READERS_MAX) goto fail;
  r->me = &r->b->readers[in.connected.reader];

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
  siberia_cv_close(r);
  return status;
}

void siberia_cv_close(siberia_cv_reader *r) {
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
  unmap_block(r->b);
  free(r);
}

static int gone(const siberia_cv_reader *r) {
  return atomic_load_explicit(&r->dead, memory_order_relaxed) || atomic_load_explicit(&r->b->h.closed, memory_order_relaxed);
}

void siberia_cv_reader_bank(siberia_cv_reader *r, siberia_cv_bank_info *out) {
  if (!r || !out) return;
  memset(out, 0, sizeof *out);
  copy_text(out->name, r->name, sizeof out->name);
  out->pid = r->b->h.pid;
  for (int i = 0; i < RETRIES; i++) {
    uint32_t g = read_begin(r->b);
    memcpy(out->project, r->b->h.project, TEXT);
    memcpy(out->tag, r->b->h.tag, TEXT);
    out->ready = (int)atomic_load_explicit(&r->b->h.ready, memory_order_relaxed);
    if (!read_retry(r->b, g)) break;
  }
  out->project[TEXT - 1] = out->tag[TEXT - 1] = 0;
}

uint32_t siberia_cv_generation(const siberia_cv_reader *r) { return r ? atomic_load_explicit(&r->b->h.generation, memory_order_acquire) : 0; }

int siberia_cv_catalogue(siberia_cv_reader *r, siberia_cv_info *out, int max, uint32_t *generation) {
  if (!r || (!out && max > 0)) return SIBERIA_ERR_ARGUMENT;
  if (gone(r)) return SIBERIA_CLOSED;
  const block *b = r->b;
  for (int attempt = 0; attempt < RETRIES; attempt++) {
    uint32_t g = read_begin(b), n = atomic_load_explicit(&b->h.count, memory_order_relaxed);
    int got = 0;
    if (n > SIBERIA_CV_MAX) n = SIBERIA_CV_MAX;
    for (uint32_t i = 0; i < n; i++) {
      const entry *e = &b->entries[i];
      uint32_t flags = atomic_load_explicit(&e->flags, memory_order_relaxed);
      if (!(flags & USED)) continue;
      if (got >= max) continue;
      siberia_cv_info *o = &out[got++];
      memcpy(o->key, e->key, sizeof o->key);
      memcpy(o->label, e->label, sizeof o->label);
      uint8_t gi = e->group;
      if (gi && gi <= SIBERIA_CV_GROUPS_MAX) { memcpy(o->group, b->groups[gi - 1].label, TEXT); memcpy(o->group_type, b->groups[gi - 1].type, TEXT); }
      else o->group[0] = o->group_type[0] = 0;
      o->key[SIBERIA_CV_KEY_MAX] = o->label[SIBERIA_CV_LABEL_MAX] = o->group[SIBERIA_CV_LABEL_MAX] = o->group_type[SIBERIA_CV_LABEL_MAX] = 0;
      o->range = e->range;
      o->kind = e->kind;
      o->shared = (flags & SHARED) != 0;
      o->relayed = (flags & RELAYED) != 0;
      o->rate_milli = e->rate_milli;
      o->index = (int32_t)i;
    }
    if (read_retry(b, g)) { sched_yield(); continue; }
    /* Drop wanted bits for CVs that have gone, so a reused slot isn't counted as wanted. */
    for (uint32_t i = 0; i < SIBERIA_CV_MAX; i++)
      if (i >= n || !(atomic_load_explicit(&b->entries[i].flags, memory_order_relaxed) & USED)) atomic_fetch_and_explicit(&r->me->mask[i / 64], ~(1ull << (i % 64)), memory_order_relaxed);
    if (generation) *generation = g;
    return got;
  }
  return SIBERIA_BUSY;
}

int siberia_cv_find(siberia_cv_reader *r, const char *key) {
  if (!r || !key) return SIBERIA_ERR_ARGUMENT;
  for (int attempt = 0; attempt < RETRIES; attempt++) {
    uint32_t g = read_begin(r->b);
    int found = find_key(r->b, key);
    if (!read_retry(r->b, g)) return found;
    sched_yield();
  }
  return SIBERIA_ERR_NOT_FOUND;
}

static void sample(const value *v, siberia_cv_sample *out) {
  uint64_t s = atomic_load_explicit(&v->state, memory_order_acquire);
  out->value = bits_float((uint32_t)s);
  out->sequence = (uint32_t)(s >> 32);
  out->edges = atomic_load_explicit(&v->edges, memory_order_relaxed);
  out->time_ns = atomic_load_explicit(&v->time_ns, memory_order_relaxed);
}

int siberia_cv_read(siberia_cv_reader *r, int index, uint32_t last_sequence, siberia_cv_sample *out) {
  if (!r || !out || index < 0 || index >= SIBERIA_CV_MAX) return SIBERIA_ERR_ARGUMENT;
  if (gone(r)) return SIBERIA_CLOSED;
  uint32_t flags = atomic_load_explicit(&r->b->entries[index].flags, memory_order_acquire);
  if ((uint32_t)index >= atomic_load_explicit(&r->b->h.count, memory_order_relaxed) || (flags & (USED | SHARED)) != (USED | SHARED)) return SIBERIA_ERR_NOT_FOUND;
  sample(&r->b->values[index], out);
  return out->sequence == last_sequence ? SIBERIA_NO_NEW_FRAME : SIBERIA_OK;
}

int siberia_cv_read_all(siberia_cv_reader *r, siberia_cv_sample *out, int max) {
  if (!r || (!out && max > 0)) return SIBERIA_ERR_ARGUMENT;
  if (gone(r)) return SIBERIA_CLOSED;
  int n = (int)atomic_load_explicit(&r->b->h.count, memory_order_relaxed);
  if (n < 0 || n > SIBERIA_CV_MAX) n = SIBERIA_CV_MAX; /* the shared counter is untrusted */
  if (n > max) n = max;
  for (int i = 0; i < n; i++) {
    uint32_t flags = atomic_load_explicit(&r->b->entries[i].flags, memory_order_acquire);
    if ((flags & (USED | SHARED)) == (USED | SHARED)) sample(&r->b->values[i], &out[i]);
    else memset(&out[i], 0, sizeof out[i]);
  }
  return n;
}

void siberia_cv_want(siberia_cv_reader *r, int index, int wanted) {
  if (!r || index < 0 || index >= SIBERIA_CV_MAX) return;
  uint64_t bit = 1ull << (index % 64);
  if (wanted) atomic_fetch_or_explicit(&r->me->mask[index / 64], bit, memory_order_relaxed);
  else atomic_fetch_and_explicit(&r->me->mask[index / 64], ~bit, memory_order_relaxed);
}
