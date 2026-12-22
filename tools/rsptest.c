/**
 * @file rsptest.c
 * @brief Host check of the RSP backend's arithmetic against the CPU render.
 *
 *     build/rsptest song.mid [...]
 *
 * Renders each song twice from the same start: once with the CPU backend, and
 * once through rsp_synth.c's chunk builder into a C model of the rsp_midi64
 * ucode -- the vector unit's integer rules (vmudm, vmadm, vmudn + vsar,
 * saturating vadd / vsub, vaddc carries, the FLUSH accumulator) written out
 * per lane. The second render also switches backend at random chunks, through
 * the same hand-over the mixer glue does, and uses random chunk sizes. A third
 * pass changes the master volume at random, unity and boosts included, and
 * routes by m64r_eligible() as the glue does: players at unity or above must
 * fall back to the CPU, not render 1 LSB off.
 *
 * Passes when the two are byte-identical. This proves the record format, the
 * builder and the arithmetic; the ucode itself is compared with the CPU render
 * on target (the game's music self-test, or any ROM that renders both).
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "midi64.h"
#include "midi64_internal.h"
#include "rsp_synth.h"

#define RATE    22050
#define SECONDS 90

static int16_t sat16(int32_t v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

/* ---------------------------------------------------------------- model -- */

typedef struct {
    m64_synth_t *s;
    uint16_t lo[2][M64R_FRAMES];
    int16_t  hi[2][M64R_FRAMES];
    int16_t  tab[M64_WT_MAX_LEN + 1];
} model_t;

static void m_begin(void *ctx, m64_synth_t *s) {
    model_t *m = ctx;
    m->s = s;
    memset(m->lo, 0, sizeof(m->lo));
    memset(m->hi, 0, sizeof(m->hi));
}

static void m_run(void *ctx, const m64r_run_t *r) {
    model_t *m = ctx;
    memcpy(m->tab, r->table, (size_t)r->len * 2);
    m->tab[r->len] = m->tab[0];

    int32_t  lp = (r->flags & M64R_F_INIT) ? r->init_lp    : m->s->rsp_state[r->slot].lp;
    uint32_t ns = (r->flags & M64R_F_INIT) ? r->init_noise : m->s->rsp_state[r->slot].noise;
    uint16_t k2lp = r->k2_lp, k1lp = (uint16_t)(0u - k2lp);
    uint16_t k2n = r->k2_noise, k1n = (uint16_t)(0u - k2n);
    int16_t lpv = (int16_t)lp;                       /* mtc2: low 16 bits */

    for (int bi = 0; bi < r->nblocks; bi++) {
        const m64r_block_t *bk = &r->blk[bi];
        int b = r->start + bi;
        uint32_t ph = bk->phase;
        for (int k = 0; k < 32; k++) {
            /* gather (scalar unit) */
            uint32_t off = (ph >> (r->shift - 1)) & 0xFFFE;
            int16_t a  = m->tab[off / 2];
            int16_t bb = m->tab[off / 2 + 1];
            uint16_t frac = (uint16_t)(ph >> (r->shift - 16));
            ph += bk->inc;
            int16_t nz = 0;
            if (r->flags & M64R_F_NOISE) {
                ns ^= ns << 13; ns ^= ns >> 17; ns ^= ns << 5;
                nz = (int16_t)((ns >> 16) ^ 0x8000);
            }
            /* vector unit */
            int16_t d = sat16((int32_t)bb - a);                         /* vsub  */
            int16_t x = (int16_t)(((int32_t)d * frac) >> 16);           /* vmudm */
            int16_t smp = sat16((int32_t)a + x);                        /* vadd  */
            if (r->flags & M64R_F_NOISE) {                              /* vmudm, vmadm */
                int64_t acc = (int64_t)smp * k1n + (int64_t)nz * k2n;
                smp = sat16((int32_t)(acc >> 16));
            }
            int16_t o = smp;
            if (r->flags & M64R_F_LP) {                                 /* vmudn, vmadn, vsar */
                int64_t acc = (int64_t)k1lp * lpv + (int64_t)k2lp * smp;
                lpv = (int16_t)(uint16_t)(acc >> 16);
                o = lpv;
            } else if (r->flags & M64R_F_LPCOPY) {
                lpv = smp;
            }
            uint16_t gl = (uint16_t)(bk->g2l + k * bk->d2l);            /* vmudh + vaddc ramp */
            uint16_t gr = (uint16_t)(bk->g2r + k * bk->d2r);
            uint16_t t[2] = {
                (uint16_t)((int16_t)(((int32_t)o * gl) >> 16) ^ 0x8000), /* vmudm, vxor */
                (uint16_t)((int16_t)(((int32_t)o * gr) >> 16) ^ 0x8000),
            };
            int f = b * 32 + k;
            for (int c = 0; c < 2; c++) {                               /* vaddc, vadd */
                uint32_t sum = (uint32_t)m->lo[c][f] + t[c];
                m->lo[c][f] = (uint16_t)sum;
                m->hi[c][f] = sat16(m->hi[c][f] + (int32_t)(sum >> 16));
            }
        }
    }
    if (r->flags & (M64R_F_LP | M64R_F_LPCOPY)) lp = lpv;            /* mfc2: sign-extends */
    m->s->rsp_state[r->slot].lp = lp;
    m->s->rsp_state[r->slot].noise = ns;
}

