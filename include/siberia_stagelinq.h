// Denon StageLinQ (Engine DJ, Prime, SC players): decoder and bridge into the deck model.
//
// Own code, written from public descriptions of the wire format (see docs/stagelinq.md). Pure
// logic, no sockets: a transport hands in datagrams and TCP messages with receive timestamps
// from one monotonic clock. Field offsets are unverified on hardware.
#ifndef SIBERIA_STAGELINQ_H
#define SIBERIA_STAGELINQ_H

#include <stddef.h>
#include <stdint.h>

#include "siberia_deck.h"

#define SLQ_DISCOVERY_PORT 51337
#define SLQ_MAX_PLAYERS 4
#define SLQ_SOURCE_CODE 7  // bus-spec `source`: Denon StageLinQ

typedef struct {
    uint8_t token[16];
    char device[64];    // "source" string: the device name
    char action[40];    // DISCOVERER_HOWDY_ or DISCOVERER_EXIT_
    char software[40];
    char version[24];
    uint16_t port;      // TCP port of the service directory
} slq_discovery;

typedef struct {
    uint64_t clock_ns;  // the player's own clock, informational
    uint32_t players;
    double beat[SLQ_MAX_PLAYERS];        // beats into the track
    double total_beats[SLQ_MAX_PLAYERS];
    double bpm[SLQ_MAX_PLAYERS];         // effective BPM, pitch included
} slq_beatinfo;

typedef struct {
    char name[96];      // e.g. /Engine/Deck1/Play
    char json[160];     // e.g. {"state":true,"type":1}
} slq_state;

// Each returns 1 on success, 0 on a malformed or other message. `len` is the whole datagram or
// the payload after the 4-byte TCP length prefix.
int slq_decode_discovery(const uint8_t *p, size_t len, slq_discovery *out);
int slq_decode_beatinfo(const uint8_t *p, size_t len, slq_beatinfo *out);
int slq_decode_state(const uint8_t *p, size_t len, slq_state *out);

// Tiny JSON field readers for the flat values StateMap sends. Return 1 if found.
int slq_json_number(const char *json, const char *key, double *out);
int slq_json_bool(const char *json, const char *key, int *out);
int slq_json_string(const char *json, const char *key, char *out, size_t cap);

typedef struct {
    sbd_deck decks[SLQ_MAX_PLAYERS];
    int seen[SLQ_MAX_PLAYERS];
    double track_bpm[SLQ_MAX_PLAYERS];   // from state, 0 if unknown
    double input_delay_ms;               // subtracted from the receive time, default 0
} slq_bridge;

void slq_bridge_init(slq_bridge *b);
// Beat info re-anchors each deck's grid at the receive time. Publishes into `m`.
void slq_bridge_feed_beat(slq_bridge *b, sbd_model *m, const slq_beatinfo *bi, uint64_t now_ns);
// A StateMap value. Updates flags and metadata of the deck in the path and publishes it.
void slq_bridge_feed_state(slq_bridge *b, sbd_model *m, const slq_state *st, uint64_t now_ns);

// ---- Handshake messages, frame dispatch, JSON debug form (src/siberia_stagelinq_io.c) ----
// Opcodes are from public descriptions and unverified on hardware.
enum { SLQ_MSG_SERVICE_ANNOUNCE = 0, SLQ_MSG_SERVICES_REQUEST = 2 };
#define SLQ_STATE_SUBSCRIBE 0x000007d2u
#define SLQ_BEAT_START 0u
enum { SLQ_SVC_STATEMAP = 1, SLQ_SVC_BEATINFO = 2 };

typedef struct {
    char name[32];  // "StateMap", "BeatInfo", ...
    uint16_t port;
} slq_service;

// Encoders write one message (no TCP length prefix) and return its size, 0 if `cap` is too small.
size_t slq_encode_discovery(uint8_t *out, size_t cap, const slq_discovery *d);
size_t slq_encode_services_request(uint8_t *out, size_t cap, const uint8_t token[16]);
size_t slq_encode_service_announce(uint8_t *out, size_t cap, const uint8_t token[16], const char *service,
                                   uint16_t port);
size_t slq_encode_state_subscribe(uint8_t *out, size_t cap, const char *name);
size_t slq_encode_beat_start(uint8_t *out, size_t cap);
int slq_decode_service(const uint8_t *p, size_t len, slq_service *out);

// Decode one TCP payload of a service and feed it. Returns 1 if it was a known message.
int slq_bridge_feed_frame(slq_bridge *b, sbd_model *m, int service, const uint8_t *p, size_t len,
                          uint64_t now_ns);

// One-line JSON debug form (docs/bus-spec.md) of a deck and of the suite clock. 1 on success.
int slq_json_deck(const sbd_deck *d, uint64_t t_ns, char *out, size_t cap);
int slq_json_clock(const sbd_clock *c, uint64_t t_ns, char *out, size_t cap);

#endif
