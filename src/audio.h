/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6200 LVGL GUI
 *
 *  Copyright (c) 2022-2023 Belousov Oleg aka R1CBU
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include <pulse/pulseaudio.h>
#include <aether_radio/x6100_control/control.h>
#include <aether_radio/x6200_control/low/ext_protocol.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_PLAY_RATE     (48000)
#define AUDIO_CAPTURE_RATE  (48000)

typedef enum {
    AUDIO_PLAY_OFF,      // No play, BASE will not stream audio from mic or this app
    AUDIO_PLAY_ON,       // Play mode, BASE will stream audio from this app. Both mic gain set to minimal
    AUDIO_PLAY_VOICE_REC // Rec mode, BASE will stream audio from hmic and this app
} audio_play_mode_t;

typedef struct audio_player_s audio_player_t;

void audio_init();
void audio_mixer_setup(x6100_base_ver_t base_ver);

int audio_play(int16_t *buf, size_t samples);
void audio_play_wait();

audio_player_t *audio_create_player(uint32_t sample_rate, uint32_t ch);
audio_player_t *audio_get_player(uint32_t sample_rate, uint32_t ch);
/* Player on the given PulseAudio sink (Bluetooth listening, see
 * bt_audio.c). NULL if the stream cannot be opened. */
audio_player_t *audio_create_player_on(const char *device, uint32_t sample_rate, uint32_t ch);
int audio_player_send(audio_player_t *player, int16_t *samples_buf, size_t samples);
void audio_player_wait(audio_player_t *player);
void audio_player_release(audio_player_t *player);
/* Marks the player as TX injection for its whole lifetime (the wfview LAN
 * player): the TXIN route is taken while the player is alive. Speaker playback
 * is the default and is driven by audio_set_play_mode(). */
void audio_player_set_tx(audio_player_t *player, bool tx);

void audio_set_play_mode(audio_play_mode_t mode);

void audio_gain_db(int16_t *buf, size_t samples, float gain, int16_t *out);
void audio_gain_db_transition(int16_t *buf, size_t samples, float gain1, float gain2, int16_t *out);

float audio_set_play_vol(float db);
float audio_set_rec_vol(float db);

float audio_get_peak_db();

/*
 * Ext UART audio (ext base firmware).
 *
 * With the ext stream the radio's RX and TX audio travel over the flow link
 * instead of the codec, so the PulseAudio streams for the codec are not opened.
 * audio_ext_start() opens the library's audio handle and registers the RX
 * callback; it must run after the ext stream is enabled and before
 * x6200_flow_start(), and returns false (PulseAudio kept) if it cannot.
 * audio_ext_shutdown() drains and closes the handle.
 */
bool audio_ext_start(void);
void audio_ext_shutdown(void);
bool audio_is_ext(void);

/*
 * Route arbitration. Only one route per direction is active at a time (RX:
 * DEMOD or MIC; TX: PLAY or TXIN). Each caller that needs a route takes it
 * while it needs it and releases it after; the library route follows the
 * requesters (MIC wins over DEMOD, TXIN over PLAY) and the firmware's I2C mask
 * is written here in step.
 */
void audio_ext_route_acquire(uint32_t route);
void audio_ext_route_release(uint32_t route);

/* True while the ext stream's TX route is TXIN (a transmission holds it):
 * speaker playback must not take the route away from the modulator. */
bool audio_is_tx_active(void);

/*
 * Tap of the audio the ext stream sends to the radio, mono float at `rate`.
 * Used where a consumer cannot read the codec's PulseAudio monitor (the app
 * waterfall's TX rows). Returns true when the ext stream took the tap, so the
 * caller does not start a PulseAudio monitor; false means it must. Passing
 * cb = NULL removes the tap.
 */
typedef void (*audio_tx_monitor_cb_t)(size_t n, const float *samples, void *user);
bool audio_ext_set_tx_monitor(audio_tx_monitor_cb_t cb, uint32_t rate, void *user);

#ifdef __cplusplus
}
#endif
