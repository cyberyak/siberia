// Runs outside the agent sandbox (Mach registration and CoreAudio need it): build/audio-bench.
// BENCH_MODE: quick (5 s timer + CoreAudio), run60 (60 s, 128 frames, 4 readers), matrix, soak.
import { spawnSync, spawn } from 'node:child_process';

const mode = process.env.BENCH_MODE || 'quick';
const run = (args, timeout) => {
  const r = spawnSync('build/audio-bench', args, { encoding: 'utf8', timeout });
  console.log(`--- audio-bench ${args.join(' ')} (exit ${r.status}) ---\n${r.stdout}${r.stderr}`);
};
const build = spawnSync('make', ['build/audio-bench'], { encoding: 'utf8' });
if (build.status) { console.log(build.stdout, build.stderr); process.exit(1); }
if (mode === 'quick') {
  run(['run', '--secs', '5', '--clock', 'timer'], 60000);
  run(['run', '--secs', '5'], 60000);
} else if (mode === 'run60') run(['run', '--secs', '60'], 120000);
else if (mode === 'matrix') run(['matrix', '--secs', process.env.CELL_SECS || '10'], 600000);
else if (mode === 'soak') run(['soak', '--secs', process.env.SOAK_SECS || '600'], 900000);
