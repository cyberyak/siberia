# Siberia for Electron

A Node-API addon for Electron's main process. Both Electron APIs it relies on are experimental.

## Build

Compile `siberia_node.mm` against `libsiberia.a` as a bundle. `experiments/electron-test/build.sh` shows the command.

## Sending

Render into an offscreen window, then pass each `paint` surface to `send`. Keep the texture until `onSent` fires.

```js
const siberia = require('./addon.node');
const streams = [siberia.publish('My output', 3840, 2160, 2)];
const held = new Map();
let token = 0;
siberia.onSent((id) => { held.get(id).release(); held.delete(id); });

win.webContents.on('paint', (event) => {
  const texture = event.texture, id = ++token;
  held.set(id, texture);
  if (!siberia.send(streams, texture.textureInfo.handle.ioSurface, 1, 1, id)) {
    held.delete(id);
    texture.release();
  }
});
```

`send` returns false when nothing is using the surface, because nobody is subscribed or the last copy is still running.

For several outputs, pass one stream per tile, with the columns and rows of the canvas. Streams are read left to right, then top to bottom.

## Receiving

Call `acquire` once per display frame. It returns a frame, `null` when there's nothing new, or `'closed'` when the publisher has gone. A frame includes its `pixelFormat`, so pass that to `importSharedTexture`.

```js
const sub = siberia.subscribe('My output'); // null until the stream exists
const frame = siberia.acquire(sub);
if (frame && frame !== 'closed') {
  const imported = sharedTexture.importSharedTexture({
    textureInfo: {
      pixelFormat: frame.pixelFormat,
      codedSize: { width: frame.width, height: frame.height },
      handle: { ioSurface: frame.surface },
    },
    allReferencesReleased: () => siberia.release(sub),
  });
  sharedTexture.sendSharedTexture({ frame: win.webContents.mainFrame, importedSharedTexture: imported })
    .finally(() => imported.release());
}
```

In the renderer, turn it into a WebGPU texture, and release it when done:

```js
sharedTexture.setSharedTextureReceiver(async ({ importedSharedTexture }) => {
  const video = importedSharedTexture.getVideoFrame();
  const texture = device.importExternalTexture({ source: video });
  // draw with texture, then:
  video.close();
  importedSharedTexture.release();
});
```

A subscriber holds one frame at a time, so don't call `acquire` again until `allReferencesReleased` has run.

## Copying frames instead

The binding can also load in a renderer that has no offscreen window, with `sandbox: false` and `contextIsolation: false`, so typed arrays reach it without another copy. This suits a page that already reads its pixels back.

```js
const stream = siberia.publish('My output', 3840, 2160, 2, 'RGBA');
if (siberia.subscribers(stream)) siberia.write(stream, rgbaPixels);

const sub = siberia.subscribe('Their output');
const result = siberia.read(sub, 1920, 1080, rgbaBuffer); // true, null, or 'closed'
```

`read` converts to RGBA, and scales to the size you ask for with nearest-neighbour sampling.

## Other calls

- `sample(sub, frame.surface, width, height, pixels)`: a small RGBA copy of a frame you hold, for when you need a few CPU pixels alongside the GPU frame.
- `list()`: streams on this Mac, as `{ name, pid }`.
- `reportRefresh(sub, timeNs)`: tells the publisher when this display refreshes next, using `now()`'s clock.
- `closePublisher(handle)`, `closeSubscriber(handle)`: call these before quitting.
- `stats()`: send counts, timings and dropped frames.

## CVs

Named control values shared between apps, from [`docs/cv.md`](../../docs/cv.md). Values are copied in and out, because Electron's memory cage won't take an `ArrayBuffer` that points into shared memory. One call per frame moves every value.

Publishing:

- `cvBank(name)`: a handle. Throws if the name is in use.
- `cvProject(bank, project, tag?)`: sets the project and returns the tag used: empty, or `2`, `3` and so on if another bank already has this project open. Clears ready.
- `cvReady(bank)`: the project has fully loaded.
- `cvAdd(bank, { key, label, group, groupType, range, kind, shared, relayed, rate })`: returns the CV's index. `range` is `'unipolar'` or `'bipolar'`, `kind` is `'continuous'`, `'gate'` or `'trigger'`, and `rate` is in Hz. Adding one again with the same details does nothing.
- `cvWriteMany(bank, first, float32Array)`, `cvWrite(bank, index, value)`, `cvEdge(bank, index)`.
- `cvRemove(bank, index)`, `cvShared(bank, index, on)`, `cvWanted(bank, index)`, `cvReaders(bank)`, `cvCloseBank(bank)`.

Reading:

- `cvList()`: banks on this Mac, as `{ name, project, tag, pid, ready }`, without connecting.
- `cvConnect(name)`: a handle, or null if the bank isn't there.
- `cvCatalogue(reader)`: an array of `{ index, key, label, group, groupType, range, kind, shared, relayed, rate }`, with a `generation` property, or `'closed'`.
- `cvGeneration(reader)`: when it differs from the catalogue's, read the catalogue again.
- `cvReadAll(reader, values, sequences?, edges?)`: fills a `Float32Array` and optional `Uint32Array`s by index, and returns how many, or `'closed'`. Unticked and removed CVs read as zero with sequence 0.
- `cvRead(reader, index)`: `{ value, sequence, edges, timeNs }`, null, or `'closed'`.
- `cvFind(reader, key)`, `cvInfo(reader)`, `cvWant(reader, index, on)`, `cvClose(reader)`.
