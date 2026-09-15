// test SFX functions and capabilites
//
// 1. error handling & diagnostics
//    - BLASTER environment variable validation
//    - hardware detection and initialization error reporting
//    - WAV file loading and format validation
//    - DMA and interrupt setup error diagnosis
//    - detailed hardware configuration display
//
// 2. audio format support
//    - 8-bit and 16-bit sample depths
//    - mono and stereo channel configurations
//    - multiple sample rates (8kHz - 44.1kHz)
//    - WAV file format validation and loading
//    - real-time format adaptation to hardware capabilities
//
// 3. single-buffer streaming (SFX_SGL)
//    - single-cycle DMA with interrupt-driven chunk loading
//    - manual buffer management and timing control
//    - hardware-specific optimizations (SB Pro ping-pong, SB16 commands)
//    - performance measurement and duration validation
//
// 4. double-buffer streaming (SFX_DBL) 
//    - auto-initialize DMA with seamless buffer switching
//    - automatic buffer half management
//    - simplified streaming with sfx_dbl_stream_all() wrapper
//    - performance comparison against single-buffer method
//
// 5. interactive playback controls
//    - real-time pause/resume (SB16+ only)
//    - master volume control (+/- keys)
//    - stereo balance adjustment (</> keys for SB Pro+ stereo audio)
//    - live status display with volume and playback state
//    - looping playback for extended testing
//
// usage:
// SFX_TEST.EXE <wav_file>
// example: SFX_TEST.EXE test.wav

#include <stdio.h>
#include <stdlib.h>
#include <conio.h>
#include <dos.h>
#include <time.h>

#include "wav.h"
#include "sbr.h"
#include "sfx.h"

#include "sfx_sgl.h"
#include "sfx_dbl.h"
#include "sfx_spk.h"

// PC speaker playback (software conversion + timer streaming)
void test_pc_speaker_playback(wav_t *wav) {
    if (!wav) {
        printf("No WAV loaded for PC speaker test\n");
        return;
    }

    if (!sfx_spk_initialize(wav, SFX_BUFFER_2KB)) {
        printf("Failed to initialize PC speaker: %s\n", get_last_error());
        return;
    }

    if (!sfx_spk_stream_start()) {
        printf("Failed to start PC speaker playback: %s\n", get_last_error());
        sfx_spk_deinitialize();
        return;
    }

    while (sfx_spk_stream_is_active()) {
        sfx_spk_stream_service();
        delay(10);
        if (kbhit() && getch() == 27) {
            break;
        }
    }

    sfx_spk_stream_stop();
    sfx_spk_deinitialize();
}

// implemented using individual functions
void test_single_buffer_streaming(wav_t *wav) {
    clock_t start_time, end_time;
    unsigned long duration_cs;  // duration in centiseconds (1/100 sec)

    // initialize streaming with ~16KB buffer
    if (!sfx_sgl_initialize(wav, SFX_BUFFER_2KB)) {
        printf("Failed to initialize streaming playback: %s\n", get_last_error());
        return;
    }

    start_time = clock();

    // start streaming
    if (!sfx_sgl_stream_start()) {
        sfx_sgl_deinitialize();
        printf("%s\n", get_last_error());
        return;
    }

    // wait for streaming to complete
    while (sfx_sgl_stream_is_active()) {
        delay(1); // foreground polling launches and refills prepared buffers

        if (kbhit() && getch() == 27) {
            break;
        }
    }

    // stop streaming and cleanup interrupts
    sfx_sgl_stream_stop();

    end_time = clock();
    duration_cs = ((unsigned long)(end_time - start_time) * 100UL) / CLOCKS_PER_SEC;

    printf("Streaming time: %lu.%02lu seconds\n", duration_cs / 100UL, duration_cs % 100UL);
    {
        unsigned long expected_cs = (wav->num_samples * 100UL) / wav->format.sample_rate;
        printf("Expected duration: %lu.%02lu seconds\n", expected_cs / 100UL, expected_cs % 100UL);
    }

    sfx_sgl_deinitialize();

    return;
}

// implemented using convenient wrapper function
// check the sfx_dbl_stream_all() function for details
void test_double_buffer_streaming(wav_t *wav) {
    clock_t start_time, end_time;
    unsigned long duration_cs;  // duration in centiseconds (1/100 sec)

    start_time = clock();

    if (!sfx_dbl_stream_all(wav, SFX_BUFFER_ADAPTIVE)) {
        printf("Failed to initialize streaming playback: %s\n", get_last_error());
        return;
    }

    end_time = clock();
    duration_cs = ((unsigned long)(end_time - start_time) * 100UL) / CLOCKS_PER_SEC;

    printf("Streaming time: %lu.%02lu seconds\n", duration_cs / 100UL, duration_cs % 100UL);
    {
        unsigned long expected_cs = (wav->num_samples * 100UL) / wav->format.sample_rate;
        printf("Expected duration: %lu.%02lu seconds\n", expected_cs / 100UL, expected_cs % 100UL);
    }

    return;
}

