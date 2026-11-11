# Siberia Audio (draft 1)

Live audio between apps on one Mac: one publisher writes blocks of samples, a reader in another process reads every one in order. Code: [`include/siberia_audio.h`](../include/siberia_audio.h), [`src/siberia_audio.c`](../src/siberia_audio.c). Tests: [`test/test_audio.c`](../test/test_audio.c).

Draft 1 holds up to 8 readers (`SIBERIA_MAX_SUBSCRIBERS`, the same limit as video), each at its own pace; counts every dropout; and is tested under stress with a publisher that never waits.

## Terms

- **Stream:** one named audio source. Streams have their own namespace, apart from video streams and CV banks (registry folder `siberia-audio`).
- **Block:** `frames_per_block` frames, written together. A frame is one float32 per channel, interleaved.
- **Sequence:** 1 for the first block ever written, then +1 per block. It never repeats.
- **Ring:** `blocks` slots, block `n` in slot `(n - 1) % blocks`.
- **Head:** the sequence of the newest complete block; 0 before the first.
- **Cursor:** the sequence a reader wants next. It is private to the reader.

The format is fixed when the stream is created: sample rate (default 48 000), channels (1 to 8, default 2), frames per block (32 to 1024, default 128), and ring size (16 to 1024 blocks, default 64). Samples are 32-bit floats.

## Connecting

Names, claiming and crash take-over are the same as for video streams ([`protocol.md`](protocol.md)): the publisher registers a Mach service and creates its registry file with `link()`. A reader sends its token and gets the shared memory back. Each side watches the other with dead-name notifications, so `kill -9` of the publisher gives the reader `SIBERIA_CLOSED` in a few milliseconds, and the name can be claimed again.

## Layout

One shared block, page aligned. All fields are written by the publisher except each reader's own counters in `readers[]`.

| Field | Written by | Meaning |
| --- | --- | --- |
| `magic`, `version` | publisher, once | Rejects a mismatched library |
| `closed` | publisher | Set by `destroy` |
| `sample_rate`, `channels`, `frames`, `blocks`, `stride`, `slots_offset` | publisher, once | The format and where the slots start |
| `generation`, `ready`, `project`, `tag`, `layout` | publisher | Identity (see Identity); the text is read under the `generation` counter, odd while it is edited |
| `head` (own cache line) | publisher, per block | Sequence of the newest complete block |
| `late` (own cache line) | publisher | Blocks written late (see Statistics) |
| `readers[8]` | one 128-byte cache line each | `pid`: publisher, on connect and disconnect, 0 when free (counted by `siberia_audio_readers`); `cursor`, `last_read_ns`, `read`, `skipped`, `late`: the reader, after each read, zeroed by the publisher on connect |
| slot `seq` | publisher | 0 while the slot is rewritten, else the block's sequence |
| slot `time_ns` | publisher | `siberia_now_ns` time of the block's first frame |
| slot samples | publisher | `frames * channels` floats; a slot is `stride` bytes, a multiple of 128 |

## Readers

The reader table has `SIBERIA_MAX_SUBSCRIBERS` (8) entries. The publisher hands out a free entry when a reader connects; the ninth gets `SIBERIA_ERR_FULL`. A reader's cursor is private and the publisher never looks at it, so one slow reader costs the others and the publisher nothing. Each entry owns a cache line, so readers do not slow each other by writing their counters.

Each reader gives the publisher a token port, and the publisher asks for a dead-name notification on it. When the reader closes or is killed with `kill -9`, the kernel destroys the port, the notification arrives and the publisher frees the entry. When the publisher closes or dies, each reader sees its own notification (or the `closed` flag) and every read returns `SIBERIA_CLOSED`.

## Statistics

Every drop is counted, by reader:

- **read:** blocks returned.
- **skipped:** blocks missed because the reader fell a whole ring behind. A read that follows a jump reports them in `info.skipped`; the total is kept. A reader that has not read since connecting counts from block 1, or from the oldest safe block of a ring that has wrapped.
- **late:** blocks the publisher wrote late. A block is late when its `time_ns` is more than 1.5 block durations after the block before it (one block is the normal step, and the half allows for rounding). The publisher counts this for every block it writes; a reader counts it for the blocks it reads that follow their predecessor directly.
- `first_sequence` is where the reader's first read began, `last_sequence` the newest block returned, and `published` the blocks written since `first_sequence`. So `read + skipped + unread == published`, and once the reader has caught up, `read + skipped == published`.

