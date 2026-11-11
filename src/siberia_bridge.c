/* OSC and MIDI bridge logic for Siberia Bus. See include/siberia_bridge.h and docs/bridge.md. */
#include "siberia_bridge.h"
#include <arpa/inet.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_RULES 256
#define MAX_TOK 16

enum { R_OSC_PARAM, R_OSC_CUE, R_MIDI_PARAM, R_MIDI_CUE, R_OUT_OSC, R_OUT_MIDI };
enum { M_CC, M_NOTE };

typedef struct {
  int kind;
  char addr[96];          /* OSC address */
  int midi_num, chan;     /* chan 0..15, -1 = any (output: 0) */
  char app[64], key[48];
  float lo, hi;
  int have;               /* out: last value known */
  float last;
} rule;

typedef struct { uint64_t sender; int active; } sub;

struct sbr {
  pthread_mutex_t mu;
  sbus *b;
  rule rules[MAX_RULES];
  int nrules;
  sbr_send_fn osc_fn, midi_fn;
  void *osc_user, *midi_user;
  sbr_stats st;
  int p_osc_in, p_osc_out, p_midi_in, p_midi_out, p_rules, p_learning;
  sbr_stats published;
  /* learn */
  int learning, learn_param;
  char l_app[64], l_key[48];
  float l_lo, l_hi;
  char learned[256];
  /* peer cache */
  sbus_peer_info peers[64];
  int npeers;
  uint64_t peers_at;
  sub subs[32];
  int nsubs;
  uint64_t last_params_ns;
};

/* ---- peers ---- */

static void refresh_peers(sbr *r, int force) {
  uint64_t now = sbus_now_ns();
  if (!force && r->peers_at && now - r->peers_at < 200000000ull) return;
  r->npeers = sbus_peers(r->b, r->peers, 64);
  if (r->npeers < 0) r->npeers = 0;
  r->peers_at = now;
}

/* The peer whose app id is `app`, matching also by instance name; 0 when none. */
static uint64_t find_target(sbr *r, const char *app) {
  refresh_peers(r, 0);
  for (int i = 0; i < r->npeers; i++)
    if (!strcmp(r->peers[i].app, app) || !strcmp(r->peers[i].name, app)) return r->peers[i].sender;
  return 0;
}

/* ---- parsing the mapping ---- */

static int tokenize(char *line, char **tok, int max) {
  int n = 0;
  char *p = line;
  while (*p && n < max) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p || *p == '#') break;
    tok[n++] = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    if (*p) *p++ = 0;
  }
  return n;
}

static int is_num(const char *s, double *v) {
  char *end;
  *v = strtod(s, &end);
  return *s && !*end;
}

#define FAIL(...) do { snprintf(err, err_size, __VA_ARGS__); return -1; } while (0)

/* tok[i..n): [lo hi] */
static int parse_range(char **tok, int i, int n, rule *q, char *err, size_t err_size) {
  q->lo = 0; q->hi = 1;
  if (i == n) return 0;
  double lo, hi;
  if (n - i != 2 || !is_num(tok[i], &lo) || !is_num(tok[i + 1], &hi)) FAIL("expected `lo hi` numbers, got `%s`", tok[i]);
  if (lo == hi) FAIL("range lo and hi are equal");
  q->lo = (float)lo; q->hi = (float)hi;
  return 0;
}

/* tok[i..n): <cc|note> <n> [ch <c>] [rest...]; sets *next to the first token after it. */
static int parse_midi(char **tok, int i, int n, rule *q, int *next, char *err, size_t err_size) {
  double num, c;
  if (i + 1 >= n || !is_num(tok[i + 1], &num) || num < 0 || num > 127) FAIL("midi needs `cc|note <0..127>`");
  if (strcmp(tok[i], "cc") && strcmp(tok[i], "note")) FAIL("midi type must be cc or note, got `%s`", tok[i]);
  int type = !strcmp(tok[i], "cc") ? M_CC : M_NOTE;
  q->midi_num = (int)num;
  q->chan = -1;
  i += 2;
  if (i < n && !strcmp(tok[i], "ch")) {
    if (i + 1 >= n || !is_num(tok[i + 1], &c) || c < 1 || c > 16) FAIL("ch needs 1..16");
    q->chan = (int)c - 1;
    i += 2;
  }
  *next = i;
  return type;
}

