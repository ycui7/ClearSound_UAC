#!/usr/bin/env node
// CLI test exercising every button function in the ClearSound DAC Control App.
// Runs against MockTransportV2 by default, or against a real ALSA rawmidi device
// with --midi /dev/snd/midiC1D0.

import assert from "node:assert/strict";
import fs from "node:fs";
import { MockTransportV2 } from "../src/scpi/mock-device-v2.js";
import { ScpiV2Client } from "../src/scpi/csd-scpi-v2.js";
import { biquadMagDb, synthesizeFirFromMag, quantizeQ30 } from "../src/dsp/eq-designer.js";

class RawMidiTransport {
  constructor(devPath) {
    this.devPath = devPath;
    this.fd = fs.openSync(devPath, "r+");
    this.queue = [];
    this.waiters = [];
    this.stream = fs.createReadStream(devPath, { fd: this.fd, autoClose: false, highWaterMark: 4096 });
    this.stream.on("data", (chunk) => {
      this.queue.push(new Uint8Array(chunk));
      const w = this.waiters.shift();
      if (w) w();
    });
  }
  describe() { return `RawMIDI (${this.devPath})`; }
  async send(bytes) { fs.writeSync(this.fd, bytes); }
  async recv(_max, timeoutSec) {
    if (this.queue.length) return this.queue.shift();
    await new Promise((resolve) => {
      const t = setTimeout(resolve, timeoutSec * 1000);
      this.waiters.push(() => { clearTimeout(t); resolve(); });
    });
    return this.queue.length ? this.queue.shift() : new Uint8Array(0);
  }
  async close() {
    this.stream.destroy();
    fs.closeSync(this.fd);
  }
}

const FGEN_FREQS = [
  { label: "2 Hz", mhz: 2000 },
  { label: "3 Hz", mhz: 3000 },
  { label: "5 Hz", mhz: 5000 },
  { label: "10 Hz", mhz: 10000 },
  { label: "100 Hz", mhz: 100000 },
  { label: "1 kHz", mhz: 1000000 },
  { label: "10 kHz", mhz: 10000000 },
  { label: "20 kHz", mhz: 20000000 },
];

