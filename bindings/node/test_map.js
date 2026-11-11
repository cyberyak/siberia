// Node binding test for MAP owner-side apply and matrix rows (SIB-39): two handles in one process.
// usage: node test_map.js build/siberia_bus_node.node   (run by `make test-bus-node`)
const path = require('path');
const addon = require(path.resolve(process.argv[2] || 'build/siberia_bus_node.node'));
const PORT = 47800 + 200 + (process.pid % 80);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const VIEWER = 512;
const assert = (c, m) => { if (!c) throw new Error('FAIL: ' + m); };
const open = (app, roles) => addon.open({ app, name: app, project: 't', tag: '', port: PORT, clockRank: 0, roles });
const apply = (h, t) => JSON.parse(addon.mapApply(h, t));

async function until(h, fn, ms) {
  const end = Date.now() + ms;
  while (Date.now() < end) {
    while (addon.poll(h, 0)) {}
    const r = fn(); if (r) return r;
    await sleep(2);
  }
  return null;
}

(async () => {
  const owner = open('mo', 0), viewer = open('mv', VIEWER);
  const ido = addon.senderId(owner);
  await until(viewer, () => JSON.parse(addon.peers(viewer)).some((p) => p.sender === ido), 5000);
  assert(addon.mapOwn(owner, 1, 0) === 0, 'owner claims');
  assert(apply(viewer, 'op=add src=channel|s|m|a dst=channel|s|m|b').status === -1, 'a viewer cannot apply');

  // matrix rows: owner publishes, the peer sees them in < 1 s
  const t0 = Date.now();
  const r1 = apply(owner, 'op=add gain=0.5 src=channel|studio|main|in1 dst=channel|studio|main|out2');
  assert(r1.status === 1 && r1.id > 0, 'row applied ' + JSON.stringify(r1));
  assert(apply(owner, 'op=add gain=1 src=channel|studio|main|in2 dst=channel|studio|main|out1').status === 1, 'row 2');
  const seen = await until(viewer, () => { const t = JSON.parse(addon.mapTable(viewer)); return t.count === 2 && t; }, 1000);
  assert(seen, 'viewer sees the rows');
  assert(Date.now() - t0 < 1000, 'seen in ' + (Date.now() - t0) + ' ms');
  const row = seen.mappings.find((m) => m.id === r1.id);
  assert(row && row.src.kind === 4 && row.dst.kind === 4 && row.gain === 0.5 && row.dst.key === 'out2', 'row fields ' + JSON.stringify(row));

  // MAP_SET from the peer: applied and acked (the ACK comes as an event)
  const seq = addon.mapSet(viewer, '', 'op=change gain=0.25 src=channel|studio|main|in1 dst=channel|studio|main|out2');
  assert(seq > 0, 'mapSet seq');
  const ev = await until(owner, () => 0, 1);  // keep the owner polling
  const ack = await (async () => {
    const end = Date.now() + 1000;
    while (Date.now() < end) {
      while (addon.poll(owner, 0)) {}
      let j; while ((j = addon.poll(viewer, 0))) { const e = JSON.parse(j); if (e.type === 'ACK' && e.acked_seq === seq) return e; }
      await sleep(2);
    }
    return null;
  })();
  void ev;
  assert(ack, 'ack event');
  assert(ack.status === 1, 'acked done ' + JSON.stringify(ack));
  const t = await until(viewer, () => { const x = JSON.parse(addon.mapTable(viewer)); return x.mappings.some((m) => m.id === r1.id && m.gain === 0.25) && x; }, 1000);
  assert(t, 'the level change reached the viewer');

  // malformed edits are nacked and change nothing
  const gen = JSON.parse(addon.mapTable(owner)).generation;
  for (const bad of ['op=add gain=99 src=channel|s|m|a dst=channel|s|m|b', 'op=add gain=1 src=channel|s|m|a dst=param|s|m|b',
                     'op=add gain=nan src=param|s|m|a dst=param|s|m|b', 'op=add gain=1 src=channel|s|m| dst=channel|s|m|b', 'op=bogus']) {
    assert(apply(owner, bad).status === 5, 'owner nacks ' + bad);
  }
  const s2 = addon.mapSet(viewer, '', 'op=add gain=99 src=channel|s|m|a dst=channel|s|m|b');
  const nack = await (async () => {
    const end = Date.now() + 1000;
    while (Date.now() < end) {
      while (addon.poll(owner, 0)) {}
      let j; while ((j = addon.poll(viewer, 0))) { const e = JSON.parse(j); if (e.type === 'ACK' && e.acked_seq === s2) return e; }
      await sleep(2);
    }
    return null;
  })();
  assert(nack && nack.status === 5, 'peer edit nacked ' + JSON.stringify(nack));
  const after = JSON.parse(addon.mapTable(owner));
  assert(after.generation === gen && after.count === 2, 'malformed edits changed nothing');

  addon.close(owner); addon.close(viewer);
  console.log('test_map.js: ok');
})().catch((e) => { console.error(e.message); process.exit(1); });
