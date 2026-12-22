###########################################################################
#
# rsp_midi64: the procedural synth's sample loop on the RSP.
#
# The CPU keeps the sequencer, envelopes and everything else (rsp_synth.c);
# this overlay does what render_voice() and emit_block() do, for one chunk of
# up to four 32-frame control blocks:
#
#   BEGIN  clear the stereo sums
#   VOICE  one voice over 1..4 consecutive blocks: wavetable lookup and linear
#          interpolation, noise blend, one-pole low-pass, ramped stereo gain,
#          added into the sums
#   FLUSH  master volume, clip to int16, interleave, DMA into the samplebuffer
#
# Same bytes as the CPU render. Every step is written in a form the vector
# unit evaluates exactly (src/rsp_synth.c has the derivations, and
# tools/rsptest.c checks this arithmetic against the CPU render on the host):
#
#   interp   a + floor((b - a) * frac / 2^16)          vsub, vmudm, vadd
#   noise    floor((s * (2^16 - 2n) + nz * 2n) / 2^16)  vmudm, vmadm
#   lowpass  floor((lp * (2^16 - 2c) + s * 2c) / 2^16)  vmudn, vmadn, vsar
#   gain     floor(s * 2g / 2^16)                       vmudm
#
# The sums are 32-bit, kept as LO / HI planes. Each term goes in with a bias
# of 0x8000 (so the carry is the only thing HI needs); FLUSH takes the bias
# back out, count x 0x8000 per block, and applies the master volume in the
# same accumulator pass.
#
# The low-pass is a recurrence, so it runs one sample at a time, broadcasting
# the previous output into the next multiply.
#
# DMEM: TAB keeps the last wavetable while the overlay stays loaded (LAST_TAB
# is in .data, so an overlay reload resets it to "none").
#
# SPDX-License-Identifier: MIT
#
###########################################################################

#include <rsp_queue.inc>
#include "rsp_midi64.h"

    .set noreorder
    .set at

    .data

RSPQ_BeginOverlayHeader
    RSPQ_DefineCommand M64Cmd_Begin, 8                  # 0x0
    RSPQ_DefineCommand M64Cmd_Voice, M64R_VOICE_BYTES   # 0x1
    RSPQ_DefineCommand M64Cmd_Flush, 12                 # 0x2
RSPQ_EndOverlayHeader

RSPQ_BeginSavedState
M64_UNUSED: .long 0
RSPQ_EndSavedState

    .balign 16
VLANE:       .half 0, 1, 2, 3, 4, 5, 6, 7
LAST_TAB:    .long 0            # RDRAM address of the table in TAB, 0 = none
STATE_RDRAM: .long 0            # voice-state mirror, set by BEGIN

    .bss
    .balign 16
TAB:    .ds.b M64R_TAB_MAX_BYTES + 16   # + one wrap entry, tab[len] = tab[0]
# Sums for M64R_FRAMES frames: LO left, HI left, LO right, HI right.
SUMS:   .ds.b M64R_FRAMES * 2 * 4
# One block of gathered samples: a, b, frac, noise (32 x int16 each).
# FLUSH reuses it as its 128-byte output buffer.
STG:    .ds.b 64 * 4
    .balign 8
VSTATE: .ds.b 8                         # filter state, noise state

#define SUM_STRIDE  (M64R_FRAMES * 2)   /* bytes between the four sum planes */

    .text

#######################################
# BEGIN: a1 = voice-state mirror
#######################################
    .func M64Cmd_Begin
M64Cmd_Begin:
    sw a1, %lo(STATE_RDRAM)
    li t0, %lo(SUMS)
    li t1, %lo(SUMS) + SUM_STRIDE * 4
1:  sqv vzero, 0x00,t0
    sqv vzero, 0x10,t0
    addiu t0, 0x20
    bne t0, t1, 1b
    nop
    jr ra
    nop
    .endfunc

#######################################
# VOICE
#######################################