`siberia_audio_stats(reader, &counts)` returns a reader's own. `siberia_audio_publisher_stats(publisher, &counts)` returns the blocks written, the late blocks, and for each connected reader its pid, cursor, time of last read, and counts, with the sums of read and skipped. It only reads shared memory.

## Rules

**Write (publisher, one thread, audio-safe).** To write block `n = head + 1`:

1. Store 0 to the slot's `seq`, then a release fence.
2. Copy the samples and store `time_ns`.
3. Store `n` to the slot's `seq` (release), then store `n` to `head` (release).

It uses atomic stores and a copy only: it never waits, never allocates, and makes no system call. If readers are slow, the publisher overwrites the oldest block regardless.

**Read (one reader thread).**

1. On the first read, the cursor starts at the oldest safe block: 1, or `head - blocks + 2` once the ring has wrapped. This is not counted as a skip.
2. Load `head` (acquire). If `cursor > head`, return `SIBERIA_NO_NEW_FRAME`.
3. If `head + 1 - cursor >= blocks`, the reader is a whole ring behind. It adds `head - cursor` to `skipped`, moves the cursor to `head` (the newest block), and goes on.
4. Load the slot's `seq` (acquire). If it is not the cursor, the slot was reused: go back to step 2.
5. Copy the samples, then an acquire fence and load `seq` again. If it changed, the block was overwritten during the copy: go back to step 2 (it will count as skipped).
6. Return the block with `skipped` (blocks missed since the last read, then reset to 0), and advance the cursor.

A closed or crashed publisher makes every read return `SIBERIA_CLOSED`; blocks still in the ring are not drained.

## Why it is safe

The same idea as the claim in [`protocol.md`](protocol.md): the reader announces nothing, and checks afterwards that what it read was still current.

- The publisher stores `seq = 0` before touching a slot's samples, and the real `seq` after. The reader loads `seq`, copies, then loads `seq` again. If both loads show the cursor, the slot cannot have been rewritten in between, since a rewrite passes through 0 and ends with a different, larger sequence. Sequences never repeat, so an old value cannot be mistaken for the right one.
- `head` moves only after the slot's `seq` is set, so a reader that sees `cursor <= head` finds a complete block.
- While the publisher writes block `head + 1` it clobbers the slot of block `head + 1 - blocks`. Reading at most `blocks - 1` blocks behind `head` keeps the reader off that slot; the `seq` recheck still catches the rare case that the publisher gets ahead during a copy.
- The publisher never reads reader state, so a slow, stuck or dead reader cannot delay it. This is what lets audio-thread writes be wait-free.
- Each sample copy is a plain `memcpy` that may race with a rewrite, and the recheck discards the result when it does. This is the usual sequence-lock pattern; on arm64 and x86-64 the fences above order it correctly.

## Identity

A stream says who owns it with the same fields as a CV bank ([`cv.md`](cv.md)), plus its channel layout:

- **project** and **tag:** `siberia_audio_project(p, "Night set", NULL, tag_out)`. A new stream's project is its own name and its tag is empty. When another stream already has the project with no tag, an empty tag request takes the lowest free number from 2: the second publisher of a project gets tag `"2"`, a third `"3"`. An explicit tag is used as given. Setting the project clears `ready`.
- **ready:** false from `create` until the publisher calls `siberia_audio_ready`.
- **pid:** the publisher's.
- **layout:** `mono`, `stereo`, `quad` and `7.1` are the defaults for 1, 2, 4 and 8 channels (other counts read `"N ch"`). `siberia_audio_layout(p, "Kick,Snare,Hat,Room")` gives custom names, one per channel, separated by commas (up to 95 characters).

The fields live in the shared header (text under a sequence-lock counter, `generation`, for `siberia_audio_reader_stream`) and in the registry entry, which is rewritten atomically whenever they change and whenever a reader connects or leaves:

```
<pid> <service>
<ready>
<project>
<tag>
<layout>
<rate> <channels> <frames per block> <blocks> <readers>
```

`siberia_audio_list(out, max)` reads the entries without connecting, and returns a `siberia_audio_stream_info` for each: name, project, tag, layout, pid, ready, rate, channels, block size, ring size and readers. The identity calls are for the app's control thread, not the audio thread; `siberia_audio_write` is unchanged.

## The `audio` tool

`make build/audio` (also in `make`). It is the audio counterpart of `build/cv`.

```bash
build/audio list
build/audio pub "Tone" --tone 440 --channels 2 --block 128 [--noise] [--project "Night set" [--tag 2]] [--layout "L,R"] [--secs 60]
build/audio watch "Tone" [--secs 60]
build/audio play "Tone" [--secs 60]
```

