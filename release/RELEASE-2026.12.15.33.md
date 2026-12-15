# ClearSoundDac release 2026.12.15.33-2a74179

Item 16 release: shared SRC input FFT per block across polyphase phases.
Full 800 MHz release qualification passed (RC=0) on the flashed release image.

## Build

- app `2a74179` (clean tree at configure), lib_xua `2db31e2c`
- release `.xe`: `2026.12.15.33-2a74179`, md5 `d68aba9082b676e21cc218ad42f79a1c`,
  6 032 292 B
- DFU bin `csd-dfu-upgrade-2026.12.15.33-2a74179.bin`: 307 200 B,
  md5 `b257d79c08bd3b63a88822f75a6eaaf2`

## Qualification (800 MHz release image)

- SCPI 75/75; bit-perfect 32/32; acoustic 32/32; DoP 12/12; regression 7/7;
  FGEN 53/53; fault-injection all CAUGHT; mixer-gain PASS (RC=0,
  `item16_full3.log`)
- max-stress gate 8/8 PASS (`item16_stress.log`)

## Change

- `csd_src_block.c`: one `fd_block_fir_add_data` + shared input FFT per block
  per channel; each phase runs `fd_block_fir_compute` on the shared phase-0
  input state with its own filter; bank geometry guard enforces equal
  td_block_length/block_count; `s_xt_out` and probe stores gated on
  `s_probe_on`; boundary-entry latch moved out of phase loop.