#define cmdp    s7      /* -> current block's words in the command */
#define slot8   s6      /* voice slot * 8 */
#define lpst    s5      /* filter state */
#define nst     s3      /* noise state */
#define blk     s2      /* current block */
#define blkend  s1
#define shl1    v0      /* index shift - 1: byte offset = (ph >> shl1) & ~1 */
#define shfr    v1      /* index shift - 16: frac = ph >> shfr */
#define flags   a0
#define ph      t6
#define inc     t7

#define vlane   $v01
#define vk      $v02    /* e0 2^16-2c  e1 2c  e2 2^16-2n  e3 2n */
#define vk1     $v03    /* 2^16-2c in every lane */
#define vk2     $v04    /* 2c in every lane */
#define vgl     $v05    /* 2 * left gain, per frame */
#define vgr     $v06
#define vg      $v07    /* e0 2gl0 e1 2gr0 e2 2dgl e3 2dgr e4 16dgl e5 16dgr */
#define va      $v08
#define vb      $v09
#define vf      $v10
#define vnz     $v11
#define vd      $v12
#define vx      $v13
#define vs      $v14
#define vlp     $v15    /* filter output, one frame per lane */
#define vr      $v16
#define vtmp    $v17
#define vtl     $v18
#define vtr     $v19
#define vlo     $v20
#define vhi     $v21

# One gather step: table pair and frac of frame (t5 / 2), phase += inc.
.macro GATHER noise
    srlv t0, ph, shl1
    srlv t1, ph, shfr
    andi t0, 0xFFFE
    lh t2, %lo(TAB)+0(t0)
    lh t3, %lo(TAB)+2(t0)
    addu ph, inc
    sh t1, %lo(STG)+128(t5)
    sh t2, %lo(STG)+0(t5)
    sh t3, %lo(STG)+64(t5)
    .if \noise
    sll t2, nst, 13
    xor nst, t2
    srl t2, nst, 17
    xor nst, t2
    sll t2, nst, 5
    xor nst, t2
    srl t2, nst, 16
    xori t2, 0x8000
    sh t2, %lo(STG)+192(t5)
    .endif
.endm

# One low-pass step for lane \j, previous output in \prev.
.macro LPSTEP j, prev
    vmudn vtmp, vk1, \prev
    vmadn vtmp, vk2, vs
    vsar  vr, COP2_ACC_MD
    vmov  vlp.e\j, vr.e\j
.endm

    .func M64Cmd_Voice
M64Cmd_Voice:
    addiu cmdp, rspq_dmem_buf_ptr, %lo(RSPQ_DMEM_BUFFER) - M64R_VOICE_BYTES

    # Wavetable, unless it is the one already in TAB.
    lw t3, %lo(LAST_TAB)
    srl t4, a2, 16                      # table bytes
    beq t3, a1, 1f
    move s0, a1
    li s4, %lo(TAB)
    jal DMAIn
    addiu t0, t4, -1                    # DMA_SIZE(bytes, 1)
    lh t3, %lo(TAB)
    sh t3, %lo(TAB)(t4)                 # wrap entry
    sw a1, %lo(LAST_TAB)
1:
    # Filter and noise state: from the command for a fresh voice, else
    # from the mirror.
    andi slot8, a2, 0xFF
    sll slot8, 3
    andi t0, flags, M64R_F_INIT
    beqz t0, 2f
    nop
    lw lpst, 16(cmdp)
    j 3f
    lw nst, 20(cmdp)
2:  lw s0, %lo(STATE_RDRAM)
    addu s0, slot8
    li s4, %lo(VSTATE)
    jal DMAIn
    li t0, DMA_SIZE(8, 1)
    lw lpst, %lo(VSTATE)+0
    lw nst, %lo(VSTATE)+4
