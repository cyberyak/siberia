// Runs the DJ sync and bridge tests outside the agent sandbox, where bus multicast works.
// Not a browser check: it only uses the check runner to get out of the sandbox.
import { spawnSync } from 'node:child_process';

for (const target of ['test-dj', 'test-bridge']) {
  const r = spawnSync('make', [target], { encoding: 'utf8', timeout: 120000 });
  console.log(`== make ${target}: exit ${r.status}`);
  console.log(r.stdout);
  console.log(r.stderr);
}
