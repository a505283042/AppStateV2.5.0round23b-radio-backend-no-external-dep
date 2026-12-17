#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "audio/audio.h"

struct AudioHlsAacSnapshot {
  bool open = false;
  bool transport_connected = false;
  bool waiting_for_data = false;
  bool reconnecting = false;
  bool eof = false;
  bool prefetch_complete = false;
  uint32_t available_bytes = 0;
  uint32_t buffer_capacity_bytes = 0;
  uint32_t last_data_ms = 0;
  uint32_t bitrate_kbps = 0;
  uint32_t sample_rate = 0;
  uint8_t channels = 0;
  uint32_t playlist_refresh_count = 0;
  uint32_t segment_count = 0;
  uint32_t dropped_segment_count = 0;
  char error[96] = {0};
};

// HLS live source: network prefetch task writes compressed AAC/TS bytes into PSRAM ring.
// AudioTask owns the decoder and I2S output.
bool audio_hls_aac_start_url(const char* url, uint32_t operation_id);
// Raw HTTP AAC-ADTS live stream source (single long-lived GET, no playlist/segments).
bool audio_hls_aac_start_raw_url(const char* url, uint32_t operation_id);
bool audio_hls_aac_stop();
bool audio_hls_aac_loop();
AudioPlaybackEndReason audio_hls_aac_get_end_reason();
bool audio_hls_aac_is_active();
uint32_t audio_hls_aac_get_sample_rate();
uint8_t audio_hls_aac_get_channels();
const char* audio_hls_aac_get_last_error();
bool audio_hls_aac_get_snapshot(AudioHlsAacSnapshot* out_snapshot);
