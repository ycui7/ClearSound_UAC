// Copyright 2024 XMOS LIMITED.
// This Software is subject to the terms of the XMOS Public Licence: Version 1.

#include <xs1.h>
#include "xassert.h"
#include "i2c.h"
#include <platform.h>
extern "C" {
    #include "sw_pll.h"
}

#include "es9219q.h"
#include "clearsounddac_board.h"
#include "csd_eq_t0.h"
#include "csd_eq_gen.h"
#include "csd_version.h"
#include "csd_identity.h"     /* AUDIOHW_CMD_IDENTITY server: identity accessors */
#include "button_debounce.h"
#include "button_pair_fsm.h"
#include "xua_defs.h"
/* Power actuator command codes (CSD_PW_CMD_*). Included OUTSIDE the PCM_DSP_EN
 * gate on purpose: pw_execute_cmd() is compiled whenever CSD_IDLE_POWER is set,
 * and it needs these defines whether or not the DSP is built. Keeping it inside
 * the gate makes a PCM_DSP_EN=0 build fail with "undeclared CSD_PW_CMD_VOL_MIN". */
#ifdef CSD_IDLE_POWER
#include "csd_power_state.h"
#endif
#include "csd_trim_store.h" /* L/R trim persistence: this task is the ONLY
                             * caller -- the SQI ports live on this tile. See
                             * csd_trim_store.h. Moved OUT of the PCM_DSP_EN
                             * gate: the trim handlers run in every build, so
                             * the declarations must too (basic-build fix). */
#include "csd_gen.h"   /* trim conversion decls: the board's trim handlers run
                        * in every build and the header is scalar-only control
                        * surface (csd_gen.xc is the only TU that pulls the core
                        * tables). Moved out of the CSD_GEN_EN gate -- the
                        * generator FEATURE stays off in basic builds. */
#if PCM_DSP_EN
#include "csd_dsp.h"
#ifdef CSD_SRC_EN
#include "csd_src_block.h"     /* the upsampling DSP block engine: option + fabric surface */
#ifdef CSD_SRC_ASYNC
/* lib_xua audiohub's runtime USB->I2S ratio (xua_audiohub.xc). File scope:
 * xcc refuses function declarations in local scope. */
void xua_csd_set_usb_ratio(unsigned r);
#endif
#endif
#include "csd_power_state.h"        /* csd_mb_note_hwcfg: proves the bring-up ran */
#endif
#include "csd_vol_mailbox.h"
#ifdef CSD_IDLE_POWER
#include "csd_power.h"
#endif /* chanend diet 2026-11-04: ep0 (tile[0]) posts
                              * host volume/mute here; this task drains it in
                              * its select loop. Same tile, so a static is
                              * visible to both -- see csd_vol_mailbox.h. */

#include <debug_print.h>
#include <math.h>
#include <stdio.h>
#include <xscope.h>
#include <print.h>
#include <stdlib.h>

/* REVERT(dp168 2026-11-13): CSD_SRC_ASYNC was only ever passed through the
 * phantom EXTRA_BUILD_FLAGS — every #ifdef CSD_SRC_ASYNC region in the app
 * and lib compiled OUT (verified: symbol table + link of both worlds).
 * Forcing it here, where the arm path lives. */
#ifndef CSD_SRC_ASYNC
#define CSD_SRC_ASYNC 1
#endif

//#define SC_COLOR_DEBUG_OUTPUT

#ifdef SC_COLOR_DEBUG_OUTPUT
#define ANSI_RED        "\x1b[31m"
#define ANSI_GREEN      "\x1b[32m"
#define ANSI_YELLOW     "\x1b[33m"
#define ANSI_BLUE       "\x1b[34m"
#define ANSI_MAGENTA    "\x1b[35m"
#define ANSI_CYAN       "\x1b[36m"
#define ANSI_RESET      "\x1b[0m"
#else
#define ANSI_RED        ""
#define ANSI_GREEN      ""
#define ANSI_YELLOW     ""
#define ANSI_BLUE       ""
#define ANSI_MAGENTA    ""
#define ANSI_CYAN       ""
#define ANSI_RESET      ""
#endif

#define ES9219_USE_PLL_WITH_MCLK

/* Legacy colour/LED selector constants (LED_DSD_Mode, LED_samFreq, LED_Volume,
 * led_Red..led_White) removed with the dead AudioHwRemote_LED_Update ladder —
 * the display is the tile[0] state machine (LED_ST_* + rate tier). */

// DAC I2C lines
on tile[0]: port p_i2c_scl = PORT_I2C_SCL;
on tile[0]: port p_i2c_sda = PORT_I2C_SDA;

on tile[0]: in buffered port:1 p_butt_up    = PORT_BUTTON_UP; 
on tile[0]: in buffered port:1 p_butt_down  = PORT_BUTTON_DOWN; 

// DAC AMP reset line
on tile[0]: out port p_codec_reset  = PORT_CODEC_RST_N;
on tile[0]: out port p_led_024      = XS1_PORT_4F;
on tile[0]: out port p_led_35       = XS1_PORT_4E;
on tile[0]: out port p_led_d3g      = PORT_LED_D3G;

/* QSPI clock block for the L/R trim journal (TODO item 3), on the tile whose
 * ports quadflashlib drives. Must be an XC-declared clock: xmap claims the
 * hardware block and hands out a real handle; a raw XS1_CLKBLK_n integer
 * from C is unowned and fl_connect dies with ET_ILLEGAL_RESOURCE
 * (measured 2026-11-01).
 *
 * Must be BOUND -- xmap does not auto-allocate clocks; leaving it unbound is
 * "clock c_trim_qspi is uninitialized". The number is sourced, not guessed,
 * because three builds were lost guessing it:
 *
 *   tile[0] clock owners, per tile:
 *     4  tx_usb_clk   lib_xud/src/core/XUD_Main.xc:72  (USB_TILE = tile[0])
 *     5  rx_usb_clk   lib_xud/src/core/XUD_Main.xc:73  (USB_TILE = tile[0])
 *   1/2/3 (uac_hwresources.h: SPDIF, MCLK, I2S bit) live on the AUDIO IO
 *   tile, which in this app is tile[1] -- they do NOT compete here. That
 *   distinction is the whole reason an earlier revision picked 4 believing it
 *   free: it read uac_hwresources.h and never lib_xud. SPDIF is compiled out
 *   anyway (XUA_SPDIF_TX_EN = 0).
 *
 * Block number, settled by measurement (four builds):
 *   4, 5 -> duplicate of lib_xud's tx/rx_usb_clk (XUD_Main.xc:72-73, bound on
 *           USB_TILE = tile[0]).
 *   6    -> xmap ACCEPTS it and the device then dies in `c_trim_qspi[ctor]`
 *           with ET_ILLEGAL_RESOURCE. XS1_CLKBLK_6/7 are defined in the
 *           shared xs2a/xs3a headers (0x606/0x707), so the header does not
 *           tell you the XU316 per-tile ceiling -- only running it does.
 *   2    -> also claimed on this tile: main.xc:207 binds CLKBLK_MCLK as
 *           clk_audio_mclk_usb on XUA_XUD_TILE_NUM. Auditing
 *           uac_hwresources.h alone misses this.
 *
 * So tile[0] owns 2 (MCLK, USB side), 4, 5. 3 is the pick: it is lib_xua's
 * own convention for the flash library (uac_hwresources.h:
 * CLKBLK_FLASHLIB = XS1_CLKBLK_3, which is what lib_dfu's runtime writer
 * uses), and the block that number nominally denotes -- the I2S bit clock --
 * is bound on the AUDIO IO tile (tile[1]), a different tile, and clock blocks
 * are per-tile resources. If a future config claims 3 here, xmap names the
 * owner and the number moves. */
on tile[0]: clock c_trim_qspi = XS1_CLKBLK_3;
// on tile[0]: out port p_led_1        = XS1_PORT_8D;


// CODEC Reset bit mask
#define CODEC_RELEASE_RESET      (0x30) // Release codec from reset

/* ---- LED status display + mute indicator ------------------------------
 * bring-over fd9242e (board-proven), adapted: mute-blue joins the same
 * state machine so display arbitration lives in exactly one place.
 * RGB dies common-anode to 3.3VD -> driven-LOW = lit.
 * Datasheet pin table (XU316-1024-QF60A):
 *   4F: b1=X0D29 D1-R   b2=X0D30 D1-B   b3=X0D31 D2-G
 *   4E: b2=X0D32 D2-B   b3=X0D33 D2-R          (b0/b1 not bonded)
 *   8D: b4=X0D40 DAC_MUTE_N  b5=X0D41 AMP_EN  b6=X0D42 D1-G  b7=X0D43 D3-R
 *   1A: X0D00 D3-G (PORT_LED_D3G)
 * D3-B unwired (R36.1 floats). CODEC_RELEASE_RESET 0x30 keeps mute_n/amp_en
 * high. Display priority: mute-blue > chipid-fail > bypass-3s > rate tier > off.
 * Sole writer of these ports and of reg 7: AudioHwRemoteTile0. */
#define LED_ST_SOLID_RED     0   /* power-on default: all three red solid */
#define LED_ST_CHIPID_FAIL   1   /* chip-ID unreadable: blink red forever */
#define LED_ST_BYPASS        2   /* PLL bypassed: blink red 3 s, then normal */
#define LED_ST_ALL_OFF       3   /* DAC healthy, no rate from host yet */
#define LED_ST_RATE          4   /* rate tier display */
#define LED_ST_MUTED         5   /* host mute: only blue dies lit */

#define LED_8D_OFF_BITS (0xC0)    /* D1-G, D3-R high = off */

/* Host mute intent + display state. Written only by AudioHwRemoteTile0. */
static unsigned host_muted = 0;

/* ---- upsampling option: XMOS 8x + ES9219Q internal FIR bypass -------------
 *
 * ONE flag covers both halves because they are one decision, not two: feeding
 * the chip 8x data while its own oversampling FIR is still engaged would
 * interpolate twice and produce nonsense, and bypassing the FIR without 8x
 * data starves the modulators (datasheet v1.3 p22, Table 3 p13). There is
 * deliberately no way to set them apart.
 *
 * DEFAULT IS OFF. s_osf_want/s_osf_applied start at 0, which keeps the
 * built-in filter -- the acoustically proven configuration.
 *
 * THE INTERLOCK. Bypass is granted only when the codec is actually being fed a
 * 384 kHz or 352.8 kHz frame clock, as reported by tile[1] after AudioHwConfig.
 * Anything else is refused and the built-in filter stays on, because at a
 * 48 kHz frame clock the chip would be starved by a factor of 8 -- silent
 * corruption, not degraded sound. A refusal increments s_osf_refusals so the
 * rig can tell "off" from "asked for and denied".
 *
 * These live on tile[0]: the I2C server is the only writer of codec registers,
 * and the OSF bit is forced in its REGWR handler (see below) so that a rate
 * change or a mute from tile[1] cannot quietly undo the bypass. */
static unsigned s_osf_want     = 0;   /* requested by the config option   */
static unsigned s_osf_applied  = 0;   /* what reg 7 bit 3 actually holds  */
/* Operator-disable latch. DIAG:SRC:STATe 0 is the operator's LAST
 * explicit word: it must beat both the persisted journal (a lagged or failed
 * flash write left the old enable coming back through TRIM_UPS_GET) and the
 * board's own rate-change re-grant (DAC_UPS_SET(1,0) re-publishes
 * s_osf_want=1, and the TRIM_UPS_GET OR-in used to feed that straight back
 * into csd_AudioHwConfig -- a want bit that is only ever OR-ed in can never
 * return to 0). The want=0 branch of UPS_SET is the only writer of 1 (only
 * the SCPI disable path sends want=0); an explicit STATe 1 with persist=1
 * clears it, the board's persist=0 re-grant must not. Boot default 0
 * honours the persisted intent. */
static unsigned s_osf_session_off = 0;
static unsigned s_osf_force_landed = 0; /* last config really forced the wire
                                         * rate (samFreq != host_hz): the ONLY
                                         * legitimate cause of a family frame
                                         * clock. A 384 kHz HOST stream puts
                                         * s_hwcfg_samfreq at 384000 with no
                                         * resampling at all, and bypassing
                                         * the codec OSF FIR there starves the
                                         * modulators -- the 384 kHz silence. */
static unsigned s_hwcfg_samfreq = 0;  /* frame clock tile[1] configured   */
static unsigned s_osf_refusals = 0;   /* enable attempts denied           */

static unsigned csd_osf_bits(void)
{
    return s_osf_applied ? ES9219Q_BYPASS_OSF_BIT : 0u;
}

/* ---- FIR filter preset (owner request 2026-11-16) ------------------------
 * Runtime-selected ES9219Q 8x FIR: reg 7 bits [7:5]. The compile-time macro
 * is the BOOT default only (variant images keep their identity); the
 * two-button hold and DIAG:FILTer toggle this at runtime. Every reg-7 write
 * composes its top bits from here (see csd_reg7_compose), so no call site
 * can desync the filter from the reported state. Toggle = XOR 0xC0 flips
 * 3'b000 (linear phase) <-> 3'b110 (hybrid); the only two legal presets. */
static unsigned s_filter_bits = ES9219Q_FILTER_SHAPE;
static unsigned s_thd_en      = (ES9219Q_BYPASS_THD == 0) ? 1u : 0u;
static unsigned s_xtalk_en    = (ES9219Q_BYPASS_CT == 0) ? 1u : 0u;
static int      s_thd_c2[2]   = {0, 0};
static int      s_thd_c3[2]   = {0, 0};
static int      s_xtalk_sc[2] = {0, 0};
static unsigned led_state  = LED_ST_SOLID_RED;
static unsigned led_on     = 1;      /* blink phase (error states) */
static unsigned led_flt_on = 1;      /* blink phase: D2-B linear-phase flash */
static unsigned led_tier   = 0;      /* last rate tier */
/* Last 8D reset word requested by GPIO_WR bank 0; the renderer ORs LED bits
 * on top of it so both intents compose inside the one writer task. */
static unsigned gpio_8d_reset = 0u;   /* boot: codec held in reset, AMP off */
static unsigned g_boot_ticks = 0u;    /* ms since tile[0] server start, capped */

/* One writer for all four LED ports: render the current display state. */
static void led_write_words(unsigned v4f, unsigned v4e, unsigned v8d, unsigned d3g)
{
    p_led_024    <: v4f;
    p_led_35     <: v4e;
    p_codec_reset <: (gpio_8d_reset & 0x3F) | (v8d & 0xC0);  /* reset bits from GPIO_WR, LED bits here */
    p_led_d3g    <: d3g;
}

static void led_render(void)
{
    unsigned v4f, v4e, v8d, d3g;
    switch (led_state) {
        case LED_ST_MUTED:       /* every lit die is blue */
            v4f = 0x0B; v4e = 0x0B; v8d = LED_8D_OFF_BITS; d3g = 1;
            break;
        case LED_ST_CHIPID_FAIL:
        case LED_ST_BYPASS:
            if (led_on) { v4f = 0xD; v4e = 0x7;  v8d = 0x70; d3g = 1; }  /* D1-R, D2-R, D3-R */
            else        { v4f = 0xF; v4e = 0xF;  v8d = LED_8D_OFF_BITS; d3g = 1; }
            break;
        case LED_ST_ALL_OFF:
            v4f = 0xF; v4e = 0xF; v8d = LED_8D_OFF_BITS; d3g = 1;
            break;
        case LED_ST_RATE:
            /* Words verified against the XU316-1024-QF60A datasheet pad table +
             * current ASB netlist (LOW = lit): 4F{b1 D1-R, b2 D1-B, b3 D2-G},
             * 4E{b2 D2-B, b3 D2-R}, 8D{b6 D1-G, b7 D3-R}, 1A{D3-G}. Tiers accumulate. */
            switch (led_tier) {
                case 1:  v4f = 0xF; v4e = 0xF; v8d = 0xB0; d3g = 1; break; /* D1-G */
                case 2:  v4f = 0x7; v4e = 0xF; v8d = 0xB0; d3g = 1; break; /* +D2-G */
                case 3:  v4f = 0x7; v4e = 0xF; v8d = 0x00; d3g = 0; break; /* +D3 yellow (D3-R b7 low, D3-G low) */
                default: v4f = 0x7; v4e = 0xF; v8d = 0xB0; d3g = 0; break; /* tier4/DSD: all green */
            }
            break;
        default:                 /* SOLID_RED */
            v4f = 0xD; v4e = 0x7; v8d = 0x70; d3g = 1;
            break;
    }
    /* EQ-enabled indication: D2 blue (4E b2, active-LOW) flashes at 1 Hz
     * while EQ is enabled. Lowest display priority -- muted (blue-solid owns
     * the die) and the error states keep their proven display untouched. */
    if ((led_state == LED_ST_RATE || led_state == LED_ST_ALL_OFF ||
         led_state == LED_ST_SOLID_RED) &&
        csd_eq_t0_get_en()) {
        if (led_flt_on) v4e &= ~0x4u;   /* lit  (drive low) */
        else            v4e |=  0x4u;   /* dark               */
    }
    led_write_words(v4f, v4e, v8d, d3g);
}

static inline void ES9219Q_REGREAD(unsigned reg, unsigned &val, client interface i2c_master_if i2c)
{
    i2c_regop_res_t result;
    val = i2c.read_reg(ES9219Q_I2C_DEVICE_ADDR, reg, result);
}

/* Register-write log (see AUDIOHW_CMD_REGS_CLEAR/GET). Single choke point:
 * every codec write in this file goes through ES9219Q_REGWRITE or the PLL
 * variant below, so the ring is complete by construction. Bounded, no
 * allocation, no blocking -- safe on the I2C server. */
#define CSD_REGLOG_N 512u
static unsigned s_reglog_r[CSD_REGLOG_N];
static unsigned s_reglog_v[CSD_REGLOG_N];
static unsigned s_reglog_n = 0u;
static void reglog_put(unsigned r, unsigned v)
{
    const unsigned n = s_reglog_n;
    if (n < CSD_REGLOG_N) { s_reglog_r[n] = r; s_reglog_v[n] = v; s_reglog_n = n + 1u; }
}

