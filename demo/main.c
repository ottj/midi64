/**
 * @file main.c
 * @brief midi64 demo ROM: cycle through the songs in the DFS and play them.
 *
 * The display is a text console on purpose. This ROM exists to prove the audio
 * path works on hardware and to report what it costs, not to look like
 * anything; every pixel of chrome would be pixels whose cost gets mixed into
 * the CPU measurement the ROM is here to take.
 *
 * Controls:
 *   D-pad up/down   select song
 *   A               play selected song
 *   B               stop
 *   Start           pause / resume
 *   L / R           master volume down / up
 *   Z               switch synth: procedural <-> sampled bank
 *
 * SPDX-License-Identifier: MIT
 */

#include <libdragon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "midi64.h"

#define SAMPLERATE     22050   /* see docs/PERF.md for why not 44100 */
#define AUDIO_BUFFERS  4
#define MIXER_CHANNELS 4
#define MUSIC_CHANNEL  0       /* stereo: occupies channels 0 and 1 */

#define MAX_SONGS 64

/* DFS names can be up to 255 bytes, so the path buffer is sized to hold
 * "rom:/" plus a full-length one. The display name is deliberately shorter --
 * it is truncated for the console either way. */
static char  song_paths[MAX_SONGS][256 + 8];
static char  song_names[MAX_SONGS][48];
static int   num_songs = 0;

static midi64_song_t   song;
static midi64_player_t player;
static bool song_open = false;

/* Which synth the next play_song() will use. Switching re-opens the current
 * song, because a player owns its backend for its whole life -- swapping mid
 * playback would mean rebuilding every sounding voice from a different source. */
static bool use_bank = false;
static bool bank_available = false;

/** @brief Time spent inside mixer_try_play(), summed over a wall-clock window.
 *
 * That call is where midi64_player_render() actually runs, so this is the
 * engine's cost and nothing else. It is reported as a share of elapsed time
 * rather than per call, because most calls do nothing -- the mixer only
 * synthesises when an audio buffer has drained. */
static uint64_t mix_ticks_total = 0;
static uint32_t mix_frames = 0;
static uint32_t mix_ticks_peak = 0;
static uint32_t stat_start = 0;

static void scan_songs(void) {
    dir_t d;
    int err = dir_findfirst("rom:/", &d);
    while (err == 0 && num_songs < MAX_SONGS) {
        size_t n = strlen(d.d_name);
        if (n > 4 && strcasecmp(d.d_name + n - 4, ".mid") == 0) {
            /* snprintf rather than strncpy: it always terminates, and it does
             * not make the compiler prove the source fits. */
            snprintf(song_paths[num_songs], sizeof(song_paths[0]), "rom:/%s", d.d_name);

            /* Prefer the file name over the sequence-name meta event: most
             * files in the wild have no sequence name at all, and the ones that
             * do often name the first instrument instead. */
            snprintf(song_names[num_songs], sizeof(song_names[0]), "%s", d.d_name);
            char *dot = strrchr(song_names[num_songs], '.');
            if (dot) *dot = '\0';

            num_songs++;
        }
        err = dir_findnext("rom:/", &d);
    }
}

static void stop_song(void) {
    if (!song_open) return;
    midi64_mixer_stop(&player);
    midi64_player_close(&player);
    midi64_song_close(&song);
    song_open = false;
}

static const char *play_song(int idx);
static const char *play_song(int idx) {
    stop_song();

    int err = midi64_song_load(&song, song_paths[idx]);
    if (err != MIDI64_OK) return "load failed";

    midi64_config_t cfg = {
        .synth = use_bank ? MIDI64_SYNTH_BANK : MIDI64_SYNTH_PROCEDURAL,
        .bank_path = use_bank ? "rom:/bank.bank64" : NULL,
        .loop = true,
        .master_volume = 0,      /* 0 selects the library default */
    };

    err = midi64_player_init(&player, &song, SAMPLERATE, &cfg);
    if (err != MIDI64_OK) {
        midi64_song_close(&song);
        /* Fall back rather than go silent: a missing or bad bank should cost
         * the timbre, not the music. */
        if (use_bank) { use_bank = false; return play_song(idx); }
        return "player init failed";
    }

    song_open = true;
    mix_ticks_total = 0;
    mix_frames = mix_ticks_peak = 0;
    stat_start = get_ticks();
    midi64_mixer_play(&player, MUSIC_CHANNEL);
    return NULL;
}

