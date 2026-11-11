// SIB-17 check, run outside the sandbox (multicast works there): builds the bus, runs the C test (PORTS codec,
// paging, JSON, two peers, late joiner), the Python and Node binding tests, and bus-monitor against two peers.
import { spawnSync, spawn } from 'node:child_process';
import path from 'node:path';

const run = (cmd, args, timeout = 240000) => {
  const r = spawnSync(cmd, args, { encoding: 'utf8', timeout });
  console.log(`$ ${cmd} ${args.join(' ')}\n${(r.stdout || '') + (r.stderr || '')}exit ${r.status}\n`);
  return r.status;
};
const nodeInclude = path.join(path.dirname(path.dirname(process.execPath)), 'include', 'node');

run('make', ['build/test_bus', 'build/bus-monitor', 'build/libsiberia_bus.dylib']);
run('build/test_bus', ['3']);
run('python3', ['bindings/python/test_bus.py']);
run('make', ['-B', `NODE_INCLUDE=${nodeInclude}`, 'test-bus-node']);

// bus-monitor with two peers: it must say who reads whose stream, within a second of a change.
const peers = `
import sys, time
sys.path.insert(0, 'bindings/python')
from siberia_bus import Bus
a = Bus('vrs', 'VRS', 'Night set')
b = Bus('lights', 'Lights', 'Night set')
a.ports([{'direction': 'out', 'kind': 'stream', 'name': 'main', 'project': 'Night set'}], 'Night set · cue 12')
b.ports([{'direction': 'in', 'kind': 'stream', 'name': 'main', 'project': 'Night set'}, {'direction': 'out', 'kind': 'universe', 'name': 'sACN 1'}], 'Show B')
end = time.time() + 6
changed = False
while time.time() < end:
    list(a.events(20)); list(b.events(20))
    if not changed and time.time() > end - 3.5:
        b.ports([{'direction': 'in', 'kind': 'stream', 'name': 'main', 'project': 'Night set', 'status': 'stale'}, {'direction': 'out', 'kind': 'universe', 'name': 'sACN 1'}], 'Show B')
        changed = True
a.close(); b.close()
`;
const child = spawn('python3', ['-c', peers], { stdio: 'inherit' });
await new Promise((r) => setTimeout(r, 500));
run('build/bus-monitor', ['--once', '5']);
child.kill();
