/* CSD bidirectional diagnostic interface -- device-side entry points.
 *
 * Transport: class-compliant USB MIDI (lib_xua), SCPI text carried inside
 * vendor SysEx. Driverless on Windows/macOS/Linux/iOS; the host talks to it
 * with any MIDI stack, no vendor driver and no WinUSB descriptor.
 *
 * Wire format (must match workspace/csd-diag, which is byte-verified against
 * the vendor parser):
 *   F0  7E  <ASCII command, no CR/LF>  F7
 * A single 0x7E manufacturer id (MMA Educational & Research). Deliberately NOT
 * the tempting three-byte 0x20B1: 0xB1 has bit7 set, and the MIDI rule -- which
 * lib_xua's midi_in_parse() enforces -- is that any byte >= 0x80 inside SysEx
 * is a status byte, so such a message is abandoned mid-frame and the command
 * vanishes with no error anywhere. Every payload byte is 7-bit.
 *
 * Runs on its own logical core (MIDI_TILE). Because it is not the audio path,
 * the register commands may block on the tile-0 I2C owner -- a liberty that
 * would cost the audio stream if taken on the audiohub thread. */
#ifndef __csd_diag_h__
#define __csd_diag_h__

/* The declarations below are shared by C (csd_diag_scpi.c) and XC
 * (csd_diag_midi.xc, csd_diag_regs.xc), so they must NOT be guarded by
 * __XC__ -- guarding them left the C translation unit with no prototypes and
 * the calls resolved as implicit declarations. */

/* The identity snapshot type crosses the tile boundary, so both sides need
 * the same definition. csd_identity.h is written to be includable from C and
 * XC alike (no XC-only keywords outside __XC__ guards). */
#include "csd_identity.h"

#ifdef __XC__
/* MIDI-task replacement (csd_diag_midi.xc), signature-compatible with
 * lib_xua's usb_midi() so main.xc can call either by name. Ports/clock are
 * null-resourced on this board: it has no physical MIDI hardware, the only
 * MIDI entity is the USB endpoint. */
void csd_ctrl_task(
    buffered in port:1 ?p_midi_in,
    port ?p_midi_out,
    clock ?clk_midi,
    chanend ?c_midi,
    unsigned cable_number);
#endif /* __XC__ : needs port/clock/chanend types */

/* --- transport <-> parser glue (both on the diagnostic core) ------------ */

/* --- transport <-> parser boundary: SCALARS ONLY -----------------------
 *
 * Both buffers (the command line and the pending reply) live in C, next to
 * the parser that produces and consumes them. The XC transport exchanges one
 * byte at a time and never passes or receives a pointer.
 *
 * That is not shyness about unsafe: XC cannot cast a safe array to an unsafe
 * pointer ("cast to a pointer of a different kind") and cannot qualify an
 * array type unsafe ("unsafe specified on type that is not a pointer or
 * resource"), so a shared buffer means unsafe declarations on both sides plus
 * casts that the compiler rejects outright. Owning each buffer on one side
 * removes the whole class -- and there is nothing to get wrong, because an
 * int argument has no memory space. This is a bench interface carrying tens
 * of bytes per command, so per-byte calls cost nothing measurable.
 *
 * Reply bytes are never silently lost: drops are counted and reported. */

/* Command path (transport -> parser). Feed bytes of one SysEx payload; call
 * csd_scpi_end() at F7 to run the parser. Bytes are ignored unless between
 * start and end, so padding and stray traffic cannot leak into a command. */
void csd_scpi_begin(void);
void csd_scpi_put(unsigned b);
void csd_scpi_end(void);

/* Reply path (parser -> transport), byte-at-a-time pull.
 * csd_scpi_reply_ready() is non-destructive; take() returns 256 when empty so
 * a race can never be mistaken for a 0x00 byte. */
unsigned csd_scpi_reply_ready(void);
unsigned csd_scpi_reply_take(void);

/* Counters, so a partial answer is detectable from the host side. */
void csd_diag_note_reg_write(void);
unsigned csd_diag_reply_drops(void);     /* bytes dropped by the ring */
unsigned csd_diag_reply_truncs(void);    /* replies shortened at REPLY_MAX */
unsigned csd_diag_reg_writes(void);      /* host codec writes through us */

/* --- codec register access (csd_diag_regs.xc) --------------------------- */
/* Forwarded to the tile-0 audio-hw task, the single owner of the codec I2C
 * bus. Both MAY BLOCK on that core. Return 0 on failure; the caller turns a 0
 * into an SCPI hardware error rather than reporting a stale value. */
int csd_diag_reg_read(unsigned reg, unsigned *val);
/* Flip the ES9219Q 8x FIR preset (linear phase <-> hybrid) on the codec
 * server owner; fire-and-forget, state is readable via reg 7 [7:5]. */
void csd_diag_filter_toggle(void);

/* FIR preset of record: the tile[0] owner's s_filter_bits >> 5
 * (6 = hybrid, 0 = linear). The codec's I2C read path is dead (all regs
 * read 0, CHIP_ID included), so csd_diag_reg_read() CANNOT be the source. */
unsigned csd_diag_filter_state(void);

