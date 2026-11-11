/* Siberia Bus reference library. See include/siberia_bus.h and docs/bus-spec.md. */
#include "siberia_bus.h"
#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "siberia_bus_shm.h"
#include "siberia_map.c" /* the MAP codec lives in libsiberia too; one copy here keeps the bus library standalone */

#define MAX_PEERS 32
#define MAX_PARAMS 128
#define MAX_SUBS 16
#define MAX_SCHED 64
#define MAX_PENDING 16
#define EVQ 256
#define MAX_LSTATE 32
#define MAX_RSTATE 128
#define MAX_RSTATE_PER_SENDER 16
#define MAX_PREFIX 16
#define STATE_REFRESH_NS 3000000000ull
#define STATE_JOIN_DELAY_NS 250000000ull
#define MAX_PAYLOAD (SBUS_MAX_MSG - SBUS_HEADER)
#define PEER_TIMEOUT_NS 3500000000ull
#define MASTER_TIMEOUT_NS 500000000ull
#define CAND_TIMEOUT_NS 2000000000ull

uint64_t sbus_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* ---- byte writer and reader ---- */
typedef struct { uint8_t *p; size_t n, cap; int err; } W;
typedef struct { const uint8_t *p; size_t n, i; int err; } R;
static void w_le(W *w, uint64_t v, int bytes) {
  if (w->n + (size_t)bytes > w->cap) { w->err = 1; return; }
  for (int k = 0; k < bytes; k++) w->p[w->n++] = (uint8_t)(v >> (8 * k));
}
static void w_u8(W *w, unsigned v) { w_le(w, v, 1); }
static void w_u16(W *w, unsigned v) { w_le(w, v, 2); }
static void w_u32(W *w, uint32_t v) { w_le(w, v, 4); }
static void w_u64(W *w, uint64_t v) { w_le(w, v, 8); }
static void w_f32(W *w, float f) { uint32_t v; memcpy(&v, &f, 4); w_u32(w, v); }
static void w_f64(W *w, double f) { uint64_t v; memcpy(&v, &f, 8); w_u64(w, v); }
static void w_bytes(W *w, const void *d, size_t n) { if (w->n + n > w->cap) { w->err = 1; return; } memcpy(w->p + w->n, d, n); w->n += n; }
static void w_str(W *w, const char *s, size_t max) {
  size_t n = s ? strlen(s) : 0; if (n > max) n = max;
  w_u8(w, (unsigned)n); w_bytes(w, s, n);
}
static uint64_t r_le(R *r, int bytes) {
  if (r->i + (size_t)bytes > r->n) { r->err = 1; return 0; }
  uint64_t v = 0; for (int k = 0; k < bytes; k++) v |= (uint64_t)r->p[r->i++] << (8 * k);
  return v;
}
static unsigned r_u8(R *r) { return (unsigned)r_le(r, 1); }
static unsigned r_u16(R *r) { return (unsigned)r_le(r, 2); }
static uint32_t r_u32(R *r) { return (uint32_t)r_le(r, 4); }
static uint64_t r_u64(R *r) { return r_le(r, 8); }
static float r_f32(R *r) { uint32_t v = r_u32(r); float f; memcpy(&f, &v, 4); return f; }
static double r_f64(R *r) { uint64_t v = r_u64(r); double f; memcpy(&f, &v, 8); return f; }
static void r_str(R *r, char *out, size_t outsz) {
  unsigned n = r_u8(r);
  if (r->err || r->i + n > r->n) { r->err = 1; out[0] = 0; return; }
  size_t c = n < outsz - 1 ? n : outsz - 1;
  memcpy(out, r->p + r->i, c); out[c] = 0; r->i += n;
}
/* After the known fields a shorter payload takes defaults, so a missing tail is not an error. */
static int r_more(const R *r) { return !r->err && r->i < r->n; }

/* ---- internal state ---- */
typedef struct { int64_t off, rtt; } tsample;
typedef struct { char key[48]; uint16_t index; uint8_t kind, flags; float min, max, def, value; int has_value; } rparam;
typedef struct {
  int used;
  sbus_peer_info info;
  struct sockaddr_in addr; uint16_t uport;
  int has_clock; sbus_clock_msg clk; uint64_t clk_rx_ns;
  uint16_t lw_type[8]; uint32_t lw_seq[8]; int lw_n;
  uint32_t dd_seq[64]; uint8_t dd_status[64]; int dd_n, dd_pos;
  tsample ts[16]; int ts_n, ts_pos; uint64_t last_ping_ns; int pings;
  uint64_t state_due; /* when to send it our retained STATE (it just joined); 0 = nothing due */
  int via_shm; /* its messages arrive through shared memory: UDP copies are dropped */
  rparam rp[MAX_PARAMS]; int rp_n; uint32_t rp_gen; uint32_t rp_mask; int rp_pages; int rp_complete;
  /* PORTS: pt* = the generation being collected, ports* = the last complete one */
  sbus_port pt[SBUS_MAX_PORTS], ports[SBUS_MAX_PORTS]; char pt_state[64], pstate[64];
  int pt_have, pt_n, pt_pages, pt_queried, ports_n, ports_have; uint32_t pt_gen, pt_mask, ports_gen; uint64_t pt_t;
} peer;
typedef struct { char key[48], label[48], group[64], unit[64]; uint8_t kind, flags; float min, max, def, value; } lparam;
typedef struct { int used; uint64_t sender; int rate_hz; uint64_t lease_end, last_send, last_full; float sent[MAX_PARAMS]; int sent_valid; } insub;
typedef struct { uint64_t target; int rate_hz; int used; } outsub;
typedef struct { int used; uint64_t due; uint8_t buf[SBUS_MAX_MSG]; size_t len; int unicast; struct sockaddr_in to; } sched;
typedef struct {
  int used; uint32_t seq; uint8_t buf[SBUS_MAX_MSG]; size_t len; uint64_t t0; int next;
  int expected; uint64_t exp_id[MAX_PEERS]; int exp_status[MAX_PEERS]; int finished;
} pending;
static const int RESEND_MS[5] = {20, 40, 80, 160, 320};

typedef struct { int used; uint64_t id; uint32_t pid; shm_seg *seg; struct sockaddr_un ka; } shmlink;
/* STATE: what this bus retains and sends (ls), and the latest value heard per (sender, topic), with a page reassembly in progress (rs) */
typedef struct { int used; char topic[64]; uint32_t rev, len; char *json; uint64_t pub_ns; } lstate;
typedef struct {
  int used, have; uint64_t sender; char topic[64]; uint32_t rev, len; char *json; uint64_t pub_ns, upd_ns;
  int pend; uint32_t p_rev, p_total, p_got; unsigned p_pages; uint8_t p_mask[32]; char *p_buf; uint64_t p_pub;
} rstate;

struct sbus {
  /* shared memory transport (src/siberia_bus_shm.h); seg NULL = off, UDP only */
  shm_seg *seg; shm_reg *reg; int reg_slot, ksock; char shm_dir[256]; shmlink links[MAX_PEERS]; uint64_t shm_scan_ns;
  sbus_config cfg; char app[64], name[64], project[64], tag[64];
  uint64_t id, host_id; uint32_t seq; uint16_t uport;
  int msock, usock; struct sockaddr_in group;
  pthread_t thread; int running;
  pthread_mutex_t mu; pthread_cond_t cv;
  peer peers[MAX_PEERS];
  sbus_event evq[EVQ]; int ev_head, ev_tail;
  sched sc[MAX_SCHED]; pending pend[MAX_PENDING]; int pend_pos;
  /* own clock model, and the followed one */
  sbus_clock_msg own; int pinned; uint32_t pin_seq, max_pin_seen;
  uint64_t master; int is_master; uint64_t last_clock_tx, last_presence, last_sub_tx;
  int fol_has; double f_tempo, f_beat; uint64_t f_anchor; uint32_t f_timeline; int f_playing; uint8_t f_bpb;
  double f_corr; double f_corr_beat0;
  lparam lp[MAX_PARAMS]; int lp_n; uint32_t lp_gen; int desc_dirty;
  insub in[MAX_SUBS]; outsub out[MAX_SUBS];
  sbus_port lports[SBUS_MAX_PORTS]; int lports_n; char pstate[64]; uint32_t ports_gen; int ports_dirty; uint64_t last_ports_tx;
  uint64_t query_last[6];
  lstate ls[MAX_LSTATE]; rstate rs[MAX_RSTATE]; char sub[MAX_PREFIX][64]; int sub_n; uint32_t state_rev; uint64_t last_state_tx;
  int drop_type[4], drop_n[4];
  uint64_t t_start;
  /* mappings: the owner keeps mt, a viewer rebuilds mv from the owner map_src */
  sbm_table *mt; sbm_view *mv; uint64_t map_src; int map_wants_own;
  int map_active, map_cursor, map_pages; uint64_t map_last_tx;
};

static void state_send_all(sbus *b, peer *to);
static void map_publish(sbus *b);
static void map_peer_gone(sbus *b, uint64_t id);
static void push_event(sbus *b, const sbus_event *ev) {
  int next = (b->ev_head + 1) % EVQ;
  if (next == b->ev_tail) { sbus_event tmp = *ev; sbus_event_free(&tmp); return; } /* full: drop, never block the bus thread */
  b->evq[b->ev_head] = *ev; b->ev_head = next;
  pthread_cond_signal(&b->cv);
}

/* ---- sending ---- */
static int dropped(sbus *b, int type) {
  for (int i = 0; i < 4; i++) if (b->drop_n[i] > 0 && b->drop_type[i] == type) { b->drop_n[i]--; return 1; }
  return 0;
}
static size_t build(sbus *b, int type, int flags, const uint8_t *payload, size_t len, uint8_t *out, uint32_t *seq_out) {
  if (len > MAX_PAYLOAD) return 0;
  W w = {out, 0, SBUS_MAX_MSG, 0};
  w_bytes(&w, "SBUS", 4); w_u8(&w, 1); w_u8(&w, 0); w_u16(&w, type); w_u16(&w, flags); w_u16(&w, (unsigned)len);
  w_u64(&w, b->id); uint32_t s = ++b->seq; w_u32(&w, s); w_u64(&w, sbus_now_ns());
  w_bytes(&w, payload, len);
  if (seq_out) *seq_out = s;
  return w.err ? 0 : w.n;
}
/* ---- shared memory glue ---- */
static shmlink *link_for(sbus *b, uint64_t id) {
  for (int i = 0; i < MAX_PEERS; i++) if (b->links[i].used && b->links[i].id == id) return &b->links[i];
  return NULL;
}
static void shm_put(sbus *b, shmlink *l, const uint8_t *buf, size_t len) {
  if (!shm_ring_write(l->seg, buf, len)) return;
  atomic_thread_fence(memory_order_seq_cst);
  if (atomic_load(&l->seg->sleeping)) sendto(b->ksock, "k", 1, MSG_DONTWAIT, (const struct sockaddr *)&l->ka, l->ka.sun_len);
}
static void shm_put_all(sbus *b, const uint8_t *buf, size_t len) {
  for (int i = 0; i < MAX_PEERS; i++) if (b->links[i].used) shm_put(b, &b->links[i], buf, len);
}
/* UDP is still needed for discovery, and for any peer we have no shared-memory link to (another Mac, or not linked yet). */
static int udp_needed(sbus *b, int type) {
  if (type == SBUS_HELLO || type == SBUS_BYE || type == SBUS_PRESENCE || type == SBUS_CAPABILITIES || type == SBUS_QUERY) return 1;
  int any = 0;
  for (int i = 0; i < MAX_PEERS; i++) if (b->peers[i].used) { any = 1; if (!link_for(b, b->peers[i].info.sender)) return 1; }
  return !any;
}

static void raw_send(sbus *b, const uint8_t *buf, size_t len, const struct sockaddr_in *to) {
  int type = buf[6] | (buf[7] << 8);
  if (dropped(b, type)) return;
  if (b->seg && !to) { shm_put_all(b, buf, len); if (!udp_needed(b, type)) return; }
  const struct sockaddr_in *dst = to ? to : &b->group;
  sendto(b->msock, buf, len, 0, (const struct sockaddr *)dst, sizeof *dst);
}
static int send_msg(sbus *b, int type, int flags, const uint8_t *payload, size_t len, const struct sockaddr_in *to) {
  uint8_t buf[SBUS_MAX_MSG]; uint32_t seq;
  size_t n = build(b, type, flags | (to ? SBUS_FLAG_UNICAST : 0), payload, len, buf, &seq);
  if (!n) return -1;
  raw_send(b, buf, n, to);
  return (int)seq;
}
static void sched_add(sbus *b, uint64_t due, const uint8_t *buf, size_t len, const struct sockaddr_in *to) {
  for (int i = 0; i < MAX_SCHED; i++) if (!b->sc[i].used) {
    sched *s = &b->sc[i]; s->used = 1; s->due = due; memcpy(s->buf, buf, len); s->len = len;
    s->unicast = to != NULL; if (to) s->to = *to;
    return;
  }
}
/* Build now (so seq and time are right), send later. */
static void send_later(sbus *b, uint64_t delay_ns, int type, int flags, const uint8_t *payload, size_t len) {
  uint8_t buf[SBUS_MAX_MSG]; size_t n = build(b, type, flags, payload, len, buf, NULL);
  if (n) sched_add(b, sbus_now_ns() + delay_ns, buf, n, NULL);
}

/* ---- own payloads ---- */
static size_t enc_hello(sbus *b, uint8_t state, uint8_t *out) {
  W w = {out, 0, MAX_PAYLOAD, 0};
  w_u64(&w, b->host_id); w_u32(&w, (uint32_t)getpid()); w_u16(&w, b->uport); w_u8(&w, state); w_u8(&w, 0);
  w_str(&w, b->app, SBUS_NAME_MAX); w_str(&w, b->name, SBUS_NAME_MAX); w_str(&w, b->project, SBUS_NAME_MAX); w_str(&w, b->tag, SBUS_NAME_MAX);
  return w.n;
}
static const uint16_t ALL_TYPES[] = {0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x109, 0x201, 0x301, 0x302, 0x303, 0x304, 0x401, 0x402, 0x501, 0x502, 0x503, 0x601, 0x602, 0x603};
static size_t enc_caps(sbus *b, uint8_t *out) {
  W w = {out, 0, MAX_PAYLOAD, 0};
  w_u32(&w, b->cfg.roles); w_u32(&w, b->cfg.output_latency_us); w_u32(&w, 0); w_u8(&w, b->cfg.clock_rank);
  w_u8(&w, (unsigned)(sizeof ALL_TYPES / sizeof ALL_TYPES[0]));
  for (size_t i = 0; i < sizeof ALL_TYPES / sizeof ALL_TYPES[0]; i++) w_u16(&w, ALL_TYPES[i]);
  return w.n;
}
static size_t enc_clock(const sbus_clock_msg *c, uint8_t *out) {
  W w = {out, 0, MAX_PAYLOAD, 0};
  w_f64(&w, c->tempo); w_f64(&w, c->beat); w_u64(&w, c->anchor_ns); w_u32(&w, c->timeline);
  w_u8(&w, c->beats_per_bar); w_u8(&w, c->flags); w_u8(&w, c->source); w_u8(&w, c->rank);
  w_u32(&w, c->pin_seq); w_str(&w, c->source_name, SBUS_NAME_MAX);
  return w.n;
}
static void send_hello_kind(sbus *b, int type, int state) {
  uint8_t p[MAX_PAYLOAD]; size_t n = enc_hello(b, (uint8_t)state, p); send_msg(b, type, 0, p, n, NULL);
}
static void send_caps(sbus *b) { uint8_t p[MAX_PAYLOAD]; size_t n = enc_caps(b, p); send_msg(b, SBUS_CAPABILITIES, 0, p, n, NULL); }

