/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6100 LVGL GUI
 *
 *  Copyright (c) 2022-2023 Belousov Oleg aka R1CBU
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include <alsa/asoundlib.h>
#include <alsa/mixer.h>

#include <aether_radio/x6200_control/control.h>
#include <aether_radio/x6200_control/low/flow.h>

#include <liquid/liquid.h>

#include "lvgl/lvgl.h"
#include "audio.h"
#include "meter.h"
#include "dsp.h"
#include "cfg/cfg_api.h"

#define AUDIO_RATE_MS   30

/* Rate converter for the ext stream's TX side. Integer divisors use a liquid
 * polyphase decimator/interpolator (unity gain by scaling); any other ratio
 * uses the multi-stage arbitrary resampler. All state is per-instance. */
typedef struct {
    firdecim_rrrf  decim;
    firinterp_rrrf interp;
    unsigned       ratio;
    msresamp_rrrf  ms;
    float         *carry;
    size_t         carry_n;
    size_t         carry_cap;
    bool           ready;
} rate_conv_t;

static bool   rate_conv_init(rate_conv_t *rc, uint32_t in_rate, uint32_t out_rate);
static void   rate_conv_free(rate_conv_t *rc);
static size_t rate_conv_max_out(rate_conv_t *rc, size_t n);
static size_t rate_conv_process(rate_conv_t *rc, const float *in, size_t n, float *out);

static pa_threaded_mainloop *mloop;
static pa_mainloop_api      *mlapi;
static pa_context           *ctx;

struct audio_player_s {
    pa_stream *stream;
    int is_paused;

    /* Ext UART playback. `ext` marks a radio player whose audio is sent
     * over the flow link; `pulse_only` marks a PulseAudio sink (Bluetooth),
     * which never uses the UART. `txin` marks a TX-injection player (the
     * wfview LAN player): it holds the TXIN route while it lives. */
    bool            ext;
    bool            pulse_only;
    bool            txin;
    uint32_t        rate;
    uint32_t        ch;
    rate_conv_t     conv;
    float          *in_buf;
    float          *out_buf;
    size_t          in_cap;
    size_t          out_cap;
    int16_t        *pcm_buf;
    size_t          pcm_cap;
    pthread_mutex_t mux;
};

static char      *default_play_device = "alsa_output.platform-sound.stereo-fallback";
static audio_player_t default_player;

static pa_stream            *capture_stm;
static char                 *capture_device = "alsa_input.platform-sound.stereo-fallback";

static pa_stream            *monitor_stm = NULL;

static float                peak_db = -60.0f;

/* Ext UART audio state. Only the radio's own paths (RX to the DSP, TX to
 * the modulator, speaker playback) move to the flow link; Bluetooth sinks
 * keep PulseAudio. */
static x6200_flow_audio_t *audio_h = NULL;
static bool             ext_up = false;
static uint32_t         ext_rate = 24000;
static uint32_t         rx_frame = 64;

/* Route arbitration: one route per direction, chosen from the requesters.
 * play_ref also marks that speaker playback is the app's intent (a player that
 * is not a TX-injection one writes to PLAY while it is held). */
static pthread_mutex_t  route_mux = PTHREAD_MUTEX_INITIALIZER;
static int              mic_ref = 0;
static int              play_ref = 0;
static int              txin_ref = 0;
static uint32_t         cur_rx = X6200_ROUTE_DEMOD;
static uint32_t         cur_tx = 0;

static float            rec_gain = 1.0f;
static int16_t         *rx_pcm;

/* Tap of the outgoing ext audio, for consumers that used to read the codec's
 * PulseAudio monitor (the app waterfall's TX rows). */
static pthread_mutex_t       tx_tap_mux = PTHREAD_MUTEX_INITIALIZER;
static audio_tx_monitor_cb_t tx_tap_cb = NULL;
static void                 *tx_tap_user = NULL;
static uint32_t              tx_tap_rate = 0;
static rate_conv_t           tx_tap_conv;
static float                *tx_tap_out = NULL;
static size_t                tx_tap_out_cap = 0;

static pa_stream *player_stream_create(uint32_t sample_rate, uint32_t ch, const char *name);
static void record_monitor_setup();

static int  ext_player_send(audio_player_t *player, const int16_t *samples_buf, size_t samples);
static void ext_player_wait(audio_player_t *player);
static void ext_player_free(audio_player_t *player);

static void on_state_change(pa_context *c, void *userdata) {
    pa_threaded_mainloop_signal(mloop, 0);
}

static void read_callback(pa_stream *s, size_t nbytes, void *udata) {
    int16_t *buf = NULL;

    pa_stream_peek(s, (const void**) &buf, &nbytes);
    dsp_put_audio_samples(nbytes / 2, buf);
    pa_stream_drop(s);
}

/* ---- Ext UART audio ---- */

static float db_to_linear(float db) {
    return exp10f(db / 20.0f);
}

