# ClearSound DAC — SCPI interface inventory (2026-11-29)

Source of truth: `src/extensions/csd_diag_scpi.c`, table `csd_commands[]` at
line 3265. 79 registered patterns. Release build (`SPECIALTYCIRCUITS_RELEASE`)
keeps every row except the `DEBUG:` counter block registered at lines
3403–3408; those callbacks and rows vanish entirely (answering -113).

Notation: **(S)** set-only, **(Q)** query-only, **(S/Q)** both. `b64` = base64.
"pinned" = the release build accepts the command but the state cannot change.

## 1. IEEE 488.2 / SCPI mandatory

| command | f | args | behaviour |
|---|---|---|---|
| `*IDN?` | Q | — | own handler (not `SCPI_CoreIdnQ`): `Vendor,Model,serial,stamp` |
| `*CLS` | S | — | libscpi core |
| `*RST` | S | — | libscpi core |
| `*OPC?` | Q | — | libscpi core |
| `*ESR?` | Q | — | libscpi core |
| `*STB?` | Q | — | libscpi core |
| `SYSTem:ERRor[:NEXT]?` | Q | — | next error from the queue |
| `SYSTem:ERRor:COUNt?` | Q | — | queue depth |
| `SYSTem:VERSion?` | Q | — | SCPI version string |

## 2. DSP / EQ

| command | f | args | behaviour |
|---|---|---|---|
| `DIAG:DSP:PRESet` | S | `0`\|`1`\|`2` | 0 = OFF (byte-exact bypass), 1 = DELAY only (`D=(n-1)/2`), 2 = EQ/FIR band. **`>2` is refused with -224.** Every write also restores the SHIPPED unity kernel. Pinned to 0 on release (accepted, no-op). |
| `DIAG:DSP:PRESet?` | Q | — | current preset (0/1/2) |
| `DIAG:DSP:COEFFicient` | S | `b64` | load a kernel (one parameter only; a second parameter is -224) |
| `DIAG:DSP:COEFFicient?` | Q | — | read back the live kernel |
| `DIAG:DSP:COEFFicient:FORMat?` | Q | — | kernel container format description |
| `DIAG:DSP:COEFFicient:DEFault` | S | — | restore the shipped unity kernel |
| `DIAG:FILTer:STATe?` | Q | — | **codec** digital filter (Linear/Hybrid/…), not the DSP EQ |
| `DIAG:FILTer:TOGgle` | S | — | cycle the codec filter |
| `DEBUG:DSP:CLEAR` | S | `mask` | clear per-frame tick witnesses |

EQ is therefore enabled only as a side effect of `PRESet 2`; there is **no
independent EQ on/off**, and a preset write silently discards a loaded kernel.

## 3. Upsampler (resampler client)

| command | f | args | behaviour |
|---|---|---|---|
| `DIAG:UPSAMPLing:STATe` | S | `0`\|`1` | arm/disarm. Pinned disarmed on release (accepts, reports true state = off). |
| `DIAG:UPSAMPLing:STATe?` | Q | — | **DEAD — shadowed by the next row (case-insensitive match). Returns empty.** |
| `DIAG:UPSAMPLing:STATE?` | Q | `off,count` | snapshot dump (`N=..,C=..;` + words). |
| `DIAG:UPSAMPLing:INFO?` | Q | — | 181-field state/instrumentation block |
| `DIAG:UPSAMPLing:CLK?` | Q | — | clock/wire-rate view |
| `DIAG:UPSAMPLing:DIVider?` | Q | — | exact divider triple |
| `DIAG:UPSAMPLing:PHASE` | S | `0..7`\|`8` | pin the decimation slot (8 = AUTO). Bench only. |
| `DIAG:UPSAMPLing:PHASE?` | Q | — | `phase,ratio,mode` |
| `DIAG:UPSAMPLing:ECHO` | S | `0`\|`1`\|`2` | mic mirror source: 0 acoustic, 1 generator mirror, 2 electrical ADC1 wire tap. No query. |
| `DIAG:UPSAMPLing:PROBE` | S | `0`\|`1` | enable the bit-exact probe rings. **Fails on this board: heap OOM, `probe_en=2`.** |
| `DIAG:UPSAMPLing:PACE?` | Q | — | self-pacing view |
| `DIAG:UPSAMPLing:BASE?` | Q | — | 105-field probe/heap witness block (field 6 = `probe_en`, 2 = OOM) |
| `DIAG:UPSAMPLing:POP?` | Q | `off,count(<=512)` | popped wire words (`L,R`) |
| `DIAG:UPSAMPLing:QPOP?` | Q | `off,count(<=512)` | post-commit ring words |
| `DIAG:UPSAMPLing:FEED?` | Q | `off,count(<=512)` | feed words (`L,R`) |
| `DIAG:UPSAMPLing:EV?` | Q | `off,count(<=400)` | event ring |

Ratio is **not** settable — it is derived from the host rate (192k→2, 96k→4,
48k→8) and the wire rate. Enabling is one bit; there is no counterpart
"disable" verb beyond `STATe 0`, and no query that actually reports it.

## 4. Generator (stimulus)