static void m_flush(void *ctx, int16_t *out, int nblocks, const uint8_t *counts, int vol) {
    model_t *m = ctx;
    for (int b = 0; b < nblocks; b++)
        for (int k = 0; k < 32; k++)
            for (int c = 0; c < 2; c++) {
                int f = b * 32 + k;
                int64_t acc = 2 * (int64_t)m->lo[c][f] * vol
                            + 2 * (int64_t)m->hi[c][f] * vol * 65536
                            - (int64_t)counts[b] * vol * 65536;
                out[2 * f + c] = sat16((int32_t)(acc >> 16));
            }
}

/* The CPU side of the hand-over, as mixer_glue.c does it (minus the sync). */
static void handback(m64_synth_t *s) {
    for (int i = 0; i < MIDI64_MAX_VOICES; i++) {
        m64_voice_t *v = &s->voices[i];
        if (v->stage == M64_ENV_IDLE || v->rsp_fresh) continue;
        v->bk.proc.lp_state    = s->rsp_state[i].lp;
        v->bk.proc.noise_state = s->rsp_state[i].noise;
    }
}

/* ----------------------------------------------------------------- main -- */

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* mode 0: RSP only, whole chunks. 1: random chunks + random switches.
 * 2: as 1, plus random master volumes (<= 40000), routed by m64r_eligible(). */
static int check(const char *path, int mode) {
    int switching = mode >= 1;
    midi64_song_t song;
    if (midi64_song_load(&song, path) != MIDI64_OK) { printf("  LOAD FAIL %s\n", path); return 1; }
    midi64_config_t cfg = { MIDI64_SYNTH_PROCEDURAL, NULL, true, 0 };
    static midi64_player_t pc, pr;
    if (midi64_player_init(&pc, &song, RATE, &cfg) != MIDI64_OK ||
        midi64_player_init(&pr, &song, RATE, &cfg) != MIDI64_OK) { printf("  INIT FAIL %s\n", path); return 1; }

    static model_t m;
    const m64r_sink_t sink = { m_begin, m_run, m_flush, &m };
    int16_t a[M64R_FRAMES * 2], b[M64R_FRAMES * 2];
    long frames = 0, diffs = 0, rsp_chunks = 0, cpu_chunks = 0;
    int maxd = 0;
    bool on_rsp = false;
    m64_synth_mark_fresh(pr.synth);

    while (frames < (long)SECONDS * RATE) {
        int nb = switching ? 1 + (int)(rnd() % M64R_BLOCKS) : M64R_BLOCKS;
        if (mode == 2 && rnd() % 8 == 0) {
            static const int vols[] = { 16384, 32767, 32768, 40000, 8000, 0 };
            int v = vols[rnd() % 6];
            midi64_player_set_volume(&pc, v);
            midi64_player_set_volume(&pr, v);
        }
        bool rsp = switching ? (rnd() % 4) != 0 : true;
        if (mode == 2) rsp = rsp && m64r_eligible(&pr);
        if (rsp != on_rsp) {
            if (rsp) m64_synth_mark_fresh(pr.synth);
            else     handback(pr.synth);
            on_rsp = rsp;
        }
        midi64_player_render(&pc, a, nb * 32);
        if (rsp) {
            if (m64r_render_chunk(&pr, b, nb, &sink) != 0) { printf("  REFUSED %s\n", path); return 1; }
            rsp_chunks++;
        } else {
            midi64_player_render(&pr, b, nb * 32);
            cpu_chunks++;
        }
        for (int i = 0; i < nb * 64; i++) {
            int d = abs(a[i] - b[i]);
            if (d) { diffs++; if (d > maxd) maxd = d; }
        }
        frames += nb * 32;
    }
    printf("  %s m%d %-40s %ld frames (%ld rsp / %ld cpu chunks): %ld samples differ, max %d\n",
           diffs ? "FAIL" : "ok  ", mode, path, frames, rsp_chunks, cpu_chunks, diffs, maxd);
    midi64_player_close(&pc);
    midi64_player_close(&pr);
    midi64_song_close(&song);
    return diffs != 0;
}

int main(int argc, char **argv) {
    int fail = 0;
    printf("== rsp backend vs cpu, %d s per song ==\n", SECONDS);
    for (int i = 1; i < argc; i++) {
        fail |= check(argv[i], 0);
        fail |= check(argv[i], 1);
        fail |= check(argv[i], 2);
    }
    printf(fail ? "FAIL\n" : "PASS\n");
    return fail;
}
