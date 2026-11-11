# Denon StageLinQ bridge

Status: decoder, deck bridge, handshake messages, a live/replay tool written and compiling; nothing run against hardware.

## Licence and terms

StageLinQ is Denon DJ / inMusic's protocol for Engine DJ, Prime and SC players. It is not officially published. Public descriptions come from reverse engineering by the community (several open implementations in Go, C++, Python and TypeScript exist, under licences that differ per project).

- No reference code was copied. `src/siberia_stagelinq.c` is our own, written from the general wire-format descriptions: framing, UTF-16BE strings, the `airD` discovery packet, the `smaa` StateMap messages and the BeatInfo stream.
- Before shipping in a sold app, the owner should check the inMusic terms for the protocol and, if any open implementation is used as a reference later, its licence (GPL and similar licences do not fit a sold app).

## What is implemented

- `slq_decode_discovery` (UDP 51337 announcements), `slq_decode_beatinfo`, `slq_decode_state`, and small JSON readers for the flat StateMap values.
- `slq_bridge`: BeatInfo re-anchors each deck's grid at the receive time (minus an optional input delay), with effective BPM split into track BPM and pitch; StateMap paths `/Engine/DeckN/` set `Play`, `DeckIsMaster`, `Track/SongLoaded`, `ExternalMixerVolume` (on air), `SyncMode`, `Track/CurrentBPM`, `Track/SongName`, `Track/ArtistName`, `Track/TrackNetworkPath` (as `track_id`). Unloading a track clears stale metadata.
- Decks are published through `sbd_deck_update`, so the master deck drives `sbd_tick` like any other source (`test/test_stagelinq.c`).

- Encoders for what we send (`src/siberia_stagelinq_io.c`): our `airD` announcement, the services request, the service announce, StateMap subscriptions, the BeatInfo start; `slq_decode_service` for the player's service list; `slq_bridge_feed_frame` to decode and feed one payload; `slq_json_deck` / `slq_json_clock` for the spec's JSON debug form.
- `tools/stagelinq.c` (`build/stagelinq`): live mode announces on UDP 51337, connects to the service directory of each player heard, opens StateMap (subscribed to the paths above for decks 1-4) and BeatInfo, and prints `DECK` (2 Hz) and `CLOCK` (20 Hz) JSON lines. `build/stagelinq replay FILE` replays a capture (`<ms> S|B <hex>` per line). `test/stagelinq_capture.txt` is one, made by `test/make_stagelinq_capture.py` with `struct`, independent of our encoders, and `test_capture` checks the decks and the clock from it.
- Bus spec `source` code 7 is Denon StageLinQ (`SLQ_SOURCE_CODE`).

## Not done

- Publishing onto the bus itself: the C bus library is SIB-4. The tool's JSON lines are the records a bus publisher takes.
- Reconnecting to a player after its link drops (restart the tool).
- Musical key (the key index table is not confirmed), cue and phrase data.
- `slq_json_*` is a substring search: it can match a key inside a string value. Fine for the known flat payloads.

## Unverified

All offsets, message ids and state paths come from memory of public descriptions and have not been checked against an Engine DJ player. In particular: that BeatInfo's `beat` is the position at receive time, that its BPM includes pitch, and that `ExternalMixerVolume` is the on-air signal.