/* PLAY is the app's speaker playback; a player that only injects TX holds the
 * TXIN route itself. With no playback intent and no TXIN holder there is no TX
 * route and frames are dropped. */
static uint32_t player_route_want(const audio_player_t *player) {
    if (player && player->txin) {
        return X6200_ROUTE_TXIN;
    }
    return play_ref > 0 ? X6200_ROUTE_PLAY : X6200_ROUTE_TXIN;
}

void audio_player_set_tx(audio_player_t *player, bool tx) {
    if (!player || player->txin == tx) {
        return;
    }
    player->txin = tx;
    if (tx) {
        audio_ext_route_acquire(X6200_ROUTE_TXIN);
    } else {
        audio_ext_route_release(X6200_ROUTE_TXIN);
    }
}

bool audio_ext_set_tx_monitor(audio_tx_monitor_cb_t cb, uint32_t rate, void *user) {
    if (!ext_up) {
        return false;
    }

    pthread_mutex_lock(&tx_tap_mux);

    rate_conv_free(&tx_tap_conv);
    if (cb && rate && rate != ext_rate) {
        rate_conv_init(&tx_tap_conv, ext_rate, rate);
    }
    tx_tap_rate = rate;

    tx_tap_cb   = cb;
    tx_tap_user = user;

    pthread_mutex_unlock(&tx_tap_mux);
    return true;
}

/* Write the firmware's I2C route mask (cmd 4) in step with the flow routes. */
static void i2c_mask_update(void) {
    if (ext_up) {
        x6200_control_ext_set_routes(cur_rx | cur_tx);
    }
}

static int16_t float_to_s16(float v) {
    float x = v * 32767.0f;
    if (x > 32767.0f) return 32767;
    if (x < -32767.0f) return -32767;
    return (int16_t)x;
}

/* One RX frame from the ext stream (library dispatcher thread). The route
 * is whatever the radio uses (DEMOD for listening, MIC for recording or a CPU
 * processing mode); both feed the receive chain. The frame is at the native
 * stream rate; the DSP interpolates it up to AUDIO_CAPTURE_RATE. */
static void ext_audio_cb(x6200_audio_route_t route, uint8_t seq, const int16_t *samples, size_t count,
                            void *user) {
    (void)route;
    (void)seq;
    (void)user;

    if (samples == NULL || count == 0) {
        return;
    }
    if (count > rx_frame) {
        count = rx_frame;
    }

    float peak = 0.0f;

    for (size_t i = 0; i < count; i++) {
        float v = (samples[i] / 32768.0f) * rec_gain;
        float a = fabsf(v);

        if (a > peak) {
            peak = a;
        }
        rx_pcm[i] = float_to_s16(v);
    }

    if (peak > 1.0f) {
        peak = 1.0f;
    }
    peak_db = 20.0f * log10f(peak);

    dsp_put_audio_samples(count, rx_pcm);
}

static void pulse_radio_teardown(void) {
    if (mloop) {
        pa_threaded_mainloop_lock(mloop);

        if (default_player.stream) {
            pa_stream_disconnect(default_player.stream);
            pa_stream_unref(default_player.stream);
            default_player.stream = NULL;
            default_player.is_paused = true;
        }
        if (capture_stm) {
            pa_stream_disconnect(capture_stm);
            pa_stream_unref(capture_stm);
            capture_stm = NULL;
        }
        if (monitor_stm) {
            pa_stream_disconnect(monitor_stm);
            pa_stream_unref(monitor_stm);
            monitor_stm = NULL;
        }

        pa_threaded_mainloop_unlock(mloop);
    }

    default_player.ext = true;
    default_player.rate   = AUDIO_PLAY_RATE;
    default_player.ch     = 1;
}

bool audio_is_ext(void) {
    return ext_up;
}

bool audio_is_tx_active(void) {
    return ext_up && cur_tx == X6200_ROUTE_TXIN;
}

/* Reset the RX resampler when the radio starts a new receive stream (open, or
 * after a route change). Runs on the library's audio dispatcher thread. */
static void audio_event_cb(x6200_audio_route_t route, uint32_t events, void *user) {
    (void)route;
    (void)user;

    if (events & X6200_AUDIO_EVENT_STREAM_START) {
        dsp_audio_input_reset();
    }
}

static void rx_buffers_free(void) {
    free(rx_pcm);
    rx_pcm = NULL;
}

