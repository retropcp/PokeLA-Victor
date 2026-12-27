// Online push-to-talk voice chat: SDL3 capture/playback + libopus VoIP codec (16 kHz mono, 20 ms frames).
#include "net_voice.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_include)
  #if __has_include(<opus/opus.h>)
    #include <opus/opus.h>
    #define HAS_LIBOPUS 1
  #elif __has_include(<opus.h>)
    #include <opus.h>
    #define HAS_LIBOPUS 1
  #endif
#endif

#ifndef HAS_LIBOPUS
#define HAS_LIBOPUS 0
#endif

#define MAX_DEVS     16
#define MAX_SPEAKERS 8
#define SPEAK_HOLD_MS   260
#define SPEAK_MIN_RMS   900.0f  // ~-31 dBFS after DC removal (ignores hiss, fan hum, mic boost)
#define SPEAK_RX_MIN_RMS 650.0f

static struct {
    bool devices_scanned;
    int dev_count;
    char dev_names[MAX_DEVS][128];
    SDL_AudioDeviceID dev_ids[MAX_DEVS];

    NetVoiceSendFn send_fn;
    bool user_mic_on;
    bool lobby_allowed;
    bool ptt_active;
    char wanted_dev[128];
    char opened_dev[128];

    SDL_AudioStream *cap_stream;
#if HAS_LIBOPUS
    OpusEncoder *enc;
#endif
    uint64_t self_speak_until;
    float noise_floor;
    int speak_streak;

    struct {
        bool active;
        uint64_t uid;
#if HAS_LIBOPUS
        OpusDecoder *dec;
#endif
        SDL_AudioStream *play_stream;
        uint64_t last_rx_ms;
        uint64_t speak_until;
    } speakers[MAX_SPEAKERS];
} v;

static uint64_t v_now_ms(void) { return SDL_GetTicks(); }

void net_voice_refresh_devices(void) {
    v.devices_scanned = true;
    v.dev_count = 1;
    snprintf(v.dev_names[0], sizeof v.dev_names[0], "Auto (Default)");
    v.dev_ids[0] = SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return;
    }
    int n = 0;
    SDL_AudioDeviceID *list = SDL_GetAudioRecordingDevices(&n);
    if (!list) return;
    for (int i = 0; i < n && v.dev_count < MAX_DEVS; i++) {
        const char *nm = SDL_GetAudioDeviceName(list[i]);
        if (!nm || !nm[0]) continue;
        snprintf(v.dev_names[v.dev_count], sizeof v.dev_names[v.dev_count], "%s", nm);
        v.dev_ids[v.dev_count] = list[i];
        v.dev_count++;
    }
    SDL_free(list);
}

int net_voice_device_count(void) {
    if (!v.devices_scanned) net_voice_refresh_devices();
    return v.dev_count > 0 ? v.dev_count : 1;
}

const char *net_voice_device_name(int idx) {
    if (!v.devices_scanned) net_voice_refresh_devices();
    if (idx < 0 || idx >= v.dev_count) return "Auto (Default)";
    return v.dev_names[idx];
}

int net_voice_device_index_by_name(const char *saved_name) {
    if (!v.devices_scanned) net_voice_refresh_devices();
    if (!saved_name || !saved_name[0]) return 0;
    for (int i = 1; i < v.dev_count; i++)
        if (strcmp(v.dev_names[i], saved_name) == 0) return i;
    return 0;
}

bool net_voice_available(void) { return HAS_LIBOPUS != 0; }

void net_voice_set_send_fn(NetVoiceSendFn fn) { v.send_fn = fn; }

static float frame_rms_dc(const int16_t *pcm, int count) {
    if (!pcm || count <= 0) return 0.0f;
    double sum = 0.0;
    for (int i = 0; i < count; i++) sum += (double)pcm[i];
    double mean = sum / (double)count;
    double sq = 0.0;
    for (int i = 0; i < count; i++) {
        double s = (double)pcm[i] - mean;
        sq += s * s;
    }
    return (float)sqrt(sq / (double)count);
}

