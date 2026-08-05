/**
 * @file render.c
 * @brief Host-side renderer: MIDI in, WAV out, using the real engine sources.
 *
 * This links the same smf.c/seq.c/synth.c/patches.c the ROM does. Nothing here
 * is a model of the N64 build -- it *is* the N64 build, minus the mixer glue.
 * That is the point: a bug found here is a bug on hardware, and a WAV rendered
 * here should match one rendered on hardware byte for byte.
 *
 *     ./render song.mid out.wav [-r rate] [-s seconds] [-v volume] [--stats]
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "midi64.h"
#include "midi64_internal.h"

/** @brief Monotonic seconds, for the --bench realtime factor. */
static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void put32(FILE *f, uint32_t v) {
    fputc(v & 0xff, f); fputc((v >> 8) & 0xff, f);
    fputc((v >> 16) & 0xff, f); fputc((v >> 24) & 0xff, f);
}
static void put16(FILE *f, uint16_t v) {
    fputc(v & 0xff, f); fputc((v >> 8) & 0xff, f);
}

static void write_wav_header(FILE *f, int rate, uint32_t nframes) {
    uint32_t data_bytes = nframes * 4;         /* stereo, 16-bit */
    fwrite("RIFF", 1, 4, f);  put32(f, 36 + data_bytes);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);  put32(f, 16);
    put16(f, 1);                                /* PCM */
    put16(f, 2);                                /* channels */
    put32(f, (uint32_t)rate);
    put32(f, (uint32_t)rate * 4);               /* byte rate */
    put16(f, 4);                                /* block align */
    put16(f, 16);                               /* bits */
    fwrite("data", 1, 4, f);  put32(f, data_bytes);
}

