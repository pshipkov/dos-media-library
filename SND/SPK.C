#include <dos.h>
#include <conio.h>

#include "spk.h"

// Intel 8253 PIT (Programmable Interval Timer) hardware constants
// these values are standard across all PC-compatible systems for speaker control
#define PIT_FREQ_BASE    1193180L      // base frequency of 8253 PIT timer in Hz
#define PIT_COMMAND_PORT 0x43          // PIT command register port address
#define PIT_TIMER2_PORT  0x42          // PIT timer 2 data port (controls speaker frequency)
#define SPK_CTRL_PORT    0x61          // PC speaker control port for enable/disable

// speaker system state tracking for proper control
static int _enabled = 0;

// initialize PC speaker system for tone generation capability
// configures Intel 8253 PIT timer 2 for square wave generation mode
// does not enable speaker output - call spk_enable() separately
void spk_initialize(void) {
    // configure PIT timer 2 for square wave mode
    // command byte breakdown: 10110110 binary = 0xB6 hexadecimal
    // bits 7-6: 10 = select timer 2 (PC speaker timer)
    // bits 5-4: 11 = access mode: low byte then high byte  
    // bits 3-1: 011 = mode 3 (square wave generator)
    // bit 0: 0 = binary counting mode (not BCD)
    outp(PIT_COMMAND_PORT, 0xB6);
    _enabled = 0;
}

// enable PC speaker audio output by connecting timer 2 to hardware
// configures speaker control port to route timer output to speaker
void spk_enable(void) {
    unsigned char speaker_control;

    // read current speaker control port value to preserve other bits
    speaker_control = inp(SPK_CTRL_PORT);

    // set speaker control bits for audio output:
    // bit 0: timer 2 gate enable (allows timer 2 to run)
    // bit 1: speaker data enable (connects timer 2 output to speaker)
    speaker_control |= 0x03;
    outp(SPK_CTRL_PORT, speaker_control);

    _enabled = 1;
}

// disable PC speaker audio output and silence speaker immediately
// disconnects timer output from speaker while preserving frequency settings
void spk_disable(void) {
    unsigned char speaker_control;

    // read current speaker control port value to preserve other bits
    speaker_control = inp(SPK_CTRL_PORT);

    // clear speaker control bits to disable audio output:
    // bit 0: timer 2 gate disable (stops timer 2)
    // bit 1: speaker data disable (disconnects timer output)
    speaker_control &= 0xFC;
    outp(SPK_CTRL_PORT, speaker_control);

    _enabled = 0;
}

// configure PC speaker frequency using PIT timer divisor calculation
// freq: desired output frequency in Hz (20-20000 Hz typical range, 0 = disable)
// calculates appropriate timer divisor from PIT base frequency (1,193,180 Hz)
void spk_set_frequency(unsigned int freq) {
    unsigned int divisor;

    if (freq == 0) {
        spk_disable();
        return;
    }

    // calculate frequency divisor for PIT timer 2
    // formula: divisor = PIT_base_frequency / desired_frequency
    // PIT base frequency is exactly 1,193,180 Hz for PC-compatible systems
    divisor = (unsigned int)(PIT_FREQ_BASE / (unsigned long)freq);

    // program PIT timer 2 with calculated divisor
    // send low byte first, then high byte (matches access mode from initialization)
    outp(PIT_TIMER2_PORT, divisor & 0xFF);        // low byte of divisor
    outp(PIT_TIMER2_PORT, (divisor >> 8) & 0xFF); // high byte of divisor
}

// generate single tone for specified duration with automatic control
// freq: tone frequency in Hz (20-20000 Hz typical range, 0 = silence/rest)
// duration: requested milliseconds, quantized by spk_delay()
// automatically enables speaker, plays tone, then disables speaker for clean operation
void spk_play_tone(unsigned int freq, unsigned int duration) {
    if (freq > 0) {
        spk_set_frequency(freq);    // configure frequency
        spk_enable();               // enable speaker output
        spk_delay(duration);        // busy-poll the BIOS tick counter
        spk_disable();              // disable speaker for silence
    } else {
        spk_delay(duration);        // frequency 0 = silence/rest period
    }
}

// generate standard PC system beep sound for user feedback
// requests an 800 Hz tone for 250 ms; spk_delay() quantizes the duration
// convenient function for error notifications and user interface feedback
void spk_play_system_beep(void) {
    spk_play_tone(800, 250);
}

// play sequence of musical notes for melody generation and sound effects
// notes: array of frequencies in Hz (0 values represent rests/silence periods)
// durations: requested note durations in milliseconds, quantized by spk_delay()
// count: number of notes in the sequence arrays (both arrays must have this length)
// plays each note sequentially with small gaps between notes for clarity
void spk_play_notes(const unsigned int *notes, const unsigned int *durations, int count) {
    int i;

    for (i = 0; i < count; i++) {
        if (notes[i] > 0) {
            spk_play_tone(notes[i], durations[i]); // play tone at specified frequency
        } else {
            spk_delay(durations[i]);                // rest period (silence)
        }

        spk_delay(25); // wait for one BIOS tick-count increment
    }
}

// blocking delay that busy-polls the BIOS tick counter
// milliseconds: requested duration, converted to floor(milliseconds * 182 / 10000)
// tick increments, with a minimum of one increment even for milliseconds == 0
// At the normal BIOS rate a tick is about 54.9 ms. The starting tick phase is
// arbitrary, so one increment can arrive almost immediately. This is neither
// precise millisecond timing nor a guarantee of the requested elapsed duration.
// The foreground remains occupied; no audio streaming service hooks run here.
void spk_delay(unsigned int milliseconds) {
    unsigned long start_time, current_time;
    unsigned long target_ticks;

    // Assumes the BIOS counter continues updating at its normal ~18.2 Hz rate.
    // Integer division rounds down before applying the one-increment minimum.
    target_ticks = ((unsigned long)milliseconds * 182L) / 10000L;
    if (target_ticks == 0) target_ticks = 1; // minimum tick count, not minimum elapsed milliseconds

    // read DOS timer tick counter from BIOS data area at 0040:006C
    // this 32-bit counter increments 18.2 times per second
    start_time = *((unsigned long far *)0x0040006CL);

    // busy-poll until the counter has advanced by the target number of ticks
    do { 
        current_time = *((unsigned long far *)0x0040006CL); 
    } while ((current_time - start_time) < target_ticks);
}
