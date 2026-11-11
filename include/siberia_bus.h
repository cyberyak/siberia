/* Siberia Bus reference library (docs/bus-spec.md, draft 1).
 *
 * One bus handle per app. It runs its own thread: discovery, clock election and
 * following, parameters, cues and feeds. Everything an app has to react to
 * (cues, parameter sets, onsets, feeds, acks, peers coming and going) comes out
 * of sbus_poll() as an event; sbus_event_json() prints it in the spec's JSON
 * debug form so bindings stay thin.
 *
 * Transports: UDP multicast (spec "UDP multicast, on the LAN") and, between peers on
 * the same Mac, shared memory (src/siberia_bus_shm.h). Both are used at once: a peer
 * on this Mac is reached through its shared-memory ring, anything else through UDP,
 * and UDP stays the fallback when shared memory is off or fails. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "siberia_map.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SBUS_MAX_MSG 1200
#define SBUS_HEADER 32
#define SBUS_MAX_PAYLOAD (SBUS_MAX_MSG - SBUS_HEADER)
#define SBUS_MAX_PORTS 64
#define SBUS_PORT 47800
#define SBUS_GROUP "239.255.83.66"
#define SBUS_NAME_MAX 63
#define SBUS_KEY_MAX 47
#define SBUS_STATE_TOPIC_MAX 63    /* STATE topic, dot-separated */
#define SBUS_STATE_CHUNK 1000      /* STATE bytes per page; fixed, so a page count can be checked */
#define SBUS_STATE_MAX_JSON 65536  /* STATE payload over all pages */

enum {
  SBUS_HELLO = 0x0101, SBUS_BYE = 0x0102, SBUS_PRESENCE = 0x0103, SBUS_CAPABILITIES = 0x0104,
  SBUS_TIME_PING = 0x0105, SBUS_TIME_PONG = 0x0106, SBUS_ACK = 0x0107, SBUS_QUERY = 0x0108, SBUS_PORTS = 0x0109,
  SBUS_CLOCK = 0x0201,
  SBUS_PARAM_DESCRIBE = 0x0301, SBUS_PARAM_VALUES = 0x0302, SBUS_PARAM_SET = 0x0303, SBUS_PARAM_SUBSCRIBE = 0x0304,
  SBUS_CUE_GO = 0x0401, SBUS_SCENE_GO = 0x0402,
  SBUS_MAP_DESCRIBE = 0x0601, SBUS_MAP_SET = 0x0602,
  SBUS_COLOURS = 0x0501, SBUS_LEVELS = 0x0502, SBUS_ONSET = 0x0503, SBUS_DECK = 0x0504,
  SBUS_STATE = 0x0603,
  /* Pseudo types delivered only as events, never on the wire. */
  SBUS_EV_PEER_UP = 0x7001, SBUS_EV_PEER_DOWN = 0x7002, SBUS_EV_MASTER = 0x7003
};
enum { SBUS_FLAG_ACK_REQ = 1, SBUS_FLAG_AUTH = 2, SBUS_FLAG_RESEND = 4, SBUS_FLAG_UNICAST = 8 };
enum { SBUS_ROLE_CLOCK_SOURCE = 1, SBUS_ROLE_CLOCK_FOLLOWER = 2, SBUS_ROLE_CUE_SENDER = 4, SBUS_ROLE_CUE_RECEIVER = 8,
       SBUS_ROLE_PARAM_PUBLISHER = 16, SBUS_ROLE_PARAM_CONTROLLER = 32, SBUS_ROLE_FEED_PUBLISHER = 64, SBUS_ROLE_FEED_SUBSCRIBER = 128,
       SBUS_ROLE_MAP_OWNER = 256, SBUS_ROLE_MAP_VIEWER = 512 };
enum { SBUS_ACK_ACCEPTED = 0, SBUS_ACK_DONE = 1, SBUS_ACK_UNKNOWN_KEY = 2, SBUS_ACK_REFUSED = 3, SBUS_ACK_STALE = 4, SBUS_ACK_MALFORMED = 5 };
enum { SBUS_PARAM_FLOAT = 0, SBUS_PARAM_INT = 1, SBUS_PARAM_BOOL = 2, SBUS_PARAM_ENUM = 3, SBUS_PARAM_TRIGGER = 4, SBUS_PARAM_COLOUR = 5 };
enum { SBUS_PF_WRITABLE = 1, SBUS_PF_BIPOLAR = 2 };

typedef struct sbus sbus;

