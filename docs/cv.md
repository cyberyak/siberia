# Siberia CV, draft 1

Control voltages shared live between the user's own apps on one Mac, as a companion to Siberia's video streams.

**Status:** the Siberia side is built and tested: the library ([`include/siberia_cv.h`](../include/siberia_cv.h), [`src/siberia_cv.c`](../src/siberia_cv.c)), the Electron binding, the `cv` command-line tool and the OSC bridge. The apps aren't using it yet: VRS's panels and ThinFilm's routes are still to do. Sections on the UI describe what those apps should build. See Build order and Results.

## What it's for

- Every modulator in an app is **published automatically**. Nobody has to add a "CV out" module or route anything by hand.
- The sender has a **checkbox list** that chooses which of those modulators other apps can see.
- A receiver **picks incoming CVs and maps them** to its own parameters, with a Learn like VRS's MIDI learn and a centre, range and gain per mapping.

It's for our own apps (VRS, ThinFilm and whatever comes next), not a general standard. Other tools are reached through an optional OSC bridge.

## Terms

- **CV:** one named value that changes over time, such as "Audio In 1 · Bass".
- **Bank:** the set of CVs one running app publishes. It has a name, like a stream: `VRS 2`, `ThinFilm`.
- **Publisher:** the app that owns a bank and writes its values.
- **Reader:** an app connected to a bank.
- **Catalogue:** the bank's list of CVs and their details. It changes rarely.
- **Mapping:** a reader's link from one CV to one of its own parameters.

## Recommendation

**Shared memory on the Mac, with an optional OSC bridge as a separate small process.**

A CV is state, not a stream of events: what matters is its value now. Shared memory fits that exactly. The publisher stores the newest value, and each reader looks at it whenever it wants, at its own rate, with no messages, sockets or queues. That is the same "newest wins" rule Siberia uses for frames.

OSC is still worth having, for TouchDesigner, Resolume and other machines, so a bridge turns chosen CVs into OSC and incoming OSC into a bank. Our own apps never need to speak OSC to each other.

### Comparison

| | Shared memory (Siberia style) | OSC over UDP |
|---|---|---|
| Cost per value | One atomic store; readers do one atomic load | One packet, a system call each side, parsing |
| Reading rate | Any rate, decided by the reader | Whatever the sender sends; the reader must drain a socket |
| Latency | Visible to readers right away | Usually under 1 ms locally, but readers see it only when they next drain |
| Missed values | Can't pile up; sequence numbers show skips | Can be dropped or reordered; queues can build up |
| Discovery | Ours: list banks and read each catalogue | None built in. OSCQuery exists but few apps use it |
| Metadata (range, label) | In the catalogue | Not in OSC itself |
| Crash handling | Reuses Siberia's: readers see the publisher go | None: values just stop arriving |
| Other tools | No | TouchDesigner, Resolume, Max, TouchOSC and more |
| Other machines | No | Yes |
| Electron | Through the existing native binding | Node's `dgram`, as VRS already does for TouchOSC |

MIDI was ruled out too: 7-bit values, no names or ranges, and the IAC driver adds a hop without adding discovery.

### Rates

The goal is at least 60 Hz, ideally once per audio block.

- **Native apps** can publish from the audio thread. A write is a few atomic stores and never blocks, so it is safe there. At 48 kHz, a 512-sample block gives 94 updates a second.
- **VRS** computes its modulators in the page's frame loop, so it publishes once per frame, at 60 Hz. Its Audio In analysis could move into an AudioWorklet later, but a worklet can't call the native binding, so frame rate is the honest figure for now.
- **Readers** read once per frame of their own. A 120 Hz display reads twice per 60 Hz update and sees no change the second time, which is fine.

Fast triggers are the one thing a rate mismatch can lose: a one-block kick pulse can come and go between two reader frames. So a CV can be declared a **trigger** or a **gate**, and each one carries a count of rising edges. A reader compares that count with the one it saw last, so it never misses a hit (see Data model).

## Data model

### Bank names

A bank is named like the app's video stream: `ThinFilm`, `VRS 1`, `VRS 2`. A reader can then show "ThinFilm" once, with its video and its CVs together. Banks and streams have separate namespaces, so they don't clash.