static inline void ES9219Q_REGWRITE(unsigned reg, unsigned val, client interface i2c_master_if i2c)
{
    reglog_put(reg, val);
    i2c.write_reg(ES9219Q_I2C_DEVICE_ADDR, reg, val);
}

static inline void ES9219Q_PLL_REGWRITE(unsigned reg, unsigned val, client interface i2c_master_if i2c)
{
    reglog_put(0x10000u | reg, val);      /* PLL/SYNC device, tagged */
    i2c.write_reg(ES9219Q_SYNC_I2C_DEVICE_ADDR, reg, val);
}

/* DFU pre-reboot hook (called from lib_xua dfu_user_pre_reboot on tile[0]):
 * drive AMP_EN low and hold the codec in reset through the port bits so the
 * output stage is silent while the DFU bootloader runs and at the next boot.
 * The next firmware boot re-initialises the codec and enables the amp last. */
/* Host audio stream state callback (lib_xua endpoint0, tile[0]). Enable the
 * amp only while a stream is active AND the boot settle window (1.5 s) has
 * elapsed; ignore the early enumeration/probe callback that otherwise turns
 * the amp on while the codec is still coming out of its stale DFU-exit state.
 * Turns it off when the host stops the stream or resets the bus. */
void UserAudioStreamState(int inputActive, int outputActive)
{
    /* Publish stream state to AudioHwRemoteTile0 (sole owner of gpio_8d_reset
     * and LED/codec-reset ports) via volatile tile[0] mailbox flag. */
    csd_t0_set_stream_active((inputActive || outputActive) ? 1u : 0u);
}

void xua_user_pre_reboot(void)
{
    /* Hand off AMP_EN off + codec reset + fast ES9219Q mute to the sole port
     * and I2C owner (AudioHwRemoteTile0) via volatile handshake flags. */
    csd_t0_set_pre_reboot_req(1u);
    timer t;
    unsigned t0, tn;
    t :> t0;
    while (!csd_t0_get_pre_reboot_ack()) {
        t :> tn;
        if ((int)(tn - t0) > 5000000) break;      /* 50 ms ceiling */
    }
}

/* The ONE composer for reg 7 (FILTER_SHAPE & SYSTEM_MUTE): filter bits from
 * s_filter_bits, OSF bit from csd_osf_bits(), everything else (mute etc.)
 * from the caller. This is both the single source of truth for the filter
 * state and the funnel that already denied call sites the OSF bit; the
 * REGWR proxy funnels through it too, so SCPI cannot desync the filter. */
static unsigned csd_reg7_compose(unsigned low)
{
    return (s_filter_bits & 0xE0u)
         | (csd_osf_bits() & 0x08u)
         | (low & ~0xE8u);
}

static void csd_reg7_write(unsigned low, client interface i2c_master_if i2c)
{
    ES9219Q_REGWRITE(ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE, csd_reg7_compose(low), i2c);
}

/* One implementation of the filter flip, shared by the button hold path and
 * the AUDIOHW_CMD_FILTER_TOGGLE (SCPI) path so the two can never drift. */
static void csd_filter_apply_toggle(client interface i2c_master_if i2c)
{
    s_filter_bits ^= 0xC0u;
    csd_reg7_write(host_muted ? ES9219Q_MUTE : ES9219Q_UNMUTE, i2c);
    led_render();     /* D2-B linear-phase flash follows the toggle now */
    debug_printf("FILTER_TOGGLE preset:%d\n", s_filter_bits >> 5u);
}

#define VOL_INTERNAL_MIN_DB8 (-64 * 256)
#define VOL_BTN_STEP_DB8     (256)

/* ---- Volume mixer (bring-over a5bc0ed, adapted). SOLE OWNER:
 * AudioHwRemoteTile0 — declared here only because XC takes file-scope
 * statics, not task-local functions. The host terms come from ep0's
 * AudioHwRemote_Volume_Update split words; the button term is a shared
 * offset, 0 dB at power-up, +/-1 dB (256) per press.
 * BUT_0 = X0D36/1M = UP (S2), BUT_1 = X0D37/1N = DOWN (S1); pad -> switch
 * -> R19/R20 -> 1.8VD so pressed = high, released floats -> pull-downs.
 * The SUM is kept inside internal limits 0..-64 dB (wider than the
 * USB-advertised -48..0) by coercing the BUTTON term only, never the host
 * term. Writes deduped at the register boundary (072111a). */
static int      volHostDl8[2] = {0, 0};       /* digital term per channel, 8.8 dB */
static int      volBtnDb8     = 0;            /* button offset, 8.8 dB */

/* L/R trim (TODO items 3+4, directive 2026-11-01) is NOT applied here.
 *
 * It was, in the first cut: added to the host/button terms that feed the
 * ES9219Q digital volume (regs 15/16) and the analog term (reg 3). Two
 * measurements on the bench killed that design:
 *   1. with MIXER=1, XUA_OUT_VOLUME_IN_MIXER is forced to 1, so lib_xua's
 *      ep0 sends SET_MIX_OUT_VOL and the AudioHwRemote_Volume_Update branch
 *      that reaches this code is never compiled. A verified host SET_CUR
 *      moved the mixer multiplier (0x20000000 -> 0x0809bcce -> 0x20000000,
 *      0 dB -> -12 dB -> 0 dB, rig/trim_path_probe.py) while regs 15/16 sat
 *      at their boot values. Hooking these terms could never satisfy
 *      "on every volume change" for the host path.
 *   2. reg 15/16 resolution is 0.5 dB/LSB, so the mandated 0.125 dB grid is
 *      physically inexpressible in the codec at all.
 * The trim is therefore CHIP REGISTER SETUP (owner directive 2026-11-04,
 * restated 2026-11-05: the mixer handles no trim, in zero audio-path
 * instructions): the shared part goes to MASTER TRIM (regs 17..20) via
 * csd_trim_master_trim_q31(), and each channel's own remainder goes to regs
 * 15/16 via csd_trim_channel_vol_step(), both applied by vol_apply_digital --
 * the one writer of those registers. csd_mix_apply_trim() is an IDENTITY
 * pass-through kept only so mixer.xc's call sites stay untouched; the multiply
 * behind CSD_TRIM_IN_AUDIO_PATH is now a build error, because with the
 * registers carrying per-channel attenuation it would apply the trim twice.
 * It is standing, so it rides every volume change from
 * either path (host: mixer multiplier; buttons: codec registers) without
 * either path having to know about it. The codec terms below stay exactly
 * as they were before the trim feature. */
static unsigned volRegLastD[2]  = {0, 0};     /* dedupe for regs 15/16 */
static unsigned volRegValidD[2] = {0, 0};
static unsigned volRegLastA  = 0;             /* dedupe for reg 3 (analog) */
#ifdef CSD_IDLE_POWER
/* Owner hard requirement: 'volume must be restored to the value held before
 * shutdown'. vol_apply_host_request OVERWRITES volHostDl8[], so driving to
 * minimum for pop suppression destroys the prior level unless it is copied
 * out first -- and vol_apply_all() on the way back up recomputes those same
 * registers from those same words, so without this save the box returns
 * permanently at -64 dB. Declared with the volume state it protects because
 * the pop step and the restore both live in this task. */
static int      pw_vol_saved[2]     = {0, 0};
static unsigned pw_vol_saved_valid  = 0u;
/* Is the chain currently down AS FAR AS THIS TASK KNOWS? Set when this task
 * executes DAC_OFF, cleared when it executes VOL_RESTORE (which the channel
 * delivers only after the assistant's codec re-init has completed).
 *
 * Deliberately NOT csd_power_state(): that static lives in csd_power.c, and on
 * XS3 a module-scope static is TILE-PRIVATE. This task is on tile[0] and the
 * policy task is on tile[1], so reading it here returned this tile's own
 * never-written copy -- CSD_PW_STATE_ON (0) forever -- which silently disabled
 * the guard below. Same-tile truth from the commands this task executed is the
 * honest source; no channel is needed because this task is the one that ran
 * the sequence. */
static unsigned pw_down             = 0u;
#endif
static unsigned volRegValidA = 0;

static void vol_clamp_button(void)
{
    int c0 = volHostDl8[0];
    int c1 = volHostDl8[1];
    int hmax = (c0 > c1) ? c0 : c1;
    int hmin = (c0 < c1) ? c0 : c1;
    if (volBtnDb8 + hmax > 0) {
        volBtnDb8 = -hmax;                        /* total pinned at    0 dB */
    }
    if (volBtnDb8 + hmin < VOL_INTERNAL_MIN_DB8) {
        volBtnDb8 = VOL_INTERNAL_MIN_DB8 - hmin;  /* total pinned at  -64 dB */
    }
}

/* Register 3 is ANALOG_VOLUME_MAIN: per the ES9219 datasheet it "controls both
 * channel 1 and channel 2 analog volume controls". It is ONE register for the
 * pair, so it can only ever carry an attenuation both channels agree on. The
 * split used to derive it per channel, so on an asymmetric request the louder
 * channel wrote 0 dB over the quieter channel's -24 dB and that channel kept
 * only its digital trim -- it stopped at -8 dB when the host asked for -32.
 * Measured on the bench: 64,192 -> -8.0 dB while 192,64 -> -34.3 dB for the
 * same nominal request (rig/vol_analog.py).
 * So take the analog term from the LOUDEST channel: analog has priority for
 * noise performance, and the loudest request is the largest attenuation that
 * is still common to both. Whatever each channel still needs beyond it is
 * made up in the per-channel digital volume (regs 15/16), which is genuinely
 * independent and covers 0..-127.5 dB at 0.5 dB/LSB. */
static int vol_analog_common(void)
{
    int const A_RES = 512, A_RANGE = (-24 * 256);   /* 2 dB step, -24 dB floor */
    int eqOff = csd_eq_t0_get_vol_off_db8();
    int t0 = volHostDl8[0] + volBtnDb8 + eqOff;
    int t1 = volHostDl8[1] + volBtnDb8 + eqOff;
    int tmax = (t0 > t1) ? t0 : t1;
    if (tmax > 0) tmax = 0;                 /* never amplify */
    if (tmax < A_RANGE) tmax = A_RANGE;     /* analog cannot go below -24 dB */
    /* Truncation toward zero on a negative dividend is a ceil, which is what
     * the original split used to round an attenuation toward 0 dB. */
    return (tmax / A_RES) * A_RES;
}

static void vol_apply_analog(int aCom, client interface i2c_master_if i2c)
{
    unsigned regValueA = (unsigned)((-aCom) >> 8) & 0x1F;
    if (volRegValidA && volRegLastA == regValueA) {
#ifdef CSD_PW_TRACE
        /* DIAGNOSTIC (temporary): the whole point of the wake path's
         * invalidation call. A full codec re-init leaves the CHIP at its
         * defaults while volRegLastA still holds the pre-shutdown value, so
         * without csd_pw_invalidate_volume_caches() this branch is taken, the
         * write is skipped as a no-op, and the box wakes at default gain
         * forever while logging 'volume restored'. Printing the skip turns
         * that silent failure into a line in the log. */
        debug_printf("CSD_PW vol SKIP analog (cache says 0x%x)\n", regValueA);
#endif
        return;
    }
    volRegLastA = regValueA; volRegValidA = 1;
#ifdef CSD_PW_TRACE
    debug_printf("CSD_PW vol WRITE analog reg3 -> 0x%x\n",
                 (0b010 << 5) | regValueA);
#endif
    ES9219Q_REGWRITE(ES9219Q_ANALOG_VOL_CTRL, ((0b010 << 5) | regValueA), i2c);
}

static void vol_apply_digital(int ch, int aCom, client interface i2c_master_if i2c)
{
    /* aCom is applied to both channels by the analog stage, so the digital
     * trim carries only what is left for THIS channel. */
    int total = volHostDl8[ch] + volBtnDb8 + csd_eq_t0_get_vol_off_db8() - aCom;
    unsigned reg = (ch == 0) ? ES9219Q_VOL_CTRL_LO : ES9219Q_VOL_CTRL_HI;
    int code = (total <= 0) ? (-total + 64) / 128 : 0;   /* 0.5 dB/LSB, round */
    /* Per-channel trim, added HERE because this function is the sole writer of
     * regs 15/16 -- a second writer anywhere else races this dedupe cache and
     * the cache then swallows writes it believes already applied.
     *
     * The term is the channel's trim MINUS what both channels share: MASTER
     * TRIM is one word driven by the deeper channel, so writing the full trim
     * here too would attenuate the common part twice. Equal trims therefore
     * leave code untouched, which is why this cannot move the 0 dB ladder
     * (FF FF FF 7F) that the master path is verified against. Hardware evidence
     * for why it must exist: with regs 15/16 never written, a LEFT-only trim
     * moved BOTH channels ~6 dB (measured 2026-11-05).
     *
     * Guarded by the same condition that brings in its declarations: the trim
     * mailbox does not exist at all without CSD_GEN_EN/PCM_DSP_EN, so the
     * feature's reach is exactly the reach of the code that stores it. */
#if defined(CSD_GEN_EN) && PCM_DSP_EN
    code += (int) csd_trim_channel_vol_step(csd_trim_applied_packed(), (unsigned) ch);
#endif
    if (code > 255) code = 255;
    if (volRegValidD[ch] && volRegLastD[ch] == (unsigned)code) {
#ifdef CSD_PW_TRACE
        /* DIAGNOSTIC (temporary): the write below prints VOLWR when it
         * happens; this prints when the DEDUP swallows it. After a full codec
         * re-init the chip is back at default while volRegLastD still holds
         * the pre-shutdown code, so a missing
         * csd_pw_invalidate_volume_caches() shows up as exactly two of these
         * lines at wake and no VOLWR -- i.e. 'volume restored' logged, gain
         * never returned. These registers are write-only (they read back 0),
         * so this log, not a register read, is the evidence. */
        debug_printf("CSD_PW vol SKIP digital ch%d (cache says %d)\n", ch, code);
#endif
        return;   /* dedup */
    }
    volRegLastD[ch]  = (unsigned)code;
    volRegValidD[ch] = 1;
    ES9219Q_REGWRITE(reg, (unsigned)code, i2c);
    debug_printf("VOLWR ch:%d code:%d tot88:%d host88:%d btn88:%d aCom88:%d\n",
                 ch, code, total, volHostDl8[ch], volBtnDb8, aCom);
}

/* One entry point: the analog term depends on BOTH channels, so any change to
 * either channel's host term or to the shared button term must recompute all
 * three registers together. Calling vol_apply_digital for one channel alone
 * would leave reg 3 describing a level neither channel asked for. */
static void vol_apply_all(client interface i2c_master_if i2c)
{
    int aCom = vol_analog_common();
    vol_apply_analog(aCom, i2c);
    vol_apply_digital(0, aCom, i2c);
    vol_apply_digital(1, aCom, i2c);
}


/* ---- Host-request appliers (chanend diet 2026-11-04): the two bodies the
 * c[] channel cases used to hold, extracted so the mailbox drain tick can
 * call the same code. The codec registers must have exactly one writer path
 * per state transition; duplicating these bodies is how that invariant dies.
 * Both stay callable from the legacy channel cases (kept live for the
 * MIXER=0 build shape and for rollback). ---- */
static void vol_apply_host_request(unsigned channel, int valueA, int valueDL,
                                   client interface i2c_master_if i2c)
{
    if (channel < 2) {
#ifdef CSD_IDLE_POWER
        /* A genuine host change supersedes the saved pre-shutdown level: if
         * the host moves volume while we are powered down, that is the
         * level it wants when we come back, not the stale one. Invalidating
         * here is what keeps 'restore the prior value' from meaning
         * 'restore a value the host has since replaced'. */
        if (pw_down) pw_vol_saved_valid = 0u;
#endif
        /* Keep the FULL host request per channel (analog + digital halves of
         * ep0's split). The mixer must be able to re-partition the total
         * itself, because the analog half is one shared register:
         * partitioning at ep0 per channel is what lost the quieter channel's
         * -24 dB when the louder channel rewrote reg 3. */
        volHostDl8[channel] = valueA + valueDL;
        vol_clamp_button();
        /* Analog term is COMMON to both channels (reg 3 is one register), so
         * it cannot be recomputed from this channel's word alone. Re-derive
         * all three registers from both host terms. */
        vol_apply_all(i2c);
    }
    debug_printf("VOLCMD ch:%d A:%d DL:%d\n", channel, valueA, valueDL);
}

static void vol_apply_host_mute(unsigned muted, client interface i2c_master_if i2c)
{
    /* Reg 7 bit0 is the codec system mute; the digital/analog volume regs are
     * left untouched and unmute restores the previous level exactly.
     * Display: mute-blue outranks everything while held. */
    if (muted != host_muted)
    {
        host_muted = muted;
        csd_reg7_write((muted ? ES9219Q_MUTE : ES9219Q_UNMUTE), i2c);
        led_state = muted ? LED_ST_MUTED
                          : ((led_tier != 0) ? LED_ST_RATE : LED_ST_ALL_OFF);
        led_render();
        debug_printf(ANSI_YELLOW "MUTE_SET: %d" ANSI_RESET "\n", muted);
    }
}

#ifdef CSD_IDLE_POWER
/* ---- Idle-power executor (TODO item 7, owner directive 2026-11-04) -------
 * Rides the LED 0.5 s grid in this task, deliberately:
 *   - This task owns EVERY actuator: I2C to the codec, the 8D reset word that
 *     carries AMP_EN/DAC_MUTE_N, and the volume state that must come back
 *     after a re-init. Executing anywhere else would need a second writer for
 *     each, which is how the single-writer invariants in this file die.
 *   - It must NEVER block. The tile[1] audio core's DAC_REGWRITE lands in
 *     this same select; a wait here deadlocks the I2C path it depends on. So
 *     the one action that blocks (the codec boot script, hundreds of ms of
 *     PLL-lock retries) is REQUESTED from the tile[1] power task and awaited
 *     by holding the queue -- never by waiting in this select.
 *   - 0.5 s granularity on a 300 s timeout is 0.17% error, so no new timer and
 *     no new thread on a tile already at 7/8.
 * Sequencing authority lives in csd_power.c (host-tested); this is policy-
 * free actuation only. ------------------------------------------------------ */
