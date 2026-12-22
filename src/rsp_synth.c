/**
 * @file rsp_synth.c
 * @brief The procedural synth with its sample loop on the RSP.
 *
 * The split: the CPU keeps the sequencer, envelopes, voice allocation and
 * everything else that runs once per control block; the RSP overlay
 * (rsp_midi64.S) does what runs once per *sample* -- the wavetable lookup and
 * interpolation, noise, low-pass, the gain ramp, the stereo sum, and the
 * master-volume clip on the way out. Those were 85-90% of midi64's CPU time.
 *
 * The output is the CPU render's, byte for byte. Each per-sample step is
 * rewritten in a form the vector unit computes exactly (floor division by
 * 2^16 of a signed-times-unsigned sum, which is what vmudm / vmadm / vmadn
 * give):
 *
 *   interp   a + ((b - a) * frac >> 16)                     unchanged
 *   noise    s + ((nz - s) * n >> 15)
 *            = (s * (2^16 - 2n) + nz * 2n) >> 16           2n <= 65534
 *   lowpass  lp + ((s - lp) * c >> 15)
 *            = (lp * (2^16 - 2c) + s * 2c) >> 16           c < 32768
 *            c == 32768 is the identity, lp = s (M64R_F_LPCOPY)
 *   gain     s * g >> 15 = s * 2g >> 16                    g <= 32767
 *   out      clip16(sum * vol >> 15)                       sum in 32 bits
 *
 * (Add the integer part inside the floor and the identities are exact.) The
 * ranges hold for the procedural backend: table samples are -32000..31999,
 * neighbouring entries differ by far less than 2^15, patch gains, noise mixes
 * and the pan law top out below 2^15. tools/rsptest.c renders the corpus
 * through this file and a C model of the ucode and compares against the CPU
 * render.
 *
 * Work is sent as one chunk per call, up to M64R_BLOCKS blocks: BEGIN, one
 * VOICE command per voice "run" (consecutive blocks of one note: the table
 * stays in DMEM across them), FLUSH. A note that starts or is stolen inside
 * the chunk closes its slot's run and opens another, so a slot's runs reach
 * the RSP in time order.
 *
 * Filter and noise state live on the RSP side (a 256-byte mirror per synth,
 * written by every run). A voice started on the CPU (note-on, or a switch from
 * the CPU backend) carries its state in its first run instead.
 *
 * The SoundFont backend stays on the CPU: m64_synth_control() refuses it and
 * the chunk renders through midi64_player_render() as before.
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "midi64_internal.h"
#include "rsp_midi64.h"
#include "rsp_synth.h"

/* Builder state for one chunk. One renderer at a time: every run is closed
 * before m64r_render_chunk() returns, so nothing carries over between calls
 * and two players can share it. */
static m64r_run_t   open_run[MIDI64_MAX_VOICES];
static bool         run_open[MIDI64_MAX_VOICES];

static void close_run(const m64r_sink_t *k, int slot) {
    if (!run_open[slot]) return;
    k->run(k->ctx, &open_run[slot]);
    run_open[slot] = false;
}

typedef struct { const m64r_sink_t *k; int b; } add_ctx_t;

/** @brief One voice's control block: extend its run, or close it and open one. */
static void add_voice(void *ctx, const m64_vctl_t *c) {
    const m64r_sink_t *k = ((add_ctx_t *)ctx)->k;
    int b = ((add_ctx_t *)ctx)->b;
    {
        m64r_run_t *r = &open_run[c->voice];

        if (run_open[c->voice] && (c->fresh || r->start + r->nblocks != b))
            close_run(k, c->voice);

        if (!run_open[c->voice]) {
            uint32_t len = c->mask + 1;
            r->table   = c->table;
            r->len     = (uint16_t)len;
            r->shift   = c->shift;
            r->slot    = c->voice;
            r->start   = (uint8_t)b;
            r->nblocks = 0;
            r->flags   = 0;
            r->k2_noise = 0;
            r->k2_lp    = 0;
            if (c->noise_mix) {
                r->flags |= M64R_F_NOISE;
                r->k2_noise = (uint16_t)(2 * c->noise_mix);
            }
            if (c->lp_coeff >= M64_ONE_Q15) {
                r->flags |= M64R_F_LPCOPY;
            } else if (c->lp_coeff) {
                r->flags |= M64R_F_LP;
                r->k2_lp = (uint16_t)(2 * c->lp_coeff);
            }
            if (c->fresh) {
                r->flags |= M64R_F_INIT;
                r->init_lp    = c->lp_state;
                r->init_noise = c->noise_state;
            } else {
                r->init_lp = 0;
                r->init_noise = 0;
            }
            run_open[c->voice] = true;
        }

        m64r_block_t *bk = &r->blk[r->nblocks++];
        bk->phase = c->phase;
        bk->inc   = c->inc;
        bk->g2l   = (uint16_t)(2 * c->gl0);
        bk->g2r   = (uint16_t)(2 * c->gr0);
        bk->d2l   = (int16_t)(2 * c->dgl);
        bk->d2r   = (int16_t)(2 * c->dgr);
    }
}

