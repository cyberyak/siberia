// SIB-40: runs the Python UTF-8 bus test (needs UDP multicast, so outside the agent sandbox). No browser needed.
import { spawnSync } from "node:child_process";
for (const t of ["bindings/python/test_utf8.py", "bindings/python/test_bus.py"]) {
  const r = spawnSync("python3", [t], { encoding: "utf8", timeout: 120000 });
  console.log(`== ${t} exit ${r.status}\n${r.stdout}\n${r.stderr}`);
}
