// Interactive audio mixing test program with configurable format support.
// Demonstrates real-time voice injection capabilities of the SFX_MXR library.
// Supports hotkey injection of 3 sounds while maintaining looping background.
// 
// Command line format: MXR_TEST [mxr_bits] [mxr_rate] [mxr_ch] [file_bits] [file_rate] [file_ch] [spk]
// - First 3 args configure the SFX_MXR output format.
// - Next 3 args select audio file formats from library.
// - All arguments are optional, defaults to 8-bit 22kHz stereo.
// - Argument "spk" forces the SFX_SPK backend instead of Sound Blaster.
//   Effective mixer format is clamped to 8-bit mono, up to 16kHz.

#include <stdio.h>
#include <stdlib.h>
#include <dos.h>
#include <conio.h>
#include <time.h>
#include <string.h>

#include "sbr.h"
#include "wav.h"
#include "sfx.h"
#include "sfx_mxr.h"

// configuration structure for command line arguments
typedef struct {
    // SFX_MXR configuration
    mxr_bit_depth_t mxr_bit_depth;
    mxr_sampling_rate_t mxr_sample_rate;
    mxr_audio_channels_t mxr_channels;

    // audio file format selection
    int file_bit_depth;
    int file_sample_rate;
    int file_channels;
} config_t;

// global variables for test management
int use_pc_speaker = 0;
wav_t *inject_sounds[3] = {NULL, NULL, NULL};  // hotkey-triggered sounds
wav_t *loop_sound = NULL;                      // continuously looping sound
sfx_mxr_voice_id_t loop_voice_id = SFX_MXR_INVALID_VOICE;

// weapon system variables
unsigned long last_weapon1_time = 0;   // last main weapon fire time
unsigned long last_weapon2_time = 0;   // last bomb throw time
unsigned long bomb_sequence_start = 0; // bomb sequence timing
int bomb_sequence_active = 0;          // bomb sequence state

// volume control variables  
int current_volume_percent = 100;  // initial volume at 100% (compensated for non-linear SB mixer)

// looping sound volume and balance control
int loop_volume = 255;             // loop sound volume (0-255, matching SFX_MXR API)
int loop_balance = 0;              // loop sound balance (-7 to +7, like SFX_TEST.C)
int loop_volume_left = 255;        // calculated left volume
int loop_volume_right = 255;       // calculated right volume

// weapon system constants
#define WEAPON1_COOLDOWN_MS 50   // main weapon cooldown: 300ms
#define WEAPON2_COOLDOWN_MS 2000  // bomb cooldown: 2 seconds
#define BOMB_DELAY_MS 725         // delay between bomb throw and explosion: 0.725s

// configuration and filenames (will be set based on command line arguments)
config_t test_config;
char sfx_files[3][256];  // dynamically generated filenames
char music_file[256];    // dynamically generated music filename

// volume settings for different sound types
// NOTE: Individual voice volumes set to full (255) since we control overall volume via master volume
#define INJECT_VOLUME_LEFT  255    // full individual volume for injected sounds
#define INJECT_VOLUME_RIGHT 255
#define LOOP_VOLUME_LEFT    255    // full individual volume for background loop (was 128)
#define LOOP_VOLUME_RIGHT   255

// utility function to get current time in milliseconds
unsigned long get_time_ms(void) {
    return (unsigned long)(clock() * 1000L / CLOCKS_PER_SEC);
}

// loop sound volume and balance calculation
void calculate_loop_balance(void) {
    // recalculate left/right volumes based on main volume and balance
    if (loop_balance <= 0) {
        // balance is left or center
        loop_volume_left = loop_volume;
        loop_volume_right = loop_volume * (7 + loop_balance) / 7;
    } else {
        // balance is right  
        loop_volume_left = loop_volume * (7 - loop_balance) / 7;
        loop_volume_right = loop_volume;
    }
}

