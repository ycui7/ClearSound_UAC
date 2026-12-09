#ifndef _CSD_EQ_GEN_H_
#define _CSD_EQ_GEN_H_

#ifdef __cplusplus
extern "C" {
#endif

/* Equalizer APO filter types (matches Equalizer APO BiQuad.cpp). */
#define CSD_EQ_FTYPE_NONE  0u
#define CSD_EQ_FTYPE_PK    1u   /* Peaking (parametric bell) */
#define CSD_EQ_FTYPE_LP    2u   /* Low-pass (LP / LPQ)       */
#define CSD_EQ_FTYPE_HP    3u   /* High-pass (HP / HPQ)      */
#define CSD_EQ_FTYPE_BP    4u   /* Band-pass (0 dB peak)     */
#define CSD_EQ_FTYPE_NO    5u   /* Notch (band-stop)         */
#define CSD_EQ_FTYPE_LS    6u   /* Low-shelf (LS / LSC)      */
#define CSD_EQ_FTYPE_HS    7u   /* High-shelf (HS / HSC)     */
#define CSD_EQ_FTYPE_AP    8u   /* All-pass                  */

#define CSD_EQ_GEN_MAX_BANDS 16u

/* Tile[0] recipe builder + biquad-to-FIR synthesizer (called from AudioHwRemoteTile0). */
void csd_eq_gen_clear(void);
void csd_eq_gen_set_preamp_milli(int gain_mdb);
void csd_eq_gen_set_band(unsigned idx, unsigned en, unsigned type,
                         unsigned fc_mhz, int gain_mdb, unsigned q_milli);
void csd_eq_gen_set_opts(unsigned phase_lin, unsigned req_taps);

/* Synthesize and persist FIR kernel(s) to QSPI flash:
 *   fs_hz > 0  : update ONLY that sample rate's flash slot (+ commit live if active).
 *   fs_hz == -1: update ALL 8 supported sample rates (+ commit live for active fs).
 * Returns 1 on success, 0 if fs_hz is invalid. */
int  csd_eq_gen_apply(int fs_hz);
void csd_eq_gen_init_default(void);

#ifdef __cplusplus
}
#endif
#endif /* _CSD_EQ_GEN_H_ */
