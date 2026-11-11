/* Node/Electron binding for the Siberia Bus (N-API; thin: events and peers come as JSON strings).
 * Build: make build/siberia_bus_node.node. Wrapped by index.js. */
#include <node_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "siberia_bus.h"

#define ARGS(n) size_t argc = n; napi_value a[n]; napi_get_cb_info(env, info, &argc, a, NULL, NULL)

static sbus *handle(napi_env env, napi_value v) {
  void *p = NULL; napi_get_value_external(env, v, &p); return (sbus *)p;
}
static double num(napi_env env, napi_value v) { double d = 0; napi_get_value_double(env, v, &d); return d; }
static int32_t i32(napi_env env, napi_value v) { int32_t d = 0; napi_get_value_int32(env, v, &d); return d; }
static void str(napi_env env, napi_value v, char *out, size_t n) { size_t l = 0; napi_get_value_string_utf8(env, v, out, n, &l); }
static napi_value dbl(napi_env env, double d) { napi_value r; napi_create_double(env, d, &r); return r; }
/* ids travel as 16-digit hex strings, like the spec's JSON */
static uint64_t id64(napi_env env, napi_value v) { char s[32] = {0}; str(env, v, s, sizeof s); return strtoull(s, NULL, 16); }
static napi_value jstr(napi_env env, const char *s) { napi_value r; napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &r); return r; }
static napi_value prop(napi_env env, napi_value o, const char *k) { napi_value r; napi_get_named_property(env, o, k, &r); return r; }