// interactive playback control over double-buffered streaming
void test_interactive_playback_control(wav_t *wav) {
    int key, is_paused = 0, volume = 15, balance = 0;
    int volume_left, volume_right;
    unsigned char volume_reg, dac_volume_reg;
    int user_stopped = 0;
    int show_balance_controls = 0;

    // only show balance controls if hardware supports mixer AND WAV file is stereo
    if (sbr_device.config.version >= SBR_VERSION_PRO && wav->format.channels == 2) {
        show_balance_controls = 1;
    }

    // calculate initial left/right volumes from main volume and balance
    if (balance <= 0) {
        // balance is left or center
        volume_left = volume;
        volume_right = volume * (7 + balance) / 7;
    } else {
        // balance is right
        volume_left = volume * (7 - balance) / 7;
        volume_right = volume;
    }

    if (!sfx_dbl_initialize(wav, SFX_BUFFER_ADAPTIVE)) {
        printf("Failed to initialize streaming playback: %s\n", get_last_error());
        return;
    }

    sfx_dbl_set_looping(1);

    // start double-buffer streaming
    if (!sfx_dbl_stream_start()) {
        printf("Failed to start streaming playback: %s\n", get_last_error());
        sfx_dbl_deinitialize();
        return;
    }

    // set initial mixer volumes (only if Sound Blaster Pro or later)
    if (sbr_device.config.version >= SBR_VERSION_PRO) {
        volume_reg = (volume_left << 4) | volume_right;
        sbr_mixer_write(SBR_MIX_MASTER_VOL, volume_reg);
        dac_volume_reg = (volume_left << 4) | volume_right;
        sbr_mixer_write(SBR_MIX_DAC_VOL, dac_volume_reg);
    }

    // display appropriate status based on card capabilities and audio format
    if (show_balance_controls) {
        if (sbr_device.config.version >= SBR_VERSION_16) {
            printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d\r", 
                    is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
        } else {
            printf("volume (+/-): %02d, L/R balance (</>): %02d/%02d\r",
                    volume, volume_left, volume_right);
        }
    } else {
        if (sbr_device.config.version >= SBR_VERSION_16) {
            printf("%s (SPACEBAR), volume (+/-): %02d\r",
                    is_paused ? "paused   " : "streaming", volume);
        } else {
            printf("volume (+/-): %02d\r", volume);
        }
    }

    // interactive control
    while (!user_stopped) {
        // service completed DMA halves before console or input work
        if (!sfx_dbl_stream_is_active()) {
            user_stopped = 1;
            break;
        }

        // check for keyboard input
        if (kbhit()) {
            key = getch();

            switch (key) {
                case ' ': // pause/resume
                if (sbr_device.config.version >= SBR_VERSION_16) {
                    if (is_paused) {
                        if (sfx_dbl_stream_resume()) {
                            is_paused = 0;
                        } else {
                            printf("\nFailed to resume streaming\n");
                            printf("%s\n", get_last_error());
                        }
                    } else {
                        sfx_dbl_stream_pause();
                        is_paused = 1;
                    }
                    if (show_balance_controls) {
                        printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d %s\r",
                               is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
                    } else {
                        printf("%s (SPACEBAR), volume (+/-): %02d %s\r",
                               is_paused ? "paused   " : "streaming", volume);
                    }
                } else {
                    if (show_balance_controls) {
                        printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d\r",
                               is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
                    } else {
                        printf("%s (SPACEBAR), volume (+/-): %02d\r",
                               is_paused ? "paused   " : "streaming", volume);
                    }
                }
                break;

                case '+': // main volume up
                case '=':
                    if (volume < 15) {
                        volume++;

                        // recalculate left/right volumes based on main volume and balance
                        if (balance <= 0) {
                            volume_left = volume;
                            volume_right = volume * (7 + balance) / 7;
                        } else {
                            volume_left = volume * (7 - balance) / 7;
                            volume_right = volume;
                        }

                        if (sbr_device.config.version >= SBR_VERSION_PRO) {
                            volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_MASTER_VOL, volume_reg);
                            dac_volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_DAC_VOL, dac_volume_reg);
                        }

                        if (show_balance_controls) {
                            if (sbr_device.config.version >= SBR_VERSION_16) {
                                    printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d\r",
                                       is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
                            } else {
                                printf("volume(+/-): %02d, L/R balance(</>): %02d/%02d\r",
                                       volume, volume_left, volume_right);
                            }
                        } else {
                            if (sbr_device.config.version >= SBR_VERSION_16) {
                                printf("%s (SPACEBAR), volume (+/-): %02d\r",
                                       is_paused ? "paused   " : "streaming", volume);
                            } else {
                                printf("volume(+/-): %02d\r", volume);
                            }
                        }
                    }
                    break;

                case '-': // volume down
                case '_':
                    if (volume > 0) {
                        volume--;

                        // recalculate left/right volumes based on main volume and balance
                        if (balance <= 0) {
                            volume_left = volume;
                            volume_right = volume * (7 + balance) / 7;
                        } else {
                            volume_left = volume * (7 - balance) / 7;
                            volume_right = volume;
                        }

                        if (sbr_device.config.version >= SBR_VERSION_PRO) {
                            volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_MASTER_VOL, volume_reg);
                            dac_volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_DAC_VOL, dac_volume_reg);
                        }

                        if (show_balance_controls) {
                            if (sbr_device.config.version >= SBR_VERSION_16) {
                                printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d\r",
                                       is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
                            } else {
                                printf("volume(+/-): %02d, L/R balance(</>): %02d/%02d\r",
                                       volume, volume_left, volume_right);
                            }
                        } else {
                            if (sbr_device.config.version >= SBR_VERSION_16) {
                                printf("%s (SPACEBAR), volume (+/-): %02d\r",
                                       is_paused ? "paused   " : "streaming", volume);
                            } else {
                                printf("volume(+/-): %02d\r", volume);
                            }
                        }
                    }
                    break;

                case ',': // shift balance left
                case '<':
                    if (show_balance_controls && balance > -7) {
                        balance--;

                        // recalculate left/right volumes based on main volume and balance
                        if (balance <= 0) {
                            volume_left = volume;
                            volume_right = volume * (7 + balance) / 7;
                        } else {
                            volume_left = volume * (7 - balance) / 7;
                            volume_right = volume;
                        }

                        if (sbr_device.config.version >= SBR_VERSION_PRO) {
                            volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_MASTER_VOL, volume_reg);
                            dac_volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_DAC_VOL, dac_volume_reg);
                        }

                        if (sbr_device.config.version >= SBR_VERSION_16) {
                            printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d\r",
                                   is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
                        } else {
                            printf("volume(+/-): %02d, L/R balance(</>): %02d/%02d\r", 
                                   volume, volume_left, volume_right);
                        }
                    }
                    break;

                case '.': // shift balance right
                case '>':
                    if (show_balance_controls && balance < 7) {
                        balance++;

                        // recalculate left/right volumes based on main volume and balance
                        if (balance <= 0) {
                            volume_left = volume;
                            volume_right = volume * (7 + balance) / 7;
                        } else {
                            volume_left = volume * (7 - balance) / 7;
                            volume_right = volume;
                        }

                        if (sbr_device.config.version >= SBR_VERSION_PRO) {
                            volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_MASTER_VOL, volume_reg);
                            dac_volume_reg = (volume_left << 4) | volume_right;
                            sbr_mixer_write(SBR_MIX_DAC_VOL, dac_volume_reg);
                        }

                        if (sbr_device.config.version >= SBR_VERSION_16) {
                            printf("%s (SPACEBAR), volume (+/-): %02d, L/R balance (</>): %02d/%02d\r",
                                   is_paused ? "paused   " : "streaming", volume, volume_left, volume_right);
                        } else {
                            printf("volume(+/-): %02d, L/R balance(</>): %02d/%02d\r", 
                                   volume, volume_left, volume_right);
                        }
                    }
                    break;

                case 27: // ESC - exit
                    sfx_dbl_stream_stop();
                    user_stopped = 1;
                    break;
            }
        }

        delay(1); // stay within the shortest supported half-buffer deadline
    }

    sfx_dbl_deinitialize();

    // reset mixer to defaults
    if (sbr_device.config.version >= SBR_VERSION_PRO) {
        sbr_mixer_write(SBR_MIX_MASTER_VOL, 0xFF);
        sbr_mixer_write(SBR_MIX_DAC_VOL, 0xFF);
    }
}