/* ---- own clock ---- */
static double model_beat(double tempo, double beat, uint64_t anchor, int playing, uint64_t t) {
  if (!playing) return beat;
  return beat + ((double)t - (double)anchor) * tempo / 60e9;
}
static int own_playing(const sbus *b) { return b->own.flags & SBUS_CLK_PLAYING; }
static double own_beat_at(const sbus *b, uint64_t t) { return model_beat(b->own.tempo, b->own.beat, b->own.anchor_ns, own_playing(b), t); }
static void own_msg(sbus *b, uint64_t now, sbus_clock_msg *c) {
  *c = b->own; c->beat = own_beat_at(b, now); c->anchor_ns = now;
  c->flags &= ~(SBUS_CLK_MASTER | SBUS_CLK_CANDIDATE | SBUS_CLK_PINNED);
  c->flags |= b->is_master ? SBUS_CLK_MASTER : SBUS_CLK_CANDIDATE;
  if (b->pinned) { c->flags |= SBUS_CLK_PINNED; c->pin_seq = b->pin_seq; } else c->pin_seq = 0;
  c->rank = b->cfg.clock_rank;
}
static void send_clock(sbus *b, uint64_t now) {
  if (!b->cfg.clock_rank) return;
  sbus_clock_msg c; own_msg(b, now, &c);
  uint8_t p[MAX_PAYLOAD]; size_t n = enc_clock(&c, p);
  send_msg(b, SBUS_CLOCK, 0, p, n, NULL); b->last_clock_tx = now;
  /* the master rules follow the model that was just sent */
  b->own.beat = c.beat; b->own.anchor_ns = now;
}

static peer *find_peer(sbus *b, uint64_t id) {
  for (int i = 0; i < MAX_PEERS; i++) if (b->peers[i].used && b->peers[i].info.sender == id) return &b->peers[i];
  return NULL;
}
static int64_t peer_offset(const peer *p, int *valid) {
  if (p->info.host_id == 0) { *valid = 0; return 0; }
  *valid = p->info.offset_valid; return p->info.offset_ns;
}

/* Adopt the followed master's latest anchor: jump or slew (spec "Following without jitter"). */
static double shown_beat(sbus *b, uint64_t t) {
  double m = model_beat(b->f_tempo, b->f_beat, b->f_anchor, b->f_playing, t);
  double c = b->f_corr;
  if (c != 0) {
    double done = m - b->f_corr_beat0; if (done < 0) done = 0;
    double mag = fabs(c) - 0.02 * done; if (mag < 0) mag = 0;
    c = c < 0 ? -mag : mag;
  }
  return m + c;
}
static void adopt(sbus *b, peer *p, uint64_t now) {
  int valid; int64_t off = peer_offset(p, &valid);
  if (!b->fol_has && p->info.host_id != b->host_id && !valid) return; /* wait for the first time sample */
  const sbus_clock_msg *c = &p->clk;
  uint64_t anchor = (uint64_t)((int64_t)c->anchor_ns - (p->info.host_id == b->host_id ? 0 : off));
  int playing = c->flags & SBUS_CLK_PLAYING;
  double nb = model_beat(c->tempo, c->beat, anchor, playing, now);
  int jump = !b->fol_has || c->timeline != b->f_timeline;
  double e = 0;
  if (!jump) { e = shown_beat(b, now) - nb; if (fabs(e) > 0.25) jump = 1; }
  b->f_tempo = c->tempo; b->f_beat = c->beat; b->f_anchor = anchor; b->f_timeline = c->timeline; b->f_playing = playing;
  b->f_bpb = c->beats_per_bar ? c->beats_per_bar : 4;
  if (jump) b->f_corr = 0;
  else { b->f_corr = e; b->f_corr_beat0 = nb; }
  b->fol_has = 1;
}

/* ---- election ---- */
typedef struct { uint64_t id; int rank, playing, pinned; uint32_t pin_seq, is_cur; } cand;
static int better(const cand *a, const cand *c) {
  if (a->pinned != c->pinned) return a->pinned;
  if (a->pinned && a->pin_seq != c->pin_seq) return a->pin_seq > c->pin_seq;
  if (a->rank != c->rank) return a->rank > c->rank;
  if (a->playing != c->playing) return a->playing;
  if (a->is_cur != c->is_cur) return a->is_cur;
  return a->id < c->id;
}
static void election(sbus *b, uint64_t now) {
  cand best; int have = 0;
  if (b->cfg.clock_rank) {
    best = (cand){b->id, b->cfg.clock_rank, own_playing(b) != 0, b->pinned, b->pin_seq, b->master == b->id}; have = 1;
  }
  uint32_t seen = 0;
  for (int i = 0; i < MAX_PEERS; i++) {
    peer *p = &b->peers[i];
    if (!p->used || !p->has_clock || !p->clk.rank) continue;
    uint64_t age = now - p->clk_rx_ns;
    int cur = b->master == p->info.sender;
    if (age > (cur ? MASTER_TIMEOUT_NS : CAND_TIMEOUT_NS)) continue;
    int pinned = (p->clk.flags & SBUS_CLK_PINNED) != 0;
    if (pinned && p->clk.pin_seq > seen) seen = p->clk.pin_seq;
    cand c = {p->info.sender, p->clk.rank, (p->clk.flags & SBUS_CLK_PLAYING) != 0, pinned, p->clk.pin_seq, cur};
    if (!have || better(&c, &best)) { best = c; have = 1; }
  }
  if (seen > b->max_pin_seen) b->max_pin_seen = seen;
  if (!have) return;
  if (b->pinned && best.id != b->id && best.pinned) b->pinned = 0; /* lost the pin contest */
  if (best.id == b->master) return;
  uint64_t old = b->master; b->master = best.id;
  sbus_event ev; memset(&ev, 0, sizeof ev); ev.type = SBUS_EV_MASTER; ev.from = best.id; ev.rx_ns = now; push_event(b, &ev);
  if (best.id == b->id) {
    /* continue the phase of whoever we followed */
    if (b->fol_has && old != 0) {
      b->own.tempo = b->f_tempo; b->own.beat = shown_beat(b, now); b->own.anchor_ns = now; b->own.timeline = b->f_timeline;
      if (b->f_playing) b->own.flags |= SBUS_CLK_PLAYING; else b->own.flags &= ~SBUS_CLK_PLAYING;
    }
    b->is_master = 1; send_clock(b, now);
  } else {
    b->is_master = 0;
    peer *p = find_peer(b, best.id); if (p) adopt(b, p, now);
  }
}

/* ---- parameters ---- */
static void send_describe(sbus *b) {
  /* pack entries into pages up to the payload limit */
  uint8_t pages[16][MAX_PAYLOAD]; size_t plen[16]; int cnt[16]; int np = 0;
  W w = {pages[0] + 8, 0, MAX_PAYLOAD - 8, 0}; cnt[0] = 0;
  for (int i = 0; i < b->lp_n; i++) {
    uint8_t ent[260]; W e = {ent, 0, sizeof ent, 0}; lparam *l = &b->lp[i];
    w_u16(&e, (unsigned)i); w_u8(&e, l->kind); w_u8(&e, l->flags); w_f32(&e, l->min); w_f32(&e, l->max); w_f32(&e, l->def);
    w_str(&e, l->key, SBUS_KEY_MAX); w_str(&e, l->label, SBUS_KEY_MAX); w_str(&e, l->group, SBUS_NAME_MAX); w_str(&e, l->unit, SBUS_NAME_MAX); w_u8(&e, 0);
    if (w.n + e.n > w.cap && cnt[np] > 0) {
      plen[np] = w.n; np++; if (np >= 16) return;
      w = (W){pages[np] + 8, 0, MAX_PAYLOAD - 8, 0}; cnt[np] = 0;
    }
    w_bytes(&w, ent, e.n); cnt[np]++;
  }
  plen[np] = w.n; np++;
  for (int pg = 0; pg < np; pg++) {
    uint8_t out[MAX_PAYLOAD]; W h = {out, 0, MAX_PAYLOAD, 0};
    w_u32(&h, b->lp_gen); w_u8(&h, (unsigned)pg); w_u8(&h, (unsigned)np); w_u16(&h, (unsigned)cnt[pg]);
    w_bytes(&h, pages[pg] + 8, plen[pg]);
    send_msg(b, SBUS_PARAM_DESCRIBE, 0, out, h.n, NULL);
  }
}
static void send_values(sbus *b, const int *idx, int n) {
  for (int s = 0; s < n;) {
    uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0}; int c = n - s > 193 ? 193 : n - s;
    w_u32(&w, b->lp_gen); w_u16(&w, (unsigned)c);
    for (int k = 0; k < c; k++) { w_u16(&w, (unsigned)idx[s + k]); w_f32(&w, b->lp[idx[s + k]].value); }
    send_msg(b, SBUS_PARAM_VALUES, 0, out, w.n, NULL); s += c;
  }
}
static void params_tick(sbus *b, uint64_t now) {
  if (b->desc_dirty) { send_describe(b); b->desc_dirty = 0; }
  for (int i = 0; i < MAX_SUBS; i++) {
    insub *s = &b->in[i];
    if (!s->used) continue;
    if (now > s->lease_end) { s->used = 0; continue; }
    if (s->rate_hz > 0 && now - s->last_send < 1000000000ull / (uint64_t)s->rate_hz) continue;
    int full = now - s->last_full >= 1000000000ull || !s->sent_valid, idx[MAX_PARAMS], n = 0;
    for (int k = 0; k < b->lp_n; k++) if (full || s->sent[k] != b->lp[k].value) idx[n++] = k;
    if (!n) continue;
    send_values(b, idx, n);
    for (int k = 0; k < b->lp_n; k++) s->sent[k] = b->lp[k].value;
    s->sent_valid = 1; s->last_send = now; if (full) s->last_full = now;
  }
  if (now - b->last_sub_tx >= 2000000000ull) {
    b->last_sub_tx = now;
    for (int i = 0; i < MAX_SUBS; i++) if (b->out[i].used) {
      uint8_t p[32]; W w = {p, 0, sizeof p, 0}; peer *t = find_peer(b, b->out[i].target);
      w_u64(&w, b->out[i].target); w_u32(&w, t ? t->rp_gen : 0); w_u16(&w, (unsigned)b->out[i].rate_hz); w_u16(&w, 0);
      send_msg(b, SBUS_PARAM_SUBSCRIBE, 0, p, w.n, NULL);
    }
  }
}

/* ---- ports (spec PORTS 0x0109) ---- */
enum { MAX_PORT_PAGES = 16 };
static void ev_base(sbus_event *ev, int type, uint64_t from, uint32_t seq, uint8_t flags, uint64_t t, uint64_t rx);
static void send_ports(sbus *b, uint64_t delay_ns) {
  static __thread uint8_t pages[MAX_PORT_PAGES][SBUS_MAX_PAYLOAD]; size_t lens[MAX_PORT_PAGES];
  int np = sbus_ports_encode(b->ports_gen, b->pstate, b->lports, b->lports_n, pages, lens, MAX_PORT_PAGES);
  for (int pg = 0; pg < np; pg++) {
    if (delay_ns) send_later(b, delay_ns, SBUS_PORTS, 0, pages[pg], lens[pg]);
    else send_msg(b, SBUS_PORTS, 0, pages[pg], lens[pg], NULL);
  }
  b->last_ports_tx = sbus_now_ns();
}
static void handle_ports(sbus *b, peer *p, R *r, uint64_t now) {
  uint32_t gen; int pg, np; char st[64]; static __thread sbus_port tmp[SBUS_MAX_PORTS];
  int c = sbus_ports_decode(r->p, r->n, &gen, &pg, &np, st, tmp, SBUS_MAX_PORTS);
  if (c < 0 || np > MAX_PORT_PAGES) return;
  if (!p->pt_have || gen != p->pt_gen) {
    if (p->pt_have && (int32_t)(gen - p->pt_gen) < 0) return; /* an older generation */
    p->pt_gen = gen; p->pt_have = 1; p->pt_mask = 0; p->pt_n = 0; p->pt_pages = np; p->pt_t = now; p->pt_queried = 0;
  }
  if (np != p->pt_pages || (p->pt_mask & (1u << pg)) || p->pt_n + c > SBUS_MAX_PORTS) return;
  memcpy(p->pt + p->pt_n, tmp, (size_t)c * sizeof(sbus_port)); p->pt_n += c; p->pt_mask |= 1u << pg;
  snprintf(p->pt_state, 64, "%s", st);
  if (p->pt_mask != (1u << np) - 1) return;
  memcpy(p->ports, p->pt, (size_t)p->pt_n * sizeof(sbus_port)); p->ports_n = p->pt_n; p->ports_gen = gen; p->ports_have = 1;
  snprintf(p->pstate, 64, "%s", p->pt_state); p->info.ports_count = p->ports_n;
  sbus_event ev; ev_base(&ev, SBUS_PORTS, p->info.sender, 0, 0, 0, now); ev.u.ports.generation = gen; ev.u.ports.count = p->ports_n; push_event(b, &ev);
}
static void ports_tick(sbus *b, uint64_t now) {
  if (b->ports_dirty && now - b->last_ports_tx >= 100000000ull) { b->ports_dirty = 0; send_ports(b, 0); }
  for (int i = 0; i < MAX_PEERS; i++) { /* pages missing after 500 ms: ask once */
    peer *p = &b->peers[i];
    if (!p->used || !p->pt_have || p->pt_queried || p->pt_mask == (1u << p->pt_pages) - 1 || now - p->pt_t < 500000000ull) continue;
    p->pt_queried = 1;
    uint8_t q[16]; W w = {q, 0, sizeof q, 0}; w_u64(&w, p->info.sender); w_u16(&w, SBUS_PORTS);
    send_msg(b, SBUS_QUERY, 0, q, w.n, NULL);
  }
}

/* ---- pending (acknowledged) sends ---- */
static int pending_start(sbus *b, int type, int flags, const uint8_t *payload, size_t len, uint64_t target, const char *target_app) {
  pending *pd = &b->pend[b->pend_pos]; b->pend_pos = (b->pend_pos + 1) % MAX_PENDING;
  memset(pd, 0, sizeof *pd);
  size_t n = build(b, type, flags | SBUS_FLAG_ACK_REQ, payload, len, pd->buf, &pd->seq);
  if (!n) return -1;
  pd->len = n; pd->used = 1; pd->t0 = sbus_now_ns();
  for (int i = 0; i < MAX_PEERS && pd->expected < MAX_PEERS; i++) {
    peer *p = &b->peers[i]; if (!p->used) continue;
    if (target ? p->info.sender != target : !((p->info.roles & SBUS_ROLE_CUE_RECEIVER) && (!target_app || !*target_app || !strcmp(p->info.app, target_app)))) continue;
    pd->exp_id[pd->expected] = p->info.sender; pd->exp_status[pd->expected++] = -1;
  }
  if (target && !pd->expected) { pd->exp_id[0] = target; pd->exp_status[0] = -1; pd->expected = 1; }
  if (!pd->expected) pd->finished = 1;
  raw_send(b, pd->buf, pd->len, NULL);
  return (int)pd->seq;
}
static void pending_tick(sbus *b, uint64_t now) {
  for (int i = 0; i < MAX_PENDING; i++) {
    pending *pd = &b->pend[i]; if (!pd->used || pd->finished) continue;
    int all = 1; for (int k = 0; k < pd->expected; k++) if (pd->exp_status[k] < 0) all = 0;
    if (all) { pd->finished = 1; continue; }
    if (pd->next >= 5) { if (now - pd->t0 > 400000000ull) pd->finished = 1; continue; }
    if (now - pd->t0 >= (uint64_t)RESEND_MS[pd->next] * 1000000ull) {
      pd->buf[8] |= SBUS_FLAG_RESEND; pd->next++; raw_send(b, pd->buf, pd->len, NULL);
    }
  }
}