/* dB8 total for the pre-shutdown volume minimum: the deepest level the
 * internal law admits (same floor the button clamp uses), so the last thing
 * the listener could hear is at least 64 dB down before the amp drops. */
static void pw_volume_to_minimum(client interface i2c_master_if i2c)
{
    if (!pw_vol_saved_valid) {          /* first drop since the last restore */
        pw_vol_saved[0] = volHostDl8[0];
        pw_vol_saved[1] = volHostDl8[1];
        pw_vol_saved_valid = 1u;
    }
    vol_apply_host_request(0, VOL_INTERNAL_MIN_DB8, 0, i2c);
    vol_apply_host_request(1, VOL_INTERNAL_MIN_DB8, 0, i2c);
}

/* Every codec register write is deduped against a cache of what the chip
 * last held. A full re-init resets the CHIP behind that cache, so the caches
 * must be invalidated or the restore is skipped as a no-op and the box comes
 * up at default gain -- the exact failure the owner warned about. */
static void pw_invalidate_vol_cache(void)
{
    volRegValidA = 0;
    volRegValidD[0] = volRegValidD[1] = 0;
}


/* Called from the LED 0.5 s case. */
/* Command receiver. The POLICY is not here: it lives on tile[1] with its
 * witnesses (a C static is not shared across tiles -- measured on hardware
 * 2026-11-05), so this server only executes actuator commands. Nothing here
 * decides when to sleep; everything here does what it is told, in the order
 * it is told, because a dedicated chanend preserves message order.
 *
 * These are exactly the five things this server owns and no one else may
 * touch: GPIO 8D (amplifier enable, codec mute/reset) through the single LED
 * renderer, the codec system-mute register, and the volume registers, all of
 * which it is the sole writer of after boot. */
static void pw_execute_cmd(unsigned cmd, client interface i2c_master_if i2c)
{
    switch (cmd) {
        case CSD_PW_CMD_VOL_MIN:
            /* Pop rule: drive the level down while the DAC is STILL powered,
             * before the amplifier drops. Same partition as every other
             * volume change (shared analog reg + per-channel digital). */
            pw_volume_to_minimum(i2c);
            break;
        case CSD_PW_CMD_AMP_OFF:
            /* AMP_EN = 8D bit5 low. Kept inside gpio_8d_reset so the LED
             * renderer, the sole port writer, composes it with its own bits. */
            gpio_8d_reset &= ~0x20u;
            led_render();
            break;
        case CSD_PW_CMD_DAC_OFF:
            csd_reg7_write(ES9219Q_MUTE, i2c);
            /* DAC_MUTE_N = 8D bit4 low, and hold the codec in reset. */
            gpio_8d_reset &= ~0x30u;
            led_render();
            pw_down = 1u;          /* a host volume change now supersedes the
                                    * saved pre-shutdown level, see line ~385 */
            break;
        case CSD_PW_CMD_VOL_RESTORE:
            /* Ordering is guaranteed by the channel, so the codec has already
             * been re-initialised by the time this arrives -- and that is
             * precisely why the dedupe caches must be invalidated here: every
             * codec register is back at its default while the caches still
             * believe the old values are in place, so without this the
             * restore is skipped as a no-op and the box comes up at default
             * gain.
             *
             * The pre-shutdown level goes back FIRST: the appliers derive the
             * registers from volHostDl8[], which the pop-suppression step
             * overwrote. Restoring the caches without restoring the state
             * yields -64 dB forever -- the bug this block exists to prevent,
             * and the reason the owner made it a hard requirement. */
            if (pw_vol_saved_valid) {
                volHostDl8[0] = pw_vol_saved[0];
                volHostDl8[1] = pw_vol_saved[1];
                pw_vol_saved_valid = 0u;
            }
            pw_invalidate_vol_cache();
            vol_apply_all(i2c);
            /* Unconditionally restore reg 7 mute state: vol_apply_host_mute(host_muted)
             * was a no-op because of its (muted != host_muted) dedupe check, leaving
             * ES9219Q reg 7 stuck at 0xC1 (MUTED) after csd_AudioHwInit() on wake! */
            csd_reg7_write(host_muted ? ES9219Q_MUTE : ES9219Q_UNMUTE, i2c);
            /* Also restore 128FS_MODE (0x0A) and DPLL_BW (0x0C) for the active wire rate. */
            if (s_hwcfg_samfreq > 0u) {
                unsigned m = ((s_hwcfg_samfreq % 22050u) == 0u) ? 45158400u : 49152000u;
                ES9219Q_REGWRITE(ES9219Q_MASTER_MODE_N_SYNC_CONFIG,
                    (unsigned char)(0x02u | ((m == 128u * s_hwcfg_samfreq) ? 0x10u : 0x00u)), i2c);
                ES9219Q_REGWRITE(ES9219Q_DPLL_BANDWIDTH,
                    (unsigned char)((m == 256u * s_hwcfg_samfreq) ? 0xFAu : 0x5Au), i2c);
            }
            pw_down = 0u;          /* ordered after the assistant's re-init */
            break;
        case CSD_PW_CMD_AMP_ON:
            /* LAST: deassert the amplifier (owner: SUSPEND_N last). */
            gpio_8d_reset |= 0x20u;
            led_render();
            break;
        default:
            break;
    }
}
#endif /* CSD_IDLE_POWER */

/* No power parameter: the assistant's actuator commands ride index 2 of the
 * c_audiohw[] array (see the spawn site below) and are recognised by their
 * 0x40..0x4F command band in the generic `case c[int i]` dispatch. That array's
 * send/receive pairing is bench-proven; a private scalar chan was tried first
 * and never paired (2026-11-05: server heartbeat alive, 'server recv' never
 * printed once, assistant blocked at its first send). */
