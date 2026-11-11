# OSC and MIDI bridges (draft 1)

`bus-bridge` lets outside tools and gear join the Siberia Bus ([bus-spec.md](bus-spec.md)). It is a bus peer (app `bridge.io`, or `--app bridge.osc` / `bridge.midi` when it only does one) that turns OSC and MIDI into bus parameter sets and cues, and sends bus parameters out as OSC and MIDI. No app speaks OSC or MIDI itself.

The logic is `include/siberia_bridge.h` (`src/siberia_bridge.c`): raw OSC packets and raw MIDI messages in, bus messages out, and the reverse. The tool `tools/bus_bridge.c` only adds the UDP socket and the CoreMIDI endpoints.

```
make build/bus-bridge
build/bus-bridge --map bridge.map --osc-listen 9000 --osc-send 127.0.0.1:9001 --midi
```

| Option | |
|---|---|
| `--map file` | Mapping file (below). Missing file is fine when `--save` will create it |
| `--osc-listen [host:]port` / `--osc-send host:port` | OSC over UDP in / out. With a host (an interface address, e.g. the `--iface` one) the listener binds only that address; with none it binds all interfaces |
| `--midi` | CoreMIDI virtual source and destination named "Siberia Bridge" |
| `--learn "param app key [lo hi]"` | Arm learn at start (also on stdin: `learn param vrs layer1.opacity`) |
| `--save` | Append learned rules to the mapping file |
| `--name`, `--app`, `--iface`, `--bus-port`, `--secs` | Bus peer name and app id, multicast interface, test port, run time |

**LAN only.** The OSC listener (here and `cv-osc --listen [host:]port`) drops datagrams whose source is not loopback or a private address (10/8, 172.16/12, 192.168/16, 169.254/16), the same rule the bus applies, because an OSC message becomes a trusted `PARAM_SET` / `CUE_GO`. On a public network bind one interface with `host:port`.

## Mapping file

One rule per line; `#` starts a comment. `[ ]` is optional.

```
osc <address>            => param <app> <key> [lo hi]    OSC float/int/double 0..1 becomes lo..hi (default 0..1)
osc <address>            => cue <app> <key>              a message with no argument, true, or non-zero
midi cc <n> [ch <c>]     => param <app> <key> [lo hi]    0..127 becomes lo..hi
midi note <n> [ch <c>]   => cue <app> <key>              note on with velocity > 0
param <app> <key>        => osc <address> [lo hi]        value lo..hi is sent as float 0..1
param <app> <key>        => midi cc <n> [ch <c>] [lo hi] value lo..hi is sent as 0..127
```

`<app>` is the peer's app id (`vrs`) or its instance name; `<key>` is the parameter or cue key, never an index, so mappings survive restarts. Channels are 1..16; without `ch`, input accepts any channel and output uses channel 1. A bad line stops the load with `file:line: reason`. Example:

```
osc /vrs/layer1/opacity => param vrs layer1.opacity
midi cc 1 ch 1 => param vrs layer1.speed -2 2
midi note 36 => cue vrs scene.1
param vrs layer1.opacity => osc /vrs/layer1/opacity/out
param vrs knob => midi cc 20 ch 2
```

## Behaviour

- Parameters are set with `PARAM_SET` to the target peer (ramp 0), cues with `CUE_GO` to the target app, immediately. A target that is not on the bus is counted as `unresolved` and nothing is sent.
- Out: the bridge subscribes to the target's parameters (30 Hz lease) and sends a value when it changes. What the bridge itself just set is not sent back out, so a controller with motorised faders is not echoed.
- OSC bundles are opened; wildcards in incoming addresses are not expanded (exact match).
- **Learn**: arm with a target; the next MIDI CC (for a param) or note on (for a cue), or the next OSC message for either, becomes a rule, printed as `learned: <rule>` and saved with `--save`.
- **Shown in the bus monitor**: the bridge publishes `osc_in`, `osc_out`, `midi_in`, `midi_out`, `rules` and `learning` as parameters, so `bus-monitor` lists it with its counters like any peer.

## Not in draft 1

- MAP state (SIB-18): rules live in the bridge's file for now. When the console publishes mappings as MAP state the bridge should publish its endpoints as PORTS entries (SIB-17) and take rules from MAP/MAP_SET.
- MIDI clock, notes out, pitch bend, NRPN, SysEx; OSC strings and blobs; OSC address patterns.

Test: `make test-bridge` (two bus handles on loopback: OSC and CC change a VRS parameter, parameters come out as OSC and MIDI, cues, learn, bundles, bad rules).
