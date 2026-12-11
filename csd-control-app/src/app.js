import { WebMidiTransport } from "./scpi/csd-transport-webmidi.js";
import { WebUsbTransport } from "./scpi/csd-transport-webusb.js";
import { ServerWsMidiTransport } from "./scpi/csd-transport-server-ws.js";
import { MockTransportV2 } from "./scpi/mock-device-v2.js";
import { ScpiV2Client } from "./scpi/csd-scpi-v2.js";
import { biquadMagDb, synthesizeFirFromMag, quantizeQ30 } from "./dsp/eq-designer.js";
import { analyzeKernel, simulateFirS32 } from "./dsp/eq-simulator.js";
import { initTheme, applyTheme } from "./ui/theme.js";
import { getLang, setLang, t } from "./ui/i18n.js";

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

let client = null;
let lastSnap = null;
let sweepTimer = null;
let currentBands = [{ type: "lowshelf", freq: 100, gainDb: 3.0, q: 0.707, enabled: true }];
let currentQ30 = new Int32Array([0x40000000]);
let currentAnalysis = null;
let userSlots = JSON.parse(localStorage.getItem("csd_eq_slots") || "[]");

const $ = (id) => document.getElementById(id);

function logLine(dir, text) {
  const el = $("scpiLog");
  const div = document.createElement("div");
  div.className = dir;
  div.textContent = `${dir.toUpperCase()}: ${text}`;
  el.appendChild(div);
  el.scrollTop = el.scrollHeight;
}

function setConnectedUi(connected) {
  document.querySelectorAll("main button, header #btnToggleMute, header #btnToggleEq, header #btnToggleSrc, header #btnRefresh").forEach((b) => {
    if (b.id === "btnAddBand" || b.id === "btnSaveEqSlot" || b.id === "btnClearLog") return;
    b.disabled = !connected;
  });
  $("btnConnect").textContent = connected ? t("disconnect") : t("connect");
  $("connBadge").className = connected ? "badge ok" : "badge";
  $("connBadge").textContent = connected ? "Connected" : t("notConnected");
  if (!connected) $("sideBadge").style.display = "none";
}

function q15ToDb(q15) {
  if (q15 <= 0) return "-∞ dB";
  return `${(20 * Math.log10(q15 / 32768)).toFixed(1)} dB`;
}

function dbToQ31(db) {
  const lin = Math.pow(10, db / 20);
  return Math.max(1, Math.min(0x7fffffff, Math.round(lin * 0x7fffffff)));
}

async function refreshSnapshot() {
  if (!client) return;
  const s = await client.fetchSnapshot();
  lastSnap = s;
  $("stSerial").textContent = s.serial;
  $("stFw").textContent = s.firmware;
  $("stRate").textContent = `${s.inHz} -> ${s.outHz} Hz (${s.srcRatio}x)`;
  $("stMclk").textContent = `${(s.mClk / 1e6).toFixed(4)} MHz`;
  $("stHostVol").textContent = `${(s.hostVolL / 256).toFixed(1)} / ${(s.hostVolR / 256).toFixed(1)} dB`;
  $("stBtnVol").textContent = `${(s.btnDb8 / 256).toFixed(1)} dB`;
  $("btnVolVal").textContent = `${(s.btnDb8 / 256).toFixed(1)} dB`;
  $("stCodecVol").textContent = `A:${s.regA} D:${s.regDL}/${s.regDR}`;
  $("stEq").textContent = s.eqEnabled ? `ON (${s.eqTaps}/${s.eqMaxTaps})` : `BYPASS (max ${s.eqMaxTaps})`;

  $("btnToggleMute").className = s.muted ? "active-danger" : "";
  $("btnToggleEq").className = s.eqEnabled ? "active-eq" : "";
  $("btnToggleSrc").className = s.srcEnabled ? "active-ok" : "";

  $("trimL").value = s.trimL;
  $("trimR").value = s.trimR;
  $("btnFilterLin").className = s.filter === "LINEAR" ? "active-ok" : "";
  $("btnFilterHyb").className = s.filter === "HYBRID" ? "active-ok" : "";

  $("btnThdToggle").textContent = s.thdEnabled ? t("enable") : t("bypass");
  $("btnThdToggle").className = s.thdEnabled ? "active-ok" : "";
  $("thdC2L").value = s.thdC2[0];
  $("thdC2R").value = s.thdC2[1];
  $("thdC3L").value = s.thdC3[0];
  $("thdC3R").value = s.thdC3[1];

  $("btnXtalkToggle").textContent = s.xtalkEnabled ? t("enable") : t("bypass");
  $("btnXtalkToggle").className = s.xtalkEnabled ? "active-ok" : "";
  $("xtalkL").value = s.xtalkScale[0];
  $("xtalkR").value = s.xtalkScale[1];

  $("mixUsbSlider").value = s.mixUsb;
  $("mixUsbVal").textContent = q15ToDb(s.mixUsb);
  $("mixFgenSlider").value = s.mixFgen;
  $("mixFgenVal").textContent = q15ToDb(s.mixFgen);

  $("persistInfo").textContent = `seq=${s.persist[3] ?? 0} boots=${s.persist[5] ?? 0} saves=${s.persist[6] ?? 0}`;
  $("fgenStatusBadge").textContent = s.fgen.mode === 0 ? "OFF" : `MODE ${s.fgen.mode} @ ${s.fgen.fs} Hz`;
}

