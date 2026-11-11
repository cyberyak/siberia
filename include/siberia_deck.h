// Deck model and master-clock rules for DJ sources (docs/bus-spec.md, "Deck model and suite clock").
//
// Pure logic, no transport: a bridge (Pro DJ Link, StageLinQ, OS2L, MIDI clock, Link, audio
// detection) feeds decks and clock sources in, with timestamps from one local monotonic clock,
// and reads the one suite clock out. The output never jumps in phase or tempo, including when
// the source that drives it changes mid-song.
#ifndef SIBERIA_DECK_H
#define SIBERIA_DECK_H

#include <stdint.h>

#define SBD_MAX_DECKS 8
#define SBD_STALE_NS 500000000ull  // a source silent this long is dropped (spec: ten CLOCK intervals)

enum {  // deck flags, same bits as the DECK message
    SBD_PLAYING = 1u << 0,
    SBD_ON_AIR = 1u << 1,
    SBD_MASTER = 1u << 2,
    SBD_SYNCED = 1u << 3,
    SBD_CUED = 1u << 4,
    SBD_LOADED = 1u << 5,
};

enum {  // clock source kinds; the order is the automatic priority, lowest first
    SBD_SRC_INTERNAL = 0,
    SBD_SRC_AUDIO = 1,
    SBD_SRC_MIDI = 2,
    SBD_SRC_LINK = 3,
    SBD_SRC_DECK = 4,  // a deck; which one is in `deck`
    SBD_SRC_COUNT = 5,
};

typedef struct {
    uint8_t id;          // 1-based player or deck number; 0 = unused slot
    uint8_t source;      // CLOCK source code of the bridge publishing it
    uint8_t flags;
    uint8_t beats_per_bar;
    float track_bpm;
    float pitch;         // playback speed ratio, 1.0 normal
    double beat;         // beats into the track at anchor_ns
    uint64_t anchor_ns;
    int has_downbeat;    // beat 0 of the track is a real downbeat
    uint32_t cue_ms;     // next cue point, 0 if unknown
    uint32_t phrase_beats;  // beats left in the current phrase, 0 if unknown
    char musical_key[8];
    char track_id[32];
    char title[64];
    char artist[64];
    uint64_t heard_ns;   // when the last update arrived
} sbd_deck;

typedef struct {
    double tempo;        // beats per minute
    double beat;         // at anchor_ns
    uint64_t anchor_ns;
    uint8_t beats_per_bar;
    int playing;
    int has_downbeat;    // beat 0 is a downbeat, so bar position can be adopted
    uint64_t heard_ns;
} sbd_source;

typedef struct {
    double tempo;        // what followers should extrapolate with (includes the phase correction)
    double beat;         // at anchor_ns
    uint64_t anchor_ns;
    uint8_t beats_per_bar;
    uint32_t timeline;   // raised when the bar position moved by whole beats
    int source;          // SBD_SRC_*; -1 while free-running with no source
    int deck;            // deck id when source is SBD_SRC_DECK, else 0
    int handing_over;    // 1 while still converging on the new source's phase
} sbd_clock;

typedef struct {
    sbd_deck decks[SBD_MAX_DECKS];
    sbd_source src[SBD_SRC_COUNT];  // SBD_SRC_DECK slot unused: decks are used directly
    int pin_kind;        // -1 not pinned
    int pin_deck;
    int cur_kind;        // current choice, -1 none
    int cur_deck;
    // tuning
    double max_slew;     // fraction of a beat per beat the phase may be nudged, default 0.02
    double tempo_glide;  // BPM per second the tempo may move toward the new source, default 8
    double gain;         // phase correction gain, 1/s
    // output state
    sbd_clock out;
    double base_tempo;   // glided tempo before the phase correction
    uint64_t last_tick_ns;
    int started;
} sbd_model;

void sbd_init(sbd_model *m);

// A deck record from a bridge. Matched by id; `heard_ns` is set from now_ns.
void sbd_deck_update(sbd_model *m, const sbd_deck *d, uint64_t now_ns);
// A clock source: SBD_SRC_INTERNAL, AUDIO, MIDI or LINK.
void sbd_source_update(sbd_model *m, int kind, const sbd_source *s, uint64_t now_ns);

// Manual pick: kind (and deck id for SBD_SRC_DECK). sbd_unpin returns to automatic.
void sbd_pin(sbd_model *m, int kind, int deck);
void sbd_unpin(sbd_model *m);

// The rules, in order: pinned (if fresh and playing), tempo-master deck, on-air playing deck,
// Link, MIDI clock, audio detection; the current choice stays on a tie. Returns 1 and the
// choice, or 0 when nothing is usable (the clock free-runs).
int sbd_select(sbd_model *m, uint64_t now_ns, int *kind, int *deck);

// Advance the suite clock to now_ns and return it. Call at the output rate (20 Hz or more).
const sbd_clock *sbd_tick(sbd_model *m, uint64_t now_ns);

// The beat of a source or deck at time t.
double sbd_source_beat(const sbd_source *s, uint64_t t_ns);
double sbd_deck_beat(const sbd_deck *d, uint64_t t_ns);
double sbd_deck_tempo(const sbd_deck *d);

#endif
