// PC speaker library for 16-bit DOS mode.
// Provides direct hardware control of the PC internal speaker via Intel 8253 PIT.
// Supports tone generation, musical sequences, and system beep functionality.
// Optimized for retro game sound effects and simple audio feedback.
// Designed for universal compatibility across all PC-compatible hardware.
//
// Contracts:
// - Controls the single global PC speaker/PIT state for the process.
// - Tone/beep/note playback helpers are blocking foreground calls.
// - Callers that mix SPK with other timer users must coordinate ownership externally.

#ifndef SPK_H
#define SPK_H

// initialize PC speaker system for tone generation
// note: configures Intel 8253 PIT timer 2 for square wave generation mode
// note: sets up hardware for frequency control but does not enable speaker output
void spk_initialize(void);

// enable PC speaker audio output through hardware control ports
// note: connects PIT timer 2 to speaker by setting control port bits 0 and 1
// note: speaker will produce sound based on current frequency setting
void spk_enable(void);

// disable PC speaker audio output and silence speaker
// note: disconnects timer output from speaker while preserving frequency settings
// note: safe to call multiple times, always results in silent speaker
void spk_disable(void);

// configure PC speaker frequency using PIT timer divisor calculation
// parameters:
//   freq: desired frequency in Hz (20-20000 Hz typical range, 0 disables speaker)
// note: calculates appropriate timer divisor from base PIT frequency (1,193,180 Hz)
// note: lower frequencies may have reduced accuracy due to integer divisor limits
void spk_set_frequency(unsigned int freq);

// generate single tone for specified duration with automatic enable/disable
// parameters:
//   freq: tone frequency in Hz (0 = silence/rest period)
//   duration: requested milliseconds, quantized by spk_delay()
// note: automatically enables speaker, plays tone, then disables speaker
// note: blocks in spk_delay(), elapsed time is not millisecond-precise
void spk_play_tone(unsigned int freq, unsigned int duration);

// generate standard PC system beep sound for user feedback
// note: plays 800 Hz tone for 250 ms duration (typical BIOS POST beep sound)
// note: convenient function for error notifications and user interface feedback
void spk_play_system_beep(void); 

// play sequence of musical notes for melody generation
// parameters:
//   notes: array of frequencies in Hz (0 values represent rests/silence)
//   durations: array of corresponding note durations in milliseconds
//   count: number of notes in the sequence arrays
// note: plays each note in sequence with small gaps between notes for clarity
// note: arrays must be same length and contain at least 'count' elements
void spk_play_notes(const unsigned int *notes, const unsigned int *durations, int count);

// precision timing delay function using DOS system timer
// parameters:
//   milliseconds: delay duration in milliseconds
//                 waits for max(1, floor(milliseconds * 182 / 10000)) tick-count
//                 increments, including one increment for a zero request
// note: assumes normal BIOS tick updates (~18.2 Hz, about 54.9 ms per tick)
// note: the starting tick phase is arbitrary - one increment may arrive almost
//       immediately, so this does not guarantee the requested elapsed duration
// note: consumes foreground CPU time
void spk_delay(unsigned int milliseconds);

#endif
