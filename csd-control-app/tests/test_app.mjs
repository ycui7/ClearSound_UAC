import test from "node:test";
import assert from "node:assert/strict";

import { MockTransportV2 } from "../src/scpi/mock-device-v2.js";
import { ScpiV2Client } from "../src/scpi/csd-scpi-v2.js";
import { biquadMagDb, synthesizeFirFromMag, quantizeQ30, Q30_ONE } from "../src/dsp/eq-designer.js";
import { analyzeKernel, simulateFirS32 } from "../src/dsp/eq-simulator.js";

test("SCPI v2 client snapshot, toggles, THD/Xtalk, persistence, mixer & FGEN", async () => {
  const transport = await MockTransportV2.open();
  const client = new ScpiV2Client(transport);

  const snap1 = await client.fetchSnapshot();
  assert.equal(snap1.serial, "CSD-SIM-0001");
  assert.equal(snap1.filter, "HYBRID");
  assert.equal(snap1.muted, false);

  await client.command("DAC:MUTe:TOGgle");
  await client.command("DAC:FILTer LIN");
  await client.command("DAC:THD:C2 120,-120");
  await client.command("DAC:XTALk:SCALe 45,45");
  await client.command("MIX:GAIN:FGEN 16384");
  await client.command("FGEN:SINe 48000,1000000,1073741824");

  const snap2 = await client.fetchSnapshot();
  assert.equal(snap2.muted, true);
  assert.equal(snap2.filter, "LINEAR");
  assert.deepEqual(snap2.thdC2, [120, -120]);
  assert.deepEqual(snap2.xtalkScale, [45, 45]);
  assert.equal(snap2.mixFgen, 16384);
  assert.equal(snap2.fgen.mode, 1);
});

test("Chunked EQ kernel upload & readback round-trip", async () => {
  const transport = await MockTransportV2.open();
  const client = new ScpiV2Client(transport);

  const bands = [{ type: "lowshelf", freq: 120, gainDb: 3.0, q: 0.707, enabled: true }];
  const ir = synthesizeFirFromMag((f) => biquadMagDb(bands[0], f, 48000), { taps: 511, fs: 48000 });
  const { q30 } = quantizeQ30(ir, { normalizeHeadroom: true });

  await client.uploadEqKernel(q30, { chunkTaps: 256 });
  await client.command("EQ:STATe 1");

  const readBack = await client.readEqKernel(511, { chunkTaps: 256 });
  assert.deepEqual(readBack, q30);
});

test("Bit-exact filter_fir_s32 simulator unity & analysis", () => {
  const unity = new Int32Array([Q30_ONE]);
  const imp = new Int32Array([0x40000000, 0, -0x40000000, 0]);
  const sim = simulateFirS32(unity, imp);
  assert.deepEqual(sim.out, imp);
  assert.equal(sim.satCount, 0);

  const analysis = analyzeKernel(new Float64Array([1.0]), unity, 48000);
  assert.equal(analysis.risk, "SAFE");
});