static void close_capture(void) {
    if (v.cap_stream) { SDL_DestroyAudioStream(v.cap_stream); v.cap_stream = NULL; }
#if HAS_LIBOPUS
    if (v.enc) { opus_encoder_destroy(v.enc); v.enc = NULL; }
#endif
    v.opened_dev[0] = 0;
    v.self_speak_until = 0;
    v.speak_streak = 0;
}

static void close_speaker(int idx) {
    if (v.speakers[idx].play_stream) {
        SDL_DestroyAudioStream(v.speakers[idx].play_stream);
        v.speakers[idx].play_stream = NULL;
    }
#if HAS_LIBOPUS
    if (v.speakers[idx].dec) {
        opus_decoder_destroy(v.speakers[idx].dec);
        v.speakers[idx].dec = NULL;
    }
#endif
    memset(&v.speakers[idx], 0, sizeof v.speakers[idx]);
}

void net_voice_stop(void) {
    close_capture();
    for (int i = 0; i < MAX_SPEAKERS; i++) close_speaker(i);
    v.self_speak_until = 0;
    v.ptt_active = false;
    v.lobby_allowed = false;
}

static bool open_capture(void) {
#if !HAS_LIBOPUS
    return false;
#else
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return false;
    }
    int idx = net_voice_device_index_by_name(v.wanted_dev);
    SDL_AudioDeviceID dev_id = v.dev_ids[idx];
    SDL_AudioSpec want = { SDL_AUDIO_S16, 1, NET_VOICE_SAMPLE_RATE };
    v.cap_stream = SDL_OpenAudioDeviceStream(dev_id, &want, NULL, NULL);
    if (!v.cap_stream && idx != 0) {
        v.cap_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &want, NULL, NULL);
    }
    if (!v.cap_stream) return false;
    int err = 0;
    v.enc = opus_encoder_create(NET_VOICE_SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (!v.enc || err != OPUS_OK) { close_capture(); return false; }
    opus_encoder_ctl(v.enc, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(v.enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(v.enc, OPUS_SET_DTX(1));
    snprintf(v.opened_dev, sizeof v.opened_dev, "%s", v.wanted_dev);
    v.noise_floor = 300.0f;
    v.speak_streak = 0;
    SDL_ResumeAudioStreamDevice(v.cap_stream);
    return true;
#endif
}

void net_voice_set_config(bool user_mic_enabled, const char *device_name, bool ptt_active, bool lobby_allowed) {
    v.user_mic_on = user_mic_enabled;
    v.lobby_allowed = lobby_allowed;
    v.ptt_active = ptt_active;
    const char *dn = device_name ? device_name : "";
    if (strcmp(v.wanted_dev, dn) != 0) {
        snprintf(v.wanted_dev, sizeof v.wanted_dev, "%s", dn);
        if (v.cap_stream) close_capture();
    }
    if (!lobby_allowed) {
        net_voice_stop();
    } else if (!user_mic_enabled || !ptt_active) {
        if (v.cap_stream) close_capture();
    }
}

void net_voice_tick(void) {
    uint64_t t = v_now_ms();
    for (int i = 0; i < MAX_SPEAKERS; i++) {
        if (v.speakers[i].active && t - v.speakers[i].last_rx_ms > 8000)
            close_speaker(i);
    }
    if (!v.lobby_allowed || !v.user_mic_on || !v.ptt_active || !v.send_fn) {
        if (v.cap_stream) close_capture();
        return;
    }
#if HAS_LIBOPUS
    if (!v.cap_stream && !open_capture()) return;
    int avail = SDL_GetAudioStreamAvailable(v.cap_stream);
    int frame_bytes = NET_VOICE_FRAME_SAMP * (int)sizeof(int16_t);
    int frames = 0;
    while (avail >= frame_bytes && frames < 4) {
        int16_t pcm[NET_VOICE_FRAME_SAMP];
        int got = SDL_GetAudioStreamData(v.cap_stream, pcm, frame_bytes);
        if (got < frame_bytes) break;
        avail -= got;
        frames++;
        // DC-removed RMS + adaptive noise-floor gate + 2-frame (40 ms) activation so open mic only lights while talking
        float rms = frame_rms_dc(pcm, NET_VOICE_FRAME_SAMP);
        if (v.noise_floor < 100.0f) v.noise_floor = 300.0f;
        float thresh = v.noise_floor * 3.0f;
        if (thresh < SPEAK_MIN_RMS) thresh = SPEAK_MIN_RMS;
        if (rms > thresh) {
            if (++v.speak_streak >= 2) v.self_speak_until = t + SPEAK_HOLD_MS;
        } else {
            v.speak_streak = 0;
            float alpha = (rms < v.noise_floor) ? 0.12f : 0.02f;
            v.noise_floor = v.noise_floor * (1.0f - alpha) + rms * alpha;
            if (v.noise_floor < 100.0f) v.noise_floor = 100.0f;
            if (v.noise_floor > 1800.0f) v.noise_floor = 1800.0f;
        }
        uint8_t enc_buf[NET_VOICE_MAX_PKT];
        int n = opus_encode(v.enc, pcm, NET_VOICE_FRAME_SAMP, enc_buf, sizeof enc_buf);
        if (n > 2 && n <= NET_VOICE_MAX_PKT)
            v.send_fn(enc_buf, (uint16_t)n);
    }
#else
    (void)t;
#endif
}

void net_voice_on_packet(uint64_t src_uid, const uint8_t *opus_data, uint16_t len) {
    if (!v.lobby_allowed || !opus_data || len == 0 || len > NET_VOICE_MAX_PKT) return;
#if !HAS_LIBOPUS
    (void)src_uid;
    return;
#else
    uint64_t t = v_now_ms();
    int slot = -1, free_slot = -1;
    for (int i = 0; i < MAX_SPEAKERS; i++) {
        if (v.speakers[i].active && v.speakers[i].uid == src_uid) { slot = i; break; }
        if (!v.speakers[i].active && free_slot < 0) free_slot = i;
    }
    if (slot < 0) {
        if (free_slot < 0) return;
        slot = free_slot;
        if (!SDL_WasInit(SDL_INIT_AUDIO)) {
            if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return;
        }
        int err = 0;
        OpusDecoder *dec = opus_decoder_create(NET_VOICE_SAMPLE_RATE, 1, &err);
        if (!dec || err != OPUS_OK) return;
        SDL_AudioSpec spec = { SDL_AUDIO_S16, 1, NET_VOICE_SAMPLE_RATE };
        SDL_AudioStream *ps = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (!ps) { opus_decoder_destroy(dec); return; }
        v.speakers[slot].active = true;
        v.speakers[slot].uid = src_uid;
        v.speakers[slot].dec = dec;
        v.speakers[slot].play_stream = ps;
        SDL_ResumeAudioStreamDevice(ps);
    }
    int16_t pcm[NET_VOICE_FRAME_SAMP * 2];
    int samples = opus_decode(v.speakers[slot].dec, opus_data, len, pcm, NET_VOICE_FRAME_SAMP * 2, 0);
    if (samples > 0) {
        SDL_PutAudioStreamData(v.speakers[slot].play_stream, pcm, samples * (int)sizeof(int16_t));
        v.speakers[slot].last_rx_ms = t;
        if (frame_rms_dc(pcm, samples) > SPEAK_RX_MIN_RMS)
            v.speakers[slot].speak_until = t + SPEAK_HOLD_MS;
    }
#endif
}

bool net_voice_self_speaking(void) { return v.lobby_allowed && v.user_mic_on && v_now_ms() < v.self_speak_until; }

bool net_voice_is_speaking(uint64_t uid) {
    if (!v.lobby_allowed) return false;
    uint64_t t = v_now_ms();
    for (int i = 0; i < MAX_SPEAKERS; i++)
        if (v.speakers[i].active && v.speakers[i].uid == uid && t < v.speakers[i].speak_until) return true;
    return false;
}