int main(int argc, char *argv[]) {
    wav_t *wav = NULL;
    sbr_config_t config;

    // check if WAV filename is provided from command line
    if (argc < 2) {
        printf("Usage: %s <wav_file>\n\n", argv[0]);
        printf("Example: %s test.wav\n", argv[0]);
        return 1;
    }
 
    // load test WAV file
    wav = wav_load_from_file(argv[1]);
    if (!wav) {
        printf("Failed to load WAV file\n");
        printf("%s\n", get_last_error());
        goto exit;
    }

    printf("\nWAV file information:\n");
    printf("  Sample rate: %u Hz\n", wav->format.sample_rate);
    printf("  Channels: %u (%s)\n", wav->format.channels, wav->format.channels == 1 ? "mono" : "stereo");
    printf("  Bits per sample: %u\n", wav->format.bits_per_sample);
    printf("  Total samples: %lu\n", wav->num_samples);
    {
        unsigned long duration_cs = (wav->num_samples * 100UL) / wav->format.sample_rate;
        unsigned long size_kb_x10 = (wav->data_header.data_size * 10UL) / 1024UL;
        printf("  Duration: %lu.%02lu seconds\n", duration_cs / 100UL, duration_cs % 100UL);
        printf("  Data size: %lu bytes (%lu.%lu KB)\n", wav->data_header.data_size, size_kb_x10 / 10UL, size_kb_x10 % 10UL);
    }

    printf("\nPress ESC to stop playback.\n\n");

    printf("Continuous playback through the PC speaker using 1-bit audio (bit-banging\n"
           "method). Double-buffered, interrupt-driven streaming.\n");
    test_pc_speaker_playback(wav);
    printf("(Press any key to continue...)\n");
    getch();

    // detect Sound Blaster configuration
    if (!sbr_detect_device(&config)) {
        printf("Failed to detect Sound Blaster device\n");
        printf("Make sure BLASTER environment variable is set\n");
        printf("Example: SET BLASTER=A220 I7 D1 H5 T6\n");
        goto exit;
    }

    // initialize Sound Blaster
    if (!sbr_initialize(&config)) {
        printf("Failed to initialize Sound Blaster hardware\n");
        printf("%s\n", get_last_error());
        goto exit;
    }

    // print Sound Blaster configuration
    printf("\nSound Blaster configuration:\n");
    printf("  Base port: 0x%03X\n", sbr_device.config.base_port);
    printf("  IRQ: %u\n", sbr_device.config.irq);
    printf("  DMA 8-bit: %u\n", sbr_device.config.dma_8bit);
    if (sbr_device.config.version >= SBR_VERSION_16) {
        printf("  DMA 16-bit: %u\n", sbr_device.config.dma_16bit);
    }
    printf("  DSP Version: %d.%d\n\n", 
           (sbr_get_dsp_version() >> 8) & 0xFF,
           sbr_get_dsp_version() & 0xFF);

    if (sbr_device.config.version < SBR_VERSION_16) {
        if ((sbr_device.config.version == SBR_VERSION_PRO ||
            sbr_device.config.version == SBR_VERSION_PRO_2)
            && wav->format.channels == 2  && wav->format.sample_rate > 20000) {
            printf("Sound Blaster Pro achieves stereo playback above 11kHz by\n");
            printf("interleaving left and right channel data (ping-pong), effectively\n");
            printf("halving the sample rate, with each channel updated only ever other\n");
            printf("sample, resulting in muffled audio.\n");
            printf("Instead of downsampling the source audio in realtime to match\n");
            printf("the hardware, it is played directly to showcase the issue.\n\n");
        }
        else if (wav->format.channels == 1 && wav->format.sample_rate >= 40000) {
            printf("Sound Blaster Pro/2.0's DSP is compliant for 44.1kHz mono on\n");
            printf("paper but is limited by internal logic, so audio sent at that\n");
            printf("rate will play back at 22kHz, resulting in slower and muffled\n");
            printf("playback.\n");
            printf("Instead of downsampling the source audio in realtime to match\n");
            printf("the hardware, it is played directly to showcase the issue.\n\n");
        }
    }

    printf("Continuous glitch-free audio playback using Sound Blaster compatible hardware.\n"
           "Single-buffered, interrupt-driven streaming in single-cycle DMA mode.\n");
    test_single_buffer_streaming(wav);
    printf("(Press any key to continue...)\n\n");
    getch();

    printf("Continuous glitch-free audio playback using Sound Blaster compatible hardware.\n"
           "Double-buffered, interrupt-driven streaming in auto-init DMA mode.\n");
    test_double_buffer_streaming(wav);
    printf("(Press any key to continue...)\n\n");
    getch();

    printf("Interactive playback control over continuous glitch-free audio playback using\n"
           "Sound Blaster compatible hardware. Double-buffered, interrupt-driven streaming\n"
           "in auto-init DMA mode.\n");
    test_interactive_playback_control(wav);

    // cleanup and display final results
    if (wav) {
        wav_free(wav);
        wav = NULL;
    }

    if (sbr_device.config.is_initialized) {
        sbr_deinitialize();
    }

    return 0;

exit:
    if (wav) {
        wav_free(wav);
    }
    printf("\nERROR: Failed to initialize test environment\n");
    printf("Make sure:\n");
    printf("1. BLASTER environment variable is set correctly\n");
    printf("2. Sound Blaster hardware is present and functional\n");
    printf("3. WAV file '%s' exists and is valid\n", argv[1]);
    return 1;
}
