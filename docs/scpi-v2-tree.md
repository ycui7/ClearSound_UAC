# ClearSound DAC SCPI v2 — clean tree (for review)

Legend: `A|B` = legal values · `|` separates set | query · `[x]` optional arg ·
`(action)` = no query · queries return the same path with `?`.
Case: mandatory part UPPER, optional part lower.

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
  :VOLume:BUTTon  0|1             | :BUTTon?     ; button-controlled adjustment enable
  :VOLume:BUTTon:STEP <n>         | :STEP?
  :REGister:READ?  <addr,…>                     ; -200 if the bus cannot answer
  :REGister:WRITe  <b64 pairs>                  ; applied in order, not atomic

ADC                               ; reserved
  :STATe?                         ; always 0 until the block exists

UPSamplER
  :STATe   0|1        | :STATe?
  :RATio?                         ; 1|2|4|8, derived from the host rate
  :WIRERate?                      ; "in_hz,out_hz"
  :LATency?                       ; D in wire samples
  :PHASe   0..7|AUTO  | :PHASe?   ; "phase,ratio,mode"  (bench)
  :KERnel  <b64>      | :KERnel?
  :KERnel:FORMat?                 ; container description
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

DIAG                              ; service/bench only, release-stripped
  :UPS:INFO?       :UPS:BASE?     :UPS:PACE?    :UPS:CLK?    :UPS:DIVider?
  :UPS:POP?        :UPS:FEED?     :UPS:EV?      :UPS:SNap?
  :UPS:PROBe 0|1                  ; bit-exact rings (heap-permitting)
  :DSP:WITness:CLEAR              (action)
  :SEG?  :SEG:CLEAR
  :REPly?
  :MIX:FRAMes?  :MIX:BUSY?  :MIX:HWCFg?  :MIX:DACPeak?  :MIX:DACPeak:CLEAR
  :I2S?  :I2S:CLEAR
  :GEN:COUNts?  :GEN:VOLume?  :GEN:DOPprobe?  :GEN:STATe:REJect?
```

## Deprecated aliases (kept one release, then removed)

`DIAG:DSP:PRESet(?)` → `UPS:STATe` + `EQ:STATe` macro · `DIAG:UPSAMPLing:*` →
`UPS:*` (`STATE?` → `DIAG:UPS:SNap?`) · `DIAG:DSP:COEFFicient*` → `EQ:KERnel*` ·
`DIAG:FILTer:*` → `DAC:FILTer` · `DIAG:IDENTity:*` → `SYS:FIRMware?` (plus
`*IDN?`) · `REGister:*` → `DAC:REGister:*` · `GENerator:*` → `FGEN:*` ·
`MIXer:GAIN:*` → `MIX:GAIN:*` · `VOLume:TRIM:*` → `DAC:VOLume:OFFSet:*` ·
`POWER:TIMEout(?)` → `AMP:POWer:TIMeout` · `PERSISTence:SAVE` →
`SYStem:PERSist:SAVe` · `DEBUG:*` → `DIAG:*`.

## Three calls embedded above (strike if you disagree)

1. `DAC:REGister:*` rather than `DIAG:REGister:*` — the map is the codec's.
2. `PRESet` demoted to a macro; `UPS:STATe` + `EQ:STATe` are the real controls.
3. `AMP:POWer:*` (subnode) rather than a separate `POWer` root.