/** @brief Add one control block's voices to the runs. @return voices sounding. */
static int add_block(const m64r_sink_t *k, m64_synth_t *s, int b) {
    add_ctx_t ac = { k, b };
    return m64_synth_control(s, M64_CTRL_BLOCK, add_voice, &ac);
}

bool m64r_eligible(const midi64_player_t *p) {
    return p && p->seq && p->synth && p->synth->be == &m64_backend_procedural &&
           p->master_volume <= 32767;
}

int m64r_render_chunk(midi64_player_t *p, int16_t *out, int nblocks, const m64r_sink_t *k) {
    if (!p || !p->seq || !p->synth || nblocks < 1 || nblocks > M64R_BLOCKS) return -1;
    if (p->synth->be != &m64_backend_procedural) return -1;

    uint8_t counts[M64R_BLOCKS] = {0};
    bool silent = false;
    k->begin(k->ctx, p->synth);

    /* The control flow of midi64_player_render(), one block at a time. */
    for (int b = 0; b < nblocks; b++) {
        if (!p->playing || silent) continue;

        m64_seq_advance(p->seq, p->synth, M64_CTRL_BLOCK);
        counts[b] = (uint8_t)add_block(k, p->synth, b);

        if (p->seq->ended) {
            if (p->loop) {
                m64_synth_all_off(p->synth, -1, false);
                m64_seq_rewind(p->seq);
            } else if (m64_synth_active(p->synth) == 0) {
                silent = true;
            }
        }
    }

    for (int i = 0; i < MIDI64_MAX_VOICES; i++) close_run(k, i);

    int vol = p->master_volume;
    /* FLUSH multiplies by a signed 16-bit volume. Above 32767 the CPU render
     * differs, which is why m64r_eligible() keeps such players on the CPU;
     * the clamp only keeps a caller that ignored it in range. */
    if (vol > 32767) vol = 32767;
    if (vol < 0) vol = 0;
    k->flush(k->ctx, out, nblocks, counts, vol);
    return 0;
}

/* ------------------------------------------------------------- libdragon -- */
#ifdef N64

#include <libdragon.h>

DEFINE_RSP_UCODE(rsp_midi64);

static uint32_t ovl_id;

static void n64_begin(void *ctx, m64_synth_t *s) {
    (void)ctx;
    rspq_write(ovl_id, M64R_CMD_BEGIN, 0, PhysicalAddr(s->rsp_state));
}

static void n64_run(void *ctx, const m64r_run_t *r) {
    (void)ctx;
    rspq_write_t w = rspq_write_begin(ovl_id, M64R_CMD_VOICE, M64R_VOICE_WORDS);
    rspq_write_arg(&w, ((uint32_t)r->start << 16) | ((uint32_t)r->nblocks << 8) | r->flags);
    rspq_write_arg(&w, PhysicalAddr(r->table));
    rspq_write_arg(&w, ((uint32_t)r->len * 2u << 16) | ((uint32_t)r->shift << 8) | r->slot);
    rspq_write_arg(&w, ((uint32_t)r->k2_noise << 16) | r->k2_lp);
    rspq_write_arg(&w, (uint32_t)r->init_lp);
    rspq_write_arg(&w, r->init_noise);
    for (int b = 0; b < M64R_BLOCKS; b++) {
        const m64r_block_t *bk = &r->blk[b < r->nblocks ? b : 0];
        rspq_write_arg(&w, bk->phase);
        rspq_write_arg(&w, bk->inc);
        rspq_write_arg(&w, ((uint32_t)bk->g2l << 16) | bk->g2r);
        rspq_write_arg(&w, ((uint32_t)(uint16_t)bk->d2l << 16) | (uint16_t)bk->d2r);
    }
    rspq_write_end(&w);
}

