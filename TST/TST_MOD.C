// minimal command-line MOD player
// demonstrates loading a ProTracker module and streaming it to Sound Blaster
//
// The part of this file worth studying is the shape of the playback loop.
// mod_plr_service() must be called more often than one DMA half takes to play,
// so it runs first on every pass and everything else, status printing and
// keyboard handling, spends whatever is left of that deadline. Missing the
// deadline is not recoverable: the stream stops and playback ends with an
// error, so a loop that printed first would simply fail on a slow machine.
//
// Setup order matters too, and teardown reverses it. Sound Blaster and XMS must
// both be live before the player initializes and must outlive it. XMS is only
// initialized here when nothing else already did, so this program never tears
// down a driver its host was relying on.
//
// Usage:
//    TST_MOD SONG.MOD [-r rate] [-mono|-stereo] [-8|-16] [-loop] [-buffer n]
//
// Controls:
//    Space  pause and resume
//    R      restart from the beginning
//    +/-    master volume
//    Esc    quit

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <conio.h>
#include <time.h>

#include "../cmn/cmn.h"
#include "../mem/xms.h"
#include "../snd/sbr.h"
#include "../snd/mod_plr.h"

// milliseconds since program start, used only to throttle the status line
static unsigned long _milliseconds(void) {
    return ((unsigned long)clock() * 1000UL) / CLOCKS_PER_SEC;
}

// list the accepted command line options
static void _usage(const char *program) {
    printf("Usage: %s file.mod [options]\n", program);
    printf("Options:\n");
    printf("  -r rate    requested output rate (default 11025 Hz)\n");
    printf("  -mono      mono output\n");
    printf("  -stereo    stereo output\n");
    printf("  -8         unsigned 8-bit PCM\n");
    printf("  -16        signed 16-bit PCM (SB16 only)\n");
    printf("  -loop      loop from the module restart position\n");
    printf("  -buffer n  DMA buffer size in KiB: 4, 8, or 16\n");
}

// parse an output rate, accepting only a whole number that fits the player
//
// The end pointer is checked so trailing characters are rejected rather than
// silently ignored, which is what strtoul would otherwise do with "44100x".
static int _parse_rate(const char *text, unsigned int *rate) {
    char *end;
    unsigned long value;

    value = strtoul(text, &end, 10);
    if (!text[0] || *end != '\0' || value == 0 || value > 65535UL) {
        return 0;
    }
    *rate = (unsigned int)value;
    return 1;
}