typedef struct {
  const char *app, *name, *project, *tag; /* app id (`vrs`), instance name, project, tag */
  const char *iface;      /* IPv4 of the interface for multicast; NULL = system default */
  const char *group;      /* NULL = SBUS_GROUP */
  uint16_t port;          /* 0 = SBUS_PORT */
  uint8_t clock_rank;     /* 0 never master, 1 own clock, 2 transport/beat tracking, 3 bridge */
  uint32_t roles;         /* SBUS_ROLE_* */
  uint32_t output_latency_us;
  uint64_t host_id;       /* 0 = this Mac. Tests set it to pretend to be another Mac */
  int auto_ack;           /* 1 = answer cues with `accepted` by itself */
  int no_shm;             /* 1 = UDP only (also: environment SBUS_NO_SHM). Default: shared memory between peers on this Mac */
} sbus_config;

typedef struct {
  uint64_t sender, host_id;
  uint32_t pid;
  uint8_t state;
  char app[64], name[64], project[64], tag[64];
  uint32_t roles, output_latency_us;
  uint8_t clock_rank;
  int incompatible;       /* another major version: shown, not used */
  int offset_valid;       /* time offset to this peer known */
  int64_t offset_ns;      /* peer clock - local clock */
  uint64_t last_seen_ns;
  int param_count;        /* parameters described (complete generation only) */
  int ports_count;        /* ports listed (complete PORTS generation only) */
} sbus_peer_info;

typedef struct {
  double tempo, beat;
  uint64_t anchor_ns;
  uint32_t timeline;
  uint8_t beats_per_bar, flags, source, rank;
  uint32_t pin_seq;
  char source_name[64];
} sbus_clock_msg;
enum { SBUS_CLK_PLAYING = 1, SBUS_CLK_MASTER = 2, SBUS_CLK_CANDIDATE = 4, SBUS_CLK_PINNED = 8 };

typedef struct {
  int have;               /* a clock is known */
  int is_master;          /* this peer is the master */
  uint64_t master;        /* sender id of the master (own id if is_master) */
  int playing;
  double tempo, beat;     /* beat as shown (with slew applied) at the asked time */
  double phase;           /* 0..1 */
  uint32_t bar, beat_in_bar, timeline;
} sbus_beat;

typedef struct {
  uint16_t type; uint32_t seq; uint8_t flags;
  uint64_t from, time_ns /* sender clock */, rx_ns /* local clock */;
  union {
    struct { uint64_t target; double at_beat; uint64_t at_ns, at_local_ns; uint32_t timeline, fade_ms;
             uint8_t quantise, quantise_n, curve, action; char key[64], target_app[64]; } cue;
    struct { uint64_t target; uint32_t generation, ramp_ms; uint16_t index; float value; char key[64]; } pset;
    struct { uint32_t acked_seq; uint16_t acked_type; uint8_t status; char detail[64]; } ack;
    struct { uint64_t onset_ns, onset_local_ns; double beat; float strength; uint8_t kind; char feed[64]; } onset;
    struct { uint64_t frame_ns, frame_local_ns; uint8_t layout, w, h, format; char feed[64]; uint16_t nbytes; uint8_t data[1100]; } colours;
    struct { uint32_t generation; int count; } ports; /* a peer's complete PORTS list arrived: sbus_peer_ports() */
    struct { sbm_set set; uint32_t id; uint8_t status; } mset;           /* MAP_SET applied (owner) */
    struct { uint32_t generation; int count; int owner_away; } map;      /* MAP_DESCRIBE: a generation completed (viewer) */
    struct { uint64_t block_ns; uint8_t count, flags; float rms, peak, bands[32]; char feed[64]; } levels;
    /* json is malloc'd, NUL-terminated, owned by whoever polled it: call sbus_event_free() */
    struct { char topic[64]; uint32_t rev, json_len; char *json; uint64_t ts_local_ns; } state;
  } u;
} sbus_event;
/* Releases what an event owns (the STATE payload). Safe on any event, and to call twice. */
void sbus_event_free(sbus_event *ev);

typedef struct {
  int is_owner;           /* this peer owns the mappings */
  int owned_elsewhere;    /* wanted to own, another peer does: stay a viewer, show "mapping owned by <owner_name>" */
  uint64_t owner;         /* sender id of the owner (own id if is_owner), 0 unknown */
  char owner_name[64];
  uint32_t generation;
  int count;
  int complete;           /* viewer: a complete generation is held */
  int owner_away;         /* viewer: the owner left; the table is kept */
} sbus_map_status;

