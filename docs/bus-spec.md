# Siberia Bus, draft 1

The bus carries everything between the owner's apps that isn't video: the clock, cues and scenes, parameters, and analysis feeds such as colours and levels. Video stays on Siberia streams ([protocol.md](protocol.md)), and single numbers shared on one Mac stay on CV banks ([cv.md](cv.md)). External sync (Ableton Link, DJ decks and software, MIDI clock, OSC) enters through small bridges that speak the bus, so apps only ever implement this one protocol.

**Status:** design only. Nothing here is built yet. Byte layouts are meant to be final for version 1.0 once the first library and two apps pass the use cases at the end; until then they can change.

## Terms

- **Peer:** one running app or bridge on the bus. A copy of VRS, Lights, the Videomancer simulator, a Pro DJ Link bridge.
- **Sender id:** a random 64-bit number a peer picks at launch. It names the peer in every message. It changes every launch; saved settings use the instance name, project and tag instead, as CV mappings do.
- **Instance name:** the peer's name on the Mac, like a stream or bank name: `VRS 2`, `Lights`. Unique per Mac.
- **Host id:** a 64-bit hash of the Mac's hardware UUID. Peers with the same host id share one clock (`CLOCK_UPTIME_RAW`) and can use shared memory.
- **Message:** one envelope plus one payload. The same bytes go over every transport.
- **State message:** says what something is now (clock, parameter values, colours, levels, deck). Newest wins; a lost one is replaced by the next.
- **Event message:** says something happened or must happen (cue, scene go, parameter set, onset). Some are acknowledged.
- **Master:** the one peer whose clock everyone follows.

## Conventions

- All integers are **little-endian**, the native order of every machine we target.
- Floats are IEEE 754 `f32` or `f64`, little-endian.
- A **string** is a `u8` length followed by that many bytes of UTF-8, with no terminator. Limits: names, projects and tags 63 bytes (`SIBERIA_NAME_MAX`), keys and labels 47 bytes (as `SIBERIA_CV_KEY_MAX`), everything else 63 unless stated.
- **Times** are `u64` nanoseconds on the **sender's** `siberia_now_ns` clock (`CLOCK_UPTIME_RAW`, shared by every process on a Mac and matching display link timestamps). Receivers on another host convert with the offset they measured to that sender (see Time sync). On one Mac the offset is zero.
- **Sequence numbers** are `u32`, compared with serial-number arithmetic (`(int32_t)(a - b) > 0` means `a` is newer), so wrapping is harmless, as for CV values.
- Reserved bytes and unknown flag bits are sent as zero and ignored on receipt.
- Type codes are written `0x0201`; on the wire that is `01 02`.

## Envelope

Every message starts with a 32-byte header.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `magic` | `53 42 55 53`, ASCII `SBUS` |
| 4 | 1 | `major` | 1. A different major means the message can't be read; see Versioning |
| 5 | 1 | `minor` | 0. Additions only |
| 6 | 2 | `type` | Message type, table below |
| 8 | 2 | `flags` | Bit 0 `ACK_REQ`: the receiver must acknowledge. Bit 1 `AUTH`: a 16-byte tag follows the payload. Bit 2 `RESEND`: a retransmission of an earlier `seq`. Bit 3 `UNICAST`: sent to one peer only |
| 10 | 2 | `length` | Payload length in bytes, not counting the header or tag |
| 12 | 8 | `sender` | Sender id |
| 20 | 4 | `seq` | Per sender, one counter for all types, +1 per new message. A resend keeps its original `seq` |
| 24 | 8 | `time_ns` | When the message was made, on the sender's clock |
| 32 | `length` | payload | Layout per type |
| 32 + `length` | 16 | tag | Only with `AUTH`; see Security |

A whole message is at most **1200 bytes**, so it fits one UDP datagram on any LAN without IP fragmentation. The 1200 counts everything: header, payload and, when present, the tag. So the payload may be at most:

| Bus key | Payload limit | Why |
|---|---|---|
| None | **1168 bytes** | 1200 − 32 header |
| Set | **1152 bytes** | 1200 − 32 header − 16 tag |

Every "fits in one message" count in this spec gives both figures. A sender always checks against the limit for its own key setting; a library may simply use 1152 everywhere. Payloads that could be larger (parameter descriptions) are split into pages.

### Message types

| Code | Name | Kind | Delivery |
|---|---|---|---|
| `0x0101` | `HELLO` | Session | Sent 3 times at start |
| `0x0102` | `BYE` | Session | Sent 3 times at clean exit |
| `0x0103` | `PRESENCE` | State | Every 1 s |
| `0x0104` | `CAPABILITIES` | State | After `HELLO`, on change, on `QUERY` |
| `0x0105` | `TIME_PING` | Session | Unicast, unacked |
| `0x0106` | `TIME_PONG` | Session | Unicast reply |
| `0x0107` | `ACK` | Session | Unicast reply to `ACK_REQ` |
| `0x0108` | `QUERY` | Session | Asks a peer to resend a state message |
| `0x0109` | `PORTS` | State | After `HELLO`, on change (within 100 ms), on `QUERY` |
| `0x0201` | `CLOCK` | State | Master 20 Hz, candidates 2 Hz, plus at once on any change |
| `0x0301` | `PARAM_DESCRIBE` | State | On change, on `QUERY` |
| `0x0302` | `PARAM_VALUES` | State | While someone subscribes, up to the asked rate |
| `0x0303` | `PARAM_SET` | Event | Newest wins; `ACK_REQ` for discrete values |
| `0x0304` | `PARAM_SUBSCRIBE` | State | Lease, renewed every 2 s |
| `0x0401` | `CUE_GO` | Event | Always `ACK_REQ` |
| `0x0402` | `SCENE_GO` | Event | Always `ACK_REQ` |
| `0x0501` | `COLOURS` | State | Per video frame, up to 60 Hz |
| `0x0502` | `LEVELS` | State | Per audio block or frame |
| `0x0503` | `ONSET` | Event | Sent twice, unacked |
| `0x0504` | `DECK` | State | On change and 4 Hz |
| `0x0601` | `MAP_DESCRIBE` | State | On change, on `QUERY`, 1 Hz while the owner runs |
| `0x0602` | `MAP_SET` | Event | Always `ACK_REQ` |
| `0x0603` | `STATE` | State | On change, to a peer that joins, every 3 s, on `QUERY` |

The high byte is the family: `01` session, `02` clock, `03` parameters, `04` cues, `05` feeds, `06` mappings and named state. `0xF000` and above are for experiments and are never sent by released builds.

## JSON debug form

Tools (`bus dump`, `bus send`, logs, tests) show and accept messages as one JSON object per line. It is never sent on the wire. Field names match this spec; the header fields come first, ids are 16 hex digits, and derived values that aren't on the wire are prefixed `_`:

```json
{"v":"1.0","type":"CLOCK","flags":[],"from":"1122334455667788","seq":1234,"t":1000000000000,
 "tempo":128.0,"beat":64.5,"anchor_ns":1000000000000,"timeline":3,"beats_per_bar":4,
 "playing":true,"master":true,"source":"prolink","rank":3,"pin_seq":0,"source_name":"CDJ-2",
 "_bar":16,"_beat_in_bar":0,"_phase":0.5}
```

Converting binary to JSON and back must give the same bytes; the round trip is part of the library's tests.

## Session messages

### HELLO `0x0101`, PRESENCE `0x0103` and BYE `0x0102`