const IS_LOCAL_DEV = ["localhost", "127.0.0.1", ""].includes(location.hostname);

async function connectToggle() {
  if (client) {
    await client.close();
    client = null;
    setConnectedUi(false);
    return;
  }
  const kind = IS_LOCAL_DEV ? $("transportSelect").value : "webmidi";
  let transport;
  if (kind === "webmidi") transport = await WebMidiTransport.open();
  else if (kind === "serverws") transport = await ServerWsMidiTransport.open();
  else if (kind === "webusb") transport = await WebUsbTransport.open();
  else transport = await MockTransportV2.open();

  client = new ScpiV2Client(transport, { onLog: logLine });
  $("sideBadge").textContent = transport.describe();
  $("sideBadge").style.display = "inline-flex";
  setConnectedUi(true);
  await refreshSnapshot();
}

function buildFgenMatrices() {
  const sineBox = $("sineMatrix");
  const sqBox = $("squareMatrix");
  sineBox.innerHTML = "";
  sqBox.innerHTML = "";
  for (const f of FGEN_FREQS) {
    const b1 = document.createElement("button");
    b1.textContent = f.label;
    b1.disabled = !client;
    b1.onclick = async () => {
      const fs = Number($("fgenFs").value);
      const amp = dbToQ31(Number($("fgenAmpDb").value));
      await client.command(`FGEN:SINe ${fs},${f.mhz},${amp}`);
      await refreshSnapshot();
    };
    sineBox.appendChild(b1);

    const b2 = document.createElement("button");
    b2.textContent = f.label;
    b2.disabled = !client;
    b2.onclick = async () => {
      const fs = Number($("fgenFs").value);
      const amp = dbToQ31(Number($("fgenAmpDb").value));
      await client.command(`FGEN:SQUare ${fs},${f.mhz},${amp}`);
      await refreshSnapshot();
    };
    sqBox.appendChild(b2);
  }
}

function updateEqSimAndPlot() {
  const fs = lastSnap?.inHz || 48000;
  const taps = Number($("eqTaps").value) || 255;
  const phase = $("eqPhase").value;
  const win = $("eqWindow").value;
  const magFn = (f) => currentBands.reduce((acc, b) => acc + biquadMagDb(b, f, fs), 0);
  const floatIr = synthesizeFirFromMag(magFn, { taps, fs, phase, window: win });
  const { q30 } = quantizeQ30(floatIr, { normalizeHeadroom: true });
  currentQ30 = q30;
  currentAnalysis = analyzeKernel(floatIr, q30, fs);

  // Run bit-exact BigInt impulse simulation
  const imp = new Int32Array(Math.min(64, taps));
  imp[0] = 0x40000000;
  const sim = simulateFirS32(q30, imp);
  const badge = $("eqSimBadge");
  badge.textContent = `${currentAnalysis.risk} | peak ${currentAnalysis.peakGainDb.toFixed(2)} dB | sat=${sim.satCount}`;
  badge.className = currentAnalysis.risk === "SAFE" ? "badge ok" : "badge warn";

  drawPlot(currentAnalysis, fs);
}

