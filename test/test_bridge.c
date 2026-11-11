/* Bridge tests: a fake VRS and the bridge, two bus handles in one process over loopback multicast.
 * An OSC message and a MIDI CC each change a VRS parameter through the bus; VRS parameters come
 * out as OSC and MIDI; cues, learn, bad mapping files, bundles. */
#include <arpa/inet.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "siberia_bridge.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static int osc_make(uint8_t *buf, const char *addr, char type, double v) {
  int n = (int)strlen(addr), a = (n + 4) & ~3;
  memset(buf, 0, 64);
  memcpy(buf, addr, (size_t)n);
  buf[a] = ','; buf[a + 1] = (uint8_t)type;
  if (type == 'f') { float f = (float)v; uint32_t b; memcpy(&b, &f, 4); b = htonl(b); memcpy(buf + a + 4, &b, 4); return a + 8; }
  if (type == 'i') { uint32_t b = htonl((uint32_t)(int32_t)v); memcpy(buf + a + 4, &b, 4); return a + 8; }
  return a + 4; /* T, F, or none */
}

typedef struct { uint8_t data[8][160]; size_t len[8]; int n; } capture;
static void grab(void *user, const uint8_t *d, size_t n) { capture *c = user; if (c->n < 8) { memcpy(c->data[c->n], d, n); c->len[c->n++] = n; } }

/* Run both sides for ms; returns when `cond` holds or time is up. */
static sbus *vrs_bus, *br_bus;
static sbr *br;
static void pump(int ms) {
  uint64_t end = sbus_now_ns() + (uint64_t)ms * 1000000ull;
  while (sbus_now_ns() < end) {
    sbus_event ev;
    while (sbus_poll(vrs_bus, &ev, 0)) {}
    sbr_tick(br);
    usleep(2000);
  }
}
static int wait_vrs_value(int index, float want, int ms) {
  uint64_t end = sbus_now_ns() + (uint64_t)ms * 1000000ull;
  while (sbus_now_ns() < end) {
    sbus_event ev;
    while (sbus_poll(vrs_bus, &ev, 0)) {}
    sbr_tick(br);
    float v;
    if (sbus_param_value(vrs_bus, index, &v) == 0 && fabsf(v - want) < 0.01f) return 1;
    usleep(2000);
  }
  return 0;
}

static void test_rules_parse(void) {
  sbr *x = sbr_create(br_bus);
  char err[200];
  const char *good[] = { "# comment", "", "osc /a/b => param vrs x", "osc /a/b => param vrs x 10 20", "osc /go => cue vrs scene.1",
    "midi cc 1 => param vrs x", "midi cc 7 ch 3 => param vrs x -1 1", "midi note 36 => cue vrs scene.2", "midi note 36 ch 16 => cue vrs s",
    "param vrs x => osc /out/x", "param vrs x => osc /out/x 0 255", "param vrs x => midi cc 5", "param vrs x => midi cc 5 ch 2 0 100" };
  for (unsigned i = 0; i < sizeof good / sizeof *good; i++) CHECK(sbr_add_rule(x, good[i], err, sizeof err) == 0, "good rule `%s`: %s", good[i], err);
  CHECK(sbr_rule_count(x) == 11, "rule count %d", sbr_rule_count(x));
  const char *bad[] = { "osc /a => param vrs", "osc a => param vrs x", "midi cc 200 => param vrs x", "midi cc 1 => cue vrs x", "midi note 1 => param vrs x",
    "midi cc 1 ch 17 => param vrs x", "osc /a => param vrs x 5", "osc /a => param vrs x 3 3", "param vrs x => midi note 4", "param vrs x => ftp /a",
    "osc /a param vrs x", "frob /a => param vrs x", "osc /a => cue vrs x 1" };
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(sbr_add_rule(x, bad[i], err, sizeof err) == -1 && err[0], "bad rule accepted `%s`", bad[i]);
  CHECK(sbr_load(x, "/nonexistent/map.txt", err, sizeof err) == -1, "missing file");
  sbr_destroy(x);
}

