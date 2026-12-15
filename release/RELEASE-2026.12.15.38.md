# ClearSoundDac release 2026.12.15.38-5257a29

Item 17 fix: REG-05 MCLK-change pop suppression via real volume ramp down,
clock switch, volume ramp up. Full 800 MHz release qualification passed
(RC=0) on the flashed release image.

## Build

- app `5257a29` (clean tree at configure), lib_xua `2db31e2c`
- release `.xe`: `2026.12.15.38-5257a29`, md5 `1b54397151c9d00f1729fe61f4f9b4aa`,
  6 041 812 B
- DFU bin `csd-dfu-upgrade-2026.12.15.38-5257a29.bin`: 307 200 B,
  md5 `c5c15edc471e00d09da1adf254f9122f`

## Qualification (800 MHz release image)

- SCPI 75/75; bit-perfect 32/32; acoustic 32/32; DoP 12/12; regression 7/7;
  FGEN 53/53; fault-injection all CAUGHT; mixer-gain PASS (RC=0,
  `item17_fix_full2.log`)
- REG-05: switch_pk=-69.8 dBFS vs ambient=-70.1 dBFS (delta=+0.3 dB,
  limit <=+8 dB). Repeated direct captures: all deltas <= +0.9 dB.

## Change

- `clearsounddac_board.xc` + `.h`:
  - `csd_AudioHwConfig_Mute`: set reg 6 fastest `VOLUME_RATE` (7), assert
    system mute, wait 20 ms for the soft-mute ramp to reach -inf (the old
    15 ms at boot rate 2 left the ramp mid-travel), then drive shared analog
    volume reg 3 to its floor (-24 dB) through the tile[0] I2C owner.
  - `csd_AudioHwConfig_UnMute`: restore volume through `vol_apply_all` from
    live host/button/trim state (no stale snapshot), clear mute, wait 20 ms
    ramp-up, restore boot VOLUME_RATE (2).
  - New `AUDIOHW_CMD_CFG_VOL_MIN` / `AUDIOHW_CMD_CFG_VOL_RESTORE` commands
    keep the volume dedupe cache coherent and preserve REG-07 volume split.