/* Kernel-update soft-ramp halves (see AUDIOHW_CMD_KRNL_SEQ_* and
 * csd_diag_scpi.c krnl_update_seq). post=0: ramp down and wait it out;
 * post=1: unmute (chip ramps back to the volume registers' level) and
 * restore the boot ramp rate. Both reply the owner-side event counter. */
unsigned csd_diag_krnl_seq(unsigned post);

/* L/R trim persistence proxy (csd_diag_regs.xc): forwards to the tile[0]
 * codec server, which is the only task allowed to drive PORT_SQI_*. See
 * csd_trim_store.h for why they cannot be called directly from this core. */
/* Value travels as a scalar; the CALLER (tile[1]) applies it to the mailbox.
 * See csd_diag_regs.xc for why the store must not publish it itself. */
int csd_diag_trim_load(unsigned *packed_out);
int csd_diag_trim_save(unsigned packed);
/* Owner case 14 (2026-11-05): idle-power timeout, journalled in the same record
 * as the trim pair, so the save takes both. sec follows csd_power.h semantics
 * (-1 never, 0 now, >0 seconds); get() returns the persisted value, or 300. */
int csd_diag_pw_timeout_save(int sec, unsigned packed);
int csd_diag_pw_timeout_get(void);
/* Upsampling option. set() asks tile[0] to bypass the DAC's internal FIR and
 * returns what actually happened: applied 1 only when the codec is genuinely
 * being fed a 384 kHz or 352.8 kHz frame clock. get() reports current state
 * without changing it. */
int  csd_diag_src_set(unsigned want, unsigned persist, unsigned *applied,
                      unsigned *samfreq, unsigned *refusals);
void csd_diag_src_get(unsigned *applied, unsigned *samfreq, unsigned *refusals);
/* Re-run tile[0]'s single volume applier so a trim change reaches regs 15/16.
 * Requests recomputation; it never writes a volume register itself. */
void csd_diag_vol_reapply(void);
unsigned csd_diag_trim_status(unsigned idx);   /* idx 0..10, see csd_trim_store.h */
int csd_diag_trim_save(unsigned packed);       /* journal this pair now */
int csd_diag_trim_reset_store(void);           /* write defaults at current version */

/* SCPI v2 tile[1]->tile[0] DAC status, volume, mute, THD & crosstalk proxy */
void csd_diag_dac_status_get(unsigned *out17);
void csd_diag_vol_btn_set(unsigned mode, int val);
void csd_diag_mute_set(unsigned muted);
void csd_diag_vol_set(int a_db, int dl_db);
void csd_diag_thd_set(unsigned what, int v0, int v1);
void csd_diag_xtalk_set(unsigned what, int v0, int v1);

/* Unit identity, forwarded to the tile[0] owner for the same reason register
 * reads are: the identity statics are per-tile memory (.dp.bss is DP/CP
 * relative), so this core cannot read them directly. Returns 0 on failure; on
 * success *snap is fully populated, including a NUL-terminated snap->str.
 * MAY BLOCK on tile[0].
 *
 * The parameter is an unsafe pointer so the C handlers can pass a local
 * struct's address; `unsafe` is an XC keyword only, hence the guard -- the
 * same reason csd_identity.h guards its pointer return. */
/* `unsafe` qualifies the POINTER and goes AFTER the '*', the way lib_xua
 * declares setSerialStr(char * unsafe serial_str). Putting it before the type
 * means something else entirely and is rejected outright: "unsafe specified
 * on type that is not a pointer or resource". */
#ifdef __XC__
int csd_diag_identity_snapshot(csd_id_snapshot_t * unsafe snap);
#else
int csd_diag_identity_snapshot(csd_id_snapshot_t *snap);
#endif
int csd_diag_reg_write(unsigned reg, unsigned val);
/* Codec register-write log (tile[0] ring). clear() resets it; get() returns the
 * entry count and fills reg/val for one index (reg carries 0x10000 for a
 * PLL/SYNC-device write). Used to diff the write stream between two
 * configurations -- the chip's I2C readback is dead, so writes are the only
 * evidence of what the codec was told. */
void     csd_diag_reglog_clear(void);
unsigned csd_diag_reglog_get(unsigned idx, unsigned *reg, unsigned *val);

/* Equalizer APO on-device FIR generator proxy (tile[1] -> tile[0]). */
void csd_diag_eq_gen_clear(void);
void csd_diag_eq_gen_preamp(int gain_mdb);
void csd_diag_eq_gen_band(unsigned idx, unsigned en, unsigned type,
                          unsigned fc_mhz, int gain_mdb, unsigned q_milli);
void csd_diag_eq_gen_opts(unsigned phase_lin, unsigned req_taps);
void csd_diag_eq_gen_apply(int fs_hz);

/* Persistent DSP state (EQ/SRC) save/load/reset proxy (tile[1] -> tile[0]). */
void     csd_diag_dsp_state_save(unsigned eq_en, unsigned src_en);
unsigned csd_diag_dsp_state_load(void);
void     csd_diag_dsp_state_reset(void);
void     csd_v2_boot_load_dsp_state(void);

#endif /* __csd_diag_h__ */
