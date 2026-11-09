#include "siberia_stagelinq.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
#define SEC 1000000000ull

static size_t put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return 4;
}
static size_t putf(uint8_t *p, double d) {
    uint64_t u; memcpy(&u, &d, 8);
    put32(p, (uint32_t)(u >> 32)); put32(p + 4, (uint32_t)u);
    return 8;
}
static size_t putstr(uint8_t *p, const char *s) {
    size_t n = strlen(s);
    put32(p, (uint32_t)(n * 2));
    for (size_t i = 0; i < n; i++) { p[4 + 2 * i] = 0; p[5 + 2 * i] = (uint8_t)s[i]; }
    return 4 + n * 2;
}

static size_t mk_state(uint8_t *p, const char *name, const char *json) {
    size_t o = 0;
    memcpy(p, "smaa", 4); o += 4;
    o += put32(p + o, 0x7d2);
    o += putstr(p + o, name);
    o += putstr(p + o, json);
    return o;
}

static size_t mk_beat(uint8_t *p, int n, const double *beat, const double *bpm) {
    size_t o = 0;
    o += put32(p, 0);
    o += put32(p + o, 0); o += put32(p + o, 12345);  // clock
    o += put32(p + o, (uint32_t)n);
    for (int i = 0; i < n; i++) {
        o += putf(p + o, beat[i]); o += putf(p + o, 400); o += putf(p + o, bpm[i]);
    }
    for (int i = 0; i < n; i++) o += putf(p + o, 0);  // timelines
    return o;
}

static void state(slq_bridge *b, sbd_model *m, const char *name, const char *json, uint64_t t) {
    uint8_t buf[512];
    slq_state st;
    size_t n = mk_state(buf, name, json);
    CHECK(slq_decode_state(buf, n, &st));
    slq_bridge_feed_state(b, m, &st, t);
}

static void test_decode(void) {
    uint8_t buf[512];
    size_t o = 0;
    memcpy(buf, "airD", 4); o = 4;
    for (int i = 0; i < 16; i++) buf[o++] = (uint8_t)i;
    o += putstr(buf + o, "prime4");
    o += putstr(buf + o, "DISCOVERER_HOWDY_");
    o += putstr(buf + o, "JP11");
    o += putstr(buf + o, "2.0.0");
    buf[o++] = 0xc3; buf[o++] = 0x50;  // 50000
    slq_discovery d;
    CHECK(slq_decode_discovery(buf, o, &d));
    CHECK(strcmp(d.device, "prime4") == 0 && strcmp(d.action, "DISCOVERER_HOWDY_") == 0);
    CHECK(d.port == 50000 && d.token[15] == 15);
    CHECK(!slq_decode_discovery(buf, o - 1, &d));  // truncated
    buf[0] = 'x';
    CHECK(!slq_decode_discovery(buf, o, &d));

    double beat[2] = {10.5, 3.25}, bpm[2] = {128, 90};
    o = mk_beat(buf, 2, beat, bpm);
    slq_beatinfo bi;
    CHECK(slq_decode_beatinfo(buf, o, &bi) && bi.players == 2);
    CHECK(fabs(bi.beat[0] - 10.5) < 1e-9 && fabs(bi.bpm[1] - 90) < 1e-9 && bi.clock_ns == 12345);
    CHECK(!slq_decode_beatinfo(buf, o - 40, &bi));
    put32(buf + 12, 9);  // too many players
    CHECK(!slq_decode_beatinfo(buf, o, &bi));

    slq_state st;
    o = mk_state(buf, "/Engine/Deck1/Play", "{\"state\":true,\"type\":1}");
    CHECK(slq_decode_state(buf, o, &st) && strcmp(st.name, "/Engine/Deck1/Play") == 0);
    int f; double v; char s[32];
    CHECK(slq_json_bool(st.json, "state", &f) && f == 1);
    CHECK(slq_json_number("{\"value\":127.5,\"type\":0}", "value", &v) && fabs(v - 127.5) < 1e-9);
    CHECK(slq_json_string("{\"string\":\"A \\\"b\\\"\",\"type\":8}", "string", s, sizeof s) && strcmp(s, "A \"b\"") == 0);
    CHECK(!slq_json_bool("{}", "state", &f));
    CHECK(!slq_decode_state(buf, 6, &st));
}

