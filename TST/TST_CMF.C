// CMF music player
// demonstrates real-time playback of Creative Music Format files

#include <stdio.h>
#include <stdlib.h>
#include <conio.h>
#include <dos.h>
#include <time.h>

#include "sbr.h"
#include "fm.h"
#include "cmf_plr.h"

// simple timing for demonstration purposes
static unsigned long get_milliseconds(void) {
    static clock_t start_time = 0;
    if (start_time == 0) start_time = clock();
    return ((unsigned long)(clock() - start_time) * 1000UL) / CLOCKS_PER_SEC;
}

int main(int argc, char *argv[]) {
    sbr_config_t sb_config;
    cmf_plr_t plr;
    unsigned long last_time, current_time, elapsed;
    unsigned long position, total;
    int key, i;
    unsigned char global_volume = 100; // start at 100/127 volume
    fm_info_t fm_info;

    if (argc < 2) {
        printf("Usage: %s <cmf_file>\n\n", argv[0]);
        printf("Example: %s file.cmf\n", argv[0]);
        return 1;
    }

    // detect Sound Blaster configuration
    if (!sbr_detect_device(&sb_config)) {
        printf("Failed to detect Sound Blaster device\n");
        printf("Make sure BLASTER environment variable is set\n");
        printf("Example: SET BLASTER=A220 I7 D1 H5 T6\n");
        return 1;
    }

    // initialize Sound Blaster
    if (!sbr_initialize(&sb_config)) {
        printf("Failed to initialize Sound Blaster hardware\n");
        printf("%s\n", get_last_error());
        return 1;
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

    // initialize FM synthesis chip
    if (!fm_initialize()) {
        printf("Failed to initialize FM synthesis: %s\n", get_last_error());
        sbr_deinitialize();
        return 1;
    }
    fm_get_info(&fm_info);
    printf("  FM Chip: %s (%u voices)\n\n",
           fm_info.is_opl3 ? "OPL3" : "OPL2",
           (unsigned int)fm_info.channel_count);
 
    // initialize CMF player
    if (!cmf_plr_initialize(&plr, argv[1])) {
        printf("Failed to load CMF file\n");
        fm_deinitialize();
        sbr_deinitialize();
        return 1;
    }

    // display CMF file information
    cmf_plr_get_status(&plr, &position, &total);
    printf("CMF File Information:\n");
    printf("  Version: %d.%d\n", plr.header.version_major, plr.header.version_minor);
    printf("  Instruments: %u\n", plr.header.instrument_count);
    printf("  Music data size: %lu bytes\n", plr.music_size);
    printf("  Music offset: %u\n", plr.header.music_offset);
    printf("  Tempo: %u BPM\n", plr.header.tempo);
    printf("  Ticks per second: %u\n", plr.header.ticks_per_second);
    printf("  Ticks per beat: %u\n", plr.header.ticks_per_beat);
    printf("  Length: %lu ticks\n", total);
    printf("  FM voices available: %u\n", (unsigned int)plr.fm_channel_count);
    printf("  Channels used: ");
    for (i = 0; i < 16; i++) {
        if (plr.header.channel_usage[i]) {
            printf("%d ", i + 1);
        }
    }
    printf("\n\n");

    // sync volume with player's initialized volume
    sbr_mixer_write(SBR_MIX_FM_VOL, 0xFF);

    // start playback
    if (!cmf_plr_play(&plr)) {
        printf("Error starting playback: %s\n", get_last_error());
        cmf_plr_deinitialize(&plr);
        fm_deinitialize();
        sbr_deinitialize();
        return 1;
    }
    global_volume = cmf_plr_get_volume(&plr);

    printf("Interactive control during playback:\n");
    printf("  SPACEBAR - pause/resume, R - restart, +/- - volume up/down, ESC - exit\n\n");

    last_time = get_milliseconds();

    // main playback loop
    while (1) {
        current_time = get_milliseconds();
        elapsed = current_time - last_time;
        last_time = current_time;

        // update music playback (but only if not paused)
        if (!plr.is_paused && !cmf_plr_update(&plr, elapsed)) {
            cmf_plr_get_status(&plr, &position, &total);
            printf("\rplaying position: %08lu, volume: %3d/127, status: [finished]", 
                   position, global_volume);
            fflush(stdout);
            break;
        }

        // display status (every 100ms to avoid too much output, less frequent when paused)
        if ((plr.is_paused && current_time % 500 < 20) || (!plr.is_paused && current_time % 100 < 20)) {
            cmf_plr_get_status(&plr, &position, &total);
            printf("\rplaying position: %08lu, volume: %3d/127", position, global_volume);
            if (cmf_plr_is_paused(&plr)) {
                printf(", status: [paused]  ");
            } else {
                printf(", status: [playing] ");
            }
            fflush(stdout);
        }

        // check for user input
        if (kbhit()) {
            key = getch();
            switch (key) {
                case ' ': // space - pause/resume
                    if (plr.is_paused) {
                        cmf_plr_resume(&plr); // resume - use proper function
                    } else {
                        cmf_plr_pause(&plr); // pause - use proper function
                    }
                    delay(50); // small delay to ensure status registers
                    // immediately update status display
                    cmf_plr_get_status(&plr, &position, &total);
                    printf("\rplaying position: %08lu, volume: %3d/127", position, global_volume);
                    if (cmf_plr_is_paused(&plr)) {
                        printf(", status: [paused]  ");
                    } else {
                        printf(", status: [playing] ");
                    }
                    fflush(stdout);
                    break;

                case 'r':
                case 'R': // restart playback
                    cmf_plr_stop(&plr);
                    if (!cmf_plr_play(&plr)) {
                        printf("\nError restarting playback: %s\n", get_last_error());
                        goto cleanup;
                    }
                    global_volume = cmf_plr_get_volume(&plr);
                    // immediately update status display
                    cmf_plr_get_status(&plr, &position, &total);
                    printf("\rplaying position: %08lu, volume: %3d/127", position, global_volume);
                    if (cmf_plr_is_paused(&plr)) {
                        printf(", status: [paused]  ");
                    } else {
                        printf(", status: [playing] ");
                    }
                    fflush(stdout);
                    break;

                case '+':
                case '=': // increase volume
                    if (global_volume < 127) {
                        global_volume += 5;
                        if (global_volume > 127) global_volume = 127;
                        cmf_plr_set_volume(&plr, global_volume);

                        // immediate feedback - update status line right away
                        printf("\rplaying position: %08lu, volume: %3u/127", 
                            plr.tick_counter, (unsigned int)global_volume);
                        if (cmf_plr_is_paused(&plr)) {
                            printf(", status: [paused]  ");
                        } else {
                            printf(", status: [playing] ");
                        }
                        fflush(stdout);
                    }
                    break;

                case '-':
                case '_': // decrease volume  
                    if (global_volume > 0) {
                        if (global_volume >= 5) {
                            global_volume -= 5;
                        } else {
                            global_volume = 0;
                        }
                        cmf_plr_set_volume(&plr, global_volume);

                        // immediate feedback - update status line right away
                        printf("\rplaying position: %08lu, volume: %3u/127", 
                               plr.tick_counter, (unsigned int)global_volume);
                        if (cmf_plr_is_paused(&plr)) {
                            printf(", status: [paused]  ");
                        } else {
                            printf(", status: [playing] ");
                        }
                        fflush(stdout);
                    }
                    break;

                case 27: // escape key - exit
                    cmf_plr_get_status(&plr, &position, &total);
                    printf("\rplaying position: %08lu, volume: %3d/127, status: [exiting] ", 
                           position, global_volume);
                    fflush(stdout);
                    goto cleanup;

                case 'q':
                case 'Q': // alternate quit key
                    cmf_plr_get_status(&plr, &position, &total);
                    printf("\rplaying position: %08lu, volume: %3d/127, status: [exiting] ", 
                           position, global_volume);
                    fflush(stdout);
                    goto cleanup;

                default:
                    break;
            }
        }

        // small delay to prevent excessive CPU usage
        delay(10);
    }

cleanup:
    // cleanup
    cmf_plr_stop(&plr);
    cmf_plr_deinitialize(&plr);
    fm_deinitialize();
    sbr_deinitialize();

    return 0;
} 