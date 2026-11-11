// Runs the STATE tests outside the agent sandbox (multicast and shared memory are blocked there).
import { spawnSync } from 'node:child_process';
let failed = 0;
for (const target of ['test-bus-state', 'test-bus', 'test-bus-node']) {
  const r = spawnSync('make', [target, 'BUS_CLOCK_SECONDS=10'], { encoding: 'utf8', timeout: 280000 });
  console.log(`=== make ${target}: exit ${r.status}`);
  console.log((r.stdout || '').split('\n').slice(-40).join('\n'));
  console.log((r.stderr || '').split('\n').slice(-30).join('\n'));
  if (r.status !== 0) failed++;
}
console.log(failed ? `FAILED: ${failed} target(s)` : 'ALL PASSED');
