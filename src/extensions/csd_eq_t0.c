/* Tile[0] dual-core L/R EQ engine + lock-free SPSC ring.
 * Runs L on one logical core and R on a second logical core on tile[0]
 * with barrier-synchronized epoch adoption so L and R cursors never skew.
 */
#include <string.h>
#include <stdint.h>
#include "xmath/filter.h"
#include "csd_dsp.h"
#include "csd_eq_t0.h"
#include "csd_trim_store.h"

#define CSD_T0_RING_LOG2 6
#define CSD_T0_RING_LEN  (1u << CSD_T0_RING_LOG2)
#define CSD_T0_RING_MASK (CSD_T0_RING_LEN - 1u)

static int t0_rin[CSD_T0_RING_LEN][2];
static int t0_rout[CSD_T0_RING_LEN][2];
static volatile unsigned t0_wr_pub;
static volatile unsigned t0_rd[2];
static volatile unsigned t0_done[2];
static unsigned t0_wr_loc;
static unsigned t0_ord_loc;
static unsigned t0_gen_loc;
static volatile unsigned t0_gen;
static volatile unsigned t0_engaged;

/* Control plane state (written by AudioHwRemoteTile0 / decouple, read by workers). */
static volatile int32_t  t0_k_word[CSD_KERNEL_MAX_TAPS] __attribute__((aligned(8)));
static volatile unsigned t0_k_taps = 1u;
static volatile unsigned t0_k_en   = 0u; /* 0 = unity bypass, 1 = user kernel */
static volatile unsigned t0_eq_en  = 1u;
static volatile int      t0_eq_vol_off_db8 = 0;
static volatile unsigned t0_k_seq  = 0u;
static volatile unsigned t0_dsd    = 0u;