3:
    # Constants.
    andi t0, a3, 0xFFFF                 # 2c
    mtc2 t0, vk.e1
    subu t0, zero, t0
    mtc2 t0, vk.e0                      # 2^16 - 2c (low 16 bits)
    srl t0, a3, 16                      # 2n
    mtc2 t0, vk.e3
    subu t0, zero, t0
    mtc2 t0, vk.e2
    li t0, %lo(VLANE)
    lqv vlane, 0,t0
    vor vk1, vzero, vk.e0
    vor vk2, vzero, vk.e1
    mtc2 lpst, vlp.e7                   # previous output for the first step

    srl t0, a2, 8
    andi t0, 0xFF                       # index shift
    addiu shl1, t0, -1
    addiu shfr, t0, -16

    srl blk, flags, 16
    andi blk, 0xFF
    srl t0, flags, 8
    andi t0, 0xFF
    addu blkend, blk, t0
    addiu cmdp, M64R_VOICE_HEAD * 4

VoiceBlock:
    lw ph, 0(cmdp)
    lw inc, 4(cmdp)
    lw t8, 8(cmdp)                      # 2gl0 | 2gr0
    lw t9, 12(cmdp)                     # 2dgl | 2dgr
    srl t0, t8, 16
    mtc2 t0, vg.e0
    mtc2 t8, vg.e1
    srl t0, t9, 16
    mtc2 t0, vg.e2
    sll t0, 3
    mtc2 t0, vg.e4                      # 8 frames of left ramp
    mtc2 t9, vg.e3
    sll t0, t9, 3
    mtc2 t0, vg.e5
    # Gains for frames 0..7: g0 + lane * d (mod 2^16; the true values are
    # 0..65534, so the wrap is exact).
    vmudh vtmp, vlane, vg.e2
    vaddc vgl, vtmp, vg.e0
    vmudh vtmp, vlane, vg.e3
    vaddc vgr, vtmp, vg.e1
    vaddc vtmp, vzero, vzero            # clear VCO: vadd / vsub consume it

    # Gather the block's 32 frames.
    andi t0, flags, M64R_F_NOISE
    bnez t0, GatherNoise
    li t5, 0
GatherPlain:
    GATHER 0
    addiu t5, 2
    li t0, 64
    bne t5, t0, GatherPlain
    nop
    j Gathered
    nop
GatherNoise:
    GATHER 1
    addiu t5, 2
    li t0, 64
    bne t5, t0, GatherNoise
    nop
Gathered:

    # Vector pass, 8 frames at a time. s0 -> staging, s4 -> left LO sums.
    li s0, %lo(STG)
    sll s4, blk, 6
    addiu s4, %lo(SUMS)
    li t5, 4
VoiceGroup:
    lqv va, 0,s0
    lqv vb, 64,s0
    lqv vf, 128,s0
    vsub vd, vb, va
    vmudm vx, vd, vf
    vadd vs, va, vx

    andi t0, flags, M64R_F_NOISE
    beqz t0, 4f
    andi t0, flags, M64R_F_LP           # (delay slot, harmless)
    lqv vnz, 192,s0
    vmudm vtmp, vs, vk.e2
    vmadm vs, vnz, vk.e3
4:
    andi t0, flags, M64R_F_LP
    beqz t0, 5f
    nop
    LPSTEP 0, vlp.e7
    LPSTEP 1, vr.e0
    LPSTEP 2, vr.e1
    LPSTEP 3, vr.e2
    LPSTEP 4, vr.e3
    LPSTEP 5, vr.e4
    LPSTEP 6, vr.e5
    LPSTEP 7, vr.e6
    j 6f
    nop
