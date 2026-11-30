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
  :KERnel     <b64>     | :KERnel?      ; coefficient set/get
  :KERnel:FORMat?                       ; container description
  :KERnel:DEFault               (action)

EQ
  :STATe      0|1       | :STATe?       ; enable
  :LENgth     <n>       | :LENgth?      ; filter length set/get
  :DELay?                               ; (len-1)/2
  :KERnel     <b64>     | :KERnel?      ; coefficient set/get
  :KERnel:FORMat?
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