/* Per-worker VPU FIR state + barrier handshake. */
static int32_t t0_k_live[2][CSD_KERNEL_MAX_TAPS] __attribute__((aligned(8)));
static int32_t t0_fir_hist[2][CSD_KERNEL_MAX_TAPS] __attribute__((aligned(8)));
static filter_fir_s32_t t0_fir_vpu[2];
static unsigned t0_applied_seq[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
static volatile unsigned t0_cfg_done[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
static int t0_ready[2] = { 0, 0 };

/* Producer-owned DoP detector state. */
static unsigned t0_dop;
static int t0_dop_cnt;
static int t0_dop_leave;

unsigned csd_eq_t0_stage_r;

#define T0_DOP_MARK(s) ( ((s) & 0xffu) == (((s) >> 16) & 0xffu) && \
                         (((s) & 0xffu) == 0x05u || ((s) & 0xffu) == 0xFAu) )

static void t0_dop_check(unsigned l, unsigned r)
{
    int match = T0_DOP_MARK(l) && T0_DOP_MARK(r);
    if (match) {
        t0_dop_leave = 0;
        if (t0_dop_cnt < 4 && ++t0_dop_cnt >= 4) t0_dop = 1u;
    } else {
        t0_dop_cnt = 0;
        if (t0_dop && ++t0_dop_leave >= 8) {
            t0_dop = 0u;
            t0_dop_leave = 0;
        }
    }
}

unsigned csd_eq_t0_handoff(unsigned l, unsigned r)
{
    if (t0_dsd || !t0_engaged) {
        csd_eq_t0_stage_r = r;
        return l;
    }

    unsigned g = t0_gen;
    if (g != t0_gen_loc) {
        t0_gen_loc = g;
        t0_ord_loc = t0_wr_loc;
    }

    unsigned d0 = t0_done[0];
    unsigned d1 = t0_done[1];
    if ((t0_wr_loc - d0) >= CSD_T0_RING_LEN ||
        (t0_wr_loc - d1) >= CSD_T0_RING_LEN) {
        csd_eq_t0_stage_r = r;
        return l;
    }

    unsigned wslot = t0_wr_loc & CSD_T0_RING_MASK;
    t0_rin[wslot][0] = (int)l;
    t0_rin[wslot][1] = (int)r;
    t0_wr_loc++;
    t0_wr_pub = t0_wr_loc;

    /* Keep 4 frames of pipeline slack so USB microframe bursts on tile[0]
     * (3 HP cores) cannot underrun the normal-priority EQ workers at 384 kHz. */
    if ((t0_wr_loc - t0_ord_loc) > 4u &&
        t0_ord_loc != d0 && t0_ord_loc != d1) {
        unsigned rslot = t0_ord_loc & CSD_T0_RING_MASK;
        unsigned ol = (unsigned)t0_rout[rslot][0];
        csd_eq_t0_stage_r = (unsigned)t0_rout[rslot][1];
        t0_ord_loc++;
        return ol;
    }

    /* Pipeline fill (first frame after engage): pass through. */
    csd_eq_t0_stage_r = r;
    return l;
}

static volatile unsigned t0_cur_hz     = 0u;
static volatile unsigned t0_pending_hz = 0u;
static volatile unsigned t0_rate_dirty = 0u;

void csd_eq_t0_set_rate(unsigned hz)
{
    if (hz == 0u || hz == t0_cur_hz) return;
    /* Do NOT wipe the kernel here: notify AudioHwRemoteTile0 to reload the
     * persisted kernel for the new sample rate from QSPI flash. */
    t0_cur_hz = hz;
    t0_pending_hz = hz;
    t0_rate_dirty = 1u;
}

unsigned csd_eq_t0_poll_rate_change(void)
{
    if (!t0_rate_dirty) return 0u;
    t0_rate_dirty = 0u;
    return t0_pending_hz;
}

void csd_eq_t0_reload_from_flash(unsigned hz)
{
    unsigned taps = 0u;
    if (csd_eq_flash_load(hz, &taps, (int *)t0_k_word, CSD_KERNEL_MAX_TAPS)) {
        t0_eq_vol_off_db8 = csd_eq_flash_get_vol_off_db8();
        csd_eq_t0_coef_commit(taps);
    }
}

void csd_eq_t0_persist_cur(void)
{
    unsigned hz = t0_cur_hz;
    if (hz == 0u) hz = 48000u;
    unsigned taps = t0_k_taps;
    if (t0_k_en && taps > 0u && taps <= CSD_KERNEL_MAX_TAPS) {
        csd_eq_flash_set_vol_off_db8(t0_eq_vol_off_db8);
        csd_eq_flash_save(hz, taps, (const int *)t0_k_word);
    }
}

void csd_eq_t0_erase_cur(void)
{
    csd_eq_flash_erase(0u);
}

void csd_eq_t0_save_rate(unsigned hz, unsigned taps)
{
    if (taps == 0u || taps > CSD_KERNEL_MAX_TAPS) return;
    csd_eq_flash_set_vol_off_db8(t0_eq_vol_off_db8);
    csd_eq_flash_save(hz, taps, (const int *)t0_k_word);
    unsigned cur = t0_cur_hz ? t0_cur_hz : 48000u;
    if (hz == cur) {
        csd_eq_t0_coef_commit(taps);
    }
}

void csd_eq_t0_set_dsd(unsigned dsd)
{
    t0_dsd = dsd ? 1u : 0u;
}

void csd_eq_t0_coef_write(unsigned idx, int val)
{
    if (idx < CSD_KERNEL_MAX_TAPS) {
        t0_k_word[idx] = (int32_t)val;
    }
}

void csd_eq_t0_coef_commit(unsigned taps)
{
    if (taps == 0u || taps > CSD_KERNEL_MAX_TAPS) return;
    t0_k_taps = taps;
    t0_k_en = 1u;
    t0_k_seq++;
}

void csd_eq_t0_coef_restore(void)
{
    t0_k_en = 0u;
    t0_k_taps = 1u;
    t0_k_word[0] = 0x40000000;
    t0_eq_vol_off_db8 = 0;
    t0_k_seq++;
}

void csd_eq_t0_set_en(unsigned en)
{
    t0_eq_en = en ? 1u : 0u;
    if (!t0_eq_en) {
        t0_k_en = 0u;
        t0_k_taps = 1u;
        t0_k_word[0] = 0x40000000;
        t0_k_seq++;
    } else if (!t0_k_en) {
        unsigned hz = t0_cur_hz ? t0_cur_hz : 48000u;
        csd_eq_t0_reload_from_flash(hz);
    } else {
        t0_k_seq++;
    }
}

unsigned csd_eq_t0_get_en(void) { return t0_eq_en; }
void csd_eq_t0_set_vol_off_db8(int db8) { t0_eq_vol_off_db8 = db8; }
int  csd_eq_t0_get_vol_off_db8(void) { return (t0_eq_en && t0_k_en) ? t0_eq_vol_off_db8 : 0; }
unsigned csd_eq_t0_is_engaged(void) { return t0_engaged; }

void csd_eq_t0_poll_config(unsigned ch)
{
    unsigned seq = t0_k_seq;
    if (seq == t0_applied_seq[ch]) return;
    t0_applied_seq[ch] = seq;

    /* Pause producer immediately so t0_wr_pub freezes during adoption. */
    t0_engaged = 0u;
    t0_ready[ch] = 0;

    unsigned en = t0_k_en && t0_eq_en;
    unsigned taps = t0_k_taps;
    if (en && taps > 0u && taps <= CSD_KERNEL_MAX_TAPS) {
        for (unsigned i = 0u; i < taps; i++) {
            t0_k_live[ch][i] = t0_k_word[i];
        }
        memset(t0_fir_hist[ch], 0, sizeof t0_fir_hist[ch]);
        filter_fir_s32_init(&t0_fir_vpu[ch], t0_fir_hist[ch], taps, t0_k_live[ch], 0);
        t0_ready[ch] = 1;
    }

    /* Barrier: ch 1 signals done and waits for ch 0 to commit cursors. */
    t0_cfg_done[ch] = seq;
    if (ch == 0u) {
        while (t0_cfg_done[1] != seq && t0_k_seq == seq) { }
        if (t0_k_seq != seq) return;
        unsigned w = t0_wr_pub;
        t0_rd[0] = w;
        t0_rd[1] = w;
        t0_done[0] = w;
        t0_done[1] = w;
        t0_gen = seq;
        t0_engaged = (t0_ready[0] && t0_ready[1]) ? 1u : 0u;
    } else {
        while (t0_gen != seq && t0_k_seq == seq) { }
    }
}

unsigned csd_eq_t0_step(unsigned ch)
{
    if (!t0_engaged) return 0u;
    unsigned rd = t0_rd[ch];
    if (rd == t0_wr_pub) return 0u;
    unsigned slot = rd & CSD_T0_RING_MASK;
    int32_t x = (int32_t)t0_rin[slot][ch];
    if (t0_ready[ch]) {
        x = filter_fir_s32(&t0_fir_vpu[ch], x);
    }
    t0_rout[slot][ch] = (int)x;
    rd++;
    t0_rd[ch] = rd;
    t0_done[ch] = rd;
    return 1u;
}
