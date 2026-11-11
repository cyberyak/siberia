/* OS2L and MIDI clock bridge logic (include/siberia_dj.h, docs/dj-sync.md). */
#include "siberia_dj.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "siberia_deck.h"

#define OS2L_DECK_ID 7           /* the deck record OS2L feeds; 1..6 are left to Pro DJ Link and StageLinQ players */
#define OS2L_HOLD_NS 2000000000ull /* a beat stream stays "heard" this long: one beat at 30 BPM */
#define MAX_RULES 64
#define RING 25                  /* MIDI clock ticks kept: one beat plus one */
#define PUBLISH_NS 50000000ull   /* CLOCK at 20 Hz */

enum { R_BTN, R_CMD };
typedef struct { int kind; char name[64]; int id; char app[64], key[64]; float lo, hi; } rule;

struct sbj {
  pthread_mutex_t mu;
  sbus *b;
  sbd_model model;
  rule rules[MAX_RULES];
  int nrules;
  int64_t in_ns, out_ns;
  sbj_stats st;
  /* OS2L */
  sbd_deck deck;
  int deck_have;
  uint64_t last_beat_ns;
  /* MIDI clock in */
  uint64_t ring[RING];
  int ring_n;                    /* ticks in the ring, up to RING */
  long ticks;                    /* ticks since the last start */
  int transport_seen, running;
  sbd_source msrc;
  /* MIDI clock out */
  sbj_send_fn out_fn;
  void *out_user;
  long out_tick;                 /* last tick number sent, -1 none */
  int out_playing;
  /* publishing */
  uint32_t timeline;
  uint64_t published_ns, params_ns;
  sbj_stats pub;
  int p_os2l, p_beats, p_buttons, p_ticks, p_out, p_rules, p_tempo;
};

/* ---- peers ---- */

static uint64_t find_target(sbj *j, const char *app) {
  sbus_peer_info peers[64];
  int n = sbus_peers(j->b, peers, 64);
  for (int i = 0; i < n; i++)
    if (!strcmp(peers[i].app, app) || !strcmp(peers[i].name, app)) return peers[i].sender;
  return 0;
}

/* ---- rules ---- */

static int tokenize(char *line, char **tok, int max) {
  int n = 0;
  char *p = line;
  while (*p && n < max) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p || *p == '#') break;
    if (*p == '"') {
      tok[n++] = ++p;
      while (*p && *p != '"') p++;
      if (!*p) return -1; /* unterminated quote */
      *p++ = 0;
    } else {
      tok[n++] = p;
      while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
      if (*p) *p++ = 0;
    }
  }
  return n;
}

static int fail(char *err, size_t size, const char *msg) {
  if (err && size) snprintf(err, size, "%s", msg);
  return -1;
}

int sbj_add_rule(sbj *j, const char *line, char *err, size_t err_size) {
  char buf[400], *t[12];
  snprintf(buf, sizeof buf, "%s", line);
  int n = tokenize(buf, t, 12);
  if (n < 0) return fail(err, err_size, "unterminated quote");
  if (n == 0) return 0;
  if (n < 7 || strcmp(t[0], "os2l") || strcmp(t[3], "=>")) return fail(err, err_size, "expected: os2l btn|cmd <x> => cue|param <app> <key>");
  rule q = {.lo = 0, .hi = 1};
  if (!strcmp(t[1], "btn")) {
    q.kind = R_BTN;
    snprintf(q.name, sizeof q.name, "%s", t[2]);
    if (strcmp(t[4], "cue") || n != 7) return fail(err, err_size, "a button maps to: cue <app> <key>");
  } else if (!strcmp(t[1], "cmd")) {
    char *end;
    q.kind = R_CMD;
    q.id = (int)strtol(t[2], &end, 10);
    if (*end) return fail(err, err_size, "command id must be a number");
    if (strcmp(t[4], "param") || (n != 7 && n != 9)) return fail(err, err_size, "a command maps to: param <app> <key> [lo hi]");
    if (n == 9) {
      q.lo = strtof(t[7], &end);
      if (*end) return fail(err, err_size, "bad lo");
      q.hi = strtof(t[8], &end);
      if (*end) return fail(err, err_size, "bad hi");
    }
  } else {
    return fail(err, err_size, "expected btn or cmd");
  }
  snprintf(q.app, sizeof q.app, "%s", t[5]);
  snprintf(q.key, sizeof q.key, "%s", t[6]);
  pthread_mutex_lock(&j->mu);
  int ok = j->nrules < MAX_RULES;
  if (ok) j->rules[j->nrules++] = q;
  j->st.rules = j->nrules;
  pthread_mutex_unlock(&j->mu);
  return ok ? 0 : fail(err, err_size, "too many rules");
}

