# ClearSound DAC SCPI v2 — tree r2 (after owner comments 2026-11-29)

Changes from r1: `DAC:VOLume:BUTTon` and `:STEP` removed (always enabled, fixed
step); `UPS:PHASe` moved to DEBUG (bench control); register access moved into
`DIAG` and generalised to a bus-level I2C node; `DIAG` (hardware) and `DEBUG`
(firmware instrumentation) are now separate roots.

```
*IDN?   *CLS   *RST   *OPC?   *ESR?   *STB?

SYStem
  :ERRor[:NEXT]?                  ; next queued error
  :ERRor:COUNt?                   ; queue depth
  :VERSion?                       ; SCPI version
  :FIRMware?                      ; "stamp,md5"
  :PERSist:SAVe                   (action) journal all persisted settings

DAC                               ; ES9219Q output stage
  :MUTe     0|1     | :MUTe?      ; codec mute
  :MUTe:TOGgle                    (action)
  :FILTer   LIN|HYB|FAST          | :FILTer?     ; codec digital filter (not the EQ)
  :AUX:BYPas 0|1    | :BYPas?     ; analog aux bypass
  :VOLume:LEVel   <a>,<dl>        | :LEVel?      ; codec volume, per channel
  :VOLume:OFFSet:LEFT  <counts>   | :OFFSet?
  :VOLume:OFFSet:RIGHT <counts>   | :OFFSet?

ADC                               ; reserved
  :STATe?                         ; always 0 until the block exists

UPSamplER
  :STATe   0|1        | :STATe?
  :RATio?                         ; 1|2|4|8, derived from the host rate
  :WIRERate?                      ; "in_hz,out_hz"
  :LATency?                       ; D in wire samples
  :KERnel  <b64>      | :KERnel?
  :KERnel:FORMat?
  :KERnel:DEFault                 (action)

EQ
  :STATe   0|1        | :STATe?
  :LENgth  <n>        | :LENgth?
  :DELay?                         ; (len-1)/2
  :KERnel  <b64>      | :KERnel?
  :KERnel:FORMat?
  :KERnel:DEFault                 (action)

MIX
  :GAIN:USB  <q15>    | :USB?     ; 0..65535
  :GAIN:FGEN <q15>    | :FGEN?    ; 0..65535
  :GAIN?                          ; "usb,fgen"

AMP                               ; analog power / idle management
  :POWer:STATe?                   ; ACTIVE|IDLE
  :POWer:TIMeout <s>  | :TIMeout? ; -1 = never, max 86400
  :POWer:SAVe    0|1  | :SAVe?

FGEN
  :SINe    <fs>,<mHz>,<amp>[,<period_ms>]
  :SQUare  <fs>,<mHz>,<amp>,<dom>[,<period_ms>]
  :SWEep   <fs>,<amp>,<period_ms>
  :TONEs   <fs>,<amp>,<period_ms>,<count 2..4>
  :NOISe   <fs>,<amp>,<period_ms>
  :DC      <fs>,<amp>,<period_ms>
  :STATe   0|1        | :STATe?
  :OFF                            (action)

DIAG                              ; hardware / bus access (release-stripped)
  :I2C:READ?   <dev7>,<reg>[,<len>]     ; -> b64 bytes, -200 if the bus NAKs
  :I2C:WRITe   <dev7>,<reg>,<b64>       ; applied in order, not atomic
  :DAC:REGister:READ?  <addr,…>         ; convenience over the codec bus
  :DAC:REGister:WRITe  <b64 pairs>
  :ADC:REGister:READ?  <addr,…>
  :ADC:REGister:WRITe  <b64 pairs>

DEBUG                             ; firmware instrumentation (release-stripped)
  :REPly?                         ; reply_drops, reply_truncs
  :DSP:WITness:CLEAR              (action) returns the maxima it cleared
  :SEG?   :SEG:CLEAR              ; 8 segment accumulators, 10 ns ticks
  :UPS:INFO?  :UPS:BASE?  :UPS:PACE?  :UPS:CLK?  :UPS:DIVider?
  :UPS:RING? <POP|FEED|EV|SNAP>,<off>,<count>   ; folded from 5 dumps
  :UPS:PROBe  0|1
  :UPS:PHASe  0..7|AUTO  | :UPS:PHASe?          ; moved here: bench control
  :MIX:FRAMes?  :MIX:BUSY?  :MIX:TAIL?  :MIX:HWCfg?
  :MIX:DACPeak?  :MIX:DACPeak:CLEAR
  :I2S?   :I2S:CLEAR
  :GEN:COUNts?                    ; emit / sup_dsd / sup_dop + flags
  :VOL:MAILbox?                   ; renamed from GENerator:VOLume?
```

## Removed outright

- `DEBUG:GENerator:DOPpRObe?` — one-off investigation of a closed DoP-latch
  artifact (27 509 vs 238 frames); git history keeps it.
- `DEBUG:GENerator:STATe:REJect?` — replace with a real SCPI error: a rejected
  FGEN state write pushes `-221` carrying the reject code in `SYS:ERRor`.
- `DAC:VOLume:BUTTon`, `DAC:VOLume:BUTTon:STEP` — always on, fixed step.
- `UPS:PHASe` from the product tree (now `DEBUG:UPS:PHASe`).
```