5:  vor vlp, vzero, vs
6:
    vmudm vtl, vlp, vgl
    vmudm vtr, vlp, vgr
    vxor vtl, vtl, K32768
    vxor vtr, vtr, K32768
    vaddc vgl, vgl, vg.e4
    vaddc vgr, vgr, vg.e5

    lqv vlo, SUM_STRIDE*0,s4
    lqv vhi, SUM_STRIDE*1,s4
    vaddc vlo, vlo, vtl
    vadd vhi, vhi, vzero
    sqv vlo, SUM_STRIDE*0,s4
    sqv vhi, SUM_STRIDE*1,s4
    lqv vlo, SUM_STRIDE*2,s4
    lqv vhi, SUM_STRIDE*3,s4
    vaddc vlo, vlo, vtr
    vadd vhi, vhi, vzero
    sqv vlo, SUM_STRIDE*2,s4
    sqv vhi, SUM_STRIDE*3,s4

    addiu t5, -1
    addiu s0, 16
    bnez t5, VoiceGroup
    addiu s4, 16

    addiu blk, 1
    bne blk, blkend, VoiceBlock
    addiu cmdp, 16

    # Hand the states back. Without a filter the state is unchanged.
    andi t0, flags, M64R_F_LP | M64R_F_LPCOPY
    beqz t0, 7f
    nop
    mfc2 lpst, vlp.e7
7:  sw lpst, %lo(VSTATE)+0
    sw nst, %lo(VSTATE)+4
    lw s0, %lo(STATE_RDRAM)
    addu s0, slot8
    li s4, %lo(VSTATE)
    jal DMAOut
    li t0, DMA_SIZE(8, 1)
    j RSPQ_Loop
    nop
    .endfunc

#undef cmdp
#undef slot8
#undef lpst
#undef nst
#undef blk
#undef blkend
#undef flags
#undef ph
#undef inc

#######################################
# FLUSH: a0 [23:16] blocks [15:0] volume, a1 = destination, a2 = counts
#######################################

#define vvol    $v03    /* volume in every lane */
#define vfk     $v07    /* e0 volume, e1 -count */

.macro FLUSH_SIDE out, plane
    lqv vlo, SUM_STRIDE*(\plane+0),s4
    lqv vhi, SUM_STRIDE*(\plane+1),s4
    # acc = 2 vol (LO + HI 2^16 - count 2^15), out = clip(acc >> 16)
    vmudn vtmp, vlo, vfk.e0
    vmadn vtmp, vlo, vfk.e0
    vmadh vtmp, vhi, vfk.e0
    vmadh vtmp, vhi, vfk.e0
    vmadh \out, vvol, vfk.e1
.endm

    .func M64Cmd_Flush
M64Cmd_Flush:
    andi t0, a0, 0xFFFF
    mtc2 t0, vfk.e0
    vor vvol, vzero, vfk.e0
    srl s1, a0, 16
    andi s1, 0xFF
    li s4, %lo(SUMS)
    move s5, a1
FlushBlock:
    srl t0, a2, 24
    sll a2, 8
    subu t0, zero, t0
    mtc2 t0, vfk.e1
    li s0, %lo(STG)
    li t5, 4
FlushGroup:
    FLUSH_SIDE vtl, 0
    FLUSH_SIDE vtr, 2
    ssv vtl.e0, 0,s0
    ssv vtr.e0, 2,s0
    ssv vtl.e1, 4,s0
    ssv vtr.e1, 6,s0
    ssv vtl.e2, 8,s0
    ssv vtr.e2, 10,s0
    ssv vtl.e3, 12,s0
    ssv vtr.e3, 14,s0
    ssv vtl.e4, 16,s0
    ssv vtr.e4, 18,s0
    ssv vtl.e5, 20,s0
    ssv vtr.e5, 22,s0
    ssv vtl.e6, 24,s0
    ssv vtr.e6, 26,s0
    ssv vtl.e7, 28,s0
    ssv vtr.e7, 30,s0
    addiu t5, -1
    addiu s4, 16
    bnez t5, FlushGroup
    addiu s0, 32

    move s0, s5
    move t6, s4                         # DMAOut moves s4
    li s4, %lo(STG)
    jal DMAOut
    li t0, DMA_SIZE(128, 1)
    move s4, t6
    addiu s1, -1
    bnez s1, FlushBlock
    addiu s5, 128
    j RSPQ_Loop
    nop
    .endfunc
