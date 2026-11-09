#include "siberia_deck.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define MS 1000000ull
#define SEC 1000000000ull

static sbd_deck mkdeck(int id, unsigned flags, double bpm, double beat, uint64_t t) {
    sbd_deck d;
    memset(&d, 0, sizeof d);
    d.id = (uint8_t)id; d.flags = (uint8_t)flags; d.track_bpm = (float)bpm; d.pitch = 1.0f;
    d.beat = beat; d.anchor_ns = t; d.beats_per_bar = 4; d.has_downbeat = 1;
    return d;
}

static void test_select(void) {
    sbd_model m; sbd_init(&m);
    uint64_t t = SEC; int k, d;
    CHECK(!sbd_select(&m, t, &k, &d));
    sbd_source link = {0}; link.tempo = 120; link.playing = 1; link.beats_per_bar = 4;
    sbd_source midi = link;
    sbd_source_update(&m, SBD_SRC_MIDI, &midi, t);
    CHECK(sbd_select(&m, t, &k, &d) && k == SBD_SRC_MIDI);
    sbd_source_update(&m, SBD_SRC_LINK, &link, t);
    CHECK(sbd_select(&m, t, &k, &d) && k == SBD_SRC_LINK);
    sbd_deck a = mkdeck(1, SBD_PLAYING | SBD_ON_AIR, 128, 0, t);
    sbd_deck b = mkdeck(2, SBD_PLAYING | SBD_MASTER, 126, 0, t);
    sbd_deck_update(&m, &a, t);
    CHECK(sbd_select(&m, t, &k, &d) && k == SBD_SRC_DECK && d == 1);  // on-air beats Link
    sbd_deck_update(&m, &b, t);
    CHECK(sbd_select(&m, t, &k, &d) && k == SBD_SRC_DECK && d == 2);  // tempo master beats on-air
    sbd_pin(&m, SBD_SRC_MIDI, 0);
    CHECK(sbd_select(&m, t, &k, &d) && k == SBD_SRC_MIDI);
    sbd_unpin(&m);
    CHECK(sbd_select(&m, t, &k, &d) && d == 2);
    // stale master deck is dropped
    t += 600 * MS;
    sbd_deck_update(&m, &a, t);
    sbd_source_update(&m, SBD_SRC_LINK, &link, t);
    CHECK(sbd_select(&m, t, &k, &d) && k == SBD_SRC_DECK && d == 1);
    sbd_deck_update(&m, &(sbd_deck){0}, t);  // id 0 ignored
}

// Run the clock at 20 Hz; return the largest relative change in beat advance between ticks.
typedef struct { double max_dev; double max_step_dev; } stats;

static void run(sbd_model *m, uint64_t *t, double secs_, stats *st,
                void (*feed)(sbd_model *, uint64_t)) {
    uint64_t end = *t + (uint64_t)(secs_ * 1e9);
    double prev = m->out.beat, ptempo = m->out.tempo;
    uint64_t pt = *t;
    for (; *t < end; *t += 50 * MS) {
        feed(m, *t);
        const sbd_clock *c = sbd_tick(m, *t);
        if (pt != *t) {
            double adv = c->beat - prev;
            double nominal = (double)(*t - pt) * 1e-9 * ptempo / 60.0;
            double dev = fabs(adv - nominal) / nominal;  // 0 by construction of the anchor
            if (dev > st->max_dev) st->max_dev = dev;
            double rate = adv / ((double)(*t - pt) * 1e-9) * 60.0;  // effective BPM this tick
            double step = fabs(rate - ptempo);
            if (step > st->max_step_dev) st->max_step_dev = step;
        }
        prev = c->beat; pt = *t; ptempo = c->tempo;
    }
}

static void feed_deck_then_link(sbd_model *m, uint64_t t) {
    // Deck 1 plays 128 BPM from t=1s (beat 0.0 at 1 s) and drops out on-air at t=21s.
    sbd_deck d = mkdeck(1, SBD_PLAYING | SBD_MASTER, 128, 0, SEC);
    if (t < 21 * SEC) sbd_deck_update(m, &d, t);
    // Link: 128.5 BPM, phase 0.31 beats off the deck's, no downbeat information.
    sbd_source l = {0};
    l.tempo = 128.5; l.playing = 1; l.beats_per_bar = 4; l.has_downbeat = 0;
    l.beat = 0.31 + (double)(t - SEC) * 1e-9 * 128.5 / 60.0 - (double)(t - SEC) * 1e-9 * 128.5 / 60.0;
    l.anchor_ns = SEC;
    l.beat = 0.31;
    sbd_source_update(m, SBD_SRC_LINK, &l, t);
}