int main(void) {
    joypad_init();
    console_init();
    console_set_render_mode(RENDER_MANUAL);

    dfs_init(DFS_DEFAULT_LOCATION);

    audio_init(SAMPLERATE, AUDIO_BUFFERS);
    mixer_init(MIXER_CHANNELS);

    scan_songs();

    /* Probe for a bank once, so the UI can say whether Z will do anything. */
    {
        FILE *bf = fopen("rom:/bank.bank64", "rb");
        if (bf) { bank_available = true; fclose(bf); }
    }

    /* Build the oscillator tables here rather than letting the first
     * midi64_player_init() do it. Otherwise the whole ~90 KB build lands on the
     * frame where the user pressed A, which on hardware is a visible stall.
     * This is the pattern to copy into a real project: do it behind whatever
     * loading screen you already have. */
    console_clear();
    printf("\n\n    midi64 -- building oscillator tables...\n");
    console_render();
    uint32_t prep0 = get_ticks();
    midi64_synth_prepare(SAMPLERATE);
    uint32_t prep_ms = (uint32_t)TIMER_MICROS(get_ticks() - prep0) / 1000;

    int sel = 0;
    int volume = 16384;
    const char *status = num_songs ? "ready" : "no .mid files in rom:/";
    bool paused = false;

    /* The console redraws at UI_HZ, not once per loop.
     *
     * console_render() software-draws the entire 640x240 text screen and then
     * blocks in display_get() waiting for a buffer. Doing that every iteration,
     * on top of a mixer_try_play() that can cost half a frame, made frames land
     * at an irregular rate -- which looks exactly like a double-buffering bug
     * and is not one. The mixer has to be pumped as often as possible; the
     * display does not need to move faster than the eye. */
    #define UI_HZ 10
    uint32_t next_ui = 0;
    bool dirty = true;

    while (1) {
        joypad_poll();
        joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);

        /* Pump the mixer first and every single iteration. Everything below is
         * throttled; this is not. */
        uint32_t t0 = get_ticks();
        mixer_try_play();
        uint32_t dt = get_ticks() - t0;

        mix_ticks_total += dt;
        mix_frames++;
        if (dt > mix_ticks_peak) mix_ticks_peak = dt;
        /* The stat window is closed below on elapsed time, not on a call count:
         * how many times this loop spun says nothing about how long it took. */

        if (num_songs > 0) {
            /* Any input redraws immediately, so the UI still feels instant
             * despite the 10 Hz refresh. */
            if (pressed.d_up || pressed.d_down || pressed.a || pressed.b ||
                pressed.start || pressed.l || pressed.r || pressed.z) dirty = true;

            if (pressed.d_up)   sel = (sel - 1 + num_songs) % num_songs;
            if (pressed.d_down) sel = (sel + 1) % num_songs;
            if (pressed.a) {
                const char *err = play_song(sel);
                status = err ? err : "playing";
                paused = false;
            }
            if (pressed.b) { stop_song(); status = "stopped"; }
            if (pressed.start && song_open) {
                paused = !paused;
                midi64_player_set_paused(&player, paused);
                status = paused ? "paused" : "playing";
            }
            if (pressed.z && bank_available) {
                use_bank = !use_bank;
                if (song_open) { play_song(sel); status = "playing"; paused = false; }
                dirty = true;
            }
            if (pressed.l || pressed.r) {
                volume += pressed.r ? 2048 : -2048;
                if (volume < 0) volume = 0;
                if (volume > 32768) volume = 32768;
                if (song_open) midi64_player_set_volume(&player, volume);
            }
        }

        /* TICKS_BEFORE, not `<`. get_ticks() is a 32-bit counter at 46.875 MHz
         * and wraps every 91 seconds; a plain comparison stalls the UI for one
         * whole wrap period every time it happens. */
        uint32_t now = get_ticks();
        if (!dirty && TICKS_BEFORE(now, next_ui)) continue;
        next_ui = now + TICKS_PER_SECOND / UI_HZ;
        dirty = false;

        console_clear();
        printf("midi64 demo -- %d songs, %d Hz, tables built in %lu ms\n",
               num_songs, SAMPLERATE, (unsigned long)prep_ms);
        printf("dpad select  A play  B stop  Start pause  L/R vol  Z synth\n");
        printf("synth: %-10s %s\n\n",
               use_bank ? "SAMPLED" : "procedural",
               bank_available ? "" : "(no rom:/bank.bank64 -- Z disabled)");

        /* A window around the selection rather than the whole list: the console
         * is 25 lines and the corpus is 28 songs. */
        int first = sel - 6;
        if (first < 0) first = 0;
        int last = first + 13;
        if (last > num_songs) { last = num_songs; first = last - 13 < 0 ? 0 : last - 13; }
        for (int i = first; i < last; i++)
            printf("%c %.44s\n", i == sel ? '>' : ' ', song_names[i]);

        printf("\n%s", status);
        if (song_open) {
            uint32_t ms = midi64_player_position_ms(&player);
            printf("  %lu:%02lu  voices %d/%d  vol %d%%",
                   (unsigned long)(ms / 60000), (unsigned long)((ms / 1000) % 60),
                   midi64_player_active_voices(&player), MIDI64_MAX_VOICES,
                   volume * 100 / 32768);
        }
        printf("\n");

        if (mix_frames > 0) {
            /* Cost is reported per second of wall clock, not per call.
             *
             * "% of a 60 Hz frame" was the wrong unit: mixer_try_play() only
             * does work when an audio buffer has actually drained, so most
             * calls return immediately and the figure moved with how fast this
             * loop happened to spin. Summed ticks over elapsed time is the
             * thing that matters -- what fraction of the CPU is audio.
             *
             * TICKS_PER_SECOND is the 46.875 MHz COP0 count rate. Approaching
             * 100% means the engine cannot keep up and audio will stutter. */
            uint32_t elapsed = (uint32_t)TICKS_DISTANCE(stat_start, now);
            if (elapsed > TICKS_PER_SECOND / 4) {
                uint32_t pct  = (uint32_t)(mix_ticks_total * 1000 / elapsed);
                printf("cpu: %lu.%01lu%% of wall clock is audio   (peak burst "
                       "%lu.%01lu%% of a 60Hz frame)\n",
                       (unsigned long)(pct / 10), (unsigned long)(pct % 10),
                       (unsigned long)(mix_ticks_peak * 100 / (TICKS_PER_SECOND / 60)),
                       (unsigned long)((mix_ticks_peak * 1000 / (TICKS_PER_SECOND / 60)) % 10));
            }
            /* Restart the window periodically so the number tracks the current
             * song rather than everything since boot. */
            if (elapsed > TICKS_PER_SECOND * 5) {
                stat_start = now; mix_ticks_total = 0; mix_ticks_peak = 0; mix_frames = 0;
            }
        }

        console_render();
    }
}
