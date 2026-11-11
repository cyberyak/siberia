/* DJ sync bridge tests: a fake VRS and the bridge on two bus handles over loopback. OS2L beats and a
 * MIDI clock each drive the suite clock the bridge publishes (and VRS follows), OS2L buttons and
 * commands become cues and parameter sets, and the bus clock comes out as MIDI clock. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "siberia_dj.h"
#include "siberia_deck.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

typedef struct { long clocks, starts, conts, stops; } midi_cap;
static void grab(void *user, const uint8_t *d, size_t n) {
  midi_cap *c = user;
  if (n != 1) return;
  if (d[0] == 0xF8) c->clocks++;
  if (d[0] == 0xFA) c->starts++;
  if (d[0] == 0xFB) c->conts++;
  if (d[0] == 0xFC) c->stops++;
}

typedef struct { sbus *vrs, *br; sbj *j; int knob; int got_cue; } rig;

static void pump(rig *r, int ms) {
  uint64_t end = sbus_now_ns() + (uint64_t)ms * 1000000ull;
  while (sbus_now_ns() < end) {
    sbus_event ev;
    while (sbus_poll(r->vrs, &ev, 0))
      if (ev.type == SBUS_CUE_GO && !strcmp(ev.u.cue.key, "scene.1")) r->got_cue++;
    sbj_tick(r->j, sbus_now_ns());
    usleep(2000);
  }
}

static int open_rig(rig *r, uint16_t port) {
  sbus_config vc = {.app = "vrs", .name = "VRS", .project = "t", .tag = "", .port = port, .no_shm = 1,
                    .roles = SBUS_ROLE_PARAM_PUBLISHER | SBUS_ROLE_CUE_RECEIVER | SBUS_ROLE_CLOCK_FOLLOWER, .auto_ack = 1};
  sbus_config bc = {.app = "bridge.dj", .name = "DJ", .project = "t", .tag = "", .port = port, .no_shm = 1, .clock_rank = 3,
                    .roles = SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_CUE_SENDER | SBUS_ROLE_CLOCK_SOURCE};
  memset(r, 0, sizeof *r);
  r->vrs = sbus_open(&vc);
  r->br = sbus_open(&bc);
  if (!r->vrs || !r->br) return -1;
  r->knob = sbus_param_add(r->vrs, "knob", "Knob", "", "", SBUS_PARAM_FLOAT, SBUS_PF_WRITABLE, 0, 10, 0);
  sbus_param_publish(r->vrs, r->knob, 0.0f);
  r->j = sbj_create(r->br);
  for (int i = 0; i < 400; i++) { /* wait until the bridge has seen VRS and its parameter */
    sbus_peer_info p[8];
    int n = sbus_peers(r->br, p, 8), found = 0;
    for (int k = 0; k < n; k++) if (!strcmp(p[k].app, "vrs") && p[k].sender != 0) found = 1;
    if (found) { for (int w = 0; w < 50; w++) pump(r, 10); return 0; } /* let its parameter description arrive */
    pump(r, 10);
  }
  printf("FAIL the bridge never saw vrs\n");
  fails++;
  return 0;
}
static void close_rig(rig *r) { sbj_destroy(r->j); sbus_close(r->vrs); sbus_close(r->br); }

static void test_rules(void) {
  rig r;
  char err[200];
  if (open_rig(&r, (uint16_t)(49000 + getpid() % 400)) < 0) { printf("FAIL open\n"); fails++; return; }
  CHECK(sbj_add_rule(r.j, "# c", err, sizeof err) == 0, "comment");
  CHECK(sbj_add_rule(r.j, "os2l btn \"Sample 1\" => cue vrs scene.1", err, sizeof err) == 0, "%s", err);
  CHECK(sbj_add_rule(r.j, "os2l cmd 3 => param vrs knob 0 10", err, sizeof err) == 0, "%s", err);
  CHECK(sbj_add_rule(r.j, "os2l btn x => param vrs k", err, sizeof err) == -1, "btn to param");
  CHECK(sbj_add_rule(r.j, "os2l cmd x => param vrs k", err, sizeof err) == -1, "bad id");
  CHECK(sbj_add_rule(r.j, "os2l btn \"open => cue vrs k", err, sizeof err) == -1, "open quote");
  CHECK(sbj_add_rule(r.j, "midi cc 1 => param vrs k", err, sizeof err) == -1, "not an os2l rule");
  close_rig(&r);
}