// apply loop sound volume and balance to the active loop voice
void apply_loop_volume(void) {
    unsigned char left_vol, right_vol;

    if (loop_voice_id == SFX_MXR_INVALID_VOICE || !sbr_device.config.is_initialized) {
        return;
    }

    // calculate balanced volumes
    calculate_loop_balance();

    // SFX_MXR now natively uses 0-255 range, so use volume values directly
    left_vol = (unsigned char)loop_volume_left;
    right_vol = (unsigned char)loop_volume_right;

    // apply to the loop voice
    sfx_mxr_set_voice_volume(loop_voice_id, left_vol, right_vol);
}

// volume conversion helper functions
void apply_volume_setting(void) {
    unsigned char volume_level;
    unsigned char mixer_reg;

    // Convert percentage to 0-15 range (Sound Blaster mixer uses 4-bit volume per channel)
    volume_level = (unsigned char)((current_volume_percent * 15) / 100);

    // Pack left and right volumes into single mixer register (left=high nibble, right=low nibble)
    mixer_reg = (volume_level << 4) | volume_level;

    // use hardware mixer registers directly
    sbr_mixer_write(SBR_MIX_MASTER_VOL, mixer_reg);
    sbr_mixer_write(SBR_MIX_DAC_VOL, mixer_reg);
}

// background loop management
void start_background_loop(void) {
    if (!loop_sound || !sbr_device.config.is_initialized) {
        return;
    }

    // stop existing loop if running
    if (loop_voice_id != SFX_MXR_INVALID_VOICE) {
        sfx_mxr_remove_voice(loop_voice_id);
        loop_voice_id = SFX_MXR_INVALID_VOICE;
    }

    // start new file-based looping voice with automatic chunk sizing
    loop_voice_id = sfx_mxr_add_voice_from_file(loop_sound, 
                                                LOOP_VOLUME_LEFT, LOOP_VOLUME_RIGHT);

    if (loop_voice_id != SFX_MXR_INVALID_VOICE) {
        // enable looping for background sound
        sfx_mxr_set_voice_looping(loop_voice_id, 1);

        // apply current volume and balance settings
        apply_loop_volume();
    }
}

void reset_system(void) {
    // stop existing loop if running
    if (loop_voice_id != SFX_MXR_INVALID_VOICE) {
        sfx_mxr_remove_voice(loop_voice_id);
        loop_voice_id = SFX_MXR_INVALID_VOICE;
    }

    // stop all voices
    sfx_mxr_stop_all_voices();

    // reset volume to 100% (compensated for non-linear SB mixer)
    current_volume_percent = 100;
    apply_volume_setting();

    // reset weapon cooldowns and bomb sequence
    last_weapon1_time = 0;
    last_weapon2_time = 0;
    bomb_sequence_active = 0;
    bomb_sequence_start = 0;

    // reset loop volume and balance to defaults
    loop_volume = 255;
    loop_balance = 0;

    // restart background loop
    start_background_loop();
}

