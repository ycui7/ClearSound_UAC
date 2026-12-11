// In-browser / Node-testable SCPI v2 Mock Device for ClearSound DAC.
// Implements the exact SCPI v2 command set, chunked EQ kernel upload/readback,
// FGEN state, DAC status/filter/THD/crosstalk, persistence, and mixer gains.

import {
  buildSysex,
  parseSysex,
  encodeB64,
  decodeB64Strict,
  SYSEX_START,
  SYSEX_END,
} from "./csd-proto.js";

const RATE_MAX_TAPS = (fs) => {
  if (fs <= 48000) return 2048;
  if (fs <= 96000) return 768;
  return 192;
};

export class MockDeviceV2 {
  constructor() {
    this.errors = [];
    this.inHz = 48000;
    this.mClk = 49152000;
    this.divide = 4;
    this.numBits = 32;
    this.dsdMode = 0;

    this.srcEn = 1;
    this.eqEn = 0;
    this.eqTaps = 1;
    this.eqCoeffs = new Int32Array([0x40000000]);
    this.eqStage = new Map();

    this.muted = 0;
    this.hostVolL = 0;
    this.hostVolR = 0;
    this.btnDb8 = 0;
    this.trimL = 0;
    this.trimR = 0;
    this.filter = "HYBRID"; // LINEAR | HYBRID
    this.osf = 1;
    this.thdEn = 1;
    this.xtalkEn = 1;
    this.thdC2 = [0, 0];
    this.thdC3 = [0, 0];
    this.xtalkScale = [0, 0];

    this.mixUsb = 32768;
    this.mixFgen = 32768;
    this.pwState = "ACTIVE";
    this.pwTimeout = 300;

    this.persist = {
      trimL: 0,
      trimR: 0,
      pwTimeout: 300,
      seq: 1,
      bootCount: 1,
      saveCount: 1,
    };

    this.fgen = {
      mode: 0,
      fs: 48000,
      faQ8: 256,
      fbQ8: 256,
      amp: 0x40000000,
      domain: 0,
      tones: 2,
      cmd: 0,
      adopted: 0,
    };
  }

