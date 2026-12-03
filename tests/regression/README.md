# ClearSound DAC — Regression Test Catalog

This directory maintains automated regression tests for every bug fixed in the ClearSound DAC firmware.
**Rule**: Whenever a bug is fixed, add a `REG-XX` check to [`suite.py`](suite.py) and document it in the table below.

## Running the Regression Suite

```bash
# Standalone (during development, allows -dirty version):
/home/ycui/benchy-venv/bin/python3 tests/regression/suite.py --allow-dirty

# Via unified runner (enforces clean release version):
/home/ycui/benchy-venv/bin/python3 tests/run_all.py --only regression
```

## Fixed Issue Catalog

| ID | Version | Symptom | Root Cause | Fix | Automated Check |
|---|---|---|---|---|---|
| **REG-01** | v1.1 | −67 dB 5–15 kHz spurs at 176.4/192 kHz (`SRC=OFF`) | Default ES9219Q `DPLL_BW_SERIAL` (`0x0C=0x5A`) too narrow at `256*fs` | Set `0x0C=0xFA` when `mClk == 256*samFreq`, `0x5A` elsewhere (`clearsounddac_board.xc`) | `reg01_dpll_bw_192k` + acoustic −90 dB gate |
| **REG-02** | v1.0 | 352.8/384 kHz silent (`0x40` DPLL unlocked) | ES9219Q `128FS_MODE` (`0x0A` bit 4) never enabled | Set `0x0A=0x12` when `mClk == 128*samFreq`, `0x02` elsewhere (`clearsounddac_board.xc`) | `reg02_128fs_mode_384k` |
| **REG-03** | v1.3 | Intermittent USB playback deadlock on rapid `44.1k <-> 48k` switches (`SRC=ON`) | `src_reset_state()` cleared ring state concurrently with `s_in_feed`; overflow left `g_csd_ffilled` stale | Quiesce `s_in_feed` via `s_snap_freeze` in `src_reset_state()` (`csd_src_block.c`) | `reg03_rapid_mclk_switch` + `tests/stress/rate_switch.py` |
| **REG-04** | v1.3 | First stream after IDLE power-saving wake is silent (including across `fs` change) | `CSD_PW_CMD_VOL_RESTORE` called `vol_apply_host_mute(host_muted)` which no-oped due to dedupe, leaving reg `0x07` muted | Unconditionally write reg `0x07` and restore `0x0A`/`0x0C` on wake (`clearsounddac_board.xc`) | `reg04_idle_wake_immediate_audio` |
| **REG-05** | v1.4 | Audible pop during MCLK change (`44.1k <-> 48k`) and stream restarts | `sw_pll_fixed_clock(mClk)` ran with 0 ms mute-ramp settle and 0 ms PLL settle | Add 15 ms mute-ramp settle in `csd_AudioHwConfig_Mute()` and 15 ms PLL settle after `sw_pll_fixed_clock(mClk)` | `reg05_mclk_change_no_pop` |
| **REG-06** | v1.2 | Release builds carried `-dirty` version suffix / 600 MHz regex matched XML comment | `CMakeLists.txt` matched `SystemFrequency="600MHz"` inside comment | Dedicated `ClearSoundDac_600MHz.xn` + `-DCSD_CLOCK_600MHZ=1` + clean `*IDN?` gate | `reg06_no_dirty_version` |
| **REG-07** | v1.1 | Host USB Master volume scaled in XMOS mixer (breaking bit-perfect) and Speaker volume stepped without ramp | `XUA_OUT_VOLUME_IN_MIXER=1` routed all channels to mixer | Split `ch 0` (Master -> ES9219Q) vs `ch >= 1` (Speaker -> mixer with exponential ramp in `mixer.xc`) | `reg07_usb_volume_split` + `tests/bitperfect/suite.py::run_mixer_gain_checks` |
