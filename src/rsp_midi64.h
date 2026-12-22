/**
 * @file rsp_midi64.h
 * @brief Command layout shared by rsp_synth.c and the rsp_midi64.S ucode.
 *
 * Plain #defines only: this header is included from both C and RSP assembly.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RSP_MIDI64_H__
#define RSP_MIDI64_H__

/** Control blocks per RSP chunk: 4 x 32 = 128 frames, the samplebuffer margin. */
#define M64R_BLOCKS          4
#define M64R_FRAMES          (M64R_BLOCKS * 32)

/** Largest wavetable, in bytes (M64_WT_MAX_LEN int16 entries). */
#define M64R_TAB_MAX_BYTES   2048

/* Commands (index within the overlay). */
#define M64R_CMD_BEGIN       0x0   /**< a1: voice-state mirror (RDRAM). Clears the sums. */
#define M64R_CMD_VOICE       0x1   /**< One voice over 1..4 consecutive blocks. */
#define M64R_CMD_FLUSH       0x2   /**< Scale, clip, interleave and DMA the chunk out. */

/* VOICE command: M64R_VOICE_WORDS words.
 *   w0  [23:16] first block  [15:8] block count  [7:0] flags
 *   w1  wavetable (RDRAM, 8-byte aligned)
 *   w2  [31:16] table bytes  [15:8] index shift  [7:0] voice slot
 *   w3  [31:16] 2 * noise_mix  [15:0] 2 * lp_coeff
 *   w4  filter state  (taken only with M64R_F_INIT)
 *   w5  noise state   (taken only with M64R_F_INIT)
 *   then per block, 4 words: phase, phase increment,
 *        [31:16] 2*gl0 [15:0] 2*gr0, [31:16] 2*dgl [15:0] 2*dgr */
#define M64R_VOICE_HEAD      6
#define M64R_VOICE_WORDS     (M64R_VOICE_HEAD + 4 * M64R_BLOCKS)
#define M64R_VOICE_BYTES     (M64R_VOICE_WORDS * 4)

#define M64R_F_NOISE         0x01  /**< Blend xorshift noise */
#define M64R_F_LP            0x02  /**< One-pole low-pass, coefficient < 1.0 */
#define M64R_F_LPCOPY        0x04  /**< Low-pass at coefficient 1.0: output = input */
#define M64R_F_INIT          0x08  /**< Take w4 / w5 instead of the mirror */

/* FLUSH command:
 *   w0  [23:16] block count  [15:0] master volume (Q15, <= 32767)
 *   w1  destination (RDRAM, 8-byte aligned), interleaved stereo int16
 *   w2  voice runs per block, 8 bits each, block 0 in [31:24] */

#endif /* RSP_MIDI64_H__ */