// audio mixing system initialization
int initialize_mixing_system(void) {
    sbr_config_t config;
    sfx_mxr_backend_t backend;
    const char *backend_name;

    if (use_pc_speaker) {
        memset(&sbr_device, 0, sizeof(sbr_device));
        sbr_device.config.version = SBR_VERSION_UNKNOWN;
        sbr_device.config.is_initialized = 1;
        sbr_device.sample_rate = test_config.mxr_sample_rate;
        sbr_device.channels = test_config.mxr_channels;
        sbr_device.bits_per_sample = test_config.mxr_bit_depth;
        backend = SFX_MXR_BACKEND_SPK;
        backend_name = "SFX_SPK";

        printf("Using PC speaker for audio mixing.\n");
    } else {
        if (!sbr_detect_device(&config)) {
            printf("Failed to detect Sound Blaster device\n");
            printf("Make sure BLASTER environment variable is set\n");
            printf("Example: SET BLASTER=A220 I7 D1 H5 T6\n");
            return 0;
        }

        if (!sbr_initialize(&config)) {
            printf("Failed to initialize Sound Blaster hardware\n");
            printf("%s\n", get_last_error());
            return 0;
        }

        printf("Using Sound Blaster (or compatible) for audio mixing.\n");
        printf("Sound Blaster configuration:\n");
        printf("  Base port: 0x%03X\n", sbr_device.config.base_port);
        printf("  IRQ: %u\n", sbr_device.config.irq);
        printf("  DMA 8-bit: %u\n", sbr_device.config.dma_8bit);
        if (sbr_device.config.version >= SBR_VERSION_16) {
            printf("  DMA 16-bit: %u\n", sbr_device.config.dma_16bit);
        }
        printf("  DSP Version: %d.%d\n\n", 
               (sbr_get_dsp_version() >> 8) & 0xFF,
               sbr_get_dsp_version() & 0xFF);

        // initialize mixer volumes to a known good state
        if (sbr_device.config.version >= SBR_VERSION_PRO) {
            unsigned char volume_level = (unsigned char)((current_volume_percent * 15) / 100);
            unsigned char mixer_reg = (volume_level << 4) | volume_level;
            sbr_mixer_write(SBR_MIX_MASTER_VOL, mixer_reg);
            sbr_mixer_write(SBR_MIX_DAC_VOL, mixer_reg);
        }

        if (sbr_device.config.version == SBR_VERSION_1) {
            backend = SFX_MXR_BACKEND_SGL;
            backend_name = "SFX_SGL";
        } else {
            backend = SFX_MXR_BACKEND_DBL;
            backend_name = "SFX_DBL";
        }
    }

    // Initialize the software audio mixer against the explicitly selected backend.
    // The caller chooses policy (SPK/SGL/DBL); the mixer then negotiates the
    // effective output format and creates the streaming bridge.
    if (!sfx_mxr_initialize(backend, SFX_BUFFER_4KB, test_config.mxr_bit_depth,
                           test_config.mxr_sample_rate, test_config.mxr_channels, 8)) {
        printf("Failed to initialize unified audio mixing: %s\n", get_last_error());
        sbr_deinitialize();
        return 0;
    }

    // initialize weapon timers so weapons can be fired immediately
    last_weapon1_time = get_time_ms() - WEAPON1_COOLDOWN_MS;
    last_weapon2_time = get_time_ms() - WEAPON2_COOLDOWN_MS;

    return 1;
}

void cleanup_mixing_system(void) {
    if (sbr_device.config.is_initialized) {
        // stop audio mixing
        sfx_mxr_stream_stop();

        // reset mixer to defaults
        if (!use_pc_speaker && sbr_device.config.version >= SBR_VERSION_PRO) {
            sbr_mixer_write(SBR_MIX_MASTER_VOL, 0xFF);
            sbr_mixer_write(SBR_MIX_DAC_VOL, 0xFF);
        }

        // cleanup mixing pool
        sfx_mxr_deinitialize();
        sbr_deinitialize();
    }
}

// test sound loading
int load_test_sounds(void) {
    int i;
    const char *sound_names[] = {"main gun       ", "bomb discharge ", "bomb detonation"};

    // load hotkey injection sounds
    for (i = 0; i < 3; i++) {
        printf("%s -> %s\n", sound_names[i], sfx_files[i]);
        inject_sounds[i] = wav_load_from_file(sfx_files[i]);

        if (!inject_sounds[i]) {
            printf("FAILED: %s\n", get_last_error());
            return 0;
        }
    }

    // load background loop sound
    printf("music           -> %s\n", music_file);
    loop_sound = wav_load_from_file(music_file);

    if (!loop_sound) {
        printf("FAILED: %s\n", get_last_error());
        return 0;
    }

    return 1;
}

void cleanup_test_sounds(void) {
    int i;

    // free hotkey injection sounds
    for (i = 0; i < 3; i++) {
        if (inject_sounds[i]) {
            wav_free(inject_sounds[i]);
            inject_sounds[i] = NULL;
        }
    }

    // free background loop sound
    if (loop_sound) {
        wav_free(loop_sound);
        loop_sound = NULL;
    }
}