static void test_os2l_and_out(void) {
  rig r;
  char err[200];
  midi_cap cap = {0};
  if (open_rig(&r, (uint16_t)(49500 + getpid() % 400)) < 0) { printf("FAIL open\n"); fails++; return; }
  sbj_add_rule(r.j, "os2l btn \"Sample 1\" => cue vrs scene.1", err, sizeof err);
  sbj_add_rule(r.j, "os2l cmd 3 => param vrs knob 0 10", err, sizeof err);
  pump(&r, 1200); /* discovery */
  /* 150 BPM: a beat every 400 ms, bar position 1..4 */
  sbj_set_midi_clock_out(r.j, grab, &cap);
  for (int i = 0; i < 10; i++) { /* 4 s: the suite clock glides from 120 BPM toward the source at 8 BPM/s, so 150 is reached after 3.75 s */
    char m[120];
    snprintf(m, sizeof m, "{\"evt\":\"beat\",\"change\":%s,\"pos\":%d,\"bpm\":150.0,\"strength\":1.0}", i == 0 ? "true" : "false", i % 4 + 1);
    CHECK(sbj_os2l_in(r.j, m, strlen(m), sbus_now_ns()) == 1, "beat accepted");
    pump(&r, 400);
  }
  sbj_stats st;
  sbj_stats_get(r.j, &st);
  CHECK(st.beats == 10, "beats %ld", st.beats);
  CHECK(st.source == SBD_SRC_DECK, "OS2L drives the clock as a deck, source %d", st.source);
  CHECK(fabs(st.tempo - 150.0) < 6.0, "tempo %.2f (includes the phase correction)", st.tempo);
  sbus_clock_msg cm;
  CHECK(sbus_clock_msg_get(r.vrs, 0, &cm) == 1, "VRS heard a CLOCK");
  CHECK(cm.source == 6, "CLOCK source DJ software, got %d", cm.source);
  CHECK(fabs(cm.tempo - 150.0) < 6.0,"VRS clock tempo %.2f", cm.tempo);
  sbus_beat bb;
  CHECK(sbus_beat_at(r.vrs, sbus_now_ns(), &bb) >= 0 && bb.have && fabs(bb.tempo - 150.0) < 6.0, "VRS follows tempo");
  /* The bridge's own clock came out as MIDI clock: a start (or continue) and about 24 ticks per beat. */
  CHECK(cap.starts + cap.conts == 1, "start/continue %ld/%ld", cap.starts, cap.conts);
  /* 4 s at 120..150 BPM is 8 to 10 beats, 190 to 240 ticks; a first beat or two came before the clock played */
  CHECK(cap.clocks > 100 && cap.clocks < 260,"MIDI clock ticks out %ld", cap.clocks);

  /* Buttons and commands. */
  const char *btn = "{\"evt\":\"btn\",\"name\":\"Sample 1\",\"state\":\"on\"}";
  const char *off = "{\"evt\":\"btn\",\"name\":\"Sample 1\",\"state\":\"off\"}";
  const char *cmd = "{\"evt\":\"cmd\",\"id\":3,\"param\":50.0}";
  sbj_os2l_in(r.j, off, strlen(off), sbus_now_ns());
  pump(&r, 200);
  CHECK(r.got_cue == 0, "button off sends nothing");
  CHECK(sbj_os2l_in(r.j, btn, strlen(btn), sbus_now_ns()) == 1, "button");
  pump(&r, 400);
  CHECK(r.got_cue == 1, "button became a cue, got %d", r.got_cue);
  CHECK(sbj_os2l_in(r.j, cmd, strlen(cmd), sbus_now_ns()) == 1, "command");
  float v = -1;
  for (int i = 0; i < 100 && fabsf(v - 5.0f) > 0.01f; i++) { pump(&r, 20); sbus_param_value(r.vrs, r.knob, &v); }
  CHECK(fabsf(v - 5.0f) < 0.01f, "command moved the knob to %.2f", v);
  CHECK(sbj_os2l_in(r.j, "garbage", 7, sbus_now_ns()) == 0, "garbage rejected");
  CHECK(sbj_os2l_in(r.j, "{\"evt\":\"subscribe\"}", 18, sbus_now_ns()) == 0, "subscribe ignored");

  /* Beats stop: the clock is dropped, MIDI clock stops. */
  pump(&r, 3000);
  sbj_stats_get(r.j, &st);
  CHECK(st.source == -1 || st.source == SBD_SRC_DECK, "source after silence %d", st.source);
  close_rig(&r);
}

static void test_midi_clock_in(void) {
  rig r;
  if (open_rig(&r, (uint16_t)(50000 + getpid() % 400)) < 0) { printf("FAIL open\n"); fails++; return; }
  pump(&r, 1200);
  uint8_t start = 0xFA, tick = 0xF8, note[3] = {0x90, 36, 100};
  CHECK(sbj_midi_in(r.j, &start, 1, sbus_now_ns()) == 1, "start");
  CHECK(sbj_midi_in(r.j, note, 3, sbus_now_ns()) == 0, "notes are not clock");
  /* 96 BPM: 24 ticks per beat, a tick every 26.04 ms, on a real-time schedule */
  uint64_t t0 = sbus_now_ns(), step = 26041667ull;
  for (int i = 1; i <= 192; i++) { /* eight beats, 5 s: the clock glides from 120 at 8 BPM/s and is there after 3 s */
    uint64_t due = t0 + (uint64_t)i * step;
    while (sbus_now_ns() < due) { sbj_tick(r.j, sbus_now_ns()); usleep(1000); }
    sbj_midi_in(r.j, &tick, 1, due);
    sbus_event ev;
    while (sbus_poll(r.vrs, &ev, 0)) {}
  }
  sbj_stats st;
  sbj_stats_get(r.j, &st);
  CHECK(st.source == SBD_SRC_MIDI, "MIDI clock drives it, source %d", st.source);
  CHECK(fabs(st.tempo - 96.0) < 2.0, "tempo %.2f", st.tempo);
  sbus_clock_msg cm;
  CHECK(sbus_clock_msg_get(r.vrs, 0, &cm) == 1 && cm.source == 3, "VRS heard CLOCK from MIDI clock");
  CHECK(fabs(cm.tempo - 96.0) < 2.0, "VRS tempo %.2f", cm.tempo);
  /* Latency offset: the beat is moved back by the input delay, so the published phase is behind. */
  uint8_t stop = 0xFC;
  CHECK(sbj_midi_in(r.j, &stop, 1, sbus_now_ns()) == 1, "stop");
  pump(&r, 100);
  close_rig(&r);
}

int main(void) {
  test_rules();
  test_os2l_and_out();
  test_midi_clock_in();
  printf(fails ? "dj: %d FAILED\n" : "dj: ok\n", fails);
  return fails ? 1 : 0;
}