function drawPlot(analysis, fs) {
  const canvas = $("eqPlot");
  const ctx = canvas.getContext("2d");
  const cs = getComputedStyle(document.documentElement);
  const bg = cs.getPropertyValue("--bg-inset").trim();
  const grid = cs.getPropertyValue("--border").trim();
  const fg = cs.getPropertyValue("--text-muted").trim();
  const cEq = cs.getPropertyValue("--accent-eq").trim();
  const cFgen = cs.getPropertyValue("--accent-fgen").trim();

  ctx.fillStyle = bg;
  ctx.fillRect(0, 0, canvas.width, canvas.height);

  const padL = 44, padR = 16, padT = 16, padB = 24;
  const w = canvas.width - padL - padR;
  const h = canvas.height - padT - padB;

  ctx.strokeStyle = grid;
  ctx.lineWidth = 1;
  ctx.font = "11px monospace";
  ctx.fillStyle = fg;
  for (const db of [-18, -12, -6, 0, 6, 12]) {
    const y = padT + h * (1 - (db + 18) / 30);
    ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(padL + w, y); ctx.stroke();
    ctx.fillText(`${db}`, 8, y + 4);
  }

  const fMin = 20, fMax = fs / 2;
  const xForF = (f) => padL + w * (Math.log10(Math.max(fMin, f) / fMin) / Math.log10(fMax / fMin));

  const trace = (arr, color) => {
    ctx.strokeStyle = color;
    ctx.lineWidth = 2;
    ctx.beginPath();
    let started = false;
    for (let k = 1; k < analysis.freqs.length; k++) {
      const f = analysis.freqs[k];
      if (f < fMin || f > fMax) continue;
      const x = xForF(f);
      const y = padT + h * (1 - (Math.max(-18, Math.min(12, arr[k])) + 18) / 30);
      if (!started) { ctx.moveTo(x, y); started = true; }
      else ctx.lineTo(x, y);
    }
    ctx.stroke();
  };

  trace(analysis.magFloatDb, cFgen);
  trace(analysis.magQ30Db, cEq);
}

function renderPeqBands() {
  const box = $("peqBands");
  box.innerHTML = "";
  currentBands.forEach((b, idx) => {
    const row = document.createElement("div");
    row.className = "row";
    row.innerHTML = `
      <select data-k="type">
        <option value="peaking" ${b.type === "peaking" ? "selected" : ""}>Peaking</option>
        <option value="lowshelf" ${b.type === "lowshelf" ? "selected" : ""}>Low Shelf</option>
        <option value="highshelf" ${b.type === "highshelf" ? "selected" : ""}>High Shelf</option>
        <option value="lpf" ${b.type === "lpf" ? "selected" : ""}>LPF</option>
        <option value="hpf" ${b.type === "hpf" ? "selected" : ""}>HPF</option>
      </select>
      <input data-k="freq" type="number" value="${b.freq}" min="10" max="24000" style="width:80px"> Hz
      <input data-k="gainDb" type="number" value="${b.gainDb}" min="-24" max="12" step="0.5" style="width:70px"> dB
      <input data-k="q" type="number" value="${b.q}" min="0.1" max="12" step="0.1" style="width:65px"> Q
      <button data-k="del">✕</button>
    `;
    row.querySelectorAll("select, input").forEach((inp) => {
      inp.onchange = () => {
        const k = inp.getAttribute("data-k");
        b[k] = k === "type" ? inp.value : Number(inp.value);
        updateEqSimAndPlot();
      };
    });
    row.querySelector('[data-k="del"]').onclick = () => {
      currentBands.splice(idx, 1);
      renderPeqBands();
      updateEqSimAndPlot();
    };
    box.appendChild(row);
  });
}

function renderEqSlots() {
  const bar = $("eqSlotBar");
  bar.querySelectorAll(".user-slot").forEach((el) => el.remove());
  userSlots.forEach((slot) => {
    const btn = document.createElement("button");
    btn.className = "user-slot";
    btn.textContent = slot.name;
    btn.disabled = !client;
    btn.onclick = async () => {
      currentBands = JSON.parse(JSON.stringify(slot.bands));
      renderPeqBands();
      updateEqSimAndPlot();
      await client.uploadEqKernel(currentQ30);
      await client.command("EQ:STATe 1");
      await refreshSnapshot();
    };
    bar.appendChild(btn);
  });
}

