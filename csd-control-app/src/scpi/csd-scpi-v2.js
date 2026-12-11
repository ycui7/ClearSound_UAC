// Serialized SCPI v2 client over MIDI SysEx.
// Handles command queueing, silent-set error checking, chunked EQ kernel upload/readback,
// and full DAC telemetry snapshots.

import {
  buildSysex,
  parseSysex,
  encodeB64,
  decodeB64Strict,
  SYSEX_START,
  SYSEX_END,
} from "./csd-proto.js";

export class ScpiV2Client {
  constructor(transport, { onLog = null } = {}) {
    this.transport = transport;
    this.onLog = onLog;
    this._queue = Promise.resolve();
  }

  _log(dir, text) {
    if (this.onLog) this.onLog(dir, text);
  }

  _enqueue(fn) {
    const p = this._queue.then(fn, fn);
    this._queue = p.catch(() => {});
    return p;
  }

  async _readSysEx(timeoutSec = 2.0) {
    const buf = [];
    let inSysex = false;
    const deadline = Date.now() + timeoutSec * 1000;
    while (Date.now() < deadline) {
      const rem = Math.max(0.05, (deadline - Date.now()) / 1000);
      const chunk = await this.transport.recv(512, rem);
      if (!chunk || chunk.length === 0) break;
      for (const b of chunk) {
        if (b === SYSEX_START) {
          buf.length = 0;
          buf.push(b);
          inSysex = true;
        } else if (inSysex) {
          buf.push(b);
          if (b === SYSEX_END) {
            return parseSysex(Uint8Array.from(buf));
          }
        }
      }
    }
    throw new Error("SCPI reply timeout");
  }

  async query(cmd, timeoutSec = 2.0) {
    return this._enqueue(async () => {
      this._log("tx", cmd);
      await this.transport.send(buildSysex(cmd));
      const reply = await this._readSysEx(timeoutSec);
      this._log("rx", reply);
      return reply;
    });
  }

  async command(cmd, { checkErrors = true } = {}) {
    return this._enqueue(async () => {
      this._log("tx", cmd);
      await this.transport.send(buildSysex(cmd));
      if (!checkErrors) return;
      await this.transport.send(buildSysex("SYSTem:ERRor:COUNt?"));
      const cntStr = await this._readSysEx(1.5);
      const cnt = Number(cntStr.trim());
      if (cnt > 0) {
        await this.transport.send(buildSysex("SYSTem:ERRor?"));
        const err = await this._readSysEx(1.5);
        this._log("er", err);
        throw new Error(`SCPI error: ${err}`);
      }
    });
  }

  async uploadEqKernel(int32Coeffs, { chunkTaps = 256, onProgress = null } = {}) {
    const total = int32Coeffs.length;
    for (let off = 0; off < total; off += chunkTaps) {
      const cnt = Math.min(chunkTaps, total - off);
      const bytes = new Uint8Array(cnt * 4);
      const dv = new DataView(bytes.buffer);
      for (let i = 0; i < cnt; i++) dv.setInt32(i * 4, int32Coeffs[off + i], true);
      const b64 = encodeB64(bytes);
      await this.command(`EQ:KERnel:LOAD ${total},${off},${cnt},"${b64}"`);
      if (onProgress) onProgress(off + cnt, total);
    }
  }

  async readEqKernel(totalTaps, { chunkTaps = 256 } = {}) {
    const out = new Int32Array(totalTaps);
    for (let off = 0; off < totalTaps; off += chunkTaps) {
      const cnt = Math.min(chunkTaps, totalTaps - off);
      const reply = await this.query(`EQ:KERnel:READ? ${off},${cnt}`);
      const parts = reply.split(",");
      const raw = decodeB64Strict(parts[3]);
      const dv = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
      for (let i = 0; i < cnt; i++) out[off + i] = dv.getInt32(i * 4, true);
    }
    return out;
  }

  async applyEqFilter({ preampDb = 0, bands = [], phase = "linear", fs = -1 } = {}) {
    await this.command("EQ:FILTer:CLEar");
    if (Number.isFinite(preampDb) && Math.abs(preampDb) > 1e-4) {
      await this.command(`EQ:FILTer:ADD "Preamp: ${preampDb.toFixed(1)} dB"`);
    }
    const typeMap = {
      peaking: "PK",
      lowshelf: "LSC",
      highshelf: "HSC",
      lowpass: "LP",
      highpass: "HP",
      notch: "NO",
      bandpass: "BP",
    };
    let idx = 1;
    for (const b of bands) {
      if (b.enabled === false) continue;
      const t = typeMap[b.type] || "PK";
      const fc = Math.max(10, Math.min(192000, Number(b.freq) || 1000));
      const g = Number(b.gainDb) || 0;
      const q = Math.max(0.05, Math.min(100, Number(b.q) || 0.707));
      await this.command(
        `EQ:FILTer:ADD "Filter ${idx}: ON ${t} Fc ${fc.toFixed(1)} Hz Gain ${g.toFixed(1)} dB Q ${q.toFixed(3)}"`
      );
      idx++;
    }
    await this.command(`EQ:FILTer:PHASe ${phase === "minimum" ? "MIN" : "LIN"}`);
    await this.command(`EQ:FILTer:APPLy ${fs}`, { checkErrors: false });
  }

