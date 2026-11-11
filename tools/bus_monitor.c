/* bus-monitor: lists apps on the Siberia Bus, the live clock, events; can send test cues.
 *   bus-monitor [--once SECONDS] [--cue KEY] [--param TARGET_HEX KEY VALUE] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "siberia_bus.h"

static const char *DIR[] = {"in ", "out"}, *STAT[] = {"live", "stale", "missing"};

/* Every peer's ports, then who reads whose stream: an `in` and an `out` with the same kind, name, project and tag are one connection. */
static void print_ports(sbus *b) {
  static sbus_peer_info p[32]; static sbus_port all[32][SBUS_MAX_PORTS]; int cnt[32] = {0};
  int n = sbus_peers(b, p, 32);
  for (int i = 0; i < n; i++) {
    char st[64] = ""; cnt[i] = sbus_peer_ports(b, p[i].sender, all[i], SBUS_MAX_PORTS, st, sizeof st);
    if (cnt[i] < 0) { cnt[i] = 0; continue; }
    printf("  ports %016" PRIx64 " %s \"%s\"\n", p[i].sender, p[i].app, st);
    for (int k = 0; k < cnt[i]; k++) {
      const sbus_port *q = &all[i][k];
      printf("    %s %-8s %-7s %s%s%s%s%s%s\n", DIR[q->direction], sbus_kind_name(q->kind), STAT[q->status > 2 ? 2 : q->status], q->name,
             q->project[0] ? " [" : "", q->project, q->tag[0] ? " / " : "", q->tag, q->project[0] ? "]" : "");
    }
  }
  for (int i = 0; i < n; i++) for (int k = 0; k < cnt[i]; k++) {
    const sbus_port *o = &all[i][k]; if (o->direction != SBUS_PORT_OUT) continue;
    for (int j = 0; j < n; j++) for (int m = 0; j != i && m < cnt[j]; m++) {
      const sbus_port *r = &all[j][m];
      if (r->direction == SBUS_PORT_IN && r->kind == o->kind && !strcmp(r->name, o->name) && !strcmp(r->project, o->project) && !strcmp(r->tag, o->tag))
        printf("  %s reads %s's %s \"%s\" (%s)\n", p[j].name, p[i].name, sbus_kind_name(o->kind), o->name, STAT[r->status > 2 ? 2 : r->status]);
    }
  }
}

int main(int argc, char **argv) {
  double once = 0; const char *cue = NULL, *mapset = NULL; int show_map = 0, map_seq = -1, map_sent = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--once") && i + 1 < argc) once = atof(argv[++i]);
    else if (!strcmp(argv[i], "--cue") && i + 1 < argc) cue = argv[++i];
    else if (!strcmp(argv[i], "--map")) show_map = 1;
    else if (!strcmp(argv[i], "--map-set") && i + 1 < argc) mapset = argv[++i];
    else { fprintf(stderr, "usage: bus-monitor [--once SECONDS] [--cue KEY] [--map] [--map-set \"op=add src=KIND|PROJECT|TAG|KEY dst=... gain=1\"]\n"); return 2; }
  }
  sbus_config cfg = {.app = "bus-monitor", .name = "Bus monitor", .project = "", .tag = "",
                     .roles = SBUS_ROLE_MAP_VIEWER | SBUS_ROLE_CUE_SENDER | SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_FEED_SUBSCRIBER | SBUS_ROLE_CLOCK_FOLLOWER};
  sbus *b = sbus_open(&cfg);
  if (!b) { fprintf(stderr, "cannot open bus\n"); return 1; }
  uint64_t start = sbus_now_ns(), last = 0; int sent = !cue;
  for (;;) {
    sbus_event ev; char js[2048];
    while (sbus_poll(b, &ev, 50)) { sbus_event_json(&ev, js, sizeof js); printf("event %s\n", js);
      if (ev.type == SBUS_PORTS) { /* print at once, so a change shows within the same second */
        char pj[81920]; if (sbus_peer_ports_json(b, ev.from, pj, sizeof pj) > 0) printf("ports %s\n", pj);
        print_ports(b); fflush(stdout);
      }
    }
    uint64_t now = sbus_now_ns();
    if (!sent && now - start > 1500000000ull) { sbus_cue_send(b, SBUS_CUE_GO, 0, cue, "", 0, 0, 0, 0, 0, 0, 0, 0); sent = 1; }
    if (mapset && !map_sent && now - start > 1500000000ull) {
      map_seq = sbus_map_send_text(b, 0, mapset); map_sent = 1;
      if (map_seq < 0) { fprintf(stderr, "MAP_SET not sent: bad text or no mapping owner on the bus\n"); }
      else printf("MAP_SET sent, seq %d\n", map_seq);
    }
    if (now - last > 1000000000ull) {
      last = now;
      if (show_map) {
        sbus_map_status ms; sbus_map_info(b, &ms);
        if (ms.owner) {
          printf("  mappings from %s gen %u, %d entr%s%s%s\n", ms.owner_name, ms.generation, ms.count, ms.count == 1 ? "y" : "ies",
                 ms.owner_away ? " (owner away)" : "", ms.complete ? "" : " (incomplete)");
          static const char *st[] = {"live", "away", "hidden", "removed"}, *kd[] = {"param", "cv", "feed", "cue"};
          for (int i = 0; i < ms.count; i++) {
            sbm_mapping m; if (sbus_map_get(b, i, &m)) break;
            printf("    #%-4u %-7s %s %s|%s|%s -> %s|%s|%s gain %.3g centre %.3g range %.3g smooth %ums\n", m.id, st[m.state & 3], m.enabled ? "on " : "off",
                   kd[m.src.kind & 3], m.src.project, m.src.key, kd[m.dst.kind & 3], m.dst.project, m.dst.key,
                   (double)m.gain, (double)m.centre, (double)m.range, m.smooth_ms);
          }
        } else printf("  no mapping owner on the bus\n");
      }
      sbus_peer_info p[32]; int n = sbus_peers(b, p, 32);
      printf("--- %d peer(s)\n", n);
      for (int i = 0; i < n; i++)
        printf("  %016" PRIx64 " %-12s %-16s roles=%02x rank=%d params=%d%s\n", p[i].sender, p[i].app, p[i].name,
               p[i].roles, p[i].clock_rank, p[i].param_count, p[i].incompatible ? " INCOMPATIBLE" : "");
      print_ports(b);
      sbus_beat bt;
      if (sbus_beat_at(b, now, &bt) && bt.have)
        printf("  clock master=%016" PRIx64 " %s %.2f bpm bar %u beat %u phase %.3f\n", bt.master, bt.playing ? "playing" : "stopped",
               bt.tempo, bt.bar, bt.beat_in_bar, bt.phase);
      fflush(stdout);
    }
    if (once > 0 && (double)(now - start) / 1e9 > once) break;
  }
  sbus_close(b);
  return 0;
}