int sbj_load(sbj *j, const char *path, char *err, size_t err_size) {
  FILE *f = fopen(path, "r");
  char line[400], why[160];
  int no = 0;
  if (!f) { if (err && err_size) snprintf(err, err_size, "%s: cannot open", path); return -1; }
  while (fgets(line, sizeof line, f)) {
    no++;
    if (sbj_add_rule(j, line, why, sizeof why) < 0) {
      if (err && err_size) snprintf(err, err_size, "%s:%d: %s", path, no, why);
      fclose(f);
      return -1;
    }
  }
  fclose(f);
  return 0;
}

/* ---- OS2L JSON (a flat object, which is all the protocol sends) ---- */

static const char *jfind(const char *s, const char *key) {
  char pat[40];
  snprintf(pat, sizeof pat, "\"%s\"", key);
  const char *p = strstr(s, pat);
  if (!p) return NULL;
  p += strlen(pat);
  while (*p == ' ' || *p == '\t') p++;
  if (*p != ':') return NULL;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  return p;
}
static int jstr(const char *s, const char *key, char *out, size_t size) {
  const char *p = jfind(s, key);
  size_t i = 0;
  if (!p || *p != '"') return 0;
  for (p++; *p && *p != '"' && i + 1 < size; p++) {
    if (*p == '\\' && p[1]) p++;
    out[i++] = *p;
  }
  out[i] = 0;
  return 1;
}
static int jnum(const char *s, const char *key, double *out) {
  const char *p = jfind(s, key);
  char *end;
  if (!p) return 0;
  *out = strtod(p, &end);
  return end != p;
}
static int jbool(const char *s, const char *key, int *out) {
  const char *p = jfind(s, key);
  if (!p) return 0;
  if (!strncmp(p, "true", 4)) { *out = 1; return 1; }
  if (!strncmp(p, "false", 5)) { *out = 0; return 1; }
  return 0;
}

static void os2l_beat(sbj *j, const char *s, uint64_t now) {
  double pos = 0, bpm = 0;
  int bpb = 4;
  uint64_t t = now > (uint64_t)(j->in_ns > 0 ? j->in_ns : 0) ? now - (uint64_t)(j->in_ns > 0 ? j->in_ns : 0) : now;
  jnum(s, "pos", &pos);
  jnum(s, "bpm", &bpm);
  sbd_deck *d = &j->deck;
  if (!j->deck_have) {
    memset(d, 0, sizeof *d);
    d->id = OS2L_DECK_ID;
    d->source = 6;
    d->flags = SBD_PLAYING | SBD_ON_AIR | SBD_MASTER | SBD_LOADED;
    d->beats_per_bar = (uint8_t)bpb;
    d->pitch = 1.0f;
    d->has_downbeat = 1;
    snprintf(d->title, sizeof d->title, "OS2L");
  }
  if (bpm > 20 && bpm < 400) d->track_bpm = (float)bpm;
  if (d->track_bpm <= 0) d->track_bpm = 120; /* a beat before any bpm: assume, the next message corrects */
  double beat = j->deck_have ? floor(d->beat) + 1 : 0; /* the next whole beat after the last one heard */
  if (pos >= 1 && pos <= bpb) { /* snap to the bar position the software says */
    long want = (long)pos - 1, have = (long)beat % bpb;
    if (have < 0) have += bpb;
    beat += (double)(want - have);
    if (beat < 0) beat += bpb;
  }
  d->beat = beat;
  d->anchor_ns = t;
  j->deck_have = 1;
  j->last_beat_ns = now;
  sbd_deck_update(&j->model, d, now);
  j->st.beats++;
}

static void os2l_action(sbj *j, const rule *q, float t) {
  uint64_t target = find_target(j, q->app);
  if (!target) { j->st.unresolved++; return; }
  if (q->kind == R_BTN) {
    if (sbus_cue_send(j->b, SBUS_CUE_GO, 0, q->key, q->app, 0, 0, 0, 0, 0, 0, 0, 0) < 0) return;
  } else {
    float lo = q->lo, hi = q->hi, v = lo + (t < 0 ? 0 : t > 1 ? 1 : t) * (hi - lo);
    if (sbus_param_set(j->b, target, q->key, v, 0, 0) < 0) return;
  }
  j->st.applied++;
}