static int parse_target(char **tok, int i, int n, rule *q, char *err, size_t err_size) {
  if (i + 3 > n) FAIL("target needs `param|cue <app> <key>`");
  snprintf(q->app, sizeof q->app, "%s", tok[i + 1]);
  snprintf(q->key, sizeof q->key, "%s", tok[i + 2]);
  return 0;
}

int sbr_add_rule(sbr *r, const char *text, char *err, size_t err_size) {
  char buf[512], *tok[MAX_TOK];
  snprintf(buf, sizeof buf, "%s", text);
  int n = tokenize(buf, tok, MAX_TOK);
  if (n == 0) return 0; /* blank or comment */
  int arrow = -1;
  for (int i = 0; i < n; i++) if (!strcmp(tok[i], "=>")) { arrow = i; break; }
  if (arrow < 0) FAIL("missing `=>`");
  rule q;
  memset(&q, 0, sizeof q);
  q.chan = -1;
  int i = arrow + 1, next;
  if (!strcmp(tok[0], "osc")) {
    if (arrow != 2 || tok[1][0] != '/') FAIL("osc needs one address starting with /");
    snprintf(q.addr, sizeof q.addr, "%s", tok[1]);
    if (i >= n) FAIL("missing target after =>");
    if (!strcmp(tok[i], "param")) { q.kind = R_OSC_PARAM; if (parse_target(tok, i, n, &q, err, err_size) || parse_range(tok, i + 3, n, &q, err, err_size)) return -1; }
    else if (!strcmp(tok[i], "cue")) { q.kind = R_OSC_CUE; if (parse_target(tok, i, n, &q, err, err_size)) return -1; if (n != i + 3) FAIL("cue takes `<app> <key>` only"); }
    else FAIL("target must be param or cue, got `%s`", tok[i]);
  } else if (!strcmp(tok[0], "midi")) {
    int m = parse_midi(tok, 1, arrow, &q, &next, err, err_size);
    if (m < 0) return -1;
    if (next != arrow) FAIL("unexpected `%s` before =>", tok[next]);
    if (i >= n) FAIL("missing target after =>");
    if (!strcmp(tok[i], "param")) {
      if (m != M_CC) FAIL("a note maps to a cue, not a param");
      q.kind = R_MIDI_PARAM;
      if (parse_target(tok, i, n, &q, err, err_size) || parse_range(tok, i + 3, n, &q, err, err_size)) return -1;
    } else if (!strcmp(tok[i], "cue")) {
      if (m != M_NOTE) FAIL("a cc maps to a param, not a cue");
      q.kind = R_MIDI_CUE;
      if (parse_target(tok, i, n, &q, err, err_size)) return -1;
      if (n != i + 3) FAIL("cue takes `<app> <key>` only");
    } else FAIL("target must be param or cue, got `%s`", tok[i]);
    q.midi_num |= m << 8; /* remember cc or note in bit 8 */
  } else if (!strcmp(tok[0], "param")) {
    if (arrow != 3) FAIL("param needs `<app> <key>` before =>");
    snprintf(q.app, sizeof q.app, "%s", tok[1]);
    snprintf(q.key, sizeof q.key, "%s", tok[2]);
    if (i >= n) FAIL("missing target after =>");
    if (!strcmp(tok[i], "osc")) {
      if (i + 1 >= n || tok[i + 1][0] != '/') FAIL("osc needs an address starting with /");
      q.kind = R_OUT_OSC;
      snprintf(q.addr, sizeof q.addr, "%s", tok[i + 1]);
      if (parse_range(tok, i + 2, n, &q, err, err_size)) return -1;
    } else if (!strcmp(tok[i], "midi")) {
      q.kind = R_OUT_MIDI;
      int m = parse_midi(tok, i + 1, n, &q, &next, err, err_size);
      if (m < 0) return -1;
      if (m != M_CC) FAIL("midi out supports cc only");
      if (q.chan < 0) q.chan = 0;
      if (parse_range(tok, next, n, &q, err, err_size)) return -1;
    } else FAIL("output must be osc or midi, got `%s`", tok[i]);
  } else FAIL("a rule starts with osc, midi or param, got `%s`", tok[0]);
  pthread_mutex_lock(&r->mu);
  if (r->nrules >= MAX_RULES) { pthread_mutex_unlock(&r->mu); FAIL("too many rules (max %d)", MAX_RULES); }
  r->rules[r->nrules++] = q;
  pthread_mutex_unlock(&r->mu);
  return 0;
}