// weapon system functions
void fire_main_weapon(void) {
    unsigned long current_time = get_time_ms();
    sfx_mxr_voice_id_t voice_id;

    // check cooldown
    if (current_time - last_weapon1_time < WEAPON1_COOLDOWN_MS) {
        return;
    }

    if (!inject_sounds[0] || !sbr_device.config.is_initialized) {
        return;
    }

    // fire main weapon (first WAV file)
    voice_id = sfx_mxr_add_voice_from_file(inject_sounds[0],
                                           INJECT_VOLUME_LEFT, INJECT_VOLUME_RIGHT);

    if (voice_id != SFX_MXR_INVALID_VOICE) {
        last_weapon1_time = current_time;
    }
}

void throw_bomb(void) {
    unsigned long current_time = get_time_ms();
    sfx_mxr_voice_id_t voice_id;

    // check cooldown
    if (current_time - last_weapon2_time < WEAPON2_COOLDOWN_MS) {
        return;
    }

    if (!inject_sounds[1] || !sbr_device.config.is_initialized) {
        return;
    }

    // start bomb sequence - play throw sound (second WAV file)
    voice_id = sfx_mxr_add_voice_from_file(inject_sounds[1],
                                           INJECT_VOLUME_LEFT, INJECT_VOLUME_RIGHT);

    if (voice_id != SFX_MXR_INVALID_VOICE) {
        last_weapon2_time = current_time;
        bomb_sequence_start = current_time;
        bomb_sequence_active = 1;
    }
}

// bomb sequence handler - checks for delayed explosion
void update_bomb_sequence(void) {
    unsigned long current_time;
    sfx_mxr_voice_id_t voice_id;

    if (!bomb_sequence_active) {
        return;
    }

    current_time = get_time_ms();

    // check if it's time for explosion
    if (current_time - bomb_sequence_start >= BOMB_DELAY_MS) {
        if (!inject_sounds[2] || !sbr_device.config.is_initialized) {
            bomb_sequence_active = 0;
            return;
        }

        // play explosion sound (third WAV file)
        voice_id = sfx_mxr_add_voice_from_file(inject_sounds[2],
                                               INJECT_VOLUME_LEFT, INJECT_VOLUME_RIGHT);

        bomb_sequence_active = 0;
    }
}

// display persistent status line
void show_status_line(void) {
    int active_count;

    if (!sbr_device.config.is_initialized) {
        return;
    }

    active_count = sfx_mxr_get_active_voice_count();

    // calculate current balance values
    calculate_loop_balance();

    // display persistent status line that updates in place
    if (use_pc_speaker) {
        printf("\rnumber of mixed voices: %d/%d", active_count, SFX_MXR_MAX_VOICES);
    } else {
        printf("\rnumber of mixed voices: %d/%d | music volume: %03d | music balance (L/R): %03d/%03d",
            active_count, SFX_MXR_MAX_VOICES,
            loop_volume,
            loop_volume_left, loop_volume_right);
    }
    fflush(stdout);
}