int sbj_os2l_in(sbj *j, const char *json, size_t n, uint64_t now_ns) {
  char s[1024], evt[24], name[64], state[16];
  int ok = 1;
  if (n == 0 || n >= sizeof s) return 0;
  memcpy(s, json, n);
  s[n] = 0;
  if (!jstr(s, "evt", evt, sizeof evt)) return 0;
  pthread_mutex_lock(&j->mu);
  j->st.os2l_in++;
  if (!strcmp(evt, "beat")) {
    os2l_beat(j, s, now_ns);
  } else if (!strcmp(evt, "btn")) {
    int on = 1;
    if (jstr(s, "state", state, sizeof state)) on = !strcmp(state, "on") || !strcmp(state, "toggle");
    else jbool(s, "state", &on);
    if (jstr(s, "name", name, sizeof name) && on) {
      j->st.buttons++;
      for (int i = 0; i < j->nrules; i++)
        if (j->rules[i].kind == R_BTN && !strcmp(j->rules[i].name, name)) os2l_action(j, &j->rules[i], 1);
    }
  } else if (!strcmp(evt, "cmd")) {
    double id = -1, param = 1;
    jnum(s, "id", &id);
    jnum(s, "param", &param);
    j->st.commands++;
    if (!isfinite(id) || id < -1e9 || id > 1e9 || !isfinite(param)) { pthread_mutex_unlock(&j->mu); return 0; }
    for (int i = 0; i < j->nrules; i++)
      if (j->rules[i].kind == R_CMD && j->rules[i].id == (int)id) os2l_action(j, &j->rules[i], (float)(param / 100.0));
  } else {
    ok = 0; /* subscribe and others: nothing to do here */
  }
  pthread_mutex_unlock(&j->mu);
  return ok;
}

/* ---- MIDI clock in ---- */

static void midi_source(sbj *j, uint64_t now) {
  uint64_t t = now > (uint64_t)(j->in_ns > 0 ? j->in_ns : 0) ? now - (uint64_t)(j->in_ns > 0 ? j->in_ns : 0) : now;
  if (j->ring_n >= 7) { /* tempo from the ticks heard in the last beat */
    uint64_t oldest = j->ring[(j->ticks + RING - (j->ring_n - 1)) % RING];
    if (t > oldest) j->msrc.tempo = 60e9 * ((double)(j->ring_n - 1) / 24.0) / (double)(t - oldest);
  }
  j->msrc.beat = (double)j->ticks / 24.0;
  j->msrc.anchor_ns = t;
  j->msrc.beats_per_bar = 4;
  j->msrc.has_downbeat = 0;
  j->msrc.playing = j->transport_seen ? j->running : 1;
  if (j->msrc.tempo > 0) sbd_source_update(&j->model, SBD_SRC_MIDI, &j->msrc, now);
}

int sbj_midi_in(sbj *j, const uint8_t *msg, size_t n, uint64_t now_ns) {
  if (n != 1) return 0;
  int ok = 1;
  pthread_mutex_lock(&j->mu);
  switch (msg[0]) {
  case 0xF8:
    j->ticks++;
    j->ring[j->ticks % RING] = now_ns > (uint64_t)(j->in_ns > 0 ? j->in_ns : 0) ? now_ns - (uint64_t)(j->in_ns > 0 ? j->in_ns : 0) : now_ns;
    if (j->ring_n < RING) j->ring_n++;
    j->st.midi_ticks++;
    midi_source(j, now_ns);
    break;
  case 0xFA: j->ticks = 0; j->ring_n = 0; j->transport_seen = j->running = 1; break; /* the first tick after it is beat 0 + 1 tick */
  case 0xFB: j->transport_seen = j->running = 1; break;
  case 0xFC: j->transport_seen = 1; j->running = 0; j->msrc.playing = 0; sbd_source_update(&j->model, SBD_SRC_MIDI, &j->msrc, now_ns); break;
  default: ok = 0;
  }
  pthread_mutex_unlock(&j->mu);
  return ok;
}

/* ---- life ---- */

