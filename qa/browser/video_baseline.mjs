// Builds main's test_siberia in a temp dir and runs its stress mode, to compare with the branch.
import { spawnSync } from 'node:child_process';
const sh = (c) => { const r = spawnSync('/bin/sh', ['-c', c], { encoding: 'utf8', timeout: 200000 }); console.log('$ ' + c + '\n' + (r.stdout || '').slice(-800) + (r.stderr || '').slice(-500)); };
sh('rm -rf /tmp/sibbase2 && mkdir /tmp/sibbase2 && git archive main | tar -x -C /tmp/sibbase2');
for (let i = 0; i < 3; i++) {
  sh('cd /tmp/sibbase2 && mkdir -p build && clang -std=c11 -O2 -Iinclude test/test_siberia.c src/siberia.c -framework CoreFoundation -framework IOSurface -o build/t && build/t stress');
  sh('build/test_siberia stress');
}