// main interactive test loop
void interactive_test(void) {
    int key;
    int running = 1;
    unsigned long current_time;
    unsigned long last_status_time;

    // Print the static help before playback so console I/O cannot starve the
    // freshly primed DMA slots.
    printf("\nControl keys:\n");
    printf("  1        - fire main weapon\n");
    printf("  2        - throw bomb\n");
    printf("  R        - reset system\n");
    if (!use_pc_speaker) {
        printf("  +/-      - adjust music volume (0-255 range, steps of 16)\n");
        printf("  </>      - adjust music balance left/right\n");
    }
    printf("  ESC      - exit test\n");
    printf("\n");

    // Prepare the first mixed blocks before starting the hardware backend.
    apply_volume_setting();
    start_background_loop();

    // Display initial state while the hardware is still stopped.
    show_status_line();

    // start audio mixing
    if (!sfx_mxr_stream_start()) {
        printf("Failed to start audio mixing\n");
        return;
    }

    sfx_mxr_stream_service();
    last_status_time = get_time_ms();

    // main interactive loop
    while (running) {
        // fill Sound Blaster/PC-speaker output before other foreground work
        sfx_mxr_stream_service();
        if (!sfx_mxr_stream_is_active()) {
            break;
        }

        // update bomb sequence timing
        update_bomb_sequence();

        // keep console I/O independent from the audio service cadence
        current_time = get_time_ms();
        if (current_time - last_status_time >= 100UL) {
            show_status_line();
            sfx_mxr_stream_service();
            last_status_time = current_time;
        }

        // check for keypress (non-blocking)
        if (kbhit()) {
            key = getch();

            switch (key) {
                case '1':
                    fire_main_weapon();
                    break;
                case '2': 
                    throw_bomb();
                    break;


                case 'r':
                case 'R':
                    reset_system();
                    break;
                case '+':
                case '=':
                    // increase loop sound volume  
                    if (loop_volume < 255) {
                        loop_volume += 16;  // increase by 16 for smoother control (255/16 = ~16 steps)
                        if (loop_volume > 255) loop_volume = 255;
                        apply_loop_volume();
                    }
                    break;
                case '-':
                case '_':
                    // decrease loop sound volume
                    if (loop_volume > 0) {
                        loop_volume -= 16;  // decrease by 16 for smoother control (255/16 = ~16 steps)
                        if (loop_volume < 0) loop_volume = 0;
                        apply_loop_volume();
                    }
                    break;
                case ',':
                case '<':
                    // shift loop balance left
                    if (loop_balance > -7) {
                        loop_balance--;
                        apply_loop_volume();
                    }
                    break;
                case '.':
                case '>':
                    // shift loop balance right
                    if (loop_balance < 7) {
                        loop_balance++;
                        apply_loop_volume();
                    }
                    break;
                case 27: // ESC
                    running = 0;
                    break;
                default:
                    break;
            }
        }

        // service interval must remain below the shortest DMA half duration
        delay(1);
    }

    // stop audio mixing
    sfx_mxr_stream_stop();
}


// parse command line arguments and set configuration
void parse_arguments(int argc, char *argv[]) {
    // set defaults (8bit, 22kHz, 2 channels)
    test_config.mxr_bit_depth = SFX_MXR_8BIT;
    test_config.mxr_sample_rate = SFX_MXR_22KHZ;
    test_config.mxr_channels = SFX_MXR_STEREO;
    test_config.file_bit_depth = 8;
    test_config.file_sample_rate = 22;
    test_config.file_channels = 2;

    // parse SFX_MXR configuration arguments (first 3)
    if (argc > 1) {
        int bit_depth = atoi(argv[1]);
        test_config.mxr_bit_depth = (bit_depth == 16) ? SFX_MXR_16BIT : SFX_MXR_8BIT;
    }

    if (argc > 2) {
        int sample_rate = atoi(argv[2]);
        switch (sample_rate) {
            case 8:  test_config.mxr_sample_rate = SFX_MXR_8KHZ; break;
            case 11: test_config.mxr_sample_rate = SFX_MXR_11KHZ; break;
            case 16: test_config.mxr_sample_rate = SFX_MXR_16KHZ; break;
            case 22: test_config.mxr_sample_rate = SFX_MXR_22KHZ; break;
            case 44: test_config.mxr_sample_rate = SFX_MXR_44KHZ; break;
            default: test_config.mxr_sample_rate = SFX_MXR_22KHZ; break;
        }
    }

    if (argc > 3) {
        int channels = atoi(argv[3]);
        test_config.mxr_channels = (channels == 1) ? SFX_MXR_MONO : SFX_MXR_STEREO;
    }

    // parse audio file format arguments (next 3)
    if (argc > 4) {
        test_config.file_bit_depth = atoi(argv[4]);
        if (test_config.file_bit_depth != 8 && test_config.file_bit_depth != 16) {
            test_config.file_bit_depth = 8;
        }
    }

    if (argc > 5) {
        test_config.file_sample_rate = atoi(argv[5]);
        if (test_config.file_sample_rate != 8 && test_config.file_sample_rate != 11 &&
            test_config.file_sample_rate != 16 && test_config.file_sample_rate != 22 &&
            test_config.file_sample_rate != 44) {
            test_config.file_sample_rate = 22;
        }
    }

    if (argc > 6) {
        test_config.file_channels = atoi(argv[6]);
        if (test_config.file_channels != 1 && test_config.file_channels != 2) {
            test_config.file_channels = 2;
        }
    }

    {
        int i;
        for (i = 1; i < argc; ++i) {
            if (stricmp(argv[i], "spk") == 0 || stricmp(argv[i], "SPK") == 0) {
                use_pc_speaker = 1;
            }
        }
    }
}