static napi_value Open(napi_env env, napi_callback_info info) {
  ARGS(1);
  char app[64] = "", name[64] = "", project[64] = "", tag[64] = "";
  str(env, prop(env, a[0], "app"), app, 64); str(env, prop(env, a[0], "name"), name, 64);
  str(env, prop(env, a[0], "project"), project, 64); str(env, prop(env, a[0], "tag"), tag, 64);
  sbus_config cfg = {.app = app, .name = name, .project = project, .tag = tag,
                     .port = (uint16_t)i32(env, prop(env, a[0], "port")), .clock_rank = (uint8_t)i32(env, prop(env, a[0], "clockRank")),
                     .roles = (uint32_t)i32(env, prop(env, a[0], "roles")), .auto_ack = 1};
  sbus *b = sbus_open(&cfg);
  if (!b) { napi_throw_error(env, NULL, "cannot open the Siberia Bus"); return NULL; }
  napi_value r; napi_create_external(env, b, NULL, NULL, &r); return r;
}
static napi_value Close(napi_env env, napi_callback_info info) { ARGS(1); sbus_close(handle(env, a[0])); return NULL; }
static napi_value SenderId(napi_env env, napi_callback_info info) {
  ARGS(1); char s[24]; snprintf(s, sizeof s, "%016llx", (unsigned long long)sbus_sender_id(handle(env, a[0]))); return jstr(env, s);
}
static napi_value Poll(napi_env env, napi_callback_info info) { /* (bus, timeoutMs) -> JSON string or null */
  ARGS(2); sbus_event ev; static char js[6 * SBUS_STATE_MAX_JSON + 4096]; /* a STATE payload can be escaped up to 6x */
  if (!sbus_poll(handle(env, a[0]), &ev, i32(env, a[1]))) return NULL;
  sbus_event_json(&ev, js, sizeof js); sbus_event_free(&ev); return jstr(env, js);
}
/* (bus, topic, json) -> revision or -1 (bad topic, not UTF-8, empty or over 64 KB) */
static napi_value StatePublish(napi_env env, napi_callback_info info) {
  ARGS(3); char topic[SBUS_STATE_TOPIC_MAX + 2] = ""; size_t tl = 0;
  napi_get_value_string_utf8(env, a[1], topic, sizeof topic, &tl);
  if (tl > SBUS_STATE_TOPIC_MAX) return dbl(env, -1);
  size_t jl = 0; if (napi_get_value_string_utf8(env, a[2], NULL, 0, &jl) != napi_ok || jl < 1 || jl > SBUS_STATE_MAX_JSON) return dbl(env, -1);
  char *json = malloc(jl + 1); if (!json) return dbl(env, -1);
  napi_get_value_string_utf8(env, a[2], json, jl + 1, &jl);
  int r = sbus_state_publish(handle(env, a[0]), topic, json, jl); free(json); return dbl(env, r);
}
static napi_value StateSubscribe(napi_env env, napi_callback_info info) { /* (bus, prefix) -> 0 or -1 */
  ARGS(2); char prefix[SBUS_STATE_TOPIC_MAX + 2] = ""; size_t l = 0;
  napi_get_value_string_utf8(env, a[1], prefix, sizeof prefix, &l);
  return dbl(env, l > SBUS_STATE_TOPIC_MAX ? -1 : sbus_state_subscribe(handle(env, a[0]), prefix));
}
static napi_value StateGet(napi_env env, napi_callback_info info) { /* (bus, senderHex, topic) -> json string or null */
  ARGS(3); char topic[SBUS_STATE_TOPIC_MAX + 2] = ""; size_t l = 0; static char js[SBUS_STATE_MAX_JSON + 1];
  napi_get_value_string_utf8(env, a[2], topic, sizeof topic, &l);
  if (l > SBUS_STATE_TOPIC_MAX || sbus_state_get(handle(env, a[0]), id64(env, a[1]), topic, js, sizeof js, NULL) < 0) return NULL;
  return jstr(env, js);
}
static napi_value Peers(napi_env env, napi_callback_info info) {
  ARGS(1); static char js[81920]; sbus_peers_json(handle(env, a[0]), js, sizeof js); return jstr(env, js);
}
static napi_value MapTable(napi_env env, napi_callback_info info) { /* (bus) -> JSON of the mapping table */
  ARGS(1); static char js[262144]; sbus_map_json(handle(env, a[0]), js, sizeof js); return jstr(env, js);
}
static napi_value MapOwn(napi_env env, napi_callback_info info) { /* (bus, remoteEdits, generation) -> 0 or -1 (another owner: stay a viewer) */
  ARGS(3); return dbl(env, sbus_map_own(handle(env, a[0]), i32(env, a[1]), (uint32_t)num(env, a[2])));
}
static napi_value MapRemoteEdits(napi_env env, napi_callback_info info) { ARGS(2); sbus_map_remote_edits(handle(env, a[0]), i32(env, a[1])); return NULL; }
static napi_value MapSet(napi_env env, napi_callback_info info) { /* (bus, ownerHex|"", text) -> seq or -1; the ACK comes as an event */
  ARGS(3); char own[32] = "", txt[1024] = ""; size_t n;
  napi_get_value_string_utf8(env, a[1], own, sizeof own, &n); napi_get_value_string_utf8(env, a[2], txt, sizeof txt, &n);
  return dbl(env, sbus_map_send_text(handle(env, a[0]), strtoull(own, NULL, 16), txt));
}
static napi_value MapApply(napi_env env, napi_callback_info info) { /* (bus, text) -> {"status":N,"id":N}; the owner's own edit; status is an ACK status, 5 for bad text, -1 if not the owner */
  ARGS(2); char txt[1024] = ""; size_t n = 0; char js[64]; uint32_t id = 0;
  if (napi_get_value_string_utf8(env, a[1], txt, sizeof txt, &n) != napi_ok || n >= sizeof txt - 1) return jstr(env, "{\"status\":5,\"id\":0}");
  int st = sbus_map_apply_text(handle(env, a[0]), txt, &id);
  snprintf(js, sizeof js, "{\"status\":%d,\"id\":%u}", st, id); return jstr(env, js);
}
static napi_value Beat(napi_env env, napi_callback_info info) { /* (bus) -> [tempo, beat, phase, bar, beatInBar, playing] or null */
  ARGS(1); sbus_beat bt; sbus *b = handle(env, a[0]);
  if (!sbus_beat_at(b, sbus_now_ns(), &bt) || !bt.have) return NULL;
  napi_value arr; napi_create_array(env, &arr); double v[6] = {bt.tempo, bt.beat, bt.phase, bt.bar, bt.beat_in_bar, bt.playing};
  for (uint32_t i = 0; i < 6; i++) napi_set_element(env, arr, i, dbl(env, v[i]));
  return arr;
}
static napi_value ClockSet(napi_env env, napi_callback_info info) { /* (bus, tempo, beat, playing, newTimeline) */
  ARGS(5); sbus_clock_set(handle(env, a[0]), num(env, a[1]), num(env, a[2]), i32(env, a[3]), i32(env, a[4]), 1, "node"); return NULL;
}
static napi_value ParamAdd(napi_env env, napi_callback_info info) { /* (bus, key, writable, min, max, def) */
  ARGS(6); char key[64]; str(env, a[1], key, 64);
  return dbl(env, sbus_param_add(handle(env, a[0]), key, key, "", "", SBUS_PARAM_FLOAT, i32(env, a[2]) ? SBUS_PF_WRITABLE : 0,
                                 (float)num(env, a[3]), (float)num(env, a[4]), (float)num(env, a[5])));
}
static napi_value ParamPublish(napi_env env, napi_callback_info info) {
  ARGS(3); return dbl(env, sbus_param_publish(handle(env, a[0]), i32(env, a[1]), (float)num(env, a[2])));
}
static napi_value ParamSet(napi_env env, napi_callback_info info) { /* (bus, targetHex, key, value, rampMs) */
  ARGS(5); char key[64]; str(env, a[2], key, 64);
  return dbl(env, sbus_param_set(handle(env, a[0]), id64(env, a[1]), key, (float)num(env, a[3]), (uint32_t)i32(env, a[4]), 1));
}
static napi_value ParamSubscribe(napi_env env, napi_callback_info info) {
  ARGS(3); return dbl(env, sbus_param_subscribe(handle(env, a[0]), id64(env, a[1]), i32(env, a[2])));
}
static napi_value PeerParam(napi_env env, napi_callback_info info) { /* (bus, senderHex, key) -> number or null */
  ARGS(3); char key[64]; float v; str(env, a[2], key, 64);
  if (sbus_peer_param(handle(env, a[0]), id64(env, a[1]), key, &v) != 0) return NULL;
  return dbl(env, v);
}
static napi_value CueGo(napi_env env, napi_callback_info info) { /* (bus, targetHex, key, atBeat, fadeMs) */
  ARGS(5); char key[64]; str(env, a[2], key, 64);
  return dbl(env, sbus_cue_send(handle(env, a[0]), SBUS_CUE_GO, id64(env, a[1]), key, "", num(env, a[3]), 0, 0, (uint32_t)i32(env, a[4]), 0, 0, 0, 0));
}
static napi_value Ports(napi_env env, napi_callback_info info) { /* (bus, '{"ports":[...]}' JSON, state) -> 0 or -1 */
  ARGS(3); static char js[81920]; char state[64] = ""; sbus_port list[SBUS_MAX_PORTS]; char st[64]; uint32_t g; int pg, pgs;
  str(env, a[1], js, sizeof js); str(env, a[2], state, sizeof state);
  int n = sbus_ports_from_json(js, &g, &pg, &pgs, st, list, SBUS_MAX_PORTS);
  if (n < 0) { napi_throw_error(env, NULL, "ports: not a list of ports"); return NULL; }
  return dbl(env, sbus_ports(handle(env, a[0]), list, n, state));
}
static napi_value PeerPorts(napi_env env, napi_callback_info info) { /* (bus, senderHex) -> JSON string or null */
  ARGS(2); static char js[81920];
  if (sbus_peer_ports_json(handle(env, a[0]), id64(env, a[1]), js, sizeof js) < 0) return NULL;
  return jstr(env, js);
}
static napi_value Now(napi_env env, napi_callback_info info) { (void)info; return dbl(env, (double)sbus_now_ns()); }

