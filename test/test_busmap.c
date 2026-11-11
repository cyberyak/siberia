/* Bus MAP family on a live bus (SIB-18): an owner and viewers in one process.
 * - 200 mappings published in pages, the viewer rebuilds the table identically
 * - a MAP_SET from a viewer is acked within 20 ms, the next MAP_DESCRIBE shows it
 * - remote edits off: refused with status 3
 * - a second owner stays a viewer
 * - owner restart: viewers show "owner away", then the new generation within 1 s of its HELLO */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "siberia_bus.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static double ms_since(uint64_t t0) { return (double)(sbus_now_ns() - t0) / 1e6; }

static sbus *open_peer(uint16_t port, const char *name, uint32_t roles) {
  sbus_config cfg = {.app = "map", .name = name, .project = "t", .tag = "", .port = port, .roles = roles};
  return sbus_open(&cfg);
}
static void drain(sbus *b) { sbus_event ev; while (sbus_poll(b, &ev, 0)) {} }
// Waits until the viewer holds a complete table with this generation (or any newer one if gen 0).
static int wait_gen(sbus *v, uint32_t gen, int count, int timeout_ms, double *took_ms) {
  uint64_t t0 = sbus_now_ns();
  while (ms_since(t0) < timeout_ms) {
    sbus_map_status st; sbus_map_info(v, &st);
    if (st.complete && !st.owner_away && st.generation == gen && st.count == count) { if (took_ms) *took_ms = ms_since(t0); return 1; }
    usleep(1000);
  }
  return 0;
}
static void fill(sbm_set *s, int i) {
  memset(s, 0, sizeof *s);
  s->op = SBM_OP_ADD; s->m.enabled = 1; s->m.gain = 1.0f + (float)i / 100; s->m.centre = 0.5f; s->m.range = 2.0f; s->m.smooth_ms = (uint32_t)i;
  s->m.src.kind = SBM_KIND_PARAM; snprintf(s->m.src.project, sizeof s->m.src.project, "proj%d", i % 7);
  snprintf(s->m.src.tag, sizeof s->m.src.tag, "tag%d", i % 3); snprintf(s->m.src.key, sizeof s->m.src.key, "src.key.%d", i);
  s->m.dst.kind = SBM_KIND_CV; snprintf(s->m.dst.project, sizeof s->m.dst.project, "dest");
  snprintf(s->m.dst.key, sizeof s->m.dst.key, "dst.%d", i);
}
static int same(const sbm_mapping *a, const sbm_mapping *b) {
  return a->id == b->id && a->state == b->state && a->enabled == b->enabled && a->when_lost == b->when_lost && a->gain == b->gain &&
         a->centre == b->centre && a->range == b->range && a->smooth_ms == b->smooth_ms && !strcmp(a->src.project, b->src.project) &&
         !strcmp(a->src.tag, b->src.tag) && !strcmp(a->src.key, b->src.key) && a->src.kind == b->src.kind && !strcmp(a->dst.key, b->dst.key);
}

