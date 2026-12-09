/* L/R trim persistence (TODO item 3, directive 2026-11-01).
 *
 * Plain C: the journal, the validity rules and every quadflashlib call.
 *
 * WHO MAY CALL THESE, AND WHY THAT MATTERS
 * Every fl_* call drives PORT_SQI_* through quadflashlib's SYNCHRONOUS port
 * I/O, and the .xn declares those ports on tile[0]. Issued from a task on
 * another tile they wedge. These entry points are therefore called ONLY
 * from the tile[0] codec server, through AUDIOHW_CMD_TRIM_LOAD / _SAVE /
 * _STAT on the channel it already services -- the same proxy
 * csd_diag_regs.xc uses to reach the I2C bus, whose sole owner is that same
 * task. The tile[1] diagnostic core sends a command and blocks on the
 * reply, which csd_diag_regs.xc documents as legitimate there precisely
 * because that core is not the audio path.
 *
 * Why not a dedicated store task, which was the first design (measured,
 * not theorised): tile[0] is already at 8/8 cores and 10/10 timers with the
 * audio stack -- xmap fails with "Cores available: 8, used: 9 . FAILED /
 * Timers available: 10, used: 11 . FAILED", and [[combinable]] rescues
 * neither (the timer is still reserved). The proxy adds no core and no
 * timer, and its channel's only user is the very task that sets trim, so
 * requests cannot interleave with anything.
 *
 * WHY THE SERVER DOES NOT WEDGE (the identity-module lesson, applied)
 * csd_identity.xc documents a real bench death caused by a blocking
 * resource call ahead of the codec server's select loop. Two differences
 * make this safe here: (1) flash work runs INSIDE a select case, so the
 * server was already serving before any flash call exists; (2) this
 * firmware only executes if the boot ROM just read the SAME chip through
 * the SAME ports -- a QSPI device that has not wedged for the ROM will not
 * wedge for us, and every failure the library CAN report (error codes from
 * connect/read/erase/write) is returned, never spun on. If the chip were
 * dead, the board would not be running at all.
 *
 * Storage lives in the DATA PARTITION of the boot QSPI flash, addressed by
 * OFFSET through fl_readData/fl_writeData -- never by absolute address.
 * See the .c for why, and for what erases it.
 */
#ifndef __csd_trim_store_h__
#define __csd_trim_store_h__

