# Siberia Audio (draft 0)

Live audio between apps on one Mac: one publisher writes blocks of samples, a reader in another process reads every one in order. Code: [`include/siberia_audio.h`](../include/siberia_audio.h), [`src/siberia_audio.c`](../src/siberia_audio.c). Tests: [`test/test_audio.c`](../test/test_audio.c).

Draft 0 covers one publisher and one reader. The reader table already holds up to 8, because a reader's cursor is private and the publisher never looks at it, but many readers, dropout statistics and stress tests belong to later work.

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

One shared block, page aligned. All fields are written by the publisher except `readers[].pid`.

| Field | Written by | Meaning |
| --- | --- | --- |
| `magic`, `version` | publisher, once | Rejects a mismatched library |
| `closed` | publisher | Set by `destroy` |
| `sample_rate`, `channels`, `frames`, `blocks`, `stride`, `slots_offset` | publisher, once | The format and where the slots start |
| `head` (own cache line) | publisher, per block | Sequence of the newest complete block |
| `readers[8].pid` | publisher on connect and disconnect | 0 when free; counted by `siberia_audio_readers` |
| slot `seq` | publisher | 0 while the slot is rewritten, else the block's sequence |
| slot `time_ns` | publisher | `siberia_now_ns` time of the block's first frame |
| slot samples | publisher | `frames * channels` floats; a slot is `stride` bytes, a multiple of 128 |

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

## Size

`pages(sizeof(prefix) + blocks * stride)`. The defaults (2 channels, 128 frames, 64 blocks) use about 66 KB and hold 170 ms; the largest (8 channels, 1024 frames, 1024 blocks) use 32 MB.

## Not in draft 0

More than one reader tested under load, dropout counts, resampling, formats other than float32, bindings, and network transport.
