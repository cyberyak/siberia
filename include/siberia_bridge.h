/* OSC and MIDI bridge logic for Siberia Bus (docs/bridge.md).
 *
 * The transports (UDP socket, CoreMIDI) live in tools/bus_bridge.c. This library takes raw OSC packets
 * and raw MIDI messages in, turns them into bus parameter sets and cues through the mapping rules, and
 * watches bus parameters to hand OSC packets and MIDI messages out. It is thread safe: MIDI callbacks
 * and the main loop may call it at once.
 *
 * Mapping file, one rule per line, `#` starts a comment, [ ] optional:
 *   osc <address>            => param <app> <key> [lo hi]    OSC float 0..1 becomes lo..hi (default 0..1)
 *   osc <address>            => cue <app> <key>              any message with no argument or a non-zero one
 *   midi cc <n> [ch <c>]     => param <app> <key> [lo hi]    value 0..127 becomes lo..hi
 *   midi note <n> [ch <c>]   => cue <app> <key>              note on with velocity > 0
 *   param <app> <key>        => osc <address> [lo hi]        value lo..hi is sent as float 0..1
 *   param <app> <key>        => midi cc <n> [ch <c>] [lo hi] value lo..hi is sent as 0..127
 * Channels are 1..16; without `ch`, input takes any channel and output uses channel 1. */
#pragma once
#include "siberia_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sbr sbr;
typedef void (*sbr_send_fn)(void *user, const uint8_t *data, size_t n);

typedef struct {
  long osc_in, osc_out, midi_in, midi_out; /* messages taken in, sent out */
  long applied;    /* parameter sets and cues sent on the bus */
  long unresolved; /* inputs that matched a rule whose target app is not on the bus */
  int rules, learning;
} sbr_stats;

/* `b` stays the caller's. The bridge describes its counters as parameters (osc_in, osc_out, midi_in,
 * midi_out, rules, learning) so the bus monitor shows what it is doing. Call it right after sbus_open. */
sbr *sbr_create(sbus *b);
void sbr_destroy(sbr *r);

/* Rules. Return 0, or -1 with `err` filled (file load gives "path:line: reason"). */
int sbr_add_rule(sbr *r, const char *line, char *err, size_t err_size);
int sbr_load(sbr *r, const char *path, char *err, size_t err_size);
int sbr_rule_count(sbr *r);

void sbr_set_osc_out(sbr *r, sbr_send_fn fn, void *user);
void sbr_set_midi_out(sbr *r, sbr_send_fn fn, void *user);

/* Inputs. Return the number of bus messages sent. */
int sbr_osc_in(sbr *r, const uint8_t *packet, size_t n);
int sbr_midi_in(sbr *r, const uint8_t *msg, size_t n);

/* Learn: `spec` is "param <app> <key> [lo hi]" or "cue <app> <key>". The next MIDI CC (param) or note
 * on (cue), or the next OSC message of either, becomes a rule. The rule's line is then returned by
 * sbr_take_learned so the caller can save it to the mapping file. */
int sbr_learn(sbr *r, const char *spec, char *err, size_t err_size);
int sbr_take_learned(sbr *r, char *line, size_t size); /* 1 when a learned rule was waiting */

/* Call often (every few ms): drains bus events, sends changed parameters out, refreshes the counters. */
void sbr_tick(sbr *r);
void sbr_stats_get(sbr *r, sbr_stats *out);

#ifdef __cplusplus
}
#endif
