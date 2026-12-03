# ClearSound DAC SCPI v2 — FINAL tree (2026-11-29)

Root for the resampler is **`SRC`** (Sample Rate Converter) — the standard audio
DSP term, three characters, no collision with anything else in the tree.
(`UPS` was an unlucky fit: it reads as uninterruptible power supply.)

Conventions: mandatory part UPPER, optional lower · `A|B` = legal values ·
`|` separates set from query · `(action)` = no query · every property query
repeats the set path with `?` · max 12 chars per node · no two patterns may be
equal when uppercased.

```
*IDN?   *CLS   *RST   *OPC?   *ESR?   *STB?

SYStem
  :ERRor[:NEXT]?                        ; next queued error
  :ERRor:COUNt?                         ; queue depth
  :VERSion?                             ; SCPI version
  :FIRMware?                            ; "stamp,md5"
  :PERSist:SAVe                  (action) journal all persisted settings

DAC                                     ; ES9219Q output stage
  :MUTe      0|1        | :MUTe?        ; codec mute
  :MUTe:TOGgle                  (action)
  :FILTer    LIN|HYB|FAST | :FILTer?    ; codec digital filter (not the EQ)
  :AUX:BYPas 0|1        | :BYPas?       ; analog aux bypass
  :VOLume:LEVel    <a>,<dl>  | :LEVel?  ; codec volume, per channel
  :VOLume:OFFSet:LEFT  <counts> | :OFFSet?
  :VOLume:OFFSet:RIGHT <counts> | :OFFSet?

ADC                                     ; reserved
  :STATe?                               ; always 0 until the block exists

SRC                                     ; software sample-rate converter
  :STATe      0|1       | :STATe?       ; enable
  :RATio?                               ; 1|2|4|8, derived from the host rate
  :WIRERate?                            ; "in_hz,out_hz"
  :LATency?                             ; D in wire samples
  :KERnel     <b64>     | :KERnel?      ; single-cmd container set/get
  :KERnel:LOAD <total_taps>,<offset>,<length>,"<b64>" ; chunked upload (commits on offset+length==total_taps)
  :KERnel:READ? <offset>,<length>       ; chunked download -> "<total_taps>,<offset>,<length>,<b64>"
  :KERnel:MAX? [<rate_hz>]              ; max allowed taps & coeffs (current or given fs)
  :KERnel:FORMat?                       ; container description
  :KERnel:DEFault               (action)

EQ                                      ; VPU filter_fir_s32() inline FIR EQ
  :STATe      0|1       | :STATe?       ; enable
  :LENgth     <n>       | :LENgth?      ; filter length set/get
  :DELay?                               ; (len-1)/2
  :KERnel     <b64>     | :KERnel?      ; single-cmd container set/get
  :KERnel:LOAD <total_taps>,<offset>,<length>,"<b64>" ; chunked upload (commits on offset+length==total_taps)
  :KERnel:READ? <offset>,<length>       ; chunked download -> "<total_taps>,<offset>,<length>,<b64>"
  :KERnel:MAX? [<rate_hz>]              ; max allowed taps & coeffs (current or given fs)
  :KERnel:FORMat?                       ; container & per-rate table description
  :KERnel:DEFault               (action)

MIX
  :GAIN:USB   <q15>     | :USB?         ; 0..65535
  :GAIN:FGEN  <q15>     | :FGEN?        ; 0..65535
  :GAIN?                                ; "usb,fgen"

AMP                                     ; analog power / idle management
  :POWer:STATe?                         ; ACTIVE|IDLE
  :POWer:TIMeout <s>    | :TIMeout?     ; -1 = never, max 86400
  :POWer:SAVe    0|1    | :SAVe?

FGEN
  :SINe    <fs>,<mHz>,<amp>[,<period_ms>]
  :SQUare  <fs>,<mHz>,<amp>,<dom>[,<period_ms>]
  :SWEep   <fs>,<amp>,<period_ms>
  :TONEs   <fs>,<amp>,<period_ms>,<count 2..4>
  :NOISe   <fs>,<amp>,<period_ms>
  :DC      <fs>,<amp>,<period_ms>
  :STATe   0|1          | :STATe?
  :OFF                          (action)

DIAG                                    ; hardware / bus access (release-stripped)
  :I2C:READ?   <dev7>,<reg>[,<len>]     ; -> b64 bytes; -200 if the bus NAKs
  :I2C:WRITe   <dev7>,<reg>,<b64>       ; applied in order, not atomic
  :DAC:REGister:READ?  <addr,…>
  :DAC:REGister:WRITe  <b64 pairs>
  :ADC:REGister:READ?  <addr,…>
  :ADC:REGister:WRITe  <b64 pairs>

DEBUG                                   ; firmware instrumentation (release-stripped)
  :REPly?                               ; reply_drops, reply_truncs
  :DSP:WITness:CLEAR            (action) returns the maxima it cleared
  :SEG?   :SEG:CLEAR                    ; 8 accumulators, 10 ns ticks
  :SRC:INFO?   :SRC:BASE?   :SRC:PACE?  :SRC:CLK?   :SRC:DIVider?
  :SRC:RING?   <POP|FEED|EV|SNAP>,<off>,<count>
  :SRC:PROBe   0|1                      ; bit-exact rings (heap-permitting)
  :SRC:PHASe   0..7|AUTO  | :SRC:PHASe? ; decimator slot (bench)
  :MIX:FRAMes?  :MIX:BUSY?  :MIX:TAIL?  :MIX:HWCfg?
  :MIX:DACPeak?  :MIX:DACPeak:CLEAR
  :I2S?   :I2S:CLEAR
  :GEN:COUNts?                          ; emit / sup_dsd / sup_dop + flags
  :VOL:MAILbox?                         ; volume mailbox state
```