Names are unique on the Mac, like stream names. Creating a bank with a taken name fails with `SIBERIA_ERR_NAME_TAKEN`.

A bank name says which window a bank comes from, and that changes: VRS copies take the lowest free number, so `VRS 2` today can be `VRS 3` after a restart. Saved mappings therefore don't use it. They use the bank's project.

### Projects and tags

Each bank says which project it's publishing:

| Field | Example | Notes |
|---|---|---|
| `project` | `Night set` | The project's name. Saved mappings use it. This is the default, and usually all there is |
| `tag` | `Left wall` | Empty unless several windows have the same project open. Then it tells them apart |
| `ready` | yes or no | Set once the project has fully loaded, so readers never judge a half-built catalogue |

- **VRS:** a project is a saved workflow, such as "Night set".
- **Apps without projects:** ThinFilm uses its own name, `ThinFilm`, so it's always one project.

A mapping is saved against the project and tag, so a reload, a restart, or opening the project in a different copy all reconnect on their own: the receiver finds the ready bank with that project and tag, whatever the bank is called.

**Several windows with one project.** The first window to open a project has no tag. A window that opens a project another window already publishes gets a tag straight away, `2`, `3` and so on, and the user can rename it, such as "Left wall". The tag belongs to the window, not the project file: VRS keeps it with the copy's own settings, so the same copy gets the same tag back after a reload. Receivers list these as "Night set" and "Night set · Left wall".

If two banks somehow end up with the same project and tag, the receiver keeps the one it saw first and marks the clash in its Mappings tab.

**Renaming a project.** The name is the identity, so a rename has to be passed on. A connected receiver sees the bank's `project` change through the catalogue generation and updates its saved mappings to the new name. A receiver that wasn't running at the time finds its mappings waiting for the old name, and Relink fixes them.

### CVs

Each CV in the catalogue has:

| Field | Example | Notes |
|---|---|---|
| `key` | `rack1/audioin1.bass` | Stable identity within its project. Never shown. Saved mappings use it |
| `label` | `Audio In 1 · Bass` | Shown to people. Can change at any time |
| `group` | `Audio In 1` | For grouping in lists, such as one VRS module |
| `group_type` | `audioin` | What kind of thing the group is, so Relink can suggest the same output on a similar module |
| `range` | unipolar or bipolar | 0 to 1, or -1 to 1. The publisher clamps to it |
| `kind` | continuous, gate or trigger | Gates and triggers count rising edges |
| `rate_milli` | `60000` | Typical update rate, 60000 being 60 Hz. For display and smoothing only |
| `shared` | yes or no | The sender's checkbox. Readers see unticked CVs' names, so they can tell hidden from removed, but get no values for them |
| `relayed` | yes or no | The value came from another bank. Hidden from other banks by default, to avoid echoes |

The full identity of a CV is its project, tag and key, such as `Night set/rack1/audioin1.bass`, or `Night set · Left wall/rack1/audioin1.bass` for a tagged window. A key should come from something that survives a restart and a relabel: in VRS, a rack's ID, a module's saved ID and its output's ID; in a native app, a fixed string.

A VRS window holds several racks, and module IDs such as `audioin1` are only unique within one rack, so the rack has to be in the key. It should be a stable rack ID saved with the rack, not its position, or reordering racks would move every mapping. VRS doesn't have stable rack IDs yet.

VRS's module IDs already behave well here. `addModule` in `src/ui.js` names a module by its type and the lowest free number, so deleting Audio In 1 and adding an Audio In again gives `audioin1` back, and undo restores the saved patch, IDs included. The catch is the other way round: a freed ID can go to a module meant for something else, and mappings waiting for it attach without anyone noticing. Missing mappings, below, covers that.

A CV can also have a **send name** the user types, such as "Main kick". When it has one, the key is `send.` plus that name instead of the module's ID, so mappings follow the name wherever it points. It's optional, for the few CVs a show depends on, so sharing stays automatic.

Only values that are constant across a frame belong here. VRS's per-pixel signals, such as Scrolls' ramps, are video and already go through Siberia streams. VRS should publish an output as a CV only when it is a single number per frame.

### Values

Each value lives in one 64-bit word, so a reader gets the value and its sequence number together with a single atomic load and no lock:

```
state = (uint64_t)sequence << 32 | float_bits(value)
```

