#include "siberia_deck.h"

#include <math.h>
#include <string.h>

static double secs(uint64_t from, uint64_t to) {
    return to >= from ? (double)(to - from) * 1e-9 : -(double)(from - to) * 1e-9;
}

double sbd_deck_tempo(const sbd_deck *d) { return (double)d->track_bpm * (double)d->pitch; }

double sbd_deck_beat(const sbd_deck *d, uint64_t t_ns) {
    return d->beat + secs(d->anchor_ns, t_ns) * sbd_deck_tempo(d) / 60.0;
}

double sbd_source_beat(const sbd_source *s, uint64_t t_ns) {
    return s->beat + secs(s->anchor_ns, t_ns) * s->tempo / 60.0;
}

void sbd_init(sbd_model *m) {
    memset(m, 0, sizeof *m);
    m->pin_kind = -1;
    m->cur_kind = -1;
    m->max_slew = 0.02;
    m->tempo_glide = 8.0;
    m->gain = 4.0;
    m->base_tempo = 120.0;
    m->out.tempo = 120.0;
    m->out.beats_per_bar = 4;
    m->out.source = -1;
}

void sbd_deck_update(sbd_model *m, const sbd_deck *d, uint64_t now_ns) {
    if (d->id == 0) return;
    sbd_deck *slot = NULL;
    for (int i = 0; i < SBD_MAX_DECKS; i++) {
        if (m->decks[i].id == d->id) { slot = &m->decks[i]; break; }
        if (!slot && m->decks[i].id == 0) slot = &m->decks[i];
    }
    if (!slot) return;
    *slot = *d;
    slot->heard_ns = now_ns;
}

void sbd_source_update(sbd_model *m, int kind, const sbd_source *s, uint64_t now_ns) {
    if (kind < 0 || kind >= SBD_SRC_COUNT || kind == SBD_SRC_DECK) return;
    m->src[kind] = *s;
    m->src[kind].heard_ns = now_ns;
}

void sbd_pin(sbd_model *m, int kind, int deck) {
    m->pin_kind = kind;
    m->pin_deck = deck;
}

void sbd_unpin(sbd_model *m) { m->pin_kind = -1; m->pin_deck = 0; }

static const sbd_deck *find_deck(const sbd_model *m, int id) {
    for (int i = 0; i < SBD_MAX_DECKS; i++)
        if (m->decks[i].id == id && id != 0) return &m->decks[i];
    return NULL;
}

static int fresh(uint64_t heard, uint64_t now) { return heard != 0 && now - heard < SBD_STALE_NS; }

static int deck_usable(const sbd_deck *d, uint64_t now) {
    return d && fresh(d->heard_ns, now) && (d->flags & SBD_PLAYING) && d->track_bpm > 0 && d->pitch > 0;
}

static int src_usable(const sbd_model *m, int kind, uint64_t now) {
    const sbd_source *s = &m->src[kind];
    return fresh(s->heard_ns, now) && s->playing && s->tempo > 0;
}

static int usable(const sbd_model *m, int kind, int deck, uint64_t now) {
    if (kind == SBD_SRC_DECK) return deck_usable(find_deck(m, deck), now);
    if (kind < 0 || kind >= SBD_SRC_COUNT) return 0;
    return src_usable(m, kind, now);
}

int sbd_select(sbd_model *m, uint64_t now_ns, int *kind, int *deck) {
    int k = -1, dk = 0;
    if (m->pin_kind >= 0 && usable(m, m->pin_kind, m->pin_deck, now_ns)) {
        k = m->pin_kind;
        dk = m->pin_kind == SBD_SRC_DECK ? m->pin_deck : 0;
    }
    // Tempo-master deck, then on-air playing deck. The current deck stays among equals.
    for (int pass = 0; k < 0 && pass < 2; pass++) {
        unsigned bit = pass == 0 ? SBD_MASTER : SBD_ON_AIR;
        int best = 0;
        for (int i = 0; i < SBD_MAX_DECKS; i++) {
            const sbd_deck *d = &m->decks[i];
            if (!deck_usable(d, now_ns) || !(d->flags & bit)) continue;
            if (m->cur_kind == SBD_SRC_DECK && m->cur_deck == d->id) { best = d->id; break; }
            if (!best || d->id < best) best = d->id;
        }
        if (best) { k = SBD_SRC_DECK; dk = best; }
    }
    for (int s = SBD_SRC_LINK; k < 0 && s >= SBD_SRC_INTERNAL; s--)
        if (src_usable(m, s, now_ns)) k = s;
    if (k < 0) return 0;
    if (kind) *kind = k;
    if (deck) *deck = dk;
    return 1;
}

