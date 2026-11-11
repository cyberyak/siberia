import { spawnSync } from 'node:child_process';
const r = spawnSync('make', ['test-bridge'], { encoding: 'utf8', timeout: 120000 });
console.log((r.stdout || '') + (r.stderr || ''));
console.log('exit status', r.status);
