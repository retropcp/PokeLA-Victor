#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Online push-to-talk voice chat powered by SDL3 audio + libopus (16 kHz mono, 20 ms frames).
// Always compiles cleanly even when libopus headers aren't present (no-op fallback).

#define NET_VOICE_SAMPLE_RATE 16000
#define NET_VOICE_FRAME_MS    20
#define NET_VOICE_FRAME_SAMP  (NET_VOICE_SAMPLE_RATE * NET_VOICE_FRAME_MS / 1000) // 320 samples
#define NET_VOICE_MAX_PKT     400

typedef void (*NetVoiceSendFn)(const uint8_t *opus_data, uint16_t len);

// Recording device enumeration (index 0 is always "Auto (Default)").
int         net_voice_device_count(void);
const char *net_voice_device_name(int idx);
int         net_voice_device_index_by_name(const char *saved_name);
void        net_voice_refresh_devices(void);

// Lifecycle & frame tick (call from UI thread).
void net_voice_set_send_fn(NetVoiceSendFn fn);
void net_voice_set_config(bool user_mic_enabled, const char *device_name, bool ptt_active, bool lobby_allowed);
void net_voice_tick(void);
void net_voice_stop(void);
void net_voice_on_packet(uint64_t src_uid, const uint8_t *opus_data, uint16_t len);

// Speaking status indicators (for live UI glow).
bool net_voice_self_speaking(void);
bool net_voice_is_speaking(uint64_t uid);
bool net_voice_available(void);

#ifdef __cplusplus
}
#endif