bool audio_ext_start(void) {
    if (ext_up) {
        return true;
    }

    audio_h = x6200_flow_audio_open(X6200_ROUTE_DEMOD, 0);
    if (!audio_h) {
        LV_LOG_ERROR("Ext stream: audio open failed");
        return false;
    }

    ext_rate = x6200_flow_audio_rate();
    rx_frame = x6200_flow_frame_samples();
    if (ext_rate == 0 || rx_frame == 0) {
        x6200_flow_audio_close(audio_h);
        audio_h = NULL;
        return false;
    }

    rx_pcm = malloc(sizeof(int16_t) * rx_frame);
    if (!rx_pcm) {
        rx_buffers_free();
        x6200_flow_audio_close(audio_h);
        audio_h = NULL;
        return false;
    }

    dsp_set_audio_input_rate(ext_rate);

    cur_rx = X6200_ROUTE_DEMOD;
    cur_tx = 0;
    rec_gain = db_to_linear(param_f_get(cfg.audio.rec_gain_db()));
    peak_db         = -60.0f;

    x6200_flow_audio_set_event_callback(audio_h, audio_event_cb, NULL);
    x6200_flow_set_audio_callback(ext_audio_cb, NULL);
    ext_up = true;
    pulse_radio_teardown();
    i2c_mask_update();

    LV_LOG_INFO("Ext stream: audio %u Hz, %u samples/frame", ext_rate, rx_frame);
    return true;
}

void audio_ext_shutdown(void) {
    if (!ext_up) {
        return;
    }

    x6200_flow_set_audio_callback(NULL, NULL);
    if (audio_h) {
        x6200_flow_audio_drain(audio_h, 500);
        x6200_flow_audio_close(audio_h);
        audio_h = NULL;
    }
    rx_buffers_free();
    dsp_set_audio_input_rate(AUDIO_CAPTURE_RATE);
    ext_up = false;
}

static void recompute_rx_locked(void) {
    uint32_t want = mic_ref > 0 ? X6200_ROUTE_MIC : X6200_ROUTE_DEMOD;

    if (want == cur_rx) {
        return;
    }
    if (audio_h) {
        x6200_flow_audio_set_rx(audio_h, want);
    }
    cur_rx = want;
    i2c_mask_update();
}

static void recompute_tx_locked(void) {
    uint32_t want = (txin_ref > 0) ? X6200_ROUTE_TXIN : (play_ref > 0 ? X6200_ROUTE_PLAY : 0);

    if (want == cur_tx) {
        return;
    }
    if (cur_tx != 0 && audio_h) {
        x6200_flow_audio_drain(audio_h, 200);
    }
    if (audio_h) {
        x6200_flow_audio_set_tx(audio_h, want);
    }
    cur_tx = want;
    i2c_mask_update();
}

void audio_ext_route_acquire(uint32_t route) {
    if (!ext_up) {
        return;
    }

    pthread_mutex_lock(&route_mux);
    switch (route) {
        case X6200_ROUTE_MIC:  mic_ref++;  break;
        case X6200_ROUTE_TXIN: txin_ref++; break;
        case X6200_ROUTE_PLAY: play_ref++; break;
        default: break;
    }
    recompute_rx_locked();
    recompute_tx_locked();
    pthread_mutex_unlock(&route_mux);
}

void audio_ext_route_release(uint32_t route) {
    if (!ext_up) {
        return;
    }

    pthread_mutex_lock(&route_mux);
    switch (route) {
        case X6200_ROUTE_MIC:  if (mic_ref > 0)  mic_ref--;  break;
        case X6200_ROUTE_TXIN: if (txin_ref > 0) txin_ref--; break;
        case X6200_ROUTE_PLAY: if (play_ref > 0) play_ref--; break;
        default: break;
    }
    recompute_rx_locked();
    recompute_tx_locked();
    pthread_mutex_unlock(&route_mux);
}

void audio_init() {
    audio_set_rec_vol(0.0f);
    audio_set_play_vol(0.0f);

    pthread_mutex_init(&default_player.mux, NULL);
    default_player.rate = AUDIO_PLAY_RATE;
    default_player.ch   = 1;

    mloop = pa_threaded_mainloop_new();
    pa_threaded_mainloop_start(mloop);

    mlapi = pa_threaded_mainloop_get_api(mloop);
    ctx = pa_context_new(mlapi, "X6200 GUI");

    pa_threaded_mainloop_lock(mloop);
    pa_context_set_state_callback(ctx, on_state_change, NULL);
    pa_context_connect(ctx, NULL, 0, NULL);
    pa_threaded_mainloop_unlock(mloop);

    while (PA_CONTEXT_READY != pa_context_get_state(ctx))  {
        pa_threaded_mainloop_wait(mloop);
    }

    LV_LOG_USER("Conected");

    /* Default player */
    default_player.stream = player_stream_create(AUDIO_PLAY_RATE, 1, "X6200 GUI default player");
    if (!default_player.stream) {
        LV_LOG_ERROR("pa_stream_connect_playback() failed: %s", pa_strerror(pa_context_errno(ctx)));
    } else {
        // Pause
        pa_stream_cork(default_player.stream, 1, NULL, NULL);
        default_player.is_paused = true;
    }


    pa_buffer_attr  attr;

    pa_sample_spec  spec = {
        .format = PA_SAMPLE_S16NE,
        .channels = 1
    };

    memset(&attr, 0xff, sizeof(attr));
    int res;

    /* Capture */

    spec.rate = AUDIO_CAPTURE_RATE,
    attr.fragsize = attr.tlength = pa_usec_to_bytes(AUDIO_RATE_MS * PA_USEC_PER_MSEC, &spec);

    capture_stm = pa_stream_new(ctx, "X6200 GUI Capture", &spec, NULL);

    pa_threaded_mainloop_lock(mloop);
    pa_stream_set_read_callback(capture_stm, read_callback, NULL);
    /* DONT_MOVE: module-switch-on-connect would otherwise move the
     * receiver audio to a Bluetooth headset microphone. */
    res = pa_stream_connect_record(capture_stm, capture_device, &attr,
                                   PA_STREAM_DONT_MOVE | PA_STREAM_ADJUST_LATENCY);
    if (res < 0) {
        LV_LOG_ERROR("pa_stream_connect_record() failed: %s", pa_strerror(pa_context_errno(ctx)));
    }
    pa_threaded_mainloop_unlock(mloop);

    record_monitor_setup();
}