window.addEventListener("DOMContentLoaded", () => {
  const mode = initTheme(() => { if (currentAnalysis) drawPlot(currentAnalysis, lastSnap?.inHz || 48000); });
  $("themeSelect").value = mode;
  $("themeSelect").onchange = (e) => applyTheme(e.target.value, () => {
    if (currentAnalysis) drawPlot(currentAnalysis, lastSnap?.inHz || 48000);
  });

  setLang(getLang());
  $("btnLang").onclick = () => {
    setLang(getLang() === "en" ? "zh-CN" : "en");
    setConnectedUi(Boolean(client));
  };

  $("btnConnect").onclick = () => connectToggle().catch((e) => logLine("er", e.message));
  $("btnRefresh").onclick = () => refreshSnapshot().catch((e) => logLine("er", e.message));

  $("btnToggleMute").onclick = async () => { await client.command("DAC:MUTe:TOGgle"); await refreshSnapshot(); };
  $("btnToggleEq").onclick = async () => {
    const next = lastSnap?.eqEnabled ? 0 : 1;
    if (next && currentQ30.length > 1) await client.uploadEqKernel(currentQ30);
    await client.command(`EQ:STATe ${next}`);
    await refreshSnapshot();
  };
  $("btnToggleSrc").onclick = async () => {
    await client.command(`SRC:STATe ${lastSnap?.srcEnabled ? 0 : 1}`);
    await refreshSnapshot();
  };

  $("btnVolDown").onclick = async () => { await client.command("DAC:VOLume:BUTTon DOWN"); await refreshSnapshot(); };
  $("btnVolUp").onclick = async () => { await client.command("DAC:VOLume:BUTTon UP"); await refreshSnapshot(); };
  $("btnVolReset").onclick = async () => { await client.command("DAC:VOLume:BUTTon RESET"); await refreshSnapshot(); };

  $("trimL").oninput = () => { if ($("trimLink").checked) $("trimR").value = $("trimL").value; };
  $("btnApplyTrim").onclick = async () => {
    await client.command(`DAC:VOLume:OFFSet:LEFT ${$("trimL").value}`);
    await client.command(`DAC:VOLume:OFFSet:RIGHT ${$("trimR").value}`);
    await refreshSnapshot();
  };

  $("btnFilterLin").onclick = async () => { await client.command("DAC:FILTer LIN"); await refreshSnapshot(); };
  $("btnFilterHyb").onclick = async () => { await client.command("DAC:FILTer HYB"); await refreshSnapshot(); };

  $("btnThdToggle").onclick = async () => {
    await client.command(`DAC:THD:STATe ${lastSnap?.thdEnabled ? 0 : 1}`);
    await refreshSnapshot();
  };
  $("btnApplyC2").onclick = async () => {
    await client.command(`DAC:THD:C2 ${$("thdC2L").value},${$("thdC2R").value}`);
    await refreshSnapshot();
  };
  $("btnApplyC3").onclick = async () => {
    await client.command(`DAC:THD:C3 ${$("thdC3L").value},${$("thdC3R").value}`);
    await refreshSnapshot();
  };
  $("btnXtalkToggle").onclick = async () => {
    await client.command(`DAC:XTALk:STATe ${lastSnap?.xtalkEnabled ? 0 : 1}`);
    await refreshSnapshot();
  };
  $("btnApplyXtalk").onclick = async () => {
    await client.command(`DAC:XTALk:SCALe ${$("xtalkL").value},${$("xtalkR").value}`);
    await refreshSnapshot();
  };

  $("mixUsbSlider").onchange = async (e) => {
    $("mixUsbVal").textContent = q15ToDb(Number(e.target.value));
    await client.command(`MIX:GAIN:USB ${e.target.value}`);
  };
  $("mixFgenSlider").onchange = async (e) => {
    $("mixFgenVal").textContent = q15ToDb(Number(e.target.value));
    await client.command(`MIX:GAIN:FGEN ${e.target.value}`);
  };
  $("btnMixUsbOnly").onclick = async () => {
    await client.command("MIX:GAIN:USB 32768");
    await client.command("MIX:GAIN:FGEN 0");
    await refreshSnapshot();
  };
  $("btnMixFgenOnly").onclick = async () => {
    await client.command("MIX:GAIN:USB 0");
    await client.command("MIX:GAIN:FGEN 32768");
    await refreshSnapshot();
  };
  $("btnMixUnity").onclick = async () => {
    await client.command("MIX:GAIN:USB 32768");
    await client.command("MIX:GAIN:FGEN 32768");
    await refreshSnapshot();
  };

  $("btnPersistLoad").onclick = async () => { await refreshSnapshot(); };
  $("btnPersistSave").onclick = async () => { await client.savePersist(); await refreshSnapshot(); };
  $("btnPersistReset").onclick = async () => { await client.resetPersist(); await refreshSnapshot(); };

  $("fgenAmpDb").oninput = (e) => { $("fgenAmpVal").textContent = `${Number(e.target.value).toFixed(1)} dBFS`; };
  $("btnFgenOff").onclick = async () => {
    if (sweepTimer) { clearInterval(sweepTimer); sweepTimer = null; }
    await client.command("FGEN:OFF");
    await refreshSnapshot();
  };
  $("btnSweepStart").onclick = async () => {
    if (sweepTimer) { clearInterval(sweepTimer); sweepTimer = null; }
    const fs = Number($("fgenFs").value);
    const amp = dbToQ31(Number($("fgenAmpDb").value));
    const dom = $("sweepDomain").value;
    const ms = Math.round(Number($("sweepPeriodSec").value) * 1000);
    const cmd = `FGEN:SWEep ${fs},100000,20000000,${dom},${amp},${ms}`;
    await client.command(cmd);
    await refreshSnapshot();
    if ($("sweepRepeat").checked) {
      sweepTimer = setInterval(() => { client?.command(cmd).catch(() => {}); }, ms);
    }
  };

  $("btnEqFlat").onclick = async () => { await client.command("EQ:STATe 0"); await refreshSnapshot(); };
  $("btnEqBass3").onclick = async () => {
    $("eqPreampDb").value = "-3.0";
    $("eqPhase").value = "linear";
    currentBands = [{ type: "lowshelf", freq: 100, gainDb: 3.0, q: 0.5, enabled: true }];
    renderPeqBands();
    updateEqSimAndPlot();
    await client.applyEqFilter({ preampDb: -3.0, bands: currentBands, phase: "linear", fs: -1 });
    await new Promise((r) => setTimeout(r, 1500));
    await client.command("EQ:STATe 1");
    await refreshSnapshot();
  };
  $("btnEqBass6").onclick = async () => {
    $("eqPreampDb").value = "-6.0";
    $("eqPhase").value = "linear";
    currentBands = [{ type: "lowshelf", freq: 100, gainDb: 6.0, q: 0.707, enabled: true }];
    renderPeqBands();
    updateEqSimAndPlot();
    await client.applyEqFilter({ preampDb: -6.0, bands: currentBands, phase: "linear", fs: -1 });
    await new Promise((r) => setTimeout(r, 1500));
    await client.command("EQ:STATe 1");
    await refreshSnapshot();
  };
  $("btnApplyEqApo").onclick = async () => {
    const txt = $("eqApoText").value.trim();
    if (!txt) return;
    await client.applyEqApoText(txt, { phase: $("eqPhase").value, fs: -1 });
    await new Promise((r) => setTimeout(r, 1500));
    await client.command("EQ:STATe 1");
    await refreshSnapshot();
  };
  $("btnFgen33220On").onclick = async () => {
    await client.setFgen33220a({
      func: $("fgen33220Func").value,
      freqHz: Number($("fgen33220Freq").value) || 1000,
      vpp: Number($("fgen33220Vpp").value) || 1.0,
      offsetV: 0,
      outputOn: true,
    });
    await refreshSnapshot();
  };
  $("btnFgen33220Off").onclick = async () => {
    await client.command("OUTPut OFF");
    await refreshSnapshot();
  };
  $("btnAddBand").onclick = () => {
    currentBands.push({ type: "peaking", freq: 1000, gainDb: 0, q: 1.0, enabled: true });
    renderPeqBands();
    updateEqSimAndPlot();
  };
  $("btnSaveEqSlot").onclick = () => {
    const name = `EQ ${userSlots.length + 1}`;
    userSlots.push({ name, bands: JSON.parse(JSON.stringify(currentBands)) });
    localStorage.setItem("csd_eq_slots", JSON.stringify(userSlots));
    renderEqSlots();
  };
  $("btnApplyEqOnDevice").onclick = async () => {
    const preampDb = Number($("eqPreampDb").value) || 0;
    const phase = $("eqPhase").value;
    await client.applyEqFilter({ preampDb, bands: currentBands, phase, fs: -1 });
    await new Promise((r) => setTimeout(r, 1500));
    await client.command("EQ:STATe 1");
    await refreshSnapshot();
  };
  $("btnApplyEqDac").onclick = async () => {
    await client.uploadEqKernel(currentQ30);
    await client.command("EQ:STATe 1");
    await refreshSnapshot();
  };

  $("btnClearLog").onclick = () => { $("scpiLog").innerHTML = ""; };
  $("btnSendCmd").onclick = async () => {
    const cmd = $("scpiCmd").value.trim();
    if (!cmd || !client) return;
    if (cmd.includes("?")) await client.query(cmd);
    else await client.command(cmd);
  };

  if (!IS_LOCAL_DEV) {
    const sel = $("transportSelect");
    sel.value = "webmidi";
    sel.style.display = "none";
  }

  buildFgenMatrices();
  renderPeqBands();
  renderEqSlots();
  updateEqSimAndPlot();
});