sbj *sbj_create(sbus *b) {
  sbj *j = calloc(1, sizeof *j);
  if (!j) return NULL;
  pthread_mutex_init(&j->mu, NULL);
  j->b = b;
  j->out_tick = -1;
  j->st.source = -1;
  sbd_init(&j->model);
  j->p_os2l = sbus_param_add(b, "os2l_in", "OS2L in", "dj", "msg", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  j->p_beats = sbus_param_add(b, "os2l_beats", "OS2L beats", "dj", "beat", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  j->p_buttons = sbus_param_add(b, "os2l_buttons", "OS2L buttons", "dj", "", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  j->p_ticks = sbus_param_add(b, "midi_clock_in", "MIDI clock in", "dj", "tick", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  j->p_out = sbus_param_add(b, "midi_clock_out", "MIDI clock out", "dj", "tick", SBUS_PARAM_INT, 0, 0, 1e9f, 0);
  j->p_rules = sbus_param_add(b, "dj_rules", "DJ rules", "dj", "", SBUS_PARAM_INT, 0, 0, 256, 0);
  j->p_tempo = sbus_param_add(b, "dj_tempo", "DJ tempo", "dj", "bpm", SBUS_PARAM_FLOAT, 0, 0, 400, 0);
  return j;
}

void sbj_destroy(sbj *j) {
  if (!j) return;
  pthread_mutex_destroy(&j->mu);
  free(j);
}

void sbj_set_latency(sbj *j, int64_t in_ns, int64_t out_ns) {
  pthread_mutex_lock(&j->mu);
  j->in_ns = in_ns;
  j->out_ns = out_ns;
  pthread_mutex_unlock(&j->mu);
}

void sbj_set_midi_clock_out(sbj *j, sbj_send_fn fn, void *user) {
  pthread_mutex_lock(&j->mu);
  j->out_fn = fn;
  j->out_user = user;
  j->out_tick = -1;
  j->out_playing = 0;
  pthread_mutex_unlock(&j->mu);
}

static void midi_out(sbj *j, uint8_t byte) {
  j->out_fn(j->out_user, &byte, 1);
  j->st.midi_out++;
}

static void clock_out(sbj *j, uint64_t now) {
  sbus_beat bt;
  uint64_t t = now + (j->out_ns > 0 ? (uint64_t)j->out_ns : 0);
  if (j->out_ns < 0) t = now > (uint64_t)-j->out_ns ? now - (uint64_t)-j->out_ns : now;
  if (!j->out_fn || sbus_beat_at(j->b, t, &bt) < 0 || !bt.have) return;
  if (!bt.playing || bt.tempo <= 0) {
    if (j->out_playing) { midi_out(j, 0xFC); j->out_playing = 0; j->out_tick = -1; }
    return;
  }
  long tick = (long)floor(bt.beat * 24.0);
  if (!j->out_playing) {
    midi_out(j, bt.beat < 0.5 ? 0xFA : 0xFB);
    j->out_playing = 1;
    j->out_tick = bt.beat < 0.5 ? tick - 1 : tick; /* a start is followed by a tick at once; a continue waits for the next */
  }
  if (tick < j->out_tick || tick - j->out_tick > 48) { j->out_tick = tick - 1; if (tick <= j->out_tick) return; } /* jump: re-sync, do not flood */
  while (j->out_tick < tick) { midi_out(j, 0xF8); j->out_tick++; }
}

void sbj_tick(sbj *j, uint64_t now) {
  pthread_mutex_lock(&j->mu);
  if (j->deck_have && now - j->last_beat_ns < OS2L_HOLD_NS) sbd_deck_update(&j->model, &j->deck, now); /* beats slower than the stale limit stay heard */
  else if (j->deck_have) { j->deck.flags &= (uint8_t)~SBD_PLAYING; sbd_deck_update(&j->model, &j->deck, now); }
  const sbd_clock *c = sbd_tick(&j->model, now);
  j->st.source = c->source;
  j->st.tempo = c->source >= 0 ? c->tempo : 0;
  if (c->source >= 0 && now - j->published_ns >= PUBLISH_NS) {
    double beat = c->beat + (double)(now - c->anchor_ns) * c->tempo / 60e9;
    int jump = c->timeline != j->timeline;
    j->timeline = c->timeline;
    sbus_clock_set(j->b, c->tempo, beat, 1, jump, c->source == SBD_SRC_MIDI ? 3 : 6, c->source == SBD_SRC_MIDI ? "MIDI clock" : "OS2L");
    j->published_ns = now;
  }
  clock_out(j, now);
  if (now - j->params_ns >= 100000000ull) {
    j->params_ns = now;
    sbj_stats s = j->st;
    if (s.os2l_in != j->pub.os2l_in) sbus_param_publish(j->b, j->p_os2l, (float)s.os2l_in);
    if (s.beats != j->pub.beats) sbus_param_publish(j->b, j->p_beats, (float)s.beats);
    if (s.buttons != j->pub.buttons) sbus_param_publish(j->b, j->p_buttons, (float)s.buttons);
    if (s.midi_ticks != j->pub.midi_ticks) sbus_param_publish(j->b, j->p_ticks, (float)s.midi_ticks);
    if (s.midi_out != j->pub.midi_out) sbus_param_publish(j->b, j->p_out, (float)s.midi_out);
    if (s.rules != j->pub.rules) sbus_param_publish(j->b, j->p_rules, (float)s.rules);
    if (fabs(s.tempo - j->pub.tempo) > 0.05) sbus_param_publish(j->b, j->p_tempo, (float)s.tempo);
    j->pub = s;
  }
  pthread_mutex_unlock(&j->mu);
}

void sbj_stats_get(sbj *j, sbj_stats *out) {
  pthread_mutex_lock(&j->mu);
  *out = j->st;
  pthread_mutex_unlock(&j->mu);
}