void audio_mixer_setup(x6100_base_ver_t base_ver) {
    if (ext_up) {
        /* The codec's levels are the firmware's job on the UART audio path. */
        return;
    }

    int res;
    // overall level
    res = system("amixer sset 'Headphone',0 63,63"); // max output level
    // Play level from app to radio (for FT8)
    res = system("amixer sset 'AIF1 DA0',0 160,160");

    // capture audio from radio
    res = system("amixer sset 'Mic1',0 0,0 cap");
    // mic boost
    if (base_ver.rev >= 12) {
        // no need for mic boost on r12 and later
        res = system("amixer sset 'Mic1 Boost',0 0");
    } else {
        res = system("amixer sset 'Mic1 Boost',0 1");
    }
    // disable capturing from mixer
    res = system("amixer sset 'Mixer',0 nocap");
    res = system("amixer sset 'ADC Gain',0 3");
    res = system("amixer sset 'AIF1 AD0',0 160,160");
    res = system("amixer sset 'AIF1 AD0 Stereo',0 'Mix Mono'"); // Another option - Sum Mono
    res = system("amixer sset 'AIF1 Data Digital ADC',0 cap");
}

int audio_play(int16_t *samples_buf, size_t samples) {
    audio_player_send(&default_player, samples_buf, samples);
}

void audio_play_wait() {
    audio_player_wait(&default_player);
}

static void stream_write_callback(pa_stream *stream, size_t length, void *userdata) {
    pa_threaded_mainloop_signal(mloop, 0);
}

static pa_stream *player_stream_create(uint32_t sample_rate, uint32_t ch, const char *name) {
    pa_buffer_attr  attr;

    pa_sample_spec  spec = {
        .format = PA_SAMPLE_S16NE,
        .channels = ch
    };

    memset(&attr, 0xff, sizeof(attr));
    int res;

    spec.rate = sample_rate,
    attr.fragsize = pa_usec_to_bytes(AUDIO_RATE_MS * PA_USEC_PER_MSEC, &spec);
    attr.tlength = attr.fragsize * 8;

    pa_stream *stream = pa_stream_new(ctx, name, &spec, NULL);

    pa_threaded_mainloop_lock(mloop);
    /* DONT_MOVE: this is the modem TX audio; moved to a Bluetooth
     * speaker the transmitter got nothing. */
    res = pa_stream_connect_playback(stream, default_play_device, &attr,
                                     PA_STREAM_DONT_MOVE | PA_STREAM_ADJUST_LATENCY, NULL, NULL);
    if (res < 0) {
        return NULL;
    }
    pa_stream_set_write_callback(stream, stream_write_callback, NULL);
    pa_threaded_mainloop_unlock(mloop);
    return stream;
}

audio_player_t *audio_create_player(uint32_t sample_rate, uint32_t ch) {
    audio_player_t *player = calloc(1, sizeof(audio_player_t));
    if (!player) return NULL;

    pthread_mutex_init(&player->mux, NULL);
    player->rate = sample_rate;
    player->ch   = ch;

    if (ext_up) {
        /* Radio codec over UART: no PulseAudio stream, sent via the handle. */
        player->ext = true;
        return player;
    }

    player->stream = player_stream_create(sample_rate, ch, "X6200 GUI player");
    if (!player->stream) {
        LV_LOG_ERROR("pa_stream_connect_playback() failed: %s", pa_strerror(pa_context_errno(ctx)));
        free(player);
        return NULL;
    }

    // Pause
    pa_threaded_mainloop_lock(mloop);
    pa_stream_cork(player->stream, 1, NULL, NULL);
    pa_threaded_mainloop_unlock(mloop);
    player->is_paused = true;
    return player;
}

audio_player_t *audio_get_player(uint32_t sample_rate, uint32_t ch) {
    if ((sample_rate == AUDIO_PLAY_RATE) && (ch == 1)) return &default_player;
    return audio_create_player(sample_rate, ch);
}

