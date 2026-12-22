/**
 * @file rsp_synth.h
 * @brief Internal interface of the RSP backend (rsp_synth.c).
 *
 * The chunk builder is plain C and builds on the host too, where
 * tools/rsptest.c feeds it into a C model of the ucode; on the N64 the sink
 * writes rspq commands.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef MIDI64_RSP_SYNTH_H__
#define MIDI64_RSP_SYNTH_H__

#include "midi64_internal.h"
#include "rsp_midi64.h"

/** @brief One control block of a run, as the ucode reads it. */
typedef struct {
    uint32_t phase, inc;   /**< Q32 phase at the block's first frame, increment */
    uint16_t g2l, g2r;     /**< 2 x gain at the first frame */
    int16_t  d2l, d2r;     /**< 2 x gain step per frame */
} m64r_block_t;

/** @brief One voice over consecutive blocks of a chunk: one VOICE command. */
typedef struct {
    const int16_t *table;
    uint16_t len;          /**< Table entries */
    uint8_t  shift;        /**< Q32 phase -> index shift */
    uint8_t  slot;         /**< Voice slot, indexes the state mirror */
    uint8_t  start;        /**< First block within the chunk */
    uint8_t  nblocks;
    uint8_t  flags;        /**< M64R_F_* */
    uint16_t k2_noise;     /**< 2 x noise_mix */
    uint16_t k2_lp;        /**< 2 x lp_coeff (M64R_F_LP only) */
    int32_t  init_lp;      /**< M64R_F_INIT only */
    uint32_t init_noise;   /**< M64R_F_INIT only */
    m64r_block_t blk[M64R_BLOCKS];
} m64r_run_t;

/** @brief Where a chunk goes: BEGIN, runs, FLUSH, in that order. */
typedef struct {
    void (*begin)(void *ctx, m64_synth_t *s);
    void (*run)  (void *ctx, const m64r_run_t *r);
    void (*flush)(void *ctx, int16_t *out, int nblocks, const uint8_t *counts, int vol);
    void *ctx;
} m64r_sink_t;

/**
 * @brief Run @p nblocks control blocks (1..M64R_BLOCKS) of @p p and send the
 * sample work to @p k. @p out receives nblocks * 32 stereo frames once the
 * sink has executed the chunk.
 * @return 0, or -1 if this player cannot render on the RSP (SoundFont
 *         backend): nothing was advanced and nothing was sent.
 */
int m64r_render_chunk(midi64_player_t *p, int16_t *out, int nblocks, const m64r_sink_t *k);

/**
 * @brief True if @p p renders the same bytes on the RSP as on the CPU: the
 * procedural backend, at a master volume of at most 32767 (FLUSH multiplies
 * by a signed 16-bit volume, so unity 32768 and boosts would differ). A player
 * that is not eligible stays on the CPU; the caller moves it across with the
 * normal hand-over when this changes (a volume raised to unity, say), never
 * chunk by chunk, or the filter and noise states end up on the wrong side.
 */
bool m64r_eligible(const midi64_player_t *p);

#ifdef N64
/** Register the overlay. Idempotent. */
void m64r_init(void);
/** m64r_render_chunk() through the rspq sink, as one highpri burst. */
int  m64r_render(midi64_player_t *p, int16_t *out, int nblocks);
/** Wait for the RSP and copy its filter / noise states back into the voices,
 *  before the CPU backend takes the voices over. */
void m64r_handback(m64_synth_t *s);
#endif

#endif /* MIDI64_RSP_SYNTH_H__ */