The sequence increases by one per write. At 1,000 writes a second it wraps after about 50 days, which is harmless because readers only compare it with the last one they saw.

Next to it are the time of the last write, and for gates and triggers the count of rising edges. These are separate atomic words, so they can be one write out of step with the value. That is fine for display and staleness checks. A reader that needs the edge count exactly uses the edge count alone.

### Discovery and catalogue changes

- `siberia_cv_list` returns every bank on the Mac, as `siberia_list` does for streams. Readers call it about once a second, or when a menu opens.
- The bank header has a **catalogue generation** number. The publisher makes it odd before changing the catalogue, and even again when it's done.
- A reader reads the generation, copies what it needs, and reads the generation again. If it changed or is odd, it tries again. This is the same recheck idea as a frame claim, and it means readers never see a half-written label or a CV in mid-removal.
- Readers check the generation once per frame, which costs one atomic load. When it changes, they look up their mapped keys again.

### Demand

Each reader has a 256-bit mask of the CVs it uses, in its own cache line, as video readers report the size they want. The publisher can read the union and skip computing CVs nobody uses, such as an expensive band split.

### Layout

One shared-memory segment per bank, 48 KB (three 16 KB pages). The exact layout is in `src/siberia_cv.c`, as for the control block.

| Part | Size | Written by | Contents |
|---|---|---|---|
| Header | 128 B | Publisher | `magic`, `version`, `closed`, `generation`, `ready`, `project`, `tag`, CV count, publisher pid |
| Catalogue | 256 × 128 B | Publisher, rarely | Per CV: key (48 B), label (48 B), group index, range, kind, flags, rate |
| Groups | 32 × 96 B | Publisher, rarely | Group labels and types |
| Values | 256 × 32 B | Publisher, often | Per CV: `state`, `time_ns`, `edges`, padding |
| Readers | 8 × 128 B | One reader each, on its own cache line | pid, demand mask |

A bank holds at most 256 CVs. VRS's biggest racks have far fewer scalar outputs, but see the open questions.

A removed CV's slot can be reused. Readers notice through the generation and look their keys up again, so a reused slot never feeds an old mapping.

The registry file names more than the Mach service, so a bank's project, tag and readiness can be listed without connecting: `<pid> <service>`, then `ready`, `project` and `tag`, one per line. The publisher rewrites it with `rename()`, so a reader sees the old file or the new one, never half of each.

### Connecting

Connecting reuses Siberia's setup: a file in the user's temporary folder names a Mach service, the reader sends its version and a token port, and the publisher replies with the segment as a Mach memory entry. Both sides watch for the other's death the same way, so crash handling is shared code, and when Siberia's discovery changes for sandboxed apps, CV discovery changes with it.

A plain `shm_open` segment would be simpler, but readers would then need their own death detection. Keeping one mechanism seems better.

## C API

The API is in [`include/siberia_cv.h`](../include/siberia_cv.h), built into `libsiberia.a` beside the video API, in the same style: plain C, opaque handles, status codes from `siberia_status`.

- **Publishing:** `siberia_cv_bank_create`, `_bank_project` (sets the project and picks a tag), `_bank_ready`, `_add`, `_remove`, `_set_shared`, `_write`, `_write_many`, `_edge`, `_wanted`, `_readers`, `_bank_destroy`.
- **Reading:** `siberia_cv_list` (banks with their project and tag, without connecting), `_connect`, `_reader_bank`, `_generation`, `_catalogue`, `_find`, `_read`, `_read_all`, `_want`, `_close`.

What changed from the sketch while building it:

- `siberia_cv_list` returns `siberia_cv_bank_info`, with project, tag and readiness, instead of the video API's stream info.
- A new bank starts with its own name as its project and is ready, which suits an app with no projects. An app with projects calls `siberia_cv_bank_project` before adding its CVs, then `siberia_cv_bank_ready`.
- Adding a CV that already exists with the same details changes nothing, and readers aren't told. So an app can add its CVs again whenever it likes, even every frame.
- `siberia_cv_catalogue` returns `SIBERIA_BUSY` if the catalogue kept changing for 100,000 tries. It hasn't happened in testing.
- A removed CV's slot is reused only when every one of the 256 has been used, so a reader with a stale index almost never meets a different CV in it. When it does, the generation tells it to look again.
- `siberia_cv_edge` also raises the sequence, so a reader that only checks for something new sees a trigger fire.