async function run() {
  const midiIdx = process.argv.indexOf("--midi");
  const midiPath = midiIdx >= 0 ? process.argv[midiIdx + 1] : null;
  const transport = midiPath ? new RawMidiTransport(midiPath) : await MockTransportV2.open();
  const client = new ScpiV2Client(transport);
  let passed = 0;

  const step = async (name, fn) => {
    await fn();
    passed++;
    console.log(`  ✔ ${name}`);
  };

  console.log("Testing all WebUI button functions via SCPI v2 CLI...");

  await step("Connect & Refresh snapshot", async () => {
    const s = await client.fetchSnapshot();
    assert.ok(s.serial.length > 0);
  });

  await step("Topbar MUTE toggle", async () => {
    await client.command("DAC:MUTe:TOGgle");
    assert.equal((await client.fetchSnapshot()).muted, true);
    await client.command("DAC:MUTe:TOGgle");
    assert.equal((await client.fetchSnapshot()).muted, false);
  });

  await step("Topbar SRC toggle", async () => {
    await client.command("SRC:STATe 0");
    assert.equal((await client.fetchSnapshot()).srcEnabled, false);
    await client.command("SRC:STATe 1");
    assert.equal((await client.fetchSnapshot()).srcEnabled, true);
  });

  await step("Button Volume (-1 dB / +1 dB / 0 dB)", async () => {
    await client.command("DAC:VOLume:BUTTon DOWN");
    assert.equal((await client.fetchSnapshot()).btnDb8, -256);
    await client.command("DAC:VOLume:BUTTon UP");
    assert.equal((await client.fetchSnapshot()).btnDb8, 0);
    await client.command("DAC:VOLume:BUTTon RESET");
    assert.equal((await client.fetchSnapshot()).btnDb8, 0);
  });

  await step("L/R Trim Apply", async () => {
    await client.command("DAC:VOLume:OFFSet:LEFT -8");
    await client.command("DAC:VOLume:OFFSet:RIGHT -8");
    const s = await client.fetchSnapshot();
    assert.equal(s.trimL, -8);
    assert.equal(s.trimR, -8);
  });

  await step("DAC Built-in Filter (LIN / HYB)", async () => {
    await client.command("DAC:FILTer LIN");
    assert.equal((await client.fetchSnapshot()).filter, "LINEAR");
    await client.command("DAC:FILTer HYB");
    assert.equal((await client.fetchSnapshot()).filter, "HYBRID");
  });

  await step("THD & Crosstalk Compensation", async () => {
    await client.command("DAC:THD:STATe 0");
    await client.command("DAC:THD:C2 100,-100");
    await client.command("DAC:THD:C3 -50,50");
    await client.command("DAC:XTALk:STATe 0");
    await client.command("DAC:XTALk:SCALe 25,25");
    const s = await client.fetchSnapshot();
    assert.equal(s.thdEnabled, false);
    assert.deepEqual(s.thdC2, [100, -100]);
    assert.deepEqual(s.thdC3, [-50, 50]);
    assert.equal(s.xtalkEnabled, false);
    assert.deepEqual(s.xtalkScale, [25, 25]);
  });

  await step("Mixer Presets (USB Only / FGEN Only / Unity)", async () => {
    await client.command("MIX:GAIN:USB 32768");
    await client.command("MIX:GAIN:FGEN 0");
    assert.equal((await client.fetchSnapshot()).mixFgen, 0);
    await client.command("MIX:GAIN:USB 0");
    await client.command("MIX:GAIN:FGEN 32768");
    assert.equal((await client.fetchSnapshot()).mixUsb, 0);
    await client.command("MIX:GAIN:USB 32768");
    await client.command("MIX:GAIN:FGEN 32768");
    const s = await client.fetchSnapshot();
    assert.equal(s.mixUsb, 32768);
    assert.equal(s.mixFgen, 32768);
  });

  await step("Persistence (Save / Load / Reset)", async () => {
    await client.command("SYStem:PERSist:SAVe");
    await client.command("SYStem:PERSist:LOAD");
    await client.command("SYStem:PERSist:RESet");
    const s = await client.fetchSnapshot();
    assert.equal(s.trimL, 0);
    assert.equal(s.trimR, 0);
  });

  for (const f of FGEN_FREQS) {
    await step(`FGEN Sine ${f.label}`, async () => {
      await client.command(`FGEN:SINe 48000,${f.mhz},1073741824`);
      assert.equal((await client.fetchSnapshot()).fgen.mode, 1);
    });
    await step(`FGEN Square ${f.label}`, async () => {
      await client.command(`FGEN:SQUare 48000,${f.mhz},1073741824`);
      assert.equal((await client.fetchSnapshot()).fgen.mode, 2);
    });
  }

  await step("FGEN Sweep LOG & LIN + FGEN OFF", async () => {
    await client.command("FGEN:SWEep 48000,100000,20000000,LOG,1073741824,3000");
    assert.equal((await client.fetchSnapshot()).fgen.mode, 3);
    await client.command("FGEN:SWEep 48000,100000,20000000,LIN,1073741824,3000");
    assert.equal((await client.fetchSnapshot()).fgen.mode, 3);
    await client.command("FGEN:OFF");
    assert.equal((await client.fetchSnapshot()).fgen.mode, 0);
  });

  await step("EQ Apply Kernel & Flat/Bypass", async () => {
    const ir = synthesizeFirFromMag((f) => biquadMagDb({ type: "lowshelf", freq: 100, gainDb: 3, q: 0.707, enabled: true }, f, 48000), { taps: 255, fs: 48000 });
    const { q30 } = quantizeQ30(ir);
    await client.uploadEqKernel(q30);
    await client.command("EQ:STATe 1");
    assert.equal((await client.fetchSnapshot()).eqEnabled, true);
    await client.command("EQ:STATe 0");
    assert.equal((await client.fetchSnapshot()).eqEnabled, false);
  });

  await client.close();
  console.log(`\nAll ${passed} button-function checks passed.`);
}

run().catch((e) => {
  console.error("FAIL:", e);
  process.exit(1);
});