static const char *errstr(int e) {
    switch (e) {
        case MIDI64_OK:              return "ok";
        case MIDI64_ERR_IO:          return "file could not be read";
        case MIDI64_ERR_FORMAT:      return "not a Standard MIDI File, or malformed";
        case MIDI64_ERR_UNSUPPORTED: return "valid SMF but unsupported (format 2 or SMPTE timing)";
        case MIDI64_ERR_NOMEM:       return "out of memory";
        default:                     return "unknown error";
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
            "usage: %s in.mid out.wav [-r rate] [-s seconds] [-v vol] [--stats]\n"
            "  -r rate     output sample rate (default 22050)\n"
            "  -s seconds  render length; default is the song's own duration\n"
            "  -v vol      master volume, 32768 = unity (default: the library's)\n"
            "  --stats     report peak level and voice usage on stderr\n"
            "  --bench     report init cost and realtime factor\n"
            "  --reinit N  open N players in a row to exercise the wavetable cache\n"
            "  --bank F    render through a .bank64 instead of the procedural synth\n",
            argv[0]);
        return 2;
    }

    const char *in = argv[1], *out = argv[2];
    int rate = 22050;
    double seconds = -1;
    /* 0 means "whatever the library's default is". Carrying a copy of that
     * number here is how the first master-volume measurement got taken against
     * a value the library had already stopped using. */
    int volume = 0;
    int stats = 0;
    int bench = 0;
    int reinit = 0;
    const char *bank = NULL;
    double t_init = 0, t_render = 0;

    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-r") && i + 1 < argc)      rate = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "-v") && i + 1 < argc) volume = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stats"))            stats = 1;
        else if (!strcmp(argv[i], "--bench"))            bench = 1;
        else if (!strcmp(argv[i], "--bank") && i + 1 < argc)   bank = argv[++i];
        else if (!strcmp(argv[i], "--reinit") && i + 1 < argc) reinit = atoi(argv[++i]);
        else { fprintf(stderr, "unknown option: %s\n", argv[i]); return 2; }
    }

    midi64_song_t song;
    int err = midi64_song_load(&song, in);
    if (err != MIDI64_OK) {
        fprintf(stderr, "%s: %s\n", in, errstr(err));
        return 1;
    }

    char title[64];
    midi64_song_title(&song, title, sizeof(title));
    uint32_t dur_ms = midi64_song_duration_ms(&song);

    if (seconds < 0) {
        /* Two extra seconds so release tails are captured rather than chopped,
         * which otherwise looks like a bug in the envelope code. */
        seconds = dur_ms / 1000.0 + 2.0;
    }

    midi64_config_t cfg = {
        .synth = bank ? MIDI64_SYNTH_BANK : MIDI64_SYNTH_PROCEDURAL,
        .bank_path = bank,
        .loop = false,
        .master_volume = volume,
    };

    /* --reinit measures the wavetable cache: the first player at a given rate
     * builds ~90 KB of tables, every later one should get them for free. If the
     * second number is not far smaller than the first, the sharing in
     * build_wavetables() is not working and every song change on hardware pays
     * a table rebuild. */
    if (reinit > 1) {
        /* The repeats are timed as an aggregate, not individually.
         *
         * Timing one cached init and dividing stopped working once the cache
         * got fast enough: a single repeat now costs under 0.5 us, which
         * rounded to exactly zero and made the ratio divide by zero. The test
         * then reported "0x cheaper" and failed -- for the thing it measures
         * having become too fast to measure. Summing them keeps the quantity
         * well above clock resolution however fast one of them gets. */
        double first = 0, rest = 0;
        for (int i = 0; i < reinit; i++) {
            midi64_player_t tmp;
            double a = now_sec();
            int e = midi64_player_init(&tmp, &song, rate, &cfg);
            double b = now_sec() - a;
            if (e != MIDI64_OK) { fprintf(stderr, "reinit %d: %s\n", i, errstr(e)); break; }
            if (i == 0) first = b; else rest += b;
            midi64_player_close(&tmp);
        }
        double avg = reinit > 1 ? rest / (reinit - 1) : 0;
        printf("%-40s reinit x%d: first %.2f ms, repeats avg %.4f ms (%.0fx cheaper)\n",
               in, reinit, first * 1000, avg * 1000, avg > 0 ? first / avg : 999999.0);
        midi64_song_close(&song);
        return 0;
    }

    midi64_player_t player;
    /* Init is timed separately because it is dominated by wavetable generation,
     * which is a one-time cost paid per player and says nothing about whether
     * playback keeps up. Conflating the two hides both. */
    double t0 = now_sec();
    err = midi64_player_init(&player, &song, rate, &cfg);
    t_init = now_sec() - t0;
    if (err != MIDI64_OK) {
        fprintf(stderr, "%s: player init: %s\n", in, errstr(err));
        midi64_song_close(&song);
        return 1;
    }

    FILE *f = fopen(out, "wb");
    if (!f) {
        fprintf(stderr, "%s: cannot write\n", out);
        midi64_player_close(&player);
        midi64_song_close(&song);
        return 1;
    }

    uint32_t total = (uint32_t)(seconds * rate);
    write_wav_header(f, rate, total);

    enum { CHUNK = 1024 };
    int16_t buf[CHUNK * 2];
    int32_t peak = 0;
    int max_voices = 0;
    long clipped = 0;

    for (uint32_t done = 0; done < total; ) {
        uint32_t n = total - done;
        if (n > CHUNK) n = CHUNK;
        double r0 = now_sec();
        midi64_player_render(&player, buf, (int)n);
        t_render += now_sec() - r0;

        if (stats) {
            int v = midi64_player_active_voices(&player);
            if (v > max_voices) max_voices = v;
            for (uint32_t i = 0; i < n * 2; i++) {
                int32_t a = buf[i] < 0 ? -buf[i] : buf[i];
                if (a > peak) peak = a;
                if (a >= 32767) clipped++;
            }
        }

        fwrite(buf, sizeof(int16_t), n * 2, f);
        done += n;
    }

    fclose(f);

    printf("%-40s %-28s %2u.%03us  %5d Hz",
           in, title[0] ? title : "(untitled)",
           dur_ms / 1000, dur_ms % 1000, rate);
    if (stats) {
        /* The final voice count is the stuck-note check. The render runs two
         * seconds past the song's end, which is longer than the longest release
         * in the patch table, so anything still sounding is a note whose
         * note-off never arrived or never matched. */
        printf("  peak %5d (%3d%%)  voices %2d/%d  clipped %ld  stuck %d%s",
               peak, peak * 100 / 32767, max_voices, MIDI64_MAX_VOICES, clipped,
               midi64_player_active_voices(&player),
               midi64_player_done(&player) ? "" : "  NOT-DONE");
    }
    if (bench) {
        double audio_sec = (double)total / rate;
        printf("\n  init %.1f ms (wavetables)   render %.3f s of CPU for %.1f s of "
               "audio = %.0fx realtime on this host",
               t_init * 1000.0, t_render, audio_sec,
               t_render > 0 ? audio_sec / t_render : 0.0);
    }
    printf("\n");

    midi64_player_close(&player);
    midi64_song_close(&song);
    return 0;
}
