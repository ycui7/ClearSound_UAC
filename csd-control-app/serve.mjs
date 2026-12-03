#!/usr/bin/env node
// Pure Node.js HTTP/HTTPS static server + /ws/midi ALSA rawmidi WebSocket bridge.
// Zero Python, zero external npm dependencies.
// Default bind: 0.0.0.0:8765 (accessible from local Tailnet).
// For Web MIDI / WebUSB on non-localhost Tailnet clients, either:
//   1) tailscale serve --bg 8765
//   2) node serve.mjs --cert <cert.pem> --key <key.pem>

import http from "node:http";
import https from "node:https";
import fs from "node:fs";
import path from "node:path";
import crypto from "node:crypto";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));

function parseArgs(argv) {
  const opts = {
    host: process.env.HOST || "0.0.0.0",
    port: Number(process.env.PORT || 8765),
    cert: process.env.TLS_CERT || "",
    key: process.env.TLS_KEY || "",
    midi: process.env.CSD_MIDI_DEV || "",
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--host" && argv[i + 1]) opts.host = argv[++i];
    else if (a === "--port" && argv[i + 1]) opts.port = Number(argv[++i]);
    else if (a === "--cert" && argv[i + 1]) opts.cert = argv[++i];
    else if (a === "--key" && argv[i + 1]) opts.key = argv[++i];
    else if (a === "--midi" && argv[i + 1]) opts.midi = argv[++i];
  }
  return opts;
}

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "application/javascript; charset=utf-8",
  ".mjs": "application/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".svg": "image/svg+xml",
  ".png": "image/png",
};

function findRawMidiDevice(preferred) {
  if (preferred && fs.existsSync(preferred)) return preferred;
  try {
    const entries = fs.readdirSync("/dev/snd").filter((n) => /^midiC\d+D\d+$/.test(n));
    for (const name of entries) {
      const cardMatch = name.match(/^midiC(\d+)D/);
      if (cardMatch) {
        const idPath = `/proc/asound/card${cardMatch[1]}/id`;
        const cardId = fs.existsSync(idPath) ? fs.readFileSync(idPath, "utf8").trim() : "";
        if (/xmos|clearsound|dac/i.test(cardId)) return `/dev/snd/${name}`;
      }
    }
    if (entries.length > 0) return `/dev/snd/${entries[0]}`;
  } catch (_) {}
  return null;
}

// Minimal RFC 6455 WebSocket frame encoder/decoder (binary frames)
function encodeWsFrame(payload, opcode = 0x2) {
  const len = payload.length;
  let hdr;
  if (len < 126) {
    hdr = Buffer.alloc(2);
    hdr[0] = 0x80 | opcode;
    hdr[1] = len;
  } else if (len < 65536) {
    hdr = Buffer.alloc(4);
    hdr[0] = 0x80 | opcode;
    hdr[1] = 126;
    hdr.writeUInt16BE(len, 2);
  } else {
    hdr = Buffer.alloc(10);
    hdr[0] = 0x80 | opcode;
    hdr[1] = 127;
    hdr.writeBigUInt64BE(BigInt(len), 2);
  }
  return Buffer.concat([hdr, payload]);
}

