// Runs the Node binding test outside the agent sandbox (multicast works there).
import { spawnSync } from 'child_process';
const r = spawnSync(process.execPath, ['bindings/node/test.js', 'build/siberia_bus_node.node'], { encoding: 'utf8' });
console.log(r.stdout, r.stderr, 'exit', r.status);
process.exit(r.status === 0 ? 0 : 1);
