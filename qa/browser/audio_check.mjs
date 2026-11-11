// Runs outside the agent sandbox (Mach registration and CoreAudio need it): the audio tests, then
// the acceptance checks for the audio tool: pub + watch for 60 s, list, play, second publisher tag.
import { spawn, spawnSync } from 'node:child_process';

const run = (cmd, args, opts = {}) => spawnSync(cmd, args, { encoding: 'utf8', ...opts });
const sleep = ms => new Promise(r => setTimeout(r, ms));
const secs = Number(process.env.WATCH_SECS || 60);

const t = run('build/test_audio', [], { timeout: 200000 });
console.log('--- test_audio ---\n' + (t.stdout || '').split('\n').filter(l => !/^\s+(reader|stream)/.test(l)).slice(-30).join('\n') + (t.stderr || ''));

console.log('--- list with nothing running ---\n' + run('build/audio', ['list']).stdout);

const pub = spawn('build/audio', ['pub', 'qa tone', '--tone', '440', '--project', 'QA set', '--secs', String(secs + 8)], { stdio: ['ignore', 'pipe', 'pipe'] });
let pubOut = '';
pub.stdout.on('data', d => (pubOut += d)); pub.stderr.on('data', d => (pubOut += d));
await sleep(1000);
const pub2 = spawn('build/audio', ['pub', 'qa tone 2', '--noise', '--channels', '4', '--project', 'QA set', '--layout', 'Kick,Snare,Hat,Room', '--secs', String(secs + 8)], { stdio: ['ignore', 'pipe', 'pipe'] });
let pub2Out = '';
pub2.stdout.on('data', d => (pub2Out += d)); pub2.stderr.on('data', d => (pub2Out += d));
await sleep(500);

const watch = spawn('build/audio', ['watch', 'qa tone', '--secs', String(secs)], { stdio: ['ignore', 'pipe', 'pipe'] });
let watchOut = '';
watch.stdout.on('data', d => (watchOut += d)); watch.stderr.on('data', d => (watchOut += d));
const watch2 = run('build/audio', ['watch', 'qa tone 2', '--secs', '3']);
console.log('--- watch 4-channel, 3 s ---\n' + watch2.stdout + watch2.stderr);

await sleep(2000);
const playP = spawn('build/audio', ['play', 'qa tone', '--secs', '6'], { stdio: ['ignore', 'pipe', 'pipe'] });
let playOut = '';
playP.stdout.on('data', d => (playOut += d)); playP.stderr.on('data', d => (playOut += d));
await sleep(4000);
console.log('--- list with two publishers, a watcher and a player ---\n' + run('build/audio', ['list']).stdout);
await new Promise(r => playP.on('exit', r));
console.log('--- play ---\n' + playOut);
await new Promise(r => watch.on('exit', r));
const lines = watchOut.trim().split('\n');
console.log('--- watch (first 4, last 6 lines of ' + lines.length + ') ---\n' + [...lines.slice(0, 4), '...', ...lines.slice(-6)].join('\n'));
await sleep(1500);
pub.kill('SIGINT'); pub2.kill('SIGINT');
await sleep(500);
console.log('--- pub output ---\n' + pubOut + pub2Out);
console.log('--- list at the end ---\n' + run('build/audio', ['list']).stdout);