### Bindings

- **Swift (ThinFilm):** call the C API directly, as `SiberiaOut.swift` already does for video.
- **Electron (VRS):** built, in `bindings/electron`, with calls named `cvBank`, `cvAdd`, `cvWriteMany`, `cvConnect`, `cvCatalogue`, `cvReadAll` and so on. They're listed in [its README](../bindings/electron/README.md). Electron's V8 memory cage won't accept an `ArrayBuffer` that points into shared memory, so the binding copies values out: `cvReadAll(reader, float32Array)` once per frame, about 1 KB. That's far cheaper than an IPC round trip. Writes go the same way, `cvWriteMany(bank, first, float32Array)` once per frame. VRS's `app/build.sh` compiles this binding from the Siberia folder, so a rebuild picks the calls up.

## Sender UI

One panel per app, called **Share CVs**, listing every modulator the app has, grouped.

```
Share CVs                              [All] [None]
  Audio In 1
    [x] Bass         ▁▃▇▅▂   0 to 1
    [x] Kick         ▁▁█▁▁   trigger
    [ ] Vocals       ▂▂▃▂▂   0 to 1
  Scrolls 2
    [x] LFO 1A       ▃▅▇▅▃   -1 to 1
  2 apps reading: ThinFilm, VRS 2
```

- **Automatic:** the list fills itself. Adding a module adds its CVs, and removing one removes them. Nobody adds outputs by hand.
- **Checkboxes** set `shared`. An unticked CV stays in readers' catalogues, marked hidden, so their mappings wait instead of being moved or cleared. Readers don't list it and get no values for it.
- **A live meter** per row, so people can see what each CV does before sharing it.
- **Who's reading:** reader count from the reader table, and which CVs are in use, from the demand masks. A CV in use shows a dot, so unticking it isn't a surprise.
- **Defaults:** see the open questions. The suggestion is that a new CV starts shared, which matches "published automatically", and the list is for hiding noise.
- VRS keeps the ticks in its saved patch, by key.

## Receiver UI

Two ways in, both in VRS, and the second in ThinFilm.

### A CV In module (VRS)

A rack module whose outputs are incoming CVs, chosen from a menu grouped by bank. It patches like any other modulator, so everything VRS already does with cables works. Its outputs are marked `relayed`, so VRS doesn't publish them back out.

### Learn, for any knob

This extends VRS's MIDI learn rather than adding a second mode.

1. Press **Learn** and click a knob, as for MIDI.
2. Instead of waiting for a controller to move, a picker opens beside the knob: every incoming CV, grouped by bank, each with a live meter.
3. Click one. The knob is mapped and Learn ends, as a MIDI learn does.

Waiting for "the CV that moves" doesn't work here, because LFOs never stop moving. A list with meters is quicker anyway. One extra helps: a **Most active** sort, which puts the CV that changed most in the last second first, so "the one pulsing with the kick" is at the top.

MIDI and CV mappings sit in one table, so a knob can show either kind and the existing **Mappings** tab lists both.

### Per mapping

The same three controls as ThinFilm's audio bands, plus two that sharing needs:

| Control | Default | Meaning |
|---|---|---|
| Gain | 1 | Pushes the CV harder into its range before placing it |
| Centre | the knob's value when mapped | Where the CV's middle lands on the knob |
| Range | 0.6 | How much of the knob's travel the CV covers. Negative inverts |
| Smooth | 0 ms | A slew, so a 60 Hz CV doesn't step visibly on a 120 Hz display |
| When lost | Hold | What happens when the CV or its app goes: hold, or ease back to centre |

The arithmetic matches `BandRoute.place` in ThinFilm, so the two apps feel the same:

```
v   = cv normalised to 0..1 (bipolar: (cv + 1) / 2)
v   = clamp(0.5 + (v - 0.5) * gain)  for bipolar CVs
v   = clamp(v * gain)                for unipolar CVs, as ThinFilm's band gain
out = clamp(centre + (v - 0.5) * range)
```

Triggers and gates map differently: a trigger fires an action, such as a ThinFilm drop or a VRS Kaos pad hit, once per new edge.