static void n64_flush(void *ctx, int16_t *out, int nblocks, const uint8_t *counts, int vol) {
    (void)ctx;
    uint32_t c = 0;
    for (int b = 0; b < M64R_BLOCKS; b++) c = (c << 8) | (b < nblocks ? counts[b] : 0);
    rspq_write(ovl_id, M64R_CMD_FLUSH, ((uint32_t)nblocks << 16) | (uint32_t)vol,
               PhysicalAddr(out), c);
}

static const m64r_sink_t n64_sink = { n64_begin, n64_run, n64_flush, NULL };

void m64r_init(void) {
    if (ovl_id) return;
    rspq_init();
    ovl_id = rspq_overlay_register(&rsp_midi64);
}

/** @brief First RSP use of a synth: make what the RSP reads and writes safe.
 *
 * The wavetables were written through the data cache, and the RSP DMAs them
 * straight from RDRAM. The state mirror goes the other way: the RSP writes it,
 * the CPU reads it after a sync -- and m64_synth_init()'s memset may have left
 * its lines dirty, which a later eviction would write over the RSP's data. */
static void prepare_synth(m64_synth_t *s) {
    if (s->rsp_ready) return;
    uint32_t end = 0;
    for (int sh = 0; sh < M64_WT_SHAPES; sh++)
        for (int l = 0; l < M64_WT_LEVELS; l++) {
            uint32_t e = (uint32_t)s->wt_desc[sh][l].off + s->wt_desc[sh][l].mask + 1;
            if (e > end) end = e;
        }
    data_cache_hit_writeback(s->wt, end * sizeof(int16_t));
    data_cache_hit_writeback_invalidate(s->rsp_state, M64R_STATE_BYTES);
    s->rsp_ready = true;
}

int m64r_render(midi64_player_t *p, int16_t *out, int nblocks) {
    if (!p || !p->synth || p->synth->be != &m64_backend_procedural) return -1;
    prepare_synth(p->synth);
    /* Batched as one highpri burst; inside the mixer's own burst this nests. */
    rspq_highpri_begin();
    int err = m64r_render_chunk(p, out, nblocks, &n64_sink);
    rspq_highpri_end();
    return err;
}

void m64r_handback(m64_synth_t *s) {
    if (!s->rsp_ready) return;
    rspq_highpri_sync();
    data_cache_hit_invalidate(s->rsp_state, M64R_STATE_BYTES);
    for (int i = 0; i < MIDI64_MAX_VOICES; i++) {
        m64_voice_t *v = &s->voices[i];
        /* A fresh voice never reached the RSP: its own states are current. */
        if (v->stage == M64_ENV_IDLE || v->rsp_fresh) continue;
        v->bk.proc.lp_state    = s->rsp_state[i].lp;
        v->bk.proc.noise_state = s->rsp_state[i].noise;
    }
}

int midi64_rsp_check(const midi64_song_t *song, int samplerate, int frames,
                     midi64_rsp_check_t *res) {
    static int16_t cpu[M64R_FRAMES * 2] __attribute__((aligned(16)));
    static int16_t rsp[M64R_FRAMES * 2] __attribute__((aligned(16)));
    midi64_player_t pc, pr;
    memset(res, 0, sizeof(*res));
    m64r_init();
    int err = midi64_player_init(&pc, song, samplerate, NULL);
    if (err != MIDI64_OK) return err;
    err = midi64_player_init(&pr, song, samplerate, NULL);
    if (err != MIDI64_OK) { midi64_player_close(&pc); return err; }
    m64_synth_mark_fresh(pr.synth);

    uint64_t sq = 0;
    for (int done = 0; done < frames; done += M64R_FRAMES) {
        midi64_player_render(&pc, cpu, M64R_FRAMES);
        data_cache_hit_writeback_invalidate(rsp, sizeof(rsp));
        if (m64r_render(&pr, rsp, M64R_BLOCKS) != 0) { err = MIDI64_ERR_UNSUPPORTED; break; }
        rspq_highpri_sync();
        for (int i = 0; i < M64R_FRAMES * 2; i++) {
            int d = cpu[i] - rsp[i];
            if (d < 0) d = -d;
            if (d) res->differ++;
            if (d > res->max_abs) res->max_abs = d;
            sq += (uint64_t)(d * d);
        }
        res->samples += M64R_FRAMES * 2;
        int v = midi64_player_active_voices(&pc);
        if (v > res->peak_voices) res->peak_voices = v;
    }
    res->sum_sq = sq;
    midi64_player_close(&pc);
    midi64_player_close(&pr);
    return err;
}

#endif /* N64 */