/* ---- receive ---- */
static int seq_newer(uint32_t a, uint32_t base) { return (int32_t)(a - base) > 0; }
static int latest_wins_ok(peer *p, int type, uint32_t seq) {
  for (int i = 0; i < p->lw_n; i++) if (p->lw_type[i] == type) {
    if (!seq_newer(seq, p->lw_seq[i])) return 0;
    p->lw_seq[i] = seq; return 1;
  }
  if (p->lw_n < 8) { p->lw_type[p->lw_n] = (uint16_t)type; p->lw_seq[p->lw_n++] = seq; }
  return 1;
}
/* Returns the remembered ack status, or -1 if new. */
static int dedupe(peer *p, uint32_t seq) {
  for (int i = 0; i < p->dd_n; i++) if (p->dd_seq[i] == seq) return p->dd_status[i];
  return -1;
}
static void remember(peer *p, uint32_t seq, int status) {
  p->dd_seq[p->dd_pos] = seq; p->dd_status[p->dd_pos] = (uint8_t)status; p->dd_pos = (p->dd_pos + 1) % 64; if (p->dd_n < 64) p->dd_n++;
}
int sbus_addr_is_lan(uint32_t a) { /* a: network byte order; spec Security: loopback and private ranges only */
  uint32_t h = ntohl(a);
  return (h >> 24) == 127 || (h >> 24) == 10 || (h >> 20) == 0xAC1 || (h >> 16) == 0xC0A8 || (h >> 16) == 0xA9FE;
}
static void unicast_to(sbus *b, peer *p, int type, const uint8_t *payload, size_t len) {
  shmlink *l = p->via_shm ? link_for(b, p->info.sender) : NULL;
  if (l) {
    uint8_t buf[SBUS_MAX_MSG]; size_t n = build(b, type, SBUS_FLAG_UNICAST, payload, len, buf, NULL);
    if (n && !dropped(b, type)) shm_put(b, l, buf, n);
    return;
  }
  if (p->uport && !sbus_addr_is_lan(p->addr.sin_addr.s_addr)) return; /* never send outside the LAN */
  struct sockaddr_in to = p->addr; to.sin_port = htons(p->uport);
  if (!p->uport) { send_msg(b, type, 0, payload, len, NULL); return; }
  send_msg(b, type, 0, payload, len, &to);
}
static void send_ack(sbus *b, peer *p, uint32_t seq, int type, int status, const char *detail) {
  uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
  w_u32(&w, seq); w_u16(&w, (unsigned)type); w_u8(&w, (unsigned)status); w_u8(&w, 0); w_str(&w, detail, SBUS_NAME_MAX);
  unicast_to(b, p, SBUS_ACK, out, w.n);
}
static peer *new_peer(sbus *b, uint64_t id) {
  for (int i = 0; i < MAX_PEERS; i++) if (!b->peers[i].used) { memset(&b->peers[i], 0, sizeof(peer)); b->peers[i].used = 1; b->peers[i].info.sender = id; return &b->peers[i]; }
  return NULL;
}
static void ev_base(sbus_event *ev, int type, uint64_t from, uint32_t seq, uint8_t flags, uint64_t t, uint64_t rx) {
  memset(ev, 0, sizeof *ev); ev->type = (uint16_t)type; ev->from = from; ev->seq = seq; ev->flags = flags; ev->time_ns = t; ev->rx_ns = rx;
}
static uint64_t to_local(const peer *p, uint64_t t, uint64_t host) {
  if (p->info.host_id == host) return t;
  return p->info.offset_valid ? (uint64_t)((int64_t)t - p->info.offset_ns) : t;
}

static void handle_hello(sbus *b, peer *p, int type, R *r, int is_new, uint64_t now) {
  uint64_t host = r_u64(r); uint32_t pid = r_u32(r); unsigned up = r_u16(r), st = r_u8(r); r_u8(r);
  char app[64], name[64], project[64] = "", tag[64] = "";
  r_str(r, app, 64); r_str(r, name, 64);
  if (r_more(r)) r_str(r, project, 64);
  if (r_more(r)) r_str(r, tag, 64);
  if (r->err) return;
  p->info.host_id = host; p->info.pid = pid; p->info.state = (uint8_t)st; p->uport = (uint16_t)up;
  snprintf(p->info.app, 64, "%s", app); snprintf(p->info.name, 64, "%s", name);
  snprintf(p->info.project, 64, "%s", project); snprintf(p->info.tag, 64, "%s", tag);
  if (host == b->host_id) { p->info.offset_valid = 1; p->info.offset_ns = 0; }
  if (is_new) {
    p->state_due = now + STATE_JOIN_DELAY_NS; /* it needs to hear us first; then it gets every retained STATE topic */
    sbus_event ev; ev_base(&ev, SBUS_EV_PEER_UP, p->info.sender, 0, 0, 0, now); push_event(b, &ev);
    if (type == SBUS_HELLO) {
      uint8_t pl[MAX_PAYLOAD]; size_t n = enc_hello(b, 1, pl); /* answer within 0-200 ms */
      uint64_t d = (uint64_t)(arc4random() % 200) * 1000000ull;
      send_later(b, d, SBUS_PRESENCE, 0, pl, n);
      send_later(b, 30000000ull, SBUS_CAPABILITIES, 0, pl, enc_caps(b, pl));
      send_ports(b, d + 5000000ull); /* after the PRESENCE that introduces us */
    }
  }
}

static void handle_clock(sbus *b, peer *p, uint32_t seq, R *r, uint64_t now) {
  sbus_clock_msg c; memset(&c, 0, sizeof c);
  c.tempo = r_f64(r); c.beat = r_f64(r); c.anchor_ns = r_u64(r); c.timeline = r_u32(r);
  c.beats_per_bar = (uint8_t)r_u8(r); c.flags = (uint8_t)r_u8(r); c.source = (uint8_t)r_u8(r); c.rank = (uint8_t)r_u8(r);
  c.pin_seq = r_u32(r); if (r_more(r)) r_str(r, c.source_name, 64);
  if (r->err || !(c.tempo > 0 && c.tempo < 1000)) return;
  (void)seq;
  p->clk = c; p->has_clock = 1; p->clk_rx_ns = now;
  election(b, now);
  if (b->master == p->info.sender) adopt(b, p, now);
}

static void handle_time(sbus *b, peer *p, int type, R *r, uint64_t now) {
  if (type == SBUS_TIME_PING) {
    uint64_t t1 = r_u64(r); if (r->err) return;
    uint8_t out[32]; W w = {out, 0, sizeof out, 0}; w_u64(&w, t1); w_u64(&w, now); w_u64(&w, sbus_now_ns());
    unicast_to(b, p, SBUS_TIME_PONG, out, w.n);
  } else {
    uint64_t t1 = r_u64(r), t2 = r_u64(r), t3 = r_u64(r), t4 = now; if (r->err) return;
    int64_t rtt = (int64_t)(t4 - t1) - (int64_t)(t3 - t2);
    int64_t off = (((int64_t)(t2 - t1)) + ((int64_t)(t3 - t4))) / 2;
    if (rtt < 0 || rtt > 1000000000) return;
    p->ts[p->ts_pos] = (tsample){off, rtt}; p->ts_pos = (p->ts_pos + 1) % 16; if (p->ts_n < 16) p->ts_n++;
    int best = 0; for (int i = 1; i < p->ts_n; i++) if (p->ts[i].rtt < p->ts[best].rtt) best = i;
    p->info.offset_ns = p->ts[best].off; p->info.offset_valid = 1;
  }
}

static void handle_cue(sbus *b, peer *p, int type, uint32_t seq, uint8_t flags, uint64_t t, R *r, uint64_t now) {
  sbus_event ev; ev_base(&ev, type, p->info.sender, seq, flags, t, now);
  ev.u.cue.target = r_u64(r); ev.u.cue.at_beat = r_f64(r); ev.u.cue.at_ns = r_u64(r); ev.u.cue.timeline = r_u32(r); ev.u.cue.fade_ms = r_u32(r);
  ev.u.cue.quantise = (uint8_t)r_u8(r); ev.u.cue.quantise_n = (uint8_t)r_u8(r); ev.u.cue.curve = (uint8_t)r_u8(r); ev.u.cue.action = (uint8_t)r_u8(r);
  r_str(r, ev.u.cue.key, 64); if (r_more(r)) r_str(r, ev.u.cue.target_app, 64);
  if (r->err) { if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, type, SBUS_ACK_MALFORMED, "malformed"); return; }
  if (ev.u.cue.target && ev.u.cue.target != b->id) return;
  if (ev.u.cue.target_app[0] && strcmp(ev.u.cue.target_app, b->app)) return;
  int prev = dedupe(p, seq);
  if (prev >= 0) { if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, type, prev, ""); return; }
  remember(p, seq, SBUS_ACK_ACCEPTED);
  ev.u.cue.at_local_ns = ev.u.cue.at_ns ? to_local(p, ev.u.cue.at_ns, b->host_id) : 0;
  if (b->cfg.auto_ack && (flags & SBUS_FLAG_ACK_REQ)) send_ack(b, p, seq, type, SBUS_ACK_ACCEPTED, "");
  push_event(b, &ev);
}

static void handle_pset(sbus *b, peer *p, uint32_t seq, uint8_t flags, uint64_t t, R *r, uint64_t now) {
  sbus_event ev; ev_base(&ev, SBUS_PARAM_SET, p->info.sender, seq, flags, t, now);
  ev.u.pset.target = r_u64(r); ev.u.pset.generation = r_u32(r); ev.u.pset.index = (uint16_t)r_u16(r); r_u16(r);
  ev.u.pset.value = r_f32(r); ev.u.pset.ramp_ms = r_u32(r); r_str(r, ev.u.pset.key, 64);
  if (r->err) { if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, SBUS_PARAM_SET, SBUS_ACK_MALFORMED, "malformed"); return; }
  if (ev.u.pset.target != b->id) return;
  int prev = dedupe(p, seq);
  if (prev >= 0) { if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, SBUS_PARAM_SET, prev, ""); return; }
  int idx = -1;
  for (int i = 0; i < b->lp_n; i++) if (!strcmp(b->lp[i].key, ev.u.pset.key)) idx = i;
  int status = idx < 0 ? SBUS_ACK_UNKNOWN_KEY : (b->lp[idx].flags & SBUS_PF_WRITABLE) ? SBUS_ACK_DONE : SBUS_ACK_REFUSED;
  remember(p, seq, status);
  if (status == SBUS_ACK_DONE) {
    lparam *l = &b->lp[idx]; float v = ev.u.pset.value;
    if (v < l->min) v = l->min; if (v > l->max) v = l->max;
    l->value = v; ev.u.pset.value = v; ev.u.pset.index = (uint16_t)idx;
    push_event(b, &ev);
  }
  if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, SBUS_PARAM_SET, status, "");
}

static void handle_describe(peer *p, R *r) {
  uint32_t gen = r_u32(r); unsigned page = r_u8(r), pages = r_u8(r), count = r_u16(r);
  if (r->err || pages == 0 || pages > 32 || page >= pages) return;
  if (gen != p->rp_gen || p->rp_pages != (int)pages) { if (seq_newer(gen, p->rp_gen) || p->rp_gen == 0 || gen != p->rp_gen) { p->rp_gen = gen; p->rp_n = 0; p->rp_mask = 0; p->rp_pages = (int)pages; p->rp_complete = 0; } }
  if (p->rp_mask & (1u << page)) return;
  for (unsigned i = 0; i < count; i++) {
    rparam e; memset(&e, 0, sizeof e);
    e.index = (uint16_t)r_u16(r); e.kind = (uint8_t)r_u8(r); e.flags = (uint8_t)r_u8(r); e.min = r_f32(r); e.max = r_f32(r); e.def = r_f32(r);
    char label[64], group[64], unit[64]; r_str(r, e.key, 48); r_str(r, label, 64); r_str(r, group, 64); r_str(r, unit, 64);
    unsigned no = r_u8(r); for (unsigned k = 0; k < no; k++) { char o[64]; r_str(r, o, 64); }
    if (r->err) return;
    if (p->rp_n < MAX_PARAMS) p->rp[p->rp_n++] = e;
  }
  p->rp_mask |= 1u << page;
  if (p->rp_mask == (pages >= 32 ? 0xFFFFFFFFu : (1u << pages) - 1)) { p->rp_complete = 1; p->info.param_count = p->rp_n; }
}
static void handle_values(sbus *b, peer *p, R *r) {
  uint32_t gen = r_u32(r); unsigned count = r_u16(r); if (r->err) return;
  if (gen != p->rp_gen || !p->rp_complete) {
    uint8_t q[16]; W w = {q, 0, sizeof q, 0}; w_u64(&w, p->info.sender); w_u16(&w, SBUS_PARAM_DESCRIBE);
    send_msg(b, SBUS_QUERY, 0, q, w.n, NULL); return;
  }
  for (unsigned i = 0; i < count; i++) {
    unsigned idx = r_u16(r); float v = r_f32(r); if (r->err) return;
    for (int k = 0; k < p->rp_n; k++) if (p->rp[k].index == idx) { p->rp[k].value = v; p->rp[k].has_value = 1; }
  }
}
static void handle_subscribe(sbus *b, peer *p, R *r, uint64_t now) {
  uint64_t target = r_u64(r); r_u32(r); unsigned rate = r_u16(r); if (r->err || target != b->id) return;
  insub *s = NULL;
  for (int i = 0; i < MAX_SUBS; i++) if (b->in[i].used && b->in[i].sender == p->info.sender) s = &b->in[i];
  for (int i = 0; !s && i < MAX_SUBS; i++) if (!b->in[i].used) { s = &b->in[i]; memset(s, 0, sizeof *s); }
  if (!s) return;
  s->used = 1; s->sender = p->info.sender; s->rate_hz = (int)rate; s->lease_end = now + 5000000000ull;
}
static void handle_query(sbus *b, peer *p, R *r, uint64_t now) {
  uint64_t target = r_u64(r); unsigned type = r_u16(r); if (r->err || (target && target != b->id)) return;
  (void)p;
  int slot = type == SBUS_CAPABILITIES ? 0 : type == SBUS_PARAM_DESCRIBE ? 1 : type == SBUS_CLOCK ? 2 : type == SBUS_MAP_DESCRIBE ? 3 : type == SBUS_STATE ? 4 : type == SBUS_PORTS ? 5 : -1;
  if (slot < 0 || now - b->query_last[slot] < 100000000ull) return; /* merge answers within 100 ms */
  b->query_last[slot] = now;
  if (type == SBUS_CAPABILITIES) send_caps(b);
  else if (type == SBUS_STATE) state_send_all(b, NULL);
  else if (type == SBUS_PARAM_DESCRIBE) { if (b->lp_n) send_describe(b); }
  else if (type == SBUS_PORTS) send_ports(b, 0);
  else if (type == SBUS_MAP_DESCRIBE) { if (b->mt) map_publish(b); }
  else if (b->cfg.clock_rank) send_clock(b, now);
}