| command | f | args | behaviour |
|---|---|---|---|
| `GENerator:SINe` | S | `fs_hz, freq_mHz, amp[, period_ms]` | sine; amp 1..0x7FFFFFFF; period omitted = forever |
| `GENerator:SQUare` | S | `fs_hz, freq_mHz, amp, domain[, period_ms]` | square, `domain` text |
| `GENerator:SWEep` | S | `fs_hz, amp, period_ms` | sweep |
| `GENerator:TONEs` | S | `fs_hz, amp, period_ms, count` | multi-tone, count 2..4 |
| `GENerator:NOISe` | S | `fs_hz, amp, period_ms` | noise |
| `GENerator:DC` | S | `fs_hz, amp, period_ms` | DC |
| `GENerator:OFF` | S | — | stop |
| `GENerator:STATe?` | Q | — | generator state |

## 5. Mixer, volume, persistence, power

| command | f | args | behaviour |
|---|---|---|---|
| `MIXer:GAIN:HOST` | S | `0..65535` | host gain, Q15 |
| `MIXer:GAIN:GENerator` | S | `0..65535` | generator gain, Q15 |
| `MIXer:GAIN?` | Q | — | packed gains |
| `VOLume:TRIM:LEFT` / `:RIGHT` | S | `-256..0` | trim counts, stored as int16 8.8 dB |
| `VOLume:TRIM?` | Q | — | packed trims |
| `VOLume:TRIM:STATus?` | Q | — | trim store status |
| `VOLume:TRIM:LOAD` / `:SAVe` / `:RESET` | S | — | trim store actions |
| `PERSISTence:SAVE` | S | — | journal the current settings |
| `POWER:TIMEout` | S | `-1..86400` s | negative = never; >24 h rejected |
| `POWER:TIMEout?` | Q | — | current timeout |

## 6. Identity and codec registers

| command | f | args | behaviour |
|---|---|---|---|
| `DIAG:IDENTity:SERial?` | Q | — | serial |
| `DIAG:IDENTity:SOURce?` | Q | — | identity source |
| `DIAG:IDENTity:HASH?` | Q | — | identity hash |
| `DIAG:IDENTity:RAW?` | Q | — | raw material words, b64 |
| `DIAG:IDENTity:STAGe?` | Q | — | staged read progress 0..6 |
| `REGister:READ?` | Q | `addr,…` | b64 of read-back pairs |
| `REGister:WRITE` | S | `b64` of addr/data pairs | applied in order, not atomic |

Note: the codec I2C read-back is dead on this board (all registers read 0x00);
`REGister:READ?` is fiction, do not use it for verdicts.

## 7. Debug (release-stripped: `#ifndef SPECIALTYCIRCUITS_RELEASE`)

`DEBUG:REPLY?`, `DEBUG:CSD:PROBE`, `DEBUG:CSD:PROBE?`, `DEBUG:CSD:SEG?`,
`DEBUG:CSD:SEG:CLEAR`, `DEBUG:GENerator:COUNts?`, `DEBUG:GENerator:VOLume?`,
`DEBUG:GENerator:DOPpRObe?`, `DEBUG:GENerator:STATe:REJect?`,
`DEBUG:MIXer:FRAMES?`, `DEBUG:MIXer:BUSY?`, `DEBUG:MIXer:TAIL?`,
`DEBUG:MIXer:HWCfg?`, `DEBUG:MIXer:DACPeak?`, `DEBUG:MIXer:DACPeak:CLEAR`,
`DEBUG:I2S?`, `DEBUG:I2S:CLEAR`.

## Verified defects to resolve in the cleanup

1. **`DIAG:UPSAMPLing:STATe?` is unreachable.** `STATE?` (snapshot dump) is
   registered first; SCPI matching is case-insensitive, so the state query
   answers empty and the 5-field state reply cannot be obtained. Measured:
   `STATe?` → `''`, `STATe? 0,4` → `N=0,C=0;` (the snapshot handler).
2. **No symmetric enable/disable for the two features.** Upsampler = one bit
   (`STATe 0|1`), EQ = a preset side effect (`PRESet 2`) plus a kernel load that
   any preset write silently resets. There is no `EQ:STATe`.
3. **Preset overloads three meanings**: bypass, delay-only, filter-on. There is
   no value that means "upsampler" — users assume 0..3 map to the 2x2 matrix of
   {upsampler, EQ}; they do not.
4. **`DIAG:UPSAMPLing:PROBE` is dead on this board** (heap OOM → `probe_en=2`),
   so `POP?`/`FEED?`/`QPOP?`/`EV?` dumps return nothing.
5. **`DIAG:UPSAMPLing:ECHO` has no query.** Only `DEBUG:CSD:PROBE?` echoes it.
6. **Debug namespaces are inconsistent**: `DEBUG:CSD:*`, `DEBUG:MIXer:*`,
   `DEBUG:GENerator:*`, `DEBUG:I2S?`, `DEBUG:REPLY?`, `DEBUG:DSP:CLEAR`, and
   two `DIAG:` commands that are really debug (`FILTer`, `PROBE`).
7. **`REGister:READ?` is fiction** on this hardware (I2C read-back returns 0).