// generate filenames based on configuration
void generate_filenames(void) {
    const char *channel_suffix = (test_config.file_channels == 1) ? "M" : "S";
    if (use_pc_speaker) {
        sprintf(sfx_files[0], "RES/GSPK.WAV");
    } else {
        sprintf(sfx_files[0], "RES/G%d%d%s.WAV",
            test_config.file_bit_depth, test_config.file_sample_rate, channel_suffix);
    }
    sprintf(sfx_files[1], "RES/BA%d%d%s.WAV",
        test_config.file_bit_depth, test_config.file_sample_rate, channel_suffix);
    sprintf(sfx_files[2], "RES/BB%d%d%s.WAV",
        test_config.file_bit_depth, test_config.file_sample_rate, channel_suffix);
    sprintf(music_file, "RES/%d_%d_%s.WAV",
            test_config.file_bit_depth, test_config.file_sample_rate, channel_suffix);
}

// main program entry point
int main(int argc, char *argv[]) {
    // show usage if requested
    if (argc > 1 && (strcmp(argv[1], "/?") == 0)) {
        printf("Usage: %s [mixer bits] [mixer rate] [mixer channels] [file bits] [file rate] [file channels] [spk]\n\n", argv[0]);
        printf("Mixer configuration (first 3 arguments):\n");
        printf("  mixer bits - bit depth: 8 or 16 (default: 8)\n");
        printf("  mixer rate - sample rate in kHz: 8, 11, 16, 22, or 44 (default: 22)\n");
        printf("  mixer channels    - channels: 1 (mono) or 2 (stereo) (default: 2)\n\n");
        printf("Audio file selection (next 3 arguments):\n");
        printf("  file bits - file bit depth: 8 or 16 (default: 8)\n");
        printf("  file rate - file sample rate in kHz: 8, 11, 16, 22, or 44 (default: 22)\n");
        printf("  file channels - file channels: 1 (mono) or 2 (stereo) (default: 2)\n\n");
        printf("If \"spk\" is specified, the program will use the PC speaker instead of the Sound Blaster.\n");
        printf("Examples:\n");
        printf("  %s                     - use defaults (8bit, 22kHz, stereo)\n", argv[0]);
        printf("  %s 16 44 2 16 44 2 spk - 16-bit 44kHz stereo mixer and files, using PC speaker\n", argv[0]);
        printf("  %s 8 22 1              - 8-bit 22kHz mono mixer, default files\n", argv[0]);
        return 0;
    }
    else {
        printf("Audio mixing test - simulating arcade game sound effects\n");
        printf("(run \"sfx_mxr /?\" for configuration details)\n\n");
    }

    // parse command line arguments
    parse_arguments(argc, argv);

    // generate filenames based on configuration
    generate_filenames();

    // initialize mixing system
    if (!initialize_mixing_system()) {
        printf("Failed to initialize audio mixing system\n");
        return 1;
    }

    // load test sounds
    if (!load_test_sounds()) {
        printf("Failed to load test sounds\n");
        cleanup_mixing_system();
        return 1;
    }

    // run interactive test
    interactive_test();

    // cleanup
    cleanup_test_sounds();
    cleanup_mixing_system();

    return 0;
}
