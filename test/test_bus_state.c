/* STATE message tests (docs/bus-spec.md "STATE"): two handles in one process.
 * usage: test_bus_state [shm|udp]   (udp: no_shm; the malformed-packet checks always use UDP) */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "siberia_bus.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static sbus *open_bus(const char *app, int port, int no_shm) {
  sbus_config cfg = {.app = app, .name = app, .project = "t", .tag = "", .port = (uint16_t)port, .auto_ack = 1, .no_shm = no_shm};
  sbus *b = sbus_open(&cfg); if (!b) { printf("cannot open %s\n", app); exit(1); }
  return b;
}
static double ms_since(uint64_t t0) { return (double)(sbus_now_ns() - t0) / 1e6; }
/* Waits up to timeout_ms for a STATE event on `topic`; fills ev (caller frees). */
static int wait_state(sbus *b, const char *topic, int timeout_ms, sbus_event *ev) {
  uint64_t t0 = sbus_now_ns();
  while (ms_since(t0) < timeout_ms) {
    if (sbus_poll(b, ev, 10)) {
      if (ev->type == SBUS_STATE && !strcmp(ev->u.state.topic, topic)) return 1;
      sbus_event_free(ev);
    }
  }
  return 0;
}
static int wait_peer(sbus *b, uint64_t id, int timeout_ms) {
  uint64_t t0 = sbus_now_ns(); sbus_event ev;
  while (ms_since(t0) < timeout_ms) {
    sbus_peer_info pi[8]; int n = sbus_peers(b, pi, 8);
    for (int i = 0; i < n; i++) if (pi[i].sender == id) return 1;
    if (sbus_poll(b, &ev, 10)) sbus_event_free(&ev);
  }
  return 0;
}
static void drain(sbus *b, int ms) { sbus_event ev; uint64_t t0 = sbus_now_ns(); while (ms_since(t0) < ms) if (sbus_poll(b, &ev, 10)) sbus_event_free(&ev); }

/* A hand-made STATE packet from `sender` (header per the spec envelope). */
static size_t forge(uint8_t *o, uint64_t sender, uint32_t seq, const char *topic, size_t tlen_field, uint32_t rev,
                    uint32_t total, unsigned page, unsigned pages, unsigned clen, const void *chunk, size_t chunk_n) {
  size_t n = 0, tl = strlen(topic);
  uint8_t pl[1200]; size_t p = 0;
  pl[p++] = (uint8_t)tlen_field; memcpy(pl + p, topic, tl); p += tl;
  for (int k = 0; k < 4; k++) pl[p++] = (uint8_t)(rev >> (8 * k));
  for (int k = 0; k < 8; k++) pl[p++] = 0;
  for (int k = 0; k < 4; k++) pl[p++] = (uint8_t)(total >> (8 * k));
  pl[p++] = (uint8_t)page; pl[p++] = (uint8_t)pages; pl[p++] = (uint8_t)clen; pl[p++] = (uint8_t)(clen >> 8);
  memcpy(pl + p, chunk, chunk_n); p += chunk_n;
  memcpy(o, "SBUS", 4); o[4] = 1; o[5] = 0; o[6] = 0x01; o[7] = 0x06; o[8] = 0; o[9] = 0; o[10] = (uint8_t)p; o[11] = (uint8_t)(p >> 8);
  for (int k = 0; k < 8; k++) o[12 + k] = (uint8_t)(sender >> (8 * k));
  for (int k = 0; k < 4; k++) o[20 + k] = (uint8_t)(seq >> (8 * k));
  uint64_t t = sbus_now_ns(); for (int k = 0; k < 8; k++) o[24 + k] = (uint8_t)(t >> (8 * k));
  memcpy(o + 32, pl, p); n = 32 + p; return n;
}