uint64_t sbus_now_ns(void);
int sbus_addr_is_lan(uint32_t addr_net_order); /* 1 for loopback, 10/8, 172.16/12, 192.168/16, 169.254/16 */
/* Bus key (HKDF/HMAC, AUTH flag): not in draft 1. Messages with AUTH are dropped. */
sbus *sbus_open(const sbus_config *cfg);   /* NULL on failure (socket errors) */
void sbus_close(sbus *b);                  /* sends BYE */
uint64_t sbus_sender_id(const sbus *b);
int sbus_shm_active(const sbus *b);                    /* 1 when the shared-memory transport is set up (else UDP only) */
int sbus_peer_transport(sbus *b, uint64_t sender);     /* 1 = shared memory, 0 = UDP, -1 unknown peer */
uint64_t sbus_host_id(const sbus *b);

/* Events. timeout_ms 0 = do not wait. Returns 1 when `ev` was filled. */
int sbus_poll(sbus *b, sbus_event *ev, int timeout_ms);
int sbus_event_json(const sbus_event *ev, char *out, size_t size);

/* Peers. */
int sbus_peers(sbus *b, sbus_peer_info *out, int max);
int sbus_peers_json(sbus *b, char *out, size_t size);
int64_t sbus_peer_offset(sbus *b, uint64_t sender, int *valid);
uint64_t sbus_peer_to_local(sbus *b, uint64_t sender, uint64_t t); /* 0 if unknown peer */

/* Ports (spec PORTS 0x0109): what this app reads and writes, and what other peers do. */
enum { SBUS_PORT_IN = 0, SBUS_PORT_OUT = 1 };
enum { SBUS_KIND_OTHER = 0, SBUS_KIND_STREAM, SBUS_KIND_BANK, SBUS_KIND_PARAM, SBUS_KIND_DISPLAY, SBUS_KIND_UNIVERSE,
       SBUS_KIND_AUDIO, SBUS_KIND_MIDI, SBUS_KIND_OSC, SBUS_KIND_CAMERA };
enum { SBUS_PORT_LIVE = 0, SBUS_PORT_STALE = 1, SBUS_PORT_MISSING = 2 };
typedef struct {
  uint8_t direction;      /* SBUS_PORT_IN / OUT */
  uint8_t kind;           /* SBUS_KIND_*; a kind this library does not know reads as SBUS_KIND_OTHER */
  uint8_t raw_kind;       /* the byte on the wire; when sending, 0 = use `kind` */
  uint8_t status;         /* SBUS_PORT_* */
  char name[64], project[64], tag[64];
} sbus_port;
/* Publish own ports and the one-line state ("Night set · cue 12"). Sent at once, merged to one message per 100 ms.
 * Returns 0, or -1 for more than SBUS_MAX_PORTS. An unchanged list is not sent again. */
int sbus_ports(sbus *b, const sbus_port *list, int n, const char *state);
/* A peer's last complete list (sender 0 or own id = own). Returns the count, -1 when none is known yet. */
int sbus_peer_ports(sbus *b, uint64_t sender, sbus_port *out, int max, char *state, size_t state_size);
int sbus_peer_ports_json(sbus *b, uint64_t sender, char *out, size_t size); /* spec JSON form, one page with all ports */
/* Codec, exposed for tests and bridges. encode fills pages (each up to SBUS_MAX_PAYLOAD bytes); returns the page count or -1. */
int sbus_ports_encode(uint32_t generation, const char *state, const sbus_port *ports, int n,
                      uint8_t pages[][SBUS_MAX_PAYLOAD], size_t *lens, int max_pages);
/* decode one page payload; returns the entry count or -1 */
int sbus_ports_decode(const uint8_t *payload, size_t len, uint32_t *generation, int *page, int *pages,
                      char state[64], sbus_port *out, int max);
int sbus_ports_to_json(uint32_t generation, int page, int pages, const char *state, const sbus_port *ports, int n, char *out, size_t size);
/* parse the JSON form back; returns the entry count or -1 */
int sbus_ports_from_json(const char *json, uint32_t *generation, int *page, int *pages, char state[64], sbus_port *out, int max);
const char *sbus_kind_name(int kind);

/* Clock. beat_at() answers for a local time (add the output latency yourself). */
int sbus_beat_at(sbus *b, uint64_t local_ns, sbus_beat *out);
/* Set own clock: beat is the beat right now. new_timeline raises `timeline` (a jump). */
void sbus_clock_set(sbus *b, double tempo, double beat, int playing, int new_timeline, int source, const char *source_name);
void sbus_clock_pin(sbus *b, int pinned);
int sbus_clock_msg_get(sbus *b, uint64_t sender, sbus_clock_msg *out); /* last CLOCK heard; sender 0 = master */

