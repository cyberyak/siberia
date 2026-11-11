// Node binding test: a Node master (child process) and a Node follower over loopback multicast.
// usage: node test.js build/siberia_bus_node.node   (run by `make test-bus-node`)
const path = require('path');
const { spawn } = require('child_process');
const addonPath = path.resolve(process.argv[2] || 'build/siberia_bus_node.node');
const addon = require(addonPath);
// The master child must use the follower's port: the follower picks it and passes it down.
const PORT = Number(process.env.SBUS_TEST_PORT) || 47900 + (process.pid % 40);
process.env.SBUS_TEST_PORT = String(PORT);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const cfg = (app, extra) => Object.assign({ app, name: app, project: 't', tag: '', port: PORT, clockRank: 0, roles: 0 }, extra);

async function master() {
  const b = addon.open(cfg('nodemaster', { clockRank: 2, roles: 1 | 8 | 16 }));
  addon.paramAdd(b, 'level', 1, 0, 1, 0);
  addon.clockSet(b, 100, 0, 1, 1);
  addon.ports(b, JSON.stringify({ ports: [{ direction: 'out', kind: 'stream', name: 'main', project: 't', tag: '', status: 'live' }] }), 'Node master · cue 2');
  const end = Date.now() + 10000;
  while (Date.now() < end) { while (addon.poll(b, 0)) {} await sleep(5); }
  addon.close(b);
}

async function follower() {
  const child = spawn(process.execPath, [__filename, addonPath, 'master'], { stdio: 'inherit' });
  const b = addon.open(cfg('nodefollower', { roles: 2 | 4 | 32 }));
  let peer = null;
  for (let i = 0; i < 100 && !peer; i++) {
    while (addon.poll(b, 0)) {}
    peer = JSON.parse(addon.peers(b)).find((p) => p.app === 'nodemaster');
    await sleep(50);
  }
  if (!peer) throw new Error('discovery of the node master failed');
  // PORTS through the wrapper: ports(list) publishes, onPorts(cb) hears the master's list
  const { Bus } = require('./index.js');
  const w = Object.create(Bus.prototype); w.addon = addon; w.handle = b; w._ports = [];
  let heard = null;
  w.onPorts((sender, info) => { heard = { sender, info }; });
  w.ports([{ direction: 'in', kind: 'stream', name: 'main', project: 't' }, { direction: 'out', kind: 'universe', name: 'sACN 1' }], 'Node follower');
  for (let i = 0; i < 60 && !heard; i++) { while (w.poll(0)) {} await sleep(50); }
  if (!heard || heard.sender !== peer.sender) throw new Error('no PORTS from the node master');
  if (heard.info.state !== 'Node master · cue 2' || heard.info.ports[0].kind !== 'stream' || heard.info.ports[0].direction !== 'out') throw new Error('ports content: ' + JSON.stringify(heard));
  const mine = w.peerPorts();
  if (mine.state !== 'Node follower' || mine.ports.length !== 2 || mine.ports[1].kind !== 'universe') throw new Error('own ports: ' + JSON.stringify(mine));
  await sleep(2000);
  const beat = addon.beat(b);
  if (!beat || Math.abs(beat[0] - 100) > 0.01) throw new Error('clock not following: ' + beat);
  if (addon.paramSet(b, peer.sender, 'level', 0.5, 0) < 0) throw new Error('param set failed');
  if (addon.cueGo(b, peer.sender, 'go', 0, 0) < 0) throw new Error('cue failed');
  await sleep(300);
  addon.close(b);
  child.kill();
  console.log('node binding test passed');
}

(process.argv[3] === 'master' ? master() : follower()).catch((e) => { console.error(e); process.exit(1); });