Mappings are saved as project, tag and key, plus these settings. They are kept while their project isn't open anywhere, and connect again on their own when it opens. See Projects and tags.

### Missing mappings

The aim is that learning a mapping again is something people choose to do, never something they're forced into, and that dead mappings don't pile up.

A mapping can lose its CV in three ways, and the receiver treats each one differently:

| State | Cause | Default |
|---|---|---|
| **Away** | The project isn't open anywhere: the app quit, crashed or hasn't started, or the window switched to a different project | Wait for the same key, for as long as it takes. Never moved or cleared on its own |
| **Hidden** | The CV is still in a live bank, but unticked | Wait for it to be ticked again. Never moved or cleared on its own |
| **Removed** | The project is open and ready, and the CV isn't in it, such as a deleted module | Follow the next compatible new source. If none appears within 30 seconds, clear the mapping |

**Following a new source.** CVs that appear together in the same bank, in one catalogue change, are one new source, such as a module just added. Lost mappings from one removed module move to it together, but only into outputs of a compatible kind: a trigger or gate goes only to another trigger or gate, and a continuous CV only to another continuous one, so a kick that fires ThinFilm drops can never land on a smooth LFO. Within that, each mapping takes the new output with the same ID first, then the same name, then the next unused output in order, and mappings with no compatible output left over stay lost. If several new sources appear at once, a module of the same type wins. The receiver says what it did: "Moved 3 mappings from Audio In 1 to Audio In 2".

**Clearing.** After 30 seconds with no new source, the mappings are cleared and the receiver says so, with an undo: "Cleared 3 mappings: Night set · Audio In 1 was removed. Undo". Undo in VRS takes a second or two, but finding and placing a replacement module takes longer, and a dimmed mapping costs nothing while it waits. The undo in the message covers a later change of mind.

Projects are what make Removed safe to act on:

- **Switching project.** When a window loads a different project, every CV goes and a new set arrives. The bank's `project` changes, so mappings to the old project count as Away and wait for it, instead of scattering across unrelated modules.
- **A receiver starting up, or a publisher reloading.** Nothing is judged until the bank is `ready`. Then a mapping whose project is open but whose CV is missing is Removed, even if the receiver has only just started, because the project has fully loaded without it.

Following and clearing are both per receiver settings, and a mapping can be pinned so it always waits.

- **Shown, not hidden.** A mapping whose CV is missing stays on its knob, dimmed, and says what it's waiting for: "Waiting for VRS 2 · Audio In 1 · Bass". The Mappings tab lists waiting mappings first.
- **Reconnecting is announced.** When waiting mappings connect again, the receiver shows one short message per module: "Reconnected 3 mappings to VRS 2 · Audio In 1". If a freed ID has gone to a module meant for something else, that message is where it shows, and the next point is the fix.
- **Relink.** A waiting or connected mapping has a Relink button. It opens the Learn list with the closest matches first: the same output on a module of the same type, then the same output name anywhere, then everything else. Settings are kept.
- **Move everything at once.** After relinking one mapping, the receiver offers to move the rest from the same module: "Move all 5 mappings from Audio In 1 to Audio In 2?" That handles a role moving between modules in one click, instead of one Learn per knob.
- **Send names.** For a CV with a send name, the sender moves the name to another output and every app follows, with no relinking at all.

Matching by module type and output ID needs both in the catalogue. The `group` already names the module, and the key's suffix is the output ID, so the receiver only needs the module's type as well. That's the `group_type` field, stored once per group in the layout's group table.

## Lifecycle