  handleCommand(line) {
    const cmd = line.trim();
    const u = cmd.toUpperCase();

    if (u === "*IDN?") return "SpecialtyCircuits,ClearSoundDAC,CSD-SIM-0001,2026.11.30-sim";
    if (u === "*OPC?") return "1";
    if (u === "*CLS") { this.errors = []; return null; }
    if (u === "SYSTEM:FIRMWARE?" || u === "SYST:FIRM?") return "SpecialtyCircuits,ClearSoundDAC,CSD-SIM-0001,2026.11.30-sim";
    if (u === "DIAG:IDENTITY:SERIAL?") return "CSD-SIM-0001";
    if (u === "DIAG:IDENTITY:SOURCE?") return "FLASH";

    if (u === "SYSTEM:ERROR:COUNT?" || u === "SYST:ERR:COUN?") return String(this.errors.length);
    if (u === "SYSTEM:ERROR?" || u === "SYST:ERR?" || u === "SYSTEM:ERROR:NEXT?") {
      return this.errors.length ? this.errors.shift() : '0,"No error"';
    }

    // DAC Mute / Filter / Clock
    if (u === "DAC:MUTE?") return `${this.muted},0`;
    if (u.startsWith("DAC:MUTE ")) { this.muted = Number(cmd.split(/\s+/)[1]) ? 1 : 0; return null; }
    if (u === "DAC:MUTE:TOGGLE") { this.muted = this.muted ? 0 : 1; return null; }
    if (u === "DAC:FILTER?") return this.filter;
    if (u.startsWith("DAC:FILTER ")) {
      const arg = cmd.split(/\s+/)[1].toUpperCase();
      if (arg === "LIN" || arg === "LINEAR") this.filter = "LINEAR";
      else if (arg === "HYB" || arg === "HYBRID") this.filter = "HYBRID";
      else this.errors.push('-224,"Illegal parameter value"');
      return null;
    }
    if (u === "DAC:CLOCK?" || u === "DIAG:SRC:DIVIDER?") {
      const outHz = this.srcEn ? 384000 : this.inHz;
      return `${outHz},${this.mClk},${this.divide},${this.numBits},${this.dsdMode},${outHz},${this.mClk},1`;
    }

    // DAC Volume / Button / Offset
    if (u === "DAC:VOLUME:STATUS?") {
      return `${this.muted},${this.hostVolL},${this.hostVolR},${this.btnDb8},0,0,0`;
    }
    if (u === "DAC:VOLUME:LEVEL?") return `${this.hostVolL},${this.hostVolR},${this.btnDb8},0`;
    if (u.startsWith("DAC:VOLUME:LEVEL ")) {
      const [a, dl] = cmd.slice(17).split(",").map(Number);
      this.hostVolL = (a + dl) * 256;
      this.hostVolR = this.hostVolL;
      return null;
    }
    if (u.startsWith("DAC:VOLUME:BUTTON ")) {
      const arg = cmd.slice(18).trim().toUpperCase();
      if (arg === "UP") this.btnDb8 = Math.min(0, this.btnDb8 + 256);
      else if (arg === "DOWN") this.btnDb8 = Math.max(-64 * 256, this.btnDb8 - 256);
      else if (arg === "RESET") this.btnDb8 = 0;
      else this.btnDb8 = Math.max(-64 * 256, Math.min(0, Number(arg) * 256));
      return null;
    }
    if (u === "DAC:VOLUME:OFFSET?" || u === "VOLUME:TRIM?") return `${this.trimL},${this.trimR}`;
    if (u.startsWith("DAC:VOLUME:OFFSET:LEFT ")) { this.trimL = Number(cmd.split(/\s+/)[1]); return null; }
    if (u.startsWith("DAC:VOLUME:OFFSET:RIGHT ")) { this.trimR = Number(cmd.split(/\s+/)[1]); return null; }

    // THD & Crosstalk
    if (u === "DAC:THD:STATE?") return `${this.thdEn},0`;
    if (u.startsWith("DAC:THD:STATE ")) { this.thdEn = Number(cmd.split(/\s+/)[1]) ? 1 : 0; return null; }
    if (u === "DAC:THD:C2?") return `${this.thdC2[0]},${this.thdC2[1]}`;
    if (u.startsWith("DAC:THD:C2 ")) { this.thdC2 = cmd.slice(11).split(",").map(Number); return null; }
    if (u === "DAC:THD:C3?") return `${this.thdC3[0]},${this.thdC3[1]}`;
    if (u.startsWith("DAC:THD:C3 ")) { this.thdC3 = cmd.slice(11).split(",").map(Number); return null; }
    if (u === "DAC:XTALK:STATE?") return `${this.xtalkEn},0`;
    if (u.startsWith("DAC:XTALK:STATE ")) { this.xtalkEn = Number(cmd.split(/\s+/)[1]) ? 1 : 0; return null; }
    if (u === "DAC:XTALK:SCALE?") return `${this.xtalkScale[0]},${this.xtalkScale[1]}`;
    if (u.startsWith("DAC:XTALK:SCALE ")) { this.xtalkScale = cmd.slice(16).split(",").map(Number); return null; }

    // SRC
    if (u === "SRC:STATE?") {
      const outHz = this.srcEn ? 384000 : this.inHz;
      const ratio = Math.round(outHz / this.inHz);
      return `${this.srcEn},${this.srcEn},${this.inHz},${outHz},${ratio},1024,128`;
    }
    if (u.startsWith("SRC:STATE ")) {
      this.srcEn = Number(cmd.split(/\s+/)[1]) ? 1 : 0;
      this.osf = this.srcEn;
      return null;
    }
    if (u === "SRC:WIRERATE?") return `${this.inHz},${this.srcEn ? 384000 : this.inHz}`;

    // EQ
    if (u === "EQ:STATE?") return `${this.eqEn},0`;
    if (u.startsWith("EQ:STATE ")) {
      this.eqEn = Number(cmd.split(/\s+/)[1]) ? 1 : 0;
      if (!this.eqEn) { this.eqTaps = 1; this.eqCoeffs = new Int32Array([0x40000000]); }
      return null;
    }
    if (u === "EQ:LENGTH?") return `${this.eqTaps},0`;
    if (u === "EQ:DELAY?") return `${Math.floor((this.eqTaps - 1) / 2)},0`;
    if (u.startsWith("EQ:KERNEL:MAX?")) {
      const arg = cmd.slice(14).trim();
      const hz = arg ? Number(arg) : this.inHz;
      const max = RATE_MAX_TAPS(hz);
      return `rate_hz=${hz},fir_taps=${max},fir_coeffs=${max}`;
    }
    if (u.startsWith("EQ:KERNEL:LOAD ")) {
      const rest = cmd.slice(15).trim();
      const m = rest.match(/^(\d+),(\d+),(\d+),"([^"]+)"$/);
      if (!m) { this.errors.push('-224,"Bad chunk"'); return null; }
      const total = Number(m[1]), offset = Number(m[2]), count = Number(m[3]);
      if (total > RATE_MAX_TAPS(this.inHz)) { this.errors.push('-224,"Exceeds rate limit"'); return null; }
      const raw = decodeB64Strict(m[4]);
      const dv = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
      for (let i = 0; i < count; i++) this.eqStage.set(offset + i, dv.getInt32(i * 4, true));
      if (offset + count === total) {
        const arr = new Int32Array(total);
        for (let i = 0; i < total; i++) arr[i] = this.eqStage.get(i) ?? 0;
        this.eqTaps = total;
        this.eqCoeffs = arr;
        this.eqStage.clear();
      }
      return null;
    }
    if (u.startsWith("EQ:KERNEL:READ?")) {
      const [off, cnt] = cmd.slice(15).trim().split(",").map(Number);
      const buf = new Uint8Array(cnt * 4);
      const dv = new DataView(buf.buffer);
      for (let i = 0; i < cnt; i++) dv.setInt32(i * 4, this.eqCoeffs[off + i] ?? 0, true);
      return `${this.eqTaps},${off},${cnt},${encodeB64(buf)}`;
    }

