// Builds and runs build/test_audio outside the agent sandbox (it needs Mach services).
import { spawnSync } from 'node:child_process';
for (const [cmd, args] of [['make', ['build/test_audio']], ['build/test_audio', []]]) {
  const r = spawnSync(cmd, args, { encoding: 'utf8', timeout: 120000 });
  console.log(`$ ${cmd} ${args.join(' ')} -> ${r.status} ${r.signal || ''}`);
  console.log(r.stdout);
  console.log(r.stderr);
  if (r.status !== 0) process.exit(1);
}
