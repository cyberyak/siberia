# OS2L and MIDI clock bridges (draft 1)

`bus-dj` lets DJ software and controllers drive the suite clock. It is a bus peer (app `bridge.dj`, clock rank 3) built on the deck model and master-clock rules ([bus-spec.md](bus-spec.md), "Deck model and suite clock"). Logic is `include/siberia_dj.h` (`src/siberia_dj.c`); `tools/bus_dj.c` only adds the sockets and CoreMIDI.

```
make build/bus-dj
build/bus-dj --os2l 9995 --midi-in --midi-out --map dj.map --latency-in-ms 20
```

| Option | |
|---|---|
| `--os2l [host:]port` | OS2L TCP server, announced on Bonjour as `_os2l._tcp` so VirtualDJ finds it. LAN only (loopback, private ranges): connections from other sources are closed, like the OSC listeners in bridge.md. Give `host` (e.g. the `--iface` address) to bind one address instead of all |
| `--midi-in` | CoreMIDI destination "Siberia DJ Clock In": point any app or controller that sends MIDI clock at it |
| `--midi-out` | CoreMIDI source "Siberia DJ Clock Out": the bus clock as MIDI clock |
| `--map file` | Button and command rules (below) |
| `--latency-in-ms n` | How late the source's beats reach us; every beat is moved back by it |
| `--latency-out-ms n` | How early MIDI clock leaves, for gear with output delay (negative = later) |
| `--name`, `--iface`, `--bus-port`, `--secs` | Peer name, multicast interface, test port, run time |

## OS2L

OS2L messages are JSON objects on a TCP stream, back to back. Handled:

- `{"evt":"beat","change":true,"pos":1,"bpm":128.0}` feeds a deck record (id 7, source "DJ software", on air and tempo master, downbeat known) into the deck model. `pos` is the beat in the bar (1..4); the beat counter is snapped to it, so bar position follows the software. The deck stays heard for 2 s so slow tempos are not dropped as stale. The model then steers the suite clock to it without a jump.
- `{"evt":"btn","name":"Sample 1","state":"on"}` runs a `btn` rule (state `on` or `toggle`; `off` does nothing).
- `{"evt":"cmd","id":3,"param":50.0}` runs a `cmd` rule; `param` is 0..100.
- Anything else (`subscribe`, ...) is ignored.

Rules, one per line, `#` comments, names with spaces in double quotes:

```
os2l btn "Sample 1" => cue vrs scene.1
os2l cmd 3          => param vrs layer1.speed -2 2
```

## MIDI clock

In: 24 ticks per beat (`F8`), `FA` start, `FB` continue, `FC` stop, from any app or controller (Traktor, Serato through a controller, ...). Tempo comes from the ticks of the last beat; beat 0 is the start. A source that never sends start/stop is treated as playing while ticks arrive. It has no downbeat, so bar position is never adopted (spec). It ranks below decks and Link and above audio detection.

Out: the bus beat, shifted by `--latency-out-ms`, becomes ticks; `FA` when the clock starts near beat 0, `FB` mid-song, `FC` when it stops. A jump of the clock resyncs the tick count without a burst. Use different MIDI endpoints for in and out, or the bridge follows its own clock.

Both sources publish `CLOCK` (source 6 for OS2L, 3 for MIDI clock). The output tempo glides toward a new source at 8 BPM per second (the deck model's rule), so a change of source never jumps.

## DJ controller mapping

Knobs and buttons on a MIDI controller map to bus parameters and cues, with learn, in the OSC/MIDI bridge ([bridge.md](bridge.md)): run `bus-bridge --midi --map ... --save`, arm `learn param vrs layer1.opacity` and move the knob. `make test-bridge` covers it (a learned CC moves a VRS parameter). `bus-dj` does not duplicate it.

## Not in draft 1

- HID controllers (only MIDI), OS2L `subscribe` replies, Bonjour discovery verified against VirtualDJ itself (the protocol part is tested with its documented messages, not the app).
- Pro-DJ-style latency calibration: offsets are set by hand.

Test: `make test-dj` (two bus handles on loopback: OS2L beats and MIDI clock each drive the clock VRS follows, buttons and commands, MIDI clock out, rule errors).
