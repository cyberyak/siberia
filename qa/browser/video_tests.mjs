// Runs the Siberia Video native and Python tests outside the agent sandbox (Mach bootstrap is blocked inside it).
import { spawnSync } from 'node:child_process';
let bad = 0;
for (const c of ['make build/test_siberia', 'build/test_siberia', 'make test-python-video']) {
  console.log('$ ' + c);
  const r = spawnSync('/bin/sh', ['-c', c], { encoding: 'utf8', timeout: 200000 });
  console.log((r.stdout || '').slice(-3000) + (r.stderr || '').slice(-1500));
  console.log('exit ' + r.status);
  if (r.status !== 0) bad = 1;
}
process.exit(bad);
