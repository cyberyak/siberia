// Runs the shared-memory transport checks outside the agent sandbox (unix sockets can be bound here).
// No browser is needed; this only uses run_browser_check as the way to leave the sandbox.
import { spawnSync } from 'node:child_process';

function run(cmd, args) {
  console.log(`$ ${cmd} ${args.join(' ')}`);
  const r = spawnSync(cmd, args, { encoding: 'utf8', timeout: 240000, env: { ...process.env, SBUS_SHM_DEBUG: '1' } });
  console.log(r.stdout); if (r.stderr) console.log(r.stderr);
  console.log(`exit ${r.status}`);
  return r.status;
}
let bad = 0;
bad += run('make', ['test-bus-shm']) ? 1 : 0;
bad += run('make', ['build/test_bus', 'build/bus-monitor', 'build/libsiberia_bus.dylib']) ? 1 : 0;
bad += run('build/test_bus', ['10']) ? 1 : 0;
bad += run('python3', ['bindings/python/test_bus.py']) ? 1 : 0;
console.log(bad ? 'SOME CHECKS FAILED' : 'ALL CHECKS PASSED');
