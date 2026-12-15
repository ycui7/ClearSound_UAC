# ClearSoundDac release 2026.12.15.52-72403e1

Boot and DFU output-glitch fix. Full 800 MHz release qualification passed
(RC=0) on the flashed release image.

## Build

- app `72403e1` (clean tree at configure)
- lib_xua `54f289af` (adds weak `xua_user_pre_reboot` hook)
- release `.xe`: `2026.12.15.52-72403e1`, md5 `3a16f159dac0253259e5cb5032435f59`,
  6 067 564 B
- DFU bin `csd-dfu-upgrade-2026.12.15.52-72403e1.bin`: 307 200 B,
  md5 `aa6829693e3eec6784cbe2eabe9ca6e1`

## Qualification (800 MHz release image)

- SCPI 75/75; bit-perfect 32/32; acoustic 32/32; DoP 12/12; regression 7/7;
  FGEN 53/53; fault-injection all CAUGHT; mixer-gain PASS (RC=0,
  `item18_bootdfu_full.log`)
- Acoustic loopback (mic card3) around boot and DFU:
  - before fix: boot burst RMS ~-23 dBFS peak 0.28; DFU-exit burst RMS ~-23 dBFS
  - after fix: boot max 0.0047 (RMS floor ~-52 dBFS); DFU-exit max 0.0065
    (RMS floor ~-52 dBFS)

## Change

- `csd_AudioHwInit` holds codec reset/AMP_EN low 20 ms at boot, releases codec
  reset but keeps AMP_EN low through init.
- `UserAudioStreamState` (lib_xua stream-state callback) gates AMP_EN to active
  host streams only and ignores callbacks during the first 1.5 s boot settle.
- `xua_user_pre_reboot` (new lib_xua weak hook, app tile[0] implementation)
  drives AMP_EN low + codec GPIO low and asks the codec server to assert fast
  system mute (reg 6 rate 7 + reg 7 MUTE, 25 ms ramp) before DFU reboot.
- Tile[0] server drives AMP_EN low/codec reset at task entry, before the QSPI
  identity read.
