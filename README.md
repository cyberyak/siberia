# Siberia

Siberia is a protocol for sharing live video between apps on one Mac, built for 4K with as little compute as possible.

Apps share GPU memory instead of copying frames. A frame costs about the same to share at any resolution, because its pixels never move. The protocol also carries what Syphon-style sharing leaves to each app: timing, colour information, and what the receiver actually needs, so a sender never renders work nobody will use.

**Status:** early. The core library works and is tested on one Mac, VRS, a modular video synthesizer, uses it in its desktop app, and ThinFilm, a liquid film simulator, publishes to it. The protocol is a draft and will change.

## Goals

- **4K first:** 4K at 60 fps should be routine, not a special case.
- **Low compute:** no per-frame messages, polling, allocation or CPU copies.
- **Low lag:** receivers always take the newest frame, and lag can't build up in a queue.
- **Works in web tech:** Electron apps can both send and receive, not just native apps.

Sharing between machines is not part of this first version. The design keeps that door open: over a cable or network, a small process could write incoming frames into a local Siberia stream.

## Results

Measured on an M2 MacBook Air. CPU figures use 100% for one core.

### Core library, native Metal

Real 4K rendering at 60 fps, between two processes.

| Measure | Result |
|---|---|
| CPU | about 2% per process |
| Each Siberia call | under 1 µs |
| System calls from Siberia | 1 in 100,000 frames |
| CPU with no subscribers, skipping rendering | 0.08% |
| Torn frames, stress test across 3 processes | 0 in about 235,000 |

The stress test checks every pixel of every frame, and it finds 7,287 torn frames when the claim recheck is removed, so a pass means something.

Two findings were less flattering:

- **Removing per-frame messages barely changed CPU:** 2.0% against 2.1%, because Metal's own work dominates. The saving is about scheduling and simplicity more than compute.
- **Timing feedback helps but isn't reliable yet:** with an 8 ms budget, lag held at about 8 ms in three of four runs, against 9–21 ms without it. One run dropped to 50 fps, and tighter budgets often missed refreshes. It stays experimental.

### Electron

Tested on Electron 45 with a synthetic shader, sending and receiving through [`bindings/electron`](bindings/electron/README.md). Nearly all of the CPU use in Electron is Electron itself, not sharing.

The figures below come from the first test, on a quiet GPU, before the core library existed.

| Test | Frame rate | CPU | Median lag | Torn / skipped frames |
|---|---|---|---|---|
| Send 4K, 1-minute run | 60 fps | 39% | 13 ms | 0 / 0 of 3,302 |
| Receive 4K into WebGPU | 60 fps | 37% | 7–8 ms | 0 torn in frames checked |
| 4 × 1080p from one canvas | 60 fps each | 38% | 28 ms | 0 / 0 of 1,697 |
| 2 × 4K from one canvas | 60 fps each | 36% | 27 ms | 0 / 4 of 837 |

Running on the core library has only been measured with another app holding the GPU at 100%. No frames tore, and it held 58 fps for 4K and 41 fps for 2 × 4K, dropping frames rather than stalling. Clean numbers are still to come.

For comparison, sending 4K frames over localhost HTTP reached 14 fps at 107% CPU. Full figures are in [experiments/electron-test/RESULTS.md](experiments/electron-test/RESULTS.md).

### VRS

The first real app. VRS reads each frame back from WebGPU and copies it straight into a stream, measured with another app holding the GPU at about 95%.

| Output | Siberia | Localhost HTTP to Syphon |
|---|---|---|
| 1080p | 60 fps at 74% CPU | 57 fps at 128% CPU |
| 4K | 60 fps at 123% CPU, none skipped | Scaled to 1080p |

CPU figures cover the whole app, which uses about 40% just rendering. The copy path isn't the cheapest possible, so there's room to improve.

