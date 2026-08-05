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

/** @brief Rolling average of the time mixer_try_play() spends per frame.
 *
 * That call is where midi64_player_render() actually runs, so this is the
 * engine's cost and nothing else. Reported as a percentage of a 60 Hz frame,
 * because "3.4 ms" means less to a caller than "20% of your frame budget". */
static uint64_t mix_ticks_total = 0;
static uint32_t mix_frames = 0;
static uint32_t mix_ticks_peak = 0;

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

static const char *play_song(int idx) {
    stop_song();

    int err = midi64_song_load(&song, song_paths[idx]);
    if (err != MIDI64_OK) return "load failed";

    midi64_config_t cfg = {
        .synth = MIDI64_SYNTH_PROCEDURAL,
        .bank_path = NULL,
        .loop = true,
        .master_volume = 0,      /* 0 selects the library default */
    };

    err = midi64_player_init(&player, &song, SAMPLERATE, &cfg);
    if (err != MIDI64_OK) {
        midi64_song_close(&song);
        return "player init failed";
    }

    song_open = true;
    mix_ticks_total = mix_frames = mix_ticks_peak = 0;
    midi64_mixer_play(&player, MUSIC_CHANNEL);
    return NULL;
}

int main(void) {
    joypad_init();
    console_init();
    console_set_render_mode(RENDER_MANUAL);

    dfs_init(DFS_DEFAULT_LOCATION);

    /* Wavetable generation happens inside midi64_player_init(), not here, so
     * time it around the first song rather than at boot. */
    audio_init(SAMPLERATE, AUDIO_BUFFERS);
    mixer_init(MIXER_CHANNELS);

    scan_songs();

    int sel = 0;
    int volume = 16384;
    const char *status = num_songs ? "ready" : "no .mid files in rom:/";
    bool paused = false;

    while (1) {
        joypad_poll();
        joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);

        if (num_songs > 0) {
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
            if (pressed.l || pressed.r) {
                volume += pressed.r ? 2048 : -2048;
                if (volume < 0) volume = 0;
                if (volume > 32768) volume = 32768;
                if (song_open) midi64_player_set_volume(&player, volume);
            }
        }

        console_clear();
        printf("midi64 demo -- %d songs, %d Hz\n", num_songs, SAMPLERATE);
        printf("dpad select   A play   B stop   Start pause   L/R volume\n\n");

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
            /* TICKS_PER_SECOND is the 46.875 MHz COP0 count rate. A 60 Hz frame
             * is TICKS_PER_SECOND/60 ticks; anything approaching 100% here
             * means the engine cannot keep up and audio will stutter. */
            uint32_t frame_ticks = TICKS_PER_SECOND / 60;
            uint32_t avg = (uint32_t)(mix_ticks_total / mix_frames);
            printf("mix cost: avg %lu.%01lu%%  peak %lu.%01lu%% of a 60Hz frame\n",
                   (unsigned long)(avg * 100 / frame_ticks),
                   (unsigned long)((avg * 1000 / frame_ticks) % 10),
                   (unsigned long)(mix_ticks_peak * 100 / frame_ticks),
                   (unsigned long)((mix_ticks_peak * 1000 / frame_ticks) % 10));
        }

        console_render();

        /* Pump the mixer, timing only that call. mixer_try_play() renders one
         * audio buffer if one is free, which is where the synth actually runs. */
        uint32_t t0 = get_ticks();
        mixer_try_play();
        uint32_t dt = get_ticks() - t0;

        mix_ticks_total += dt;
        mix_frames++;
        if (dt > mix_ticks_peak) mix_ticks_peak = dt;
        /* Reset the average periodically so it tracks the current song rather
         * than everything since boot. */
        if (mix_frames >= 600) { mix_frames = 1; mix_ticks_total = dt; }
    }
}