All three share one payload, so any of them is enough to learn a peer.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `host_id` | Same value means same Mac, same clock |
| 8 | 4 | `pid` | |
| 12 | 2 | `unicast_port` | UDP port for replies to this peer; 0 if shared memory only |
| 14 | 1 | `state` | 0 starting, 1 ready, 2 leaving. `ready` as for CV banks: the project has fully loaded |
| 15 | 1 | reserved | |
| 16 | str | `app` | Stable app id: `vrs`, `lights`, `vmsim`, `bridge.prolink`, `bridge.link`, `bridge.midi`, `bridge.osc` |
| … | str | `name` | Instance name, `VRS 2` |
| … | str | `project` | As in CV banks: `Night set` |
| … | str | `tag` | Empty unless two windows have the same project open |

- A peer sends `HELLO` at 0, 100 and 300 ms after it joins, then `PRESENCE` every second.
- A peer that hears a `HELLO` from a sender it doesn't know answers with its own `PRESENCE` after a random 0–200 ms, so a newcomer learns everyone within half a second without a storm.
- A peer is gone after 3.5 s without any message from it, or at once on `BYE`. A crashed peer on the same Mac is noticed sooner, through the dead-name notification on its shared-memory connection.

### CAPABILITIES `0x0104`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `roles` | Bits: 0 clock source, 1 clock follower, 2 cue sender, 3 cue receiver, 4 parameter publisher, 5 parameter controller, 6 feed publisher, 7 feed subscriber, 8 mapping owner, 9 mapping viewer |
| 4 | 4 | `output_latency_us` | Time from "render now" to light leaving the output: display pipeline, DMX frame, fixture. Measured or user-set |
| 8 | 4 | `input_latency_us` | For sources: time from the event (a CDJ beat, an audio onset) to the message being sent. Already compensated by the sender; for display only |
| 12 | 1 | `clock_rank` | See Clock model; 0 never master |
| 13 | 1 | `count` | Number of type codes that follow |
| 14 | 2 × `count` | `types` | Every type this peer understands, `u16` each |

### TIME_PING `0x0105` and TIME_PONG `0x0106`

A follower on another host measures the offset to the master's clock the way NTP does.

- `TIME_PING` payload: `t1` `u64`, the ping's send time (also in the header).
- `TIME_PONG` payload: `t1` `u64` copied, `t2` `u64` when the ping arrived, `t3` `u64` when the pong was sent, all on the master's clock.
- When the pong arrives at local time `t4`: `offset = ((t2 - t1) + (t3 - t4)) / 2`, `rtt = (t4 - t1) - (t3 - t2)`.
- Pings go 4 times a second for the first 2 s, then once a second. The follower keeps the last 16 samples and uses the offset of the one with the lowest `rtt`; queuing delay only ever adds to `rtt`, so the fastest sample is the most honest.
- Peers with the same `host_id` skip this: their offset is zero.

Any peer may ping any other; followers only need the master.

### ACK `0x0107`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `acked_seq` | The `seq` being acknowledged |
| 4 | 2 | `acked_type` | Its type |
| 6 | 1 | `status` | 0 accepted (scheduled), 1 done, 2 unknown key, 3 refused (the user has disabled remote control of this), 4 stale (newer one already applied), 5 malformed |
| 7 | 1 | reserved | |
| 8 | str | `detail` | Short text for the sender's log; may be empty |

An `ACK` is sent unicast to the sender's `unicast_port`, or into its ring on shared memory. A receiver that sees a resend of something it already handled sends the same status again and does nothing else.

### QUERY `0x0108`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `target` | Who should answer; 0 everyone |
| 8 | 2 | `type` | `CAPABILITIES`, `PORTS`, `PARAM_DESCRIBE`, `CLOCK`, `DECK` or `MAP_DESCRIBE` |

The answer is the normal state message, sent the usual way. Answers to the same query within 100 ms are merged into one.

### PORTS `0x0109`

`CAPABILITIES` says what a peer *can* do; `PORTS` says what it is reading and writing right now: the video streams and CV banks it publishes and subscribes to, the bus parameters it controls, the displays, DMX universes, audio, MIDI, OSC and camera devices it has open. Studio's connections map draws it, and Studio's mapper lists every `out` entry as a source and every `in` entry as a destination, so one description serves both. It replaces the CV "status bank" that Studio once planned for the same job.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `generation` | Changes whenever the list or any entry's status changes |
| 4 | 1 | `page` | 0-based |
| 5 | 1 | `pages` | Total pages for this generation |
| 6 | 2 | `count` | Entries on this page |
| 8 | str | `state` | One line about the peer as a whole, for the map's label: the patch or show name and the current cue, `Night set · cue 12`. The same string on every page, so any page is readable alone |
| … | … | entries | `count` entries, below |

Entry:

| Size | Field | Notes |
|---|---|---|
| 1 | `direction` | 0 `in` (the peer reads it), 1 `out` (the peer produces it) |
| 1 | `kind` | 0 `other`, 1 `stream`, 2 `bank`, 3 `param`, 4 `display`, 5 `universe`, 6 `audio`, 7 `midi`, 8 `osc`, 9 `camera`. A receiver treats a value it doesn't know as `other` and keeps the entry |
| 1 | `status` | 0 `live`, 1 `stale`, 2 `missing` |
| 1 | reserved | |
| str | `name` | What the port is called, per kind below |
| str | `project` | Project of the Siberia source this port belongs to, as for CV banks; empty for devices |
| str | `tag` | Window tag of that source; usually empty |

What the strings mean, per kind:

| Kind | `name` | `project`, `tag` | Example |
|---|---|---|---|
| `stream` | The Siberia Video stream's name | Its publisher's, so an `in` entry on VRS and an `out` entry on Videomancer with the same three strings are the same stream | `main`, `Night set`, `` |
| `bank` | The CV bank's name | Its publisher's | `VRS 2`, `Night set`, `` |
| `param` | The parameter key | Its publisher's | `rack1/scroll1.speed`, `Night set`, `Left wall` |
| `display` | The display or output window, as the OS names it | Empty | `LG UltraFine 2` |
| `universe` | The DMX universe, `sACN 1`, `Art-Net 0.0.1`, `Enttec 1` | Empty | `sACN 1` |
| `audio` | The audio device and channel, `Scarlett 2i2 · 1-2` | Empty | `Scarlett 2i2 · 1-2` |
| `midi` | The MIDI port's name | Empty | `APC40 mkII` |
| `osc` | The endpoint, `udp:9000` for a listener, `udp:192.168.1.20:8000` for a destination | Empty | `udp:9000` |
| `camera` | The capture device's name | Empty | `FaceTime HD Camera` |

A port's identity is `(direction, kind, name, project, tag)`, and a peer lists each one once. Two peers' entries describe **one connection** when a peer's `in` entry and another peer's `out` entry have the same `(kind, name, project, tag)`; that is how `bus-monitor` and Studio's map show who reads whose stream, without either side naming the other's sender id. Device entries (`display` and the rest) have no matching peer: they are the suite's edges, drawn as such.

`status` is what the peer itself sees. For an `in` entry: `live` means data is arriving (a frame or CV within the last 2 s, a MIDI port open); `stale` means it was arriving and has stopped; `missing` means the peer wants it and can't find it (a mapping to a project that isn't open, an unplugged controller). For an `out` entry: `live` means it is being produced; `stale` means it exists but hasn't been written in 2 s (a paused source); `missing` means it is configured but can't be opened (a display that was unplugged, a universe whose interface is gone). A status change is a list change: it bumps `generation` and is sent like any other, so the map and the monitor see a dropped stream within a second.

Sending:

