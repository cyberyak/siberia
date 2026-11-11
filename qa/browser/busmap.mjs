// Runs the live-bus MAP test outside the agent sandbox (multicast and shm are blocked there).
import { spawnSync } from "node:child_process";
const r = spawnSync("make", ["test-busmap"], { encoding: "utf8", timeout: 120000 });
console.log(r.stdout);
console.log(r.stderr);
console.log("exit", r.status);