int main(void) {
  uint16_t port = (uint16_t)(48100 + getpid() % 90);
  sbus *owner = open_peer(port, "Studio", 0);
  sbus *viewer = open_peer(port, "Show", SBUS_ROLE_MAP_VIEWER);
  CHECK(owner && viewer, "open");
  if (!owner || !viewer) return 1;
  usleep(500000);
  { sbus_peer_info pi[8]; printf("viewer sees %d peers, shm=%d\n", sbus_peers(viewer, pi, 8), sbus_shm_active(viewer)); }
  CHECK(sbus_map_own(owner, 1, 1000) == 0, "owner claims");
  for (int i = 0; i < 200; i++) { sbm_set s; fill(&s, i); uint32_t id = 0; CHECK(sbus_map_apply(owner, &s, &id) == SBM_ACK_DONE && id, "add %d", i); }
  sbus_map_status os; sbus_map_info(owner, &os);
  double took = 0;
  CHECK(wait_gen(viewer, os.generation, 200, 5000, &took), "viewer got 200 mappings (gen %u)", os.generation);
  { sbus_map_status vs; sbus_map_info(viewer, &vs);
    printf("viewer: owner=%016llx name=%s gen=%u count=%d complete=%d away=%d; owner gen=%u\n", (unsigned long long)vs.owner, vs.owner_name, vs.generation, vs.count, vs.complete, vs.owner_away, os.generation); }
  int identical = 1;
  for (int i = 0; i < 200; i++) { sbm_mapping a, b; if (sbus_map_get(owner, i, &a) || sbus_map_get(viewer, i, &b) || !same(&a, &b)) { identical = 0; break; } }
  CHECK(identical, "tables identical");
  printf("200 mappings: viewer rebuilt in %.0f ms, identical=%d\n", took, identical);

  // MAP_SET from a viewer: ack within 20 ms, next MAP_DESCRIBE shows it
  sbm_set s; fill(&s, 500);
  uint64_t t0 = sbus_now_ns(); int seq = sbus_map_send(viewer, 0, &s); double ack_ms = -1; int ex, ok, no;
  CHECK(seq > 0, "map_send");
  while (ms_since(t0) < 500) { if (sbus_cue_state(viewer, (uint32_t)seq, &ex, &ok, &no) == 1) { ack_ms = ms_since(t0); break; } usleep(200); }
  CHECK(ok == 1 && ack_ms >= 0 && ack_ms < 20, "MAP_SET ack %.2f ms, ok=%d refused=%d", ack_ms, ok, no);
  sbus_map_info(owner, &os);
  CHECK(os.count == 201, "owner has 201");
  CHECK(wait_gen(viewer, os.generation, 201, 2000, &took), "viewer shows the new mapping");
  printf("MAP_SET acked in %.2f ms, shown after %.0f ms\n", ack_ms, took);

  // remote edits off: refused with status 3
  sbus_map_remote_edits(owner, 0); fill(&s, 501);
  seq = sbus_map_send(viewer, 0, &s); t0 = sbus_now_ns(); ok = no = 0;
  while (ms_since(t0) < 500) { if (sbus_cue_state(viewer, (uint32_t)seq, &ex, &ok, &no) == 1) break; usleep(200); }
  CHECK(no == 1 && ok == 0, "refused when remote edits are off (ok=%d refused=%d)", ok, no);
  sbus_map_remote_edits(owner, 1);

  // the text form used by `bus-monitor --map-set` and the bindings
  seq = sbus_map_send_text(viewer, 0, "op=add gain=2 src=cv|show|a|lfo dst=param|vrs|b|speed"); t0 = sbus_now_ns(); ok = no = 0;
  CHECK(seq > 0, "map_send_text");
  while (ms_since(t0) < 500) { if (sbus_cue_state(viewer, (uint32_t)seq, &ex, &ok, &no) == 1) break; usleep(200); }
  CHECK(ok == 1, "text MAP_SET acked");
  CHECK(sbus_map_send_text(viewer, 0, "op=bogus") < 0 && sbus_map_send_text(viewer, 0, "gain=1") < 0, "bad text rejected");
  sbus_map_info(owner, &os);
  CHECK(os.count == 202, "owner has 202 (%d)", os.count);

  // SIB-39: matrix rows (channel kind) published by the owner's text apply, seen by the peer < 1 s
  { uint32_t g0 = os.generation; uint32_t rid = 0; uint64_t tm = sbus_now_ns();
    CHECK(sbus_map_apply_text(owner, "op=add gain=0.5 src=channel|studio|main|in1 dst=channel|studio|main|out2", &rid) == SBM_ACK_DONE && rid, "matrix row applied");
    CHECK(sbus_map_apply_text(owner, "op=add gain=1 src=channel|studio|main|in2 dst=channel|studio|main|out1", NULL) == SBM_ACK_DONE, "second matrix row");
    sbus_map_info(owner, &os); CHECK(os.generation > g0, "generation bumped");
    CHECK(wait_gen(viewer, os.generation, 204, 1000, &took), "viewer sees matrix rows");
    printf("matrix rows seen after %.0f ms\n", ms_since(tm));
    sbm_mapping row; int found = 0;
    for (int i = 0; i < 204; i++) if (!sbus_map_get(viewer, i, &row) && row.id == rid) found = row.src.kind == SBM_KIND_CHANNEL && row.dst.kind == SBM_KIND_CHANNEL && row.gain == 0.5f && !strcmp(row.dst.key, "out2");
    CHECK(found, "matrix row has kind, level and channels on the viewer");
    // a viewer's MAP_SET changes a level: applied and acked
    seq = sbus_map_send_text(viewer, 0, "op=change gain=0.25 src=channel|studio|main|in1 dst=channel|studio|main|out2"); t0 = sbus_now_ns(); ok = no = 0;
    while (ms_since(t0) < 500) { if (sbus_cue_state(viewer, (uint32_t)seq, &ex, &ok, &no) == 1) break; usleep(200); }
    CHECK(ok == 1, "matrix level change acked");
    const sbm_mapping *mine = NULL; sbm_mapping mm; for (int i = 0; i < 204; i++) if (!sbus_map_get(owner, i, &mm) && mm.id == rid) { mine = &mm; break; }
    CHECK(mine && mine->gain == 0.25f, "owner applied the level");
    // malformed edits are nacked: level out of range, a half matrix row, bad UTF-8, NaN
    const char *bad[] = {
      "op=add gain=99 src=channel|s|m|a dst=channel|s|m|b", "op=add gain=1 src=channel|s|m|a dst=param|s|m|b",
      "op=add gain=1 src=param|s|m|\xff\xfe dst=param|s|m|b", "op=add gain=nan src=param|s|m|a dst=param|s|m|b",
      "op=add gain=1 src=channel|s|m| dst=channel|s|m|b", "op=add gain=1 src=7|s|m|a dst=param|s|m|b" };
    sbus_map_info(owner, &os); uint32_t gb = os.generation;
    for (int i = 0; i < 6; i++) {
      seq = sbus_map_send_text(viewer, 0, bad[i]); t0 = sbus_now_ns(); ok = no = 0; int bad_n = 0;
      while (ms_since(t0) < 500) { sbus_cue_state(viewer, (uint32_t)seq, &ex, &ok, &no); if (ok || no) break; usleep(200); }
      (void)bad_n;
      CHECK(ok == 0, "malformed edit %d not applied", i);
    }
    CHECK(sbus_map_apply_text(owner, "op=add gain=99 src=channel|s|m|a dst=channel|s|m|b", NULL) == SBM_ACK_MALFORMED, "owner-side malformed status");
    sbus_map_info(owner, &os); CHECK(os.generation == gb && os.count == 204, "malformed edits changed nothing");
  }

  // a second owner stays a viewer
  sbus *second = open_peer(port, "Other", 0); usleep(500000);
  CHECK(sbus_map_own(second, 1, 0) == -1, "second owner refused");
  sbus_map_status ss; sbus_map_info(second, &ss);
  CHECK(ss.owned_elsewhere && !ss.is_owner && !strcmp(ss.owner_name, "Studio"), "second shows owned by Studio (%s)", ss.owner_name);
  sbus_close(second);

  // owner restart: owner away, then the new generation within 1 s of its HELLO
  uint32_t gen_before = os.generation;
  sbus_close(owner);
  uint64_t tw = sbus_now_ns(); int away = 0;
  while (ms_since(tw) < 1000) { sbus_map_status st; sbus_map_info(viewer, &st); if (st.owner_away) { away = 1; break; } usleep(1000); }
  CHECK(away, "viewer shows owner away");
  sbm_mapping m0; CHECK(sbus_map_get(viewer, 0, &m0) == 0 && m0.state == SBM_AWAY, "entries shown as away, table kept");
  drain(viewer);
  sbus *owner2 = open_peer(port, "Studio", 0);
  uint64_t th = sbus_now_ns();
  CHECK(sbus_map_own(owner2, 1, gen_before + 1) == 0, "restarted owner claims");
  for (int i = 0; i < 10; i++) { sbm_set a; fill(&a, i); sbus_map_apply(owner2, &a, NULL); }
  sbus_map_info(owner2, &os);
  CHECK(wait_gen(viewer, os.generation, 10, 1000, &took), "viewer got the new generation within 1 s");
  printf("owner restart: away seen, new generation %u after %.0f ms\n", os.generation, ms_since(th));
  sbus_close(owner2); sbus_close(viewer);
  printf(fails ? "test_busmap: FAILED\n" : "test_busmap: ok\n");
  return fails ? 1 : 0;
}
