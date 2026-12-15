# ClearSoundDac release 2026.12.15.25-ab27dda

Product build. Full 800 MHz release-gate qualification passed on the flashed
release image; debug build also passed the same full gate. DFU artifact built
from the gated release `.xe`.

## Build

- app sources: `ab27dda` (clean tree at configure for both builds)
- lib_xua: `2db31e2c` (DoP detect only at 176.4 kHz / 352.8 kHz)
- flags (both builds): `PCM_DSP_EN=1 CSD_DIAG_MIDI=1 CSD_GEN_EN=1 MIXER=1
  MAX_MIX_COUNT=0 CSD_IDLE_POWER CSD_PW_TRACE CSD_SRC_EN=1 CSD_SRC_ASYNC`;
  release adds `SPECIALTYCIRCUITS_RELEASE`
- release `.xe`: `2026.12.15.25-ab27dda`, md5 `cd2141f31ff99017c8acd283f9560b41`,
  6 032 068 B (container)
- debug `.xe`: `2026.12.15.26-ab27dda`, md5 `9e157350f48985ca4d42b59823b4326a`,
  6 149 724 B (container)
- board clock: 800 MHz (`.xn` SystemFrequency="800MHz")

## Artifacts

- `csd-dfu-upgrade-2026.12.15.25-ab27dda.bin` — 307 200 B,
  md5 `4ac810353413822258bdc8ebcc09b911`
- Generated from the gated release `.xe` with
  `xflash --factory-version 15.3 --upgrade 1 <release.xe> -o <bin>`.
- `.xe` containers stay out of git.

## Qualification (flashed images, 800 MHz)

Release image `2026.12.15.25-ab27dda`:

- SCPI 75/75, bit-perfect wire 32/32, acoustic 32/32, regression 7/7, FGEN 53/53
- DoP suite 12/12: DoP64 acoustic 176.4 kHz ST/EQ, DoP128 acoustic 352.8 kHz
  ST/EQ (1 kHz), PCM<->DoP switching at all 8 rates (176.4/352.8 sequence
  `[0,1,0,1,0]`; all other rates stay `[0]`)
- fault-injection checks: all CAUGHT; mixer-gain checks PASS
- max-stress gate 8/8 PASS (EQ at per-rate tap cap with SRC active)
- DoP EQ bypass gate PASS

Debug image `2026.12.15.26-ab27dda`:

- SCPI 75/75, bit-perfect wire 32/32, acoustic 32/32, DoP 12/12, regression 7/7,
  FGEN 53/53; fault/mixer checks PASS
- max-stress gate 8/8 PASS; DoP EQ bypass gate PASS

## Changes in this release

- Restored tile[0] EQ DoP bypass in the EQ workers; DoP marker detection runs
  only at DoP64 (176.4 kHz) and DoP128 (352.8 kHz); lib_xua DoP detection is
  gated to those two carrier rates.
- Fixed 1 kHz EQ volume-offset log2 minimax coefficients and min-phase Q30
  magnitude squaring overflow in the EQ generator.
- Added EQ worker fast run path and removed the unused legacy tile[1] EQ
  handoff call when SRC does not own the feed, fixing 384 kHz EQ timing
  fragility in the release build.
- Added DoP qualification suite: DoP64/DoP128 acoustic loopback with 1 kHz and
  continuous-stream PCM<->DoP switching at every supported rate.
- Qualification rigs use release-visible `DIAG:SRC:PHASE`; max-stress gate added.

## Notes

- Bench flashing during qualification used the factory leg (`flash_dev.sh`);
  the data partition/trims were preserved.
- DFU upgrade path artifact generated; not exercised twice on this board in
  this qualification run.
