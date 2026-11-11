// Node binding test for the Bus STATE message: two handles in one process.
// usage: node test_state.js build/siberia_bus_node.node   (run by `make test-bus-node`)
const path = require('path');
const addon = require(path.resolve(process.argv[2] || 'build/siberia_bus_node.node'));
const PORT = 47800 + 100 + (process.pid % 80);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const cfg = (app) => ({ app, name: app, project: 't', tag: '', port: PORT, clockRank: 0, roles: 0 });
const assert = (c, m) => { if (!c) throw new Error('FAIL: ' + m); };

async function waitState(h, topic, ms) {
  const end = Date.now() + ms;
  while (Date.now() < end) {
    let j;
    while ((j = addon.poll(h, 0))) { const ev = JSON.parse(j); if (ev.type === 'state' && ev.topic === topic) return ev; }
    await sleep(2);
  }
  return null;
}
async function waitPeer(h, id) {
  for (let i = 0; i < 100; i++) {
    while (addon.poll(h, 0)) {}
    if (JSON.parse(addon.peers(h)).some((p) => p.sender === id)) return;
    await sleep(30);
  }
  throw new Error('FAIL: discovery');
}

(async () => {
  const a = addon.open(cfg('nsa')), b = addon.open(cfg('nsb'));
  const ida = addon.senderId(a), idb = addon.senderId(b);
  await waitPeer(a, idb); await waitPeer(b, ida);
  assert(addon.stateSubscribe(b, 'studio.') === 0, 'subscribe');

  const t0 = Date.now();
  assert(addon.statePublish(a, 'studio.health', '{"ok":true,"name":"héllo"}') > 0, 'publish');
  const ev = await waitState(b, 'studio.health', 1000);
  assert(ev, 'state event');
  assert(Date.now() - t0 < 50, 'delivered in ' + (Date.now() - t0) + ' ms');
  assert(ev.sender === ida && JSON.parse(ev.json).name === 'héllo' && typeof ev.ts === 'number', 'event fields ' + JSON.stringify(ev));
  assert(addon.stateGet(b, ida, 'studio.health') === '{"ok":true,"name":"héllo"}', 'stateGet');
  assert(addon.stateGet(b, ida, 'studio.nope') === null, 'stateGet unknown');

  // 20 KB, paged and rebuilt
  const big = JSON.stringify({ log: 'xé\n"q"'.repeat(2500) });
  assert(big.length > 15000 && addon.statePublish(a, 'studio.night', big) > 0, 'publish big');
  const evb = await waitState(b, 'studio.night', 1000);
  assert(evb && evb.json === big, '20 KB rebuilt');

  // refused input
  assert(addon.statePublish(a, 'bad topic', '{}') < 0, 'bad topic');
  assert(addon.statePublish(a, 'x'.repeat(64), '{}') < 0, 'long topic');
  assert(addon.statePublish(a, 'x.y', '') < 0, 'empty payload');
  assert(addon.statePublish(a, 'x.y', 'a'.repeat(65537)) < 0, 'over the cap');

  // late joiner
  const c = addon.open(cfg('nsc'));
  addon.stateSubscribe(c, '');
  const t1 = Date.now();
  const late = await waitState(c, 'studio.health', 1000);
  assert(late && Date.now() - t1 < 1000, 'late joiner got the retained value');
  assert((await waitState(c, 'studio.night', 1000)).json === big, 'late joiner got the paged value');
  addon.close(c); addon.close(a); addon.close(b);
  console.log('node state test passed');
})().catch((e) => { console.error(e); process.exit(1); });
