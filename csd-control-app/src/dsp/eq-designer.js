// Pure-JS FIR EQ Kernel Generator & Q1.30 Quantizer.
// Supports PEQ -> FIR (Linear-Phase or Minimum-Phase), Target Curve -> FIR,
// and Windowed-Sinc primitives.

import { fft, nextPow2 } from "./fft.js";

export const Q30_ONE = 1073741824; // 0x40000000

export function biquadMagDb(band, freqHz, fs) {
  if (!band.enabled || band.gainDb === 0 && (band.type === "peaking" || band.type === "lowshelf" || band.type === "highshelf")) {
    return 0;
  }
  const w0 = (2 * Math.PI * band.freq) / fs;
  const w = (2 * Math.PI * freqHz) / fs;
  const cosw0 = Math.cos(w0);
  const sinw0 = Math.sin(w0);
  const A = Math.pow(10, (band.gainDb || 0) / 40);
  const q = Math.max(0.1, band.q || 0.707);
  const alpha = sinw0 / (2 * q);

  let b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
  switch (band.type) {
    case "peaking":
      b0 = 1 + alpha * A;
      b1 = -2 * cosw0;
      b2 = 1 - alpha * A;
      a0 = 1 + alpha / A;
      a1 = -2 * cosw0;
      a2 = 1 - alpha / A;
      break;
    case "lowshelf": {
      const sq = 2 * Math.sqrt(A) * alpha;
      b0 = A * (A + 1 - (A - 1) * cosw0 + sq);
      b1 = 2 * A * (A - 1 - (A + 1) * cosw0);
      b2 = A * (A + 1 - (A - 1) * cosw0 - sq);
      a0 = A + 1 + (A - 1) * cosw0 + sq;
      a1 = -2 * (A - 1 + (A + 1) * cosw0);
      a2 = A + 1 + (A - 1) * cosw0 - sq;
      break;
    }
    case "highshelf": {
      const sq = 2 * Math.sqrt(A) * alpha;
      b0 = A * (A + 1 + (A - 1) * cosw0 + sq);
      b1 = -2 * A * (A - 1 + (A + 1) * cosw0);
      b2 = A * (A + 1 + (A - 1) * cosw0 - sq);
      a0 = A + 1 - (A - 1) * cosw0 + sq;
      a1 = 2 * (A - 1 - (A + 1) * cosw0);
      a2 = A + 1 - (A - 1) * cosw0 - sq;
      break;
    }
    case "lpf":
      b0 = (1 - cosw0) / 2;
      b1 = 1 - cosw0;
      b2 = (1 - cosw0) / 2;
      a0 = 1 + alpha;
      a1 = -2 * cosw0;
      a2 = 1 - alpha;
      break;
    case "hpf":
      b0 = (1 + cosw0) / 2;
      b1 = -(1 + cosw0);
      b2 = (1 + cosw0) / 2;
      a0 = 1 + alpha;
      a1 = -2 * cosw0;
      a2 = 1 - alpha;
      break;
  }
  const cos1 = Math.cos(w), sin1 = Math.sin(w);
  const cos2 = Math.cos(2 * w), sin2 = Math.sin(2 * w);
  const numRe = b0 + b1 * cos1 + b2 * cos2;
  const numIm = -b1 * sin1 - b2 * sin2;
  const denRe = a0 + a1 * cos1 + a2 * cos2;
  const denIm = -a1 * sin1 - a2 * sin2;
  const mag2 = (numRe * numRe + numIm * numIm) / Math.max(1e-24, denRe * denRe + denIm * denIm);
  return 10 * Math.log10(Math.max(1e-12, mag2));
}

export function windowValue(type, n, N) {
  if (N <= 1) return 1;
  const x = n / (N - 1);
  if (type === "hann") return 0.5 * (1 - Math.cos(2 * Math.PI * x));
  if (type === "blackman") {
    return 0.35875 - 0.48829 * Math.cos(2 * Math.PI * x) + 0.14128 * Math.cos(4 * Math.PI * x) - 0.01168 * Math.cos(6 * Math.PI * x);
  }
  // Kaiser beta=6.0 approximation
  const besselI0 = (z) => {
    let sum = 1, term = 1;
    for (let k = 1; k < 20; k++) {
      term *= (z * z) / (4 * k * k);
      sum += term;
    }
    return sum;
  };
  const beta = 6.0;
  const r = 2 * x - 1;
  return besselI0(beta * Math.sqrt(Math.max(0, 1 - r * r))) / besselI0(beta);
}

export function synthesizeFirFromMag(magFn, { taps = 255, fs = 48000, phase = "linear", window = "kaiser" } = {}) {
  const N = Math.max(3, taps | 0);
  const fftN = nextPow2(Math.max(4096, N * 8));
  const re = new Float64Array(fftN);
  const im = new Float64Array(fftN);

  for (let k = 0; k <= fftN / 2; k++) {
    const f = (k * fs) / fftN;
    const db = magFn(f);
    const mag = Math.pow(10, db / 20);
    re[k] = mag;
    if (k > 0 && k < fftN / 2) re[fftN - k] = mag;
  }

  let ir;
  if (phase === "minimum") {
    // Real cepstrum minimum-phase reconstruction
    const logRe = new Float64Array(fftN);
    const logIm = new Float64Array(fftN);
    for (let k = 0; k < fftN; k++) logRe[k] = Math.log(Math.max(1e-8, re[k]));
    fft(logRe, logIm, true);
    const cepRe = new Float64Array(fftN);
    const cepIm = new Float64Array(fftN);
    cepRe[0] = logRe[0];
    for (let n = 1; n < fftN / 2; n++) cepRe[n] = 2 * logRe[n];
    cepRe[fftN / 2] = logRe[fftN / 2];
    fft(cepRe, cepIm, false);
    for (let k = 0; k < fftN; k++) {
      const m = Math.exp(cepRe[k]);
      re[k] = m * Math.cos(cepIm[k]);
      im[k] = m * Math.sin(cepIm[k]);
    }
    fft(re, im, true);
    ir = new Float64Array(N);
    for (let n = 0; n < N; n++) ir[n] = re[n] * windowValue(window, n, N);
  } else {
    fft(re, im, true);
    ir = new Float64Array(N);
    const mid = Math.floor((N - 1) / 2);
    for (let n = 0; n < N; n++) {
      const idx = (n - mid + fftN) % fftN;
      ir[n] = re[idx] * windowValue(window, n, N);
    }
  }
  return ir;
}

export function quantizeQ30(floatCoeffs, { normalizeHeadroom = true } = {}) {
  const N = floatCoeffs.length;
  let scale = 1.0;
  if (normalizeHeadroom) {
    // Check DC & peak FFT magnitude
    const fftN = nextPow2(Math.max(2048, N * 4));
    const re = new Float64Array(fftN);
    const im = new Float64Array(fftN);
    for (let i = 0; i < N; i++) re[i] = floatCoeffs[i];
    fft(re, im, false);
    let maxMag = 0;
    for (let k = 0; k <= fftN / 2; k++) {
      const m = Math.hypot(re[k], im[k]);
      if (m > maxMag) maxMag = m;
    }
    if (maxMag > 1.0) scale = 0.999 / maxMag;
  }

  const q30 = new Int32Array(N);
  for (let i = 0; i < N; i++) {
    let v = Math.round(floatCoeffs[i] * scale * Q30_ONE);
    if (v > 0x7fffffff) v = 0x7fffffff;
    if (v < -0x80000000) v = -0x80000000;
    q30[i] = v;
  }
  return { q30, scale };
}