/* Bluetooth listening plays TTS, the voice message preview and
 * recordings on the headphones' sink instead of the radio's codec.
 * DONT_MOVE: if the headphones go away the stream ends rather than
 * landing on the modulator input. */
audio_player_t *audio_create_player_on(const char *device, uint32_t sample_rate, uint32_t ch) {
    pa_buffer_attr  attr;
    pa_sample_spec  spec = {
        .format = PA_SAMPLE_S16NE,
        .rate = sample_rate,
        .channels = ch
    };
    audio_player_t *player;
    pa_stream      *stream;

    if (!device || !ctx || !mloop) return NULL;

    memset(&attr, 0xff, sizeof(attr));
    attr.fragsize = pa_usec_to_bytes(AUDIO_RATE_MS * PA_USEC_PER_MSEC, &spec);
    attr.tlength = attr.fragsize * 8;

    player = calloc(1, sizeof(audio_player_t));
    if (!player) return NULL;

    pthread_mutex_init(&player->mux, NULL);
    player->pulse_only = true;
    player->rate       = sample_rate;
    player->ch         = ch;

    pa_threaded_mainloop_lock(mloop);
    stream = pa_stream_new(ctx, "X6200 GUI BT player", &spec, NULL);
    if (!stream ||
        pa_stream_connect_playback(stream, device, &attr,
                                   PA_STREAM_DONT_MOVE | PA_STREAM_ADJUST_LATENCY, NULL, NULL) < 0) {
        if (stream) pa_stream_unref(stream);
        pa_threaded_mainloop_unlock(mloop);
        free(player);
        LV_LOG_ERROR("BT player on %s failed", device);
        return NULL;
    }
    pa_stream_set_write_callback(stream, stream_write_callback, NULL);
    pa_stream_cork(stream, 1, NULL, NULL);
    pa_threaded_mainloop_unlock(mloop);

    player->stream = stream;
    player->is_paused = true;
    return player;
}

int audio_player_send(audio_player_t *player, int16_t *samples_buf, size_t samples) {
    if (!player) return -1;

    if (ext_up && player->ext && !player->pulse_only) {
        return ext_player_send(player, samples_buf, samples);
    }

    if (player->is_paused) {
        pa_threaded_mainloop_lock(mloop);
        pa_stream_cork(player->stream, 0, NULL, NULL);
        pa_threaded_mainloop_unlock(mloop);
        player->is_paused = false;
    }

    uint8_t *src_ptr = (uint8_t *)samples_buf;
    size_t bytes_left = samples * 2;

    int res = 0;
    while (bytes_left > 0) {
        pa_threaded_mainloop_lock(mloop);
        size_t writable_size = pa_stream_writable_size(player->stream);

        if (writable_size == 0) {
            // Wait for buffer
            pa_threaded_mainloop_wait(mloop);
            pa_threaded_mainloop_unlock(mloop);
            continue;
        }
        size_t chunk_size = (bytes_left < writable_size) ? bytes_left : writable_size;

        res = pa_stream_write(player->stream, src_ptr, chunk_size, NULL, 0, PA_SEEK_RELATIVE);
        pa_threaded_mainloop_unlock(mloop);

        if (res < 0) {
            LV_LOG_ERROR("pa_stream_write() failed: %s", pa_strerror(pa_context_errno(ctx)));
            break;
        }

        src_ptr += chunk_size;
        bytes_left -= chunk_size;
    }
    return res;
}

static void stream_drain_callback(pa_stream *s, int success, void *userdata) {
    pa_threaded_mainloop_signal(mloop, 0);
}

void audio_player_wait(audio_player_t *player) {
    if (!player) return;

    if (ext_up && player->ext && !player->pulse_only) {
        ext_player_wait(player);
        return;
    }

    pa_operation *op;
    int r;
    pa_threaded_mainloop_lock(mloop);
    op = pa_stream_drain(player->stream, stream_drain_callback, NULL);

    if (op) {
        while (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
            pa_threaded_mainloop_wait(mloop);
        }
        pa_operation_unref(op);
    }
    if (!player->is_paused) {
        pa_stream_cork(player->stream, 1, NULL, NULL);
        player->is_paused = true;
    }

    pa_threaded_mainloop_unlock(mloop);
}

void audio_player_release(audio_player_t *player) {
    if (!player) return;

    if (player == &default_player) return;

    if (player->ext || !player->stream) {
        ext_player_free(player);
        return;
    }

    pa_stream_disconnect(player->stream);

    pa_stream_set_write_callback(player->stream, NULL, NULL);
    pa_stream_set_read_callback(player->stream, NULL, NULL);
    pa_stream_set_state_callback(player->stream, NULL, NULL);

    pa_stream_unref(player->stream);

    pthread_mutex_destroy(&player->mux);
    free(player);
}

static bool float_buffer_grow(float **buf, size_t *cap, size_t need) {
    if (*cap >= need) {
        return true;
    }
    float *grown = realloc(*buf, sizeof(float) * need);
    if (!grown) {
        return false;
    }
    *buf = grown;
    *cap = need;
    return true;
}