int sbr_load(sbr *r, const char *path, char *err, size_t err_size) {
  FILE *f = fopen(path, "r");
  if (!f) { snprintf(err, err_size, "%s: cannot open", path); return -1; }
  char line[512], why[200];
  int ln = 0;
  while (fgets(line, sizeof line, f)) {
    ln++;
    if (sbr_add_rule(r, line, why, sizeof why)) { snprintf(err, err_size, "%s:%d: %s", path, ln, why); fclose(f); return -1; }
  }
  fclose(f);
  return 0;
}

int sbr_rule_count(sbr *r) { pthread_mutex_lock(&r->mu); int n = r->nrules; pthread_mutex_unlock(&r->mu); return n; }

/* ---- lifecycle ---- */

sbr *sbr_create(sbus *b) {
  sbr *r = calloc(1, sizeof *r);
  if (!r) return NULL;
  pthread_mutex_init(&r->mu, NULL);
  r->b = b;
  r->p_osc_in = sbus_param_add(b, "osc_in", "OSC in", "bridge", "msg", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  r->p_osc_out = sbus_param_add(b, "osc_out", "OSC out", "bridge", "msg", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  r->p_midi_in = sbus_param_add(b, "midi_in", "MIDI in", "bridge", "msg", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  r->p_midi_out = sbus_param_add(b, "midi_out", "MIDI out", "bridge", "msg", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  r->p_rules = sbus_param_add(b, "rules", "Rules", "bridge", "", SBUS_PARAM_INT, 0, 0, 256, 0);
  r->p_learning = sbus_param_add(b, "learning", "Learning", "bridge", "", SBUS_PARAM_BOOL, 0, 0, 1, 0);
  return r;
}

void sbr_destroy(sbr *r) {
  if (!r) return;
  pthread_mutex_destroy(&r->mu);
  free(r);
}

void sbr_set_osc_out(sbr *r, sbr_send_fn fn, void *user) { pthread_mutex_lock(&r->mu); r->osc_fn = fn; r->osc_user = user; pthread_mutex_unlock(&r->mu); }
void sbr_set_midi_out(sbr *r, sbr_send_fn fn, void *user) { pthread_mutex_lock(&r->mu); r->midi_fn = fn; r->midi_user = user; pthread_mutex_unlock(&r->mu); }

/* ---- acting on the bus ---- */

static float clamp01(float t) { return t < 0 ? 0 : t > 1 ? 1 : t; }

/* An out rule for the same value should not send back what it just set. */
static void note_value(sbr *r, const char *app, const char *key, float v) {
  for (int i = 0; i < r->nrules; i++) {
    rule *q = &r->rules[i];
    if ((q->kind == R_OUT_OSC || q->kind == R_OUT_MIDI) && !strcmp(q->app, app) && !strcmp(q->key, key)) { q->have = 1; q->last = v; }
  }
}

static int do_param(sbr *r, const rule *q, float t) {
  uint64_t target = find_target(r, q->app);
  if (!target) { r->st.unresolved++; return 0; }
  float v = q->lo + clamp01(t) * (q->hi - q->lo);
  if (sbus_param_set(r->b, target, q->key, v, 0, 0) < 0) return 0;
  note_value(r, q->app, q->key, v);
  r->st.applied++;
  return 1;
}

static int do_cue(sbr *r, const rule *q) {
  if (!find_target(r, q->app)) { r->st.unresolved++; return 0; }
  if (sbus_cue_send(r->b, SBUS_CUE_GO, 0, q->key, q->app, 0, 0, 0, 0, 0, 0, 0, 0) < 0) return 0;
  r->st.applied++;
  return 1;
}

/* ---- learn ---- */

int sbr_learn(sbr *r, const char *spec, char *err, size_t err_size) {
  char buf[256], *tok[MAX_TOK];
  snprintf(buf, sizeof buf, "%s", spec);
  int n = tokenize(buf, tok, MAX_TOK);
  rule q;
  memset(&q, 0, sizeof q);
  if (n < 3) FAIL("learn needs `param <app> <key> [lo hi]` or `cue <app> <key>`");
  int param = !strcmp(tok[0], "param");
  if (!param && strcmp(tok[0], "cue")) FAIL("learn target must be param or cue, got `%s`", tok[0]);
  if (parse_target(tok, 0, n, &q, err, err_size)) return -1;
  if (param) { if (parse_range(tok, 3, n, &q, err, err_size)) return -1; }
  else if (n != 3) FAIL("cue takes `<app> <key>` only");
  pthread_mutex_lock(&r->mu);
  r->learning = 1; r->learn_param = param;
  snprintf(r->l_app, sizeof r->l_app, "%s", q.app);
  snprintf(r->l_key, sizeof r->l_key, "%s", q.key);
  r->l_lo = q.lo; r->l_hi = q.hi;
  pthread_mutex_unlock(&r->mu);
  return 0;
}

int sbr_take_learned(sbr *r, char *line, size_t size) {
  pthread_mutex_lock(&r->mu);
  int got = r->learned[0] != 0;
  if (got) { snprintf(line, size, "%s", r->learned); r->learned[0] = 0; }
  pthread_mutex_unlock(&r->mu);
  return got;
}

/* Bind the armed target to a source: builds the rule text, adds it and keeps the text for saving. Locked. */
static void learn_bind(sbr *r, const char *source_text) {
  char line[256], err[100];
  if (r->learn_param) snprintf(line, sizeof line, "%s => param %s %s %g %g", source_text, r->l_app, r->l_key, (double)r->l_lo, (double)r->l_hi);
  else snprintf(line, sizeof line, "%s => cue %s %s", source_text, r->l_app, r->l_key);
  r->learning = 0;
  pthread_mutex_unlock(&r->mu);
  if (sbr_add_rule(r, line, err, sizeof err) == 0) {
    pthread_mutex_lock(&r->mu);
    snprintf(r->learned, sizeof r->learned, "%s", line);
    pthread_mutex_unlock(&r->mu);
  }
  pthread_mutex_lock(&r->mu);
}

/* ---- OSC in ---- */

static int pad4(int n) { return (n + 4) & ~3; }

static int read_string(const uint8_t *buf, int at, int size, const char **out) {
  int end = at;
  while (end < size && buf[end]) end++;
  if (end >= size) return -1;
  *out = (const char *)buf + at;
  return at + pad4(end - at);
}

/* One message into (address, value, has_value). Returns 0 when it is not a message we understand. */
static int osc_message(const uint8_t *buf, int size, const char **address, float *v, int *has) {
  const char *types;
  int at = read_string(buf, 0, size, address);
  if (at < 0 || (*address)[0] != '/') return 0;
  *has = 0; *v = 0;
  if (at >= size) return 1; /* no type tag string: an old-style message with no arguments */
  at = read_string(buf, at, size, &types);
  if (at < 0 || types[0] != ',') return 0;
  char t = types[1];
  if (t == 'f' || t == 'i') {
    if (at + 4 > size) return 0;
    uint32_t raw;
    memcpy(&raw, buf + at, 4);
    raw = ntohl(raw);
    if (t == 'f') memcpy(v, &raw, 4); else *v = (float)(int32_t)raw;
    *has = 1;
  } else if (t == 'd') {
    if (at + 8 > size) return 0;
    uint64_t raw;
    memcpy(&raw, buf + at, 8);
    raw = ntohll(raw);
    double d;
    memcpy(&d, &raw, 8);
    *v = (float)d; *has = 1;
  } else if (t == 'T') { *v = 1; *has = 1; }
  else if (t == 'F') { *v = 0; *has = 1; }
  else if (t != 0) return 0;
  return 1;
}

static int osc_dispatch(sbr *r, const uint8_t *buf, int size) {
  if (size >= 16 && !memcmp(buf, "#bundle", 8)) {
    int sent = 0;
    for (int at = 16; at + 4 <= size;) {
      uint32_t len;
      memcpy(&len, buf + at, 4);
      len = ntohl(len);
      at += 4;
      if (len > (uint32_t)(size - at)) break;
      sent += osc_dispatch(r, buf + at, (int)len);
      at += (int)len;
    }
    return sent;
  }
  const char *address;
  float v;
  int has;
  if (!osc_message(buf, size, &address, &v, &has)) return 0;
  r->st.osc_in++;
  if (r->learning) { char src[128]; snprintf(src, sizeof src, "osc %s", address); learn_bind(r, src); }
  int sent = 0;
  for (int i = 0; i < r->nrules; i++) {
    rule q = r->rules[i];
    if ((q.kind != R_OSC_PARAM && q.kind != R_OSC_CUE) || strcmp(q.addr, address)) continue;
    if (q.kind == R_OSC_PARAM) { if (has) sent += do_param(r, &q, v); }
    else if (!has || v != 0) sent += do_cue(r, &q);
  }
  return sent;
}

int sbr_osc_in(sbr *r, const uint8_t *packet, size_t n) {
  pthread_mutex_lock(&r->mu);
  int sent = osc_dispatch(r, packet, (int)n);
  pthread_mutex_unlock(&r->mu);
  return sent;
}

/* ---- MIDI in ---- */

int sbr_midi_in(sbr *r, const uint8_t *msg, size_t n) {
  if (n < 3) return 0;
  int status = msg[0] & 0xF0, chan = msg[0] & 0x0F, num = msg[1] & 0x7F, val = msg[2] & 0x7F;
  int type;
  if (status == 0xB0) type = M_CC;
  else if (status == 0x90) type = M_NOTE;
  else if (status == 0x80) { val = 0; type = M_NOTE; }
  else return 0;
  pthread_mutex_lock(&r->mu);
  r->st.midi_in++;
  if (r->learning && ((r->learn_param && type == M_CC) || (!r->learn_param && type == M_NOTE && val > 0))) {
    char src[64];
    snprintf(src, sizeof src, "midi %s %d ch %d", type == M_CC ? "cc" : "note", num, chan + 1);
    learn_bind(r, src);
  }
  int sent = 0;
  for (int i = 0; i < r->nrules; i++) {
    rule q = r->rules[i];
    if (q.kind != R_MIDI_PARAM && q.kind != R_MIDI_CUE) continue;
    if ((q.midi_num >> 8) != type || (q.midi_num & 0xFF) != num || (q.chan >= 0 && q.chan != chan)) continue;
    if (q.kind == R_MIDI_PARAM) sent += do_param(r, &q, (float)val / 127.0f);
    else if (val > 0) sent += do_cue(r, &q);
  }
  pthread_mutex_unlock(&r->mu);
  return sent;
}

/* ---- out ---- */

static int osc_float(uint8_t *buf, size_t size, const char *addr, float v) {
  int n = (int)strlen(addr), a = pad4(n);
  if ((size_t)(a + 8) > size) return -1;
  memset(buf, 0, (size_t)(a + 8));
  memcpy(buf, addr, (size_t)n);
  buf[a] = ','; buf[a + 1] = 'f';
  uint32_t bits;
  memcpy(&bits, &v, 4);
  bits = htonl(bits);
  memcpy(buf + a + 4, &bits, 4);
  return a + 8;
}

static void subscribe_to(sbr *r, uint64_t sender) {
  for (int i = 0; i < r->nsubs; i++) if (r->subs[i].sender == sender) return;
  if (r->nsubs < 32 && sbus_param_subscribe(r->b, sender, 30) >= 0) r->subs[r->nsubs++].sender = sender;
}

static void pump_out(sbr *r) {
  for (int i = 0; i < r->nrules; i++) {
    rule *q = &r->rules[i];
    if (q->kind != R_OUT_OSC && q->kind != R_OUT_MIDI) continue;
    uint64_t target = find_target(r, q->app);
    if (!target) continue;
    subscribe_to(r, target);
    float v;
    if (sbus_peer_param(r->b, target, q->key, &v) != 0) continue;
    if (q->have && fabsf(v - q->last) < 1e-6f) continue;
    q->have = 1; q->last = v;
    float t = clamp01((v - q->lo) / (q->hi - q->lo));
    uint8_t out[160];
    if (q->kind == R_OUT_OSC) {
      int n = osc_float(out, sizeof out, q->addr, t);
      if (n > 0 && r->osc_fn) { r->osc_fn(r->osc_user, out, (size_t)n); r->st.osc_out++; }
    } else if (r->midi_fn) {
      out[0] = (uint8_t)(0xB0 | q->chan); out[1] = (uint8_t)(q->midi_num & 0x7F); out[2] = (uint8_t)lroundf(t * 127.0f);
      r->midi_fn(r->midi_user, out, 3);
      r->st.midi_out++;
    }
  }
}

void sbr_tick(sbr *r) {
  sbus_event ev;
  while (sbus_poll(r->b, &ev, 0)) { /* nothing here needs the events; draining keeps the queue short */ }
  pthread_mutex_lock(&r->mu);
  r->st.rules = r->nrules; r->st.learning = r->learning;
  pump_out(r);
  uint64_t now = sbus_now_ns();
  if (now - r->last_params_ns > 250000000ull) {
    r->last_params_ns = now;
    sbr_stats s = r->st;
    if (s.osc_in != r->published.osc_in) sbus_param_publish(r->b, r->p_osc_in, (float)s.osc_in);
    if (s.osc_out != r->published.osc_out) sbus_param_publish(r->b, r->p_osc_out, (float)s.osc_out);
    if (s.midi_in != r->published.midi_in) sbus_param_publish(r->b, r->p_midi_in, (float)s.midi_in);
    if (s.midi_out != r->published.midi_out) sbus_param_publish(r->b, r->p_midi_out, (float)s.midi_out);
    if (s.rules != r->published.rules) sbus_param_publish(r->b, r->p_rules, (float)s.rules);
    if (s.learning != r->published.learning) sbus_param_publish(r->b, r->p_learning, (float)s.learning);
    r->published = s;
  }
  pthread_mutex_unlock(&r->mu);
}

void sbr_stats_get(sbr *r, sbr_stats *out) {
  pthread_mutex_lock(&r->mu);
  *out = r->st;
  out->rules = r->nrules; out->learning = r->learning;
  pthread_mutex_unlock(&r->mu);
}