    // MIX & AMP & PERSIST
    if (u === "MIX:GAIN?") return `${this.mixUsb},${this.mixFgen}`;
    if (u.startsWith("MIX:GAIN:USB ")) { this.mixUsb = Number(cmd.split(/\s+/)[1]); return null; }
    if (u.startsWith("MIX:GAIN:FGEN ")) { this.mixFgen = Number(cmd.split(/\s+/)[1]); return null; }
    if (u === "AMP:POWER:STATE?") return this.pwState;
    if (u === "AMP:POWER:TIMEOUT?" || u === "POWER:TIMEOUT?") return String(this.pwTimeout);
    if (u.startsWith("AMP:POWER:TIMEOUT ") || u.startsWith("POWER:TIMEOUT ")) {
      this.pwTimeout = Number(cmd.split(/\s+/)[1]);
      return null;
    }
    if (u === "SYSTEM:PERSIST?" || u === "VOLUME:TRIM:STATUS?") {
      return `4096,1,1,${this.persist.seq},0,${this.persist.bootCount},${this.persist.saveCount},0,0,0,0`;
    }
    if (u === "SYSTEM:PERSIST:SAVE" || u === "PERSISTENCE:SAVE" || u === "VOLUME:TRIM:SAVE") {
      this.persist.trimL = this.trimL;
      this.persist.trimR = this.trimR;
      this.persist.pwTimeout = this.pwTimeout;
      this.persist.seq++;
      this.persist.saveCount++;
      return u.endsWith("?") ? "1" : null;
    }
    if (u === "SYSTEM:PERSIST:LOAD" || u === "VOLUME:TRIM:LOAD") {
      this.trimL = this.persist.trimL;
      this.trimR = this.persist.trimR;
      this.pwTimeout = this.persist.pwTimeout;
      return null;
    }
    if (u === "SYSTEM:PERSIST:RESET" || u === "VOLUME:TRIM:RESET") {
      this.trimL = 0; this.trimR = 0; this.pwTimeout = 300;
      this.persist.trimL = 0; this.persist.trimR = 0; this.persist.pwTimeout = 300;
      this.persist.seq++;
      return null;
    }