/* ---- Rate conversion (liquid) ---- */

static bool rate_conv_init(rate_conv_t *rc, uint32_t in_rate, uint32_t out_rate) {
    memset(rc, 0, sizeof(*rc));

    if (in_rate == 0 || out_rate == 0 || in_rate == out_rate) {
        return false;
    }

    if (in_rate % out_rate == 0) {
        unsigned m = in_rate / out_rate;
        if (m >= 2) {
            rc->decim = firdecim_rrrf_create_kaiser(m, 7, 60.0f);
            if (!rc->decim) {
                return false;
            }
            firdecim_rrrf_set_scale(rc->decim, 1.0f / (float)m);
            rc->ratio = m;
            rc->ready = true;
            return true;
        }
    }

    if (out_rate % in_rate == 0) {
        unsigned m = out_rate / in_rate;
        if (m >= 2) {
            rc->interp = firinterp_rrrf_create_kaiser(m, 7, 60.0f);
            if (!rc->interp) {
                return false;
            }
            rc->ratio = m;
            rc->ready = true;
            return true;
        }
    }

    rc->ms = msresamp_rrrf_create((float)out_rate / (float)in_rate, 60.0f);
    rc->ready = rc->ms != NULL;
    return rc->ready;
}

static void rate_conv_free(rate_conv_t *rc) {
    if (rc->decim)  firdecim_rrrf_destroy(rc->decim);
    if (rc->interp) firinterp_rrrf_destroy(rc->interp);
    if (rc->ms)     msresamp_rrrf_destroy(rc->ms);
    free(rc->carry);
    memset(rc, 0, sizeof(*rc));
}

static size_t rate_conv_max_out(rate_conv_t *rc, size_t n) {
    if (rc->decim)  return n / rc->ratio + 2;
    if (rc->interp) return n * rc->ratio + 2;
    if (rc->ms) {
        double r = msresamp_rrrf_get_rate(rc->ms);
        return (size_t)(2.0 * r * (double)n + 2.0) + 16;
    }
    return n;
}

static bool rate_conv_carry(rate_conv_t *rc, const float *in, size_t n) {
    if (rc->carry_n + n > rc->carry_cap) {
        size_t need = rc->carry_n + n;
        float *grown = realloc(rc->carry, sizeof(float) * need);
        if (!grown) {
            return false;
        }
        rc->carry     = grown;
        rc->carry_cap = need;
    }
    memcpy(rc->carry + rc->carry_n, in, sizeof(float) * n);
    rc->carry_n += n;
    return true;
}

static size_t rate_conv_process(rate_conv_t *rc, const float *in, size_t n, float *out) {
    if (rc->decim) {
        if (!rate_conv_carry(rc, in, n)) {
            return 0;
        }
        size_t out_n = rc->carry_n / rc->ratio;
        if (out_n == 0) {
            return 0;
        }
        firdecim_rrrf_execute_block(rc->decim, rc->carry, (unsigned)out_n, out);
        size_t used = out_n * rc->ratio;
        rc->carry_n -= used;
        if (rc->carry_n) {
            memmove(rc->carry, rc->carry + used, sizeof(float) * rc->carry_n);
        }
        return out_n;
    }
    if (rc->interp) {
        firinterp_rrrf_execute_block(rc->interp, (float *)in, (unsigned)n, out);
        return n * rc->ratio;
    }
    if (rc->ms) {
        unsigned ny = 0;
        msresamp_rrrf_execute(rc->ms, (float *)in, (unsigned)n, out, &ny);
        return ny;
    }
    memcpy(out, in, sizeof(float) * n);
    return n;
}

/* Feed the registered tap with the outgoing ext audio, resampled to the
 * tap's rate. Runs on the sending thread. */
static void tx_tap_feed(const float *samples, size_t count) {
    pthread_mutex_lock(&tx_tap_mux);

    if (!tx_tap_cb) {
        pthread_mutex_unlock(&tx_tap_mux);
        return;
    }

    const float *out = samples;
    size_t       n   = count;

    if (tx_tap_conv.ready) {
        size_t need = rate_conv_max_out(&tx_tap_conv, count);
        if (!float_buffer_grow(&tx_tap_out, &tx_tap_out_cap, need)) {
            pthread_mutex_unlock(&tx_tap_mux);
            return;
        }
        n   = rate_conv_process(&tx_tap_conv, samples, count, tx_tap_out);
        out = tx_tap_out;
    }

    tx_tap_cb(n, out, tx_tap_user);
    pthread_mutex_unlock(&tx_tap_mux);
}

static bool pcm_buffer_grow(int16_t **buf, size_t *cap, size_t need) {
    if (*cap >= need) {
        return true;
    }
    int16_t *grown = realloc(*buf, sizeof(int16_t) * need);
    if (!grown) {
        return false;
    }
    *buf = grown;
    *cap = need;
    return true;
}