#ifdef __cplusplus
extern "C" {
#endif

/* Give the store its CLAIMED clock-block handle. Must be called by the
 * tile[0] server, which declares the `clock` resource in XC, before the
 * other three entry points. The handle is a resource: only a claimed one
 * may reach quadflashlib, and an unclaimed one does not fail -- it raises a
 * RESOURCE EXCEPTION that would kill the codec server. See the long comment
 * in the .c. Zero (unclaimed) makes every operation refuse with 0x104. */
void csd_trim_set_clkblk(unsigned clk);

/* Adopt the newest VALID record into the mailbox trim word, or leave it at
 * the 0 dB / 0 dB reset default when the store holds none. Idempotent and
 * cheap to re-request; the diagnostic task runs it at startup and a rig can
 * re-run it on demand (VOLume:TRIM:LOAD). */
unsigned csd_trim_boot_load(void);

/* Journal the CURRENT mailbox trim pair. Returns 1 on success, 0 on any
 * flash failure -- which is latched into the status words, never silent.
 * The idle-power timeout travels with it: the record carries both, so a
 * partially failed write cannot leave the two settings disagreeing. */
int csd_trim_journal_now(unsigned packed);

/* Default condition: 0 dB trims, 300 s timeout, written at the CURRENT record
 * version so it supersedes any older or newer record by sequence number. Use it
 * after a bisect leaves an unusable record, and whenever a read fails CRC. */
void csd_trim_reset_defaults(void);

/* ---- idle-power timeout, persisted in the same record (owner case 14) -----
 * Semantics belong to csd_power.h (-1 = never, >0 = seconds; 0 is transient by
 * the owner's spec and is deliberately never journalled). Set the value, then
 * journal it with csd_trim_journal_now(); get() returns the value adopted from
 * the newest valid record at boot, or the 300 s default. Range: -1..86400;
 * anything outside it makes the record invalid rather than being adopted. */
void csd_trim_pw_timeout_set(int sec);
/* Upsampling option (XMOS 8x + ES9219Q FIR bypass), persisted with the trims.
 * Set is stored-only: the caller must call csd_trim_journal_now() to persist,
 * so a rate-change re-grant does not append a record. Default off. */
void     csd_trim_ups_set(unsigned enable);  /* not 'on': reserved word in XC */
unsigned csd_trim_ups_get(void);
int  csd_trim_pw_timeout_get(void);

/* The trim pair this store last journalled or adopted, for tile[0]'s single
 * writer of the codec channel-volume registers. Never read the tile[1] mailbox
 * from tile[0] to get this. */
unsigned csd_trim_applied_packed(void);

/* Factory 64-bit unique serial from the QSPI die (Winbond 4Bh). Returns 1 on
 * success; on failure returns 0 and leaves the reason in csd_flash_serial_err()
 * -- a TRIM_ERR_* for a missing clock claim, FLASH_ERR_DEGENERATE if the
 * device answered all-00 or all-FF, or quadflashlib's own connect code.
 * Result lands in module statics read through the scalar getters below: this
 * file is C and the only caller is XC, and a C-defined unsigned-pointer
 * parameter called from XC does not link (the exact class of the
 * 'Type of symbol has mismatch with previous definition' error this took).
 *
 * Lives here, not in the identity module, because this file owns the QSPI
 * access: quadflashlib is a singleton with no device handle, and the codec
 * server is the only task allowed to drive PORT_SQI_*. READ-ONLY -- the only
 * opcode it issues is 0x4B. */
int csd_flash_read_unique_serial(void);

/* The read's outputs, one boot, one read: plain module statics behind scalar
 * getters -- no pointer crosses the C/XC boundary (csd_identity.h: a C
 * `unsigned*` parameter called from XC does not link). Valid only after
 * csd_flash_read_unique_serial() has returned; err 0 means success. */
unsigned csd_flash_serial_hi(void);
unsigned csd_flash_serial_lo(void);
unsigned csd_flash_serial_err(void);   /* 0 ok, else TRIM_ERR_* / fl_connect rc */

/* Status word by index 0..6: partition_bytes, load_status, save_status,
 * seq, last_error, boot_count, save_count. Scalar in / scalar out: the
 * cross-tile rule in this codebase is scalars only, never pointers (see
 * csd_identity.h). Out-of-range index returns 0. */
unsigned csd_trim_status_word(unsigned idx);   /* 0..10; 7..10 record-version counters */

/* Write the current trims + timeout at the CURRENT record version. The store
 * already journals on every trim change; this exists so a rig can prove the
 * write path end to end without changing a value first. Returns 1 on success. */
int csd_trim_save_now(void);

/* Default condition, written at the current version so it supersedes any record.
 * The escape hatch after a bisect leaves a record this image cannot use. */
void csd_trim_reset_defaults(void);

/* Per-rate EQ kernel persistence in QSPI flash data partition (tile[0] only).
 * Separate 4 KB metadata sector (0x10000) + tightly packed 4 KB-aligned slots. */
int csd_eq_flash_save(unsigned rate_hz, unsigned taps, const int *coef);
int csd_eq_flash_load(unsigned rate_hz, unsigned *out_taps, int *out_coef, unsigned max_taps);
int csd_eq_flash_erase(unsigned rate_hz);
void csd_eq_flash_set_vol_off_db8(int db8);
int  csd_eq_flash_get_vol_off_db8(void);

/* Persistent DSP state (EQ/SRC enable) at 0x27000 (4 KB sector, tile[0] only).
 * load() returns packed bits: bit 0 = eq_en, bit 1 = src_en, bit 8 = valid. */
int      csd_dsp_state_flash_save(unsigned eq_en, unsigned src_en);
unsigned csd_dsp_state_flash_load(void);
int      csd_dsp_state_flash_erase(void);

/* Per-rate SRC kernel persistence in QSPI flash data partition (tile[0] only).
 * Metadata sector (0x28000, 4 KB) + 8 x 16 KB slots (0x29000..0x48FFF). */
int csd_src_flash_save(unsigned rate_hz, unsigned taps, unsigned phases, const int *coef);
int csd_src_flash_load(unsigned rate_hz, unsigned *out_taps, unsigned *out_phases,
                       int *out_coef, unsigned max_words);
int csd_src_flash_erase(unsigned rate_hz);

#ifdef __cplusplus
}
#endif

#endif /* __csd_trim_store_h__ */