// map a size in KiB onto one of the ring sizes the streaming backend defines,
// so an arbitrary number never reaches the DMA allocator
static int _parse_buffer_size(const char *text,
                              sfx_buffer_size_t *buffer_size) {
    if (!strcmp(text, "4")) {
        *buffer_size = SFX_BUFFER_4KB;
    } else if (!strcmp(text, "8")) {
        *buffer_size = SFX_BUFFER_8KB;
    } else if (!strcmp(text, "16")) {
        *buffer_size = SFX_BUFFER_16KB;
    } else {
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    sbr_config_t sb_config;
    mod_plr_config_t config;
    mod_plr_t player;
    mod_plr_info_t info;
    mod_plr_status_t status;
    sfx_stream_result_t result;
    unsigned long last_status;
    unsigned char volume;
    int xms_owned;
    int exit_code;
    int i;
    int rate_set;
    int channels_set;
    int bits_set;
    int buffer_set;

    if (argc < 2) {
        _usage(argv[0]);
        return 1;
    }
    // the player expects zeroed handle storage from its caller
    memset(&player, 0, sizeof(player));

    // Baseline for SB16-class hardware, narrowed for older devices further down.
    // Every field has to be set, because a partially filled configuration is
    // rejected rather than completed for us.
    config.sample_rate = 11025;
    config.bits_per_sample = 8;
    config.channels = 2;
    config.buffer_size = SFX_BUFFER_16KB;
    config.loop_song = 0;
    config.initial_volume = 255;

    // each flag records that the user chose a value explicitly, so the
    // hardware-specific defaults applied further down only fill in what was
    // left unspecified rather than overriding a deliberate choice
    rate_set = 0;
    channels_set = 0;
    bits_set = 0;
    buffer_set = 0;

    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-r")) {
            if (i + 1 >= argc ||
                !_parse_rate(argv[++i], &config.sample_rate)) {
                printf("Invalid output rate\n");
                return 1;
            }
            rate_set = 1;
        } else if (!strcmp(argv[i], "-mono")) {
            config.channels = 1;
            channels_set = 1;
        } else if (!strcmp(argv[i], "-stereo")) {
            config.channels = 2;
            channels_set = 1;
        } else if (!strcmp(argv[i], "-8")) {
            config.bits_per_sample = 8;
            bits_set = 1;
        } else if (!strcmp(argv[i], "-16")) {
            config.bits_per_sample = 16;
            bits_set = 1;
        } else if (!strcmp(argv[i], "-loop")) {
            config.loop_song = 1;
        } else if (!strcmp(argv[i], "-buffer")) {
            if (i + 1 >= argc ||
                !_parse_buffer_size(argv[++i], &config.buffer_size)) {
                printf("Invalid DMA buffer size\n");
                return 1;
            }
            buffer_set = 1;
        } else {
            printf("Unknown option: %s\n", argv[i]);
            _usage(argv[0]);
            return 1;
        }
    }

    // read the hardware configuration before deciding on an output format
    if (!sbr_detect_device(&sb_config)) {
        printf("Sound Blaster detection failed: %s\n", get_last_error());
        return 1;
    }

    // Conservative legacy defaults leave enough foreground time for DBL
    // refill and recovery on early auto-init-capable DSPs. Pro-class cards get
    // stereo because they support it; earlier ones stay mono to halve the
    // mixing work per second.
    if (sb_config.version < SBR_VERSION_16) {
        if (!rate_set) config.sample_rate = 11025;
        if (!bits_set) config.bits_per_sample = 8;
        if (!buffer_set) config.buffer_size = SFX_BUFFER_8KB;
        if (!channels_set) {
            config.channels =
                (sb_config.version == SBR_VERSION_PRO ||
                 sb_config.version == SBR_VERSION_PRO_2) ? 2 : 1;
        }
    }

    if (!sbr_initialize(&sb_config)) {
        printf("Sound Blaster initialization failed: %s\n",
               get_last_error());
        return 1;
    }
    // The module lives in extended memory, so XMS has to be up first. Ownership
    // is tracked because another part of a host application may already have
    // initialized it, and in that case shutting it down here would not be ours
    // to do.
    xms_owned = 0;
    if (!xms_is_driver_present()) {
        if (!xms_initialize()) {
            printf("XMS initialization failed: %s\n", get_last_error());
            sbr_deinitialize();
            return 1;
        }
        xms_owned = 1;
    }
    // loads the module and attaches the streaming backend, but starts no audio
    if (!mod_plr_initialize(&player, argv[1], &config)) {
        printf("MOD initialization failed: %s\n", get_last_error());
        sbr_deinitialize();
        if (xms_owned) xms_deinitialize();
        return 1;
    }

    // Report what was loaded and what the hardware settled on. The requested and
    // effective rates differ on pre-SB16 cards, which is worth seeing.
    mod_plr_get_info(&player, &info);
    printf("MOD: %s\n", info.title[0] ? info.title : "(untitled)");
    printf("Format: %.4s, %u channels, %u orders, %u patterns\n",
           info.signature, (unsigned int)info.module_channels,
           (unsigned int)info.song_length,
           (unsigned int)info.pattern_count);
    printf("Storage: %lu-byte XMS image, %lu-byte pattern buffer\n",
           info.xms_image_bytes, info.pattern_buffer_bytes);
    printf("Shared XMS cache: %u-byte windows, %u slots\n",
           info.cache_window_size,
           (unsigned int)info.cache_slot_count);
    printf("Output: %u Hz requested, %u Hz effective, %u-bit %s, DBL\n",
           info.requested_rate, info.effective_rate,
           (unsigned int)info.output_bits,
           info.output_channels == 2 ? "stereo" : "mono");
    printf("Controls: Space pause/resume, R restart, +/- volume, Esc quit\n\n");

    // play() reports nothing directly, so its outcome is queried. Not playing is
    // only an error when the song did not simply finish on the spot, which a
    // module with no rows to play would do.
    mod_plr_play(&player);
    if (!mod_plr_is_playing(&player)) {
        mod_plr_get_status(&player, &status);
        if (!status.finished) {
            printf("MOD playback failed: %s\n", get_last_error());
            mod_plr_deinitialize(&player);
            sbr_deinitialize();
            if (xms_owned) xms_deinitialize();
            return 1;
        }
    }

    // track volume locally so the display has something to show without
    // querying the player on every pass
    volume = mod_plr_get_volume(&player);
    last_status = 0;
    exit_code = 0;
    result = SFX_STREAM_STEP_OK;
    while (result == SFX_STREAM_STEP_OK) {
        unsigned long now;

        // Service first. Console work consumes the remaining DMA deadline.
        result = mod_plr_service(&player);
        if (result != SFX_STREAM_STEP_OK) {
            break;
        }

        // Redraw a few times a second at most. Writing to the console is slow
        // enough that doing it every pass would eat into the refill deadline.
        now = _milliseconds();
        if (now - last_status >= 250UL) {
            mod_plr_get_status(&player, &status);
            printf("\rord %3u pat %3u row %02u tick %u/%u bpm %3u "
                   "vol %3u%s",
                   (unsigned int)status.order,
                   (unsigned int)status.pattern,
                   (unsigned int)status.row,
                   (unsigned int)status.tick,
                   (unsigned int)status.speed,
                   (unsigned int)status.bpm,
                   (unsigned int)volume,
                   status.paused ? " [paused] " : "          ");
            fflush(stdout);
            last_status = now;
        }

        // only poll the keyboard, never wait on it, because blocking here would
        // stop servicing and drain the ring
        if (kbhit()) {
            int key;

            key = getch();
            if (key == 27 || key == 'q' || key == 'Q') {
                break;
            } else if (key == ' ') {
                // Pause and resume also report nothing directly, so the state is
                // read back. Pause needs SB16 hardware and quietly does nothing
                // on anything older.
                if (mod_plr_is_paused(&player)) {
                    mod_plr_resume(&player);
                    if (mod_plr_is_paused(&player)) {
                        printf("\nResume failed: %s\n", get_last_error());
                    }
                } else {
                    mod_plr_pause(&player);
                    if (!mod_plr_is_paused(&player)) {
                        printf("\nPause unavailable: %s\n", get_last_error());
                    }
                }
            } else if (key == 'r' || key == 'R') {
                // stop before play, so the song restarts from a clean position
                // rather than from wherever it had reached
                mod_plr_stop(&player);
                mod_plr_play(&player);
                if (!mod_plr_is_playing(&player)) {
                    mod_plr_get_status(&player, &status);
                    if (!status.finished) {
                        printf("\nRestart failed: %s\n", get_last_error());
                        exit_code = 1;
                        break;
                    }
                }
            } else if (key == '+' || key == '=') {
                // step by 16 and saturate, so repeated presses cannot wrap
                // around from full volume back to silence
                if (volume <= 239) volume += 16;
                else volume = 255;
                mod_plr_set_volume(&player, volume);
                // read back what the player actually accepted
                volume = mod_plr_get_volume(&player);
            } else if (key == '-' || key == '_') {
                if (volume >= 16) volume -= 16;
                else volume = 0;
                mod_plr_set_volume(&player, volume);
                volume = mod_plr_get_volume(&player);
            }
        }
    }

    // three ways out, and they are worth distinguishing: the stream failed, the
    // song reached its end, or the loop was left early by a keypress
    if (result == SFX_STREAM_STEP_ERROR) {
        printf("\nPlayback error: %s\n", get_last_error());
        exit_code = 1;
    } else if (result == SFX_STREAM_STEP_EOF) {
        printf("\nPlayback complete.\n");
    } else {
        printf("\nPlayback stopped.\n");
    }

    // Tear down in the reverse of the setup order. The player detaches from the
    // hardware first, then the Sound Blaster, and XMS last and only if this
    // program was the one that started it.
    mod_plr_deinitialize(&player);
    sbr_deinitialize();
    if (xms_owned) xms_deinitialize();
    return exit_code;
}
