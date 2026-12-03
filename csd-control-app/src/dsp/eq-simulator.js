// Local EQ Kernel Simulator:
// 1. Frequency-domain analyzer (Magnitude dB, Phase deg, Group Delay ms/samples)
// 2. Bit-exact BigInt model of XS3 VPU filter_fir_s32() in Q1.30

import { fft, nextPow2 } from "./fft.js";
import { Q30_ONE } from "./eq-designer.js";

export function analyzeKernel(floatCoeffs, q30Coeffs, fs = 48000) {
  const N = q30Coeffs.length;
  const fftN = nextPow2(Math.max(4096, N * 4));

  const runFft = (arr) => {
    const re = new Float64Array(fftN);
    const im = new Float64Array(fftN);
    for (let i = 0; i < arr.length; i++) re[i] = arr[i];
    fft(re, im, false);
    return { re, im };
  };

  const qFloat = new Float64Array(N);
  let l1Norm = 0;
  for (let i = 0; i < N; i++) {
    qFloat[i] = q30Coeffs[i] / Q30_ONE;
    l1Norm += Math.abs(qFloat[i]);
  }

  const fRes = runFft(floatCoeffs);
  const qRes = runFft(qFloat);

  const bins = fftN / 2 + 1;
  const freqs = new Float64Array(bins);
  const magFloatDb = new Float64Array(bins);
  const magQ30Db = new Float64Array(bins);
  const phaseDeg = new Float64Array(bins);
  const groupDelaySamples = new Float64Array(bins);

  let peakGainDb = -Infinity;
  let prevPhase = 0;
  for (let k = 0; k < bins; k++) {
    freqs[k] = (k * fs) / fftN;
    const fm = Math.hypot(fRes.re[k], fRes.im[k]);
    const qm = Math.hypot(qRes.re[k], qRes.im[k]);
    magFloatDb[k] = 20 * Math.log10(Math.max(1e-9, fm));
    magQ30Db[k] = 20 * Math.log10(Math.max(1e-9, qm));
    if (magQ30Db[k] > peakGainDb) peakGainDb = magQ30Db[k];

    let ph = Math.atan2(qRes.im[k], qRes.re[k]);
    if (k > 0) {
      while (ph - prevPhase > Math.PI) ph -= 2 * Math.PI;
      while (ph - prevPhase < -Math.PI) ph += 2 * Math.PI;
    }
    phaseDeg[k] = (ph * 180) / Math.PI;
    if (k > 0) {
      const dOmega = (2 * Math.PI) / fftN;
      groupDelaySamples[k] = -(ph - prevPhase) / dOmega;
    }
    prevPhase = ph;
  }
  groupDelaySamples[0] = groupDelaySamples[1] || 0;

  const l1Db = 20 * Math.log10(Math.max(1e-9, l1Norm));
  const risk = l1Db > 0.1 ? "CLIP_RISK" : peakGainDb > 0.05 ? "HEADROOM_WARN" : "SAFE";

  return {
    freqs,
    magFloatDb,
    magQ30Db,
    phaseDeg,
    groupDelaySamples,
    peakGainDb,
    l1Db,
    risk,
  };
}

// Bit-exact Q1.30 BigInt simulation of filter_fir_s32()
export function simulateFirS32(q30Coeffs, inputInt32) {
  const N = q30Coeffs.length;
  const M = inputInt32.length;
  const out = new Int32Array(M);
  const state = new BigInt64Array(N);
  const cBig = new BigInt64Array(N);
  for (let i = 0; i < N; i++) cBig[i] = BigInt(q30Coeffs[i]);

  let head = 0;
  let satCount = 0;
  let peakOut = 0;
  const I32_MAX = 2147483647n;
  const I32_MIN = -2147483648n;
  const ROUND = 1n << 29n;

  for (let n = 0; n < M; n++) {
    state[head] = BigInt(inputInt32[n]);
    let acc = 0n;
    let idx = head;
    for (let k = 0; k < N; k++) {
      acc += cBig[k] * state[idx];
      idx = idx === 0 ? N - 1 : idx - 1;
    }
    head = (head + 1) % N;

    let y = (acc + ROUND) >> 30n;
    if (y > I32_MAX) { y = I32_MAX; satCount++; }
    else if (y < I32_MIN) { y = I32_MIN; satCount++; }

    const yi = Number(y);
    out[n] = yi;
    const ay = Math.abs(yi);
    if (ay > peakOut) peakOut = ay;
  }

  return { out, satCount, peakOut };
}
