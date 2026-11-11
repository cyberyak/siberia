// Runs `make <target>` (default test-audio) outside the agent sandbox, where Mach services work,
// and prints the output. Usage through run_browser_check; the target comes from MAKE_TARGET.
import { spawnSync } from 'node:child_process';
const target = process.env.MAKE_TARGET || 'test-audio';
const r = spawnSync('make', [target], { encoding: 'utf8', timeout: 240000 });
console.log((r.stdout || '') + (r.stderr || ''));
console.log('exit status', r.status);