int main(void) {
  uint16_t port = (uint16_t)(48000 + getpid() % 500);
  sbus_config vc = {.app = "vrs", .name = "VRS", .project = "t", .tag = "", .port = port, .no_shm = 1,
                    .roles = SBUS_ROLE_PARAM_PUBLISHER | SBUS_ROLE_CUE_RECEIVER, .auto_ack = 1};
  sbus_config bc = {.app = "bridge.io", .name = "Bridge", .project = "t", .tag = "", .port = port, .no_shm = 1,
                    .roles = SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_CUE_SENDER | SBUS_ROLE_PARAM_PUBLISHER};
  vrs_bus = sbus_open(&vc);
  br_bus = sbus_open(&bc);
  if (!vrs_bus || !br_bus) { printf("FAIL cannot open buses\n"); return 2; }
  int opacity = sbus_param_add(vrs_bus, "layer1.opacity", "Opacity", "layer1", "", SBUS_PARAM_FLOAT, SBUS_PF_WRITABLE, 0, 1, 0);
  int speed = sbus_param_add(vrs_bus, "layer1.speed", "Speed", "layer1", "", SBUS_PARAM_FLOAT, SBUS_PF_WRITABLE, -2, 2, 0);
  int knob = sbus_param_add(vrs_bus, "knob", "Knob", "", "", SBUS_PARAM_FLOAT, SBUS_PF_WRITABLE, 0, 1, 0);
  sbus_param_publish(vrs_bus, opacity, 0.0f);
  sbus_param_publish(vrs_bus, speed, 0.0f);
  sbus_param_publish(vrs_bus, knob, 0.0f);
  br = sbr_create(br_bus);

  test_rules_parse();

  char err[200];
  const char *rules[] = {
    "osc /vrs/layer1/opacity => param vrs layer1.opacity",
    "midi cc 1 ch 1 => param vrs layer1.speed -2 2",
    "midi note 36 => cue vrs scene.1",
    "osc /vrs/go => cue vrs scene.2",
    "param vrs layer1.opacity => osc /vrs/layer1/opacity/out",
    "param vrs knob => midi cc 20 ch 2 0 1",
  };
  for (unsigned i = 0; i < sizeof rules / sizeof *rules; i++) CHECK(sbr_add_rule(br, rules[i], err, sizeof err) == 0, "%s", err);
  capture osc = {0}, midi = {0};
  sbr_set_osc_out(br, grab, &osc);
  sbr_set_midi_out(br, grab, &midi);

  /* Wait for the two peers to find each other and for VRS's parameters to be known. */
  int found = 0;
  for (int i = 0; i < 400 && !found; i++) {
    sbus_peer_info p[8];
    int n = sbus_peers(br_bus, p, 8);
    for (int k = 0; k < n; k++) if (!strcmp(p[k].app, "vrs") && p[k].param_count >= 3) found = 1;
    pump(10);
  }
  CHECK(found, "bridge never saw vrs");

  /* OSC in changes a VRS parameter. */
  uint8_t pkt[64];
  int n = osc_make(pkt, "/vrs/layer1/opacity", 'f', 0.75);
  CHECK(sbr_osc_in(br, pkt, (size_t)n) == 1, "osc applied");
  CHECK(wait_vrs_value(opacity, 0.75f, 2000), "vrs opacity did not become 0.75 through OSC");

  /* An integer works too, and an unmapped address is ignored. */
  n = osc_make(pkt, "/vrs/layer1/opacity", 'i', 1);
  sbr_osc_in(br, pkt, (size_t)n);
  CHECK(wait_vrs_value(opacity, 1.0f, 2000), "vrs opacity 1 through OSC int");
  n = osc_make(pkt, "/nope", 'f', 0.5);
  CHECK(sbr_osc_in(br, pkt, (size_t)n) == 0, "unmapped address ignored");

  /* MIDI CC changes a VRS parameter, scaled to the rule's range: 127 -> 2, 0 -> -2. */
  uint8_t cc[3] = { 0xB0, 1, 127 };
  CHECK(sbr_midi_in(br, cc, 3) == 1, "cc applied");
  CHECK(wait_vrs_value(speed, 2.0f, 2000), "vrs speed did not become 2 through MIDI CC");
  cc[2] = 0;
  sbr_midi_in(br, cc, 3);
  CHECK(wait_vrs_value(speed, -2.0f, 2000), "vrs speed -2 through MIDI CC");
  cc[0] = 0xB1; cc[2] = 64; /* other channel: not mapped */
  CHECK(sbr_midi_in(br, cc, 3) == 0, "cc on another channel ignored");

  /* Out: a VRS parameter change leaves as OSC (opacity, no echo of what the bridge set) and as MIDI (knob). */
  osc.n = midi.n = 0;
  sbus_param_publish(vrs_bus, opacity, 0.25f);
  sbus_param_publish(vrs_bus, knob, 0.5f);
  for (int i = 0; i < 400 && (osc.n == 0 || midi.n == 0); i++) pump(10);
  CHECK(osc.n >= 1, "no OSC out");
  if (osc.n >= 1) {
    const char *addr = "/vrs/layer1/opacity/out";
    int a = ((int)strlen(addr) + 4) & ~3;
    CHECK(!strcmp((char *)osc.data[0], addr) && osc.data[0][a + 1] == 'f', "osc out address/type");
    uint32_t bits; float f;
    memcpy(&bits, osc.data[0] + a + 4, 4); bits = ntohl(bits); memcpy(&f, &bits, 4);
    CHECK(fabsf(f - 0.25f) < 1e-4f, "osc out value %g", (double)f);
  }
  CHECK(midi.n >= 1, "no MIDI out");
  if (midi.n >= 1) CHECK(midi.len[0] == 3 && midi.data[0][0] == 0xB1 && midi.data[0][1] == 20 && midi.data[0][2] == 64, "midi out bytes %02x %d %d", midi.data[0][0], midi.data[0][1], midi.data[0][2]);

  /* Cues: a note on and an OSC message each reach VRS as CUE_GO with the right key. */
  uint8_t note[3] = { 0x90, 36, 100 };
  CHECK(sbr_midi_in(br, note, 3) == 1, "note applied");
  int got = 0;
  for (int i = 0; i < 400 && !got; i++) {
    sbus_event ev;
    while (sbus_poll(vrs_bus, &ev, 0)) if (ev.type == SBUS_CUE_GO && !strcmp(ev.u.cue.key, "scene.1")) got = 1;
    sbr_tick(br); usleep(5000);
  }
  CHECK(got, "VRS did not get cue scene.1 from MIDI note");
  note[2] = 0; /* note on with velocity 0 is a note off */
  CHECK(sbr_midi_in(br, note, 3) == 0, "note off must not fire a cue");
  n = osc_make(pkt, "/vrs/go", 'T', 0);
  CHECK(sbr_osc_in(br, pkt, (size_t)n) == 1, "osc cue sent");
  got = 0;
  for (int i = 0; i < 400 && !got; i++) {
    sbus_event ev;
    while (sbus_poll(vrs_bus, &ev, 0)) if (ev.type == SBUS_CUE_GO && !strcmp(ev.u.cue.key, "scene.2")) got = 1;
    sbr_tick(br); usleep(5000);
  }
  CHECK(got, "VRS did not get cue scene.2 from OSC");

  /* Bundle: two messages in one packet. */
  {
    uint8_t m1[64], m2[64], bun[256];
    int l1 = osc_make(m1, "/vrs/layer1/opacity", 'f', 0.5), l2 = osc_make(m2, "/vrs/layer1/opacity", 'f', 0.4);
    memset(bun, 0, sizeof bun);
    memcpy(bun, "#bundle", 8);
    int at = 16;
    uint32_t L = htonl((uint32_t)l1); memcpy(bun + at, &L, 4); at += 4; memcpy(bun + at, m1, (size_t)l1); at += l1;
    L = htonl((uint32_t)l2); memcpy(bun + at, &L, 4); at += 4; memcpy(bun + at, m2, (size_t)l2); at += l2;
    CHECK(sbr_osc_in(br, bun, (size_t)at) == 2, "bundle opened");
    CHECK(wait_vrs_value(opacity, 0.4f, 2000), "bundle's last value wins");
  }

  /* Truncated and junk packets do not crash or apply. */
  n = osc_make(pkt, "/vrs/layer1/opacity", 'f', 0.9);
  CHECK(sbr_osc_in(br, pkt, (size_t)n - 2) == 0, "truncated float ignored");
  uint8_t junk[5] = { 1, 2, 3, 4, 5 };
  CHECK(sbr_osc_in(br, junk, 5) == 0, "junk ignored");

  /* Learn: arm, send a CC, a rule appears and works. */
  CHECK(sbr_learn(br, "param vrs knob 0 1", err, sizeof err) == 0, "%s", err);
  CHECK(sbr_learn(br, "param vrs", err, sizeof err) == -1, "bad learn spec");
  CHECK(sbr_learn(br, "param vrs knob 0 1", err, sizeof err) == 0, "re-arm");
  sbr_stats st; sbr_stats_get(br, &st);
  CHECK(st.learning == 1, "learning flag");
  uint8_t lc[3] = { 0xB2, 74, 127 };
  sbr_midi_in(br, lc, 3);
  char line[256];
  CHECK(sbr_take_learned(br, line, sizeof line) == 1, "learned rule waiting");
  CHECK(!strcmp(line, "midi cc 74 ch 3 => param vrs knob 0 1"), "learned line `%s`", line);
  CHECK(wait_vrs_value(knob, 1.0f, 2000), "learned CC moved the knob");
  sbr_stats_get(br, &st);
  CHECK(st.learning == 0, "learning cleared");
  CHECK(sbr_learn(br, "cue vrs scene.9", err, sizeof err) == 0, "learn cue");
  n = osc_make(pkt, "/learned/go", 'T', 0);
  sbr_osc_in(br, pkt, (size_t)n);
  CHECK(sbr_take_learned(br, line, sizeof line) == 1 && !strcmp(line, "osc /learned/go => cue vrs scene.9"), "learned cue by OSC `%s`", line);

  /* Shown in the bus monitor: the bridge's counters are ordinary parameters on the bus. */
  uint64_t bridge_id = sbus_sender_id(br_bus);
  float v = -1;
  int ok = 0;
  sbus_param_subscribe(vrs_bus, bridge_id, 30); /* what bus-monitor does */
  for (int i = 0; i < 400 && !ok; i++) { if (i % 50 == 0) { n = osc_make(pkt, "/nope", 'f', 0.5); sbr_osc_in(br, pkt, (size_t)n); } pump(10); ok = sbus_peer_param(vrs_bus, bridge_id, "osc_in", &v) == 0 && v >= 5; }
  { float rl = -1; int r1 = sbus_peer_param(vrs_bus, bridge_id, "rules", &rl); sbus_peer_info pi[8]; int np = sbus_peers(vrs_bus, pi, 8);
    for (int k = 0; k < np; k++) printf("peer %s params %d\n", pi[k].app, pi[k].param_count);
    printf("rules ret %d val %g\n", r1, (double)rl); }
  CHECK(ok, "bridge counters not visible to other peers (osc_in=%g)", (double)v);

  /* A target that is not on the bus is counted, not an error. */
  sbr_add_rule(br, "osc /ghost => param nobody x", err, sizeof err);
  n = osc_make(pkt, "/ghost", 'f', 0.5);
  CHECK(sbr_osc_in(br, pkt, (size_t)n) == 0, "ghost target applies nothing");
  sbr_stats_get(br, &st);
  CHECK(st.unresolved == 1, "unresolved %ld", st.unresolved);

  sbr_destroy(br);
  sbus_close(br_bus);
  sbus_close(vrs_bus);
  printf(fails ? "test_bridge: %d FAILED\n" : "test_bridge: ok\n", fails);
  return fails ? 1 : 0;
}