[[combinable]] void AudioHwRemoteTile0(chanend c[n], unsigned n, client interface i2c_master_if i2c)
{
    /* Boot safety FIRST: drive AMP_EN low and hold the codec in reset before
     * any slow startup work (the QSPI serial read below). gpio_8d_reset starts
     * at 0; this call makes that state visible on the pins immediately. */
    led_render();

    /* ---- Volume mixer (bring-over a5bc0ed, adapted): this task is the SOLE
     * writer of codec volume regs 3/15/16 after boot and the sole owner of
     * everything below.
     *  host term   : last split words from ep0's AudioHwRemote_Volume_Update
     *                (valueA / valueDL, signed 8.8 dB), per channel slot.
     *  button term : shared offset, 0 dB at power-up, +/-1 dB (256) per press.
     *                BUT_0 = X0D36/1M = UP (S2), BUT_1 = X0D37/1N = DOWN (S1);
     *                pad -> switch -> R19/R20 -> 1.8VD so pressed = high and
     *                released floats -> internal pull-downs.
     *  The SUM is kept inside the internal limits 0..-64 dB (wider than the
     *  USB-advertised -48..0) by coercing the BUTTON term only, never the
     *  host term. Writes are deduped at the register boundary (072111a). */
    unsigned btn_up_val = 0, btn_dn_val = 0;
    unsigned btn_up_stable = 1, btn_dn_stable = 1;
    timer btn_up_tmr, btn_dn_tmr;
    unsigned btn_up_to = 0, btn_dn_to = 0;
    const unsigned BTN_DEBOUNCE_TICKS = 5000000u;   /* 50 ms @ 100 MHz */
    /* Two-button hold (owner request 2026-11-16): BOTH buttons stably
     * pressed for >1 s toggles the codec FIR preset. Decision logic is the
     * pure btn_pair_fsm_* functions (xsim-proven 2026-11-16, 8 scenarios);
     * this select loop is the wrapper: edges arm the windows, window expiry
     * RE-SAMPLES the pad (2026-11-16 fix: the old code acted on the value
     * latched at the edge, so a sub-window spike could phantom-step the
     * volume), and a third timer measures the hold. Arm it whenever
     * hold_armed rises; the FSM validates stability at expiry. */
    btn_pair_fsm_t btn_pair;
    btn_pair_fsm_init(&btn_pair);
    timer btn_both_tmr;
    unsigned btn_both_to = 0, do_both = 0;
    const unsigned BTN_HOLD_TICKS = 20u * BTN_DEBOUNCE_TICKS;  /* 1 s
        * (was 100u x -- 50 ms x 100 = 5 s, not 1 s; found by the full-loop
        * xsim sim 2026-11-16) */
    set_port_pull_down(p_butt_up);
    set_port_pull_down(p_butt_down);

    /* ---- unit identity: the flash's factory 64-bit serial --------------
     * Read ONCE into plain locals before the select loop, and handed to the
     * identity module as scalars. No new channel, task or timer: the serial is
     * a value, so it needs a variable and nothing else.
     *
     * WHY HERE, WHEN csd_identity.xc's comment forbids a blocking call in
     * this task: that warning is about OTP. The OTP data port can wedge, and
     * a wedged OTP read ahead of this loop took the codec server -- and with
     * it the single SCPI core and the whole bench -- down with it. That path
     * is now deleted. The flash cannot wedge in any way that matters: this
     * board boots from this QSPI part, so if the read hangs the boot image
     * never ran, audio never starts and DFU is unreachable either. Waiting
     * for a serial from a flash that will not answer is not a new failure
     * mode -- it is the same dead board we already could not recover from.
     *
     * It also cannot contend for the ports: this runs BEFORE the select loop
     * exists, so no TRIM_LOAD/SAVE/STAT can be in flight, and lib_dfu's
     * runtime writer is unreachable until the device enumerates. fl_connect/
     * fl_disconnect bracket the read itself, so the ports are released before
     * the first select.
     *
     * Deliberately NOT a csd_diag_regs.xc round trip: the value is consumed
     * here, by the tile that owns it, so a channel would only add a peer to
     * schedule. tile[0] is at 8/8 cores and 32/32 chanends -- every chanend
     * declared here, including unused ones, is allocated on BOTH tiles. */
    /* The serial and its error code live as variables in csd_trim_store.c
     * (module statics, scalar getters): the read happens once per boot and
     * the value lives with the code that reads it. */
    /* The clock claim must be injected BEFORE the read. csd_trim_set_clkblk()
     * otherwise runs only inside the TRIM select branch, so at task start the
     * store still holds 0 and the read would refuse with TRIM_ERR_NO_CLKBLK
     * on every boot -- a silent, permanent DERIVED serial, which is exactly
     * the kind of fault that reads as data. The claim is idempotent, so the
     * TRIM branch calling it again is harmless. */
    unsafe { csd_trim_set_clkblk((unsigned) c_trim_qspi); }
    csd_identity_stage(1u);                   /* server reached the read */
    int id_serial_ok = csd_flash_read_unique_serial();
    csd_eq_gen_init_default();
    /* Publish it whether or not the read worked: the serial's consumer is the
     * USB descriptor and *IDN?, and a board that answers with a DERIVED
     * serial plus an honest SOURce? is more useable than one that sits at
     * the pending marker. The failure is not silently swallowed: SOURce?
     * reports DERIVED (a serial with no flash behind it can never claim
     * FLASH -- csd_identity.c enforces that), and the exact reason stays
     * readable in-module via csd_flash_serial_err() for the next rig that
     * needs to tell "no clock claim" from "connect failed" from
     * "device answered all-FF". */
    /* The four board-configuration words, read here rather than kept in a
     * thread. get_tile_id() is the only correct way to name a tile to the
     * switch -- the logical index in tile[n] is NOT the address the
     * interconnect routes to (every read failed at once when passed 0/1
     * literally, and the task never advanced). Distinct sentinels per read so
     * a dead read path cannot be mistaken for a legitimately-zero register. */
    const unsigned id_t0 = get_tile_id(tile[0]);
    const unsigned id_t1 = get_tile_id(tile[1]);
    unsigned id_n0 = 0, id_n1 = 0, id_j0 = 0, id_j1 = 0;
    if (!read_sswitch_reg(id_t0, XS1_SSWITCH_NODE_ID_NUM,      id_n0)) id_n0 = 0xDEAD0001u;
    if (!read_sswitch_reg(id_t0, XS1_SSWITCH_JTAG_DEVICE_ID_NUM, id_j0)) id_j0 = 0xDEAD0002u;
    if (!read_sswitch_reg(id_t1, XS1_SSWITCH_NODE_ID_NUM,      id_n1)) id_n1 = 0xDEAD0003u;
    if (!read_sswitch_reg(id_t1, XS1_SSWITCH_JTAG_DEVICE_ID_NUM, id_j1)) id_j1 = 0xDEAD0004u;

    csd_identity_stage(2u);                   /* sswitch reads complete */
    csd_identity_report(csd_flash_serial_hi(), csd_flash_serial_lo(),
                        XS1_SS_NODE_ID_ID(id_n0), XS1_SS_NODE_ID_ID(id_n1),
                        id_j0, id_j1, id_serial_ok);
    csd_identity_usb_publish();           /* the one push; value has stopped
                                           * changing -- see csd_identity.c */

    /* L/R trim (TODO item 3): the persisted pair is adopted by
     * csd_trim_store_task() on tile[0], NOT here. It used to be loaded from
     * this task, which is the codec/audio server -- the same mistake
     * csd_identity.xc documents: a blocking resource call here stalled the
     * select loop and took the whole diagnostic interface with it. The store
     * task loads before USB can enumerate, so the mixer still sees the
     * calibration before any host audio can reach the multiply. */

    /* LED blink scheduler: 0.5 s phase grid (1 Hz blink) for the error states. */
    timer led_tmr;
    unsigned led_now;
    unsigned led_bypass_until = 0;
    led_tmr :> led_now;
    led_render();                                 /* power-on: solid red */

    /* Host volume/mute drain (chanend diet 2026-11-04): ep0 posts to
     * csd_vol_mailbox (same tile, seqlock statics); we adopt on a 1 ms grid.
     * Cursors are consumer-local; the seqlock check runs HERE in XC because
     * the module's getters are scalar-only (XC cannot pass C pointers).
     * MUTE first, then volume per channel -- the post order ep0 guarantees. */
#ifdef CSD_IDLE_POWER
    /* NO csd_power_init()/csd_power_set_dsp_enabled() here. A previous cut
     * called them on the theory that 'this task owns every actuator, so it
     * owns arming'. It does not: the policy statics in csd_power.c are
     * TILE-PRIVATE and the policy task runs on tile[1], so this call wrote a
     * copy no reader on this tile would ever consult -- and worse, it read as
     * if tile[0] could arm the feature. The assistant owns configure, the
     * dsp-enabled fact and init; this task executes commands and keeps its own
     * pw_down. */
#endif

    timer vol_mb_tmr;
    unsigned vol_mb_now;
    unsigned mb_seen_mute = 0, mb_seen_vol[2] = {0, 0};
    vol_mb_tmr :> vol_mb_now;

    while(1)
    {
        select{
            case vol_mb_tmr when timerafter(vol_mb_now) :> void:
            {
                if (g_boot_ticks < 100000u) g_boot_ticks++;
                if (csd_t0_get_pre_reboot_req() && !csd_t0_get_pre_reboot_ack()) {
                    gpio_8d_reset = 0u;
                    led_render();
                    unsigned r6 = 0u;
                    ES9219Q_REGREAD (ES9219Q_DOP_N_VOL_RAMP_RATE, r6, i2c);
                    ES9219Q_REGWRITE(ES9219Q_DOP_N_VOL_RAMP_RATE,
                                     (r6 & ~7u) | 7u, i2c);
                    csd_reg7_write(ES9219Q_MUTE, i2c);
                    delay_milliseconds(25);
                    csd_t0_set_pre_reboot_ack(1u);
                } else if (!csd_t0_get_pre_reboot_req()) {
                    unsigned amp_want = (csd_t0_get_stream_active() && g_boot_ticks > 1500u) ? 0x20u : 0u;
                    if ((gpio_8d_reset & 0x20u) != amp_want) {
                        gpio_8d_reset = (gpio_8d_reset & ~0x20u) | amp_want;
                        led_render();
                    }
                }
                unsigned s = csd_vol_mb_seq_mute();
                if (s != mb_seen_mute) {
                    unsigned muted = csd_vol_mb_read_mute();
                    mb_seen_mute = s;
                    vol_apply_host_mute(muted, i2c);
                    csd_vol_mb_note_drain();
                }
                for (unsigned ch = 0; ch < 2; ch++) {
                    unsigned s0 = csd_vol_mb_seq_vol(ch);
                    if ((s0 & 1u) == 0u && s0 != mb_seen_vol[ch]) {
                        int a  = csd_vol_mb_read_a(ch);
                        int dl = csd_vol_mb_read_dl(ch);
                        if (csd_vol_mb_seq_vol(ch) == s0) {   /* stable */
                            mb_seen_vol[ch] = s0;
                            vol_apply_host_request(ch, a, dl, i2c);
                            csd_vol_mb_note_drain();
                        }
                        /* unstable: leave the cursor, next tick retries --
                         * the producer's copy is bounded, no starvation */
                    }
                }
                unsigned nhz = csd_eq_t0_poll_rate_change();
                if (nhz) {
                    csd_eq_t0_reload_from_flash(nhz);
                    vol_apply_all(i2c);
                }
                vol_mb_now += 1000000;              /* 1 ms @ 100 MHz */
            }
            break;

#ifdef CSD_IDLE_POWER
#endif

            case led_tmr when timerafter(led_now) :> void:
            {
                if (led_state == LED_ST_CHIPID_FAIL || led_state == LED_ST_BYPASS) {
                    led_on = !led_on;
                    if (led_state == LED_ST_BYPASS && led_on &&
                        (int)(led_now - led_bypass_until) >= 0) {
                        /* 3 s window elapsed: drop bypass indication */
                        led_state = (led_tier != 0) ? LED_ST_RATE : LED_ST_ALL_OFF;
                    }
                }
                led_flt_on = !led_flt_on;         /* 1 Hz D2-B linear-phase flash */
#ifdef CSD_PW_TRACE
                {   /* DIAGNOSTIC (temporary): prove this select is reached,
                     * i.e. the server is not stuck inside another case. */
                    static unsigned hb = 0;
                    if ((++hb % 2u) == 1u) debug_printf("PWTRACE server alive t=%u\n", hb);
                }
#endif
                led_now += 50000000;              /* 0.5 s @ 100 MHz */
                led_render();
#ifdef CSD_IDLE_POWER
#endif
            }
            break;

            case c[int i] :> unsigned cmd:
#ifdef CSD_PW_TRACE
                {   /* DIAGNOSTIC (temporary): is this dispatch reached at all,
                     * and on which array index? Proves whether c_audiohw[2] is
                     * wired like the bench-proven [0]/[1] or is dead. Printed
                     * sparingly: REGWR traffic is heavy. */
                    static unsigned ch_seen[8] = {0,0,0,0,0,0,0,0};
                    if (i < 8u && (++ch_seen[i] % 200u) == 1u) {
                        debug_printf("PWTRACE chan recv i=%u cmd=%u n=%u\n", i, cmd, (unsigned)n);
                    }
                }
#endif
#ifdef CSD_IDLE_POWER
                /* Idle-power actuator commands (TODO item 7) arrive on index 2
                 * from the tile[1] assistant. Recognised by their 0x40..0x4F
                 * band, which is disjoint from AUDIOHW_CMD_* (an enum from 0),
                 * so one dispatch serves both protocols without a second
                 * receive case. Executed inline: five bounded register/GPIO
                 * writes, no blocking, the select stays live -- the assistant
                 * may block HERE sending the next command and this same select
                 * services its boot-script I2C, so never block in this case. */
                if (cmd >= CSD_PW_CMD_VOL_MIN && cmd <= CSD_PW_CMD_AMP_ON) {
#ifdef CSD_PW_TRACE
                    debug_printf("PWTRACE server recv cmd=%u\n", cmd);
#endif
                    pw_execute_cmd(cmd, i2c);
                    break;
                }
#endif
                if (cmd == AUDIOHW_CMD_REGS_CLEAR)
                {
                    s_reglog_n = 0u;
                }
                else if (cmd == AUDIOHW_CMD_REGS_GET)
                {
                    unsigned idx;
                    c[i] :> idx;
                    const unsigned n = s_reglog_n;
                    c[i] <: n;
                    if (idx < n && idx < CSD_REGLOG_N) {
                        c[i] <: s_reglog_r[idx];
                        c[i] <: s_reglog_v[idx];
                    } else { c[i] <: 0u; c[i] <: 0u; }
                }
                else if (cmd == AUDIOHW_CMD_PLLREGWR)
                {
                    unsigned regAddr, regValue;
                    c[i] :> regAddr;
                    c[i] :> regValue;
                    ES9219Q_PLL_REGWRITE(regAddr, regValue, i2c);
                }
                else if (cmd == AUDIOHW_CMD_REGWR)
                {
                    unsigned regAddr, regValue;
                    c[i] :> regAddr;
                    c[i] :> regValue;
                    /* Reg 7 carries the OSF bypass. Any writer asking for reg 7
                     * -- the init sequence, a mute from tile[1], the SCPI
                     * REGister:WRITE probe -- gets the bit that the option
                     * says, so no call site can quietly re-enable the chip's
                     * FIR while the option is on. */
                    if (regAddr == ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE) {
                        /* Adopt the writer's filter bits into the mirror
                         * BEFORE composing, so a SCPI REGister:WRITE of reg 7
                         * moves the state of record too (else the mirror and
                         * the wire desync). OSF/mute composition follows. */
                        s_filter_bits = regValue & 0xE0u;
                        regValue = csd_reg7_compose(regValue);
                    }
                    ES9219Q_REGWRITE(regAddr, regValue, i2c);
                }
                else if (cmd == AUDIOHW_CMD_FILTER_TOGGLE)
                {
                    /* SCPI hook: same implementation as the button hold. */
                    csd_filter_apply_toggle(i2c);
                }
                else if (cmd == AUDIOHW_CMD_FILTER_STATE)
                {
                    /* The codec cannot be read back (dead I2C read path);
                     * the owner's s_filter_bits IS the state last published. */
                    c[i] <: ((s_filter_bits >> 5u) & 7u);
                }
                else if (cmd == AUDIOHW_CMD_DAC_STATUS_GET)
                {
                    c[i] <: (unsigned)(host_muted ? 1u : 0u);
                    c[i] <: (unsigned)volHostDl8[0];
                    c[i] <: (unsigned)volHostDl8[1];
                    c[i] <: (unsigned)volBtnDb8;
                    c[i] <: (unsigned)(volRegValidA ? volRegLastA : 0u);
                    c[i] <: (unsigned)(volRegValidD[0] ? volRegLastD[0] : 0u);
                    c[i] <: (unsigned)(volRegValidD[1] ? volRegLastD[1] : 0u);
                    c[i] <: ((s_filter_bits >> 5u) & 7u);
                    c[i] <: (unsigned)(s_osf_applied ? 1u : 0u);
                    c[i] <: s_thd_en;
                    c[i] <: s_xtalk_en;
                    c[i] <: (unsigned)s_thd_c2[0];
                    c[i] <: (unsigned)s_thd_c2[1];
                    c[i] <: (unsigned)s_thd_c3[0];
                    c[i] <: (unsigned)s_thd_c3[1];
                    c[i] <: (unsigned)s_xtalk_sc[0];
                    c[i] <: (unsigned)s_xtalk_sc[1];
                }
                else if (cmd == AUDIOHW_CMD_VOL_BTN_SET)
                {
                    unsigned mode = 0u;
                    int val = 0;
                    c[i] :> mode;
                    c[i] :> val;
                    if (mode == 0u)      volBtnDb8 = val;
                    else if (mode == 1u) volBtnDb8 += VOL_BTN_STEP_DB8;
                    else if (mode == 2u) volBtnDb8 -= VOL_BTN_STEP_DB8;
                    else                 volBtnDb8 = 0;
                    vol_clamp_button();
                    vol_apply_all(i2c);
                }
                else if (cmd == AUDIOHW_CMD_MUTE_SET_DIAG)
                {
                    unsigned m = 0u;
                    c[i] :> m;
                    host_muted = m ? 1 : 0;
                    csd_reg7_write(host_muted ? ES9219Q_MUTE : ES9219Q_UNMUTE, i2c);
                    led_render();
                }
                else if (cmd == AUDIOHW_CMD_VOL_SET_DIAG)
                {
                    int a_db = 0, dl_db = 0;
                    c[i] :> a_db;
                    c[i] :> dl_db;
                    int total8 = (a_db + dl_db) * 256;
                    volHostDl8[0] = total8;
                    volHostDl8[1] = total8;
                    vol_clamp_button();
                    vol_apply_all(i2c);
                }
                else if (cmd == AUDIOHW_CMD_THD_SET)
                {
                    unsigned what = 0u;
                    int v0 = 0, v1 = 0;
                    c[i] :> what;
                    c[i] :> v0;
                    c[i] :> v1;
                    if (what == 0u) {
                        s_thd_en = v0 ? 1u : 0u;
                        uint8_t regd = (uint8_t)((s_thd_en ? 0u : (1u << 6)) | ES9219Q_MONO_MODE);
                        ES9219Q_REGWRITE(ES9219Q_THD_BYPASS_N_MONO_MODE, regd, i2c);
                    } else if (what == 1u) {
                        s_thd_c2[0] = v0; s_thd_c2[1] = v1;
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C2_LO,     (uint8_t)(v0 & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C2_HI,     (uint8_t)((v0 >> 8) & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C2_CH2_LO, (uint8_t)(v1 & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C2_CH2_HI, (uint8_t)((v1 >> 8) & 0xFF), i2c);
                    } else if (what == 2u) {
                        s_thd_c3[0] = v0; s_thd_c3[1] = v1;
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C3_LO,     (uint8_t)(v0 & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C3_HI,     (uint8_t)((v0 >> 8) & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C3_CH2_LO, (uint8_t)(v1 & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_THD_COMP_C3_CH2_HI, (uint8_t)((v1 >> 8) & 0xFF), i2c);
                    }
                }
                else if (cmd == AUDIOHW_CMD_XTALK_SET)
                {
                    unsigned what = 0u;
                    int v0 = 0, v1 = 0;
                    c[i] :> what;
                    c[i] :> v0;
                    c[i] :> v1;
                    if (what == 0u) {
                        s_xtalk_en = v0 ? 1u : 0u;
                        uint8_t reg80 = (uint8_t)((s_xtalk_en ? 0u : (1u << 7)) | ES9219Q_ENABLE_PLL_LOCK);
                        ES9219Q_REGWRITE(ES9219Q_CROSSTALK_COMP_CONFIG, reg80, i2c);
                    } else if (what == 1u) {
                        s_xtalk_sc[0] = v0; s_xtalk_sc[1] = v1;
                        ES9219Q_REGWRITE(ES9219Q_CROSSTALK_COMP_SCALE_CH1_LO, (uint8_t)(v0 & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_CROSSTALK_COMP_SCALE_CH1_HI, (uint8_t)((v0 >> 8) & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_CROSSTALK_COMP_SCALE_CH2_LO, (uint8_t)(v1 & 0xFF), i2c);
                        ES9219Q_REGWRITE(ES9219Q_CROSSTALK_COMP_SCALE_CH2_HI, (uint8_t)((v1 >> 8) & 0xFF), i2c);
                    }
                }
                else if (cmd == AUDIOHW_CMD_HWCFG_RATE)
                {
                    /* tile[1] reports the frame clock it has just configured
                     * AND whether that config FORCED the rate (samFreq came
                     * from the family map, not the host). The interlock below
                     * reads the pair: a 384 kHz HOST stream also puts the
                     * codec frame clock at 384000, with no resampling behind
                     * it -- granting the OSF bypass for that was the 384 kHz
                     * bench silence. */
                    c[i] :> s_hwcfg_samfreq;
                    c[i] :> s_osf_force_landed;
                }
                else if (cmd == AUDIOHW_CMD_EQ_CHUNK)
                {
                    unsigned taps = 0u, off = 0u, cnt = 0u;
                    c[i] :> taps;
                    c[i] :> off;
                    c[i] :> cnt;
                    for (unsigned k = 0u; k < cnt; k++) {
                        int w = 0;
                        c[i] :> w;
                        csd_eq_t0_coef_write(off + k, w);
                    }
                    if (off + cnt >= taps) {
                        csd_eq_t0_coef_commit(taps);
                    }
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_RESTORE)
                {
                    csd_eq_t0_coef_restore();
                    csd_eq_t0_erase_cur();
                    vol_apply_all(i2c);
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_SET_EN)
                {
                    unsigned en = 0u;
                    c[i] :> en;
                    csd_eq_t0_set_en(en);
                    vol_apply_all(i2c);
                    led_render();
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_GEN_CLEAR)
                {
                    csd_eq_gen_clear();
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_GEN_PREAMP)
                {
                    int mdb = 0;
                    c[i] :> mdb;
                    csd_eq_gen_set_preamp_milli(mdb);
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_GEN_BAND)
                {
                    unsigned idx = 0u, en = 0u, type = 0u, fc_mhz = 0u, q_milli = 0u;
                    int gain_mdb = 0;
                    c[i] :> idx;
                    c[i] :> en;
                    c[i] :> type;
                    c[i] :> fc_mhz;
                    c[i] :> gain_mdb;
                    c[i] :> q_milli;
                    csd_eq_gen_set_band(idx, en, type, fc_mhz, gain_mdb, q_milli);
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_GEN_OPTS)
                {
                    unsigned phase_lin = 0u, req_taps = 0u;
                    c[i] :> phase_lin;
                    c[i] :> req_taps;
                    csd_eq_gen_set_opts(phase_lin, req_taps);
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_EQ_GEN_APPLY)
                {
                    int fs_hz = 0;
                    c[i] :> fs_hz;
                    c[i] <: 1u; /* ACK before synthesis/flash write to avoid SCPI timeout */
                    (void)csd_eq_gen_apply(fs_hz);
                    vol_apply_all(i2c);
                }
                else if (cmd == AUDIOHW_CMD_DSP_STATE_SAVE)
                {
                    unsigned eq_en = 0u, src_en = 0u;
                    c[i] :> eq_en;
                    c[i] :> src_en;
                    c[i] <: 1u; /* ACK before flash write to avoid SCPI timeout */
                    (void)csd_dsp_state_flash_save(eq_en, src_en);
                    csd_eq_t0_persist_cur();
                }
                else if (cmd == AUDIOHW_CMD_DSP_STATE_LOAD)
                {
                    unsigned st = csd_dsp_state_flash_load();
                    c[i] <: st;
                }
                else if (cmd == AUDIOHW_CMD_DSP_STATE_RESET)
                {
                    c[i] <: 1u; /* ACK before flash erase */
                    (void)csd_dsp_state_flash_erase();
                    (void)csd_eq_flash_erase(0u);
                    (void)csd_src_flash_erase(0u);
                }
                else if (cmd == AUDIOHW_CMD_UPS_SET)
                {
                    unsigned want, persist, reply, ovr8;
                    c[i] :> want;
                    c[i] :> persist;
                    c[i] :> ovr8;
                    if (want) {
                        /* Grant the codec OSF bypass only where the resampler
                         * client is legitimately running: the frame clock is
                         * a family wire rate AND that clock is ours -- the
                         * rate force landed on this or the last config. */
                        const unsigned famclk =
                            (s_hwcfg_samfreq == 384000u ||
                             s_hwcfg_samfreq == 352800u) ? 1u : 0u;
                        if (famclk && s_osf_force_landed && ovr8) {
                            s_osf_want    = 1u;
                            s_osf_applied = 1u;
                        } else {
                            /* Refuse. At any other frame clock the modulators
                             * would be starved by 8x -- silence, not hiss. */
                            s_osf_want    = 1u;   /* intent stands; it retries
                            s_osf_applied = 0u;      at the next rate change */
                            s_osf_refusals++;
                        }
                        if (persist) {
                            /* The operator's explicit STATe 1 out-ranks any
                             * earlier STATe 0 latch. The board's re-grant path
                             * (rate-change mirror) sends persist=0 and must
                             * NOT clear the latch: only an operator command
                             * re-arms past an operator disable. */
                            s_osf_session_off = 0u;
                        }
                    } else {
                        s_osf_want    = 0u;
                        s_osf_applied = 0u;
                        if (persist) {
                            /* The OPERATOR's last word: beat the journal and
                             * any racing re-grant until an explicit STATe 1.
                             * persist=0 (the board's revoke path) must NOT
                             * latch: it mirrors state, not intent. */
                            s_osf_session_off = 1u;
                        }
                    }
                    /* Land it now rather than waiting for the next mute. */
                    ES9219Q_REGWRITE(ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE,
                        (ES9219Q_FILTER_SHAPE | csd_osf_bits() |
                         (host_muted ? ES9219Q_MUTE : ES9219Q_UNMUTE)), i2c);
                    /* Persist only on an explicit operator command. Without the
                     * flag, every rate change that re-granted the option would
                     * append a NOR record and the 128-slot sector would fill up. */
                    if (persist) {
                        /* Persist the REQUEST, not the grant. Storing the grant
                         * deadlocks the option: the force needs want, want comes
                         * from the journal, the journal held only what the codec
                         * accepted, and accepting needs a frame clock that only
                         * the force produces. An operator's 'enable' must
                         * survive to the next stream start and try again.
                         * `applied` still reports the truth right now, and
                         * refusals says why it is 0. */
                        csd_trim_ups_set(s_osf_want);
                        (void)csd_trim_journal_now(csd_trim_applied_packed());
                    }
                    reply = s_osf_applied;
                    c[i] <: reply;
                    c[i] <: s_hwcfg_samfreq;
                    c[i] <: s_osf_refusals;
                }
                else if (cmd == AUDIOHW_CMD_TRIM_UPS_GET)
                {
                    /* Same lazy-load guard the timeout read uses: if the store
                     * has not been loaded yet (no stream, no SCPI query), the
                     * answer would otherwise be the zero initialiser and the
                     * option would look unset forever. */
                    if (csd_trim_status_word(1u) == 0u) (void) csd_trim_boot_load();
                    /* 2026-11-09, ratio 2 bring-up: honour the session intent.
                     * WHY: AudioHwConfig asks this command for the upsampling
                     * intent on EVERY rate change (line ~1833), and it used to
                     * get only the flash store. So an operator enable was
                     * erased at the next SET_INTERFACE: DIAG:SRC:STATe 1
                     * set s_osf_want here and journalled, yet the next
                     * config re-read a 0 store, csd_src_set_enabled(0) ran, and
                     * xua_csd_set_usb_ratio(1) pinned the pacer to 1. Measured:
                     * a 192 kHz stream drains in 0.45 s and the ADC1 mic shows
                     * the tone at 2x with 77.6% zero wire slots -- one wire
                     * slot per host frame instead of two.
                     * CHANGE: OR in s_osf_want, this tile's RAM intent. The
                     * flash journal is untouched (no csd_trim_ups_set here), so
                     * nothing is persisted -- persistence stays deferred by
                     * owner directive. s_osf_want is 0 until an explicit
                     * DIAG:SRC:STATe 1, so shipping behaviour is
                     * unchanged; it resets on reboot.
                     * 2026-11-10, two-clients fix: the OR term alone made the
                     * want bit un-clearable from the config path -- the board's
                     * own re-grant DAC_UPS_SET(1,0) re-publishes s_osf_want=1
                     * and this reply feeds it straight back. The operator's
                     * explicit STATe 0 now latches s_osf_session_off (tile[0]
                     * UPS_SET want=0 branch), and until the next explicit
                     * STATe 1 this answer is 0 regardless of store or re-grant.
                     * REVERT: restore 'unsigned v = csd_trim_ups_get();' and
                     * drop the OR term and the latch test. */
                    unsigned v = s_osf_session_off ? 0u
                                                   : (csd_trim_ups_get() | s_osf_want);
                    c[i] <: v;
                }
                else if (cmd == AUDIOHW_CMD_UPS_GET)
                {
                    c[i] <: s_osf_applied;
                    c[i] <: s_hwcfg_samfreq;
                    c[i] <: s_osf_refusals;
                }
                else if(cmd == AUDIOHW_CMD_REGRD)
                {
                    unsigned regAddr, regVal;
                    c[i] :> regAddr;
                    ES9219Q_REGREAD(regAddr, regVal, i2c);
                    c[i] <: regVal;
                }
                else if (cmd == AUDIOHW_CMD_KRNL_SEQ_PRE ||
                         cmd == AUDIOHW_CMD_KRNL_SEQ_POST)
                {
                    /* Soft-ramp window around an atomic kernel update (see
                     * the enum comment for the datasheet basis). Runs HERE,
                     * in the sole owner of codec I2C and the mute register;
                     * the diag thread only asks and waits for the reply. The
                     * 300 ms wait blocks this tile-0 select (host volume
                     * mailbox drain delayed by that much during a kernel
                     * update -- nothing bit-timed lives on this task; the
                     * software-LRCLK loop is tile[1] and pays nothing). */
                    static unsigned krnl_ramp_events = 0;
                    unsigned powered_down = 0u;
#ifdef CSD_IDLE_POWER
                    powered_down = pw_down;
#endif
                    if (!powered_down) {
                        if (cmd == AUDIOHW_CMD_KRNL_SEQ_PRE) {
                            /* rate 0: slowest hardware ramp (750 dB/s at the
                             * 384 kHz wire); preserve the upper fields the
                             * boot writer set (modulator linearity, DoP). */
                            unsigned r6;
                            ES9219Q_REGREAD(ES9219Q_DOP_N_VOL_RAMP_RATE, r6, i2c);
                            ES9219Q_REGWRITE(ES9219Q_DOP_N_VOL_RAMP_RATE,
                                             (r6 & ~7u), i2c);
                            ES9219Q_REGWRITE(ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE,
                                (ES9219Q_FILTER_SHAPE | csd_osf_bits() |
                                 ES9219Q_MUTE), i2c);
                            timer krt; unsigned k0, k1;
                            krt :> k0;
                            do { krt :> k1; }
                            while ((int)(k1 - k0) < 30000000);   /* 300 ms */
                        } else {
                            /* Unmute: the chip ramps back to the level the
                             * (untouched) volume registers hold, then put the
                             * boot ramp rate back for ordinary volume UI. */
                            ES9219Q_REGWRITE(ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE,
                                (ES9219Q_FILTER_SHAPE | csd_osf_bits() |
                                 (host_muted ? ES9219Q_MUTE : ES9219Q_UNMUTE)),
                                i2c);
                            ES9219Q_REGWRITE(ES9219Q_DOP_N_VOL_RAMP_RATE,
                                             (ES9219Q_DOP_N_VOL_RAMP_RATE_VALUE |
                                              ES9219Q_DOP_ENABLE |
                                              ES9219Q_VOLUME_RATE), i2c);
                        }
                        krnl_ramp_events++;
                    }
                    c[i] <: krnl_ramp_events;
                }
                else if (cmd == AUDIOHW_CMD_CFG_VOL_MIN)
                {
                    /* REG-05 pop suppression: drive the shared analog volume
                     * to its floor (-24 dB) and keep the dedupe cache honest;
                     * the digital soft-mute ramp is already at -inf. */
                    ES9219Q_REGWRITE(ES9219Q_ANALOG_VOL_CTRL,
                                     ((0b010u << 5) | 24u), i2c);
                    volRegLastA = 24u; volRegValidA = 1u;
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_CFG_VOL_RESTORE)
                {
                    /* Recompute analog + digital volume from the live host/
                     * button/trim state (not from a stale snapshot), so a
                     * host volume change during the mute window is kept. */
                    vol_apply_all(i2c);
                    c[i] <: 1u;
                }
                else if (cmd == AUDIOHW_CMD_VOL_REAPPLY)
                {
                    /* Recompute and re-write the volume registers through the
                     * ONE applier. Called after a trim change: the per-channel
                     * trim term is an input to vol_apply_digital, and without
                     * this nudge regs 15/16 would not move until the host volume
                     * happened to change -- the trim would publish, log, and do
                     * nothing audible. No reply word: the requester does not
                     * branch on it, and adding one would make the two ends
                     * disagree on message count for this command. */
                    vol_apply_all(i2c);
                }
                else if (cmd == AUDIOHW_CMD_TRIM_LOAD ||
                         cmd == AUDIOHW_CMD_TRIM_SAVE ||
                         cmd == AUDIOHW_CMD_TRIM_STAT ||
                         cmd == AUDIOHW_CMD_TRIM_RESET ||
                         cmd == AUDIOHW_CMD_PW_TIMEOUT_GET ||
                         cmd == AUDIOHW_CMD_PW_TIMEOUT_SAVE)
                {
                    /* L/R trim persistence (TODO item 3). This branch exists
                     * because quadflashlib drives PORT_SQI_* with synchronous
                     * port I/O and the .xn declares those ports on THIS tile:
                     * called from the tile[1] diagnostic core they wedge. The
                     * first design put a dedicated task on tile[0] and xmap
                     * refused it (8/8 cores, 10/10 timers), so the flash calls
                     * ride the channel this task already services, exactly as
                     * csd_diag_regs.xc does for the I2C bus.
                     *
                     * Why this does NOT repeat the identity-module death:
                     * that revision ran a blocking OTP read AHEAD of this
                     * select loop, so the server never reached select at all.
                     * Flash work here exists only INSIDE a select case, so the
                     * server is demonstrably serving before any flash call
                     * can happen, and a client that never gets a reply has
                     * its own timeout (csd_diag.py) rather than an infinite
                     * wait. Every failure the library reports is returned as
                     * a code; nothing here spins.
                     *
                     * Scalars in, scalars out -- nothing crosses the tile
                     * boundary by pointer, per csd_identity.h. The sector
                     * buffer is static inside csd_trim_store.c and never
                     * leaves that translation unit. */
                    /* The QSPI clock block is a CLAIMED tile resource: XC
                     * declares it (c_trim_qspi, file scope) and xmap gives
                     * this task a handle. Handing quadflashlib a raw
                     * XS1_CLKBLK_n from C instead died with
                     * ET_ILLEGAL_RESOURCE in configure_clock_src, which is
                     * a RESOURCE EXCEPTION -- from this task that means the
                     * codec server dies and the board goes silent, so the
                     * claim is not a formality. (unsigned) cast of a clock
                     * is the same idiom user_main.h uses for chanends. */
                    unsafe {
                        csd_trim_set_clkblk((unsigned) c_trim_qspi);
                    }

                    if (cmd == AUDIOHW_CMD_TRIM_LOAD)
                    {
                        /* Reply the pair, do not publish it: the mailbox
                         * static is tile[1] local and only tile[1] may write
                         * it. Status is a second word so packed==0 (the
                         * reset default) cannot read as a failure. */
                        /* Both replies are scalars -- no pointer crosses the
                         * tile boundary, per csd_identity.h. A C-defined
                         * unsigned* parameter called from XC does not link at
                         * all (C pointer vs xC pointer), so this shape is not
                         * merely tidier, it is the only one that compiles. */
                        unsigned packed = csd_trim_boot_load();
                        c[i] <: packed;
                        c[i] <: csd_trim_status_word(1u);   /* load status */
                    }
                    else if (cmd == AUDIOHW_CMD_TRIM_SAVE)
                    {
                        unsigned packed = 0u;      /* plain local: channel
                                                    * operators take a variable */
                        c[i] :> packed;
                        unsigned ok = (unsigned) csd_trim_journal_now(packed);
                        c[i] <: ok;
                    }
                    else if (cmd == AUDIOHW_CMD_TRIM_RESET)
                    {
                        /* Default condition at the CURRENT record version, so it
                         * supersedes any record this image cannot use -- the
                         * bisect escape hatch. Replies the packed value it wrote
                         * and the load status, so the caller adopts defaults
                         * through the same path a boot load uses. */
                        csd_trim_reset_defaults();
                        c[i] <: (unsigned) 0u;
                        c[i] <: csd_trim_status_word(1u);
                    }
                    else if (cmd == AUDIOHW_CMD_PW_TIMEOUT_GET)
                    {
                        /* Owner case 14. The store is only truthful after a
                         * load, and the assistant may ask before the diagnostic
                         * task has issued TRIM_LOAD -- answering the compile-time
                         * default in that case would be mistaken for "flash said
                         * 300". boot_load is idempotent by its own contract, so
                         * asking here is cheap and removes the ordering hazard. */
                        if (csd_trim_status_word(1u) == 0u) (void) csd_trim_boot_load();
                        unsigned v = (unsigned) csd_trim_pw_timeout_get();
                        c[i] <: v;
                    }
                    else if (cmd == AUDIOHW_CMD_PW_TIMEOUT_SAVE)
                    {
                        /* The trim pair arrives as an ARGUMENT for the same
                         * reason TRIM_SAVE takes one: tile[0] reading the
                         * tile[1] mailbox journalled zeros while seq climbed.
                         * Timeout and trims go out in ONE record, so a partial
                         * failure can never leave the two settings disagreeing. */
                        int sec = 0;
                        unsigned packed = 0u;
                        c[i] :> sec;
                        c[i] :> packed;
                        csd_trim_pw_timeout_set(sec);
                        unsigned ok = (unsigned) csd_trim_journal_now(packed);
                        c[i] <: ok;
                    }
                    else
                    {
                        unsigned idx = 0;
                        c[i] :> idx;
                        c[i] <: csd_trim_status_word(idx);
                    }
                }
                else if (cmd == AUDIOHW_CMD_IDENTITY)
                {
                    /* Answers from the exported accessors; this task is on
                     * tile[0], the tile those statics live on, so they are the
                     * real values here. Replies a fixed word count whether or
                     * not the read has run: a not-yet-read board is data, not
                     * an error, and the client distinguishes the two with the
                     * ready word.
                     *
                     * Reads memory only -- never OTP -- so a wedged OTP read
                     * cannot stall this reply and take the codec server with
                     * it. That was not theoretical: an earlier revision ran the
                     * identity read inline in this task and the whole bench
                     * went dead.
                     *
                     * Plain locals on every send, for the same reason as the
                     * client: nothing here relies on the channel operators
                     * accepting an expression or a struct member. */
                    /* Scalars only from the C half -- see csd_identity.h for
                     * why nothing here takes a pointer. Reads memory, never
                     * OTP, so a wedged OTP read cannot stall this reply and
                     * take the codec server down with it (an earlier revision
                     * ran the identity read inline here and killed the bench). */
                    unsigned ready = csd_identity_is_ready();
                    unsigned stage = csd_identity_get_stage();
                    unsigned source = (unsigned) csd_identity_source();
                    unsigned long long h = csd_identity_hash();
                    unsigned hi = (unsigned)(h >> 32);
                    unsigned lo = (unsigned) h;

                    c[i] <: ready;
                    c[i] <: stage;
                    c[i] <: source;
                    c[i] <: hi;
                    c[i] <: lo;
                    for (unsigned k = 0; k < CSD_ID_MATERIAL_WORDS; k++) {
                        unsigned v = csd_identity_material_word(k);
                        c[i] <: v;
                    }
                    /* The serial string travels as packed words, never as a
                     * char*: the OT/DV formatting rule stays in csd_identity.c
                     * alone, and no pointer crosses the language or tile
                     * boundary. */
                    for (unsigned k = 0; k < CSD_ID_STR_WORDS; k++) {
                        unsigned w = csd_identity_str_word(k);
                        c[i] <: w;
                    }
                }
                else if (cmd == AUDIOHW_CMD_GPIORD)
                {
                    unsigned bank, value;
                    c[i] :> bank;
                    //  add gpio read
                    c[i] <: value;
                    return;
                    debug_printf("Cmd:\t0x%x\tPin:0x%x\tValue:0x%x\n", AUDIOHW_CMD_GPIORD, bank, value );
                }
                else if (cmd == AUDIOHW_CMD_GPIOWR)
                {
                    /* bring-over fd9242e: GPIO_WR bank 0 updates the reset word,
                     * bank 2/3 (4E/4F LED requests) refresh the display; all port
                     * writes go through led_write_words so reset + LED bits
                     * compose without ever fighting for the same pins. */
                    unsigned bank, value;
                    c[i] :> bank;
                    c[i] :> value;

                    if (0 == bank) {
                        gpio_8d_reset = value & 0x30;
                        led_render();
                    } else if (2 == bank || 3 == bank) {
                        led_render();             /* display owns 4E/4F now */
                    }
                    debug_printf("Cmd:\t0x%x\tPin:0x%x\tValue:0x%x\n", AUDIOHW_CMD_GPIOWR, bank, value );
                } 
                else if (cmd == AUDIOHW_CMD_COMP_UPDATE)
                {
                    unsigned channel, item;
                    int value;
                    c[i] :> channel;    
                    c[i] :> item;
                    c[i] :> value;
                    unsigned RegAddrLo, RegAddrHi;                  
                    RegAddrLo = 
                        (   item == THD_C2  ?   ( channel == CH_LEFT ? ES9219Q_THD_COMP_C2_LO               : ES9219Q_THD_COMP_C2_CH2_LO)           : 
                            item == THD_C3  ?   ( channel == CH_LEFT ? ES9219Q_THD_COMP_C3_LO               : ES9219Q_THD_COMP_C3_CH2_LO)           :
                            item == XTLK    ?   ( channel == CH_LEFT ? ES9219Q_CROSSTALK_COMP_SCALE_CH1_LO  : ES9219Q_CROSSTALK_COMP_SCALE_CH2_LO ) : 
                                                (unsigned)0
                        );
                    RegAddrHi = 
                        (   item == THD_C2  ?   ( channel == CH_LEFT ? ES9219Q_THD_COMP_C2_HI               : ES9219Q_THD_COMP_C2_CH2_HI)           : 
                            item == THD_C3  ?   ( channel == CH_LEFT ? ES9219Q_THD_COMP_C3_HI               : ES9219Q_THD_COMP_C3_CH2_HI)           : 
                            item == XTLK    ?   ( channel == CH_LEFT ? ES9219Q_CROSSTALK_COMP_SCALE_CH1_HI  : ES9219Q_CROSSTALK_COMP_SCALE_CH2_HI ) : 
                                                (unsigned)0
                        );
                        
                    if (NULL == RegAddrLo || NULL == RegAddrHi )  
                        break;

                    if (item == THD_C2)      s_thd_c2[channel == CH_LEFT ? 0 : 1] = value;
                    else if (item == THD_C3) s_thd_c3[channel == CH_LEFT ? 0 : 1] = value;
                    else if (item == XTLK)   s_xtalk_sc[channel == CH_LEFT ? 0 : 1] = value;

                    ES9219Q_REGWRITE(RegAddrLo, (uint8_t)((value >> 0) & 0xFF), i2c);
                    ES9219Q_REGWRITE(RegAddrHi, (uint8_t)((value >> 8) & 0xFF), i2c);
                    
                }
                else if (cmd == AUDIOHW_CMD_VOLUME_UPDATE)
                {
                    /* Legacy channel path (MIXER=0 shape / rollback): the
                     * shipping MIXER=1 build delivers host volume via
                     * csd_vol_mailbox (drain tick below). Same applier --
                     * single writer invariant is per-code, not per-path. */
                    unsigned channel;
                    int valueA, valueDL;
                    c[i] :> channel;
                    c[i] :> valueA;
                    c[i] :> valueDL;
                    vol_apply_host_request(channel, valueA, valueDL, i2c);
                }
                else if (cmd == AUDIOHW_CMD_MUTE_SET)
                {
                    /* Legacy channel path -- see VOLUME_UPDATE above. */
                    unsigned muted;
                    c[i] :> muted;
                    vol_apply_host_mute(muted, i2c);
                }
                else if (cmd == AUDIOHW_CMD_LED_STATUS)
                {
                    /* bring-over fd9242e: boot health report from AudioHwInit */
                    unsigned st;
                    c[i] :> st;
                    debug_printf("LED_STATUS: %d\n", st);
                    if (st == LED_ST_CHIPID_FAIL) { led_state = LED_ST_CHIPID_FAIL; led_on = 1; }
                    else if (st == LED_ST_BYPASS) {
                        led_state = LED_ST_BYPASS; led_on = 1;
                        led_bypass_until = led_now + 300000000u;    /* 3 s */
                    }
                    else if (st == LED_ST_ALL_OFF && !host_muted) {
                        led_state = (led_tier != 0) ? LED_ST_RATE : LED_ST_ALL_OFF;
                    }
                    led_render();
                }
                else if (cmd == AUDIOHW_CMD_LED_RATE)
                {
                    /* bring-over fd9242e: rate tier from AudioHwConfig */
                    unsigned f, dsd;
                    c[i] :> f;
                    c[i] :> dsd;
                    if (dsd != 0)              led_tier = 4;
                    else if (f <= 48000)       led_tier = 1;
                    else if (f <= 96000)       led_tier = 2;
                    else if (f <= 192000)      led_tier = 3;
                    else                       led_tier = 4;
                    if (!host_muted && led_state != LED_ST_CHIPID_FAIL && led_state != LED_ST_BYPASS) {
                        led_state = LED_ST_RATE;
                        led_render();
                    }
                }
                else if (cmd == AUDIOHW_CMD_MUTE_RESYNC)
                {
                    /* AudioHwConfig's unmute just overwrote reg 7; re-assert mute. */
                    csd_reg7_write(host_muted ? ES9219Q_MUTE : ES9219Q_UNMUTE, i2c);
                }
                else if (cmd == AUDIOHW_CMD_EXIT)
                {
                    i2c.shutdown();
                    return;
                }
                break;

            /* ---- Button volume (bring-over a5bc0ed): 50 ms debounce FSM
             * inlined in the mixer's own task — XC forbids exchanging
             * channels between tasks combined onto one thread, and only this
             * task may mutate the mixer. Active-high pads (pull-downs set at
             * task entry); act on the edge confirmed stable for the window. */
            case btn_up_stable => p_butt_up when pinsneq(btn_up_val) :> btn_up_val:
                btn_up_stable = 0;
                btn_pair_fsm_edge(&btn_pair, BTN_PAIR_UP);
                btn_up_tmr :> btn_up_to;
                btn_up_to += BTN_DEBOUNCE_TICKS;
                break;
            case !btn_up_stable => btn_up_tmr when timerafter(btn_up_to) :> void:
                btn_up_stable = 1;
                p_butt_up :> btn_up_val;                    /* RE-SAMPLE pad */
                {
                    unsigned ev = btn_pair_fsm_stable(&btn_pair, BTN_PAIR_UP,
                                                      btn_up_val);
                    if (ev == BTN_PAIR_EV_STEP_UP) {        /* confirmed press */
                        volBtnDb8 += VOL_BTN_STEP_DB8;      /* +1 dB */
                        vol_clamp_button();
                        debug_printf("BTN_UP btn88:%d\n", volBtnDb8);
                        vol_apply_all(i2c);
                    }
                    if (btn_pair.hold_armed && !do_both) {  /* arm the 1 s hold */
                        do_both = 1;
                        btn_both_tmr :> btn_both_to;
                        btn_both_to += BTN_HOLD_TICKS;
                    }
                }
                break;

            case btn_dn_stable => p_butt_down when pinsneq(btn_dn_val) :> btn_dn_val:
                btn_dn_stable = 0;
                btn_pair_fsm_edge(&btn_pair, BTN_PAIR_DOWN);
                btn_dn_tmr :> btn_dn_to;
                btn_dn_to += BTN_DEBOUNCE_TICKS;
                break;
            case !btn_dn_stable => btn_dn_tmr when timerafter(btn_dn_to) :> void:
                btn_dn_stable = 1;
                p_butt_down :> btn_dn_val;                  /* RE-SAMPLE pad */
                {
                    unsigned ev = btn_pair_fsm_stable(&btn_pair, BTN_PAIR_DOWN,
                                                      btn_dn_val);
                    if (ev == BTN_PAIR_EV_STEP_DOWN) {      /* confirmed press */
                        volBtnDb8 -= VOL_BTN_STEP_DB8;      /* -1 dB */
                        vol_clamp_button();
                        debug_printf("BTN_DOWN btn88:%d\n", volBtnDb8);
                        vol_apply_all(i2c);
                    }
                    if (btn_pair.hold_armed && !do_both) {
                        do_both = 1;
                        btn_both_tmr :> btn_both_to;
                        btn_both_to += BTN_HOLD_TICKS;
                    }
                }
                break;

            /* 1 s of BOTH buttons: the FSM re-validates (pressed AND stable
             * AND not fired yet) and decides; we only act. Re-arm after a
             * mid-hold bounce happens through the window-expiry path above. */
            case do_both => btn_both_tmr when timerafter(btn_both_to) :> void:
                do_both = 0;
                if (btn_pair_fsm_hold_expired(&btn_pair) == BTN_PAIR_EV_FILTER_TOGGLE) {
                    unsigned next_en = csd_eq_t0_get_en() ? 0u : 1u;
                    csd_eq_t0_set_en(next_en);
                    vol_apply_all(i2c);
                    led_render();
                }
                break;
        }
    }

}


void csd_AudioHwRemote(chanend c[])
{
    i2c_master_if i2c[1];

    par {
        [[combine]] par
        {
            i2c_master(i2c, 1, p_i2c_scl, p_i2c_sda, 400);
            /* Buttons are serviced inside AudioHwRemoteTile0 (50 ms debounce
             * inlined there — the mixer state must live with the port owner).
             * button_debounce_task instances removed: a port may only be
             * selected by one task. */
                        /* 2 client channels (chanend diet 2026-11-04):
             * [0] audio core's codec access, [1] the diagnostic core's
             * register/trim proxy. Old [1] (ep0 volume) moved to
             * csd_vol_mailbox (same-tile statics), old [2] was dead.
             * AudioHwRemoteTile0 already dispatches AUDIOHW_CMD_REGRD/REGWR
             * generically for any c[i] it selects on, so this adds no
             * server-side code and, more importantly, no second I2C client --
             * the task at c[1] shares the one bus owner instead of racing it. */
            #ifdef CSD_IDLE_POWER
            /* n=3: index 2 carries the idle-power actuator commands from the
             * tile[1] assistant (TODO item 7). Riding c_audiohw[] rather than a
             * dedicated chan is deliberate -- this array's send/receive pairing
             * is bench-proven (uc_audiohw1 REGWR/REGRD, uc_audiohw_diag SCPI),
             * and a fresh scalar chan silently never paired on the first try
             * (measured 2026-11-05: server heartbeat alive, 'server recv'
             * never printed once, assistant blocked at its first send). */
            AudioHwRemoteTile0(c, 3, i2c[0]);
#else
            AudioHwRemoteTile0(c, 2, i2c[0]);
#endif
        }
    }
}

unsafe chanend uc_audiohw1; // audio core to i2c
#ifdef CSD_IDLE_POWER
/* Idle power (TODO item 7): the tile[1] assistant's command channel.
 * One-way, assistant -> server. A dedicated chanend (not another index of
 * c_audiohw[]) for the same reason uc_audiohw_diag is one: the power
 * protocol has its own message words and its own receive site, and
 * sharing the audio core's channel would let a power command be read by
 * the wrong case. Bound to c_audiohw[2] in src/core/user_main.h. */
unsafe chanend uc_power;
#endif

// unsafe chanend uc_audiohw2;  //i2c hardware volume control from lib_xua
// retired 2026-11-04 chanend diet: ep0 and this server are BOTH tile[0];
// volume/mute now ride csd_vol_mailbox.c (same-tile seqlock statics), so the
// two tile[0] chanends were an intra-tile message paying cross-tile rent.
// unsafe chanend uc_audiohw3; //xscope in -- DEAD: zero send sites tree-wide;
// both its ends sat on tile[0]. Retired like index 4 (commit 4f06061).
unsafe chanend uc_audiohw4; //button up
unsafe chanend uc_audiohw5; //botton down
/* Diagnostic core's codec-register channel (SCPI over USB MIDI). Bound to
 * c_audiohw[3] in src/core/user_main.h; the tile-0 server services it through
 * the same `case c[int i]` branch as the others, so no server-side code is
 * needed for REGWR/REGRD. Dedicated index on purpose: sharing uc_audiohw1
 * would let a bench request interleave with the audio core's own request/reply
 * and read back the wrong answer. */
unsafe chanend uc_audiohw_diag;

static inline void DAC_PLL_REGWRITE(unsigned reg, unsigned val)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_PLLREGWR;
        uc_audiohw1 <: reg;
        uc_audiohw1 <: val;
        //debug_printf("PLL_WRITE\tAddr: 0x%x\t(%d)\tValue: 0x%x\n", reg, reg, val );
    }
}

/* Report the frame clock tile[1] has configured, so the tile[0] interlock
 * decides on what the codec actually receives. */
static inline void DAC_HWCFG_RATE(unsigned samFreq, unsigned forceLanded)
{
    /* A chanend cannot be initialised in a declaration in XC, so use the
     * shared channel directly, as DAC_REGWRITE above does. The force flag
     * travels with the frame clock: the OSF-grant interlock grants only for
     * a family clock the rate force actually installed -- a 384 kHz HOST
     * stream reaches 384000 without any resampling. */
    unsafe {
        uc_audiohw1 <: AUDIOHW_CMD_HWCFG_RATE;
        uc_audiohw1 <: samFreq;
        uc_audiohw1 <: forceLanded;
    }
}

/* The persisted option, fetched from the tile that owns the flash store. One
 * word, one round trip, taken at stream start -- never a bare read of the
 * tile[0] static from here. */
static inline unsigned DAC_TRIM_SRC_GET(void)
{
    unsigned v = 0u;
    unsafe {
        uc_audiohw1 <: AUDIOHW_CMD_TRIM_UPS_GET;
        uc_audiohw1 :> v;
    }
    return v;
}

static inline unsigned DAC_UPS_SET(unsigned want, unsigned persist,
                                   unsigned ovr8)
{
    /* ovr8 (2026-11-11): the OSF bypass is legal ONLY when the wire stream
     * truly is 8x-oversampled data (ES9219 datasheet, Reg 7 BYPASS_OSF:
     * PCM OSF-bypass mode means fs = frame-clock/8). At ratio 2 (192k host
     * -> 384k wire) the bypass starves the modulators by 4x: the analog
     * output is garbage, which is what poisoned the armed mic loopback
     * (F-C). The tile[0] grant interlock takes this with famclk +
     * force-landed. REVERT: drop the parameter and the interlock term. */
    unsigned applied, samfreq, refusals;
    unsafe {
        uc_audiohw1 <: AUDIOHW_CMD_UPS_SET;
        uc_audiohw1 <: want;
        uc_audiohw1 <: persist;
        uc_audiohw1 <: ovr8;
        uc_audiohw1 :> applied;
        uc_audiohw1 :> samfreq;
        uc_audiohw1 :> refusals;
    }
    (void)samfreq; (void)refusals;
    return applied;
}

static inline void DAC_REGWRITE(unsigned reg, unsigned val)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_REGWR;
        uc_audiohw1 <: reg;
        uc_audiohw1 <: val;
        //debug_printf("I2C_WRITE\tAddr: 0x%x\t(%d)\tValue: 0x%x\t(%d)\n", reg, reg, val, val );
    }
}


static inline void DAC_REGREAD(unsigned reg, unsigned &val)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_REGRD;
        uc_audiohw1 <: reg;
        uc_audiohw1 :> val;
        //debug_printf("I2C_READ\tAddr: 0x%x\t(%d)\tValue: 0x%x\t(%d)\n", reg, reg, val, val );
    }
}