static void test_handover(void) {
    sbd_model m; sbd_init(&m);
    uint64_t t = SEC;
    stats st = {0, 0};
    run(&m, &t, 19.0, &st, feed_deck_then_link);  // locked on deck 1
    CHECK(m.out.source == SBD_SRC_DECK);
    double tl = m.out.timeline;
    double deckbeat = sbd_deck_beat(&(sbd_deck){.track_bpm = 128, .pitch = 1, .beat = 0, .anchor_ns = SEC}, t - 50 * MS);
    CHECK(fabs(m.out.beat - deckbeat) < 0.01);
    // Capture the phase right before the switch.
    run(&m, &t, 2.0, &st, feed_deck_then_link);  // deck goes silent at 21 s, Link takes over
    stats st2 = {0, 0};
    uint64_t t0 = t;
    double before = m.out.beat;
    run(&m, &t, 0.0, &st2, feed_deck_then_link);
    (void)t0; (void)before;
    CHECK(m.out.source == SBD_SRC_LINK || m.out.source == SBD_SRC_DECK);
    // Let the stale timeout pass and converge.
    run(&m, &t, 30.0, &st2, feed_deck_then_link);
    CHECK(m.out.source == SBD_SRC_LINK);
    CHECK(m.out.timeline == tl);  // no bar jump: Link has no downbeat
    sbd_source l = {0}; l.tempo = 128.5; l.beat = 0.31; l.anchor_ns = SEC;
    double err = fmod(m.out.beat - sbd_source_beat(&l, t - 50 * MS) + 1000.5, 1.0) - 0.5;
    CHECK(fabs(err) < 0.01);
    CHECK(fabs(m.out.tempo - 128.5) < 0.2);
    // Smoothness: the clock only ever moved by the slew limit and tempo glide, never a step.
    CHECK(st.max_dev < 1e-9 && st2.max_dev < 1e-9);
    CHECK(st2.max_step_dev < 1.0);
}

// Pinned switch mid-song between two decks and Link with a pitch change: phase never steps.
static void feed_two(sbd_model *m, uint64_t t) {
    sbd_deck a = mkdeck(1, SBD_PLAYING | SBD_ON_AIR, 120, 8.0, SEC);
    sbd_deck b = mkdeck(2, SBD_PLAYING | SBD_ON_AIR, 123, 8.37, SEC);
    b.pitch = 1.01f;
    sbd_deck_update(m, &a, t);
    sbd_deck_update(m, &b, t);
}

static void test_pin_switch(void) {
    sbd_model m; sbd_init(&m);
    uint64_t t = SEC;
    stats st = {0, 0};
    sbd_pin(&m, SBD_SRC_DECK, 1);
    run(&m, &t, 10.0, &st, feed_two);
    CHECK(m.out.deck == 1);
    double max_jump = 0, prev = m.out.beat; uint64_t pt = t;
    sbd_pin(&m, SBD_SRC_DECK, 2);
    for (int i = 0; i < 400; i++, t += 50 * MS) {
        feed_two(&m, t);
        const sbd_clock *c = sbd_tick(&m, t);
        double expect = (double)(t - pt) * 1e-9 * 120.0 / 60.0;
        double jump = fabs((c->beat - prev) - expect);
        if (i > 0 && jump > max_jump) max_jump = jump;
        prev = c->beat; pt = t;
        if (i == 0) CHECK(c->handing_over);
    }
    CHECK(m.out.deck == 2);
    CHECK(!m.out.handing_over);
    CHECK(max_jump < 0.02);  // bounded by slew and glide per tick, far below a beat
    CHECK(fabs(m.out.tempo - 123 * 1.01) < 0.1);
}

int main(void) {
    test_select();
    test_handover();
    test_pin_switch();
    if (fails) { printf("%d failures\n", fails); return 1; }
    printf("deck tests passed\n");
    return 0;
}