static double wrap_half(double x) { return x - floor(x + 0.5); }

// Read the chosen source as (tempo, beat at now, bars, downbeat known).
static void read_choice(const sbd_model *m, int kind, int deck, uint64_t now, double *tempo,
                        double *beat, int *bpb, int *has_db) {
    if (kind == SBD_SRC_DECK) {
        const sbd_deck *d = find_deck(m, deck);
        *tempo = sbd_deck_tempo(d);
        *beat = sbd_deck_beat(d, now);
        *bpb = d->beats_per_bar ? d->beats_per_bar : 4;
        *has_db = d->has_downbeat;
    } else {
        const sbd_source *s = &m->src[kind];
        *tempo = s->tempo;
        *beat = sbd_source_beat(s, now);
        *bpb = s->beats_per_bar ? s->beats_per_bar : 4;
        *has_db = s->has_downbeat;
    }
}

const sbd_clock *sbd_tick(sbd_model *m, uint64_t now_ns) {
    sbd_clock *o = &m->out;
    double dt = m->started ? secs(m->last_tick_ns, now_ns) : 0;
    if (dt < 0) dt = 0;
    // Free-run our own state forward to now.
    o->beat += dt * o->tempo / 60.0;
    o->anchor_ns = now_ns;
    m->last_tick_ns = now_ns;

    int kind, deck;
    if (!sbd_select(m, now_ns, &kind, &deck)) {
        m->cur_kind = -1;
        m->cur_deck = 0;
        o->source = -1;
        o->deck = 0;
        o->handing_over = 0;
        m->started = 1;
        return o;
    }
    int changed = kind != m->cur_kind || deck != m->cur_deck;
    m->cur_kind = kind;
    m->cur_deck = deck;
    o->source = kind;
    o->deck = deck;

    double tempo, beat;
    int bpb, has_db;
    read_choice(m, kind, deck, now_ns, &tempo, &beat, &bpb, &has_db);

    if (!m->started) {  // first ever source: adopt it outright
        o->tempo = m->base_tempo = tempo;
        o->beat = beat;
        o->beats_per_bar = (uint8_t)bpb;
        o->timeline++;
        o->handing_over = 0;
        m->started = 1;
        return o;
    }
    m->started = 1;

    double err = beat - o->beat;
    if (changed || fabs(err) > 2.0) {
        // Whole beats of difference are real bar-position information only if the source knows
        // its downbeat; then adopt them as a timeline jump. Otherwise keep our bar position.
        double whole = floor(err + 0.5);
        if (whole != 0 && has_db) {
            o->beat += whole;
            o->timeline++;
        }
        o->beats_per_bar = (uint8_t)bpb;
        err = wrap_half(err);
        if (has_db) err = beat - o->beat;
    }

    // Tempo glides toward the source; phase error is nudged away within the slew limit.
    double base = m->base_tempo;
    double step = m->tempo_glide * dt;
    double diff = tempo - base;
    if (diff > step) base += step; else if (diff < -step) base -= step; else base = tempo;
    double cap = m->max_slew * tempo / 60.0;  // beats per second
    double corr = m->gain * err;
    if (corr > cap) corr = cap;
    if (corr < -cap) corr = -cap;
    m->base_tempo = base;
    o->tempo = base + corr * 60.0;
    o->handing_over = fabs(err) > 0.005 || fabs(tempo - base) > 0.01;
    return o;
}