/* Downmix to mono, resample to the stream rate, then feed the handle; the
 * library buffers partial frames, paces to the negotiated rate and assigns the
 * sequence. */
static int ext_player_send(audio_player_t *player, const int16_t *samples_buf, size_t samples) {
    uint32_t ch     = player->ch ? player->ch : 1;
    size_t   frames = samples / ch;

    if (frames == 0) {
        return 0;
    }

    uint32_t route = player_route_want(player);

    if (route != cur_tx || audio_h == NULL) {
        /* A different route is active (e.g. a voice prompt while a TX is on):
         * never send it to the wrong destination. */
        static bool logged;
        if (!logged) {
            logged = true;
            LV_LOG_WARN("Ext stream: TX dropped (want 0x%x, active 0x%x)", route, cur_tx);
        }
        return 0;
    }

    if (!float_buffer_grow(&player->in_buf, &player->in_cap, frames)) {
        return -1;
    }

    float inv = 1.0f / (32768.0f * (float)ch);

    for (size_t f = 0; f < frames; f++) {
        int32_t sum = 0;
        for (uint32_t c = 0; c < ch; c++) {
            sum += samples_buf[f * ch + c];
        }
        player->in_buf[f] = (float)sum * inv;
    }

    if (player->rate && player->rate != ext_rate && !player->conv.ready) {
        rate_conv_init(&player->conv, player->rate, ext_rate);
    }

    const float *src = player->in_buf;
    size_t       n   = frames;

    if (player->conv.ready) {
        size_t need = rate_conv_max_out(&player->conv, frames);
        if (!float_buffer_grow(&player->out_buf, &player->out_cap, need)) {
            return -1;
        }
        n   = rate_conv_process(&player->conv, player->in_buf, frames, player->out_buf);
        src = player->out_buf;
    }

    float gain = (route == X6200_ROUTE_PLAY) ? db_to_linear(param_f_get(cfg.audio.play_gain_db())) : 1.0f;

    if (!pcm_buffer_grow(&player->pcm_buf, &player->pcm_cap, n)) {
        return -1;
    }

    pthread_mutex_lock(&player->mux);

    for (size_t i = 0; i < n; i++) {
        player->pcm_buf[i] = float_to_s16(src[i] * gain);
    }

    size_t off = 0;
    int    rc  = 0;

    while (off < n) {
        int r = x6200_flow_audio_write(audio_h, player->pcm_buf + off, n - off, 100);

        if (r >= 0) {
            off += (size_t)r;
            continue;
        }
        if (r == X6200_AUDIO_ERR_TIMEOUT) {
            continue; /* queue full: retry the same samples */
        }
        if (r == X6200_AUDIO_ERR_SUSPENDED || r == X6200_AUDIO_ERR_NOT_RUNNING) {
            break; /* firmware update / stream stopped: drop silently */
        }
        rc = -1;
        break;
    }

    pthread_mutex_unlock(&player->mux);

    tx_tap_feed(src, n);
    return rc;
}

static void ext_player_wait(audio_player_t *player) {
    (void)player;
    if (audio_h) {
        x6200_flow_audio_drain(audio_h, 500);
    }
}

static void ext_player_free(audio_player_t *player) {
    if (player->txin) {
        audio_ext_route_release(X6200_ROUTE_TXIN);
    }
    rate_conv_free(&player->conv);
    free(player->in_buf);
    free(player->out_buf);
    free(player->pcm_buf);
    pthread_mutex_destroy(&player->mux);
    free(player);
}

void audio_gain_db(int16_t *buf, size_t samples, float gain, int16_t *out) {
    float scale = exp10f(gain / 20.0f);

    for (uint16_t i = 0; i < samples; i++) {
        int32_t x = buf[i] * scale;

        if (x > 32767) {
            x = 32767;
        }

        if (x < -32767) {
            x = -32767;
        }

        out[i] = x;
    }
}

void audio_gain_db_transition(int16_t *buf, size_t samples, float gain1, float gain2, int16_t *out) {
    float scale1 = exp10f(gain1 / 20.0f);
    float scale2 = exp10f(gain2 / 20.0f);
    float scale;
    for (uint16_t i = 0; i < samples; i++) {
        scale = scale1 + i * (scale2 - scale1) / samples;
        int32_t x = buf[i] * scale;

        if (x > 32767) {
            x = 32767;
        }

        if (x < -32767) {
            x = -32767;
        }

        out[i] = x;
    }
}

