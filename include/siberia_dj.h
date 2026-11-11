/* OS2L and MIDI clock bridge logic for Siberia Bus (docs/dj-sync.md).
 *
 * Transports (OS2L TCP listener, CoreMIDI) live in tools/bus_dj.c. This library takes OS2L JSON
 * messages and MIDI real-time bytes in, feeds them to the deck model / suite clock (siberia_deck.h),
 * publishes the result as the bus CLOCK, turns OS2L buttons and commands into cues and parameter
 * sets, and sends the bus clock out as MIDI clock. Times are from one monotonic clock (sbus_now_ns).
 *
 * Rules, one per line, `#` comments, names with spaces in double quotes:
 *   os2l btn "<name>" => cue <app> <key>             a button turned on
 *   os2l cmd <id>     => param <app> <key> [lo hi]   command value 0..1 becomes lo..hi
 * Controller knobs and buttons (MIDI CC and notes, with learn) are the OSC/MIDI bridge's job
 * (siberia_bridge.h); this library only adds the DJ sync side. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "siberia_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sbj sbj;
typedef void (*sbj_send_fn)(void *user, const uint8_t *data, size_t n);

typedef struct {
  long os2l_in, beats, buttons, commands, midi_ticks, midi_out, applied, unresolved;
  int rules;
  double tempo; /* the suite clock this bridge publishes; 0 while it has no source */
  int source;   /* SBD_SRC_*, -1 none */
} sbj_stats;

/* `b` stays the caller's. Call right after sbus_open: the bridge describes its counters as parameters. */
sbj *sbj_create(sbus *b);
void sbj_destroy(sbj *j);

/* Rules. Return 0, or -1 with `err` filled. */
int sbj_add_rule(sbj *j, const char *line, char *err, size_t err_size);
int sbj_load(sbj *j, const char *path, char *err, size_t err_size);

/* Latency offsets in ns. in: how late the source's beats reach us (the beat is moved back by it).
 * out: how early MIDI clock leaves (positive sends ahead, for gear with output delay). */
void sbj_set_latency(sbj *j, int64_t in_ns, int64_t out_ns);

/* One OS2L JSON message (as read from the TCP stream, split at object ends). Returns 1 when it was understood. */
int sbj_os2l_in(sbj *j, const char *json, size_t n, uint64_t now_ns);
/* MIDI real-time input: a 1-byte message 0xF8 clock, 0xFA start, 0xFB continue, 0xFC stop. Others are ignored (0). */
int sbj_midi_in(sbj *j, const uint8_t *msg, size_t n, uint64_t now_ns);

/* Send the bus clock out as MIDI clock (24 ticks per beat, start/continue/stop). NULL turns it off. */
void sbj_set_midi_clock_out(sbj *j, sbj_send_fn fn, void *user);

/* Call every few ms: advances the suite clock, publishes CLOCK at 20 Hz, sends MIDI clock ticks, refreshes counters. */
void sbj_tick(sbj *j, uint64_t now_ns);
void sbj_stats_get(sbj *j, sbj_stats *out);

#ifdef __cplusplus
}
#endif