static void test_bridge(void) {
    slq_bridge b; sbd_model m;
    slq_bridge_init(&b); sbd_init(&m);
    uint8_t buf[512];
    double beat[2] = {8.0, 16.0}, bpm[2] = {128, 120};
    size_t n = mk_beat(buf, 2, beat, bpm);
    slq_beatinfo bi;
    CHECK(slq_decode_beatinfo(buf, n, &bi));
    state(&b, &m, "/Engine/Deck1/Track/CurrentBPM", "{\"value\":125,\"type\":0}", SEC);
    slq_bridge_feed_beat(&b, &m, &bi, SEC);
    CHECK(m.decks[0].id == 1 && m.decks[1].id == 2);
    CHECK(fabs(sbd_deck_tempo(&m.decks[0]) - 128) < 0.01);       // effective tempo kept
    CHECK(fabs(m.decks[0].track_bpm - 125) < 0.01 && m.decks[0].pitch > 1.0f);
    CHECK(fabs(sbd_deck_tempo(&m.decks[1]) - 120) < 0.01);
    CHECK(fabs(sbd_deck_beat(&m.decks[0], SEC + SEC) - (8.0 + 128.0 / 60)) < 1e-3);

    state(&b, &m, "/Engine/Deck1/Play", "{\"state\":true,\"type\":1}", SEC);
    state(&b, &m, "/Engine/Deck1/Track/SongLoaded", "{\"state\":true,\"type\":1}", SEC);
    state(&b, &m, "/Engine/Deck1/ExternalMixerVolume", "{\"value\":1.0,\"type\":0}", SEC);
    state(&b, &m, "/Engine/Deck1/DeckIsMaster", "{\"state\":true,\"type\":1}", SEC);
    state(&b, &m, "/Engine/Deck1/Track/SongName", "{\"string\":\"Song\",\"type\":8}", SEC);
    state(&b, &m, "/Engine/Deck1/Track/ArtistName", "{\"string\":\"Artist\",\"type\":8}", SEC);
    unsigned want = SBD_PLAYING | SBD_ON_AIR | SBD_MASTER | SBD_LOADED;
    CHECK(m.decks[0].flags == want);
    CHECK(strcmp(m.decks[0].title, "Song") == 0 && strcmp(m.decks[0].artist, "Artist") == 0);
    CHECK(m.decks[1].flags == 0);

    // The master deck drives the suite clock.
    int kind, deck;
    CHECK(sbd_select(&m, SEC, &kind, &deck) && kind == SBD_SRC_DECK && deck == 1);
    const sbd_clock *c = sbd_tick(&m, SEC);
    CHECK(c->source == SBD_SRC_DECK);
    c = sbd_tick(&m, SEC + SEC / 2);
    CHECK(c->source == SBD_SRC_DECK && c->deck == 1);

    // A track change clears metadata; other state paths are ignored.
    state(&b, &m, "/Engine/Deck1/Track/SongLoaded", "{\"state\":false,\"type\":1}", 2 * SEC);
    CHECK(m.decks[0].title[0] == 0 && !(m.decks[0].flags & SBD_LOADED));
    state(&b, &m, "/Mixer/CH1faderPosition", "{\"value\":1,\"type\":0}", 2 * SEC);
    state(&b, &m, "/Engine/Deck9/Play", "{\"state\":true,\"type\":1}", 2 * SEC);

    // Input delay moves the anchor back.
    slq_bridge b2; sbd_model m2;
    slq_bridge_init(&b2); sbd_init(&m2);
    b2.input_delay_ms = 20;
    slq_bridge_feed_beat(&b2, &m2, &bi, SEC);
    CHECK(m2.decks[0].anchor_ns == SEC - 20000000ull);
}

int main(void) {
    test_decode();
    test_bridge();
    if (fails) { printf("%d failed\n", fails); return 1; }
    printf("stagelinq: ok\n");
    return 0;
}