void audio_set_play_mode(audio_play_mode_t mode) {
    if (ext_up) {
        /* Speaker playback and the microphone are separate requests; keep the
         * counters balanced across mode changes (each mode is called once for
         * the same session). */
        static audio_play_mode_t prev = AUDIO_PLAY_OFF;
        bool was_play = prev == AUDIO_PLAY_ON || prev == AUDIO_PLAY_VOICE_REC;
        bool was_mic  = prev == AUDIO_PLAY_VOICE_REC;
        bool now_play = mode == AUDIO_PLAY_ON || mode == AUDIO_PLAY_VOICE_REC;
        bool now_mic  = mode == AUDIO_PLAY_VOICE_REC;

        prev = mode;

        if (now_play && !was_play) audio_ext_route_acquire(X6200_ROUTE_PLAY);
        else if (was_play && !now_play) audio_ext_route_release(X6200_ROUTE_PLAY);
        if (now_mic && !was_mic) audio_ext_route_acquire(X6200_ROUTE_MIC);
        else if (was_mic && !now_mic) audio_ext_route_release(X6200_ROUTE_MIC);
    }

    switch (mode)
    {
    case AUDIO_PLAY_OFF:
        x6100_control_record_set(false);
        x6100_control_hmic_set(param_i_get(cfg.hmic()));
        x6100_control_imic_set(param_i_get(cfg.imic()));
        break;

    case AUDIO_PLAY_ON:
        x6100_control_hmic_set(0);
    case AUDIO_PLAY_VOICE_REC:
        x6100_control_imic_set(0);
        x6100_control_record_set(true);
        break;

    default:
        break;
    }
}

float audio_set_play_vol(float db) {
    if (ext_up) {
        /* No codec in the path; callers fold the gain in digitally. */
        return 0.0f;
    }

    snd_mixer_t *handle;
    snd_mixer_selem_id_t *sid;
    const char *card = "default";
    const char *selem_name = "AIF1 DA0";

    snd_mixer_open(&handle, 0);
    snd_mixer_attach(handle, card);
    snd_mixer_selem_register(handle, NULL, NULL);
    snd_mixer_load(handle);

    snd_mixer_selem_id_alloca(&sid);
    snd_mixer_selem_id_set_index(sid, 0);
    snd_mixer_selem_id_set_name(sid, selem_name);
    snd_mixer_elem_t* elem = snd_mixer_find_selem(handle, sid);

    snd_mixer_selem_set_playback_dB_all(elem, (long)(db * 100.0f), 0);
    long db_long;
    snd_mixer_selem_get_playback_dB(elem, SND_MIXER_SCHN_MONO, &db_long);
    snd_mixer_close(handle);
    return (float)db_long / 100.0f;
}

float audio_set_rec_vol(float db) {
    if (ext_up) {
        /* Capture gain is applied to the RX frames before the DSP. */
        rec_gain = db_to_linear(db);
        return db;
    }

    snd_mixer_t *handle;
    snd_mixer_selem_id_t *sid;
    const char *card = "default";
    const char *selem_name = "ADC";

    snd_mixer_open(&handle, 0);
    snd_mixer_attach(handle, card);
    snd_mixer_selem_register(handle, NULL, NULL);
    snd_mixer_load(handle);

    snd_mixer_selem_id_alloca(&sid);
    snd_mixer_selem_id_set_index(sid, 0);
    snd_mixer_selem_id_set_name(sid, selem_name);
    snd_mixer_elem_t* elem = snd_mixer_find_selem(handle, sid);

    snd_mixer_selem_set_capture_dB_all(elem, (long)(db * 100.0f), 0);
    long db_long;
    snd_mixer_selem_get_capture_dB(elem, SND_MIXER_SCHN_MONO, &db_long);
    snd_mixer_close(handle);
    return (float) db_long / 100.0f;
}

float audio_get_peak_db() {
    return peak_db;
}

static void monitor_cb(pa_stream *s, size_t length, void *userdata) {
    const void *data;

    if (pa_stream_peek(s, &data, &length) < 0) {
        return;
    }

    if (!data || length < sizeof(float)) {
        /* No data available (can happen when the stream is corked) */
        pa_stream_drop(s);
        return;
    }
    float peak = *(const float *)data;
    pa_stream_drop(s);

    if (peak < 0.0)
        peak = 0.0;
    if (peak > 1.0)
        peak = 1.0;

    peak_db = 20.0f * log10f(peak);
    // printf("peak %f\n", peak_db);
}

static void record_monitor_setup() {

    pa_sample_spec spec = {
        .format   = PA_SAMPLE_FLOAT32,
        .channels = 1,
        .rate     = AUDIO_RATE_MS,
    };

    pa_buffer_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.fragsize  = sizeof(float); /* request one peak value per fragment */
    attr.maxlength = (uint32_t)-1;

    monitor_stm = pa_stream_new(ctx, "X6200 GUI Monitor", &spec, NULL);

    pa_threaded_mainloop_lock(mloop);
    pa_stream_set_read_callback(monitor_stm, monitor_cb, NULL);
    pa_stream_connect_record(monitor_stm, capture_device, &attr,
                             PA_STREAM_DONT_MOVE | PA_STREAM_PEAK_DETECT | PA_STREAM_ADJUST_LATENCY);
    pa_threaded_mainloop_unlock(mloop);
}