| Event | What happens |
|---|---|
| **Publisher quits cleanly** | It sets `closed`. Readers get `SIBERIA_CLOSED`, apply each mapping's "When lost" setting, and show the mapping as waiting |
| **Publisher crashes** | Mach dead-name notification, then the same as quitting. Its file is taken over by the next publisher with that name, as for streams |
| **Publisher freezes** | Values stop changing, but nothing closes. Readers mark a CV stale when `time_ns` is over 1 s old and the rate says it shouldn't be, and show it dimmed. Values hold |
| **Publisher comes back** | Readers that see a ready bank with the mapping's project and tag in `siberia_cv_list` connect and look up their keys, whatever the bank is now called. Mappings resume with no user action |
| **Reader quits or crashes** | Its token dies and the publisher clears its slot and demand mask |
| **CV relabelled** | Only `label` changes. The generation moves, and readers update their lists. Mappings are untouched because they use the key |
| **CV removed** | It leaves the catalogue and `siberia_cv_read` returns `SIBERIA_ERR_NOT_FOUND`. Its mappings follow the next compatible new source in that bank, or are cleared after 30 seconds. See Missing mappings |
| **CV unticked** | It stays in the catalogue, marked hidden. Its mappings wait, and resume when it's ticked again |
| **Module deleted and re-added in VRS** | Within 30 seconds, the new module is the next new source, so mappings follow it. It usually takes the old ID too, the lowest free number for its type. Undo restores the old ID |
| **Window switches project** | `project` changes, so mappings to the old project count as Away and wait for it |
| **Same project in several windows** | The second and later windows get a tag (`2`, `3`, or a name the user gives). Mappings follow project and tag |
| **Project renamed** | Connected receivers update their saved mappings to the new name. Others find theirs waiting, and Relink fixes them |
| **Send name moved** | The CV with that key changes. Readers see it through the generation and follow it, as if the CV had been relinked |
| **Two copies of one app** | Each needs its own bank name. VRS already gives each copy the lowest free number and names its bank to match. A second ThinFilm would take `ThinFilm 2` and the tag `2`. Mappings don't depend on the bank name |
| **Reader version too old or new** | `SIBERIA_ERR_VERSION`, as for streams |

Copy numbers depend on start order, so `VRS 2` today may be a different rack tomorrow. That no longer matters for mappings, because they follow the project and tag, not the bank name.

## OSC bridge

Built as `build/cv-osc`, from [`tools/cv_osc.c`](../tools/cv_osc.c), so no app needs OSC code for this.

```bash
build/cv-osc --send 127.0.0.1:7000 --listen 9001
```

- **Out (`--send host:port`):** every shared CV of every bank goes to `/siberia/<bank>/<key>` as one float, at `--rate` (60 Hz by default) and only when it has changed. `--only "VRS 1,ThinFilm"` limits it to some banks. Names are made safe for OSC: spaces and the characters OSC reserves become `_`. Values go out in their own range, so a bipolar CV sends -1 to 1.
- **In (`--listen port`):** it publishes a bank named `OSC` (or `--bank`). Each new address becomes a CV keyed by the address, labelled by its last part, and grouped under OSC. It takes floats, ints, doubles and true or false, and opens bundles. TouchDesigner, Resolume or TouchOSC can then drive VRS or ThinFilm with no changes to either.
- **No echoes:** CVs that come in are marked relayed, and the bridge never sends relayed CVs or its own bank out again.
- **Across machines:** two bridges, one on each Mac, carry CVs over the network. Lost packets don't matter much, because each one is the whole current value.

Limits for now:

- Everything that comes in is 0 to 1 and continuous. A bipolar CV sent out and read back in is clamped to 0 to 1, and a trigger arrives as a plain value. A way to give an address a range and kind is an open question.
- Incoming messages are read at `--rate`, so the newest value per address wins and nothing in between is kept.
- There's no OSCQuery yet.

VRS's existing OSC receiver, in `app/remote.js`, is for its lights and phone page, and stays separate.

## First users

### VRS publishes

Every scalar output of every module, keyed by module ID and output ID:

- **Audio In:** `env`, `level`, `bass`, `mid`, `high`, `kick`, `clap`, `hats`, `vocal`, `beat`, `lfo` and `ramp`. `kick`, `clap`, `hats` and `beat` are triggers or gates, and the rest are unipolar.
- **LFOs and envelopes:** any module output that is one number per frame. Scrolls' outputs are per-pixel ramps, so they're video, not CVs, unless VRS adds a per-frame LFO.
- **Macros, Kaos pads and the morph pad:** they're modulators too, and the user may want them in the list. See the open questions.

VRS publishes from its frame loop at 60 Hz and reads in the same loop.

### ThinFilm publishes

Its four audio bands from `Sources/Audio.swift`: `audio.bass`, `audio.lowmid`, `audio.highmid` and `audio.highs`, labelled Bass, Low mid, High mid and Highs, unipolar.

Two details in the current code matter here:

