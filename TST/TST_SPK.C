// test PC speaker functions and capabilities
 
#include <conio.h>  // getch - keyboard input for DOS
#include <time.h>   // clock functions for animation timing
#include <stdio.h>  // standard I/O functions

#include "spk.h"

#define ENTER_KEY 13

// musical note frequencies (in Hz)
#define NOTE_C4  262
#define NOTE_D4  294
#define NOTE_E4  330
#define NOTE_F4  349
#define NOTE_G4  392
#define NOTE_A4  440
#define NOTE_B4  494
#define NOTE_C5  523

// sound duration constants (in milliseconds)
#define DURATION_SHORT  100
#define DURATION_MEDIUM 250
#define DURATION_LONG   500
#define DURATION_BEEP   50

int main(void) {
    // melody notes: Mary had a little lamb
    const unsigned int melody_notes[7] = {
        NOTE_E4, NOTE_D4, NOTE_C4, NOTE_D4,
        NOTE_E4, NOTE_E4, NOTE_E4
    };
    const unsigned int melody_durations[7] = {
        DURATION_MEDIUM, DURATION_MEDIUM, DURATION_MEDIUM, DURATION_MEDIUM,
        DURATION_MEDIUM, DURATION_MEDIUM, DURATION_LONG
    };

    spk_initialize();

    printf("1. Standard beep test...\n");
    spk_play_system_beep();
    printf("(Press any key to continue...)\n");
    getch();

    printf("\n2. Frequency sweep test (200-2000 Hz)...\n");
    {
        unsigned int freq;
        for (freq = 200; freq <= 2000; freq += 200) {
            printf("Playing %d Hz\n", freq);
            spk_play_tone(freq, DURATION_SHORT);
        }
    }
    printf("(Press any key to continue...)\n");
    getch();

    printf("\n3. Simple melody test (Mary had a little lamb)...\n");
    spk_play_notes(melody_notes, melody_durations, 7);

    return 0;
}
