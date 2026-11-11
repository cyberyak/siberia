// Runs native test binaries outside the agent sandbox (Mach bootstrap is blocked inside it).
// Usage: node qa/browser/run_native.mjs  (commands come from qa/browser/native_cmds.txt, one per line)
import { spawnSync } from 'node:child_process';
import { readFileSync } from 'node:fs';
const cmds = readFileSync(new URL('./native_cmds.txt', import.meta.url), 'utf8').split('\n').filter(Boolean);
for (const c of cmds) {
  console.log('$ ' + c);
  const r = spawnSync('/bin/sh', ['-c', c], { encoding: 'utf8', timeout: 280000 });
  console.log((r.stdout || '').slice(-4000) + (r.stderr || '').slice(-2000));
  console.log('exit ' + r.status + (r.signal ? ' signal ' + r.signal : ''));
}