- `voltages(time:gains:)` runs once per simulation frame, which can be 9 to 74 fps, and applies each band's gain. The published value should be the normalised band **before** gain, written from the microphone tap, so other apps get a steady rate and apply their own gain. The test beat would need a small timer of its own for the same reason.
- The tap asks for 1,024 samples. AVAudioEngine often delivers larger blocks from the input node than asked for, so the real rate should be measured. At 48 kHz, 1,024 samples is 47 Hz, which is below the 60 Hz goal, so 512 is worth asking for.

### ThinFilm receives

CVs for Spin, Segments, Tile size, Speed, Stir and Drops: the targets `AudioTarget` already has. The natural change is to let a route's source be either a local band or an incoming CV, so `BandRoute` gains a source:

```swift
struct Route: Codable {
    enum Source: Codable { case band(Int), cv(bank: String, key: String) }
    var source: Source, target: Int, gain: Float = 1, centre: Float = 0.5, range: Float = 0.6
}
```

`AudioDrive.apply` stays as it is, apart from where the value comes from. Spin is the one bipolar target, and it already maps 0 to 1 onto -1 to 1. Drops already fire on a threshold crossing. With a trigger CV, they should fire once per edge instead.

The panel's four band rows become a list of routes, with an **Add** button and a source menu listing the four bands and then every incoming CV.

## Build order

1. **Done:** `siberia_cv.c` with the C API, a stress test (one writer at full speed, three reader processes, a catalogue edited while they read, `kill -9` on both sides), and the `cv` tool to publish a test bank and watch one.
2. ThinFilm publishes its bands. `build/cv watch ThinFilm` checks the rate.
3. **Siberia side done:** the Electron binding. Still to do in VRS: reading, with the CV In module first, then Learn.
4. VRS publishes, with the Share CVs panel.
5. ThinFilm receives.
6. **Done:** the OSC bridge.

## Results

Measured on an M2 MacBook Air with `make test`.

| Measure | Result |
|---|---|
| System calls for 100,000 writes and reads | 1 |
| Stress test, 3 seconds | about 120,000 catalogue edits and 850 million value writes, against 10 million reads across 3 processes |
| Torn catalogue copies, or a value not matching its sequence | 0 |
| Torn catalogue copies with the recheck removed | 349,000 to 886,000 per run, so a pass means something |
| OSC bridge round trip, 3 CVs at 60 Hz | every CV arrives at 60 updates a second, with nothing echoed |

The tools:

```bash
build/cv list
build/cv pub "CV demo" 0 "Night set"
build/cv watch "CV demo"
```

## Open questions

1. **Shared by default?** The suggestion is yes, so that sharing is truly automatic and the checkboxes hide noise. The alternative is off by default, so nothing leaks into other apps' lists until chosen. Which feels right in a show?
2. **Which VRS things count as modulators?** Audio In and per-frame LFOs and envelopes for sure. What about macros, Kaos pads, the morph pad, and plain knobs? Publishing knobs would let one VRS copy drive another, but it makes the list long.
3. **Send names now or later?** VRS's lowest-free IDs, following new sources, Relink and "move all" cover deleting and re-adding a module. Send names are only worth building if modulation often moves between modules between shows. Keys based on rack position were considered and left out, because rearranging a rack happens more often than deleting a module.
4. **Tags for windows that open the same project.** The draft numbers them automatically and lets the user rename them. Should a tag ever be saved in the project file instead of with the window, for a show that always runs one project on several screens?
5. **Is 256 CVs a bank enough?**
6. **Should CVs ever leave the Mac without the bridge?** The draft keeps networking entirely in the OSC bridge, as Siberia keeps it out of video.
7. **Should the bridge speak OSCQuery,** so TouchDesigner can browse banks instead of typing addresses?
8. **Feedback.** Relayed CVs aren't republished by default. Is there a case for sending one on deliberately, such as VRS smoothing a ThinFilm band and passing it on?
9. **Audio-rate CVs.** Per audio block is enough for visuals. Does anything want sample-accurate values, such as a ring of recent values per CV? The draft leaves that out.
10. **Following and clearing, decided:** follow any new source in the same bank, into outputs of a compatible kind only, preferring a module of the same type. Clear after 30 seconds, with an undo. Worth checking in use whether 30 seconds feels right.