- `list`: every audio stream with project, tag, ready (or loading), pid, channels, layout, rate, block size and readers; `no audio streams` when none run.
- `pub`: a sine (default 440 Hz, 0.2 amplitude, the same on every channel) or white noise. Block `n` is due at `start + n * block duration` on a timer; blocks that are overdue after a sleep are written at once, so the average rate is exact. Its `time_ns` is the due time.
- `watch`: once a second prints peak/RMS in dB per channel (named from the layout), the measured block and frame rate, readers, skipped and late blocks. It drains the ring first, so the rate counts from connecting. At the end it prints a summary with the overall frame rate. It exits when the publisher closes.
- `play`: plays the stream on the default output through an `AudioUnit` (`kAudioUnitSubType_DefaultOutput`). The output is stereo at the stream's rate: mono goes to both sides, more channels are mixed (even to the left, odd to the right). The render callback reads blocks directly (no locks, no allocation). If the output falls more than 6 blocks behind the publisher, the oldest are dropped (`resyncs`); if no block is ready it writes silence (`underruns`). It prints the output level, callbacks, underruns and resyncs once a second. It is also a reader, so `watch` and `list` show it.

## Size

`pages(sizeof(prefix) + blocks * stride)`. The defaults (2 channels, 128 frames, 64 blocks) use about 66 KB and hold 170 ms; the largest (8 channels, 1024 frames, 1024 blocks) use 32 MB.

## Tests

`make test-audio` runs `build/test_audio`, then the stress run on two more builds, following the video and CV pattern:

- `build/test_audio_yield`: the race widened (the reader calls `sched_yield` between copying a block and rechecking it). The stress run must still show no torn block.
- `build/test_audio_broken`: the same, with the recheck removed. The run must find torn blocks, or the check proves nothing (`expect-tears`).

The stress run: a publisher thread writes as fast as it can for 3 s (no pacing, no waiting). Three reader processes check every block against a pattern computed from its sequence; one of them sleeps 200 ms after every 300 ms of reading. A fourth reader is killed with `kill -9` in the middle. A reader passes when no block is torn, every sequence gap equals the `skipped` it was told, and `read + skipped` equals the blocks published since its first.

Other tests: eight readers at different paces and the ninth refused; a killed reader's slot freed and reused; a reader asleep for 200 ms resumes at the newest block while a steady reader sees no skips; late blocks counted; a flooding publisher in another process killed with `kill -9` while a reader checks every block.

## Results

Measured on one Mac with `make test-audio` (the numbers move run to run):

| Check | Result |
| --- | --- |
| 3 s stress, 3 readers, publisher unpaced | about 6.4 million blocks written (2.1 million a second); 0 torn blocks, 0 unexplained gaps; `read + skipped` equals published for every reader |
| Reader that sleeps in bursts | about 0.5 million read, the rest skipped and counted; the others never stall the publisher |
| Yield build | 0 torn blocks over 9.6 million blocks |
| Broken build (no recheck) | 3, 13 and 10 torn blocks for the three readers, so the check catches a missing recheck |
| Reader killed with `kill -9` | slot free and reusable within 1 ms (limit 1 s) |
| Reader asleep 200 ms, paced 48 kHz publisher | resumes at the newest block with about 76 skipped; the steady reader skipped 0 |
| Publisher killed with `kill -9` under full-speed writing | `SIBERIA_CLOSED` after 1 to 2 ms, 0 torn blocks in 1.1 million |
| Late blocks in the stress run | 6 to 8 per reader (preemption of the publisher thread over 4 ms) |

Measured with `qa/browser/audio_check.mjs` (outside the sandbox, `build/audio`):

| Check | Result |
| --- | --- |
| `pub` and `watch`, 60 s, 48 kHz stereo, block 128 | 47 999.9 frames/s (0.000 percent off); 0 skipped, 0 late |
| Same, per second | 47 985 to 48 026 frames/s (one block is 0.27 percent of a second) |
| Second publisher of the project "QA set" | tag `2`; the first stays untagged; both ready after `siberia_audio_ready` |
| `list` with two publishers, a watcher and a player | readers 2 and 0, 4 ch layout `Kick,Snare,Hat,Room` shown; `no audio streams` when none |
| `play`, 6 s | 0 underruns, 1 resync (the first callback catching up); listed as a reader. That the tone is audible and free of clicks is a listening check, not made here |

## Not yet

Resampling, formats other than float32, bindings, recording, device selection (`play` uses the default output), and network transport. The publisher never waits for a reader.