- After `HELLO`, with `CAPABILITIES`, and again on every change, at most once per 100 ms (changes within the window are merged into one new generation). A peer with nothing to describe sends one page with `count` 0 and its `state`.
- On `QUERY` for `PORTS`, every page.
- Not periodically. A late joiner learns everyone's ports from the `PRESENCE` answers to its `HELLO`: a peer that answers a newcomer's `HELLO` sends its `PORTS` after its `PRESENCE`. A peer that misses pages sends `QUERY`, as for `PARAM_DESCRIBE`.

Pages are filled up to the payload limit (1168 bytes, or 1152 with a bus key). The header is at most 72 bytes (8 fixed, `state` 1 + 63) and an entry at most 196 (4 fixed, three strings of 1 + 63), so at least 5 entries fit a page even at the limits, and about 30 with ordinary names. Receivers collect pages by `generation` exactly as for `PARAM_DESCRIBE`: a generation counts only once every page is in, and a page from a newer generation discards the half-collected one.

JSON form, one entry on Lights that reads VRS's stream and writes a universe:

```json
{"v":"1.0","type":"PORTS","flags":[],"from":"0f0e0d0c0b0a0908","seq":41,"t":1000500000000,
 "generation":7,"page":0,"pages":1,"state":"Night set · cue 12",
 "ports":[
  {"direction":"in","kind":"stream","name":"main","project":"Night set","tag":"","status":"live"},
  {"direction":"in","kind":"midi","name":"APC40 mkII","project":"","tag":"","status":"missing"},
  {"direction":"out","kind":"universe","name":"sACN 1","project":"","tag":"","status":"live"}]}
```

`count` is not in the JSON form; it is the length of `ports`. A `kind` byte the library doesn't know is written in JSON as its number (`"kind":23`) and read back as that byte, so the round trip stays exact; the decoded entry reports it as `other`. The library's tests encode and decode an entry of every kind, plus one unknown kind.

## Clock