/* Parameters. */
int sbus_param_add(sbus *b, const char *key, const char *label, const char *group, const char *unit,
                   int kind, int flags, float min, float max, float def); /* returns index or -1 */
int sbus_param_publish(sbus *b, int index, float value);
int sbus_param_value(sbus *b, int index, float *value);
int sbus_param_subscribe(sbus *b, uint64_t target, int rate_hz); /* lease; renewed for you */
int sbus_param_unsubscribe(sbus *b, uint64_t target);
int sbus_peer_param(sbus *b, uint64_t sender, const char *key, float *value); /* 0 ok, -1 unknown */
int sbus_param_set(sbus *b, uint64_t target, const char *key, float value, uint32_t ramp_ms, int discrete); /* seq or -1 */

/* Cues. Return the seq. sbus_cue_state tells how many of the expected peers confirmed. */
int sbus_cue_send(sbus *b, int type, uint64_t target, const char *key, const char *target_app,
                  double at_beat, uint64_t at_ns, uint32_t timeline, uint32_t fade_ms,
                  int quantise, int quantise_n, int curve, int action);
/* *expected / *confirmed / *refused counts; returns 1 once finished (all acked or retries over), 0 running, -1 unknown. */
int sbus_cue_state(sbus *b, uint32_t seq, int *expected, int *confirmed, int *refused);
int sbus_ack(sbus *b, const sbus_event *ev, int status, const char *detail);

/* Feeds. */
int sbus_send_colours(sbus *b, const char *feed, int layout, int w, int h, int format, uint64_t frame_ns, const uint8_t *entries, size_t nbytes);
int sbus_send_levels(sbus *b, const char *feed, uint64_t block_ns, int count, const float *bands, float rms, float peak, int flags);
int sbus_send_onset(sbus *b, const char *feed, uint64_t onset_ns, float strength, int kind);

/* STATE (docs/bus-spec.md): named JSON, retained per sender and topic, re-sent to peers that join.
 * publish: topic 1-63 chars of [A-Za-z0-9._-] (dot-separated), json valid UTF-8 of 1..SBUS_STATE_MAX_JSON bytes
 * (larger than one packet is paged by the library). Returns the revision (>0) or -1.
 * subscribe: events (type SBUS_STATE) for topics starting with prefix ("" = all); cached values are delivered at once.
 * get: copies the latest cached value of (sender, topic) (own id included) into out (NUL-terminated); returns its length,
 *      -1 when unknown, -2 when out is too small. ts_ns (optional) gets the sender's publish time on its clock. */
int sbus_state_publish(sbus *b, const char *topic, const char *json, size_t len);
int sbus_state_subscribe(sbus *b, const char *prefix);
int sbus_state_get(sbus *b, uint64_t sender, const char *topic, char *out, size_t size, uint64_t *ts_ns);

/* Test hook: drop the next n messages of this type on send (simulated loss). */
void sbus_test_drop(sbus *b, int type, int n);

/* Mappings (spec "Mappings"). The owner (the console) keeps the table; viewers (roles |= SBUS_ROLE_MAP_VIEWER)
 * rebuild it from MAP_DESCRIBE pages and ask for edits with MAP_SET. */
int sbus_map_own(sbus *b, int remote_edits, uint32_t generation); /* 0 ok; -1 another owner is on the bus (stay a viewer). generation 0 = wall clock seconds */
void sbus_map_remote_edits(sbus *b, int on);
int sbus_map_apply(sbus *b, const sbm_set *s, uint32_t *id);      /* owner's own edit; returns an SBM_ACK_* status, publishes */
int sbus_map_send(sbus *b, uint64_t owner, const sbm_set *s);      /* viewer: acknowledged MAP_SET to the owner (0 = the known one); seq or -1; poll sbus_cue_state(seq) */
/* Same from text: "op=add|change|remove|enable [id=N] [enabled=0|1] [gain=F] [centre=F] [range=F] [smooth=MS] [lost=hold|centre|zero]
 * src=KIND|PROJECT|TAG|KEY dst=KIND|PROJECT|TAG|KEY", KIND param|cv|feed|cue. Returns the seq or -1. */
int sbus_map_apply_text(sbus *b, const char *text, uint32_t *id);    /* owner: edit from text, returns SBM_ACK_* (5 on bad text), -1 if not the owner */
int sbus_map_send_text(sbus *b, uint64_t owner, const char *text);
int sbus_map_info(sbus *b, sbus_map_status *out);
int sbus_map_get(sbus *b, int index, sbm_mapping *out);            /* 0 ok, -1 out of range */
int sbus_map_json(sbus *b, char *out, size_t size);                /* the table as JSON */

#ifdef __cplusplus
}
#endif
