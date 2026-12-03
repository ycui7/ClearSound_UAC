// Server-side MIDI bridge transport over WebSocket (/ws/midi).
// Used when accessing the app remotely over Tailnet while the DAC is plugged
// into the host running serve.mjs.

export class ServerWsMidiTransport {
  constructor(ws, deviceName) {
    this._ws = ws;
    this._device = deviceName || "host-rawmidi";
    this._queue = [];
    this._waiters = [];
    this._closed = false;

    this._ws.binaryType = "arraybuffer";
    this._ws.onmessage = (ev) => {
      if (typeof ev.data === "string") return;
      const bytes = new Uint8Array(ev.data);
      if (bytes.length > 0) {
        this._queue.push(bytes);
        this._wake();
      }
    };
    this._ws.onclose = () => {
      this._closed = true;
      this._wake();
    };
  }

  static async open({ url } = {}) {
    const wsProto = location.protocol === "https:" ? "wss:" : "ws:";
    const target = url || `${wsProto}//${location.host}/ws/midi`;
    const ws = new WebSocket(target);
    ws.binaryType = "arraybuffer";

    const hello = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error("Server MIDI bridge timeout")), 4000);
      ws.onopen = () => {};
      ws.onerror = () => {
        clearTimeout(timer);
        reject(new Error("WebSocket connection to /ws/midi failed"));
      };
      ws.onmessage = (ev) => {
        clearTimeout(timer);
        if (typeof ev.data === "string") {
          try {
            const msg = JSON.parse(ev.data);
            if (msg.error) reject(new Error(msg.error));
            else resolve(msg);
          } catch (e) {
            reject(e);
          }
        } else {
          resolve({ connected: true, device: "host-rawmidi" });
        }
      };
    });

    return new ServerWsMidiTransport(ws, hello.device);
  }

  describe() {
    return `Server MIDI (${this._device})`;
  }

  async send(bytes) {
    if (this._closed || this._ws.readyState !== WebSocket.OPEN) {
      throw new Error("Server MIDI bridge disconnected");
    }
    this._ws.send(bytes);
  }

  async recv(_maxBytes, timeoutSec) {
    if (this._queue.length) return this._queue.shift();
    if (timeoutSec <= 0 || this._closed) return new Uint8Array(0);
    await new Promise((resolve) => {
      let done = false;
      const timer = setTimeout(() => {
        if (done) return;
        done = true;
        const i = this._waiters.indexOf(finish);
        if (i >= 0) this._waiters.splice(i, 1);
        resolve(false);
      }, timeoutSec * 1000);
      const finish = () => {
        if (done) return;
        done = true;
        clearTimeout(timer);
        resolve(true);
      };
      this._waiters.push(finish);
      if (this._queue.length) finish();
    });
    return this._queue.length ? this._queue.shift() : new Uint8Array(0);
  }

  _wake() {
    const w = this._waiters.shift();
    if (w) w();
  }

  async close() {
    this._closed = true;
    try { this._ws.close(); } catch (_) {}
    this._wake();
  }
}