static inline void GPIO_WR(unsigned bank, unsigned val)
{
    //debug_printf("AudioHwRemote_GPIO_Write_Requesting\n");
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_GPIOWR;
        uc_audiohw1 <: bank;
        uc_audiohw1 <: val;
        debug_printf("GPIO_WR\tPin: 0x%x\tValue: 0x%x\n", bank, val );
    }
}

static inline void GPIO_RD(unsigned reg, unsigned &val)
{
    //debug_printf("AudioHwRemote_GPIO_Read_Requesting\n");
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_GPIORD;
        uc_audiohw1 <: reg;
        uc_audiohw1 :> val;
        debug_printf("GPIO_RD\tPin: 0x%x\tValue: 0x%x\n", reg, val );
    }
}

/* Mute intent to the server task (sole writer of reg 7 and the LED ports).
 * Sent on the caller's channel so it stays FIFO-ordered with the volume
 * writes that precede/follow it on the same channel. */
static inline void DAC_MUTE_SET(chanend c, unsigned muted)
{
    unsafe
    {
        c <: (unsigned) AUDIOHW_CMD_MUTE_SET;
        c <: muted;
    }
}

/* Re-assert reg 7 for the current host mute state. Called after AudioHwConfig,
 * whose UnMute write would otherwise silently override a host mute. */
