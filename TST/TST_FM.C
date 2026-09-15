// Sound Blaster FM synthesis test program
// demonstrates FM music generation and instrument file format loading
// optimized for 16-bit DOS with Sound Blaster hardware

#include <stdio.h>
#include <stdlib.h>
#include <conio.h>
#include <dos.h>

#include "sbr.h"
#include "fm.h"
#include "fm_file.h"

int main(void) {
    sbr_config_t sb_config;
    // simple melody: C D E F G A B C (major scale)
    unsigned char melody[] = {60, 62, 64, 65, 67, 69, 71, 72};
    // chord progression: C major, F major, G major, C major
    unsigned char chord_bass[] = {48, 53, 55, 48};      // bass notes
    unsigned char chord_mid[] = {60, 65, 67, 60};       // middle notes  
    unsigned char chord_high[] = {64, 69, 71, 64};      // high notes
    int i, j;

    fm_instrument_t sbi_instrument;
    fm_instrument_t ibk_instruments[128];
    char sbi_name[33];
    char ibk_names[128][9];
    cmf_header_t cmf_header;
    fm_instrument_t *cmf_instruments = NULL;
    unsigned char *cmf_music_data = NULL;
    unsigned long cmf_music_size = 0;
    char *cmf_title = NULL, *cmf_composer = NULL, *cmf_remarks = NULL;

    fm_instrument_t test_piano;
    fm_instrument_t test_organ;
    fm_instrument_t test_drum;
    const char *instrument_names[] = {"Piano", "Organ", "Drum"};
    fm_instrument_t *instruments[3];
    const char *chord_names[] = {"C major", "F major", "G major", "C major"};
    fm_info_t fm_info;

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
    printf("  Base Port: 0x%03X\n", sb_config.base_port);
    printf("  IRQ: %d\n", sb_config.irq);
    printf("  DMA 8-bit: %d\n", sb_config.dma_8bit);
    if (sbr_device.config.version >= SBR_VERSION_16) {
        printf("  DMA 16-bit: %u\n", sbr_device.config.dma_16bit);
    }
    printf("  DSP Version: %d.%d\n", 
        (sbr_get_dsp_version() >> 8) & 0xFF,
        sbr_get_dsp_version() & 0xFF);

    // initialize FM synthesis
    if (!fm_initialize()) {
        printf("Failed to initialize FM synthesis\n");
        printf("%s\n", get_last_error());
        sbr_deinitialize();
        return 1;
    }
    fm_get_info(&fm_info);
    printf("  FM Chip: %s (%u channels)\n",
        fm_info.is_opl3 ? "OPL3" : "OPL2",
        (unsigned int)fm_info.channel_count);
    printf("  OPL status: 0x%02X (OPL3 expects bits 0x06 clear)\n",
        (unsigned int)fm_info.status);
    if (sbr_device.config.version == SBR_VERSION_PRO ||
        sbr_device.config.version == SBR_VERSION_PRO_2) {
        unsigned char mixer = sbr_mixer_read(SBR_MIX_OUTPUT_SWITCH);
        printf("  Mixer 0x0E: 0x%02X (stereo bit 0x02 %s)\n",
            (unsigned int)mixer,
            (mixer & 0x02) ? "set" : "CLEAR - panning will not be audible");
    }

    printf("\nSBI file format reader...\n");
    if (fm_sbi_load_from_file("RES/4.SBI", &sbi_instrument, sbi_name)) {
        printf("  Successfully loaded RES/4.SBI\n");
        printf("  Instrument name: %s\n", sbi_name);
        printf("  Playing test note...\n");

        fm_load_instrument(0, &sbi_instrument);
        for (i = 0; i < 5; i++) {
            fm_note_on(0, 60, 127); // middle C
            delay(200);
            fm_note_off(0);
            delay(500);
        }
    } else {
        printf("  Could not load RES/4.SBI: %s\n", get_last_error());
    }

    printf("(Press any key to continue...)\n\n");
    getch();

    printf("IBK file format reader...\n");
    if (fm_ibk_load_from_file("RES/4.IBK", ibk_instruments, ibk_names)) {
        printf("  Successfully loaded RES/4.IBK\n");
        printf("  Playing first 5 instruments...\n");

        for (i = 0; i < 5; i++) {
            printf("  Instrument %d: %.8s\n", i, ibk_names[i]);
            fm_load_instrument(0, &ibk_instruments[i]);
            fm_note_on(0, 60, 127);
            delay(800);
            fm_note_off(0);
            delay(200);
        }
    } else {
        printf("  Could not load RES/4.IBK: %s\n", get_last_error());
    }

    printf("(Press any key to continue...)\n\n");
    getch();

    printf("CMF file format reader...\n");
    if (fm_cmf_load_from_file("RES/1.CMF", &cmf_header, &cmf_instruments, &cmf_music_data, 
                         &cmf_music_size, &cmf_title, &cmf_composer, &cmf_remarks)) {
        printf("  Successfully loaded RES/1.CMF\n");
        printf("  Version: %d.%d\n", cmf_header.version_major, cmf_header.version_minor);
        printf("  Instruments: %d\n", cmf_header.instrument_count);
        printf("  Ticks per second: %d\n", cmf_header.ticks_per_second);
        printf("  Music data size: %lu bytes\n", cmf_music_size);

        if (cmf_title) printf("  Title: %s\n", cmf_title);
        if (cmf_composer) printf("  Composer: %s\n", cmf_composer);
        if (cmf_remarks) printf("  Remarks: %s\n", cmf_remarks);
        printf("  Playing the instruments...\n");

        for (i = 0; i < cmf_header.instrument_count; i++) {
            printf("  Instrument %d\n", i);
            fm_load_instrument(0, &cmf_instruments[i]);
            fm_note_on(0, 60, 127);
            delay(1000);
            fm_note_off(0);
            delay(200);
        }

        fm_reset();

        // free allocated memory
        if (cmf_instruments) free(cmf_instruments);
        if (cmf_music_data) free(cmf_music_data);
        if (cmf_title) free(cmf_title);
        if (cmf_composer) free(cmf_composer);
        if (cmf_remarks) free(cmf_remarks);
    } else {
        printf("  Could not load RES/1.CMF: %s\n", get_last_error());
    }

    printf("(Press any key to continue...)\n\n");
    getch();

    printf("Playing major scale with 3 on-the-fly created instruments...\n");
 
    // create a simple piano-like instrument
    test_piano.mod_char = 0x01;     // multiplier 1
    test_piano.car_char = 0x01;     // multiplier 1
    test_piano.mod_scale = 0x10;    // moderate volume
    test_piano.car_scale = 0x00;    // maximum volume
    test_piano.mod_attack = 0xF0;   // fast attack, slow decay
    test_piano.car_attack = 0xF0;   // fast attack, slow decay
    test_piano.mod_sustain = 0x77;  // medium sustain/release
    test_piano.car_sustain = 0x77;  // medium sustain/release
    test_piano.mod_wavesel = 0x00;  // sine wave
    test_piano.car_wavesel = 0x00;  // sine wave
    test_piano.feedback = 0x00;     // no feedback

    // create a simple organ-like instrument
    test_organ.mod_char = 0x21;     // sustain on, multiplier 1
    test_organ.car_char = 0x21;     // sustain on, multiplier 1
    test_organ.mod_scale = 0x00;    // maximum volume
    test_organ.car_scale = 0x00;    // maximum volume
    test_organ.mod_attack = 0x80;   // slow attack, no decay
    test_organ.car_attack = 0x80;   // slow attack, no decay
    test_organ.mod_sustain = 0x0F;  // full sustain, slow release
    test_organ.car_sustain = 0x0F;  // full sustain, slow release
    test_organ.mod_wavesel = 0x00;  // sine wave
    test_organ.car_wavesel = 0x00;  // sine wave
    test_organ.feedback = 0x00;     // no feedback

    // create a simple drum instrument
    test_drum.mod_char = 0x00;      // multiplier 2 for punch
    test_drum.car_char = 0x00;      // multiplier 1
    test_drum.mod_scale = 0x0D;     // maximum volume
    test_drum.car_scale = 0x08;     // maximum volume
    test_drum.mod_attack = 0xA8;    // instant attack, fast decay
    test_drum.car_attack = 0xD6;    // instant attack, fast decay
    test_drum.mod_sustain = 0xDB;   // no sustain, fast release
    test_drum.car_sustain = 0x4A;   // no sustain, fast release
    test_drum.mod_wavesel = 0x00;   // sine wave
    test_drum.car_wavesel = 0x01;   // sine wave
    test_drum.feedback = 0x18;      // some feedback for punch

    // initialize instruments array
    instruments[0] = &test_piano;
    instruments[1] = &test_organ;
    instruments[2] = &test_drum;

    for (i = 0; i < 3; i++) {
        printf("Playing scale with %s...\n", instrument_names[i]);
        fm_load_instrument(0, instruments[i]);

        for (j = 0; j < 8; j++) {
            fm_note_on(0, melody[j], i == 2 ? 127 : 100);
            delay(300);
            fm_note_off(0);
            delay(50);
        }
        delay(500);
    }

    printf("(Press any key to continue...)\n\n");
    getch();

    printf("Play chord progression (C-F-G-C) with created instruments...\n");

    // load instruments on different channels
    fm_load_instrument(0, &test_piano);   // bass
    fm_load_instrument(1, &test_organ);   // middle
    fm_load_instrument(2, &test_drum);    // high

    for (i = 0; i < 4; i++) {
        printf("Playing %s chord...\n", chord_names[i]);

        // play chord (bass, middle, high)
        fm_note_on(0, chord_bass[i], 90);   // bass note
        fm_note_on(1, chord_mid[i], 80);    // middle note
        fm_note_on(2, chord_high[i], 70);   // high note

        delay(1000);

        // stop all notes
        fm_note_off(0);
        fm_note_off(1);
        fm_note_off(2);

        delay(200);
    }

    printf("(Press any key to continue...)\n\n");
    getch();

    if (fm_info.is_opl3) {
        printf("Testing OPL3 extended channels and panning...\n");
        fm_load_instrument(9, &test_piano);

        printf("  Channel 9 left only...\n");
        fm_set_channel_pan(9, 0);
        fm_note_on(9, 60, 100);
        delay(700);
        fm_note_off(9);
        delay(250);

        printf("  Channel 9 right only...\n");
        fm_set_channel_pan(9, 127);
        fm_note_on(9, 60, 100);
        delay(700);
        fm_note_off(9);
        delay(250);

        printf("  Extended-channel stereo chord...\n");
        fm_load_instrument(10, &test_piano);
        fm_load_instrument(11, &test_piano);
        fm_set_channel_pan(9, 0);
        fm_set_channel_pan(10, 64);
        fm_set_channel_pan(11, 127);
        fm_note_on(9, 60, 100);
        fm_note_on(10, 64, 100);
        fm_note_on(11, 67, 100);
        delay(1200);
        fm_note_off(9);
        fm_note_off(10);
        fm_note_off(11);
        delay(300);
        printf("(Press any key to continue...)\n\n");
        getch();
    }

    printf("Play drum pattern...\n");

    // load drum sounds on different channels
    fm_load_instrument(6, &test_drum);   // kick drum
    fm_load_instrument(7, &test_drum);   // snare drum
    fm_load_instrument(8, &test_drum);   // hi-hat

    for (i = 0; i < 16; i++) {  // 16 beats
        // kick drum on beats 1, 5, 9, 13 (every 4th beat) - low note for bass
        if (i % 4 == 0) {
            fm_note_on(6, 30, 127); // very low note for kick
            delay(150); // longer duration for punch
            fm_note_off(6);
            delay(50);   // shorter gap
        }
         // snare drum on beats 3, 7, 11, 15 (every 4th beat offset by 2) - mid note
        else if (i % 4 == 2) {
            fm_note_on(7, 47, 127); // mid-range note for snare
            delay(120); // medium duration for crack
            fm_note_off(7);
            delay(80);
        }
        // hi-hat on all off-beats - high note for brightness
        else if (i % 2 == 1) {
            fm_note_on(8, 75, 110); // high note for metallic sound
            delay(70);   // short, crisp duration
            fm_note_off(8);
            delay(140);
        }
        // silence on other beats
        else {
            delay(200);
        }
    }

    fm_deinitialize();
    sbr_deinitialize();

    return 0;
}
