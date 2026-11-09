# Denon StageLinQ bridge

Status: decoder and deck bridge written; sockets, the service handshake and hardware checks are still to do.

## Licence and terms

StageLinQ is Denon DJ / inMusic's protocol for Engine DJ, Prime and SC players. It is not officially published. Public descriptions come from reverse engineering by the community (several open implementations in Go, C++, Python and TypeScript exist, under licences that differ per project).

- No reference code was copied. `src/siberia_stagelinq.c` is our own, written from the general wire-format descriptions: framing, UTF-16BE strings, the `airD` discovery packet, the `smaa` StateMap messages and the BeatInfo stream.
- Before shipping in a sold app, the owner should check the inMusic terms for the protocol and, if any open implementation is used as a reference later, its licence (GPL and similar licences do not fit a sold app).

## What is implemented

- `slq_decode_discovery` (UDP 51337 announcements), `slq_decode_beatinfo`, `slq_decode_state`, and small JSON readers for the flat StateMap values.
- `slq_bridge`: BeatInfo re-anchors each deck's grid at the receive time (minus an optional input delay), with effective BPM split into track BPM and pitch; StateMap paths `/Engine/DeckN/` set `Play`, `DeckIsMaster`, `Track/SongLoaded`, `ExternalMixerVolume` (on air), `SyncMode`, `Track/CurrentBPM`, `Track/SongName`, `Track/ArtistName`, `Track/TrackNetworkPath` (as `track_id`). Unloading a track clears stale metadata.
- Decks are published through `sbd_deck_update`, so the master deck drives `sbd_tick` like any other source (`test/test_stagelinq.c`).

## Not done

- UDP discovery socket, TCP service handshake (request services, StateMap subscriptions, BeatInfo start) and a tool that publishes to the bus.
- Musical key (the key index table is not confirmed), cue and phrase data.
- The bus spec's `source` field has no Denon code; the bridge uses 255 (other).

## Unverified

All offsets, message ids and state paths come from memory of public descriptions and have not been checked against an Engine DJ player. In particular: that BeatInfo's `beat` is the position at receive time, that its BPM includes pitch, and that `ExternalMixerVolume` is the on-air signal.
