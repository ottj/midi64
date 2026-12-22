/**
 * @file mixer_glue.c
 * @brief midi64 on the libdragon mixer. With rsp_synth.c's N64 half, the only
 * code in midi64 that knows libdragon exists.
 *
 * midi64 presents itself to the mixer as a single stereo waveform_t of unknown
 * length. Every voice is summed inside midi64_player_render(), so a 32-note
 * chord costs the same one mixer channel (well, two -- a stereo waveform
 * occupies the given channel and the one after it) as a single note does.
 *
 * The player is a *stateful generator*, not a seekable buffer: it can produce
 * the next N frames and nothing else. That has two consequences the mixer has
 * to be kept away from:
 *
 *   - `len` is WAVEFORM_UNKNOWN_LEN and `loop_len` is 0, so the mixer never
 *     tries to seek backwards to execute a loop. Looping is the sequencer's
 *     job (midi64_config_t::loop), where it can be done musically.
 *   - mixer_ch_set_pos() on a midi64 channel does not work and cannot be made
 *     to work. Use midi64_player_rewind().
 *
 * For the same reason one player must not be played on two mixer channels at
 * once: both would pull from the same generator and each would get half the
 * frames. wav64 can do this because it re-seeks the source file per channel;
 * there is no equivalent here.
 *
 * SPDX-License-Identifier: MIT
 */

#ifdef N64

#include <libdragon.h>
#include <string.h>

#include "midi64_internal.h"
#include "rsp_synth.h"

/** @brief Concurrent midi64 waveforms. Two is already generous -- one for music
 *  and one for a crossfade to the next track. */
#ifndef MIDI64_MIXER_MAX_ATTACH
#define MIDI64_MIXER_MAX_ATTACH 2
#endif

typedef struct {
    waveform_t       wave;
    midi64_player_t *player;
    int              ch;
    bool             used;
    bool             on_rsp;   /**< The player's voices are being rendered on the RSP */
} m64_attach_t;

/** @brief Render on the RSP when the player's backend allows it. */
static bool want_rsp = true;

/** @brief Largest single samplebuffer_append(), in frames: four control blocks,
 *  equal to libdragon's SAMPLEBUFFER_MARGIN_UNITS. */
#define M64_MIXER_APPEND (4 * M64_CTRL_BLOCK)
_Static_assert(M64_MIXER_APPEND <= SAMPLEBUFFER_MARGIN_UNITS,
               "an append must fit the samplebuffer's wrap margin");

static m64_attach_t attachments[MIDI64_MIXER_MAX_ATTACH];

static m64_attach_t *find_attach(const midi64_player_t *p) {
    for (int i = 0; i < MIDI64_MIXER_MAX_ATTACH; i++)
        if (attachments[i].used && attachments[i].player == p) return &attachments[i];
    return NULL;
}

/**
 * @brief Mixer pull callback: generate @p wlen stereo frames.
 *
 * @p wpos is ignored deliberately. The generator has no random access, and with
 * an unknown length and no loop the mixer only ever asks for consecutive
 * frames, so honouring wpos would mean either lying or asserting. The one
 * `seeking` call that does arrive is the initial one at position 0, which is
 * where the player already is.
 */
static void m64_wave_read(void *ctx, samplebuffer_t *sbuf, int wpos, int wlen,
                          bool seeking) {
    m64_attach_t *a = (m64_attach_t *)ctx;
    (void)wpos;
    (void)seeking;

    /* Whole control blocks only. The envelope advances one full step per
     * block, so a request that ended mid-block used to give that block's
     * envelope a full step over fewer frames -- envelopes ran slightly fast,
     * by an amount that depended on how the mixer happened to slice its
     * requests. Rounding up makes the output independent of the slicing
     * (the surplus stays in the samplebuffer for the next request, which the
     * WaveformRead contract allows), and it is what lets the RSP backend
     * (rsp_synth.c) render the same bytes: it works in whole blocks.
     *
     * At most M64_MIXER_APPEND frames per append: a larger append could wrap
     * the ring past the samplebuffer's 128-unit margin.
     *
     * bps was set from bits*channels = 32, so one "sample" here is one stereo
     * frame and the pointer is good for n*4 bytes. */
    midi64_player_t *p = a->player;
    /* Not eligible (SoundFont backend, master volume at unity or above): CPU,
     * through the same hand-over as a midi64_set_rsp() switch. */
    bool rsp = want_rsp && m64r_eligible(p);
    if (rsp != a->on_rsp) {
        /* Switch between backends with the voices sounding and no click: the
         * filter and noise states follow the voices. CPU -> RSP: each voice's
         * next run carries its states. RSP -> CPU: wait for the RSP and copy
         * them back. */
        if (rsp) m64_synth_mark_fresh(p->synth);
        else     m64r_handback(p->synth);
        a->on_rsp = rsp;
    }

    int left = (wlen + M64_CTRL_BLOCK - 1) & ~(M64_CTRL_BLOCK - 1);
    while (left > 0) {
        int n = left < M64_MIXER_APPEND ? left : M64_MIXER_APPEND;
        int16_t *dst = (int16_t *)samplebuffer_append(sbuf, n);
        if (!rsp || m64r_render(p, dst, n / M64_CTRL_BLOCK) != 0)
            midi64_player_render(p, dst, n);
        left -= n;
    }
}

void midi64_set_rsp(bool on) {
    if (on) m64r_init();
    want_rsp = on;
}

bool midi64_get_rsp(void) {
    return want_rsp;
}

void midi64_mixer_play(midi64_player_t *p, int ch) {
    if (!p || !p->seq) return;

    m64_attach_t *a = find_attach(p);
    if (!a) {
        for (int i = 0; i < MIDI64_MIXER_MAX_ATTACH; i++) {
            if (!attachments[i].used) { a = &attachments[i]; break; }
        }
    }
    assertf(a != NULL,
            "midi64: no free mixer attachment (max %d); call midi64_mixer_stop() "
            "on a finished player first", MIDI64_MIXER_MAX_ATTACH);

    memset(a, 0, sizeof(*a));
    a->used   = true;
    a->player = p;
    a->ch     = ch;

    a->wave.name      = "midi64";
    a->wave.bits      = 16;
    a->wave.channels  = 2;
    a->wave.frequency = (float)p->samplerate;
    a->wave.len       = WAVEFORM_UNKNOWN_LEN;
    a->wave.loop_len  = 0;
    a->wave.read      = m64_wave_read;
    a->wave.ctx       = a;
    /* Samples may come from the RSP backend's commands: the samplebuffer then
     * routes its own copies through the same queue, after them. Harmless for
     * the CPU backend, so it holds in both modes and a switch needs nothing. */
    a->wave.rsp_written = true;
    if (want_rsp) m64r_init();

    mixer_ch_play(ch, &a->wave);
}

void midi64_mixer_stop(midi64_player_t *p) {
    m64_attach_t *a = find_attach(p);
    if (!a) return;
    mixer_ch_stop(a->ch);
    /* A stereo waveform occupies two mixer channels; mixer_ch_stop() on the
     * first releases the pair. */
    /* Queued RSP chunks still DMA into this player's state mirror: let them
     * land before the caller may close the player and free it. */
    if (a->on_rsp) rspq_highpri_sync();
    a->used = false;
    a->player = NULL;
}

#endif /* N64 */