static inline void DAC_MUTE_RESYNC(void)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_MUTE_RESYNC;
    }
}

/* LED status senders (bring-over fd9242e, adapted): the display state machine
 * lives entirely in the tile[0] server task; tile[1] only reports events. */
static inline void DAC_LED_STATUS(unsigned st)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_LED_STATUS;
        uc_audiohw1 <: st;
    }
}

static inline void DAC_LED_RATE(unsigned samFreq, unsigned dsdMode)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_LED_RATE;
        uc_audiohw1 <: samFreq;
        uc_audiohw1 <: dsdMode;
    }
}

void csd_AudioHwChanInit(chanend c)
{
    unsafe{uc_audiohw1 = c;}
}

/*  split total volume into analog and digital volume. 
 *  Analog volume has priority and digital volume trims the remaining gain. 
 */
{int, int} ADVolume_Split(int channel, int volume){
    int const A_RES = 512, D_RES = 128, A_RANGE = (-24 *256);
    float AVol = 0, DVol = 0, Vol_dB = volume;
    AVol = ceil(((Vol_dB >= A_RANGE) ? Vol_dB : A_RANGE) / A_RES) * A_RES;
    DVol = ceil((Vol_dB - AVol) / D_RES) * D_RES;
    printf("Ch:%d\tVol_dB:\t%2.2f\tA:\t%2.2f\tD:\t%2.2f\n", channel, (float)Vol_dB/256, (float)AVol/256, (float)DVol/256);
    return {(int)AVol, (int)DVol};
}

/* Update the volume of the audio hardware
 *
 * chanend diet 2026-11-04: no chanend parameter. ep0 and the codec server
 * share tile[0], so the request is posted to csd_vol_mailbox (same-tile
 * seqlock statics) and drained by the server's 1 ms tick. The old channel
 * (c_audiohw[1]) carried these words inside one tile at the price of 2
 * tile[0] chanends. */
void AudioHwRemote_Volume_Update(unsigned channel, unsigned val)
{
    unsigned AVol, DVol;
    unsigned muted;
    debug_printf("Volume_Update:\tMIN: %d\tValue: %d\n", (int32_t)(int16_t)MIN_VOLUME, val);
    /* lib_xua forwards UAC2 -inf (0x8000) here on FU_MUTE SET_CUR (updateVol),
     * and the real dB on unmute/volume SET_CUR. Sign-extend, then anything at or
     * below the USB floor is a mute request. The server task is the single owner
     * of mute state, reg 7 and the LED ports, so forward intent unconditionally:
     * reg 7 is a hardware mute and the volume registers are never touched while
     * muted, so the unmute that follows restores the level with nothing cached. */
    muted = ((int)(int16_t)val <= (int)(int16_t)MIN_VOLUME) ? 1u : 0u;
    csd_vol_mb_post_mute(muted);           /* mute first: same order as the
                                            * old same-FIFO DAC_MUTE_SET */
    if (muted) return;                     /* keep codec regs at last host level */
    {AVol, DVol} = ADVolume_Split(channel, val);
    csd_vol_mb_post_volume(channel, (int)AVol, (int)DVol);
    /* Volume colour ladder removed (bring-over fd9242e): its AudioHwRemote_LED_Update
     * wrote nothing (GPIO_WR lines were already commented out). Display is the
     * tile[0] state machine — rate tier + mute blue. Volume display can be
     * re-added there in the future LED-assignment pass. */
}

void AudioHwRemote_Balance_Update(chanend c_audiohwremote, unsigned val)
{
    unsafe
    {
        c_audiohwremote <: (unsigned) AUDIOHW_CMD_BALANCE_UPDATE;;
        c_audiohwremote <: val;
    }
}

static inline void AudioHwRemote_Comp_Update(unsigned item, unsigned channel, int value)
{
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_COMP_UPDATE;
        uc_audiohw1 <: item;
        uc_audiohw1 <: channel;
        uc_audiohw1 <: value;
    }
}

void process_xscope(chanend xscope_data_in) {
    int bytesRead = 0;
    unsigned char buffer[256];

    xscope_connect_data_from_host(xscope_data_in);

    while (1) {
        select {
            case xscope_data_from_host(xscope_data_in, buffer, bytesRead):
                if (bytesRead) {
                    printstr(buffer);
                    int value = atoi(buffer);
                    debug_printf("param: %d\n", value);
                    int i = 0;
                    //while ((i < bytesRead) && ('0' <= buffer[i]) && (buffer[i] <= '9')){
                    //    i++;
                    //}
                    for (i = 0; (i < bytesRead) && ('0' <= buffer[i]) && (buffer[i] <= '9'); i++) {
                    }
                    if (buffer[i] == 'l')
                    {
                        if      (buffer[i+1] == '2'){
                            AudioHwRemote_Comp_Update (THD_C2,  CH_LEFT, value);
                        }else if(buffer[i+1] == '3'){
                            AudioHwRemote_Comp_Update (THD_C3,  CH_LEFT, value);
                        }else if(buffer[i+1] == 'x'){
                            AudioHwRemote_Comp_Update (XTLK,    CH_LEFT, value);
                        }else{
                            debug_printf("internal error, impossible case");
                            break;
                        }     
                        break;
                    }
                    else if (buffer[i] == 'r')
                    {
                        if      (buffer[i+1] == '2'){
                            AudioHwRemote_Comp_Update (THD_C2,  CH_RIGHT, value);
                        }else if(buffer[i+1] == '3'){
                            AudioHwRemote_Comp_Update (THD_C3,  CH_RIGHT, value);
                        }else if(buffer[i+1] == 'x'){
                            AudioHwRemote_Comp_Update (XTLK,    CH_RIGHT, value);
                        }else{
                            debug_printf("internal error, impossible case");
                            break;
                        }                            
                        break;
                    }
                    else{
                        debug_printf("internal error, impossible case");
                        break;
                    }
                    break;
                }
            break;
        }
    }
}

/* Note this is called from tile[1] but the I2C lines to the CODEC are on tile[0]
 * use a channel to communicate CODEC reg read/writes to a remote core 
 */