/* ---- mappings ---- */
static void map_publish(sbus *b) { b->map_active = 1; b->map_cursor = 0; b->map_pages = sbm_pages(b->mt, SBM_PAYLOAD_MAX); b->map_last_tx = sbus_now_ns(); }
static void map_pages_out(sbus *b, int max) { /* spaced: a few pages per bus tick, never a burst */
  for (int i = 0; i < max && b->map_active; i++) {
    uint8_t pl[SBM_PAYLOAD_MAX + 16]; int n = sbm_encode_page(b->mt, b->map_cursor, SBM_PAYLOAD_MAX, pl, sizeof pl);
    if (n > 0) send_msg(b, SBUS_MAP_DESCRIBE, 0, pl, (size_t)n, NULL);
    if (++b->map_cursor >= b->map_pages) b->map_active = 0;
  }
}
static void map_tick(sbus *b, uint64_t now) {
  if (!b->mt) return;
  if (!b->map_active && now - b->map_last_tx >= 1000000000ull) map_publish(b); /* a page a second repairs loss */
  map_pages_out(b, 4);
}
static void map_peer_gone(sbus *b, uint64_t id) {
  if (b->mv && id == b->map_src) sbm_view_owner_away(b->mv, 1);
}
static void handle_map_describe(sbus *b, peer *p, const uint8_t *pl, size_t len, uint64_t now) {
  if (b->mt) return; /* we own the table */
  uint64_t from = p->info.sender;
  if (!b->mv) { b->mv = calloc(1, sizeof *b->mv); if (!b->mv) return; sbm_view_init(b->mv); }
  if (b->map_src != from) {
    peer *cur = b->map_src ? find_peer(b, b->map_src) : NULL;
    if (cur && !b->mv->owner_away) return; /* a second owner stays out: the first one is shown */
    sbm_view_init(b->mv); b->map_src = from;
  }
  int r = sbm_view_page(b->mv, pl, len);
  if (r == 1) {
    b->mv->owner_away = 0;
    sbus_event ev; ev_base(&ev, SBUS_MAP_DESCRIBE, from, 0, 0, 0, now);
    ev.u.map.generation = b->mv->table.generation; ev.u.map.count = b->mv->table.count; ev.u.map.owner_away = 0; push_event(b, &ev);
  }
}
static void handle_map_set(sbus *b, peer *p, uint32_t seq, uint8_t flags, uint64_t t, const uint8_t *pl, size_t len, uint64_t now) {
  if (!b->mt) return;
  sbm_set s; memset(&s, 0, sizeof s);
  if (sbm_decode_set(pl, len, &s) < 0) { if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, SBUS_MAP_SET, SBUS_ACK_MALFORMED, "malformed"); return; }
  if (s.target != b->id) return;
  int prev = dedupe(p, seq);
  if (prev >= 0) { if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, SBUS_MAP_SET, prev, ""); return; }
  uint32_t id = 0; int status = sbm_apply_set(b->mt, &s, &id);
  remember(p, seq, status);
  if (flags & SBUS_FLAG_ACK_REQ) send_ack(b, p, seq, SBUS_MAP_SET, status, ""); /* first: within 20 ms */
  if (status == SBUS_ACK_DONE) {
    sbus_event ev; ev_base(&ev, SBUS_MAP_SET, p->info.sender, seq, flags, t, now); ev.u.mset.set = s; ev.u.mset.id = id; ev.u.mset.status = (uint8_t)status; push_event(b, &ev);
    map_publish(b); map_pages_out(b, 4);
  }
}

static void handle_feed(sbus *b, peer *p, int type, uint32_t seq, uint8_t flags, uint64_t t, R *r, uint64_t now) {
  sbus_event ev; ev_base(&ev, type, p->info.sender, seq, flags, t, now);
  if (type == SBUS_COLOURS) {
    ev.u.colours.frame_ns = r_u64(r); ev.u.colours.layout = (uint8_t)r_u8(r); ev.u.colours.w = (uint8_t)r_u8(r); ev.u.colours.h = (uint8_t)r_u8(r);
    ev.u.colours.format = (uint8_t)r_u8(r); r_str(r, ev.u.colours.feed, 32);
    unsigned entry = ev.u.colours.format == 1 ? 8 : 4, count = (unsigned)ev.u.colours.w * ev.u.colours.h;
    unsigned cap = entry == 8 ? 128 : 256;
    if (r->err || count > cap || r->i + count * entry > r->n) return; /* malformed */
    ev.u.colours.nbytes = (uint16_t)(count * entry); memcpy(ev.u.colours.data, r->p + r->i, ev.u.colours.nbytes);
    ev.u.colours.frame_local_ns = to_local(p, ev.u.colours.frame_ns, b->host_id);
  } else if (type == SBUS_LEVELS) {
    ev.u.levels.block_ns = r_u64(r); ev.u.levels.count = (uint8_t)r_u8(r); ev.u.levels.flags = (uint8_t)r_u8(r);
    ev.u.levels.rms = r_f32(r); ev.u.levels.peak = r_f32(r);
    if (ev.u.levels.count > 32) return;
    for (int i = 0; i < ev.u.levels.count; i++) ev.u.levels.bands[i] = r_f32(r);
    r_str(r, ev.u.levels.feed, 64); if (r->err) return;
  } else {
    ev.u.onset.onset_ns = r_u64(r); ev.u.onset.beat = r_f64(r); ev.u.onset.strength = r_f32(r); ev.u.onset.kind = (uint8_t)r_u8(r); r_u8(r);
    r_str(r, ev.u.onset.feed, 64); if (r->err) return;
    if (dedupe(p, seq) >= 0) return; /* second copy */
    remember(p, seq, 0);
    ev.u.onset.onset_local_ns = to_local(p, ev.u.onset.onset_ns, b->host_id);
  }
  push_event(b, &ev);
}