    // FGEN
    if (u === "FGEN:STATE?") {
      const f = this.fgen;
      return `${f.mode},${f.fs},${f.faQ8},${f.fbQ8},${f.amp},${f.domain},${f.tones},${f.cmd},${f.adopted}`;
    }
    if (u === "FGEN:OFF" || u === "FGEN:STATE 0") {
      this.fgen.mode = 0; this.fgen.cmd++; this.fgen.adopted = this.fgen.cmd;
      return null;
    }
    if (u.startsWith("FGEN:SINE ") || u.startsWith("FGEN:SQUARE ")) {
      const isSq = u.startsWith("FGEN:SQUARE ");
      const [fs, mhz, amp] = cmd.slice(isSq ? 12 : 10).split(",").map(Number);
      this.fgen.mode = isSq ? 2 : 1;
      this.fgen.fs = fs;
      this.fgen.faQ8 = Math.round((mhz / 1000) * 256);
      this.fgen.fbQ8 = this.fgen.faQ8;
      this.fgen.amp = amp;
      this.fgen.cmd++; this.fgen.adopted = this.fgen.cmd;
      return null;
    }
    if (u.startsWith("FGEN:SWEEP ")) {
      const parts = cmd.slice(11).split(",");
      this.fgen.mode = 3;
      this.fgen.fs = Number(parts[0]);
      this.fgen.faQ8 = Math.round((Number(parts[1]) / 1000) * 256);
      this.fgen.fbQ8 = Math.round((Number(parts[2]) / 1000) * 256);
      this.fgen.domain = parts[3].trim().toUpperCase() === "LOG" ? 1 : 0;
      this.fgen.amp = Number(parts[4]);
      this.fgen.cmd++; this.fgen.adopted = this.fgen.cmd;
      return null;
    }
    if (u.startsWith("FGEN:NOISE ") || u.startsWith("FGEN:DC ")) {
      const isDc = u.startsWith("FGEN:DC ");
      const [fs, amp] = cmd.slice(isDc ? 8 : 11).split(",").map(Number);
      this.fgen.mode = isDc ? 6 : 5;
      this.fgen.fs = fs; this.fgen.amp = amp;
      this.fgen.cmd++; this.fgen.adopted = this.fgen.cmd;
      return null;
    }
    if (u.startsWith("FGEN:TONES ")) {
      const parts = cmd.slice(11).split(",").map(Number);
      this.fgen.mode = 4;
      this.fgen.fs = parts[0]; this.fgen.amp = parts[1]; this.fgen.tones = parts[3];
      this.fgen.cmd++; this.fgen.adopted = this.fgen.cmd;
      return null;
    }

    if (u === "SYSTEM:SAVE") {
      this._saved = [this.eqEn ? 1 : 0, this.srcEn ? 1 : 0, 1];
      return null;
    }
    if (u === "SYSTEM:SAVE?") {
      const s = this._saved || [0, 0, 0];
      return `${s[0]},${s[1]},${s[2]}`;
    }
    if (u === "SYSTEM:RESET") {
      this._saved = [0, 0, 0];
      return null;
    }
    if (u.startsWith("EQ:FILTER:") || u.startsWith("FUNCTION ") ||
        u.startsWith("FREQUENCY ") || u.startsWith("VOLTAGE") || u.startsWith("OUTPUT ")) {
      if (u.startsWith("OUTPUT OFF")) this.fgen.mode = 0;
      else if (u.startsWith("OUTPUT ON")) this.fgen.mode = 1;
      return null;
    }
    this.errors.push(`-113,"Undefined header: ${cmd}"`);
    return null;
  }
}

export class MockTransportV2 {
  constructor(device = new MockDeviceV2()) {
    this.device = device;
    this._rxQueue = [];
  }

  static async open() {
    return new MockTransportV2();
  }

  describe() {
    return "Mock Simulator (SCPI v2)";
  }

  async send(bytes) {
    // Expect a full SysEx message F0 ... F7
    if (bytes[0] !== SYSEX_START || bytes[bytes.length - 1] !== SYSEX_END) return;
    const text = parseSysex(bytes);
    const reply = this.device.handleCommand(text);
    if (reply !== null && reply !== undefined) {
      this._rxQueue.push(buildSysex(reply));
    }
  }

  async recv(_maxBytes, _timeoutSec) {
    if (this._rxQueue.length) return this._rxQueue.shift();
    return new Uint8Array(0);
  }

  async close() {}
}
