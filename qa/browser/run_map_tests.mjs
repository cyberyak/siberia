// Runs the live-bus MAP tests outside the agent sandbox (multicast and shared memory are blocked inside it).
import { spawnSync } from 'node:child_process';
const run = (cmd, args) => {
  const r = spawnSync(cmd, args, { encoding: 'utf8', timeout: 200000 });
  console.log(`$ ${cmd} ${args.join(' ')}\n${r.stdout || ''}${r.stderr || ''}exit ${r.status}`);
  return r.status === 0;
};
let ok = run('make', ['test-busmap']);
ok = run('make', ['build/libsiberia_bus.dylib', 'build/siberia_bus_node.node']) && ok;
ok = run('python3', ['bindings/python/test_map.py']) && ok;
ok = run('node', ['bindings/node/test_map.js', 'build/siberia_bus_node.node']) && ok;
console.log(ok ? 'ALL OK' : 'SOME FAILED');
process.exit(ok ? 0 : 1);