function attachWsMidi(server, preferredMidi) {
  const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  server.on("upgrade", (req, socket) => {
    socket.on("error", () => {});
    if (req.url !== "/ws/midi") {
      socket.destroy();
      return;
    }
    const key = req.headers["sec-websocket-key"];
    if (!key) {
      socket.destroy();
      return;
    }
    const accept = crypto.createHash("sha1").update(key + WS_GUID).digest("base64");
    socket.write(
      "HTTP/1.1 101 Switching Protocols\r\n" +
        "Upgrade: websocket\r\n" +
        "Connection: Upgrade\r\n" +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`
    );

    const devPath = findRawMidiDevice(preferredMidi);
    if (!devPath) {
      const msg = Buffer.from(JSON.stringify({ error: "No ALSA rawmidi device found in /dev/snd/midiC*D*" }));
      socket.write(encodeWsFrame(msg, 0x1));
      socket.end();
      return;
    }

    let fd = null;
    let readStream = null;
    try {
      fd = fs.openSync(devPath, "r+");
      readStream = fs.createReadStream(devPath, { fd, autoClose: false, highWaterMark: 4096 });
      const hello = Buffer.from(JSON.stringify({ connected: true, device: devPath }));
      socket.write(encodeWsFrame(hello, 0x1));
      readStream.on("data", (chunk) => {
        if (!socket.destroyed) socket.write(encodeWsFrame(chunk, 0x2));
      });
      readStream.on("error", () => {});
    } catch (err) {
      const msg = Buffer.from(JSON.stringify({ error: `Failed to open ${devPath}: ${err.message}` }));
      socket.write(encodeWsFrame(msg, 0x1));
      socket.end();
      return;
    }

    let rxBuf = Buffer.alloc(0);
    socket.on("data", (chunk) => {
      rxBuf = Buffer.concat([rxBuf, chunk]);
      while (rxBuf.length >= 2) {
        const opcode = rxBuf[0] & 0x0f;
        const masked = (rxBuf[1] & 0x80) !== 0;
        let len = rxBuf[1] & 0x7f;
        let offset = 2;
        if (len === 126) {
          if (rxBuf.length < 4) return;
          len = rxBuf.readUInt16BE(2);
          offset = 4;
        } else if (len === 127) {
          if (rxBuf.length < 10) return;
          len = Number(rxBuf.readBigUInt64BE(2));
          offset = 10;
        }
        const maskLen = masked ? 4 : 0;
        if (rxBuf.length < offset + maskLen + len) return;
        const mask = masked ? rxBuf.subarray(offset, offset + 4) : null;
        const payload = Buffer.from(rxBuf.subarray(offset + maskLen, offset + maskLen + len));
        if (mask) {
          for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
        }
        rxBuf = rxBuf.subarray(offset + maskLen + len);
        if (opcode === 0x8) {
          socket.end();
          return;
        }
        if (opcode === 0x9) {
          socket.write(encodeWsFrame(payload, 0xA));
          continue;
        }
        if ((opcode === 0x2 || opcode === 0x1) && fd !== null) {
          try {
            fs.writeSync(fd, payload);
          } catch (_) {}
        }
      }
    });

    const cleanup = () => {
      try { if (readStream) readStream.destroy(); } catch (_) {}
      try { if (fd !== null) fs.closeSync(fd); } catch (_) {}
      fd = null;
    };
    socket.on("close", cleanup);
    socket.on("error", cleanup);
  });
}

function handleRequest(req, res) {
  const urlPath = (req.url || "/").split("?")[0];
  if (urlPath === "/api/midi-devices") {
    const dev = findRawMidiDevice(opts.midi);
    res.writeHead(200, { "Content-Type": "application/json" });
    res.end(JSON.stringify({ device: dev }));
    return;
  }
  const rel = urlPath === "/" ? "index.html" : urlPath.replace(/^\/+/, "");
  const full = path.resolve(__dirname, rel);
  if (!full.startsWith(__dirname) || !fs.existsSync(full) || fs.statSync(full).isDirectory()) {
    res.writeHead(404);
    res.end("Not found");
    return;
  }
  const ext = path.extname(full);
  res.writeHead(200, { "Content-Type": MIME[ext] || "application/octet-stream" });
  fs.createReadStream(full).pipe(res);
}

const opts = parseArgs(process.argv.slice(2));
const useTls = Boolean(opts.cert && opts.key);
const server = useTls
  ? https.createServer({ cert: fs.readFileSync(opts.cert), key: fs.readFileSync(opts.key) }, handleRequest)
  : http.createServer(handleRequest);

attachWsMidi(server, opts.midi);

server.listen(opts.port, opts.host, () => {
  const proto = useTls ? "https" : "http";
  console.log(`ClearSound DAC Control App listening on ${proto}://${opts.host}:${opts.port}/`);
  if (!useTls) {
    console.log(`  Local:   http://localhost:${opts.port}/ (Web MIDI / WebUSB enabled)`);
    console.log(`  Tailnet: use 'tailscale serve --bg ${opts.port}' or --cert/--key for remote Web MIDI,`);
    console.log(`           or select 'Server MIDI' transport in the app to bridge to host rawmidi.`);
  }
});
