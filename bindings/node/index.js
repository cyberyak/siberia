// Friendly wrapper over the N-API addon (build/siberia_bus_node.node): events and peers as objects,
// and the PORTS state message (docs/bus-spec.md): bus.ports(list, state), bus.onPorts(cb), bus.peerPorts(senderHex).
//   const { Bus } = require('./index.js');
//   const bus = new Bus(addonPath, { app: 'lights', name: 'Lights', roles: 128 });
//   bus.ports([{ direction: 'in', kind: 'stream', name: 'main', project: 'Night set', status: 'live' }], 'Night set · cue 12');
//   bus.onPorts((sender, info) => console.log(sender, info.state, info.ports));
//   setInterval(() => bus.poll(0), 10);   // events, and so onPorts callbacks, come out of poll()
'use strict';

class Bus {
  constructor(addonPath, cfg) {
    this.addon = typeof addonPath === 'string' ? require(addonPath) : addonPath;
    this.handle = this.addon.open(cfg);
    this._ports = [];
  }
  get senderId() { return this.addon.senderId(this.handle); }
  peers() { return JSON.parse(this.addon.peers(this.handle)); }
  /** Next event as an object (spec JSON form) or null. A PORTS event calls the onPorts callbacks first. */
  poll(timeoutMs = 0) {
    const js = this.addon.poll(this.handle, timeoutMs);
    if (!js) return null;
    const ev = JSON.parse(js);
    if (ev.type === 'PORTS' && this._ports.length) {
      const info = this.peerPorts(ev.from);
      if (info) for (const cb of this._ports) cb(ev.from, info);
    }
    return ev;
  }
  /** Publish this app's ports. Each entry: { direction: 'in'|'out', kind, name, project?, tag?, status? }.
   *  kind is stream|bank|param|display|universe|audio|midi|osc|camera|other (or a number); status live|stale|missing. */
  ports(list, state = '') {
    const body = list.map((p) => ({ project: '', tag: '', status: 'live', ...p }));
    return this.addon.ports(this.handle, JSON.stringify({ ports: body }), state);
  }
  /** Called with (senderHex, { generation, state, ports }) when a peer's complete list arrives. */
  onPorts(cb) { this._ports.push(cb); }
  /** A peer's last complete list: { generation, state, ports: [...] }, or null. Without an id: this app's own. */
  peerPorts(senderHex = '0') {
    const js = this.addon.peerPorts(this.handle, senderHex);
    if (!js) return null;
    const o = JSON.parse(js);
    return { generation: o.generation, state: o.state, ports: o.ports };
  }
  close() { this.addon.close(this.handle); }
}

module.exports = { Bus };