/* ---- STATE: named JSON, retained per sender and topic ---- */
void sbus_event_free(sbus_event *ev) {
  if (ev->type == SBUS_STATE) { free(ev->u.state.json); ev->u.state.json = NULL; ev->u.state.json_len = 0; }
}
/* Strict UTF-8 (no overlongs, no surrogates, nothing above U+10FFFF) and no NUL byte. */
static int utf8_ok(const uint8_t *s, size_t n) {
  for (size_t i = 0; i < n;) {
    uint8_t c = s[i];
    if (c == 0) return 0;
    if (c < 0x80) { i++; continue; }
    size_t k; uint32_t cp, min;
    if ((c & 0xE0) == 0xC0) { k = 1; cp = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { k = 2; cp = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { k = 3; cp = c & 0x07; min = 0x10000; }
    else return 0;
    if (i + k >= n) return 0;
    for (size_t j = 1; j <= k; j++) { if ((s[i + j] & 0xC0) != 0x80) return 0; cp = (cp << 6) | (s[i + j] & 0x3F); }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    i += k + 1;
  }
  return 1;
}
static int topic_ok(const char *t, size_t n) {
  if (n < 1 || n > SBUS_STATE_TOPIC_MAX || t[0] == '.' || t[n - 1] == '.') return 0;
  for (size_t i = 0; i < n; i++) {
    char c = t[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return 0;
    if (c == '.' && i && t[i - 1] == '.') return 0;
  }
  return 1;
}
static unsigned state_pages(size_t total) { return (unsigned)((total + SBUS_STATE_CHUNK - 1) / SBUS_STATE_CHUNK); }
static int state_subscribed(const sbus *b, const char *topic) {
  for (int i = 0; i < b->sub_n; i++) if (!strncmp(topic, b->sub[i], strlen(b->sub[i]))) return 1;
  return 0;
}
static void rstate_clear(rstate *e) { free(e->json); free(e->p_buf); memset(e, 0, sizeof *e); }
static void state_drop_sender(sbus *b, uint64_t sender) {
  for (int i = 0; i < MAX_RSTATE; i++) if (b->rs[i].used && b->rs[i].sender == sender) rstate_clear(&b->rs[i]);
}
/* One STATE message per page: topic, rev, pub_ns, total, page, pages, chunk length, chunk. peer NULL = everyone. */
static void state_send(sbus *b, const lstate *s, peer *to) {
  unsigned pages = state_pages(s->len);
  for (unsigned pg = 0; pg < pages; pg++) {
    size_t off = (size_t)pg * SBUS_STATE_CHUNK, n = s->len - off; if (n > SBUS_STATE_CHUNK) n = SBUS_STATE_CHUNK;
    uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
    w_str(&w, s->topic, SBUS_STATE_TOPIC_MAX); w_u32(&w, s->rev); w_u64(&w, s->pub_ns); w_u32(&w, s->len);
    w_u8(&w, pg); w_u8(&w, pages); w_u16(&w, (unsigned)n); w_bytes(&w, s->json + off, n);
    if (w.err) return;
    if (to) unicast_to(b, to, SBUS_STATE, out, w.n); else send_msg(b, SBUS_STATE, 0, out, w.n, NULL);
  }
}
static void state_send_all(sbus *b, peer *to) {
  for (int i = 0; i < MAX_LSTATE; i++) if (b->ls[i].used) state_send(b, &b->ls[i], to);
}
static void state_emit(sbus *b, const rstate *e, uint64_t now, const peer *p) {
  if (!state_subscribed(b, e->topic)) return;
  sbus_event ev; ev_base(&ev, SBUS_STATE, e->sender, 0, 0, e->pub_ns, now);
  char *copy = malloc((size_t)e->len + 1); if (!copy) return;
  memcpy(copy, e->json, (size_t)e->len + 1);
  snprintf(ev.u.state.topic, 64, "%s", e->topic); ev.u.state.rev = e->rev; ev.u.state.json_len = e->len; ev.u.state.json = copy;
  ev.u.state.ts_local_ns = p ? to_local(p, e->pub_ns, b->host_id) : e->pub_ns;
  push_event(b, &ev);
}
static void handle_state(sbus *b, peer *p, R *r, uint64_t now) {
  if (r->i >= r->n) return;
  unsigned tl = r->p[r->i];                       /* a topic over 63 chars is malformed: never clip it */
  if (tl > SBUS_STATE_TOPIC_MAX) return;
  char topic[64]; r_str(r, topic, sizeof topic);
  uint32_t rev = r_u32(r); uint64_t pub = r_u64(r); uint32_t total = r_u32(r);
  unsigned page = r_u8(r), pages = r_u8(r), clen = r_u16(r);
  if (r->err || !topic_ok(topic, strlen(topic)) || strlen(topic) != tl) return;
  /* the page count is never taken from the peer: it must be what the total length gives */
  if (total < 1 || total > SBUS_STATE_MAX_JSON || pages != state_pages(total) || page >= pages) return;
  unsigned want = page + 1 < pages ? SBUS_STATE_CHUNK : total - (pages - 1) * SBUS_STATE_CHUNK;
  if (clen != want || r->n - r->i != clen) return;
  rstate *e = NULL, *free_slot = NULL, *oldest = NULL; int mine = 0;
  for (int i = 0; i < MAX_RSTATE; i++) {
    rstate *c = &b->rs[i];
    if (!c->used) { if (!free_slot) free_slot = c; continue; }
    if (c->sender == p->info.sender) { mine++; if (!strcmp(c->topic, topic)) e = c; }
    if (!oldest || c->upd_ns < oldest->upd_ns) oldest = c;
  }
  if (!e) {
    if (mine >= MAX_RSTATE_PER_SENDER) return;
    e = free_slot; if (!e) { e = oldest; rstate_clear(e); }
    memset(e, 0, sizeof *e); e->used = 1; e->sender = p->info.sender; snprintf(e->topic, 64, "%s", topic);
  }
  e->upd_ns = now;
  if (e->have && !seq_newer(rev, e->rev)) return;        /* already have it, or older */
  if (e->pend && e->p_rev != rev) { if (seq_newer(e->p_rev, rev)) return; free(e->p_buf); e->p_buf = NULL; e->pend = 0; }
  if (!e->pend) {
    e->p_buf = malloc((size_t)total + 1); if (!e->p_buf) return;
    e->pend = 1; e->p_rev = rev; e->p_total = total; e->p_pages = pages; e->p_got = 0; e->p_pub = pub; memset(e->p_mask, 0, sizeof e->p_mask);
  }
  if (e->p_total != total || e->p_pages != pages) return;  /* the pages of one revision must agree */
  if (e->p_mask[page / 8] & (1u << (page % 8))) return;
  memcpy(e->p_buf + (size_t)page * SBUS_STATE_CHUNK, r->p + r->i, clen);
  e->p_mask[page / 8] |= (uint8_t)(1u << (page % 8)); e->p_got++;
  if (e->p_got < pages) return;
  e->p_buf[total] = 0; e->pend = 0;
  if (!utf8_ok((const uint8_t *)e->p_buf, total)) { free(e->p_buf); e->p_buf = NULL; if (!e->have) rstate_clear(e); return; }
  free(e->json); e->json = e->p_buf; e->p_buf = NULL; e->len = total; e->rev = rev; e->pub_ns = e->p_pub; e->have = 1;
  state_emit(b, e, now, p);
}

static void handle_ack(sbus *b, peer *p, R *r, uint64_t now) {
  sbus_event ev; ev_base(&ev, SBUS_ACK, p->info.sender, 0, 0, 0, now);
  ev.u.ack.acked_seq = r_u32(r); ev.u.ack.acked_type = (uint16_t)r_u16(r); ev.u.ack.status = (uint8_t)r_u8(r); r_u8(r); r_str(r, ev.u.ack.detail, 64);
  if (r->err) return;
  for (int i = 0; i < MAX_PENDING; i++) {
    pending *pd = &b->pend[i];
    if (!pd->used || pd->seq != ev.u.ack.acked_seq) continue;
    for (int k = 0; k < pd->expected; k++) if (pd->exp_id[k] == p->info.sender) {
      /* `done` after `accepted` keeps it confirmed; refusals are final */
      if (pd->exp_status[k] < 0 || ev.u.ack.status != SBUS_ACK_DONE) pd->exp_status[k] = ev.u.ack.status;
    }
  }
  push_event(b, &ev);
}

static void handle(sbus *b, const uint8_t *buf, size_t n, const struct sockaddr_in *src, int via_shm) {
  uint64_t now = sbus_now_ns();
  if (!via_shm && (!src || !sbus_addr_is_lan(src->sin_addr.s_addr))) return; /* spec Security: drop non-private sources; shm is same-user (0700 folder) */
  if (n < SBUS_HEADER || memcmp(buf, "SBUS", 4)) return;
  R h = {buf, n, 4, 0};
  unsigned major = r_u8(&h); r_u8(&h); unsigned type = r_u16(&h), flags = r_u16(&h), len = r_u16(&h);
  uint64_t sender = r_u64(&h); uint32_t seq = r_u32(&h); uint64_t t = r_u64(&h);
  if (sender == b->id) return;
  peer *p = find_peer(b, sender); int is_new = 0;
  if (!via_shm && p && p->via_shm) return; /* already heard through shared memory */
  if (major != 1) { /* shown, never used */
    if (!p && (type == SBUS_HELLO || type == SBUS_PRESENCE)) { p = new_peer(b, sender); is_new = 1; }
    if (p) { p->info.incompatible = 1; p->info.last_seen_ns = now; snprintf(p->info.name, 64, "?"); if (is_new) { sbus_event ev; ev_base(&ev, SBUS_EV_PEER_UP, sender, 0, 0, 0, now); push_event(b, &ev); } }
    return;
  }
  if ((flags & SBUS_FLAG_AUTH) || len > MAX_PAYLOAD || SBUS_HEADER + (size_t)len > n) return; /* no bus key support: such messages are not ours */
  R r = {buf + SBUS_HEADER, len, 0, 0};
  if (!p) {
    if (type != SBUS_HELLO && type != SBUS_PRESENCE) return;
    p = new_peer(b, sender); if (!p) return; is_new = 1;
  }
  if (src) p->addr = *src;
  if (via_shm) p->via_shm = 1;
  p->info.last_seen_ns = now;
  switch (type) {
  case SBUS_HELLO: case SBUS_PRESENCE: handle_hello(b, p, (int)type, &r, is_new, now); if (is_new && b->mt) map_publish(b); break;
  case SBUS_BYE: { sbus_event ev; ev_base(&ev, SBUS_EV_PEER_DOWN, sender, seq, 0, 0, now); push_event(b, &ev); p->used = 0; map_peer_gone(b, sender); state_drop_sender(b, sender);
                   if (b->master == sender) { b->master = 0; } break; }
  case SBUS_CAPABILITIES: {
    if (!latest_wins_ok(p, (int)type, seq)) break;
    p->info.roles = r_u32(&r); p->info.output_latency_us = r_u32(&r); r_u32(&r); p->info.clock_rank = (uint8_t)r_u8(&r);
    if (b->mt && (p->info.roles & SBUS_ROLE_MAP_OWNER) && sender < b->id) { /* two owners: the lower sender id keeps the role */
      free(b->mt); b->mt = NULL; b->map_active = 0; b->map_wants_own = 1; b->map_src = sender;
      b->cfg.roles = (b->cfg.roles & ~(uint32_t)SBUS_ROLE_MAP_OWNER) | SBUS_ROLE_MAP_VIEWER; send_caps(b);
    }
    break; }
  case SBUS_TIME_PING: case SBUS_TIME_PONG: handle_time(b, p, (int)type, &r, now); break;
  case SBUS_ACK: handle_ack(b, p, &r, now); break;
  case SBUS_QUERY: handle_query(b, p, &r, now); break;
  case SBUS_CLOCK: if (latest_wins_ok(p, (int)type, seq)) handle_clock(b, p, seq, &r, now); break;
  case SBUS_MAP_DESCRIBE: handle_map_describe(b, p, buf + SBUS_HEADER, len, now); break;
  case SBUS_MAP_SET: handle_map_set(b, p, seq, (uint8_t)flags, t, buf + SBUS_HEADER, len, now); break;
  case SBUS_PARAM_DESCRIBE: handle_describe(p, &r); break;
  case SBUS_PORTS: handle_ports(b, p, &r, now); break;
  case SBUS_PARAM_VALUES: if (latest_wins_ok(p, (int)type, seq)) handle_values(b, p, &r); break;
  case SBUS_PARAM_SET: handle_pset(b, p, seq, (uint8_t)flags, t, &r, now); break;
  case SBUS_PARAM_SUBSCRIBE: handle_subscribe(b, p, &r, now); break;
  case SBUS_CUE_GO: case SBUS_SCENE_GO: handle_cue(b, p, (int)type, seq, (uint8_t)flags, t, &r, now); break;
  case SBUS_COLOURS: case SBUS_LEVELS: if (!latest_wins_ok(p, (int)type, seq)) break; /* fallthrough */
  case SBUS_ONSET: handle_feed(b, p, (int)type, seq, (uint8_t)flags, t, &r, now); break;
  case SBUS_STATE: handle_state(b, p, &r, now); break;
  default: break; /* unknown types are ignored */
  }
}

/* ---- the bus thread ---- */
static void tick(sbus *b, uint64_t now) {
  for (int i = 0; i < MAX_SCHED; i++) if (b->sc[i].used && now >= b->sc[i].due) {
    raw_send(b, b->sc[i].buf, b->sc[i].len, b->sc[i].unicast ? &b->sc[i].to : NULL); b->sc[i].used = 0;
  }
  if (now - b->last_presence >= 1000000000ull) { b->last_presence = now; send_hello_kind(b, SBUS_PRESENCE, 1); }
  for (int i = 0; i < MAX_PEERS; i++) {
    peer *p = &b->peers[i]; if (!p->used) continue;
    if (now - p->info.last_seen_ns > PEER_TIMEOUT_NS) {
      sbus_event ev; ev_base(&ev, SBUS_EV_PEER_DOWN, p->info.sender, 0, 0, 0, now); push_event(b, &ev); p->used = 0; map_peer_gone(b, p->info.sender); state_drop_sender(b, p->info.sender);
      if (b->master == p->info.sender) b->master = 0;
      continue;
    }
    if (p->state_due && now >= p->state_due) { p->state_due = 0; state_send_all(b, p); }
  }
  if (now - b->last_state_tx >= STATE_REFRESH_NS) { b->last_state_tx = now; state_send_all(b, NULL); } /* covers a lost page */
  map_tick(b, now);
  election(b, now);
  if (b->cfg.clock_rank) {
    uint64_t every = b->is_master ? 50000000ull : 500000000ull;
    if (now - b->last_clock_tx >= every) send_clock(b, now);
  }
  /* time sync to the master, when it is on another host */
  peer *m = b->master && b->master != b->id ? find_peer(b, b->master) : NULL;
  if (m && m->info.host_id != b->host_id) {
    uint64_t every = m->pings < 8 ? 250000000ull : 1000000000ull;
    if (now - m->last_ping_ns >= every) {
      m->last_ping_ns = now; m->pings++;
      uint8_t pl[8]; W w = {pl, 0, 8, 0}; w_u64(&w, now); unicast_to(b, m, SBUS_TIME_PING, pl, 8);
    }
  }
  params_tick(b, now); pending_tick(b, now); ports_tick(b, now);
}

/* ---- shared memory: find peers in the registry, link and unlink ---- */
static void shm_unlink_peer(sbus *b, shmlink *l, uint64_t now) {
  peer *p = find_peer(b, l->id);
  if (p) { sbus_event ev; ev_base(&ev, SBUS_EV_PEER_DOWN, l->id, 0, 0, 0, now); push_event(b, &ev); p->used = 0; map_peer_gone(b, l->id); state_drop_sender(b, l->id); if (b->master == l->id) b->master = 0; }
  munmap(l->seg, sizeof(shm_seg)); l->used = 0;
}
static void shm_scan(sbus *b, uint64_t now) {
  if (!b->seg || now - b->shm_scan_ns < 50000000ull) return;
  b->shm_scan_ns = now;
  for (int i = 0; i < MAX_PEERS; i++) {
    shmlink *l = &b->links[i]; if (!l->used) continue;
    int listed = 0;
    for (int k = 0; k < SHM_REG; k++) if (atomic_load(&b->reg->ent[k].id) == l->id) listed = 1;
    if (!listed || !shm_pid_alive(l->pid)) shm_unlink_peer(b, l, now);
  }
  for (int k = 0; k < SHM_REG; k++) {
    shm_regent *e = &b->reg->ent[k]; uint64_t id = atomic_load(&e->id);
    if (!id || id == b->id || atomic_load(&e->host) != b->host_id || link_for(b, id)) continue;
    uint32_t pid = atomic_load(&e->pid); if (!shm_pid_alive(pid)) continue;
    shmlink *l = NULL; for (int i = 0; i < MAX_PEERS; i++) if (!b->links[i].used) { l = &b->links[i]; break; }
    if (!l) return;
    char path[300]; shm_path(path, sizeof path, b->shm_dir, id, "seg");
    shm_seg *sg = shm_map(path, sizeof(shm_seg), 0);
    if (!sg) continue;                                   /* not ready yet: try again next scan */
    if (sg->magic != SHM_MAGIC || sg->version != SHM_VERSION || sg->id != id) { munmap(sg, sizeof(shm_seg)); continue; } /* unknown version: UDP for that peer */
    memset(l, 0, sizeof *l); l->used = 1; l->id = id; l->pid = pid; l->seg = sg;
    shm_path(path, sizeof path, b->shm_dir, id, "k");
    l->ka.sun_family = AF_UNIX; l->ka.sun_len = (uint8_t)sizeof l->ka; snprintf(l->ka.sun_path, sizeof l->ka.sun_path, "%s", path);
    uint8_t pl[MAX_PAYLOAD], buf[SBUS_MAX_MSG]; size_t n = build(b, SBUS_HELLO, 0, pl, enc_hello(b, 1, pl), buf, NULL);
    if (n) shm_put(b, l, buf, n);
    n = build(b, SBUS_CAPABILITIES, 0, pl, enc_caps(b, pl), buf, NULL);
    if (n) shm_put(b, l, buf, n);
  }
}
static void shm_drain(sbus *b) {
  uint8_t buf[SBUS_MAX_MSG + 8];
  for (int i = 0; i < 256; i++) { size_t n = shm_ring_read(b->seg, buf); if (!n) break; handle(b, buf, n, NULL, 1); }
}

static void *thread_main(void *arg) {
  sbus *b = arg;
  struct pollfd fds[3] = {{b->msock, POLLIN, 0}, {b->usock, POLLIN, 0}, {b->ksock, POLLIN, 0}};
  uint8_t buf[2048];
  pthread_mutex_lock(&b->mu);
  while (b->running) {
    int wait = 2;
    if (b->seg) { atomic_store(&b->seg->sleeping, 1); if (shm_ring_nonempty(b->seg)) wait = 0; }
    pthread_mutex_unlock(&b->mu);
    int r = poll(fds, b->ksock >= 0 ? 3 : 2, wait);
    pthread_mutex_lock(&b->mu);
    if (b->seg) { atomic_store(&b->seg->sleeping, 0); if (b->ksock >= 0) while (recv(b->ksock, buf, sizeof buf, MSG_DONTWAIT) > 0) {} shm_drain(b); }
    if (!b->running) break;
    if (r > 0) for (int k = 0; k < 2; k++) if (fds[k].revents & POLLIN) {
      for (int again = 0; again < 64; again++) {
        struct sockaddr_in src; socklen_t sl = sizeof src;
        ssize_t n = recvfrom(fds[k].fd, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&src, &sl);
        if (n <= 0) break;
        handle(b, buf, (size_t)n, &src, 0);
      }
    }
    shm_scan(b, sbus_now_ns());
    tick(b, sbus_now_ns());
  }
  pthread_mutex_unlock(&b->mu);
  return NULL;
}

static uint64_t fnv(const void *d, size_t n) { const uint8_t *p = d; uint64_t h = 1469598103934665603ull; while (n--) { h ^= *p++; h *= 1099511628211ull; } return h; }
static uint64_t this_host(void) {
  unsigned char u[16]; struct timespec ts = {1, 0};
  extern int gethostuuid(unsigned char *, const struct timespec *);
  if (gethostuuid(u, &ts) == 0) return fnv(u, sizeof u) | 1;
  return 1;
}

/* Set up our segment, wake-up socket and registry slot. Any failure leaves seg NULL: UDP only. */
static void shm_stop(sbus *b) {
  char p[300];
  if (b->reg && b->reg_slot >= 0) { uint64_t me = b->id; atomic_compare_exchange_strong(&b->reg->ent[b->reg_slot].id, &me, 0); }
  if (b->seg || b->ksock >= 0) { shm_path(p, sizeof p, b->shm_dir, b->id, "seg"); unlink(p); shm_path(p, sizeof p, b->shm_dir, b->id, "k"); unlink(p); }
  for (int i = 0; i < MAX_PEERS; i++) if (b->links[i].used) { munmap(b->links[i].seg, sizeof(shm_seg)); b->links[i].used = 0; }
  if (b->seg) munmap(b->seg, sizeof(shm_seg));
  if (b->reg) munmap(b->reg, sizeof(shm_reg));
  if (b->ksock >= 0) close(b->ksock);
  b->seg = NULL; b->reg = NULL; b->ksock = -1; b->reg_slot = -1;
}
#define SHM_WHY(...) do { if (getenv("SBUS_SHM_DEBUG")) { fprintf(stderr, "sbus shm off: "); fprintf(stderr, __VA_ARGS__); fputc(10, stderr); } } while (0)
static void shm_start(sbus *b) {
  char path[300]; struct sockaddr_un ka; memset(&ka, 0, sizeof ka);
  if (!shm_dir(b->shm_dir, sizeof b->shm_dir, b->cfg.port)) { SHM_WHY("directory %s unusable (%s)", b->shm_dir, strerror(errno)); return; }
  shm_path(path, sizeof path, b->shm_dir, b->id, "k");
  if (strlen(path) >= sizeof ka.sun_path) { SHM_WHY("socket path too long"); return; }
  ka.sun_family = AF_UNIX; ka.sun_len = (uint8_t)sizeof ka; strcpy(ka.sun_path, path);
  b->ksock = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (b->ksock < 0) return;
  fcntl(b->ksock, F_SETFL, O_NONBLOCK);
  unlink(path);
  if (bind(b->ksock, (struct sockaddr *)&ka, sizeof ka) < 0) { SHM_WHY("bind %s: %s", path, strerror(errno)); close(b->ksock); b->ksock = -1; return; }
  shm_path(path, sizeof path, b->shm_dir, b->id, "seg");
  b->seg = shm_map(path, sizeof(shm_seg), 1);
  if (b->seg) { b->seg->version = SHM_VERSION; b->seg->id = b->id; atomic_thread_fence(memory_order_seq_cst); b->seg->magic = SHM_MAGIC; }
  b->reg = shm_reg_open(b->shm_dir);
  if (b->seg && b->reg) b->reg_slot = shm_reg_claim(b->reg, b->shm_dir, b->id, (uint32_t)getpid(), b->host_id);
  if (!b->seg || !b->reg || b->reg_slot < 0) { SHM_WHY("segment %d registry %d slot %d (%s)", b->seg != NULL, b->reg != NULL, b->reg_slot, strerror(errno)); shm_stop(b); }
}

sbus *sbus_open(const sbus_config *cfg) {
  sbus *b = calloc(1, sizeof *b); if (!b) return NULL;
  b->cfg = *cfg; if (!b->cfg.port) b->cfg.port = SBUS_PORT;
  snprintf(b->app, 64, "%s", cfg->app ? cfg->app : "app"); snprintf(b->name, 64, "%s", cfg->name ? cfg->name : b->app);
  snprintf(b->project, 64, "%s", cfg->project ? cfg->project : ""); snprintf(b->tag, 64, "%s", cfg->tag ? cfg->tag : "");
  uint64_t r; arc4random_buf(&r, sizeof r); b->id = r ? r : 1;
  b->host_id = cfg->host_id ? cfg->host_id : this_host();
  pthread_mutex_init(&b->mu, NULL); pthread_cond_init(&b->cv, NULL);
  b->group.sin_family = AF_INET; b->group.sin_port = htons(b->cfg.port);
  inet_pton(AF_INET, cfg->group ? cfg->group : SBUS_GROUP, &b->group.sin_addr);
  struct in_addr ifa; ifa.s_addr = htonl(INADDR_ANY); if (cfg->iface) inet_pton(AF_INET, cfg->iface, &ifa);
  int one = 1, ttl = 1;
  b->msock = socket(AF_INET, SOCK_DGRAM, 0); b->usock = socket(AF_INET, SOCK_DGRAM, 0);
  if (b->msock < 0 || b->usock < 0) { free(b); return NULL; }
  setsockopt(b->msock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); setsockopt(b->msock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
  struct sockaddr_in any = {0}; any.sin_family = AF_INET; any.sin_port = htons(b->cfg.port); any.sin_addr.s_addr = htonl(INADDR_ANY);
  struct ip_mreq mr; mr.imr_multiaddr = b->group.sin_addr; mr.imr_interface = ifa;
  if (bind(b->msock, (struct sockaddr *)&any, sizeof any) < 0 ||
      setsockopt(b->msock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) < 0) { close(b->msock); close(b->usock); free(b); return NULL; }
  setsockopt(b->msock, IPPROTO_IP, IP_MULTICAST_LOOP, &one, sizeof one);
  setsockopt(b->msock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
  if (cfg->iface) setsockopt(b->msock, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof ifa);
  struct sockaddr_in ua = {0}; ua.sin_family = AF_INET; ua.sin_addr = ifa; /* INADDR_ANY unless cfg->iface is set */
  if (bind(b->usock, (struct sockaddr *)&ua, sizeof ua) < 0) { close(b->msock); close(b->usock); free(b); return NULL; }
  socklen_t sl = sizeof ua; getsockname(b->usock, (struct sockaddr *)&ua, &sl); b->uport = ntohs(ua.sin_port);
  b->ksock = -1; b->reg_slot = -1;
  if (!cfg->no_shm && !getenv("SBUS_NO_SHM")) shm_start(b);
  b->t_start = sbus_now_ns();
  b->own = (sbus_clock_msg){120.0, 0.0, b->t_start, 1, 4, SBUS_CLK_PLAYING, 0, (uint8_t)cfg->clock_rank, 0, ""};
  b->running = 1;
  pthread_mutex_lock(&b->mu);
  uint8_t pl[MAX_PAYLOAD]; size_t n = enc_hello(b, 1, pl);
  send_msg(b, SBUS_HELLO, 0, pl, n, NULL);
  send_later(b, 100000000ull, SBUS_HELLO, 0, pl, n); send_later(b, 300000000ull, SBUS_HELLO, 0, pl, n);
  send_caps(b); b->last_presence = sbus_now_ns();
  b->ports_gen = 1; b->ports_dirty = 1; /* an empty list goes out right after HELLO and CAPABILITIES */
  pthread_mutex_unlock(&b->mu);
  pthread_create(&b->thread, NULL, thread_main, b);
  return b;
}

void sbus_close(sbus *b) {
  if (!b) return;
  pthread_mutex_lock(&b->mu); b->running = 0; pthread_mutex_unlock(&b->mu);
  pthread_join(b->thread, NULL);
  uint8_t pl[MAX_PAYLOAD]; size_t n = enc_hello(b, 2, pl);
  for (int i = 0; i < 3; i++) send_msg(b, SBUS_BYE, 0, pl, n, NULL);
  shm_stop(b);
  for (int i = 0; i < MAX_LSTATE; i++) free(b->ls[i].json);
  for (int i = 0; i < MAX_RSTATE; i++) rstate_clear(&b->rs[i]);
  while (b->ev_head != b->ev_tail) { sbus_event_free(&b->evq[b->ev_tail]); b->ev_tail = (b->ev_tail + 1) % EVQ; }
  close(b->msock); close(b->usock);
  pthread_mutex_destroy(&b->mu); pthread_cond_destroy(&b->cv);
  free(b->mt); free(b->mv); free(b);
}
int sbus_shm_active(const sbus *b) { return b->seg != NULL; }
int sbus_peer_transport(sbus *b, uint64_t sender) {
  pthread_mutex_lock(&b->mu);
  peer *p = find_peer(b, sender); int r = !p ? -1 : (p->via_shm && link_for(b, sender)) ? 1 : 0;
  pthread_mutex_unlock(&b->mu);
  return r;
}
uint64_t sbus_sender_id(const sbus *b) { return b->id; }
uint64_t sbus_host_id(const sbus *b) { return b->host_id; }

int sbus_poll(sbus *b, sbus_event *ev, int timeout_ms) {
  pthread_mutex_lock(&b->mu);
  if (b->ev_head == b->ev_tail && timeout_ms > 0) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000; ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(&b->cv, &b->mu, &ts);
  }
  int got = 0;
  if (b->ev_head != b->ev_tail) { *ev = b->evq[b->ev_tail]; b->ev_tail = (b->ev_tail + 1) % EVQ; got = 1; }
  pthread_mutex_unlock(&b->mu);
  return got;
}

/* ---- queries ---- */
int sbus_peers(sbus *b, sbus_peer_info *out, int max) {
  int n = 0; pthread_mutex_lock(&b->mu);
  for (int i = 0; i < MAX_PEERS && n < max; i++) if (b->peers[i].used) out[n++] = b->peers[i].info;
  pthread_mutex_unlock(&b->mu); return n;
}
int64_t sbus_peer_offset(sbus *b, uint64_t sender, int *valid) {
  pthread_mutex_lock(&b->mu); peer *p = find_peer(b, sender); int64_t o = 0; *valid = 0;
  if (p) { *valid = p->info.offset_valid; o = p->info.offset_ns; }
  pthread_mutex_unlock(&b->mu); return o;
}
uint64_t sbus_peer_to_local(sbus *b, uint64_t sender, uint64_t t) {
  pthread_mutex_lock(&b->mu); peer *p = find_peer(b, sender); uint64_t r = p ? to_local(p, t, b->host_id) : 0;
  pthread_mutex_unlock(&b->mu); return r;
}
int sbus_beat_at(sbus *b, uint64_t t, sbus_beat *o) {
  pthread_mutex_lock(&b->mu); memset(o, 0, sizeof *o);
  int bpb = 4;
  if (b->is_master) {
    o->have = 1; o->is_master = 1; o->master = b->id; o->playing = own_playing(b) != 0; o->tempo = b->own.tempo;
    o->beat = own_beat_at(b, t); o->timeline = b->own.timeline; bpb = b->own.beats_per_bar ? b->own.beats_per_bar : 4;
  } else if (b->fol_has) {
    o->have = 1; o->master = b->master; o->playing = b->f_playing; o->tempo = b->f_tempo; o->beat = shown_beat(b, t);
    o->timeline = b->f_timeline; bpb = b->f_bpb;
  }
  if (o->have) {
    double fl = floor(o->beat); o->phase = o->beat - fl;
    o->bar = (uint32_t)(fl >= 0 ? floor(fl / bpb) : 0); o->beat_in_bar = (uint32_t)(fl >= 0 ? fmod(fl, bpb) : 0);
  }
  pthread_mutex_unlock(&b->mu); return o->have;
}
void sbus_clock_set(sbus *b, double tempo, double beat, int playing, int new_timeline, int source, const char *source_name) {
  pthread_mutex_lock(&b->mu); uint64_t now = sbus_now_ns();
  b->own.tempo = tempo; b->own.beat = beat; b->own.anchor_ns = now; b->own.source = (uint8_t)source;
  snprintf(b->own.source_name, 64, "%s", source_name ? source_name : "");
  if (playing) b->own.flags |= SBUS_CLK_PLAYING; else b->own.flags &= ~SBUS_CLK_PLAYING;
  if (new_timeline) b->own.timeline++;
  if (b->cfg.clock_rank) { election(b, now); send_clock(b, now); }
  pthread_mutex_unlock(&b->mu);
}
void sbus_clock_pin(sbus *b, int pinned) {
  pthread_mutex_lock(&b->mu);
  if (pinned && !b->pinned) b->pin_seq = b->max_pin_seen + 1;
  b->pinned = pinned; if (!pinned) b->pin_seq = 0;
  uint64_t now = sbus_now_ns(); election(b, now); send_clock(b, now);
  pthread_mutex_unlock(&b->mu);
}
int sbus_clock_msg_get(sbus *b, uint64_t sender, sbus_clock_msg *out) {
  pthread_mutex_lock(&b->mu); int ok = 0;
  if (!sender) sender = b->master;
  if (sender == b->id) { own_msg(b, sbus_now_ns(), out); ok = 1; }
  else { peer *p = find_peer(b, sender); if (p && p->has_clock) { *out = p->clk; ok = 1; } }
  pthread_mutex_unlock(&b->mu); return ok;
}

/* ---- parameters API ---- */
int sbus_param_add(sbus *b, const char *key, const char *label, const char *group, const char *unit,
                   int kind, int flags, float min, float max, float def) {
  pthread_mutex_lock(&b->mu); int idx = -1;
  if (b->lp_n < MAX_PARAMS && key && strlen(key) <= SBUS_KEY_MAX) {
    lparam *l = &b->lp[b->lp_n]; memset(l, 0, sizeof *l);
    snprintf(l->key, 48, "%s", key); snprintf(l->label, 48, "%s", label ? label : key);
    snprintf(l->group, 64, "%s", group ? group : ""); snprintf(l->unit, 64, "%s", unit ? unit : "");
    l->kind = (uint8_t)kind; l->flags = (uint8_t)flags; l->min = min; l->max = max; l->def = def; l->value = def;
    idx = b->lp_n++; b->lp_gen++; b->desc_dirty = 1;
  }
  pthread_mutex_unlock(&b->mu); return idx;
}
int sbus_param_publish(sbus *b, int index, float value) {
  pthread_mutex_lock(&b->mu); int ok = -1;
  if (index >= 0 && index < b->lp_n) { b->lp[index].value = value; ok = 0; }
  pthread_mutex_unlock(&b->mu); return ok;
}
int sbus_param_value(sbus *b, int index, float *value) {
  pthread_mutex_lock(&b->mu); int ok = -1;
  if (index >= 0 && index < b->lp_n) { *value = b->lp[index].value; ok = 0; }
  pthread_mutex_unlock(&b->mu); return ok;
}
int sbus_param_subscribe(sbus *b, uint64_t target, int rate_hz) {
  pthread_mutex_lock(&b->mu); int ok = -1; outsub *s = NULL;
  for (int i = 0; i < MAX_SUBS; i++) if (b->out[i].used && b->out[i].target == target) s = &b->out[i];
  for (int i = 0; !s && i < MAX_SUBS; i++) if (!b->out[i].used) s = &b->out[i];
  if (s) { s->used = 1; s->target = target; s->rate_hz = rate_hz; b->last_sub_tx = 0; ok = 0; }
  pthread_mutex_unlock(&b->mu); return ok;
}
int sbus_param_unsubscribe(sbus *b, uint64_t target) {
  pthread_mutex_lock(&b->mu); int ok = -1;
  for (int i = 0; i < MAX_SUBS; i++) if (b->out[i].used && b->out[i].target == target) { b->out[i].used = 0; ok = 0; }
  pthread_mutex_unlock(&b->mu); return ok;
}
int sbus_peer_param(sbus *b, uint64_t sender, const char *key, float *value) {
  pthread_mutex_lock(&b->mu); int ok = -1; peer *p = find_peer(b, sender);
  if (p && p->rp_complete) for (int k = 0; k < p->rp_n; k++) if (!strcmp(p->rp[k].key, key) && p->rp[k].has_value) { *value = p->rp[k].value; ok = 0; }
  pthread_mutex_unlock(&b->mu); return ok;
}
int sbus_param_set(sbus *b, uint64_t target, const char *key, float value, uint32_t ramp_ms, int discrete) {
  uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
  pthread_mutex_lock(&b->mu); peer *p = find_peer(b, target);
  w_u64(&w, target); w_u32(&w, p ? p->rp_gen : 0); w_u16(&w, 0xFFFF); w_u16(&w, 0); w_f32(&w, value); w_u32(&w, ramp_ms); w_str(&w, key, SBUS_KEY_MAX);
  int seq = discrete ? pending_start(b, SBUS_PARAM_SET, 0, out, w.n, target, NULL) : send_msg(b, SBUS_PARAM_SET, 0, out, w.n, NULL);
  pthread_mutex_unlock(&b->mu); return seq;
}

/* ---- cues ---- */
int sbus_cue_send(sbus *b, int type, uint64_t target, const char *key, const char *target_app,
                  double at_beat, uint64_t at_ns, uint32_t timeline, uint32_t fade_ms,
                  int quantise, int quantise_n, int curve, int action) {
  uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
  w_u64(&w, target); w_f64(&w, at_beat); w_u64(&w, at_ns); w_u32(&w, timeline); w_u32(&w, fade_ms);
  w_u8(&w, (unsigned)quantise); w_u8(&w, (unsigned)quantise_n); w_u8(&w, (unsigned)curve); w_u8(&w, (unsigned)action);
  w_str(&w, key, SBUS_KEY_MAX); w_str(&w, target_app, SBUS_NAME_MAX);
  if (w.err) return -1;
  pthread_mutex_lock(&b->mu); int seq = pending_start(b, type, 0, out, w.n, target, target_app); pthread_mutex_unlock(&b->mu);
  return seq;
}
int sbus_cue_state(sbus *b, uint32_t seq, int *expected, int *confirmed, int *refused) {
  pthread_mutex_lock(&b->mu); int r = -1;
  for (int i = 0; i < MAX_PENDING; i++) if (b->pend[i].used && b->pend[i].seq == seq) {
    pending *pd = &b->pend[i]; *expected = pd->expected; *confirmed = 0; *refused = 0;
    for (int k = 0; k < pd->expected; k++) {
      if (pd->exp_status[k] == SBUS_ACK_ACCEPTED || pd->exp_status[k] == SBUS_ACK_DONE) (*confirmed)++;
      else if (pd->exp_status[k] > 1) (*refused)++;
    }
    r = pd->finished; if (*confirmed + *refused == pd->expected) r = 1;
  }
  pthread_mutex_unlock(&b->mu); return r;
}
int sbus_ack(sbus *b, const sbus_event *ev, int status, const char *detail) {
  pthread_mutex_lock(&b->mu); peer *p = find_peer(b, ev->from); int r = -1;
  if (p) { send_ack(b, p, ev->seq, ev->type, status, detail ? detail : ""); r = 0; remember(p, ev->seq, status); }
  pthread_mutex_unlock(&b->mu); return r;
}

/* ---- feeds ---- */
int sbus_send_colours(sbus *b, const char *feed, int layout, int w_, int h_, int format, uint64_t frame_ns, const uint8_t *entries, size_t nbytes) {
  size_t entry = format == 1 ? 8 : 4, cap = format == 1 ? 128 : 256;
  if ((size_t)w_ * (size_t)h_ > cap || (size_t)w_ * (size_t)h_ * entry != nbytes) return -1;
  uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
  w_u64(&w, frame_ns); w_u8(&w, (unsigned)layout); w_u8(&w, (unsigned)w_); w_u8(&w, (unsigned)h_); w_u8(&w, (unsigned)format);
  w_str(&w, feed, 31); w_bytes(&w, entries, nbytes);
  pthread_mutex_lock(&b->mu); int s = w.err ? -1 : send_msg(b, SBUS_COLOURS, 0, out, w.n, NULL); pthread_mutex_unlock(&b->mu); return s;
}
int sbus_send_levels(sbus *b, const char *feed, uint64_t block_ns, int count, const float *bands, float rms, float peak, int flags) {
  if (count < 0 || count > 32) return -1;
  uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
  w_u64(&w, block_ns); w_u8(&w, (unsigned)count); w_u8(&w, (unsigned)flags); w_f32(&w, rms); w_f32(&w, peak);
  for (int i = 0; i < count; i++) w_f32(&w, bands[i]);
  w_str(&w, feed, SBUS_NAME_MAX);
  pthread_mutex_lock(&b->mu); int s = send_msg(b, SBUS_LEVELS, 0, out, w.n, NULL); pthread_mutex_unlock(&b->mu); return s;
}
int sbus_send_onset(sbus *b, const char *feed, uint64_t onset_ns, float strength, int kind) {
  uint8_t out[MAX_PAYLOAD]; W w = {out, 0, MAX_PAYLOAD, 0};
  pthread_mutex_lock(&b->mu); uint64_t now = sbus_now_ns();
  double beat = b->is_master ? own_beat_at(b, onset_ns) : b->fol_has ? shown_beat(b, onset_ns) : NAN;
  w_u64(&w, onset_ns); w_f64(&w, beat); w_f32(&w, strength); w_u8(&w, (unsigned)kind); w_u8(&w, 0); w_str(&w, feed, SBUS_NAME_MAX);
  uint8_t buf[SBUS_MAX_MSG]; uint32_t seq; size_t n = build(b, SBUS_ONSET, 0, out, w.n, buf, &seq);
  if (n) { raw_send(b, buf, n, NULL); buf[8] |= SBUS_FLAG_RESEND; sched_add(b, now + 2000000ull, buf, n, NULL); } /* twice, 2 ms apart, same seq */
  pthread_mutex_unlock(&b->mu); return n ? (int)seq : -1;
}
/* ---- STATE API ---- */
int sbus_state_publish(sbus *b, const char *topic, const char *json, size_t len) {
  if (!topic || !json || !topic_ok(topic, strlen(topic)) || len < 1 || len > SBUS_STATE_MAX_JSON || !utf8_ok((const uint8_t *)json, len)) return -1;
  pthread_mutex_lock(&b->mu); lstate *s = NULL; int rev = -1;
  for (int i = 0; i < MAX_LSTATE; i++) if (b->ls[i].used && !strcmp(b->ls[i].topic, topic)) s = &b->ls[i];
  for (int i = 0; !s && i < MAX_LSTATE; i++) if (!b->ls[i].used) { s = &b->ls[i]; memset(s, 0, sizeof *s); }
  char *copy = s ? malloc(len + 1) : NULL;
  if (copy) {
    memcpy(copy, json, len); copy[len] = 0;
    free(s->json); s->json = copy; s->len = (uint32_t)len; s->used = 1; snprintf(s->topic, 64, "%s", topic);
    s->rev = ++b->state_rev; s->pub_ns = sbus_now_ns(); rev = (int)s->rev;
    state_send(b, s, NULL);
  }
  pthread_mutex_unlock(&b->mu); return rev;
}
int sbus_state_subscribe(sbus *b, const char *prefix) {
  if (!prefix || strlen(prefix) > SBUS_STATE_TOPIC_MAX) return -1;
  pthread_mutex_lock(&b->mu); int ok = -1;
  for (int i = 0; i < b->sub_n; i++) if (!strcmp(b->sub[i], prefix)) ok = 0;
  if (ok < 0 && b->sub_n < MAX_PREFIX) {
    snprintf(b->sub[b->sub_n++], 64, "%s", prefix); ok = 0;
    uint64_t now = sbus_now_ns();
    for (int i = 0; i < MAX_RSTATE; i++) {
      rstate *e = &b->rs[i];
      if (e->used && e->have && !strncmp(e->topic, prefix, strlen(prefix))) { peer *p = find_peer(b, e->sender); state_emit(b, e, now, p); }
    }
  }
  pthread_mutex_unlock(&b->mu); return ok;
}
int sbus_state_get(sbus *b, uint64_t sender, const char *topic, char *out, size_t size, uint64_t *ts_ns) {
  pthread_mutex_lock(&b->mu); int r = -1; const char *json = NULL; uint32_t len = 0; uint64_t ts = 0;
  if (sender == b->id) {
    for (int i = 0; i < MAX_LSTATE; i++) if (b->ls[i].used && !strcmp(b->ls[i].topic, topic)) { json = b->ls[i].json; len = b->ls[i].len; ts = b->ls[i].pub_ns; }
  } else {
    for (int i = 0; i < MAX_RSTATE; i++) if (b->rs[i].used && b->rs[i].have && b->rs[i].sender == sender && !strcmp(b->rs[i].topic, topic)) { json = b->rs[i].json; len = b->rs[i].len; ts = b->rs[i].pub_ns; }
  }
  if (json) {
    if (len + 1 > size) r = -2;
    else { memcpy(out, json, (size_t)len + 1); if (ts_ns) *ts_ns = ts; r = (int)len; }
  }
  pthread_mutex_unlock(&b->mu); return r;
}
void sbus_test_drop(sbus *b, int type, int n) {
  pthread_mutex_lock(&b->mu);
  for (int i = 0; i < 4; i++) if (b->drop_n[i] <= 0) { b->drop_type[i] = type; b->drop_n[i] = n; break; }
  pthread_mutex_unlock(&b->mu);
}

/* ---- JSON debug form ---- */
static const char *type_name(int t) {
  switch (t) {
  case SBUS_HELLO: return "HELLO"; case SBUS_BYE: return "BYE"; case SBUS_PRESENCE: return "PRESENCE"; case SBUS_CAPABILITIES: return "CAPABILITIES";
  case SBUS_TIME_PING: return "TIME_PING"; case SBUS_TIME_PONG: return "TIME_PONG"; case SBUS_ACK: return "ACK"; case SBUS_QUERY: return "QUERY";
  case SBUS_CLOCK: return "CLOCK"; case SBUS_PARAM_DESCRIBE: return "PARAM_DESCRIBE"; case SBUS_PARAM_VALUES: return "PARAM_VALUES";
  case SBUS_PARAM_SET: return "PARAM_SET"; case SBUS_PARAM_SUBSCRIBE: return "PARAM_SUBSCRIBE"; case SBUS_CUE_GO: return "CUE_GO";
  case SBUS_SCENE_GO: return "SCENE_GO"; case SBUS_COLOURS: return "COLOURS"; case SBUS_LEVELS: return "LEVELS"; case SBUS_ONSET: return "ONSET";
  case SBUS_PORTS: return "PORTS";
  case SBUS_DECK: return "DECK"; case SBUS_MAP_DESCRIBE: return "MAP_DESCRIBE"; case SBUS_MAP_SET: return "MAP_SET"; case SBUS_STATE: return "state"; /* lower case on purpose: the binding contract is {type:'state', sender, topic, json, ts} */ case SBUS_EV_PEER_UP: return "PEER_UP"; case SBUS_EV_PEER_DOWN: return "PEER_DOWN"; case SBUS_EV_MASTER: return "MASTER";
  default: return "UNKNOWN";
  }
}
static void jesc(char *o, size_t size, const char *s) {
  size_t n = strlen(o);
  for (; *s && n + 8 < size; s++) {
    if (*s == '"' || *s == '\\') { o[n++] = '\\'; o[n++] = *s; }
    else if ((unsigned char)*s < 0x20) { n += (size_t)snprintf(o + n, size - n, "\\u%04x", *s); }
    else o[n++] = *s;
  }
  o[n] = 0;
}
#define CAT(...) do { size_t _n = strlen(out); if (_n < size) snprintf(out + _n, size - _n, __VA_ARGS__); } while (0)
static double jnum(double d) { return isfinite(d) ? d : -1; }
int sbus_event_json(const sbus_event *ev, char *out, size_t size) {
  out[0] = 0;
  CAT("{\"v\":\"1.0\",\"type\":\"%s\",\"from\":\"%016llx\",\"seq\":%u,\"t\":%llu,\"rx\":%llu,\"flags\":%u", type_name(ev->type),
      (unsigned long long)ev->from, ev->seq, (unsigned long long)ev->time_ns, (unsigned long long)ev->rx_ns, ev->flags);
  switch (ev->type) {
  case SBUS_CUE_GO: case SBUS_SCENE_GO: {
    const __typeof__(ev->u.cue) *c = &ev->u.cue;
    CAT(",\"target\":\"%016llx\",\"at_beat\":%.6f,\"at_ns\":%llu,\"timeline\":%u,\"fade_ms\":%u,\"quantise\":%u,\"quantise_n\":%u,\"curve\":%u,\"action\":%u,\"key\":\"",
        (unsigned long long)c->target, jnum(c->at_beat), (unsigned long long)c->at_ns, c->timeline, c->fade_ms, c->quantise, c->quantise_n, c->curve, c->action);
    jesc(out, size, c->key); CAT("\",\"target_app\":\""); jesc(out, size, c->target_app); CAT("\"");
    break; }
  case SBUS_PORTS: CAT(",\"generation\":%u,\"count\":%d", ev->u.ports.generation, ev->u.ports.count); break;
  case SBUS_PARAM_SET:
    CAT(",\"index\":%u,\"value\":%.9g,\"ramp_ms\":%u,\"key\":\"", ev->u.pset.index, ev->u.pset.value, ev->u.pset.ramp_ms); jesc(out, size, ev->u.pset.key); CAT("\""); break;
  case SBUS_ACK:
    CAT(",\"acked_seq\":%u,\"acked_type\":\"%s\",\"status\":%u,\"detail\":\"", ev->u.ack.acked_seq, type_name(ev->u.ack.acked_type), ev->u.ack.status); jesc(out, size, ev->u.ack.detail); CAT("\""); break;
  case SBUS_MAP_SET:
    CAT(",\"op\":%u,\"id\":%u,\"status\":%u", ev->u.mset.set.op, ev->u.mset.id, ev->u.mset.status); break;
  case SBUS_MAP_DESCRIBE:
    CAT(",\"generation\":%u,\"count\":%d", ev->u.map.generation, ev->u.map.count); break;
  case SBUS_ONSET:
    CAT(",\"onset_ns\":%llu,\"beat\":%.6f,\"strength\":%.4f,\"kind\":%u,\"feed\":\"", (unsigned long long)ev->u.onset.onset_ns, jnum(ev->u.onset.beat), ev->u.onset.strength, ev->u.onset.kind); jesc(out, size, ev->u.onset.feed); CAT("\""); break;
  case SBUS_COLOURS: {
    CAT(",\"frame_ns\":%llu,\"layout\":%u,\"w\":%u,\"h\":%u,\"format\":%u,\"feed\":\"", (unsigned long long)ev->u.colours.frame_ns, ev->u.colours.layout, ev->u.colours.w, ev->u.colours.h, ev->u.colours.format);
    jesc(out, size, ev->u.colours.feed); CAT("\",\"data\":\"");
    for (int i = 0; i < ev->u.colours.nbytes; i++) CAT("%02x", ev->u.colours.data[i]);
    CAT("\""); break; }
  case SBUS_LEVELS:
    CAT(",\"rms\":%.6f,\"peak\":%.6f,\"bands\":[", ev->u.levels.rms, ev->u.levels.peak);
    for (int i = 0; i < ev->u.levels.count; i++) CAT("%s%.6f", i ? "," : "", ev->u.levels.bands[i]);
    CAT("],\"feed\":\""); jesc(out, size, ev->u.levels.feed); CAT("\""); break;
  case SBUS_STATE:
    CAT(",\"sender\":\"%016llx\",\"ts\":%llu,\"rev\":%u,\"topic\":\"", (unsigned long long)ev->from, (unsigned long long)ev->u.state.ts_local_ns, ev->u.state.rev);
    jesc(out, size, ev->u.state.topic); CAT("\",\"json\":\""); if (ev->u.state.json) jesc(out, size, ev->u.state.json); CAT("\""); break;
  default: break;
  }
  CAT("}");
  return (int)strlen(out);
}
int sbus_peers_json(sbus *b, char *out, size_t size) {
  sbus_peer_info pi[MAX_PEERS]; int n = sbus_peers(b, pi, MAX_PEERS); out[0] = 0; CAT("[");
  for (int i = 0; i < n; i++) {
    CAT("%s{\"sender\":\"%016llx\",\"host_id\":\"%016llx\",\"pid\":%u,\"state\":%u,\"incompatible\":%d,\"roles\":%u,\"output_latency_us\":%u,\"clock_rank\":%u,\"params\":%d,\"offset_valid\":%d,\"offset_ns\":%lld,\"app\":\"",
        i ? "," : "", (unsigned long long)pi[i].sender, (unsigned long long)pi[i].host_id, pi[i].pid, pi[i].state, pi[i].incompatible, pi[i].roles, pi[i].output_latency_us, pi[i].clock_rank,
        pi[i].param_count, pi[i].offset_valid, (long long)pi[i].offset_ns);
    jesc(out, size, pi[i].app); CAT("\",\"name\":\""); jesc(out, size, pi[i].name); CAT("\",\"project\":\""); jesc(out, size, pi[i].project);
    CAT("\",\"tag\":\""); jesc(out, size, pi[i].tag); CAT("\"}");
  }
  CAT("]"); return (int)strlen(out);
}

/* ---- ports: API, codec and JSON form ---- */
static const char *KIND_NAMES[10] = {"other", "stream", "bank", "param", "display", "universe", "audio", "midi", "osc", "camera"};
static const char *STATUS_NAMES[3] = {"live", "stale", "missing"};
const char *sbus_kind_name(int kind) { return kind >= 0 && kind <= 9 ? KIND_NAMES[kind] : "other"; }
static void port_set_raw(sbus_port *p, unsigned raw) { p->raw_kind = (uint8_t)raw; p->kind = raw <= 9 ? (uint8_t)raw : 0; }

int sbus_ports_encode(uint32_t generation, const char *state, const sbus_port *ports, int n,
                      uint8_t pages[][SBUS_MAX_PAYLOAD], size_t *lens, int max_pages) {
  uint8_t st[64]; W sw = {st, 0, sizeof st, 0}; w_str(&sw, state, SBUS_NAME_MAX);
  size_t hl = 8 + sw.n, pos = hl; int np = 0, cnt[32] = {0};
  if (max_pages > 32) max_pages = 32;
  for (int i = 0; i < n; i++) {
    uint8_t ent[200]; W e = {ent, 0, sizeof ent, 0}; const sbus_port *p = &ports[i];
    w_u8(&e, p->direction ? 1 : 0); w_u8(&e, p->raw_kind ? p->raw_kind : p->kind); w_u8(&e, p->status); w_u8(&e, 0);
    w_str(&e, p->name, SBUS_NAME_MAX); w_str(&e, p->project, SBUS_NAME_MAX); w_str(&e, p->tag, SBUS_NAME_MAX);
    if (pos + e.n > SBUS_MAX_PAYLOAD && cnt[np] > 0) { lens[np] = pos; if (++np >= max_pages) return -1; pos = hl; }
    memcpy(pages[np] + pos, ent, e.n); pos += e.n; cnt[np]++;
  }
  lens[np] = pos; np++;
  for (int pg = 0; pg < np; pg++) {
    W h = {pages[pg], 0, hl, 0};
    w_u32(&h, generation); w_u8(&h, (unsigned)pg); w_u8(&h, (unsigned)np); w_u16(&h, (unsigned)cnt[pg]); w_bytes(&h, st, sw.n);
  }
  return np;
}
int sbus_ports_decode(const uint8_t *payload, size_t len, uint32_t *generation, int *page, int *pages,
                      char state[64], sbus_port *out, int max) {
  R r = {payload, len, 0, 0};
  *generation = r_u32(&r); *page = (int)r_u8(&r); *pages = (int)r_u8(&r); unsigned cnt = r_u16(&r); r_str(&r, state, 64);
  if (r.err || *pages == 0 || *page >= *pages || cnt > (unsigned)max) return -1;
  for (unsigned i = 0; i < cnt; i++) {
    sbus_port *p = &out[i]; memset(p, 0, sizeof *p);
    p->direction = r_u8(&r) ? 1 : 0; port_set_raw(p, r_u8(&r)); p->status = (uint8_t)r_u8(&r); r_u8(&r);
    r_str(&r, p->name, 64); r_str(&r, p->project, 64); r_str(&r, p->tag, 64);
    if (r.err) return -1;
  }
  return (int)cnt;
}

int sbus_ports(sbus *b, const sbus_port *list, int n, const char *state) {
  if (n < 0 || n > SBUS_MAX_PORTS || (n && !list)) return -1;
  sbus_port nl[SBUS_MAX_PORTS]; char ns[64]; memset(nl, 0, sizeof nl); memset(ns, 0, sizeof ns);
  for (int i = 0; i < n; i++) { /* normalise: strings cut to the wire limit, padding zeroed, so equal lists compare equal */
    nl[i].direction = list[i].direction ? 1 : 0; nl[i].status = list[i].status;
    port_set_raw(&nl[i], list[i].raw_kind ? list[i].raw_kind : list[i].kind);
    snprintf(nl[i].name, 64, "%.63s", list[i].name); snprintf(nl[i].project, 64, "%.63s", list[i].project); snprintf(nl[i].tag, 64, "%.63s", list[i].tag);
  }
  snprintf(ns, 64, "%.63s", state ? state : "");
  pthread_mutex_lock(&b->mu);
  if (n != b->lports_n || memcmp(nl, b->lports, (size_t)n * sizeof(sbus_port)) || strcmp(ns, b->pstate)) {
    memcpy(b->lports, nl, (size_t)n * sizeof(sbus_port)); b->lports_n = n; memcpy(b->pstate, ns, 64);
    b->ports_gen++; b->ports_dirty = 1;
  }
  pthread_mutex_unlock(&b->mu); return 0;
}
int sbus_peer_ports(sbus *b, uint64_t sender, sbus_port *out, int max, char *state, size_t state_size) {
  pthread_mutex_lock(&b->mu); int r = -1;
  if (!sender || sender == b->id) {
    r = b->lports_n < max ? b->lports_n : max; memcpy(out, b->lports, (size_t)r * sizeof(sbus_port));
    if (state && state_size) snprintf(state, state_size, "%s", b->pstate);
  } else {
    peer *p = find_peer(b, sender);
    if (p && p->ports_have) {
      r = p->ports_n < max ? p->ports_n : max; memcpy(out, p->ports, (size_t)r * sizeof(sbus_port));
      if (state && state_size) snprintf(state, state_size, "%s", p->pstate);
    }
  }
  pthread_mutex_unlock(&b->mu); return r;
}

static int ports_json(const char *from, uint32_t gen, int page, int pages, const char *state, const sbus_port *ports, int n, char *out, size_t size) {
  out[0] = 0; CAT("{\"v\":\"1.0\",\"type\":\"PORTS\"");
  if (from) CAT(",\"from\":\"%s\"", from);
  CAT(",\"generation\":%u,\"page\":%d,\"pages\":%d,\"state\":\"", gen, page, pages); jesc(out, size, state); CAT("\",\"ports\":[");
  for (int i = 0; i < n; i++) {
    const sbus_port *p = &ports[i]; unsigned raw = p->raw_kind ? p->raw_kind : p->kind;
    CAT("%s{\"direction\":\"%s\",\"kind\":", i ? "," : "", p->direction ? "out" : "in");
    if (raw <= 9) CAT("\"%s\"", KIND_NAMES[raw]); else CAT("%u", raw);
    CAT(",\"name\":\""); jesc(out, size, p->name); CAT("\",\"project\":\""); jesc(out, size, p->project);
    CAT("\",\"tag\":\""); jesc(out, size, p->tag); CAT("\",\"status\":\"%s\"}", STATUS_NAMES[p->status <= 2 ? p->status : 2]);
  }
  CAT("]}");
  return strlen(out) + 16 <= size ? 0 : -1; /* -1: the output did not fit (strings may be cut) */
}
int sbus_ports_to_json(uint32_t generation, int page, int pages, const char *state, const sbus_port *ports, int n, char *out, size_t size) {
  if (ports_json(NULL, generation, page, pages, state, ports, n, out, size) < 0) { out[0] = 0; return -1; }
  return (int)strlen(out);
}
int sbus_peer_ports_json(sbus *b, uint64_t sender, char *out, size_t size) {
  sbus_port *list = malloc(sizeof(sbus_port) * SBUS_MAX_PORTS); char st[64] = ""; out[0] = 0; if (!list) return -1;
  int n = sbus_peer_ports(b, sender, list, SBUS_MAX_PORTS, st, sizeof st);
  if (n < 0) { free(list); return -1; }
  uint32_t gen = 0; char from[24]; snprintf(from, sizeof from, "%016llx", (unsigned long long)(sender ? sender : b->id));
  pthread_mutex_lock(&b->mu);
  if (!sender || sender == b->id) gen = b->ports_gen; else { peer *p = find_peer(b, sender); if (p) gen = p->ports_gen; }
  pthread_mutex_unlock(&b->mu);
  int bad = ports_json(from, gen, 0, 1, st, list, n, out, size); free(list);
  if (bad < 0) { out[0] = 0; return -1; }
  return (int)strlen(out);
}

/* A small reader for exactly the form above (any key order, unknown keys skipped). */
static const char *jw(const char *p) { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++; return p; }
static unsigned jhex4(const char **pp) { /* up to 4 hex digits of a \u escape */
  const char *p = *pp; unsigned v = 0;
  for (int k = 0; k < 4 && *p; k++) { char h = *p++; v = v * 16 + (unsigned)(h >= 'a' ? h - 'a' + 10 : h >= 'A' ? h - 'A' + 10 : h - '0'); }
  *pp = p; return v;
}
static const char *jstring(const char *p, char *out, size_t sz) { /* p at the opening quote */
  size_t n = 0; p++;
  while (*p && *p != '"') {
    char c = *p++;
    if (c == '\\' && *p) {
      c = *p++;
      if (c == 'n') c = '\n'; else if (c == 't') c = '\t'; else if (c == 'r') c = '\r';
      else if (c == 'u') {
        unsigned v = jhex4(&p);
        if (v >= 0xD800 && v < 0xDC00 && p[0] == '\\' && p[1] == 'u') { /* high surrogate: pair it with a following low one */
          const char *q = p + 2; unsigned lo = jhex4(&q);
          if (lo >= 0xDC00 && lo < 0xE000) { p = q; v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00); }
        }
        if (v >= 0xD800 && v < 0xE000) continue; /* lone surrogate: not encodable as UTF-8, dropped */
        if (v >= 0x10000) { if (out && n + 4 < sz) { out[n++] = (char)(0xF0 | (v >> 18)); out[n++] = (char)(0x80 | ((v >> 12) & 0x3F)); out[n++] = (char)(0x80 | ((v >> 6) & 0x3F)); } else continue; c = (char)(0x80 | (v & 0x3F)); }
        else if (v >= 0x800) { if (out && n + 3 < sz) { out[n++] = (char)(0xE0 | (v >> 12)); out[n++] = (char)(0x80 | ((v >> 6) & 0x3F)); } else continue; c = (char)(0x80 | (v & 0x3F)); }
        else if (v >= 0x80) { if (out && n + 2 < sz) out[n++] = (char)(0xC0 | (v >> 6)); else continue; c = (char)(0x80 | (v & 0x3F)); }
        else c = (char)v; }
    }
    if (out && n + 1 < sz) out[n++] = c;
  }
  if (out && sz) out[n] = 0;
  return *p == '"' ? p + 1 : p;
}
static const char *jskip(const char *p) {
  p = jw(p);
  if (*p == '"') return jstring(p, NULL, 0);
  if (*p == '{' || *p == '[') {
    char close = *p == '{' ? '}' : ']'; p++;
    for (;;) { p = jw(p); if (!*p) return p; if (*p == close) return p + 1; if (*p == ',' || *p == ':') { p++; continue; }
      if (*p == '}' || *p == ']') return p + 1; /* stray close bracket: end of this container */
      const char *np = jskip(p); p = np == p ? p + 1 : np; }
  }
  while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != ':') p++;
  return p;
}
/* Next member of an object: *pp starts at the opening brace or after the previous value. Returns the value or NULL at the end. */
static const char *jnext(const char **pp, char *key, size_t ks) {
  const char *p = jw(*pp);
  if (*p == '{' || *p == ',') p = jw(p + 1);
  if (*p != '"') { *pp = p; return NULL; }
  p = jstring(p, key, ks); p = jw(p); if (*p == ':') p++;
  p = jw(p); *pp = p; return p;
}
int sbus_ports_from_json(const char *json, uint32_t *generation, int *page, int *pages, char state[64], sbus_port *out, int max) {
  const char *q = jw(json), *v; char key[32]; int n = 0, ok = 0;
  if (*q != '{') return -1;
  *generation = 0; *page = 0; *pages = 1; state[0] = 0;
  while ((v = jnext(&q, key, sizeof key))) {
    if (!strcmp(key, "generation")) *generation = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(key, "page")) *page = atoi(v);
    else if (!strcmp(key, "pages")) *pages = atoi(v);
    else if (!strcmp(key, "state") && *v == '"') jstring(v, state, 64);
    else if (!strcmp(key, "ports") && *v == '[') {
      ok = 1; const char *a = jw(v + 1);
      for (;;) {
        a = jw(a); if (*a == ',') { a++; continue; }
        if (*a != '{') break;
        if (n >= max) return -1;
        sbus_port *p = &out[n++]; memset(p, 0, sizeof *p); char k2[32], tmp[32]; const char *o = a, *w;
        while ((w = jnext(&o, k2, sizeof k2))) {
          if (!strcmp(k2, "direction") && *w == '"') { jstring(w, tmp, sizeof tmp); p->direction = !strcmp(tmp, "out"); }
          else if (!strcmp(k2, "kind")) {
            if (*w == '"') { jstring(w, tmp, sizeof tmp); unsigned raw = 0; for (unsigned i = 0; i < 10; i++) if (!strcmp(tmp, KIND_NAMES[i])) raw = i; port_set_raw(p, raw); }
            else port_set_raw(p, (unsigned)strtoul(w, NULL, 10) & 0xFF);
          }
          else if (!strcmp(k2, "status") && *w == '"') { jstring(w, tmp, sizeof tmp); p->status = !strcmp(tmp, "stale") ? 1 : !strcmp(tmp, "missing") ? 2 : 0; }
          else if (!strcmp(k2, "name") && *w == '"') jstring(w, p->name, 64);
          else if (!strcmp(k2, "project") && *w == '"') jstring(w, p->project, 64);
          else if (!strcmp(k2, "tag") && *w == '"') jstring(w, p->tag, 64);
          o = jskip(w);
        }
        a = jskip(a);
      }
    }
    q = jskip(v);
  }
  return ok ? n : -1;
}

/* ---- mappings API ---- */
int sbus_map_own(sbus *b, int remote_edits, uint32_t generation) {
  pthread_mutex_lock(&b->mu); int r = 0;
  for (int i = 0; i < MAX_PEERS; i++) if (b->peers[i].used && (b->peers[i].info.roles & SBUS_ROLE_MAP_OWNER)) { b->map_wants_own = 1; b->map_src = b->peers[i].info.sender; r = -1; }
  if (r == 0 && !b->mt && (b->mt = calloc(1, sizeof *b->mt))) {
    sbm_table_init(b->mt, generation ? generation : (uint32_t)time(NULL)); b->mt->remote_edits = remote_edits;
    b->cfg.roles = (b->cfg.roles & ~(uint32_t)SBUS_ROLE_MAP_VIEWER) | SBUS_ROLE_MAP_OWNER;
    send_caps(b); map_publish(b); map_pages_out(b, 4);
  }
  pthread_mutex_unlock(&b->mu); return r;
}
void sbus_map_remote_edits(sbus *b, int on) { pthread_mutex_lock(&b->mu); if (b->mt) b->mt->remote_edits = on; pthread_mutex_unlock(&b->mu); }
int sbus_map_apply(sbus *b, const sbm_set *s, uint32_t *id) {
  pthread_mutex_lock(&b->mu); int r = -1;
  if (b->mt) {
    int save = b->mt->remote_edits; b->mt->remote_edits = 1; r = sbm_apply_set(b->mt, s, id); b->mt->remote_edits = save;
    if (r == SBM_ACK_DONE) { map_publish(b); map_pages_out(b, 4); }
  }
  pthread_mutex_unlock(&b->mu); return r;
}
int sbus_map_send(sbus *b, uint64_t owner, const sbm_set *s) {
  uint8_t out[MAX_PAYLOAD]; pthread_mutex_lock(&b->mu); int seq = -1;
  if (!owner) owner = b->map_src;
  if (owner) {
    sbm_set c = *s; c.target = owner; if (!c.generation && b->mv) c.generation = b->mv->table.generation;
    int n = sbm_encode_set(&c, out, sizeof out);
    if (n > 0) seq = pending_start(b, SBUS_MAP_SET, 0, out, (size_t)n, owner, NULL);
  }
  pthread_mutex_unlock(&b->mu); return seq;
}
int sbus_map_info(sbus *b, sbus_map_status *o) {
  memset(o, 0, sizeof *o); pthread_mutex_lock(&b->mu);
  if (b->mt) { o->is_owner = 1; o->owner = b->id; snprintf(o->owner_name, 64, "%s", b->name); o->generation = b->mt->generation; o->count = b->mt->count; o->complete = 1; }
  else {
    o->owned_elsewhere = b->map_wants_own; o->owner = b->map_src; peer *p = b->map_src ? find_peer(b, b->map_src) : NULL;
    if (p) snprintf(o->owner_name, 64, "%s", p->info.name);
    if (b->mv) { o->generation = b->mv->table.generation; o->count = b->mv->table.count; o->complete = b->mv->complete; o->owner_away = b->mv->owner_away; }
  }
  pthread_mutex_unlock(&b->mu); return o->owner != 0 || o->complete;
}
int sbus_map_get(sbus *b, int index, sbm_mapping *out) {
  pthread_mutex_lock(&b->mu); const sbm_table *t = b->mt ? b->mt : b->mv ? &b->mv->table : NULL;
  int r = -1; if (t && index >= 0 && index < t->count) { *out = t->entries[index]; r = 0; }
  pthread_mutex_unlock(&b->mu); return r;
}
static void jident(char *out, size_t size, const sbm_identity *i) {
  CAT("{\"kind\":%u,\"project\":\"", i->kind); jesc(out, size, i->project); CAT("\",\"tag\":\""); jesc(out, size, i->tag); CAT("\",\"key\":\""); jesc(out, size, i->key); CAT("\"}");
}
int sbus_map_json(sbus *b, char *out, size_t size) {
  sbus_map_status in; sbus_map_info(b, &in); out[0] = 0;
  CAT("{\"owner\":\"%016llx\",\"owner_name\":\"", (unsigned long long)in.owner); jesc(out, size, in.owner_name);
  CAT("\",\"is_owner\":%d,\"owned_elsewhere\":%d,\"owner_away\":%d,\"generation\":%u,\"count\":%d,\"mappings\":[", in.is_owner, in.owned_elsewhere, in.owner_away, in.generation, in.count);
  static const char *states[] = {"live", "away", "hidden", "removed"};
  for (int i = 0; i < in.count; i++) {
    sbm_mapping m; if (sbus_map_get(b, i, &m)) break;
    CAT("%s{\"id\":%u,\"state\":\"%s\",\"enabled\":%d,\"gain\":%.6g,\"centre\":%.6g,\"range\":%.6g,\"smooth_ms\":%u,\"when_lost\":%u,\"src\":",
        i ? "," : "", m.id, states[m.state & 3], m.enabled, (double)m.gain, (double)m.centre, (double)m.range, m.smooth_ms, m.when_lost);
    jident(out, size, &m.src); CAT(",\"dst\":"); jident(out, size, &m.dst); CAT("}");
  }
  CAT("]}"); return (int)strlen(out);
}

/* MAP_SET from text, for bus-monitor and the bindings: "op=add|change|remove|enable [id=N] [enabled=0|1] [gain=F] [centre=F] [range=F]
 * [smooth=MS] [lost=hold|centre|zero] src=KIND|PROJECT|TAG|KEY dst=KIND|PROJECT|TAG|KEY", KIND = param|cv|feed|cue|channel. Returns seq or -1. */
static int map_ident_parse(const char *v, sbm_identity *o) {
  char f[4][SBM_KEY_MAX + SBM_NAME_MAX + 8]; int n = 0; const char *s = v;
  while (n < 4) { const char *e = strchr(s, '|'); size_t l = e ? (size_t)(e - s) : strlen(s); if (l >= sizeof f[0]) return -1; memcpy(f[n], s, l); f[n][l] = 0; n++; if (!e) break; s = e + 1; }
  if (n != 4) return -1;
  memset(o, 0, sizeof *o);
  o->kind = !strcmp(f[0], "param") ? SBM_KIND_PARAM : !strcmp(f[0], "cv") ? SBM_KIND_CV : !strcmp(f[0], "feed") ? SBM_KIND_FEED : !strcmp(f[0], "cue") ? SBM_KIND_CUE : !strcmp(f[0], "channel") ? SBM_KIND_CHANNEL : (uint8_t)atoi(f[0]);
  snprintf(o->project, sizeof o->project, "%s", f[1]); snprintf(o->tag, sizeof o->tag, "%s", f[2]); snprintf(o->key, sizeof o->key, "%s", f[3]);
  return 0;
}
static int map_text_parse(const char *text, sbm_set *out) {
  sbm_set s; memset(&s, 0, sizeof s); s.m.enabled = 1; s.m.gain = 1; s.m.range = 1;
  char *copy = strdup(text); if (!copy) return -1; int ok = 1, have_op = 0; char *sp = NULL;
  for (char *t = strtok_r(copy, " ", &sp); t && ok; t = strtok_r(NULL, " ", &sp)) {
    char *eq = strchr(t, '='); if (!eq) { ok = 0; break; } *eq = 0; const char *k = t, *v = eq + 1;
    if (!strcmp(k, "op")) {
      have_op = 1;
      if (!strcmp(v, "add")) s.op = SBM_OP_ADD; else if (!strcmp(v, "change")) s.op = SBM_OP_CHANGE;
      else if (!strcmp(v, "remove")) s.op = SBM_OP_REMOVE; else if (!strcmp(v, "enable")) s.op = SBM_OP_ENABLE; else have_op = 0;
    }
    else if (!strcmp(k, "id")) s.id = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(k, "enabled")) s.m.enabled = (uint8_t)atoi(v);
    else if (!strcmp(k, "gain")) s.m.gain = (float)atof(v);
    else if (!strcmp(k, "centre")) s.m.centre = (float)atof(v);
    else if (!strcmp(k, "range")) s.m.range = (float)atof(v);
    else if (!strcmp(k, "smooth")) s.m.smooth_ms = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(k, "lost")) s.m.when_lost = !strcmp(v, "centre") ? SBM_LOST_CENTRE : !strcmp(v, "zero") ? SBM_LOST_ZERO : SBM_LOST_HOLD;
    else if (!strcmp(k, "src")) ok = map_ident_parse(v, &s.m.src) == 0;
    else if (!strcmp(k, "dst")) ok = map_ident_parse(v, &s.m.dst) == 0;
    else ok = 0;
  }
  free(copy); *out = s;
  return ok && have_op ? 0 : -1;
}
int sbus_map_send_text(sbus *b, uint64_t owner, const char *text) {
  sbm_set s; return map_text_parse(text, &s) == 0 ? sbus_map_send(b, owner, &s) : -1;
}
/* The owner's own edit from text (same grammar as MAP_SET). Returns an SBM_ACK_* status, SBM_ACK_MALFORMED for bad text, -1 if not the owner. *id gets the row id. */
int sbus_map_apply_text(sbus *b, const char *text, uint32_t *id) {
  sbm_set s; uint32_t dummy = 0; if (map_text_parse(text, &s)) return SBM_ACK_MALFORMED;
  return sbus_map_apply(b, &s, id ? id : &dummy);
}
