# ClearSoundDac release 2026.12.15.28-e8a9251

Item 13 release: double-buffered tile[0] EQ kernel store. Full 800 MHz release
qualification passed (RC=0) on the flashed release image.

## Build

- app `e8a9251` (clean tree at configure), lib_xua `2db31e2c`
- release `.xe`: `2026.12.15.28-e8a9251`, md5 `02f5fe77502bfeda321ccbf778908d55`,
  6 035 144 B
- DFU bin `csd-dfu-upgrade-2026.12.15.28-e8a9251.bin`: 307 200 B,
  md5 `3328265196d6f4b2aeeb31de94de12d2` (xflash 15.3 upgrade 1 from the gated .xe)

## Qualification (800 MHz release image)

- SCPI 75/75; bit-perfect 32/32; acoustic 32/32; DoP 12/12; regression 7/7;
  FGEN 53/53; fault-injection all CAUGHT; mixer-gain PASS (RC=0, log
  `/home/ycui/workspace/csd-tools/qual/item13_full3.log`)
- live upload gate `tests/eq_live_upload_gate.py`: PASS (24 rapid 4096-tap
  live uploads while streaming, gain 0.500 across all windows)

## Change

- `csd_eq_t0.c`: kernel store split into bank A (`t0_k_word`, original address)
  and bank B (`t0_k_word_b`, `.dp.bss.large`); control writer fills `t0_k_ws`
  and `t0_k_publish()` atomically selects `t0_k_pub` + sequence under a memory
  barrier; workers copy from `t0_k_pub`. Flash load, save, coef_write, restore
  and enable all use the write bank.
- `tests/eq_live_upload_gate.py`: new live-upload stress gate.