  async applyEqApoText(apoText, { phase = "linear", fs = -1 } = {}) {
    await this.command("EQ:FILTer:CLEar");
    const lines = String(apoText || "")
      .split(/\r?\n/)
      .map((l) => l.trim())
      .filter((l) => l && !l.startsWith("#"));
    for (const line of lines) {
      const safe = line.replace(/"/g, "");
      await this.command(`EQ:FILTer:ADD "${safe}"`);
    }
    await this.command(`EQ:FILTer:PHASe ${phase === "minimum" ? "MIN" : "LIN"}`);
    await this.command(`EQ:FILTer:APPLy ${fs}`, { checkErrors: false });
  }

  async setFgen33220a({ func = "SIN", freqHz = 1000, vpp = 1.0, offsetV = 0.0, outputOn = true } = {}) {
    await this.command(`FUNCtion ${func}`);
    if (func !== "DC" && func !== "NOIS") {
      await this.command(`FREQuency ${Number(freqHz).toFixed(2)}`);
    }
    if (func !== "DC") {
      await this.command(`VOLTage ${Number(vpp).toFixed(4)}`);
    }
    await this.command(`VOLTage:OFFSet ${Number(offsetV).toFixed(4)}`);
    await this.command(`OUTPut ${outputOn ? "ON" : "OFF"}`);
  }

  async savePersist()  { await this.command("SYSTem:SAVe"); }
  async resetPersist() { await this.command("SYSTem:RESet"); }
  async queryPersist() { return this.query("SYSTem:SAVe?"); }

  async fetchSnapshot() {
    const [
      idn,
      volStatus,
      trim,
      filter,
      clock,
      srcState,
      eqState,
      eqLen,
      eqMax,
      thdState,
      thdC2,
      thdC3,
      xtalkState,
      xtalkScale,
      mixGain,
      ampState,
      ampTimeout,
      persistStatus,
      fgenState,
    ] = await Promise.all([
      this.query("*IDN?"),
      this.query("DAC:VOLume:STATus?"),
      this.query("DAC:VOLume:OFFSet?"),
      this.query("DAC:FILTer?"),
      this.query("DAC:CLocK?"),
      this.query("SRC:STATe?"),
      this.query("EQ:STATe?"),
      this.query("EQ:LENgth?"),
      this.query("EQ:KERnel:MAX?"),
      this.query("DAC:THD:STATe?"),
      this.query("DAC:THD:C2?"),
      this.query("DAC:THD:C3?"),
      this.query("DAC:XTALk:STATe?"),
      this.query("DAC:XTALk:SCALe?"),
      this.query("MIX:GAIN?"),
      this.query("AMP:POWer:STATe?").catch(() => "ACTIVE"),
      this.query("AMP:POWer:TIMeout?").catch(() => "-1"),
      this.query("SYSTem:SAVe?").catch(() => "0,0,0"),
      this.query("FGEN:STATe?").catch(() => "0,48000,0,0,0,0,0,0,0"),
    ]);

    const idnParts = idn.split(",");
    const vs = volStatus.split(",").map(Number);
    const tr = trim.split(",").map(Number);
    const clk = clock.split(",").map(Number);
    const src = srcState.split(",").map(Number);
    const eq = eqState.split(",").map(Number);
    const len = eqLen.split(",").map(Number);
    const maxM = eqMax.match(/fir_taps=(\d+)/);
    const thdEn = Number(thdState.split(",")[0]);
    const c2 = thdC2.split(",").map(Number);
    const c3 = thdC3.split(",").map(Number);
    const xtalkEn = Number(xtalkState.split(",")[0]);
    const xsc = xtalkScale.split(",").map(Number);
    const mix = mixGain.split(",").map(Number);
    const pers = persistStatus.split(",").map(Number);
    const fg = fgenState.split(",").map(Number);

    return {
      vendor: idnParts[0] || "",
      model: idnParts[1] || "",
      serial: idnParts[2] || "",
      firmware: idnParts[3] || "",
      muted: Boolean(vs[0]),
      hostVolL: vs[1] || 0,
      hostVolR: vs[2] || 0,
      btnDb8: vs[3] || 0,
      regA: vs[4] || 0,
      regDL: vs[5] || 0,
      regDR: vs[6] || 0,
      trimL: tr[0] || 0,
      trimR: tr[1] || 0,
      filter: filter.trim().toUpperCase(),
      wireHz: clk[0] || 48000,
      mClk: clk[1] || 0,
      divide: clk[2] || 0,
      numBits: clk[3] || 32,
      dsdMode: clk[4] || 0,
      srcArmed: Boolean(src[0]),
      srcEnabled: Boolean(src[1]),
      inHz: src[2] || 48000,
      outHz: src[3] || 48000,
      srcRatio: src[4] || 1,
      eqEnabled: Boolean(eq[0]),
      eqTaps: len[0] || 1,
      eqMaxTaps: maxM ? Number(maxM[1]) : 2048,
      thdEnabled: Boolean(thdEn),
      thdC2: c2,
      thdC3: c3,
      xtalkEnabled: Boolean(xtalkEn),
      xtalkScale: xsc,
      mixUsb: mix[0] ?? 32768,
      mixFgen: mix[1] ?? 32768,
      ampState: ampState.trim(),
      ampTimeout: Number(ampTimeout.trim()),
      persist: pers,
      fgen: {
        mode: fg[0] || 0,
        fs: fg[1] || 48000,
        faQ8: fg[2] || 0,
        fbQ8: fg[3] || 0,
        amp: fg[4] || 0,
        domain: fg[5] || 0,
        tones: fg[6] || 0,
        cmd: fg[7] || 0,
        adopted: fg[8] || 0,
      },
    };
  }

  async close() {
    await this.transport.close();
  }
}