Sending to VRS costs real work, so copies that only publish can stop drawing themselves. Three VRS copies in Send Only and a fourth loading all three streams reached a steady 60 fps at 720p, with gaps of about 20–40 ms. With the full interface on all of them, the same setup ran at 38 fps. Frames arrive in VRS as GPU textures, with a small CPU sample for its control engine. At 720p that saved almost no CPU, and it hasn't been measured at 4K.

### ThinFilm

ThinFilm publishes a stream named `ThinFilm`. The rate depends on how fast it can simulate, not on Siberia: its own measurements range from 9 fps at a resolution of 3840 to 74 fps at 1600. VRS can show 60 fps while a source sends far fewer, so `pattern watch` is the way to check a stream's real rate.

### Audio

Latency and dropouts of the audio ring, measured with `build/audio-bench` (a publisher paced by the CoreAudio output clock, readers as separate real-time processes). The full table for block sizes 32 to 1024 with 1, 4 and 8 readers is in [`docs/audio.md`](docs/audio.md).

| Check | Result |
|---|---|
| 128 frames (2.67 ms), 4 readers, 60 s | median 0.012 ms, worst 0.034 ms, 0 skipped, 0 late, 0 torn |
| 10 minute soak, 4 readers, a busy loop on every core | 900 008 blocks read, 0 skipped, 0 late, 0 torn, worst 0.042 ms |
| 32 to 1024 frames, 1 to 8 readers | median 0.011 to 0.017 ms, worst 0.031 to 0.070 ms, nothing lost |

`make bench-audio` runs the table (about 4 minutes) and `make soak-audio` the soak. Neither is in `make test`.

## Build and test

```bash
make
```

```bash
make test
```

`make test` runs the tests as real processes, including `kill -9` crashes, then repeats the stress test with the race widened, then confirms the deliberately broken build gets caught. To run the 4K benchmark:

```bash
tools/bench.sh shared
```

`make test` also runs the CV tests, both race builds of them, and the OSC bridge end to end. To try CVs by hand:

```bash
build/cv pub "CV demo"
```

```bash
build/cv watch "CV demo"
```

To try audio by hand (the `audio` tool, see [`docs/audio.md`](docs/audio.md)):

```bash
build/audio pub "Tone" --tone 440
```

```bash
build/audio watch "Tone"
```

```bash
build/audio play "Tone"
```

```bash
build/audio list
```

To test the Electron binding under plain Node:

```bash
make test-binding
```

## Repository

- [`include/siberia.h`](include/siberia.h): the public API.
- [`src/siberia.c`](src/siberia.c): the core library.
- [`include/siberia_cv.h`](include/siberia_cv.h), [`src/siberia_cv.c`](src/siberia_cv.c): CVs, named control values shared between apps. Design and results: [`docs/cv.md`](docs/cv.md).
- [`include/siberia_audio.h`](include/siberia_audio.h), [`src/siberia_audio.c`](src/siberia_audio.c): audio, float32 blocks in a shared ring, read in order by another process. Design: [`docs/audio.md`](docs/audio.md). Test: [`test/test_audio.c`](test/test_audio.c).
- [`bindings/electron/`](bindings/electron/README.md): the Electron binding.
- [`test/`](test/): the multi-process tests.
- [`tools/`](tools/): the Metal benchmark, a pattern tool that checks streams from outside, the `cv` tool for CV banks, the `audio` tool (list, pub, watch, play), and `cv-osc`, the OSC bridge.
- [`docs/protocol.md`](docs/protocol.md): the draft protocol.
- [`experiments/electron-test/`](experiments/electron-test/): the Electron test. It needs its own Node in `.tools` and is set up by hand.

## Contributing

Development happens here. Issues and pull requests are welcome. Please keep changes small, add a test that fails without them, and run `make test` first.

The protocol is an early draft and will change, so expect breaking changes until a version is declared stable.

## License

Siberia is free to use, change and ship, including in commercial and closed-source apps, under the [MIT License](LICENSE). Keep the copyright and licence notice in copies of the code.
