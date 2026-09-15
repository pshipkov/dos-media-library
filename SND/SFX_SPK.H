// continuous playback through the PC speaker using 1‑bit audio
// (bit‑banging method), via double‑buffered, interrupt‑driven
// streaming
//
// Features:
// - chunked streaming
// - down-sample and fold multi-channel / multi-bit PCM to 1-bit output
// - timer IRQ driven playback with optional looped playback
// - double-buffered 1-bit output to avoid ISR starvation
// - service hook to keep streaming responsive without heavy IRQ work
// - seamless looping
//
// Usage:
//   wav_t *wav = wav_load_from_file("voice.wav");
//   sfx_spk_initialize(wav, SFX_BUFFER_2KB);
//   sfx_spk_stream_start();
//   while (sfx_spk_stream_is_active()) {
//       sfx_spk_stream_service();
//       /* game loop work */
//   }
//   sfx_spk_stream_stop();
//   sfx_spk_deinitialize();
//
// Contracts:
// - Controls the single PC speaker device and therefore exposes
//   singleton/global playback state.
// - The wav_t passed to sfx_spk_initialize() is borrowed and must
//   stay valid until stop/deinitialize.
// - Heavy refill/conversion work happens in sfx_spk_stream_service(),
//   call it regularly while active.
// - Timer/interrupt ownership is acquired on stream_start and released
//   on stream_stop/deinitialize.


#ifndef SFX_SPK_H
#define SFX_SPK_H

#include "sfx.h"
#include "wav.h"

// initialize PC speaker PCM backend for streaming
// parameters:
//   wav: source audio file (8/16-bit, mono/stereo PCM) or virtual WAV from mixer
//   buffer_size: chunk size for streaming (SFX_BUFFER_1KB to SFX_BUFFER_16KB)
//                or SFX_BUFFER_ADAPTIVE for automatic sizing
// returns: 1 on success, 0 on failure (sets LAST_ERROR with details)
int  sfx_spk_initialize(wav_t *wav, sfx_buffer_size_t buffer_size);

// release resources and restore timer/speaker state
void sfx_spk_deinitialize(void);

// start streaming playback (installs timer interrupt handler)
int sfx_spk_stream_start(void);

// stop streaming playback and restore original timer handler/state
void sfx_spk_stream_stop(void);

// query streaming playback activity
// returns: 1 if streaming is active or needed, 0 if complete
int sfx_spk_stream_is_active(void);

// enable or disable looping (default disabled)
// parameters:
//   enable: 1 to enable continuous looping, 0 for single playthrough
void sfx_spk_stream_set_looping(int enable);

// Refills exhausted buffers with next audio chunks, performs format conversion
// to 1-bit stream, handles looping logic, and manages buffer switching.
// Should be called regularly from main loop to prevent audio underruns.
// Typical call frequency: every frame or at least every 30ms.
void sfx_spk_stream_service(void);

#endif