void csd_AudioHwInit(const csd_config_t &config)
{
    csd_audiohw_lock();
    unsigned regVal = 0;
    uint8_t AnalogVolume = 0; 
    uint8_t UserVolummeL = 0, UserVolummeR = 0;  //0.5dB steps
    int16_t ThdCompC2Ch1 = 0, ThdCompC3Ch1 = 0; 
    int16_t ThdCompC2Ch2 = 0, ThdCompC3Ch2 = 0; 
    int16_t CrosstalkCompCh1 = 0, CrosstalkCompCh2 = 0; //0x0001 is -126dB 
    //uint32_t VolumeMasterTrim = 0x7FFFFFFF;
    
    debug_printf("=====================================================\n");
    debug_printf("Build with XTC Tools %d.%d.%d on %s\n", __XMOS_XTC_VERSION_MAJOR__, __XMOS_XTC_VERSION_MINOR__, __XMOS_XTC_VERSION_PATCH__, __DATE__ );
    debug_printf("Firmware %s\n", CSD_FW_VERSION);
    debug_printf("=====================================================\n");    
    delay_milliseconds(1);

    // Set the fractional divider if used
    sw_pll_fixed_clock(config.default_mclk);   /* lib_sw_pll pinned v2.4.1: single-arg API (v2.5.0 added required tile_mask; lib_xua develop still calls the old API) */
    debug_printf("sw_pll_fixed_clock_Done\n");
    delay_milliseconds(1);

    /* Assert codec reset + amp off for a clean state before releasing reset:
     * on a DFU-exit soft boot the codec can retain stale clock/ASRC state, and
     * a short reset pulse left it audible when the amp came on. Hold both low
     * for 20 ms, then release codec reset while keeping AMP_EN LOW until the
     * first stream UnMute. */
    GPIO_WR(0, 0x00u);
    delay_milliseconds(20);
    GPIO_WR(0 , 0x10u);
    delay_milliseconds(1);
#ifdef ES9219_USE_PLL_WITH_MCLK
    /* Marginal-PLL boards: start with the PLL enabled; if the chip-ID readback
     * fails (core has no clock), switch to PLL bypass and continue.
     * (bring-over ec898a2, validated: bypass locks instantly, all rates play) */
    unsigned idtries = 0;
    unsigned pll_bypass = 0;
    for (;;) {
        // start up sequence per ESS application note
        DAC_PLL_REGWRITE    (201 ,   0x19); //Set DAC Clock input to MCLK
        DAC_PLL_REGWRITE    (193 ,   0xC0); //Turn On PLL Charge Pump and VCo
        DAC_PLL_REGWRITE    (194 ,   0x00); //Set Clock_IN_DIV = 8 and FB_DIV = 131072
        DAC_PLL_REGWRITE    (195 ,   0x00); 
        DAC_PLL_REGWRITE    (196 ,   0x82); 
        if (pll_bypass) {
            DAC_PLL_REGWRITE(197, 0x80);    // PLL_BYPASS=1: clock around the loop
            debug_printf(ANSI_CYAN "CLOCK CONFIGURATION: \"MCLK => BYPASS => SYSTEM CLOCK\"" ANSI_RESET "\n");
        } else {
            DAC_PLL_REGWRITE(197, 0x00);
            debug_printf(ANSI_CYAN "CLOCK CONFIGURATION: \"MCLK => PLL => SYSTEM CLOCK\"" ANSI_RESET "\n");
        }
        DAC_PLL_REGWRITE    (198 ,   0x02); //Set Clock_OUT_Div = 2, and PFE_DELAY to 1.5ns
        DAC_PLL_REGWRITE    (199 ,   0xC2); 
        DAC_PLL_REGWRITE    (200 ,   0x0C); //Turn On PLL regulators as final step
        delay_milliseconds(1);

        // Check we can talk to the DAC (retry: marginal boards boot slow)
        for (idtries = 0; idtries < 20; idtries++) {
            DAC_REGREAD(0x40, regVal);
            if (regVal != 0) break;
            delay_milliseconds(5);
        }
        debug_printf("CHIPID tries: %d (pll_bypass=%d)\n", idtries, pll_bypass);
        if (regVal != 0) break;
        if (pll_bypass) break;          // both paths failed: fall through to assert
        pll_bypass = 1;                 // PLL enabled didn't clock the core: fall back
    }
    if (regVal == 0) {
        DAC_LED_STATUS(LED_ST_CHIPID_FAIL);   /* blink red forever until assert kills us */
        delay_milliseconds(2000);             /* let the tile[0] task render it */
    }
#endif
        
    /* mvp (origin/mvp 16de3fa): probe all 61 regs, and if the codec is
     * unreachable at 0x40, bypass the PLL and run MCLK directly instead of
     * asserting. main's variant (assert + LED status) is archived at
     * archive_revBB/clearsounddac_board_revBB.xc — restore if the bypass
     * path hides a real I2C fault on the bench. */
    for (unsigned reg = 0 ; reg < 61 ; reg++ ){
        DAC_REGREAD(reg, regVal);
         debug_printf("I2C_READ\tAddr: 0x%x\t(%d)\tValue: 0x%x\t(%d)\n", reg, reg, regVal, regVal );
    }
    
    // Check we can talk to the DAC    
    DAC_REGREAD(0x40, regVal);
    if (regVal == 0 ){
        debug_printf(ANSI_RED "Error: No CODEC found at I2C address 0x%x\n" ANSI_RESET, ES9219Q_I2C_DEVICE_ADDR);
        debug_printf("I2C Communication failed, Bypass PLL use MCLK directly.\n");
        DAC_PLL_REGWRITE    (197 ,   0x80);     //bypass pll
        delay_milliseconds(1);
    }
    DAC_REGREAD(0x40, regVal);
    /* Automute field dropped from the print (TODO item 1): the read itself
     * stays -- it is the chip-presence probe -- but nothing decodes or
     * reports its automute bits any more. */
    debug_printf(ANSI_CYAN "CHIPI_ID:\t0x%x\tDPLL_LOCK:\t0x%x" ANSI_RESET "\n", (regVal >>2), (regVal & 0x01));
    assert(regVal != 0);
    
    // General Comment:
    // XMOS's I2C lib is very low overhead on physical layer. There is no need to batch send I2C commands. 

    DAC_REGWRITE    (ES9219Q_AMP_CONFIG,                    (uint8_t)(ES9219Q_AMP_PDB_SS | ES9219Q_AMP_MODE) ); 
    DAC_REGWRITE    (ES9219Q_ANALOG_VOL_CTRL,               ((0b010 << 5) | (AnalogVolume & 0x1F)));

    /* NO channel-mixing or automute writes, by owner directive 2026-11-05.
     * Reg 0x02 (MIXING_N_AUTOMUTE_CONFIG) carries CH1_MIX_SEL/CH2_MIX_SEL, and
     * those fields route one I2S slot to both DAC channels -- a codec that is
     * told to mix one channel onto both reproduces the right slot on both
     * outputs and goes silent on a left-only stream. Nothing here may put the
     * DAC into that state, so the former writes (0x02 with MIX_SEL_DEFAULTS,
     * 0x04 automute time 128, 0x05 automute level 104) are REMOVED rather than
     * left commented, and reg 0x02/0x04/0x05 are additionally refused at the
     * SCPI REGister:WRITE choke point in csd_diag_regs.xc. The chip runs these
     * registers on its own reset defaults (measured boot 0x02=0x34, which is
     * NOT the 0x04 the old MIX_SEL_DEFAULTS literal claimed).
     * Earlier context, kept because it explains why automute was useless here:
     * automute never fixed case A -- the artifact scales with unmuted exposure
     * and survives the automute state (0x48=0x32 asserted, first stream still
     * popped; rig/case_a_timing.py, rig/first_stream_pop.py). */
    DAC_REGWRITE    (ES9219Q_GPIO12_CONFIG,                 ((3 << 4) | 1) ); //GPIO2 CLK out, GPIO1 lock status
    DAC_REGWRITE    (ES9219Q_VOL_CTRL_LO,                   UserVolummeL ); //GPIO2 CLK out, GPIO1 lock status
    DAC_REGWRITE    (ES9219Q_VOL_CTRL_HI,                   UserVolummeR ); //GPIO2 CLK out, GPIO1 lock status
    DAC_REGWRITE    (ES9219Q_DOP_N_VOL_RAMP_RATE,           (ES9219Q_DOP_N_VOL_RAMP_RATE_VALUE | ES9219Q_DOP_ENABLE | ES9219Q_VOLUME_RATE) );
    DAC_REGWRITE    (ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE,    (ES9219Q_FILTER_SHAPE | ES9219Q_BYPASS_OSF | ES9219Q_MUTE) );
    //DAC_REGWRITE    (ES9219Q_MASTER_MODE_N_SYNC_CONFIG,     ((0b01 << 5) | (0 << 4) || 2) ); //DATA_CLK = MCLK/4 for 192KHz, Disable MCLK = 128FS, DPLL 5461 FS edge Lock. 

    /* ---- L/R trim as codec register setup (owner directive 2026-11-04):
     * "volume trim is a function in the es9219 register setup, it does not
     * need to be computed in any audio path." The mixer-path multiply is a
     * pass-through now (csd_gen_mailbox.c); this boot writer plus the
     * SCPI-side immediate write (csd_diag_scpi.c) are the implementation.
     * Zero instructions per audio frame.
     *
     * Why a boot writer at all when SCPI writes immediately: the
     * flash-adopted pair (csd_diag_midi.xc boot adopt) never passes
     * through SCPI, so without this the trim read from flash would sit in
     * the mailbox un-applied -- the class of bug the persistence work
     * already documented. The dirty flag (set at reset and by every
     * csd_mb_put_trim) makes this block write the chip exactly once per
     * change, not once per init re-entry. csd_AudioHwInit runs on tile[1]
     * (the mailbox's owning tile) and reaches I2C only through DAC_REGWRITE
     * -> the tile[0] server, the file's existing idiom.
     *
     * Semantics and byte order: single implementation upstream, see
     * csd_trim_master_trim_q31 / csd_trim_reg_byte (csd_gen.h) comments. */
    {
        /* Cache lives in C (csd_pw_trim_boot_should_write): this function is now
         * also called by the idle-power re-init task on another par branch,
         * and function-scope statics are shared objects to the checker. */
        unsigned packed = csd_mb_get_trim();
        unsigned q31 = csd_trim_master_trim_q31(packed);
        if (csd_pw_trim_boot_should_write(q31)) {
            for (unsigned ti = 0; ti < 4u; ti++) {
                unsigned tb = csd_trim_reg_byte(q31, ti);
                DAC_REGWRITE(ES9219Q_MASTER_TRIM_BYTE0 + ti, (uint8_t)tb);
            }
            debug_printf("TRIMWR boot packed:0x%x q31:0x%x\n", packed, q31);
        }
    }
    //DAC_REGWRITE    (ES9219Q_GENERAL_CONFIG,              TBD ); 
    //DAC_REGWRITE    (ES9219Q_GPIO_CONFIG_N_AUTO_CLK_GEAR, TBD ); 

    DAC_REGWRITE    (ES9219Q_CHARGE_PUMP_CLOCK_CONFIG_LO,   (uint8_t)(ES9219Q_CP_CLK_DIV & 0xFF)); 
    DAC_REGWRITE    (ES9219Q_CHARGE_PUMP_CLOCK_CONFIG_HI,   (uint8_t)(ES9219Q_CP_CLK_SEL | ES9219Q_CP_CLK_EN | ((ES9219Q_CP_CLK_DIV >> 8) & 0xFF)) ); 
    
    DAC_REGWRITE    (ES9219Q_THD_BYPASS_N_MONO_MODE,        ( ES9219Q_BYPASS_THD | ES9219Q_MONO_MODE )); // Enable THD Compensation
    DAC_REGWRITE    (ES9219Q_CROSSTALK_COMP_CONFIG,         (uint8_t)(ES9219Q_BYPASS_CT | ES9219Q_ENABLE_PLL_LOCK ) ); 
    AudioHwRemote_Comp_Update (THD_C2,  CH_LEFT,    ThdCompC2Ch1       );
    AudioHwRemote_Comp_Update (THD_C2,  CH_RIGHT,   ThdCompC2Ch2       );
    AudioHwRemote_Comp_Update (THD_C3,  CH_LEFT,    ThdCompC3Ch1       );
    AudioHwRemote_Comp_Update (THD_C3,  CH_RIGHT,   ThdCompC3Ch2       );
    AudioHwRemote_Comp_Update (XTLK,    CH_LEFT,    CrosstalkCompCh1   );
    AudioHwRemote_Comp_Update (XTLK,    CH_RIGHT,   CrosstalkCompCh2   );
    
    //DAC_REGWRITE    (ES9219Q_ANALOG_CTRL_N_I2S_MON_CONFIG,  (uint8_t)(ES9219Q_DISALBE_ATR_CH2 | ES9219Q_DISALBE_ATR_CH1 | ES9219Q_PDB_ATR_R | ES9219Q_PDB_ATR_L) );     
    //DAC_REGWRITE    (ES9219Q_ANALOG_CTRL_OVERRIDE_1,        (uint8_t)(ES9219Q_CPH_APDB) );     
    //DAC_REGWRITE    (ES9219Q_ANALOG_CTRL_OVERRIDE_1,        (uint8_t)(ES9219Q_CPH_APDB | ES9219Q_ENAUX | ES9219Q_AREG_PDB | ES9219Q_ENPHA | ES9219Q_CPH_ENS | ES9219Q_CPH_ENW | ES9219Q_CP_CLKIO_SEL) );     
    //DAC_REGWRITE    (ES9219Q_ANALOG_CTRL_OVERRIDE_2,        (uint8_t)(ES9219Q_DIG_OVER_EN | ES9219Q_SEL1V | ES9219Q_SHTOUTB | ES9219Q_SHTINB) );     
    //DAC_REGWRITE    (ES9219Q_ANALOG_CTRL_OVERRIDE_3,        (uint8_t)(ES9219Q_ENFCB | ES9219Q_ENCP_OE | ES9219Q_ENAUX_OE | ES9219Q_CPL_ENS | ES9219Q_CPL_ENW | ES9219Q_SEL3V3_PS | ES9219Q_ENSM_PS | ES9219Q_SEL3V3_CPH ) );     
    //DAC_REGWRITE    (ES9219Q_ANALOG_CTRL_SIGNALS,           (uint8_t)((1 << 6) | (1 << 3) | (1 << 2) | 1) ); 
    // delay_milliseconds(10);

    // uint32_t fir1[128] = {};
    // for (unsigned i = 0 ; i < 128 ; i++ ){
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_ADDR,         (uint8_t)( TBD ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_DATA_BYTE0,   (uint8_t)((fir1[i] >> 0) & 0xFF ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_DATA_BYTE1,   (uint8_t)((fir1[i] >> 8) & 0xFF ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_DATA_BYTE2,   (uint8_t)((fir1[i] >> 16) & 0xFF ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_CONFIG,           (uint8_t)( 0x02 ) ); 
    // }   
    // DAC_REGWRITE    (ES9219Q_FIR_CONFIG,           (uint8_t)(SetEvenBits ? 0x04 : 0x00) ); 


    // uint32_t fir2[16] = {};
    // for (unsigned i = 0 ; i < 16 ; i++ ){
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_ADDR,         (uint8_t)( TBD ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_DATA_BYTE0,   (uint8_t)((fir2[i] >> 0) & 0xFF ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_DATA_BYTE1,   (uint8_t)((fir2[i] >> 8) & 0xFF ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_RAM_DATA_BYTE2,   (uint8_t)((fir2[i] >> 16) & 0xFF ) ); 
    //     DAC_REGWRITE    (ES9219Q_FIR_CONFIG,           (uint8_t)( 0x02 ) ); 
    // }   
    // DAC_REGWRITE    (ES9219Q_FIR_CONFIG,           (uint8_t)(SetEvenBits ? 0x04 : 0x00) ); 


    //for (unsigned reg = 0 ; reg < 61 ; reg++ ){
    //    DAC_REGREAD(reg, regVal);
    //     debug_printf("I2C_READ\tAddr: 0x%x\t(%d)\tValue: 0x%x\t(%d)\n", reg, reg, regVal, regVal );
    //}
    /* Codec configured, clocked and system-muted; keep AMP_EN LOW through
     * boot. The amplifier is enabled in csd_AudioHwConfig_UnMute, after a
     * stream config has stabilised the clocks/codec (boot/DFU-exit silent). */
    delay_milliseconds(2);
    GPIO_WR(0, 0x10u);
    csd_audiohw_unlock();
}

/* Configures the external audio hardware for the required sample frequency.
 * See gpio.h for I2C helper functions and gpio access
 */
/* Read the XS3 local timer (10 ns ticks) from C. Needed because the `timer`
 * type exists only in XC, and app C translation units cannot claim a timer
 * resource and also never receive CSD_EXTRA_FLAGS. The upsampling block
 * engine reads it twice per COMPUTE BLOCK (once per frame_advance host
 * pairs) for its worst-burst witness -- cost irrelevant at that cadence. */
extern /* the shim is called from C; give xcc a C-kind prototype */
unsigned csd_src_now(void)
{
    timer t;
    unsigned v;
    t :> v;
    return v;
}

void xua_csd_record_forced(unsigned samFreq, unsigned mClk);
extern void xua_csd_set_fabric_force(unsigned hz);
void csd_AudioHwConfig( unsigned samFreq, unsigned mClk, unsigned dsdMode,
                        unsigned sampRes_DAC, unsigned sampRes_ADC)
{
    csd_audiohw_lock();
    assert(samFreq >= 22050);
#ifdef CSD_GEN_EN
    /* Proof-of-execution for the rig: a leg that claims to have forced a
     * rate change must show this counter advance (MIXer:HWCfg?). Without it,
     * "re-config legs are clean" was vacuous -- plughw resamples silently, so
     * a 44.1k file can reach the endpoint as 48k and AudioHwConfig never
     * runs. Writer: audiohub core; reader: tile[1] SCPI. */
    csd_mb_note_hwcfg(samFreq, mClk);
#endif
#ifdef CSD_SRC_EN
    /* ---- internal rate force (owner directive 2026-11-07) ------------------
     * With the option on, the DAC runs at the family output rate regardless of
     * what the host is streaming. Nothing new is invented: this is the same
     * pair the host-driven path already drives on every rate change --
     * sw_pll_fixed_clock(mClk) plus the codec register script -- handed the
     * family values instead. lib_i2s derives BCLK and LRCLK as dividers of the
     * MCLK pin (i2s_frame_master_impl.h:17), so the whole I2S fabric follows
     * the one number. Nothing starves: the upsampler emits `ratio` output
     * frames per input frame, so 8x data at 384 kHz LRCLK comes from a 48 kHz
     * stream, and the USB feedback endpoint still tells the host 48 kHz.
     *
     * Only family input rates force (48/96/192 -> 384k, 44.1/88.2/176.4 ->
     * 352.8k). Any other rate leaves samFreq and mClk exactly as the host
     * asked, so the path that passed the 24-bit/384 kHz suite stays bit-for-bit
     * untouched, and an unknown rate is never silently retimed.
     *
     * Accepted side effect: MCLK feeds the whole I2S fabric, so the mic path is
     * retimed too. The owner has closed the ADC ("forget adc0"). */
    const unsigned host_hz = samFreq;
    /* PER-STREAM MODE, no operator intent: this function IS the setup window
     * (the audiohub loop is stopped here and re-runs it on every rate change).
     * Any host rate with a family gets the family wire rate; ratio 1 (384k /
     * 352.8k) stays native by construction. */
    {
        const unsigned fam0 = (dsdMode == 0u && csd_src_get_want()) ? csd_src_expected_out_hz(host_hz) : 0u;
        csd_src_set_mode(fam0 != 0u);
        /* CODEC GRANT belongs to setup, with the mode -- but it is LEGAL ONLY
         * AT RATIO 8 (48k -> 384k). ES9219Q reg 7 BYPASS_OSF means "the input
         * is external 8x data", so at ratio 4/2 the modulators are starved and
         * the analog output goes silent (board.xc AUDIOHW_CMD_UPS_SET says it
         * plainly; bench 2026-11-29: 192k with a blind grant measured -70 dBFS
         * on the mic while the wire carried the tone). Ratios 4 and 2 run the
         * engine with the codec's own OSF left ON, which is legal and audible. */
        csd_src_set_enabled(fam0 != 0u && host_hz == 48000u);
    }
    /* Default: no fabric override. Cleared on every reconfiguration so a rate
     * change that does NOT need the family rate can never inherit a stale wire
     * rate from the previous stream. */
    xua_csd_set_fabric_force(0u);
    if (csd_src_get_mode() == CSD_SRC_MODE_SRC) {
        const unsigned fam = csd_src_expected_out_hz(samFreq);
        if (fam != 0u) {
            samFreq = fam;                 /* what the codec and I2S see */
            mClk    = 128u * fam;          /* 49.152 MHz or 45.1584 MHz  */
            /* Publish what we FORCED, so DIAG:SRC:DIVider? can show it
             * next to the curSamFreq/mClk/divide the audiohub actually
             * programmed the ports with. The four-way config (codec 384k,
             * ADC1 384k, USB out 48k, USB in 48k) is only real if BOTH agree;
             * this is the only place that can reveal the split. */
            xua_csd_record_forced(samFreq, mClk);
            /* Publish the wire rate so the audiohub can re-clock the I2S
             * fabric to it (see xua_csd_set_fabric_force in xua_audiohub.xc).
             * Without this the ports keep the host rate and ADC1 never sees the
             * wire. */
            xua_csd_set_fabric_force(fam);
        }
    }
#else
    const unsigned host_hz = samFreq;      /* no option: host rate is the rate */
#endif

#ifdef CSD_IDLE_POWER
    /* The assistant on this tile needs the MCLK the last real configuration
     * used, to hand the codec boot script. It cannot read csd_dsp_get_rate()
     * itself: that accessor takes the address of this branch's statics and it
     * is a different par branch, so the branch checker refuses the image.
     * Publishing here is one store, and the writer stays this task. */
    csd_pw_note_rate(mClk);
#endif
    sw_pll_fixed_clock(mClk);   /* lib_sw_pll pinned v2.4.1 (see note in AudioHwInit) */
    /* Allow the Application PLL and MCLK output to settle before codec
     * register updates and unmute (csd_AudioHwConfig_Mute already waited
     * 15 ms for the ES9219Q soft-mute ramp to reach -inf dB). */
    delay_milliseconds(15);

#if PCM_DSP_EN
    /* DSP state re-seeds with the new rate family + stream DSD mode.
     * Called from the audiohub core -- same single writer as the frame hook. */
    csd_dsp_set_rate(host_hz);   /* stage A runs at the STREAM rate, not the wire rate */
    csd_dsp_set_dsd(dsdMode);
    csd_dsp_preset_boot();     /* no-op unless -DCSD_DSP_PRESET_DEFAULT=n */
#endif

    /* Display: report the rate to the tile[0] LED state machine (bring-over
     * fd9242e). Replaces the dead AudioHwRemote_LED_Update colour ladder, whose
     * GPIO_WR output was commented out — one display arbiter, one writer. */
    DAC_LED_RATE(host_hz, dsdMode);   /* the display means what the host is playing */
    // delay_milliseconds(10);
    {
        unsigned regVal = 0;
        debug_printf("===================Current State===============\n");   
        DAC_REGREAD(ES9219Q_GPIO_READBACK, regVal);
        debug_printf(ANSI_GREEN "CLK_GEAR: %d\tGPIO2: %d\tGPIO1: %d" ANSI_RESET "\n", (regVal>>2)&3, (regVal>>1)&1, (regVal>>0)&1);   
        /* Automute status read removed (TODO item 1, directive 2026-11-01):
         * nothing may DO anything with automute -- the chip runs on its
         * default register condition (TIME=0 => disabled per datasheet v1.3),
         * no writes, no reads feeding anything. This was the last code path
         * touching an automute register (0x48); it only fed a boot print,
         * and the same word stays reachable on demand over the production
         * REGister:READ? 0x48 whenever the bench wants it:
         *
         *   DAC_REGREAD(ES9219Q_READ_INPUT_SEL_N_AUTOMUTE_STAT, regVal);
         *   debug_printf(ANSI_GREEN "OC_R: %d\tOC_L: %d\tAUTOMUTE_R: %d\tAUTOMUTE_L: %d" ANSI_RESET "\n", (regVal>>7)&1, (regVal>>6)&1, (regVal>>5)&1, (regVal>>4)&1);
         */
        DAC_REGREAD(ES9219Q_READ_LOCK_STATUS, regVal);
        debug_printf(ANSI_GREEN "MQA_LOCK: %d\tPLL_LOCK: %d\tASRC: %d" ANSI_RESET "\n", (regVal>>2)&1, (regVal>>1)&1, (regVal)&1);   
        DAC_REGREAD(ES9219Q_CHIP_STATUS, regVal);
        debug_printf(ANSI_GREEN "CHIPI_ID: %d\tDPLL_LOCK: %d" ANSI_RESET "\n", (regVal >>2), (regVal & 0x01));  
     }

    /* ---- 128*fs MCLK mode (root cause of the 384 kHz silence) ------------
     * Datasheet v1.3, Register 10 (0x0A) bit [4] 128FS_MODE: "Enables operation of
     * the DAC while in synchronous mode with a 128*fs MCLK", DEFAULT DISABLED.
     * This firmware never wrote 0x0A, so the bit was 0.
     *
     * At 384 kHz this board runs MCLK = 49.152 MHz = exactly 128 * 384000. On that
     * boundary the ES9219 cannot lock its DPLL to the incoming rate unless it is
     * told to: measured 0x40 bit0 = 0 (DPLL unlocked), 0x4D = 0x02 (analog PLL
     * locked, ASRC unlocked), and no tone in the room. Writing 0x0A = 0x12
     * (128FS_MODE | LOCK_SPEED=2) gives 0x40 bit0 = 1 and a real 1 kHz tone.
     * DPLL_BW_SERIAL (0x0C) and LOCK_SPEED changes made no difference once the
     * mode bit was set, so the bit is the whole fix.
     *
     * The condition is arithmetic, not a rate list: set the mode exactly when the
     * clock really is 128*fs, and clear it otherwise so other rates keep the
     * default DPLL behaviour. LOCK_SPEED stays at its default (4'd2). */
    DAC_REGWRITE(ES9219Q_MASTER_MODE_N_SYNC_CONFIG,
                 (unsigned char)(0x02u |
                     (((mClk == (128u * samFreq)) ? 0x10u : 0x00u))));
    /* DPLL_BW_SERIAL=15 (0xF, default 5) at 256*fs (176.4/192 kHz) keeps the
     * ASRC DPLL cleanly locked (-67 dB sidebands -> -102 dB). Keep default
     * 0x5A for 128*fs synchronous mode (352.8/384 kHz) and lower rates. */
    DAC_REGWRITE(ES9219Q_DPLL_BANDWIDTH,
                 (unsigned char)((mClk == (256u * samFreq)) ? 0xFAu : 0x5Au));

    /* Report the frame clock we have actually configured, plus whether this
     * configuration FORCED it (the family-rate force above, not the host).
     * The upsampling option's interlock judges both -- what the codec really
     * receives and whether that clock is ours (a 384 kHz host stream is
     * not). */
    DAC_HWCFG_RATE(samFreq, samFreq != host_hz ? 1u : 0u);

#ifdef CSD_SRC_EN
    /* Re-apply the persisted option at every rate change, because a rate change
     * is exactly when the option becomes legal or illegal again. The codec
     * replies with what it ACCEPTED; the audio path mirrors that reply, never
     * the request, so the block engine can never be interpolating while the
     * chip still has its own FIR engaged. persist=0: a rate change must not
     * append a journal record.
     *
     * The engine learns the two rates that decide everything: the host rate
     * (family decision, ratio, bank selection) and the wire rate this
     * configuration actually installed (arming validation -- a wire rate
     * outside the host's family disarms rather than running at a non-integer
     * ratio). CSD_SRC_OUT_HZ remains available as a build-time PIN for bench
     * work (force one family, refuse the other); it does not decide the
     * normal case. */
    csd_src_note_stream_rate(host_hz);
    const unsigned src_fam = csd_src_expected_out_hz(host_hz);
#  ifdef CSD_SRC_OUT_HZ
    const unsigned src_wire = (src_fam == (unsigned)CSD_SRC_OUT_HZ) ? src_fam : 0u;
#  else
    const unsigned src_wire = src_fam;
#  endif
    csd_src_note_wire_rate(src_wire);
    /* 2026-11-09, ratio 2 bring-up: a non-family configuration must not tear
     * down a live family stream. Same reason as the rate refusal in
     * csd_src_note_stream_rate: the 384 kHz microphone re-config arrives here
     * with no direction flag, and used to run csd_src_set_enabled(0) +
     * xua_csd_set_usb_ratio(1) under a playing 192 kHz stream (measured: ratio
     * pinned to 1, mic at tone x 2, one wire slot per host frame). While the
     * engine is armed, only a family input rate may change the codec grant or
     * the pacer. */
    if (src_fam != 0u || !csd_src_armed()) {
        /* The codec OSF bypass belongs to the RESAMPLER client, and its
         * tile[0] copy must follow the client in BOTH directions: mirror
         * intent with a grant when the force is active, and explicitly
         * REVOKE on the channel when it is not, so a codec-side grant can
         * never outlive the client (a grant landing between an operator's
         * STATe 0 write and this pass used to leave reg 7 bypassed with
         * enabled reading 0 -- starved modulators, silence). The revoke
         * sends persist=0 and touches neither the journal nor the
         * operator-disable latch. */
        /* GRANT/R EVOKE IS NOW UNCONDITIONAL (2026-11-29). Measured with the
         * register-write log (DEBUG:DAC:LOG?): reg 7 was written 0xC8 -- OSF
         * bypass SET -- on a NATIVE 384 kHz stream, and the previous else-branch
         * had skipped the revoke because s_enabled was already 0 while the
         * CODEC still held the bypass bit. The two disagreed, nothing ever
         * cleared the bit, and every later stream played the documented
         * "384 kHz silence". The codec bit is the truth of record: ask tile[0]
         * on every configuration, in both directions. */
        /* OSF BYPASS: NOT USED (measured 2026-11-29/30). With reg 7 bit 3 set
         * the analog output is silent at every ratio -- including cases where
         * the wire tap shows a full-scale tone and the engine runs at the right
         * block rate -- and native 384 kHz plays only with the bit CLEAR. The
         * chip therefore keeps its own oversampling filter, which the codec
         * header calls the acoustically proven configuration.
         *
         * Also retired here: the unconditional revoke. csd_src_set_enabled(0)
         * clears s_out_hz and sets s_bypass, which DISARMS the engine -- calling
         * it on every configuration (the previous form of this block) is why a
         * 48 kHz stream ran as passthrough with the resampler never engaging.
         * Nothing grants and nothing revokes: the codec register is never
         * touched from this path, and `enabled` stays 0 forever. */
        (void)src_wire;
    }
    /* The wire is the pacer (owner directive 2026-11-08): tell the audiohub
     * loop to consume one host pair every `ratio` LRCLK frames, so the engine
     * emits 8x/4x/2x band-limited words at MCLK/128. Mirrors the codec's
     * accepted reply, never the request: 1 unless the force actually landed. */
    {
        /* 2026-11-09: same guard -- a non-family re-config leaves the pacer
         * alone while a family stream is armed. */
        if (src_fam != 0u || !csd_src_armed())
#ifdef CSD_SRC_ASYNC
            /* PACER FOLLOWS THE MODE, NOT THE CODEC GRANT (2026-11-30).
             * The grant is ratio-8-only and is refused at ratio 4/2, so keying
             * the pacer to csd_src_is_enabled() pinned the ratio to 1 whenever
             * the grant was absent -- measured: 48k stream, pacer 1, wire 384k,
             * 60% zero slots and the tone 8x fast on the digital tap. The pacer
             * must consume one host pair per `ratio` frames exactly when the
             * engine owns the wire, which is the MODE. */
            xua_csd_set_usb_ratio(csd_src_get_mode() == CSD_SRC_MODE_SRC
                                  && src_wire != 0u
                                  ? src_wire / host_hz : 1u);
#else
            (void)src_fam;
#endif
    }
#endif

    /* ---- MCLK-change lock guard (owner directive 2026-11-06) -------------
     * Whenever the MCLK frequency changes, the codec must be checked for lock.
     * Measured on this board: at 384 kHz the codec is NOT locked -- 0x40 bit0=0,
     * 0x41=0x00, 0x4D=0x00 -- mute is 0, volumes are unchanged, and no tone
     * reaches the room, while 352.8 kHz locks (0x89/0x01/0x01) and plays. A codec
     * left unlocked chases a PLL it cannot lock: put it in bypass (0xC5 = 0x80,
     * the same setting the boot fallback uses) and raise the bypass indication,
     * which the tile[0] display renders as red for 3 s.
     *
     * TRIGGER: this function is the firmware's rate-change trigger -- it is the one
     * place a host sample-rate selection reaches the codec (the hwcfg counter at the
     * top of the function exists to prove exactly that). No extra comparison is
     * needed, and adding one was a mistake: an mClk-keyed guard never ran for 384 kHz
     * because 48 kHz and 384 kHz share the 49.152 MHz family clock, and a
     * rate-keyed static comparison then masked it again in testing. The check runs
     * here, on every configuration the host requests, which is what "whenever the
     * sample rate changes" means in this firmware.
     *
     * The retry window exists because lock arrives a few ms after the rate switch;
     * it is bounded so a genuinely unlocked codec is reported, not hidden. A codec
     * that stops answering reads 0, which is "not locked" and takes the same path --
     * an unreadable codec must not be left chasing a PLL either.
     */
    {
        unsigned locked = 0;
        unsigned tries;
        for (tries = 0; tries < 10u; tries++) {
            DAC_REGREAD(ES9219Q_CHIP_STATUS, locked);
            if (locked & 0x01u) break;          /* lock bit */
            delay_milliseconds(2);
        }
        if (!(locked & 0x01u)) {
            DAC_PLL_REGWRITE(197, 0x80);        /* 0xC5 PLL_BYPASS = 1 */
            DAC_LED_STATUS(LED_ST_BYPASS);      /* red 3 s, then normal display */
            debug_printf(ANSI_RED "rate %d (MCLK %d): codec NOT locked after %d "
                         "tries -> PLL BYPASS" ANSI_RESET "\n",
                         samFreq, mClk, tries);
        }
    }

    csd_audiohw_unlock();
}


static inline void DAC_CFG_VOL_MIN(void)
{
    unsigned ack;
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_CFG_VOL_MIN;
        uc_audiohw1 :> ack;
    }
}

static inline void DAC_CFG_VOL_RESTORE(void)
{
    unsigned ack;
    unsafe
    {
        uc_audiohw1 <: (unsigned) AUDIOHW_CMD_CFG_VOL_RESTORE;
        uc_audiohw1 :> ack;
    }
}

void csd_AudioHwConfig_Mute(void){
    csd_audiohw_lock();
    /* Volume-ramp pop suppression (owner: volume down, change MCLK, volume up).
     * The ES9219Q system-mute bit is a SOFT digital ramp, so set VOLUME_RATE
     * (reg 6) to its fastest setting 7 (128*fs/512 dB/s) before asserting
     * MUTE and wait 20 ms for the ramp to reach -inf (boot rate 2 needs
     * ~340 ms at 48 kHz -- the old 15 ms wait ended mid-ramp). Then drive the
     * shared ANALOG volume reg 3 to minimum (-24 dB) via the tile[0] owner so
     * the MCLK/BCLK switch cannot thump the output stage. */
    DAC_REGWRITE(ES9219Q_DOP_N_VOL_RAMP_RATE,
                 (ES9219Q_DOP_N_VOL_RAMP_RATE_VALUE | ES9219Q_DOP_ENABLE | 7u));
    DAC_REGWRITE(ES9219Q_FILTER_SHAPE_N_SYSTEM_MUTE,
                 (ES9219Q_FILTER_SHAPE | ES9219Q_BYPASS_OSF | ES9219Q_MUTE));
    delay_milliseconds(20);
    DAC_CFG_VOL_MIN();
    delay_milliseconds(2);
    csd_audiohw_unlock();
}


void csd_AudioHwConfig_UnMute(void){
    /* Runs after AudioHwConfig on every stream start. Must not override a
     * host mute: re-asserts reg 7 for whatever the host asked for.
     * Restore the analog volume FIRST (recomputed from live state), then
     * clear MUTE at the fast ramp rate; after the 20 ms ramp-up put the boot
     * VOLUME_RATE back for ordinary volume UI. */
    csd_audiohw_lock();
    DAC_CFG_VOL_RESTORE();
    DAC_MUTE_RESYNC();
    delay_milliseconds(20);
    DAC_REGWRITE(ES9219Q_DOP_N_VOL_RAMP_RATE,
                 (ES9219Q_DOP_N_VOL_RAMP_RATE_VALUE | ES9219Q_DOP_ENABLE |
                  ES9219Q_VOLUME_RATE));
    /* AMP stays off here: the lib_xua stream-state callback
     * (UserAudioStreamState) enables it only while a host stream is active,
     * so boot/DFU-exit never expose a raw codec to the headphones. */
    csd_audiohw_unlock();
}