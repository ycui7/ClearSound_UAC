# ClearSoundDac release 2026.12.15.30-7a8b1b4

Item 14 release: restore full-size tile[1] DSP kernel stores. Full 800 MHz
release qualification passed (RC=0) on the flashed release image.

## Build

- app `7a8b1b4` (clean tree at configure), lib_xua `2db31e2c`
- release `.xe`: `2026.12.15.30-7a8b1b4`, md5 `908420b3e1cc406a2cb3d282402838aa`,
  6 035 160 B
- DFU bin `csd-dfu-upgrade-2026.12.15.30-7a8b1b4.bin`: 307 200 B,
  md5 `405ce51004f9163054eb826c7afdd1a8` (xflash 15.3 upgrade 1 from the gated .xe)

## Qualification (800 MHz release image)

- SCPI 75/75; bit-perfect 32/32; acoustic 32/32; DoP 12/12; regression 7/7;
  FGEN 53/53; fault-injection all CAUGHT; mixer-gain PASS (RC=0, log
  `/home/ycui/workspace/csd-tools/qual/item14_full8.log`)
- Symbol address diff vs v1.7.1 `.xe`: 0 moved symbols (tile layout unchanged)

## Change

- `csd_dsp_store.c`: restored `csd_k_word[CSD_KERNEL_MAX_TAPS]`,
  `csd_k_live[CSD_KERNEL_MAX_TAPS]`, `csd_fir_hist[2][CSD_KERNEL_MAX_TAPS]`
  (4096) in `.dp.bss.large`, matching the declarations in `csd_dsp_bq.c`.
  The dormant tile[1] engine can no longer overflow the section if re-enabled.
