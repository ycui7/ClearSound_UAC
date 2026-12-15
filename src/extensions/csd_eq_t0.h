/* Tile[0] dual-core L/R EQ engine + lock-free SPSC ring.
 *
 * Producer/consumer: XUA_Buffer_Decouple (handle_audio_request on tile[0])
 * calls csd_eq_t0_handoff(l, r) per stereo frame before outuint(c_mix_out).
 * Workers: csd_eq_t0_task_l() and csd_eq_t0_task_r() run in parallel on
 * two dedicated logical cores on tile[0] (VPU filter_fir_s32).
 */
#ifndef CSD_EQ_T0_H
#define CSD_EQ_T0_H

#ifdef __cplusplus
extern "C" {
#endif

extern unsigned csd_eq_t0_stage_r;
extern unsigned csd_eq_t0_watch;
unsigned csd_eq_t0_handoff(unsigned l, unsigned r);
void csd_eq_t0_set_rate(unsigned hz);
unsigned csd_eq_t0_poll_rate_change(void);
void csd_eq_t0_reload_from_flash(unsigned hz);
void csd_eq_t0_persist_cur(void);
void csd_eq_t0_erase_cur(void);
void csd_eq_t0_save_rate(unsigned hz, unsigned taps);
void csd_eq_t0_set_dsd(unsigned dsd);

void csd_eq_t0_coef_write(unsigned idx, int val);
void csd_eq_t0_coef_commit(unsigned taps);
void csd_eq_t0_coef_restore(void);
void csd_eq_t0_set_en(unsigned en);
unsigned csd_eq_t0_get_en(void);
void csd_eq_t0_set_vol_off_db8(int db8);
int  csd_eq_t0_get_vol_off_db8(void);

void csd_eq_t0_poll_config(unsigned ch);
unsigned csd_eq_t0_run(unsigned ch, unsigned watch);
unsigned csd_eq_t0_step(unsigned ch);
unsigned csd_eq_t0_step_dop(unsigned ch);
unsigned csd_eq_t0_is_engaged(void);

#ifdef __cplusplus
}
#endif
#endif /* CSD_EQ_T0_H */