int main(int argc, char **argv) {
  int no_shm = argc > 1 && !strcmp(argv[1], "udp");
  int port = 47700 + getpid() % 90;
  sbus *a = open_bus("sa", port, no_shm), *b = open_bus("sb", port, no_shm);
  CHECK(wait_peer(a, sbus_sender_id(b), 3000) && wait_peer(b, sbus_sender_id(a), 3000), "peers discover each other");
  CHECK(sbus_state_subscribe(b, "studio.") == 0, "subscribe");
  sbus_event ev;

  /* publish -> received < 50 ms */
  const char *j1 = "{\"ok\":true,\"name\":\"h\xc3\xa9llo\"}";
  uint64_t t0 = sbus_now_ns();
  int rev = sbus_state_publish(a, "studio.health", j1, strlen(j1));
  CHECK(rev > 0, "publish returns a revision, got %d", rev);
  int got = wait_state(b, "studio.health", 1000, &ev);
  double dt = ms_since(t0);
  CHECK(got, "state received");
  if (got) {
    CHECK(dt < 50, "delivery took %.1f ms", dt);
    CHECK(ev.from == sbus_sender_id(a), "sender id");
    CHECK(ev.u.state.json_len == strlen(j1) && !strcmp(ev.u.state.json, j1), "payload intact");
    char js[1024]; sbus_event_json(&ev, js, sizeof js);
    CHECK(strstr(js, "\"type\":\"state\"") && strstr(js, "\"topic\":\"studio.health\""), "json form: %s", js);
    sbus_event_free(&ev);
  }
  char buf[70000]; uint64_t ts = 0;
  int n = sbus_state_get(b, sbus_sender_id(a), "studio.health", buf, sizeof buf, &ts);
  CHECK(n == (int)strlen(j1) && !strcmp(buf, j1) && ts, "state_get returns the cached value (%d)", n);
  CHECK(sbus_state_get(a, sbus_sender_id(a), "studio.health", buf, sizeof buf, NULL) == (int)strlen(j1), "own value readable");
  CHECK(sbus_state_get(b, sbus_sender_id(a), "studio.health", buf, 4, NULL) == -2, "small buffer");
  CHECK(sbus_state_get(b, sbus_sender_id(a), "nope", buf, sizeof buf, NULL) == -1, "unknown topic");

  /* a prefix that does not match gets nothing; a newer value replaces the cache */
  sbus_state_publish(a, "show.health", "{}", 2); drain(b, 150);
  CHECK(sbus_state_get(b, sbus_sender_id(a), "show.health", buf, sizeof buf, NULL) == 2, "unsubscribed topics are cached too");
  sbus_state_publish(a, "studio.health", "{\"v\":2}", 7);
  CHECK(wait_state(b, "studio.health", 500, &ev) && !strcmp(ev.u.state.json, "{\"v\":2}"), "update delivered");
  sbus_event_free(&ev);

  /* input checks on publish */
  CHECK(sbus_state_publish(a, "", "{}", 2) < 0, "empty topic");
  CHECK(sbus_state_publish(a, "has space", "{}", 2) < 0, "bad topic chars");
  CHECK(sbus_state_publish(a, "a..b", "{}", 2) < 0, "empty segment");
  char longt[80]; memset(longt, 'a', 64); longt[64] = 0;
  CHECK(sbus_state_publish(a, longt, "{}", 2) < 0, "64-char topic");
  longt[63] = 0; CHECK(sbus_state_publish(a, longt, "{}", 2) > 0, "63-char topic");
  CHECK(sbus_state_publish(a, "x.bad", "{\"a\":\"\xff\"}", 8) < 0, "non-UTF-8");
  CHECK(sbus_state_publish(a, "x.bad", "{\"a\":\"\xc0\xaf\"}", 8) < 0, "overlong UTF-8");
  CHECK(sbus_state_publish(a, "x.bad", "{\"a\":\"\xed\xa0\x80\"}", 9) < 0, "surrogate UTF-8");
  CHECK(sbus_state_publish(a, "x.bad", "{\"a\":\"\xe2\x82", 7) < 0, "truncated UTF-8");
  CHECK(sbus_state_publish(a, "x.bad", "", 0) < 0, "empty payload");
  CHECK(sbus_state_publish(a, "x.bad", buf, 65537) < 0, "over the cap");

  /* 20 KB paged and rebuilt */
  static char big[20100]; size_t bl = 0;
  bl += (size_t)sprintf(big, "{\"log\":\"");
  while (bl < 20000) { big[bl] = (char)('a' + bl % 26); bl++; if (bl % 97 == 0) { big[bl++] = (char)0xc3; big[bl++] = (char)0xa9; } }
  bl += (size_t)sprintf(big + bl, "\"}");
  t0 = sbus_now_ns();
  CHECK(sbus_state_publish(a, "studio.night", big, bl) > 0, "publish 20 KB");
  got = wait_state(b, "studio.night", 1000, &ev);
  CHECK(got, "20 KB state received (%.1f ms)", ms_since(t0));
  if (got) { CHECK(ev.u.state.json_len == bl && !memcmp(ev.u.state.json, big, bl), "20 KB payload rebuilt exactly"); sbus_event_free(&ev); }

  /* a late joiner gets the retained topics within 1 s */
  sbus *c = open_bus("sc", port, no_shm);
  sbus_state_subscribe(c, "");
  t0 = sbus_now_ns(); int seen = 0, night = 0;
  while (ms_since(t0) < 1000 && !(seen && night)) {
    if (sbus_poll(c, &ev, 10)) {
      if (ev.type == SBUS_STATE && ev.from == sbus_sender_id(a)) {
        if (!strcmp(ev.u.state.topic, "studio.health") && !strcmp(ev.u.state.json, "{\"v\":2}")) seen = 1;
        if (!strcmp(ev.u.state.topic, "studio.night") && ev.u.state.json_len == bl) night = 1;
      }
      sbus_event_free(&ev);
    }
  }
  CHECK(seen && night, "late joiner got retained topics in %.0f ms (health %d, night %d)", ms_since(t0), seen, night);
  sbus_close(c);

  /* reconnect after a gap: a peer that left and comes back gets everything again (subscribe after join: cached values are delivered) */
  sbus *d = open_bus("sd", port, no_shm);
  CHECK(wait_peer(d, sbus_sender_id(a), 3000), "d sees a");
  sbus_state_subscribe(d, "studio.");
  CHECK(wait_state(d, "studio.health", 1000, &ev), "d receives retained"); sbus_event_free(&ev);
  sbus_close(d);

  /* malformed packets are dropped (UDP only: spoofed as a, so both ends use no_shm) */
  sbus_close(a); sbus_close(b);
  a = open_bus("sa", port + 100, 1); b = open_bus("sb", port + 100, 1);
  wait_peer(a, sbus_sender_id(b), 3000); wait_peer(b, sbus_sender_id(a), 3000);
  sbus_state_subscribe(b, "");
  int s = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in g = {0}; g.sin_family = AF_INET; g.sin_port = htons((uint16_t)(port + 100));
  inet_pton(AF_INET, SBUS_GROUP, &g.sin_addr);
  unsigned char one = 1; setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &one, sizeof one);
  uint8_t pk[1300]; uint64_t id = sbus_sender_id(a); size_t pn; uint32_t sq = 9000;
  #define SEND() sendto(s, pk, pn, 0, (struct sockaddr *)&g, sizeof g)
  pn = forge(pk, id, sq++, "bad.utf8", 8, 5, 4, 0, 1, 4, "{\xff}\x7f", 4); SEND();                       /* not UTF-8 */
  pn = forge(pk, id, sq++, "bad.pages", 9, 5, 4, 0, 2, 4, "{\"a\"", 4); SEND();                           /* page count lies: 4 bytes are 1 page */
  pn = forge(pk, id, sq++, "bad.pages2", 10, 5, 3000, 0, 200, 1000, memset(malloc(1000), 'x', 1000), 1000); SEND(); /* 3000 bytes are 3 pages, not 200 */
  pn = forge(pk, id, sq++, "bad.page", 8, 5, 4, 1, 1, 4, "{\"a\"", 4); SEND();                            /* page index out of range */
  pn = forge(pk, id, sq++, "bad.len", 7, 5, 10, 0, 1, 4, "{\"a\"", 4); SEND();                            /* chunk shorter than the total says */
  pn = forge(pk, id, sq++, "bad.total", 9, 5, 70000, 0, 70, 1000, memset(malloc(1000), 'x', 1000), 1000); SEND(); /* over the cap */
  pn = forge(pk, id, sq++, "bad.zero", 8, 5, 0, 0, 0, 0, "", 0); SEND();                                   /* nothing */
  pn = forge(pk, id, sq++, "bad topic", 9, 5, 2, 0, 1, 2, "{}", 2); SEND();                                /* space in the topic */
  pn = forge(pk, id, sq++, "bad.tlen", 70, 5, 2, 0, 1, 2, "{}", 2); SEND();                                /* topic length over 63 */
  pn = forge(pk, id, sq++, "bad.trunc", 9, 5, 4, 0, 1, 4, "{\"a\"", 4); pn -= 2; pk[10] = (uint8_t)(pn - 32); SEND(); /* cut short */
  pn = forge(pk, id, sq++, "good.one", 8, 5, 2, 0, 1, 2, "{}", 2); SEND();                                  /* the control: this one is fine */
  int good = wait_state(b, "good.one", 1000, &ev); if (good) sbus_event_free(&ev);
  CHECK(good, "well-formed forged packet is accepted (control)");
  drain(b, 200);
  char t[32]; const char *bad[] = {"bad.utf8", "bad.pages", "bad.pages2", "bad.page", "bad.len", "bad.total", "bad.zero", "bad.trunc"};
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) { snprintf(t, sizeof t, "%s", bad[i]); CHECK(sbus_state_get(b, id, t, buf, sizeof buf, NULL) == -1, "malformed %s dropped", t); }
  close(s);
  sbus_close(a); sbus_close(b);
  printf(fails ? "bus state test FAILED (%d)\n" : "bus state test passed\n", fails);
  return fails ? 1 : 0;
}