/* (bus, feed, layout, w, h, format, frameNs, buffer) -> seq or <0. frameNs 0 = now. buffer: Buffer/Uint8Array of w*h entries
 * (format 0: 4 bytes each, 1: 8 bytes each). Peers receive it only with the FEED_SUBSCRIBER role (128) on their side. */
static napi_value SendColours(napi_env env, napi_callback_info info) {
  ARGS(8); char feed[64] = ""; str(env, a[1], feed, 64);
  napi_typedarray_type ty; size_t len = 0, off = 0; void *data = NULL; napi_value ab;
  if (napi_get_typedarray_info(env, a[7], &ty, &len, &data, &ab, &off) != napi_ok || ty != napi_uint8_array) return dbl(env, -1);
  uint64_t fns = (uint64_t)num(env, a[6]); if (!fns) fns = sbus_now_ns();
  return dbl(env, sbus_send_colours(handle(env, a[0]), feed, i32(env, a[2]), i32(env, a[3]), i32(env, a[4]), i32(env, a[5]), fns, (const uint8_t *)data, len));
}

#define FN(name, f) { name, NULL, f, NULL, NULL, NULL, napi_default, NULL }
static napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor d[] = {
    FN("open", Open), FN("close", Close), FN("senderId", SenderId), FN("poll", Poll), FN("peers", Peers), FN("mapTable", MapTable), FN("mapOwn", MapOwn), FN("mapRemoteEdits", MapRemoteEdits), FN("mapSet", MapSet), FN("mapApply", MapApply),FN("beat", Beat),
    FN("clockSet", ClockSet), FN("paramAdd", ParamAdd), FN("paramPublish", ParamPublish), FN("paramSet", ParamSet),
    FN("paramSubscribe", ParamSubscribe), FN("peerParam", PeerParam), FN("cueGo", CueGo), FN("nowNs", Now), FN("sendColours", SendColours),
    FN("ports", Ports), FN("peerPorts", PeerPorts),
    FN("statePublish", StatePublish), FN("stateSubscribe", StateSubscribe), FN("stateGet", StateGet),
  };
  napi_define_properties(env, exports, sizeof d / sizeof d[0], d);
  return exports;
}
NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