### CLOCK `0x0201`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `tempo` | `f64`, beats per minute |
| 8 | 8 | `beat` | `f64`, beat count at `anchor_ns`. Beat 0 is a downbeat |
| 16 | 8 | `anchor_ns` | `u64`, sender's clock |
| 24 | 4 | `timeline` | `u32`, +1 whenever the beat jumps rather than flows (a new track, a reset, a new master that doesn't continue phase) |
| 28 | 1 | `beats_per_bar` | Usually 4 |
| 29 | 1 | `flags` | Bit 0 playing, bit 1 master, bit 2 candidate, bit 3 pinned by the user |
| 30 | 1 | `source` | 0 internal, 1 Ableton Link, 2 Pro DJ Link (CDJ), 3 MIDI clock, 4 OSC, 5 audio beat tracking, 6 DJ software, 7 Denon StageLinQ, 255 other |
| 31 | 1 | `rank` | Election rank, below |
| 32 | 4 | `pin_seq` | `u32`. 0 when not pinned. When the user pins this peer, it sets `pin_seq` to one more than the highest `pin_seq` it has heard on the bus; see Choosing the master |
| 36 | str | `source_name` | `CDJ-2`, `Live`, `Rekordbox`, or empty |

Bar, beat in bar and phase are derived, not sent, so they can never disagree:

```
beat(t)      = beat + (t - anchor_ns) * tempo / 60e9        (t on the sender's clock)
bar          = floor(beat(t) / beats_per_bar)
beat_in_bar  = floor(beat(t)) mod beats_per_bar
phase        = beat(t) - floor(beat(t))                      0 at the beat, 0.5 halfway
```

When not playing, `beat` stays fixed and `tempo` is still the tempo to use when play starts.

### Choosing the master

Every peer with `clock_rank` above 0 is a candidate. Ranks:

| Rank | Who |
|---|---|
| 0 | Never master (pure followers) |
| 1 | An app's own free-running clock: the default when nothing else is there |
| 2 | An app with a running transport or its own audio beat tracking |
| 3 | A bridge to an external source: Pro DJ Link, Ableton Link, MIDI clock, DJ software |

The master is the candidate that is best by these rules, in order:

1. **Pinned** beats unpinned. The user pins a master in any app's clock menu; that app sends `pinned` and a new `pin_seq`. If two are pinned, the higher `pin_seq` wins (compared as plain `u32`; ties, which only happen when two users pin within one `CLOCK` interval, go to the lower sender id), and the loser clears its pin and its `pin_seq` when it sees that. Every peer sees the same two numbers, so all agree without a pin time.
2. **Higher rank.**
3. **Playing** beats stopped.
4. **The current master stays** if still equal on 1–3, so the bus never flips between equals.
5. **Lower sender id**, so a fresh bus agrees without talking.

Each candidate sends `CLOCK` at 2 Hz with `candidate` set, and every peer runs the rules on what it has heard, so they all reach the same answer. The winner sets `master` and goes to 20 Hz. A master that hears a better candidate stops being master after its next bar line, which gives followers a clean place to change.

A new master **continues phase** when it can: an internal clock taking over adopts the old master's tempo and beat and keeps `timeline`. An external source can't (a CDJ has its own downbeats), so it raises `timeline`, and followers move to it as a jump (below).

If no `CLOCK` comes from the master for 500 ms (ten intervals), peers drop it and elect again. Until a new master speaks, followers keep running on the last anchor, so a lost master costs no glitch, only drift at the free-running rate.

### Following without jitter

A follower never adds up intervals between messages. Each `CLOCK` carries a complete anchor, a beat at a known time, so the follower's model is always "the latest anchor, extrapolated". Network delay and when the message happens to arrive don't matter, because `anchor_ns` says when the beat was true, not when the packet landed. The only error is the clock offset, which is filtered (Time sync), so errors can't accumulate.

On each `CLOCK` from the master:

1. Convert `anchor_ns` to local time with the offset.
2. Compare the new model's beat now with the beat the follower is currently showing: the error `e`, in beats.
3. If `timeline` changed or `|e| > 0.25` beat, **jump**: adopt the new model at once, or at the next local bar line if the app prefers (VRS's choice; Lights jumps at once).
4. Otherwise **slew**: adopt the new model but show `model + correction`, where the correction starts at `-e` and shrinks to zero, at most 2% of a beat per beat. Strobes stay smooth and converge within a few beats.
5. Tempo changes from a smooth source (a DJ riding the pitch fader) come through as anchors with a new tempo, and are followed the same way.

### Latency compensation

Every app knows its own output latency (`output_latency_us` in `CAPABILITIES`) and applies it itself. To show the beat that is true when its output is seen, an app renders for `now + output_latency`:

```
render_beat = beat_local(now + output_latency)
```

So a projector two frames behind starts a strobe two frames early, and its flash leaves the lens at the same moment as a fixture's. Sources compensate on the way in: a bridge subtracts its known input delay before setting `anchor_ns`. Each app also has a user trim in milliseconds, added to its output latency, for what can't be measured. Nobody compensates for anybody else, so adding a peer never changes anyone's timing.

## Parameters

Parameters are values an app lets other apps see and set, with the same identity rules as CVs: a parameter is named by its publisher's project and tag and its own `key`, never by sender id or index, so mappings survive restarts. On one Mac, a value that is also a CV is read from the CV bank, which is cheaper; the bus form is for other Macs and for setting values. A bridge that relays CVs to the LAN publishes them as parameters with the same keys.

### PARAM_DESCRIBE `0x0301`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `generation` | Changes whenever the list changes, as a CV catalogue generation does |
| 4 | 1 | `page` | 0-based |
| 5 | 1 | `pages` | Total pages for this generation |
| 6 | 2 | `count` | Entries on this page |
| 8 | … | entries | `count` entries, below |

Entry:

| Size | Field | Notes |
|---|---|---|
| 2 | `index` | Used by `PARAM_VALUES` and `PARAM_SET` for this generation only |
| 1 | `kind` | 0 float, 1 int, 2 bool, 3 enum, 4 trigger, 5 colour (packed RGB in an int) |
| 1 | `flags` | Bit 0 writable, bit 1 bipolar, bit 2 relayed (came from another peer; hidden by default, to avoid echoes) |
| 4 | `min` | `f32` |
| 4 | `max` | `f32` |
| 4 | `default` | `f32` |
| str | `key` | `rack1/scroll1.speed` |
| str | `label` | `Scroll 1 · Speed` |
| str | `group` | `Scroll 1` |
| str | `unit` | `Hz`, `%`, empty |
| 1 | `options` | Enum only: number of option labels that follow, each a string; 0 otherwise |

Pages are filled up to the payload limit (1168 bytes, or 1152 with a bus key; see Envelope). An entry without options is at most 241 bytes (16 fixed, then `key` 1 + 47, `label` 1 + 47, `group` 1 + 63, `unit` 1 + 63 and the `options` byte), so every entry fits a page on its own; an enum with too many options to fit is a publisher bug and is sent without its option labels. A receiver keeps a generation only once it has every page; a page from a newer generation discards the half-collected one.

### PARAM_VALUES `0x0302`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `generation` | Must match the description the receiver holds; if not, it sends `QUERY` for `PARAM_DESCRIBE` and ignores the values until then |
| 4 | 2 | `count` | |
| 6 | 6 × `count` | pairs | `index` `u16`, `value` `f32` |

A publisher sends only the parameters someone subscribes to, at the highest rate asked for, and only those that changed since its last send, plus all of them once a second. Up to 193 values fit one message (6 + 6 × 193 = 1164 ≤ 1168), or 191 with a bus key (6 + 6 × 191 = 1152); more are split, each message independent.

### PARAM_SET `0x0303`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `target` | Publisher's sender id |
| 8 | 4 | `generation` | |
| 12 | 2 | `index` | `0xFFFF` means look the key up instead |
| 14 | 2 | reserved | |
| 16 | 4 | `value` | `f32`, clamped by the publisher |
| 20 | 4 | `ramp_ms` | Glide time; 0 jumps |
| 24 | str | `key` | Always sent, so a stale `generation` still lands; empty only if `index` is set and the sender is sure |

Continuous values are **newest wins**: the publisher keeps the last `seq` per (sender, key) and drops older ones, and sends no `ACK`. Sets of `bool`, `enum` and `trigger` set `ACK_REQ` and are retried like cues, because a lost toggle is a wrong state, not a late one. A publisher may refuse sets (status 3) when the user has turned off remote control.

### PARAM_SUBSCRIBE `0x0304`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `target` | Publisher |
| 8 | 4 | `generation` | |
| 12 | 2 | `rate_hz` | Wanted rate, 0 for "on change only" |
| 14 | 2 | `count` | 0 means every parameter |
| 16 | 2 × `count` | `indices` | |

A subscription is a lease: it lapses 5 s after the last `PARAM_SUBSCRIBE`, and subscribers renew every 2 s. This is the bus form of the CV demand mask: a publisher with no leases sends no values, and a crashed subscriber costs nothing for long.

## Cues and scenes

### CUE_GO `0x0401` and SCENE_GO `0x0402`

Both use one layout. `CUE_GO` means "run this cue from your cue list" (a lighting cue, a VRS preset step); `SCENE_GO` means "change to this scene". Keys are looked up in the receiver's own list: the sender never says what a scene contains.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `target` | Receiver's sender id, or 0 for every peer that has the key |
| 8 | 8 | `at_beat` | `f64`. The beat to fire on, on the clock's `timeline`. NaN for "not beat-timed" |
| 16 | 8 | `at_ns` | `u64`, sender's clock. Fire time if not beat-timed; 0 for now |
| 24 | 4 | `timeline` | The `timeline` `at_beat` refers to |
| 28 | 4 | `fade_ms` | Crossfade time; 0 cuts |
| 32 | 1 | `quantise` | How the sender chose `at_beat`, for display: 0 now, 1 at a time, 2 next beat, 3 next bar, 4 next `quantise_n` bars |
| 33 | 1 | `quantise_n` | |
| 34 | 1 | `curve` | Fade curve: 0 linear, 1 ease in-out, 2 equal power |
| 35 | 1 | `action` | 0 go, 1 release (fade back out), 2 stop |
| 36 | str | `key` | Cue or scene key: `drop`, `q12.5` |
| … | str | `target_app` | Optional filter when `target` is 0: `vrs` |

**The sender resolves quantising.** "Next bar" is turned into an absolute beat before sending, so every receiver fires on the same beat however late the message reaches it, and a resend can't slip by a bar. A receiver whose clock has a different `timeline` fires at once and says so in its `ACK` detail.

A fade **starts** at the fire time and lasts `fade_ms`. Receivers subtract their own output latency, as for the clock, so a crossfade on a projector and a fixture begin together.

### Acknowledgement and retries

Cues always set `ACK_REQ`.

- The receiver answers `accepted` as soon as it has scheduled the go, and may send a second `ACK` with `done` when the fade ends.
- The sender resends with the same `seq` and the `RESEND` flag at 20, 40, 80, 160 and 320 ms after the first send, until it has an `ACK` from every target. With `target` 0 it waits for every peer whose `CAPABILITIES` include role "cue receiver" and, for `target_app`, that app.
- After the last resend, the sender shows the cue as unconfirmed for that peer. It doesn't keep trying: a cue that lands seconds late is worse than none.
- Receivers remember the last 64 `(sender, seq)` pairs, so resends are never run twice.
- The retry window is 320 ms. A sender whose go is quantised further ahead than that may keep resending every 320 ms until `at_beat`.

## Feeds

Feeds are analysis results one app shares with others. All are state, newest wins, except onsets.

### COLOURS `0x0501`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `frame_ns` | `u64`, sender's clock: when the frame these colours came from is shown on the sender's output |
| 8 | 1 | `layout` | 0 palette (dominant colours, with weights), 1 strip (`w` zones left to right), 2 grid (`w` × `h` zones, row by row) |
| 9 | 1 | `w` | |
| 10 | 1 | `h` | 1 for palette and strip |
| 11 | 1 | `format` | 0 sRGB 8-bit, entry 4 bytes `r g b weight`; 1 linear Rec. 709 16-bit, entry 8 bytes `r g b weight` as `u16` |
| 12 | str | `feed` | Which output: `main`, `stream:VRS 2`. At most **31 bytes** here (not the usual 63) |
| … | entries | | `w × h` entries |

`w × h` may be at most **256 entries in 8-bit** or **128 in 16-bit**. These caps hold in the worst case, with a 31-byte `feed` and a bus key: 12 fixed + 1 + 31 + 256 × 4 (or 128 × 8) = 1068 bytes, under the 1152 limit. So a 16 × 9 grid (144) or 16 × 16 fits in 8-bit; in 16-bit use up to 16 × 8 or 12 × 9. Receivers drop a `COLOURS` over these caps as malformed, so no sender has to work out the exact remaining bytes. `weight` is the share of the frame (palette) or the zone's brightness confidence; receivers that don't need it ignore it.

### LEVELS `0x0502`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `block_ns` | When the audio block was heard, sender's clock |
| 8 | 1 | `count` | Number of bands |
| 9 | 1 | `flags` | Bit 0 values are dB (−inf..0) instead of linear 0..1 |
| 10 | 4 | `rms` | `f32` |
| 14 | 4 | `peak` | `f32` |
| 18 | 4 × `count` | `bands` | `f32`, low to high |
| … | str | `feed` | `audioin1`, `master` |

### ONSET `0x0503`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `onset_ns` | `u64`, when the hit happened, sender's clock, input latency already removed |
| 8 | 8 | `beat` | `f64`, the bus beat at that moment; NaN if no clock |
| 16 | 4 | `strength` | `f32`, 0..1 |
| 20 | 1 | `kind` | 0 generic, 1 kick, 2 snare, 3 hat, 4 vocal |
| 21 | 1 | reserved | |
| 22 | str | `feed` | |

Onsets are too time-critical to wait for a retry, so each is sent twice, 2 ms apart, with the same `seq`; the second copy sets `RESEND`. Receivers handle whichever copy arrives first and drop the other by `(sender, seq)`, whether or not `RESEND` is set. Because `onset_ns` is in the message, a receiver can place the hit exactly even when the packet is late, and drop it if it is older than its own output latency allows.

### DECK `0x0504`

One record per player, sent by a DJ bridge.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 1 | `player` | 1–6 for CDJs, deck number for software |
| 1 | 1 | `flags` | Bit 0 playing, 1 on air, 2 tempo master, 3 synced, 4 cued, 5 track loaded |
| 2 | 1 | `beat_in_bar` | 1–4 as the deck reports it, 0 unknown |
| 3 | 1 | reserved | |
| 4 | 4 | `track_bpm` | `f32`, the track's own tempo |
| 8 | 4 | `pitch` | `f32`, playback speed ratio, 1.0 is normal |
| 12 | 8 | `beat` | `f64`, beats into the track at `anchor_ns` |
| 20 | 8 | `anchor_ns` | `u64` |
| 28 | 4 | `position_ms` | |
| 32 | 4 | `length_ms` | |
| 36 | str | `track_id` | Source's id for the track, for matching |
| … | str | `title` | |
| … | str | `artist` | |
| … | str | `musical_key` | `8A`, `F# minor` |

The tempo master's deck is also what the bridge publishes as `CLOCK`; `DECK` adds the per-player detail for apps that show it or follow a deck that isn't master.

## Named state

### STATE `0x0601`

A small JSON document under a topic, for what is not a float, a cue or a colour: health reports, night logs, port maps. Each sender **retains** the latest value of each of its topics (up to 32) and receivers keep the latest value per `(sender, topic)`. A new `rev` replaces the old value.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | str | `topic` | 1–63 chars of `A–Z a–z 0–9 . _ -`, dot-separated (`studio.health`), no empty segment |
| … | 4 | `rev` | `u32`, rises with every publish by this sender; wrap-aware compare |
| … | 8 | `pub_ns` | `u64`, publish time on the sender's clock |
| … | 4 | `total` | `u32`, JSON length in bytes over all pages, 1–65536 |
| … | 1 | `page` | 0-based |
| … | 1 | `pages` | |
| … | 2 | `chunk_len` | |
| … | n | `chunk` | |

**Paging.** The payload is cut into pages of exactly 1000 bytes (the last one is the rest), so a message is always under the 1200-byte limit. Anything over 1000 bytes is paged; 8 KB is 9 pages, the cap is 64 KB (66 pages). A receiver never trusts the page count: `pages` must equal `ceil(total / 1000)`, `page < pages`, `chunk_len` must equal the size that page must have and be what is left of the message, and all pages of one `rev` must repeat the same `total` and `pages`. Anything else is dropped whole. A new `rev` discards a half-built older one; a `rev` that is not newer than the stored value is ignored (duplicate or late). This paging (`rev`, `total`, `page`, `pages`, fixed chunk) is the one `PORTS` and `MAP` should reuse.

**Validation.** The assembled payload must be strict UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF) and contain no NUL byte, else it is dropped. It is not parsed as JSON by the library; the application does that and treats a parse error as no value. A receiver keeps at most 16 topics per sender and 128 in all (the least recently updated goes first), and forgets a sender's values when it leaves.

**Retain and re-send.** A sender sends all pages when it publishes. It sends every retained topic, unicast, 250 ms after it first hears a peer (so a peer that joins, or comes back after being dropped, has everything well inside 1 s), to anyone who sends `QUERY` for `STATE`, and to everyone every 3 s, which also repairs a lost page. Receivers deduplicate by `rev`.

**Delivery in the reference library.** `sbus_state_subscribe(prefix)` selects topics by prefix (`""` is all); matching values already cached are delivered at once. `sbus_poll` then returns an event with the sender, topic, JSON, revision and publish time; `sbus_state_get` reads the cached latest value without subscribing. In JSON debug form the event is `{"type":"state","sender":"…","topic":"…","json":"…","ts":…,"rev":…}`, where `json` is the payload as a string.

### Deck model and suite clock

Every DJ bridge (Pro DJ Link, StageLinQ, OS2L, MIDI clock, Link, audio detection) publishes the same `DECK` record, so apps never care which brand a deck is. `include/siberia_deck.h` (`src/siberia_deck.c`) is the reference logic; a bridge feeds it decks and clock sources with timestamps from one monotonic clock and publishes what `sbd_tick` returns as `CLOCK`. A deck's beat at time `t` is `beat + (t - anchor_ns) × track_bpm × pitch / 60`. Cue (`cue_ms`) and phrase (`phrase_beats` left) are optional, 0 when unknown.

**Which source drives the clock**, in order; the first that is *usable* (heard within 500 ms and playing) wins:

1. A **manual pick** (`pin`: a source kind, or a specific deck).
2. The deck flagged **tempo master**.
3. A deck that is **on air** and playing (lowest player number; the current deck stays among equals).
4. **Ableton Link**, 5. **MIDI clock**, 6. **audio detection**, 7. the internal clock.

With nothing usable the clock free-runs at its last tempo. The current choice is re-evaluated every tick, so a deck dropping out falls to the next rule without anyone intervening.

**Smooth hand-over.** The output clock is never set to a new source's phase or tempo; it is steered toward it:

- *Tempo* glides toward the new source at no more than 8 BPM per second.
- *Phase* error is taken modulo one beat, so beat grids that are merely offset converge instead of jumping. It is removed by nudging the tempo by at most 2% of a beat per beat (a gain of 4/s below that limit).
- *Bar position* is adopted only when the new source knows its downbeat (`has_downbeat`): the whole-beat difference is added once and `timeline` is raised, as for any jump. Sources without downbeat information (MIDI clock, Link, audio detection) keep the current bar position and never raise `timeline`.
- While converging, the output reports `handing_over`; the first source ever heard is adopted outright with a `timeline` raise.

Because every tick re-anchors from the previous output, the beat is continuous by construction and the tempo change per tick is bounded; switching the master mid-song costs a short, bounded slew, never a step. `test/test_deck.c` checks this with simulated sources (deck to Link on drop-out, pinned deck 1 to deck 2 with different tempo, pitch and phase).

## Mappings

A mapping connects a source (a parameter, CV, feed or cue of one app) to a destination (a parameter or CV of another) with a gain, a centre and a range. Mappings live in the mixing console (Studio); every other app only displays them, and asks the console to change them. Both ends are named by identity (kind, project, tag, key), never by sender id, so a mapping survives restarts of either end.

**One owner.** Exactly one peer on a bus has role bit 8 (mapping owner) in `CAPABILITIES`; viewers set bit 9. A peer that wants to own mappings and hears another owner's `CAPABILITIES` stays a viewer and shows "mapping owned by <name>". Two owners that start together settle it by the lower sender id keeping the role.

### MAP_DESCRIBE `0x0601`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | `generation` | Increases on every change to the table (wrapping compare) |
| 4 | 1 | `page` | 0-based |
| 5 | 1 | `pages` | Total pages for this generation; an empty table is one page with `count` 0 |
| 6 | 2 | `count` | Entries on this page |
| 8 | ... | entries | `count` entries, below, in ascending `id` |

Entry:

| Size | Field | Notes |
|---|---|---|
| 4 | `id` | Stable while the owner runs |
| 1 | `state` | 0 live, 1 away (an end is not on the bus), 2 hidden (owner's choice), 3 removed (shown until the next compaction) |
| 1 | `enabled` | Bit 0 |
| 1 | `when_lost` | 0 hold, 1 centre, 2 zero |
| 1 | reserved | |
| 4 | `gain` | `f32` |
| 4 | `centre` | `f32` |
| 4 | `range` | `f32` |
| 4 | `smooth_ms` | `u32` |
| ... | `src`, `dst` | Identities, below |

Identity: `kind` `u8` (0 parameter, 1 CV, 2 feed or stream, 3 cue, 4 channel, see "Matrix rows"), then strings `project` (at most 63), `tag` (at most 63) and `key` (stream name for feeds, at most 47).

An entry is at most 378 bytes (24 + 2 x (1 + 64 + 64 + 48)), so every entry fits a page. Pages are filled greedily up to the payload limit (1168 bytes, or 1152 with a bus key). A viewer keeps a generation only once it has every page; a page from a newer generation discards a half-collected one, and a page from an older one is ignored. The owner sends all pages when the table changes, on `QUERY`, and once a second while it runs (a page a second is enough to repair loss), spaced so they do not burst. At most 255 pages and 512 mappings.

### MAP_SET `0x0602`

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `target` | Owner's sender id |
| 8 | 4 | `generation` | The generation the sender saw; 0 if unknown |
| 12 | 4 | `id` | Mapping id; 0 for add |
| 16 | 1 | `op` | 0 add, 1 change, 2 remove, 3 enable (uses only `enabled`) |
| 17 | 1 | `enabled` | |
| 18 | 1 | `when_lost` | |
| 19 | 1 | reserved | |
| 20 | 12 | `gain`, `centre`, `range` | `f32` each |
| 32 | 4 | `smooth_ms` | |
| 36 | ... | `src`, `dst` | Identities, always sent, so a stale `id` or `generation` still lands by identity |

Always `ACK_REQ`, retried like cues. The owner answers with `ACK`: 1 done (the next `MAP_DESCRIBE` carries the change, with a new generation), 2 unknown mapping (change, remove or enable of something that is not there), 3 refused (the user turned off remote edits in the console, or the table is full), 5 malformed. A resend of an applied set gets the same status and changes nothing. A viewer sends `MAP_SET` unicast to the owner, which acks within 20 ms on the same Mac and sends the new `MAP_DESCRIBE` at once.

### Matrix rows

Studio's routing matrix (N inputs to M outputs) rides the same table: a **matrix row** is a mapping whose `src` and `dst` both have kind 4 (`channel`). `project` and `tag` name the matrix (the same project and tag Studio uses for its state), `key` names the channel (an input as `src`, an output as `dst`, 1 to 47 bytes), and `gain` is the crosspoint level, 0 to 16 (1 is unity, 0 is off, which the owner may also publish as a removed row). `centre`, `range`, `smooth_ms` (the crossfade time) and `when_lost` keep their meaning. Viewers draw a dot for every live, enabled row; they edit one with `MAP_SET` like any other. The 512-row limit and paging are shared with plain mappings. An app that does not know kind 4 keeps the row and shows it as an unknown kind.

### Validation

The owner validates every `MAP_SET` before it changes anything, and answers 5 (malformed) for: a `src` or `dst` kind above 4; a string that is not UTF-8 (overlong forms, surrogates and code points above U+10FFFF included); a string over its limit or a message that ends early; a `gain`, `centre` or `range` that is NaN or infinite; a matrix row with only one channel end, an empty channel `key`, or a `gain` outside 0 to 16; an `op` above 3. A refused or malformed set changes nothing and does not bump the generation. Only add and change are checked for content: a remove or enable names a row and carries no new data.

### Owner side in the bindings

The owner's own edits use the same text form as `MAP_SET` and return the status the ACK would carry: `mapApply(bus, text)` in Node (`{status, id}`), `Bus.map_apply(text)` in Python (`(status, id)`), `sbus_map_apply_text` in C. Status -1 means this app is not the owner. A `MAP_SET` from a peer is applied and acked by the library itself (no code needed in the console); the owner's `poll` also yields a `MAP_SET` event with `op`, `id` and `status` so the console can react, and the peer reads the `ACK` event (`acked_seq`, `status`). In text, `channel` is a kind: `op=add gain=0.5 src=channel|studio|main|in1 dst=channel|studio|main|out2`.

### Owner restart

When the owner's `BYE` or 3.5 s of silence is seen, viewers mark every entry "owner away" and keep showing the table. When the owner's `HELLO` arrives it sends `MAP_DESCRIBE` for its new generation within 1 s, and viewers replace the table. A restarted owner starts at a generation above any it published before (it persists the last one, or uses the wall clock in seconds), so viewers never mistake the new table for an old one.

## Transports

### Shared memory, on one Mac

Peers on one Mac talk through shared memory and Mach, reusing Siberia's setup so discovery, connection and crash handling are the same code as streams and CV banks.

**Discovery.** Each peer writes a registry file, created with `link()` so two peers can't claim one name, in `siberia-bus/` in the user's temporary folder: `<pid> <service>`, then `sender`, `ready`, `project` and `tag`, one per line, rewritten with `rename()`. Peers list the folder once a second.

**Connection.** A peer connects to every other peer it finds, as a CV reader does: it sends its version and a token port, and gets the other's segment as a Mach memory entry. Both sides watch for death with dead-name notifications.

**Segment.** Each peer owns one 256 KB segment that only it writes, except each reader's own cache-line fields.

| Part | Size | Contents |
|---|---|---|
| Header | 128 B | `magic` `SBUSSHM1`, `version`, `closed`, `sender`, `host_id`, pid, name |
| State slots | 32 × 2 KB | One per state message the peer publishes (its `CLOCK`, `CAPABILITIES`, each page of `PORTS`, each `COLOURS` feed, …). Each slot: a `u32` generation, made odd during a write and even after, as a CV catalogue; then `length` and the encoded message |
| Event rings | 8 × 16 KB | One single-producer, single-consumer ring per connected reader, holding whole encoded messages for that reader: cues, sets, acks, onsets |
| Readers | 8 × 128 B | One per reader, own cache line: sender id, ring read position, which state slots it wants |

- **State** is read like a CV: a reader checks a slot's generation once per frame and copies the message when it changed, rechecking the generation. Newest wins by construction.
- **Events** go into the receiver's ring in the sender's segment. A full ring drops the message and counts it; for acknowledged kinds the sender's retries cover it, exactly as on UDP. A peer that wants to wake on an event rather than poll can ask for a Mach message per ring write.
- Up to 9 peers per Mac (each segment has 8 reader places). That covers the suite; see the open questions.

The bytes in slots and rings are the same messages as on UDP, so a bridge forwards them unchanged.

**Reference library, first version (SIB-29).** `src/siberia_bus_shm.h` implements a simpler form of the above that needs no Mach: per user and port a folder `sbus-<port>` (mode 0700, in `SBUS_SHM_DIR`, else the user's temporary folder) holds a `registry` file (64 slots: sender, pid, host id; slots of dead pids are reclaimed), one `<sender>.seg` file per peer and one `<sender low 32 bits>.k` unix datagram socket. Files are mapped `MAP_SHARED`. A segment (`SBUSSHM1`-style `magic`, `version 1`, `sender`) is one multi-producer single-consumer ring of 256 slots of 1200 B that only its owner reads; every other peer on the same host id writes whole encoded messages into it, and sends one byte to the owner's socket only while the owner sleeps in `poll()`, so delivery takes tens of microseconds without polling. State slots are not used: `CLOCK` and parameter values go through the ring like events, latest-wins by `seq` as on UDP. A peer is linked once its registry slot is seen (scan every 50 ms) and its pid answers `kill(pid, 0)`; a dead pid or a removed slot is a `BYE`. Once a sender has been heard through its ring, its UDP copies are dropped. UDP is still sent for discovery (`HELLO`, `PRESENCE`, `CAPABILITIES`, `BYE`, `QUERY`) and for as long as any known peer has no link, so another Mac or a peer that cannot use shared memory still works. Shared memory is off (UDP only) when `sbus_config.no_shm` or `SBUS_NO_SHM` is set, or when the folder, a socket or the registry cannot be set up (`SBUS_SHM_DEBUG=1` prints why). Not done yet: state slots, the Mach connection and death notices, the 9-peer limit (the library allows 32).

### UDP multicast, on the LAN

- Group `239.255.83.66` (`S`, `B`), port `47800`, IPv4, TTL 1, multicast loopback on. `239.255.0.0/16` is the organisation-local range, and TTL 1 keeps packets on the local network segment.
- Each peer also binds a unicast UDP port (any free one, sent in `HELLO`) for `ACK`, `TIME_PONG` and replies.
- Peers on the same Mac hear each other's multicast too. A peer drops UDP messages from a sender it is connected to through shared memory, so nothing is handled twice.
- Peers may limit multicast to chosen network interfaces; by default they use every interface with a private address.

### Ordering and loss

| Kind | Messages | Order | Loss |
|---|---|---|---|
| Latest wins | `CLOCK`, `PRESENCE`, `CAPABILITIES`, `PARAM_VALUES`, `COLOURS`, `LEVELS`, `DECK` | Receiver keeps the newest `seq` per (sender, type, feed or key) and drops anything older | Ignored: the next one replaces it. `CLOCK` is re-anchored, so a gap costs nothing |
| Paged state | `PORTS`, `PARAM_DESCRIBE` | By `generation` and `page` | Missing pages after 500 ms: `QUERY` |
| Retained state | `STATE` | By `rev` per (sender, topic) | Re-sent on join, on `QUERY`, and every 3 s |
| Lease | `PARAM_SUBSCRIBE` | Newest wins | Renewed every 2 s, lapses at 5 s, so two losses in a row are fine |
| Newest-wins events | `PARAM_SET` (continuous) | Newest `seq` per (sender, key) wins | Ignored: the user's next move resends |
| Acknowledged events | `CUE_GO`, `SCENE_GO`, `PARAM_SET` (discrete) | Applied in arrival order; timing comes from `at_beat`/`at_ns`, not order | Resent until `ACK`, deduplicated by `(sender, seq)` |
| Redundant events | `ONSET` | Arrival order; placed by `onset_ns` | Sent twice; no retry |
| Session | `HELLO`, `BYE`, `TIME_*`, `ACK`, `QUERY` | None needed | `HELLO` and `BYE` sent 3 times; time samples just missing; `ACK` loss causes a resend, which is acked again |

Shared memory doesn't lose or reorder within a ring, but the rules are the same so peers don't need to know the transport.

## Security

The bus is for a show network the owner controls, not the internet.

- **LAN only by default.** TTL 1 and the organisation-local multicast range. Peers drop any packet whose source address isn't private (`10/8`, `172.16/12`, `192.168/16`, `169.254/16`) or loopback, and never send to anything else. Nothing in the protocol routes, relays or tunnels.
- **Optional shared key. Not in draft 1: the reference library drops every message with `AUTH` and has no key setting; the rest of this item and the replay item describe the intended design.** When the user sets a bus key (the same passphrase in every app), each peer derives a 32-byte key with HKDF-SHA256 (salt `siberia-bus-1`), sets `AUTH` on every message, and appends the first 16 bytes of HMAC-SHA256 over the header and payload. With a key set, a peer drops every message without a valid tag. The 1200-byte limit includes the tag (see Envelope). The key protects against stray or hostile senders; it doesn't hide content, which is not a goal. Shared memory needs no key: only the same user's processes can connect.
- **Replay, with a key.** A valid tag only proves the message was once made by a keyholder, not that it is new. Sender ids are random per launch, so a message captured in an earlier session comes from a sender id nobody has seen yet, and a window per sender can't catch it. So with a key, every UDP peer is **unverified** until it has answered a challenge:
  1. On first hearing a sender (any message), the receiver sends it a `TIME_PING`. Its `t1` is the receiver's own current time, so it is fresh and unknown in advance.
  2. The sender is **verified** when a `TIME_PONG` from that sender id arrives with a valid tag, the same `t1` as a ping still outstanding, and an `rtt` under 1 s. A recording can't produce this: the tag covers `t1`, and the old sender isn't there to answer. This is also the first time-sync sample. Peers with the same `host_id` do this once too, although their offset is zero.
  3. From an unverified sender, a receiver handles only `HELLO`, `PRESENCE`, `BYE`, `TIME_PING` and `TIME_PONG`, and shows the peer as "connecting" at most. Everything else is dropped: no cue, set, subscription, feed or `CLOCK` (so a replayed `CLOCK` can't win an election). A peer still unverified after 5 s is forgotten until it is heard again.
  4. From a verified sender, a message is dropped if its `time_ns`, converted with the measured offset, is more than 2 s away from the receiver's now, or if its `seq` is older than the newest seen from that sender by more than 64. Events are also deduplicated by `(sender, seq)` as above. So a message replayed within the same session is either a duplicate, too old by `seq`, or too old by time.

  Without a key there is no freshness check: anyone on the LAN can send anything anyway. Shared memory needs neither, as above.
- **No remote code paths.** No message carries code, scripts, expressions, file paths, URLs or shell commands, and no receiver may interpret a string as one. Keys are looked up in the receiver's own tables; an unknown key gets `ACK` status 2 and nothing else. Receivers check every length against the message and the limits above before reading, and drop malformed messages (`ACK` status 5 if one was asked for). Each app lets the user turn off remote cues and remote parameter sets.

## Versioning and compatibility

- **Major** (`major` byte) changes only when old readers would misread new messages. A peer reads only messages with its own major. It still shows peers with another major as "incompatible version", so the user knows why they don't connect. To make that possible, a few things are **frozen across all majors**: the envelope's first 12 bytes (`magic`, `major`, `minor`, `type`, `flags`, `length`) and `sender` at 12, the `HELLO` and `PRESENCE` type codes `0x0101` and `0x0103`, and the start of their payload up to and including `name` (`host_id`, `pid`, `unicast_port`, `state`, reserved, `app`, `name`). So a peer can show "VRS 2 (vrs), bus 2.x: incompatible version" from any future `HELLO`. Nothing else of another major is read, and with a key its tag is not checked, so it is display only and changes nothing.
- **Minor** changes are additive and need no coordination:
  - new message types (receivers ignore types they don't know; `CAPABILITIES` lists what each peer handles, so a sender can tell who can't);
  - new fields appended at the end of a payload (receivers ignore bytes past what they know, and take documented defaults for fields missing from a shorter payload);
  - new flag bits, enum values and roles (unknown bits ignored; unknown enum values treated as "other" or "generic").
- Existing fields are never moved, resized or given a new meaning within a major. Removing a field means leaving it in place, always zero.
- Shared memory segments carry their own `version`, as Siberia's control blocks and CV banks do. A peer that doesn't know a segment version doesn't connect, and falls back to UDP for that peer.
- The library's tests hold one encoded example of every message type from each released minor, and every later version must decode them.

## Examples

### A CLOCK message

The Pro DJ Link bridge, sender `1122334455667788`, says: master, playing, 128 BPM, beat 64.5 (bar 16, beat 1, halfway to beat 2) at 1000 s, timeline 3, not pinned, from `CDJ-2`. 74 bytes:

```
53 42 55 53  01 00  01 02  00 00  2a 00          SBUS, v1.0, CLOCK, no flags, 42-byte payload
88 77 66 55 44 33 22 11                          sender
d2 04 00 00                                      seq 1234
00 10 a5 d4 e8 00 00 00                          time_ns 1 000 000 000 000
00 00 00 00 00 00 60 40                          tempo 128.0
00 00 00 00 00 20 50 40                          beat 64.5
00 10 a5 d4 e8 00 00 00                          anchor_ns
03 00 00 00                                      timeline 3
04  03  02  03                                   4 beats per bar, playing+master, Pro DJ Link, rank 3
00 00 00 00                                      pin_seq 0
05 43 44 4a 2d 32                                "CDJ-2"
```

Its JSON form is the one shown under JSON debug form.

### A SCENE_GO and its ACK

This is use case 3 below, on the same clock as the CLOCK example (all three peers on one Mac, so they share one clock). At 128 BPM a beat is 0.46875 s. Lights sends at beat 66.9, which is 1000 + 2.4 × 0.46875 = 1001.125 s; beat 68.0 falls at 1000 + 3.5 × 0.46875 = 1001.640625 s. The first send is lost, the resend at 1001.145 s arrives, and VRS acks it 1 ms later, at 1001.146 s, so the fire is 0.49 s away. The `ACK` names the original `seq`, as a resend keeps it.

```json
{"v":"1.0","type":"SCENE_GO","flags":["ACK_REQ"],"from":"a1b2c3d4e5f60718","seq":88,"t":1001125000000,
 "target":"0f0e0d0c0b0a0908","at_beat":68.0,"at_ns":0,"timeline":3,"fade_ms":2000,
 "quantise":"next_bar","quantise_n":1,"curve":"ease","action":"go","key":"drop","target_app":""}
{"v":"1.0","type":"ACK","flags":["UNICAST"],"from":"0f0e0d0c0b0a0908","seq":5120,"t":1001146000000,
 "acked_seq":88,"acked_type":"SCENE_GO","status":"accepted","detail":"fires in 0.49 s"}
```

## Use cases

### 1. VRS drives Lights' colours from video

1. VRS 2 and Lights start, exchange `HELLO`, `CAPABILITIES` and `PORTS`: VRS has role "feed publisher", Lights "feed subscriber". On one Mac they connect through shared memory; on two Macs they use multicast. Studio's map draws VRS's `out` stream `main` and Lights' `in` entry for it as one line, and Lights' `sACN 1` universe as an edge.
2. VRS samples its output each frame into a 16 × 1 strip (left to right across the screen) and writes `COLOURS` with `layout` strip, `feed` `main`, and `frame_ns` = the display time of that frame (from the display link, plus VRS's output latency).
3. Lights maps zone 1 to the left truss and so on. For each DMX frame it uses the newest `COLOURS` whose `frame_ns`, converted to local time, is not later than `now + Lights' output latency`, so the fixtures change colour as the matching picture appears, not before.
4. A lost or late message just means Lights keeps the previous colours for one frame. Nothing queues.

Covered by: `COLOURS` layout and `frame_ns`, latest-wins ordering, time conversion, latency compensation.

### 2. A CDJ's beat drives VRS and Lights strobes in phase

1. The Pro DJ Link bridge hears the CDJs, follows the tempo master deck and publishes `CLOCK` at rank 3, `source` Pro DJ Link, with `anchor_ns` moved back by its measured input delay. VRS and Lights are rank 1; the bridge wins the election by rank. If VRS had been master on its internal clock, it hands over at its next bar line and everyone takes the bridge's new `timeline` as a jump.
2. On another Mac, Lights pings the bridge and holds an offset good to well under a millisecond on a quiet wired LAN.
3. VRS's output latency is 33 ms (two 60 Hz frames through the display chain); Lights' is 30 ms (one 44 Hz DMX frame, about 23 ms, plus about 7 ms for the fixture to respond). Each renders `beat_local(now + its latency)`. A strobe on every beat fires in VRS 33 ms before the beat and in Lights 30 ms before it, so both flash on the beat.
4. The DJ nudges the pitch: the next anchors carry a new tempo, followers slew by under 2% of a beat per beat, and the strobes stay together without a visible jump. The DJ loads a new track on the master deck: the bridge raises `timeline`, both apps jump on it.
5. If a few `CLOCK` packets are lost, both keep extrapolating from the last anchor; there's no accumulated drift to catch up, because the next anchor is absolute.

Covered by: `CLOCK`, election ranks and handover, time sync, follower jump and slew, latency compensation, latest-wins loss handling.

### 3. A cue on Lights fires a scene change in VRS

1. The operator presses cue `Drop` on Lights, set to send scene `drop` to the VRS window with project `Night set`, quantised to the next bar, fade 2 s. Lights looks up that project's current sender id from `HELLO`.
2. At beat 66.9 Lights resolves "next bar" to `at_beat` 68.0 on timeline 3 and sends `SCENE_GO` with `ACK_REQ` (example above).
3. The first packet is lost. Lights resends at 20 ms; VRS receives it, finds scene `drop`, schedules a 2 s ease crossfade to start at beat 68.0 minus its 33 ms output latency, and sends `ACK` `accepted`. Lights stops resending and shows the cue as confirmed. When the fade ends VRS sends `done`.
4. Had VRS had no scene `drop`, it would answer status 2 and Lights would show "VRS 2: unknown scene drop". Had remote cues been off in VRS, status 3. Had every resend been lost, Lights would show the cue as unconfirmed after the last resend.
5. Because the firing beat is absolute, the resend fires on exactly the same beat as the first packet would have.

Covered by: `SCENE_GO` layout, sender-side quantising, `ACK`, retries and deduplication, key lookup with no remote code, latency compensation for fades.

## Open questions

- Is 9 peers per Mac enough? More reader places mean a bigger segment; a local hub process would remove the limit but adds a hop.
- Should the bus share Siberia's next discovery for sandboxed apps (see protocol.md), or use Bonjour on the LAN instead of `HELLO` alone?
- Pro DJ Link details, Ableton Link and MIDI clock bridges each need their own short note on how they set `anchor_ns` and `input_latency_us`.
- Is the 0.25-beat jump threshold right for slow tempos, or should it be in milliseconds?
- Do Lights fixtures need a separate "white" or intensity channel in `COLOURS`, or is that Lights' own job?
- Should `PARAM_VALUES` for CV-backed values be sent by each app, or only by one CV-to-bus bridge per Mac?