## Deleted from the old surface

- `DIAG:DSP:PRESet(?)` — replaced by `SRC:STATe` + `EQ:STATe` (kept one release
  as a deprecated macro).
- `DAC:VOLume:BUTTon`, `:STEP` — always on, fixed step.
- product `SRC:PHASe` — bench control, now `DEBUG:SRC:PHASe`.
- `DEBUG:GENerator:DOPpRObe?` — closed investigation.
- `DEBUG:GENerator:STATe:REJect?` — refusal now pushes `-221` with the code in
  `SYS:ERRor`.
- `DIAG:UPSAMPLing:STATE?` / the `STATe?` case collision — snapshot dump is
  `DEBUG:SRC:RING? SNAP`, so the property query is reachable again.

## Error model

`-224` bad value/range · `-221` settings conflict (legal value, wrong mode;
also used for pinned features on a release image) · `-113` undefined header
(release-stripped command) · `-200` hardware cannot answer (dead I2C read-back).
A pinned feature answers its query truthfully and refuses its set with `-221` —
accept-but-noop is forbidden.

## EQ FIR Kernel Limits & Chunked Transport (2026-11-30)

The inline EQ executes a single general FIR kernel (`id=1`, `fir`) on the XS3
VPU via `filter_fir_s32()` (`lib_xcore_math`). Coefficients are little-endian
signed `int32` in Q30 (`1.0 = 0x40000000`). Compute scales linearly with the
active `total_taps` loaded (e.g. loading 512 taps computes 512 taps).

Measured hardware ceilings (verified via acoustic loopback with −6 dB gain
proof, SRC ON at 48/96/192 kHz, native at 384 kHz):

| Sample Rate (`fs`) | Max `fir_taps` / `fir_coeffs` |
| :--- | :---: |
| **44.1 / 48 kHz** | **2,048** |
| **88.2 / 96 kHz** | **768** |
| **176.4 / 192 kHz** | **192** |
| **352.8 / 384 kHz** | **192** |

- **Query max size**: `EQ:KERnel:MAX? [<rate_hz>]` →
  `rate_hz=<hz>,fir_taps=<N>,fir_coeffs=<N>` (defaults to the active stream
  rate if `<rate_hz>` is omitted; returns `-224` for `<= 0`).
- **Chunked upload (`EQ` and `SRC`)**: `{EQ|SRC}:KERnel:LOAD <total_taps>,<offset>,<length>,"<b64>"`
  (e.g. 256 taps/chunk). Chunks stage into `kstage[]` and commit atomically
  when `offset + length == total_taps`. Out-of-range `total_taps` for the
  active sample rate is rejected with `-224`.
- **Chunked readback (`EQ` and `SRC`)**: `{EQ|SRC}:KERnel:READ? <offset>,<length>` (up to 512
  taps/chunk) → `<total_taps>,<offset>,<length>,<b64>`.

## Release Notes & Runtime Additions (2026-12-02)
- `DIAG:I2S:LOOPback <0|1>` / `DIAG:I2S:LOOPback?`: Runtime switch between normal ADC0 (`0`) and ADC1 wire loopback (`1`, pin 32 `XS1_PORT_1F`). Out-of-range values return `-224`.
- `MIX:GAIN:USB` / `MIX:GAIN:FGEN`: Q15 fixed-point (`32768 = 1.0` unity, `16384 = -6.02 dB`, `3277 = -20.00 dB`), packed into one 32-bit atomic word.
- **600 MHz builds** (`-DCSD_CLOCK_600MHZ=1` / `ClearSoundDac_600MHz.xn`): USB advertises `44.1k–192k` only (`MAX_FREQ=192000`), and `SRC:STATe 1` is rejected with `-221`.
