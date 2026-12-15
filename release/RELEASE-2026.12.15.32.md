# ClearSoundDac release 2026.12.15.32-30bdf37

Item 15 release: isolate legacy tile[1] EQ engine from the feed task. Full
800 MHz release qualification passed (RC=0) on the flashed release image.

## Build

- app `30bdf37` (clean tree at configure), lib_xua `2db31e2c`
- release `.xe`: `2026.12.15.32-30bdf37`, md5 `64199ec0838cf720ffdc72f5a29d2868`,
  6 032 248 B
- DFU bin `csd-dfu-upgrade-2026.12.15.32-30bdf37.bin`: 307 200 B,
  md5 `68a0aab6f1b6fb50767fe2e1b0f0ed4c`

## Qualification (800 MHz release image)

- SCPI 75/75; bit-perfect 32/32; acoustic 32/32; DoP 12/12; regression 7/7;
  FGEN 53/53; fault-injection all CAUGHT; mixer-gain PASS (RC=0,
  `item15_full.log`)
- max-stress gate 8/8 PASS (`item15_stress.log`)

## Change

- `csd_dsp.xc`: removed tile[1] biquad/fd engine entry points, CSD_ENGINE_*
  macros and the compiled-out inline EQ branch; `csd_dsp_eq_task` is now a
  pure SRC feed pump (resync on config/kernel seq change, no engine
  config/engage). Tile[0] EQ remains the only EQ engine; SRC feed ownership
  and ordering are unchanged.
