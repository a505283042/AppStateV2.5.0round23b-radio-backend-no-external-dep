#include <Arduino.h>
#include <WiFi.h>
#include <string.h>
#include <stdlib.h>
#include <new>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <esp32-hal-psram.h>
#include <SdFat.h>

#include "audio/audio_service.h"
#include "audio/audio.h"
#include "audio/audio_file.h"
#include "audio/audio_mp3.h"
#include "audio/audio_flac.h"
#include "audio/audio_hls_aac.h"
#include "audio/audio_http_range_source.h"
#include "audio/audio_mp3_source_audiotools.h"
#include "audio/audio_i2s.h"
#include "audio/audio_output_route.h"
#include "storage/storage_io.h"
#include "hal/board_hw_control.h"
#include "audio/audio_output_route.h"
#include "utils/log.h"

extern SdFat sd;

#ifndef AUDIO_TASK_CORE
#define AUDIO_TASK_CORE 0   // Arduino loopTask 默认在 core1；把音频钉到 core0 更稳
#endif

#ifndef AUDIO_TASK_PRIO
#define AUDIO_TASK_PRIO 5
#endif

static constexpr uint32_t kAudioTaskStackBytes = 10240; // 音频任务栈大小

#ifndef AUDIO_CMD_PATH_MAX
#define AUDIO_CMD_PATH_MAX 512
#endif

#ifndef AUDIO_AUX_READ_CHUNK
#define AUDIO_AUX_READ_CHUNK 2048
#endif

#ifndef AUDIO_CMD_QUEUE_LEN
#define AUDIO_CMD_QUEUE_LEN 4
#endif

static constexpr size_t kAudioExtendedPathMax = 4096;

enum AudioCmdType : uint8_t {
  CMD_PLAY = 1,
  CMD_STOP = 2,
  CMD_FETCH_LYRICS = 3,
  CMD_FETCH_COVER = 4,
  CMD_FETCH_TOTAL_MS = 5,
  CMD_PLAY_STREAM_MP3 = 6,
  CMD_PAUSE = 7,
  CMD_RESUME = 8,
  CMD_SET_OUTPUT_ROUTE = 9,
  CMD_SET_AMP_MUTE = 10,
  CMD_SET_AMP_SHUTDOWN = 11,
  CMD_SET_USER_VOLUME = 12,
  CMD_STEP_USER_VOLUME = 13,
  CMD_PLAY_STREAM_FLAC = 14,
  CMD_SEEK_MS = 15,
  CMD_PLAY_STREAM_HLS_AAC = 16,
  CMD_PLAY_STREAM_AAC = 17,
};

struct AudioRequest {
  AudioCmdType type;
  char path[AUDIO_CMD_PATH_MAX];       // 常规路径内联缓冲
  char cover_path[AUDIO_CMD_PATH_MAX]; // fallback cover file path
  char* extended_path = nullptr;        // 超长 NAS URL / UTF-8 路径，按需动态分配
  char stream_username[64] = {0};
  char stream_password[96] = {0};

  CoverSource cover_source = COVER_NONE;
  uint32_t cover_offset = 0;
  uint32_t cover_size = 0;
  uint32_t stream_start_offset = 0; // HTTP MP3 Range 起播偏移，0=普通起播
  uint32_t seek_target_ms = 0;
  uint32_t playback_revision = 0; // seek 必须与入队时的歌曲世代一致
  uint32_t network_operation_id = 0;
  bool stream_probe_audio_offset = false;
  bool output_route_noop_if_same = false;
  AudioOutputRoute output_route = AudioOutputRoute::Speaker;
  bool enabled = false;
  uint8_t volume = 0;
  int16_t volume_delta = 0;

  // 请求结果只保存在请求对象内部，AudioTask 不再写调用方栈地址。
  bool success = false;
  uint32_t result_total_ms = 0;
  char* result_text = nullptr;
  size_t result_text_len = 0;
  uint8_t* result_buf = nullptr;
  size_t result_buf_len = 0;
  bool result_is_png = false;

  // wait=true 时创建独立完成信号量，避免复用任务通知收到过期 ACK。
  SemaphoreHandle_t done = nullptr;
  uint32_t request_id = 0;
  uint8_t refs = 1; // 调用方持有一个引用，入队成功后 AudioTask 再持有一个引用
};

static const char* audio_request_path(const AudioRequest& request)
{
  return request.extended_path ? request.extended_path : request.path;
}

static bool audio_request_set_path(AudioRequest* request, const char* value)
{
  if (!request || !value) return false;

  if (request->extended_path) {
    free(request->extended_path);
    request->extended_path = nullptr;
  }

  const size_t len = strlen(value);
  if (len > kAudioExtendedPathMax) {
    request->path[0] = '\0';
    LOGE("[音频] 路径过长，拒绝入队：长度=%u 上限=%u 请求=%lu",
         (unsigned)len,
         (unsigned)kAudioExtendedPathMax,
         (unsigned long)request->request_id);
    return false;
  }
  if (len < sizeof(request->path)) {
    memcpy(request->path, value, len + 1);
    return true;
  }

  // 百分号编码后的长文件名很容易超过 512B；优先放 PSRAM，避免静默截断成无效 URL。
  char* allocated = static_cast<char*>(ps_malloc(len + 1));
  if (!allocated) {
    allocated = static_cast<char*>(malloc(len + 1));
  }
  if (!allocated) {
    request->path[0] = '\0';
    LOGE("[音频] 分配长路径失败：长度=%u 请求=%lu",
         (unsigned)len,
         (unsigned long)request->request_id);
    return false;
  }

  memcpy(allocated, value, len + 1);
  request->path[0] = '\0';
  request->extended_path = allocated;
  LOGI("[音频] 长路径使用动态缓冲：长度=%u 请求=%lu",
       (unsigned)len,
       (unsigned long)request->request_id);
  return true;
}

static QueueHandle_t s_q = nullptr;
static TaskHandle_t  s_task = nullptr;
static portMUX_TYPE s_request_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_next_request_id = 1;
static uint32_t s_latest_seek_request_id = 0;

// 以下运行状态只允许 AudioTask 写入。其他任务只能读取 s_state_snapshot。
static bool s_task_ready = false;
static bool s_task_playing = false;
static bool s_task_paused = false;
static float s_task_fade_gain = 1.0f;
static float s_task_last_fade_gain = 1.0f;
static uint32_t s_task_playback_revision = 1;

struct AudioStateSnapshot {
  bool ready = false;
  bool playing = false;
  bool paused = false;
  float fade_gain = 1.0f;
  uint32_t playback_revision = 1;
};

static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static AudioStateSnapshot s_state_snapshot;
static AudioNetworkStateSnapshot s_network_state_snapshot;
static AudioSeekStateSnapshot s_seek_state_snapshot;
static uint32_t s_task_network_request_id = 0;
static AudioNetworkStartPhase s_task_network_start_phase = AudioNetworkStartPhase::Idle;
static char s_task_network_error[96] = {0};

enum class AudioNetworkCodecKind : uint8_t {
  None = 0,
  Mp3,
  Flac,
  HlsAac,
};

static AudioNetworkCodecKind s_task_network_codec = AudioNetworkCodecKind::None;

const char* audio_seek_result_label(AudioSeekResult result)
{
  switch (result) {
    case AudioSeekResult::InProgress: return "in_progress";
    case AudioSeekResult::Ok: return "ok";
    case AudioSeekResult::Unsupported: return "unsupported";
    case AudioSeekResult::InvalidTarget: return "invalid_target";
    case AudioSeekResult::Failed: return "failed";
    case AudioSeekResult::Cancelled: return "cancelled";
    case AudioSeekResult::Idle:
    default: return "idle";
  }
}

static uint32_t audio_service_playback_revision_snapshot()
{
  portENTER_CRITICAL(&s_state_mux);
  const uint32_t revision = s_state_snapshot.playback_revision;
  portEXIT_CRITICAL(&s_state_mux);
  return revision;
}

static void audio_task_advance_playback_revision()
{
  ++s_task_playback_revision;
  if (s_task_playback_revision == 0) ++s_task_playback_revision;
}

static void audio_seek_request_mark_latest(uint32_t request_id)
{
  portENTER_CRITICAL(&s_request_mux);
  s_latest_seek_request_id = request_id;
  portEXIT_CRITICAL(&s_request_mux);
}

static bool audio_seek_request_is_latest(uint32_t request_id)
{
  portENTER_CRITICAL(&s_request_mux);
  const bool latest = request_id != 0 && s_latest_seek_request_id == request_id;
  portEXIT_CRITICAL(&s_request_mux);
  return latest;
}

static void audio_seek_request_clear_if_latest(uint32_t request_id)
{
  portENTER_CRITICAL(&s_request_mux);
  if (s_latest_seek_request_id == request_id) s_latest_seek_request_id = 0;
  portEXIT_CRITICAL(&s_request_mux);
}

static void audio_task_publish_seek_state(bool seeking,
                                          uint32_t request_id,
                                          uint32_t target_ms,
                                          uint32_t actual_ms,
                                          AudioSeekResult result,
                                          const char* error = nullptr)
{
  const uint32_t completed_at_ms = seeking ? 0 : millis();
  portENTER_CRITICAL(&s_state_mux);
  s_seek_state_snapshot.seekable = audio_is_seekable();
  s_seek_state_snapshot.seeking = seeking;
  s_seek_state_snapshot.request_id = request_id;
  s_seek_state_snapshot.target_ms = target_ms;
  s_seek_state_snapshot.actual_ms = actual_ms;
  s_seek_state_snapshot.completed_at_ms = completed_at_ms;
  s_seek_state_snapshot.result = result;
  ++s_seek_state_snapshot.revision;
  if (s_seek_state_snapshot.revision == 0) ++s_seek_state_snapshot.revision;
  s_seek_state_snapshot.error[0] = '\0';
  if (error && *error) {
    strncpy(s_seek_state_snapshot.error, error, sizeof(s_seek_state_snapshot.error) - 1);
    s_seek_state_snapshot.error[sizeof(s_seek_state_snapshot.error) - 1] = '\0';
  }
  portEXIT_CRITICAL(&s_state_mux);
}

#define PAUSE_FADE_STEP   0.05f   // 暂停时淡出，保持柔和
#define PLAY_FADE_STEP    0.12f   // 开播/切歌时淡入，加快恢复正常音量
#define PLAY_START_GAIN   0.35f   // 新歌起播初始增益，别从 0 开始
// FLAC 某些歌曲解码会短时间超过实时长度。
// 注意：不能在功放静音时直接预填 I2S DMA，否则 I2S 硬件会把开头音频播放掉；
// 这里改为“软件预解码 PCM 到 RAM”，真正开声后再写入 I2S。
#define PLAY_PREFILL_TARGET_MS 160
#define PLAY_PREFILL_MAX_LOOPS 8
#define STOP_FADE_MAX_ITERS 8
#define STOP_FADE_STEP    0.20f

static inline bool detect_png_from_buffer(const uint8_t* b, size_t len) {
  return (len >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G' &&
          b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A);
}

static inline bool detect_jpg_from_buffer(const uint8_t* b, size_t len) {
  return (len >= 2 && b[0] == 0xFF && b[1] == 0xD8);
}

static constexpr size_t kInternalFallbackMaxBytes = 32 * 1024;

static void* alloc_aux_buffer(size_t size, const char* tag) {
  if (size == 0) return nullptr;

  void* p = ps_malloc(size);
  if (p) return p;

  if (size > kInternalFallbackMaxBytes) {
    LOGW("[音频] %s PSRAM 分配失败，禁止回落内部RAM size=%u",
         tag ? tag : "buffer",
         (unsigned)size);
    return nullptr;
  }

  return malloc(size);
}

static void audio_request_retain(AudioRequest* request)
{
  if (!request) return;
  portENTER_CRITICAL(&s_request_mux);
  ++request->refs;
  portEXIT_CRITICAL(&s_request_mux);
}

static void audio_request_destroy(AudioRequest* request)
{
  if (!request) return;

  // 调用方成功接管结果后会把对应指针清空；未接管的结果在这里兜底释放。
  if (request->extended_path) {
    free(request->extended_path);
    request->extended_path = nullptr;
  }
  if (request->result_text) {
    free(request->result_text);
    request->result_text = nullptr;
  }
  if (request->result_buf) {
    free(request->result_buf);
    request->result_buf = nullptr;
  }
  if (request->done) {
    vSemaphoreDelete(request->done);
    request->done = nullptr;
  }
  delete request;
}

static void audio_request_release(AudioRequest* request)
{
  if (!request) return;

  bool should_destroy = false;
  portENTER_CRITICAL(&s_request_mux);
  if (request->refs > 0) {
    --request->refs;
    should_destroy = (request->refs == 0);
  }
  portEXIT_CRITICAL(&s_request_mux);

  if (should_destroy) {
    audio_request_destroy(request);
  }
}

static AudioRequest* audio_request_new(bool wait)
{
  AudioRequest* request = new (std::nothrow) AudioRequest();
  if (!request) {
    LOGE("[音频] 分配请求对象失败：size=%u", (unsigned)sizeof(AudioRequest));
    return nullptr;
  }

  portENTER_CRITICAL(&s_request_mux);
  request->request_id = s_next_request_id++;
  if (s_next_request_id == 0) {
    s_next_request_id = 1;
  }
  portEXIT_CRITICAL(&s_request_mux);

  if (wait) {
    request->done = xSemaphoreCreateBinary();
    if (!request->done) {
      LOGE("[音频] 创建请求完成信号量失败：请求=%lu", (unsigned long)request->request_id);
      delete request;
      return nullptr;
    }
  }

  return request;
}

static void audio_task_set_network_start_state(uint32_t request_id,
                                               AudioNetworkStartPhase phase,
                                               const char* error = nullptr)
{
  s_task_network_request_id = request_id;
  s_task_network_start_phase = phase;
  s_task_network_error[0] = '\0';
  if (error && *error) {
    strncpy(s_task_network_error, error, sizeof(s_task_network_error) - 1);
    s_task_network_error[sizeof(s_task_network_error) - 1] = '\0';
  }
}

static void audio_task_publish_state()
{
  AudioNetworkStateSnapshot network_snapshot{};
  AudioMp3HttpSourceSnapshot mp3_source{};
  AudioHttpRangeSourceSnapshot flac_source{};
  AudioHlsAacSnapshot hls_source{};
  (void)audio_mp3_audiotools_source_get_snapshot(&mp3_source);
  (void)audio_http_range_source_get_snapshot(&flac_source);
  (void)audio_hls_aac_get_snapshot(&hls_source);

  const bool mp3_active = audio_mp3_is_active() && audio_mp3_is_stream_source();
  const bool flac_active = audio_flac_is_active() && audio_flac_is_network_source();
  const bool hls_active = audio_hls_aac_is_active();

  network_snapshot.start_request_id = s_task_network_request_id;
  network_snapshot.start_phase = s_task_network_start_phase;
  network_snapshot.active = mp3_active || flac_active || hls_active;

  const bool hls_context =
      s_task_network_codec == AudioNetworkCodecKind::HlsAac ||
      hls_active || hls_source.open;
  const bool flac_context =
      s_task_network_codec == AudioNetworkCodecKind::Flac ||
      flac_active || flac_source.open;

  if (hls_context) {
    network_snapshot.source_open = hls_source.open;
    network_snapshot.transport_connected = hls_source.transport_connected;
    network_snapshot.waiting_for_data = hls_source.waiting_for_data;
    network_snapshot.reconnecting = hls_source.reconnecting;
    network_snapshot.eof = hls_source.eof;
    network_snapshot.available_bytes = hls_source.available_bytes;
    network_snapshot.cached_bytes = hls_source.available_bytes;
    network_snapshot.buffer_capacity_bytes = hls_source.buffer_capacity_bytes;
    network_snapshot.last_data_ms = hls_source.last_data_ms;
    network_snapshot.bitrate_kbps = hls_source.bitrate_kbps;
    network_snapshot.sample_rate = hls_source.sample_rate;
    network_snapshot.channels = hls_source.channels;
  } else if (flac_context) {
    network_snapshot.source_open = flac_source.open;
    network_snapshot.transport_connected = flac_source.transport_connected;
    network_snapshot.waiting_for_data = flac_source.waiting_for_data;
    network_snapshot.reconnecting = flac_source.reconnecting;
    network_snapshot.eof = flac_source.eof;
    network_snapshot.reconnect_attempt = flac_source.retry_attempt;
    network_snapshot.reconnect_delay_ms = flac_source.retry_delay_ms;
    network_snapshot.available_bytes = flac_source.available_bytes;
    network_snapshot.cached_bytes = flac_source.cached_bytes;
    network_snapshot.transport_available_bytes = flac_source.transport_available_bytes;
    network_snapshot.buffer_capacity_bytes = flac_source.cache_capacity_bytes;
    network_snapshot.reconnect_attempt_count = flac_source.reconnect_attempt_count;
    network_snapshot.reconnect_success_count = flac_source.reconnect_success_count;
    network_snapshot.last_data_ms = flac_source.last_data_ms;
    network_snapshot.sample_rate = audio_flac_get_sample_rate();
    network_snapshot.channels = audio_flac_get_channels();

    const uint32_t total_ms = audio_flac_get_total_ms();
    if (total_ms > 0 && flac_source.total_size > 0) {
      network_snapshot.bitrate_kbps = static_cast<uint32_t>(
          (static_cast<uint64_t>(flac_source.total_size) * 8ULL) / total_ms);
    }
  } else {
    network_snapshot.source_open = mp3_source.open;
    network_snapshot.transport_connected = mp3_source.transport_connected;
    network_snapshot.waiting_for_data = mp3_source.waiting_for_data;
    network_snapshot.eof = mp3_source.eof;
    network_snapshot.available_bytes = mp3_source.available_bytes;
    network_snapshot.last_data_ms = mp3_source.last_data_ms;

    if (mp3_active) {
      network_snapshot.bitrate_kbps = audio_mp3_get_bitrate_kbps();
      network_snapshot.sample_rate = audio_mp3_get_sample_rate();
      network_snapshot.channels = audio_mp3_get_channels();
    }
  }

  // 只有网络请求仍处于生命周期内时才发布当前网络解码器错误。
  const bool network_context =
      s_task_network_start_phase != AudioNetworkStartPhase::Idle ||
      mp3_source.open || flac_source.open || hls_source.open ||
      mp3_active || flac_active || hls_active;

  const char* decoder_error = hls_context
      ? audio_hls_aac_get_last_error()
      : (flac_context ? audio_flac_get_last_error() : audio_mp3_get_last_error());
  const char* error = s_task_network_error[0]
      ? s_task_network_error
      : (network_context ? decoder_error : nullptr);
  if (error && *error) {
    strncpy(network_snapshot.error, error, sizeof(network_snapshot.error) - 1);
    network_snapshot.error[sizeof(network_snapshot.error) - 1] = '\0';
  }

  portENTER_CRITICAL(&s_state_mux);
  s_state_snapshot.ready = s_task_ready;
  s_state_snapshot.playing = s_task_playing;
  s_state_snapshot.paused = s_task_paused;
  s_state_snapshot.fade_gain = s_task_fade_gain;
  s_state_snapshot.playback_revision = s_task_playback_revision;
  s_network_state_snapshot = network_snapshot;
  s_seek_state_snapshot.seekable = audio_is_seekable();
  portEXIT_CRITICAL(&s_state_mux);
}

static AudioStateSnapshot audio_service_read_state_snapshot()
{
  AudioStateSnapshot snapshot;
  portENTER_CRITICAL(&s_state_mux);
  snapshot = s_state_snapshot;
  portEXIT_CRITICAL(&s_state_mux);
  return snapshot;
}

bool audio_service_get_seek_state(AudioSeekStateSnapshot* out_snapshot)
{
  if (!out_snapshot) return false;
  portENTER_CRITICAL(&s_state_mux);
  *out_snapshot = s_seek_state_snapshot;
  portEXIT_CRITICAL(&s_state_mux);
  return true;
}

bool audio_service_is_seekable(void)
{
  portENTER_CRITICAL(&s_state_mux);
  const bool seekable = s_seek_state_snapshot.seekable;
  portEXIT_CRITICAL(&s_state_mux);
  return seekable;
}

uint32_t audio_service_playback_revision(void)
{
  return audio_service_playback_revision_snapshot();
}

bool audio_service_get_network_state(AudioNetworkStateSnapshot* out_snapshot)
{
  if (!out_snapshot) return false;

  portENTER_CRITICAL(&s_state_mux);
  *out_snapshot = s_network_state_snapshot;
  portEXIT_CRITICAL(&s_state_mux);

  // FLAC Range 预取与续传由 FlacNetTask 独立执行，AudioTask 可能尚未回到
  // 主循环刷新服务快照。这里仅合并音源已经发布的纯数值快照，不访问
  // WiFiClient，确保 UI/播放器能实时看到缓冲和续传进度。
  AudioHttpRangeSourceSnapshot flac_source{};
  if (audio_http_range_source_get_snapshot(&flac_source) &&
      (flac_source.open || flac_source.reconnecting)) {
    out_snapshot->source_open = flac_source.open;
    out_snapshot->transport_connected = flac_source.transport_connected;
    out_snapshot->waiting_for_data = flac_source.waiting_for_data;
    out_snapshot->reconnecting = flac_source.reconnecting;
    out_snapshot->eof = flac_source.eof;
    out_snapshot->reconnect_attempt = flac_source.retry_attempt;
    out_snapshot->reconnect_delay_ms = flac_source.retry_delay_ms;
    out_snapshot->available_bytes = flac_source.available_bytes;
    out_snapshot->cached_bytes = flac_source.cached_bytes;
    out_snapshot->transport_available_bytes = flac_source.transport_available_bytes;
    out_snapshot->buffer_capacity_bytes = flac_source.cache_capacity_bytes;
    out_snapshot->reconnect_attempt_count = flac_source.reconnect_attempt_count;
    out_snapshot->reconnect_success_count = flac_source.reconnect_success_count;
    out_snapshot->last_data_ms = flac_source.last_data_ms;
  }

  AudioHlsAacSnapshot hls_source{};
  if (audio_hls_aac_get_snapshot(&hls_source) &&
      (hls_source.open || hls_source.reconnecting)) {
    out_snapshot->source_open = hls_source.open;
    out_snapshot->transport_connected = hls_source.transport_connected;
    out_snapshot->waiting_for_data = hls_source.waiting_for_data;
    out_snapshot->reconnecting = hls_source.reconnecting;
    out_snapshot->eof = hls_source.eof;
    out_snapshot->available_bytes = hls_source.available_bytes;
    out_snapshot->cached_bytes = hls_source.available_bytes;
    out_snapshot->buffer_capacity_bytes = hls_source.buffer_capacity_bytes;
    out_snapshot->last_data_ms = hls_source.last_data_ms;
    out_snapshot->bitrate_kbps = hls_source.bitrate_kbps;
    out_snapshot->sample_rate = hls_source.sample_rate;
    out_snapshot->channels = hls_source.channels;
    if (hls_source.error[0]) {
      strncpy(out_snapshot->error, hls_source.error, sizeof(out_snapshot->error) - 1U);
      out_snapshot->error[sizeof(out_snapshot->error) - 1U] = 0;
    }
  }

  return true;
}

static void audio_task_service_playback_slice() {
  if (s_task_fade_gain > 0.0f) {
    audio_loop();
    s_task_playing = audio_is_playing();
  }
}

static void audio_task_wait_with_playback(uint32_t wait_ms)
{
  const uint32_t start_ms = millis();
  while ((millis() - start_ms) < wait_ms) {
    audio_task_service_playback_slice();
    vTaskDelay(1);
  }
}

static bool audio_task_soft_stop_impl(bool fast_fade)
{
  bool had_audio = audio_is_playing() || s_task_playing || (s_task_fade_gain > 0.0f);
  const uint32_t t0 = millis();
  uint32_t fade_iters = 0;

  if (had_audio) {
    const float step = fast_fade ? STOP_FADE_STEP : PAUSE_FADE_STEP;
    while (s_task_fade_gain > 0.0f && fade_iters < STOP_FADE_MAX_ITERS) {
      s_task_fade_gain -= step;
      if (s_task_fade_gain < 0.0f) s_task_fade_gain = 0.0f;
      audio_task_service_playback_slice();
      ++fade_iters;
      // 给 I2S DMA / decoder 一点推进时间，减少切歌瞬态破音
      vTaskDelay(1);
    }
  }

  const bool network_stopped = audio_stop();
  s_task_playing = false;
  s_task_paused = false;
  // 保持静音起步，让下一首自然淡入，避免首包 PCM 直接“拍”到喇叭上
  s_task_fade_gain = 0.0f;
  s_task_last_fade_gain = 0.0f;
  audio_i2s_zero_dma_buffer();
  // 给零填充一个很短的生效窗口，进一步减少切歌 click/pop
  vTaskDelay(1);

  LOGD("[音频] 软停止：有音频=%d 网络任务已停止=%d 淡出次数=%u 耗时=%lums",
       had_audio ? 1 : 0,
       network_stopped ? 1 : 0,
       (unsigned)fade_iters,
       (unsigned long)(millis() - t0));
  return network_stopped;
}

static bool audio_task_fetch_total_ms_impl(const char* path, uint32_t* out_total_ms) {
  if (!path || !out_total_ms) return false;
  *out_total_ms = 0;
  const uint32_t t0 = millis();
  const uint32_t total_ms = audio_probe_total_ms(path);
  *out_total_ms = total_ms;
  LOGD("[音频] 总时长探测细节：耗时=%lums 总时长=%u",
       (unsigned long)(millis() - t0),
       (unsigned)total_ms);
  return total_ms > 0;
}

static bool audio_task_fetch_lyrics_impl(const char* path, char** out_text, size_t* out_len) {
  if (!path || !out_text || !out_len) return false;
  *out_text = nullptr;
  *out_len = 0;

  const uint32_t t0 = millis();
  uint32_t t_after_open = t0;
  uint32_t t_after_size = t0;
  uint32_t t_after_read = t0;
  uint32_t t_after_close = t0;

  AudioFile file;
  if (!file.open(sd, path)) {
    LOGW("[音频] 歌词 打开失败：%s", path ? path : "<null>");
    return false;
  }
  t_after_open = millis();

  uint32_t file_size = file.size();
  t_after_size = millis();

  if (file_size == 0 || file_size > 65536) {
    LOGW("[音频] 歌词 无效 大小=%u 路径=%s", (unsigned)file_size, path);
    file.close();
    return false;
  }

  char* buf = static_cast<char*>(alloc_aux_buffer((size_t)file_size + 1, "歌词缓冲"));
  if (!buf) {
    file.close();
    return false;
  }

  size_t copied = 0;
  bool ok = true;
  while (copied < file_size) {
    const size_t chunk = (file_size - copied > AUDIO_AUX_READ_CHUNK) ? AUDIO_AUX_READ_CHUNK : (file_size - copied);
    int r = file.read((uint8_t*)buf + copied, chunk);
    if (r != (int)chunk) {
      ok = false;
      break;
    }
    copied += chunk;
    audio_task_service_playback_slice();
  }
  t_after_read = millis();

  file.close();
  t_after_close = millis();

  if (!ok) {
    free(buf);
    return false;
  }

  buf[file_size] = '\0';
  *out_text = buf;
  *out_len = file_size;

  LOGD("[歌词][音频] 读取成功 路径=%s 大小=%u 指针=%p",
       path, (unsigned)file_size, buf);
  LOGD("[歌词][音频] 分配=%s 大小=%u 指针=%p",
       heap_caps_malloc_extmem_enable ? "psram_or_heap" : "heap",
       (unsigned)file_size, buf);

  const auto& st = file.last_open_stats();
  const uint32_t total_ms = t_after_close - t0;
  if (total_ms >= 20) {
    LOGD("[音频] 歌词 读取细节 等待锁=%lums 目录准备=%lums 目录缓存=%u 缓存原因=%s 打开=%lums 大小=%lums 读取=%lums 关闭=%lums 总计=%lums 字节=%u",
         (unsigned long)st.lock_wait_ms,
         (unsigned long)st.dir_prepare_ms,
         (unsigned)st.used_dir_cache,
         audio_file_dir_cache_reason_str(st.dir_cache_reason),
         (unsigned long)(t_after_open - t0),
         (unsigned long)(t_after_size - t_after_open),
         (unsigned long)(t_after_read - t_after_size),
         (unsigned long)(t_after_close - t_after_read),
         (unsigned long)total_ms,
         (unsigned)file_size);
  }
  return true;
}

static bool audio_task_fetch_cover_impl(AudioRequest& request) {
  request.result_buf = nullptr;
  request.result_buf_len = 0;
  request.result_is_png = false;

  const uint32_t t0 = millis();
  uint32_t t_after_open = t0;
  uint32_t t_after_size = t0;
  uint32_t t_after_seek = t0;
  uint32_t t_after_read = t0;
  uint32_t t_after_close = t0;

  String path;
  uint32_t size = 0;
  uint32_t offset = 0;

  if (request.cover_source == COVER_FILE_FALLBACK && request.cover_path[0]) {
    path = request.cover_path;
    offset = 0;
  } else if ((request.cover_source == COVER_MP3_APIC || request.cover_source == COVER_FLAC_PICTURE) &&
             request.cover_size > 0 && audio_request_path(request)[0]) {
    path = audio_request_path(request);
    size = request.cover_size;
    offset = request.cover_offset;
  } else {
    return false;
  }

  AudioFile file;
  if (!file.open(sd, path.c_str())) {
    LOGW("[音频] 封面 打开失败：%s", path.c_str());
    return false;
  }
  t_after_open = millis();

  if (size == 0) {
    size = file.size();
  }
  t_after_size = millis();

  if (size == 0 || size > 400 * 1024u) {
    file.close();
    return false;
  }

  uint8_t* buf = static_cast<uint8_t*>(alloc_aux_buffer(size, "封面缓冲"));
  if (!buf) {
    file.close();
    return false;
  }

  if (!file.seek(offset)) {
    free(buf);
    file.close();
    return false;
  }
  t_after_seek = millis();

  bool ok = true;
  size_t copied = 0;
  while (copied < size) {
    const size_t chunk = (size - copied > AUDIO_AUX_READ_CHUNK) ? AUDIO_AUX_READ_CHUNK : (size - copied);
    int r = file.read(buf + copied, chunk);
    if (r != (int)chunk) {
      ok = false;
      break;
    }
    copied += chunk;
    audio_task_service_playback_slice();
  }
  t_after_read = millis();

  file.close();
  t_after_close = millis();

  if (!ok) {
    free(buf);
    return false;
  }

  bool is_png = detect_png_from_buffer(buf, size);
  if (!is_png && !detect_jpg_from_buffer(buf, size)) {
    LOGW("[音频] 封面 未知 头, 回退 JPEG 路径");
  }

  request.result_buf = buf;
  request.result_buf_len = size;
  request.result_is_png = is_png;

  const auto& st = file.last_open_stats();
  const uint32_t total_ms = t_after_close - t0;
  if (total_ms >= 20) {
    LOGD("[音频] 封面 读取细节 等待锁=%lums 目录准备=%lums 目录缓存=%u 缓存原因=%s 打开=%lums 大小=%lums 定位=%lums 读取=%lums 关闭=%lums 总计=%lums 字节=%u 来源=%u",
         (unsigned long)st.lock_wait_ms,
         (unsigned long)st.dir_prepare_ms,
         (unsigned)st.used_dir_cache,
         audio_file_dir_cache_reason_str(st.dir_cache_reason),
         (unsigned long)(t_after_open - t0),
         (unsigned long)(t_after_size - t_after_open),
         (unsigned long)(t_after_seek - t_after_size),
         (unsigned long)(t_after_read - t_after_seek),
         (unsigned long)(t_after_close - t_after_read),
         (unsigned long)total_ms,
         (unsigned)size,
         (unsigned)request.cover_source);
  }
  return true;
}

static void audio_task_keep_amp_safe_muted()
{
  (void)audio_output_route_set_amp_mute_from_audio_task(true);
}

static void audio_task_unmute_amp_if_route_allows()
{
  // 出声前重新读取当前路线。切歌/HTTP/预填充期间用户可能已切换输出。
  if (audio_output_route_is_speaker()) {
    (void)audio_output_route_set_amp_mute_from_audio_task(false);
  } else {
    (void)audio_output_route_set_amp_mute_from_audio_task(true);
  }
}

static void audio_task_prepare_amp_after_i2s_ready()
{
  // I2S 已初始化后，先把功放放到安全状态。
  // 非功放路线下不释放 SHDN，避免“仅耳机/蓝牙”模式被音频任务重新打开功放。
  audio_task_keep_amp_safe_muted();
  audio_i2s_zero_dma_buffer();

  vTaskDelay(pdMS_TO_TICKS(20));

  if (audio_output_route_is_speaker()) {
    (void)audio_output_route_set_amp_shutdown_from_audio_task(false);

    // 给 PAM8406 / 输出电容 / 模拟链路一点稳定时间。
    vTaskDelay(pdMS_TO_TICKS(150));

    // 注意：这里不要取消静音。
    // 真正开始播放且首批 PCM 推进后，再取消静音。
    audio_task_keep_amp_safe_muted();
    LOGD("[音频] 功放已准备：解除关断并保持静音");
  } else {
    (void)audio_output_route_set_amp_shutdown_from_audio_task(true);
    LOGD("[音频] 功放保持关闭：路线=%s", audio_output_route_label());
  }
}

static void audio_task_entry(void*){
  // I2S/decoder 初始化放在音频任务内部，确保由同一线程管理
  if (!audio_init()) {
    LOGE("[音频] init 失败 (AudioTask)");
  } else {
    audio_task_prepare_amp_after_i2s_ready();
  }

  s_task_ready = true;
  audio_task_publish_state();

  for (;;) {
    // 接收由 loopTask 串口解析后发布的 BT62SP 音量查询结果。
    // 这里只读取小型事件快照，不直接访问 Serial1。
    audio_output_route_poll_from_audio_task();

    // 1) 先处理队列里的控制命令（暂停时依然可以接收停止命令）
    AudioRequest* request = nullptr;
    while (s_q && xQueueReceive(s_q, &request, 0) == pdTRUE) {
      if (!request) {
        LOGW("[音频] 收到空请求指针");
        continue;
      }

      AudioRequest& cmd = *request;
      const char* cmd_path = audio_request_path(cmd);
      bool success = true;

      if (cmd.type == CMD_STOP) {
        const uint32_t t_cmd = millis();
        audio_task_advance_playback_revision();
        audio_task_publish_state();
        s_task_network_codec = AudioNetworkCodecKind::None;
        audio_task_set_network_start_state(0, AudioNetworkStartPhase::Idle);
        audio_task_publish_seek_state(false, 0, 0, 0, AudioSeekResult::Idle);

        success = audio_task_soft_stop_impl(true);

        // 停止后只静音，不关断功放。
        // 关断功放留到整机关机时再做，避免下一次播放 SHDN 跳变产生 pop。
        audio_task_keep_amp_safe_muted();

        const uint32_t t_done = millis();
        LOGD("[音频] 服务命令“停止”耗时=%lums 请求=%lu",
             (unsigned long)(t_done - t_cmd),
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_PLAY ||
                 cmd.type == CMD_PLAY_STREAM_MP3 ||
                 cmd.type == CMD_PLAY_STREAM_FLAC ||
                 cmd.type == CMD_PLAY_STREAM_HLS_AAC ||
                 cmd.type == CMD_PLAY_STREAM_AAC) {
        const uint32_t t_cmd = millis();
        audio_task_advance_playback_revision();
        audio_task_publish_state();
        audio_task_publish_seek_state(false, 0, 0, 0, AudioSeekResult::Idle);

        // 播放前先保持功放静音，避免切歌/开机瞬态打到喇叭。
        audio_task_keep_amp_safe_muted();

        bool previous_source_stopped = true;
        if (audio_is_playing() || s_task_playing || s_task_fade_gain > 0.0f) {
          previous_source_stopped = audio_task_soft_stop_impl(true);
        } else {
          // 即使快照显示已停止，也检查并回收可能残留的 HLS 网络任务。
          previous_source_stopped = audio_stop();
          s_task_fade_gain = 0.0f;
          s_task_last_fade_gain = 0.0f;
          s_task_paused = false;
          audio_i2s_zero_dma_buffer();
        }

        audio_task_keep_amp_safe_muted();

        bool ok = false;
        const bool is_network_mp3 = cmd.type == CMD_PLAY_STREAM_MP3;
        const bool is_network_flac = cmd.type == CMD_PLAY_STREAM_FLAC;
        const bool is_network_hls_aac = cmd.type == CMD_PLAY_STREAM_HLS_AAC;
        const bool is_network_aac = cmd.type == CMD_PLAY_STREAM_AAC;
        const bool is_network_aac_stream = is_network_hls_aac || is_network_aac;
        if (!previous_source_stopped) {
          s_task_network_codec = AudioNetworkCodecKind::None;
          if (is_network_mp3 || is_network_flac || is_network_aac_stream) {
            audio_task_set_network_start_state(cmd.request_id,
                                               AudioNetworkStartPhase::Failed,
                                               "previous_source_stop_failed");
          } else {
            audio_task_set_network_start_state(0, AudioNetworkStartPhase::Idle);
          }
          LOGW("[音频] 上一音源未完全停止，取消新播放请求=%lu",
               (unsigned long)cmd.request_id);
        } else if (is_network_mp3 || is_network_flac || is_network_aac_stream) {
          // MP3/FLAC WebDAV 认证由 AudioTask 设置；HLS/AAC 使用自身的 HTTP(S) 会话。
          if (!is_network_aac_stream) {
            audio_mp3_audiotools_source_set_auth(cmd.stream_username, cmd.stream_password);
            audio_http_range_source_set_auth(cmd.stream_username, cmd.stream_password);
          }
          s_task_network_codec = is_network_flac
              ? AudioNetworkCodecKind::Flac
              : (is_network_aac_stream ? AudioNetworkCodecKind::HlsAac
                                       : AudioNetworkCodecKind::Mp3);
          if (!audio_mp3_audiotools_source_operation_is_current(cmd.network_operation_id)) {
            audio_task_set_network_start_state(cmd.request_id,
                                               AudioNetworkStartPhase::Cancelled,
                                               "cancelled");
          } else {
            audio_task_set_network_start_state(cmd.request_id, AudioNetworkStartPhase::Connecting);
            audio_task_publish_state();

            if (is_network_hls_aac) {
              ok = audio_play_stream_hls_aac(cmd_path, cmd.network_operation_id);
            } else if (is_network_aac) {
              ok = audio_play_stream_aac(cmd_path, cmd.network_operation_id);
            } else if (is_network_flac) {
              ok = audio_play_stream_flac(cmd_path, cmd.network_operation_id);
            } else {
              uint32_t start_offset = cmd.stream_start_offset;
              if (cmd.stream_probe_audio_offset) {
                uint32_t probed_offset = 0;
                if (audio_mp3_audiotools_source_probe_audio_start_offset(cmd_path,
                                                                           cmd.network_operation_id,
                                                                           &probed_offset)) {
                  start_offset = probed_offset;
                }
              }

              if (audio_mp3_audiotools_source_operation_is_current(cmd.network_operation_id)) {
                if (start_offset > 0) {
                  ok = audio_play_stream_mp3_from_offset(cmd_path,
                                                         start_offset,
                                                         cmd.network_operation_id);
                  if (!ok &&
                      audio_mp3_audiotools_source_operation_is_current(cmd.network_operation_id)) {
                    LOGW("[音频] Range 起播失败，回退普通 URL 起播 offset=%lu",
                         (unsigned long)start_offset);
                    ok = audio_play_stream_mp3(cmd_path, cmd.network_operation_id);
                  }
                } else {
                  ok = audio_play_stream_mp3(cmd_path, cmd.network_operation_id);
                }
              }
            }

            if (ok) {
              audio_task_set_network_start_state(cmd.request_id, AudioNetworkStartPhase::Playing);
            } else if (!audio_mp3_audiotools_source_operation_is_current(cmd.network_operation_id)) {
              audio_task_set_network_start_state(cmd.request_id,
                                                 AudioNetworkStartPhase::Cancelled,
                                                 "cancelled");
            } else if (!WiFi.isConnected()) {
              audio_task_set_network_start_state(cmd.request_id,
                                                 AudioNetworkStartPhase::Failed,
                                                 "wifi_disconnected");
            } else {
              const char* start_error = is_network_aac_stream
                  ? audio_hls_aac_get_last_error()
                  : (is_network_flac ? audio_flac_get_last_error()
                                     : audio_mp3_get_last_error());
              audio_task_set_network_start_state(cmd.request_id,
                                                 AudioNetworkStartPhase::Failed,
                                                 (start_error && *start_error)
                                                     ? start_error
                                                     : "stream_start_failed");
            }
          }
        } else {
          s_task_network_codec = AudioNetworkCodecKind::None;
          audio_task_set_network_start_state(0, AudioNetworkStartPhase::Idle);
          ok = audio_play(cmd_path);
        }
        const uint32_t t_done = millis();
        success = ok;

        if (ok) {
          // 先用很小增益推进几帧 PCM，但功放仍静音。
          // 这样可以避开解码器刚打开、I2S 首包数据不稳定的瞬间。
          s_task_fade_gain = 0.05f;
          s_task_last_fade_gain = 0.05f;

          const uint32_t prefill_t0 = millis();
          const uint32_t primed_ms = audio_prime_pcm_ms(PLAY_PREFILL_TARGET_MS, PLAY_PREFILL_MAX_LOOPS);
          LOGD("[音频] 启动 software prefill primed_ms=%lu cost=%lums play_ms=%lu",
               (unsigned long)primed_ms,
               (unsigned long)(millis() - prefill_t0),
               (unsigned long)audio_i2s_get_play_ms());

          // 再恢复正常起播增益并取消静音。
          s_task_fade_gain = PLAY_START_GAIN;
          s_task_last_fade_gain = PLAY_START_GAIN;

          audio_task_unmute_amp_if_route_allows();
        } else {
          audio_task_keep_amp_safe_muted();
          s_task_fade_gain = 0.0f;
          s_task_last_fade_gain = 0.0f;
        }

        const char* command_label = cmd.type == CMD_PLAY_STREAM_HLS_AAC
            ? "play_stream_hls_aac"
            : (cmd.type == CMD_PLAY_STREAM_AAC
                ? "play_stream_aac"
                : (cmd.type == CMD_PLAY_STREAM_MP3
                    ? "play_stream_mp3"
                    : (cmd.type == CMD_PLAY_STREAM_FLAC ? "play_stream_flac" : "play")));
        LOGD("[音频] 服务命令 %s 耗时=%lums 成功=%d 请求=%lu",
             command_label,
             (unsigned long)(t_done - t_cmd),
             ok ? 1 : 0,
             (unsigned long)cmd.request_id);

        s_task_paused = false;
      } else if (cmd.type == CMD_SEEK_MS) {
        const uint32_t t_cmd = millis();
        const uint32_t total_ms = audio_get_total_ms();
        uint32_t target_ms = cmd.seek_target_ms;
        uint32_t actual_ms = audio_get_play_ms();

        if (!audio_seek_request_is_latest(cmd.request_id) ||
            cmd.playback_revision != s_task_playback_revision) {
          success = false;
          audio_task_publish_seek_state(false,
                                        cmd.request_id,
                                        target_ms,
                                        actual_ms,
                                        AudioSeekResult::Cancelled,
                                        "stale_seek_request");
          LOGD("[音频] 跳转请求已取消：请求=%lu 请求世代=%lu 当前世代=%lu",
               (unsigned long)cmd.request_id,
               (unsigned long)cmd.playback_revision,
               (unsigned long)s_task_playback_revision);
        } else if (total_ms == 0 || !audio_is_seekable()) {
          success = false;
          audio_task_publish_seek_state(false,
                                        cmd.request_id,
                                        target_ms,
                                        actual_ms,
                                        AudioSeekResult::Unsupported,
                                        "seek_not_supported");
        } else {
          if (target_ms >= total_ms) {
            target_ms = total_ms > 500 ? total_ms - 500 : 0;
          }

          audio_task_publish_seek_state(true,
                                        cmd.request_id,
                                        target_ms,
                                        actual_ms,
                                        AudioSeekResult::InProgress);
          audio_task_publish_state();

          const bool remain_paused = s_task_paused;
          const bool was_flac = audio_flac_is_active();
          audio_task_keep_amp_safe_muted();
          s_task_fade_gain = 0.0f;
          s_task_last_fade_gain = 0.0f;
          audio_i2s_zero_dma_buffer();

          success = audio_seek_ms(target_ms, &actual_ms);
          s_task_playing = audio_is_playing();

          if (success) {
            // FLAC 会预解码到软件缓冲；MP3 seek 已经准备好第一帧 pending PCM。
            const uint32_t primed_ms = audio_prime_pcm_ms(PLAY_PREFILL_TARGET_MS,
                                                           PLAY_PREFILL_MAX_LOOPS);
            s_task_paused = remain_paused;
            if (remain_paused) {
              s_task_fade_gain = 0.0f;
              s_task_last_fade_gain = 0.0f;
              audio_task_keep_amp_safe_muted();
            } else {
              s_task_fade_gain = PLAY_START_GAIN;
              s_task_last_fade_gain = PLAY_START_GAIN;
              audio_task_unmute_amp_if_route_allows();
            }
            audio_task_publish_seek_state(false,
                                          cmd.request_id,
                                          target_ms,
                                          actual_ms,
                                          AudioSeekResult::Ok);
            LOGI("[音频] 统一跳转成功：请求=%lu 目标=%lums 实际=%lums 预填=%lums 暂停=%d 耗时=%lums",
                 (unsigned long)cmd.request_id,
                 (unsigned long)target_ms,
                 (unsigned long)actual_ms,
                 (unsigned long)primed_ms,
                 remain_paused ? 1 : 0,
                 (unsigned long)(millis() - t_cmd));
          } else {
            s_task_paused = remain_paused;
            if (s_task_playing && !remain_paused) {
              s_task_fade_gain = PLAY_START_GAIN;
              s_task_last_fade_gain = PLAY_START_GAIN;
              audio_task_unmute_amp_if_route_allows();
            } else {
              audio_task_keep_amp_safe_muted();
            }
            const char* error = was_flac
                ? audio_flac_get_last_error()
                : audio_mp3_get_last_error();
            audio_task_publish_seek_state(false,
                                          cmd.request_id,
                                          target_ms,
                                          actual_ms,
                                          AudioSeekResult::Failed,
                                          error && *error ? error : "seek_failed");
            LOGW("[音频] 统一跳转失败：请求=%lu 目标=%lums 错误=%s 耗时=%lums",
                 (unsigned long)cmd.request_id,
                 (unsigned long)target_ms,
                 error && *error ? error : "seek_failed",
                 (unsigned long)(millis() - t_cmd));
          }
        }
        audio_seek_request_clear_if_latest(cmd.request_id);
      } else if (cmd.type == CMD_PAUSE) {
        // 暂停请求只改变 AudioTask 内部状态；淡出和最终静音在主循环中完成。
        if (audio_is_playing() || s_task_playing || s_task_paused) {
          s_task_paused = true;
          success = true;
          LOGD("[音频] 服务命令“暂停”：请求=%lu", (unsigned long)cmd.request_id);
        } else {
          s_task_paused = false;
          s_task_fade_gain = 0.0f;
          s_task_last_fade_gain = 0.0f;
          audio_task_keep_amp_safe_muted();
          success = false;
          LOGD("[音频] 暂停请求已忽略：当前没有活动音频 请求=%lu",
               (unsigned long)cmd.request_id);
        }
      } else if (cmd.type == CMD_RESUME) {
        if (audio_is_playing() || s_task_playing) {
          // 先按当前路由决定是否打开功放，再由淡入状态机逐步恢复音量。
          audio_task_unmute_amp_if_route_allows();
          s_task_paused = false;
          success = true;
          LOGD("[音频] 服务命令“恢复”：请求=%lu", (unsigned long)cmd.request_id);
        } else {
          s_task_paused = false;
          audio_task_keep_amp_safe_muted();
          success = false;
          LOGD("[音频] 恢复请求已忽略：当前没有活动音频 请求=%lu",
               (unsigned long)cmd.request_id);
        }
      } else if (cmd.type == CMD_SET_OUTPUT_ROUTE) {
        const bool route_unchanged =
            cmd.output_route_noop_if_same &&
            audio_output_route_get() == cmd.output_route;
        if (route_unchanged) {
          // 在 AudioTask 串行上下文内确认已在目标路线，跳过硬件重切。
          success = true;
        } else {
          // 路由切换期间先静音，避免功放、蓝牙和模拟输入切换产生瞬态噪声。
          audio_task_keep_amp_safe_muted();
          success = audio_output_route_apply_from_audio_task(cmd.output_route);

          if (success && audio_output_route_is_speaker()) {
            // 切回功放时等待模拟链路稳定，再根据当前播放状态决定是否取消静音。
            audio_task_wait_with_playback(150);
            if ((audio_is_playing() || s_task_playing) && !s_task_paused && s_task_fade_gain > 0.0f) {
              audio_task_unmute_amp_if_route_allows();
            } else {
              audio_task_keep_amp_safe_muted();
            }
          }
        }

        LOGD("[音频] 服务命令“切换输出”：路线=%s 成功=%d 请求=%lu",
             audio_output_route_label(),
             success ? 1 : 0,
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_SET_AMP_MUTE) {
        success = audio_output_route_set_amp_mute_from_audio_task(cmd.enabled);
        LOGD("[音频] 服务命令“功放静音”：启用=%d 成功=%d 请求=%lu",
             cmd.enabled ? 1 : 0,
             success ? 1 : 0,
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_SET_AMP_SHUTDOWN) {
        // 关断前必须先静音；解除关断后保持静音，取消静音由播放/恢复流程决定。
        if (cmd.enabled) {
          audio_task_keep_amp_safe_muted();
        }
        success = audio_output_route_set_amp_shutdown_from_audio_task(cmd.enabled);
        if (!cmd.enabled) {
          audio_task_keep_amp_safe_muted();
        }
        LOGD("[音频] 服务命令“功放关断”：启用=%d 成功=%d 请求=%lu",
             cmd.enabled ? 1 : 0,
             success ? 1 : 0,
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_SET_USER_VOLUME) {
        success = audio_output_route_set_user_volume_from_audio_task(cmd.volume);
        LOGD("[音频] 服务命令“设置音量”：音量=%u 成功=%d 请求=%lu",
             (unsigned)cmd.volume,
             success ? 1 : 0,
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_STEP_USER_VOLUME) {
        success = audio_output_route_step_user_volume_from_audio_task(cmd.volume_delta);
        LOGD("[音频] 服务命令“步进音量”：增量=%d 成功=%d 请求=%lu",
             (int)cmd.volume_delta,
             success ? 1 : 0,
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_FETCH_TOTAL_MS) {
        const uint32_t t_cmd = millis();
        const bool ok = audio_task_fetch_total_ms_impl(cmd_path, &cmd.result_total_ms);
        const uint32_t t_done = millis();
        success = ok;
        LOGD("[音频] 服务命令“读取总时长”：耗时=%lums 成功=%d 总时长=%u 请求=%lu",
             (unsigned long)(t_done - t_cmd),
             ok ? 1 : 0,
             (unsigned)cmd.result_total_ms,
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_FETCH_LYRICS) {
        const uint32_t t_cmd = millis();
        const bool ok = audio_task_fetch_lyrics_impl(cmd_path, &cmd.result_text, &cmd.result_text_len);
        const uint32_t t_done = millis();
        success = ok;
        LOGD("[音频] 服务命令“读取歌词”：耗时=%lums 成功=%d 字节=%u 请求=%lu",
             (unsigned long)(t_done - t_cmd),
             ok ? 1 : 0,
             (unsigned)(ok ? cmd.result_text_len : 0),
             (unsigned long)cmd.request_id);
      } else if (cmd.type == CMD_FETCH_COVER) {
        const uint32_t t_cmd = millis();
        const bool ok = audio_task_fetch_cover_impl(cmd);
        const uint32_t t_done = millis();
        success = ok;
        LOGD("[音频] 服务命令“读取封面”：耗时=%lums 成功=%d 字节=%u PNG=%d 来源=%u 请求=%lu",
             (unsigned long)(t_done - t_cmd),
             ok ? 1 : 0,
             (unsigned)(ok ? cmd.result_buf_len : 0),
             (int)(ok ? cmd.result_is_png : false),
             (unsigned)cmd.cover_source,
             (unsigned long)cmd.request_id);
      } else {
        success = false;
        LOGW("[音频] 未知请求类型=%u 请求=%lu",
             (unsigned)cmd.type,
             (unsigned long)cmd.request_id);
      }

      cmd.success = success;

      // AudioTask 是运行状态的唯一写入者；命令完成前发布一致快照。
      s_task_playing = audio_is_playing();
      audio_task_publish_state();

      if (cmd.done) {
        if (xSemaphoreGive(cmd.done) != pdTRUE) {
          LOGW("[音频] 请求完成信号发送失败：请求=%lu", (unsigned long)cmd.request_id);
        }
      }

      // 释放 AudioTask 的队列引用。调用方超时后，请求会在这里安全销毁。
      audio_request_release(request);
      request = nullptr;
    }

    // --- 核心：淡入淡出状态机 ---
    if (s_task_paused) {
      if (s_task_fade_gain > 0.0f) {
        s_task_fade_gain -= PAUSE_FADE_STEP;
        if (s_task_fade_gain < 0.0f) s_task_fade_gain = 0.0f;
      }
    } else {
      if (s_task_fade_gain < 1.0f) {
        s_task_fade_gain += PLAY_FADE_STEP;
        if (s_task_fade_gain > 1.0f) s_task_fade_gain = 1.0f;
      }
    }

    // 检测淡出完成：清空 DMA 并由 AudioTask 静音功放，消除暂停后的底噪。
    if (s_task_last_fade_gain > 0.0f && s_task_fade_gain == 0.0f) {
      audio_i2s_zero_dma_buffer();
      if (s_task_paused) {
        audio_task_keep_amp_safe_muted();
      }
    }
    s_task_last_fade_gain = s_task_fade_gain;

    // 只有当增益大于 0，或者虽然暂停但还没淡出完成时，才跑循环
    if (s_task_fade_gain > 0.0f) {
      audio_loop();
    }

    // 2) 同步缓存：处理"自然播放结束"这种情况
    bool was_playing = s_task_playing;
    s_task_playing = audio_is_playing();

    // 播放结束自动复位：如果一首歌自然播放完了（EOF），自动复位暂停状态
    // 否则下一首歌可能会卡在暂停状态
    if (was_playing && !s_task_playing) {
      s_task_paused = false;
      s_task_fade_gain = 1.0f;
      s_task_last_fade_gain = 1.0f;
      audio_task_keep_amp_safe_muted();
    }

    audio_task_publish_state();

    // 3) 优化延迟：淡入淡出期间使用较短延迟
    if (s_task_fade_gain > 0.0f && s_task_fade_gain < 1.0f) {
      vTaskDelay(1);
    } else if (!s_task_playing || s_task_paused) {
      vTaskDelay(10);
    } else {
      // 网络 MP3/FLAC 都会访问 WiFiClient；每轮让出 1 tick，避免低优先级
      // IDLE0 长期得不到运行而触发 task_wdt。本地文件保持轻量 yield。
      const bool network_audio_active =
          (audio_mp3_is_active() && audio_mp3_is_stream_source()) ||
          (audio_flac_is_active() && audio_flac_is_network_source()) ||
          audio_hls_aac_is_active();
      if (network_audio_active) {
        vTaskDelay(1);
      } else {
        taskYIELD();
      }
    }
  }
}

void audio_service_start(void)
{
  if (s_task) return;

  s_q = xQueueCreate(AUDIO_CMD_QUEUE_LEN, sizeof(AudioRequest*));
  if (!s_q) {
    LOGE("[音频] 创建命令队列失败：长度=%u", (unsigned)AUDIO_CMD_QUEUE_LEN);
    return;
  }

  LOGD("[音频] 命令队列已创建：长度=%u 元素大小=%u 字节",
       (unsigned)AUDIO_CMD_QUEUE_LEN,
       (unsigned)sizeof(AudioRequest*));

  const BaseType_t created = xTaskCreatePinnedToCore(audio_task_entry,
                                                     "AudioTask",
                                                     kAudioTaskStackBytes,
                                                     nullptr,
                                                     AUDIO_TASK_PRIO,
                                                     &s_task,
                                                     AUDIO_TASK_CORE);
  if (created != pdPASS || !s_task) {
    LOGE("[音频] 创建 AudioTask 失败：返回值=%ld", (long)created);
    s_task = nullptr;
    vQueueDelete(s_q);
    s_q = nullptr;
  }
}

static bool wait_ready(uint32_t timeout_ms)
{
  const uint32_t t0 = millis();
  while (!audio_service_read_state_snapshot().ready && (millis() - t0) < timeout_ms) {
    vTaskDelay(1);
  }
  return audio_service_read_state_snapshot().ready;
}

static uint32_t audio_request_timeout_ms(AudioCmdType type)
{
  switch (type) {
    case CMD_STOP:
      return 5000;
    case CMD_PLAY:
      return 5000;
    case CMD_PLAY_STREAM_MP3:
      return 12000;
    case CMD_PLAY_STREAM_FLAC:
    case CMD_PLAY_STREAM_HLS_AAC:
    case CMD_PLAY_STREAM_AAC:
      return 20000;
    case CMD_SEEK_MS:
      // NAS FLAC seek 可能遇到 Range 重连，同步调用预留足够等待时间。
      return 45000;
    case CMD_FETCH_LYRICS:
      return 3000;
    case CMD_FETCH_COVER:
    case CMD_FETCH_TOTAL_MS:
      return 5000;
    case CMD_PAUSE:
    case CMD_RESUME:
    case CMD_SET_AMP_MUTE:
    case CMD_SET_AMP_SHUTDOWN:
    case CMD_SET_USER_VOLUME:
    case CMD_STEP_USER_VOLUME:
      return 2000;
    case CMD_SET_OUTPUT_ROUTE:
      return 4000;
    default:
      return 2000;
  }
}

static bool dispatch_request(AudioRequest* request, bool wait)
{
  if (!request) return false;

  if (!wait_ready(1000)) {
    LOGW("[音频] AudioTask 未就绪：请求=%lu 类型=%u",
         (unsigned long)request->request_id,
         (unsigned)request->type);
    return false;
  }
  if (!s_q) {
    LOGW("[音频] 命令队列不可用：请求=%lu", (unsigned long)request->request_id);
    return false;
  }
  if (wait && !request->done) {
    LOGE("[音频] 同步请求缺少完成信号量：请求=%lu", (unsigned long)request->request_id);
    return false;
  }

  // 入队前增加 AudioTask 引用。即使调用方随后等待超时，请求对象仍然有效。
  audio_request_retain(request);
  AudioRequest* queued_request = request;

  // 使用 100ms 超时，避免 UI 线程因队列满而长时间阻塞。
  if (xQueueSend(s_q, &queued_request, pdMS_TO_TICKS(100)) != pdTRUE) {
    LOGW("[音频] 发送请求超时，音频核心忙：请求=%lu 类型=%u",
         (unsigned long)request->request_id,
         (unsigned)request->type);
    audio_request_release(request); // 归还尚未进入队列的 AudioTask 引用
    return false;
  }

  if (!wait) {
    return true;
  }

  const uint32_t timeout_ms = audio_request_timeout_ms(request->type);
  if (xSemaphoreTake(request->done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
    LOGW("[音频] 等待请求完成超时：请求=%lu 类型=%u 超时=%lums；请求将在 AudioTask 完成后释放",
         (unsigned long)request->request_id,
         (unsigned)request->type,
         (unsigned long)timeout_ms);
    return false;
  }

  return request->success;
}

bool audio_service_play(const char* path, bool wait)
{
  if (!path) return false;

  // 本地播放会取代正在连接或播放的网络流。这里只更新取消编号，不直接访问 WiFiClient。
  audio_mp3_audiotools_source_cancel_operation();

  AudioRequest* request = audio_request_new(wait);
  if (!request) return false;
  request->type = CMD_PLAY;
  if (!audio_request_set_path(request, path)) {
    audio_request_release(request);
    return false;
  }

  const bool ok = dispatch_request(request, wait);
  audio_request_release(request); // 释放调用方引用
  return ok;
}

static bool audio_service_queue_stream_request(const char* url,
                                               AudioCmdType command_type,
                                               uint32_t start_offset,
                                               bool probe_audio_offset,
                                               bool wait,
                                               uint32_t* out_request_id,
                                               const char* username = nullptr,
                                               const char* password = nullptr)
{
  if (out_request_id) *out_request_id = 0;
  if (!url || !*url) return false;

  AudioRequest* request = audio_request_new(wait);
  if (!request) return false;

  // 新操作编号会使上一条网络连接/读取路径尽快退出。
  const uint32_t operation_id = audio_mp3_audiotools_source_begin_operation();
  request->type = command_type;
  request->network_operation_id = operation_id;
  request->stream_start_offset = start_offset;
  request->stream_probe_audio_offset = probe_audio_offset;
  if ((username && strlen(username) >= sizeof(request->stream_username)) ||
      (password && strlen(password) >= sizeof(request->stream_password))) {
    audio_request_release(request);
    LOGW("[音频] WebDAV 凭据长度超限，拒绝网络播放请求");
    return false;
  }
  if (username) snprintf(request->stream_username, sizeof(request->stream_username), "%s", username);
  if (password) snprintf(request->stream_password, sizeof(request->stream_password), "%s", password);
  if (!audio_request_set_path(request, url)) {
    if (audio_mp3_audiotools_source_operation_is_current(operation_id)) {
      audio_mp3_audiotools_source_cancel_operation();
    }
    audio_request_release(request);
    return false;
  }

  const uint32_t request_id = request->request_id;
  const bool ok = dispatch_request(request, wait);
  if (ok && out_request_id) {
    *out_request_id = request_id;
  }
  if (!ok && audio_mp3_audiotools_source_operation_is_current(operation_id)) {
    audio_mp3_audiotools_source_cancel_operation();
  }
  audio_request_release(request);
  return ok;
}

bool audio_service_play_stream_mp3(const char* url, bool wait)
{
  return audio_service_queue_stream_request(url, CMD_PLAY_STREAM_MP3, 0, false, wait, nullptr);
}

bool audio_service_play_stream_mp3_from_offset(const char* url, uint32_t start_offset, bool wait)
{
  return audio_service_queue_stream_request(url, CMD_PLAY_STREAM_MP3, start_offset, false, wait, nullptr);
}

bool audio_service_play_stream_mp3_async(const char* url, uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url, CMD_PLAY_STREAM_MP3, 0, false, false, out_request_id);
}

bool audio_service_play_stream_mp3_auto_offset_async(const char* url, uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url, CMD_PLAY_STREAM_MP3, 0, true, false, out_request_id);
}

bool audio_service_play_stream_flac_async(const char* url, uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url,
                                            CMD_PLAY_STREAM_FLAC,
                                            0,
                                            false,
                                            false,
                                            out_request_id);
}

bool audio_service_play_stream_hls_async(const char* url, uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url,
                                            CMD_PLAY_STREAM_HLS_AAC,
                                            0,
                                            false,
                                            false,
                                            out_request_id);
}

bool audio_service_play_stream_aac_async(const char* url, uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url,
                                            CMD_PLAY_STREAM_AAC,
                                            0,
                                            false,
                                            false,
                                            out_request_id);
}

bool audio_service_play_stream_mp3_auto_offset_auth_async(const char* url,
                                                          const char* username,
                                                          const char* password,
                                                          uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url, CMD_PLAY_STREAM_MP3, 0, true, false,
                                            out_request_id, username, password);
}

bool audio_service_play_stream_flac_auth_async(const char* url,
                                               const char* username,
                                               const char* password,
                                               uint32_t* out_request_id)
{
  return audio_service_queue_stream_request(url, CMD_PLAY_STREAM_FLAC, 0, false, false,
                                            out_request_id, username, password);
}

bool audio_service_stop(bool wait)
{
  // 先使正在连接/预缓冲的网络操作失效；HLS 停止时还会主动中断活动 socket。
  audio_mp3_audiotools_source_cancel_operation();

  AudioRequest* request = audio_request_new(wait);
  if (!request) return false;
  request->type = CMD_STOP;

  const bool ok = dispatch_request(request, wait);
  audio_request_release(request);
  return ok;
}

bool audio_service_is_playing(void)
{
  return audio_service_read_state_snapshot().playing;
}

bool audio_service_fetch_total_ms(const char* path, uint32_t* out_total_ms, bool wait)
{
  if (!path || !out_total_ms) return false;
  *out_total_ms = 0;

  // 读取类请求必须同步等待，否则调用方无法安全接管返回结果。
  if (!wait) {
    LOGW("[音频] 读取总时长不支持 wait=false：%s", path);
    return false;
  }

  AudioRequest* request = audio_request_new(true);
  if (!request) return false;
  request->type = CMD_FETCH_TOTAL_MS;
  if (!audio_request_set_path(request, path)) {
    audio_request_release(request);
    return false;
  }

  const bool ok = dispatch_request(request, true);
  if (ok) {
    *out_total_ms = request->result_total_ms;
  }
  audio_request_release(request);
  return ok;
}

bool audio_service_fetch_lyrics(const char* path, char** out_text, size_t* out_len, bool wait)
{
  if (!path || !out_text || !out_len) return false;
  *out_text = nullptr;
  *out_len = 0;

  if (!wait) {
    LOGW("[音频] 读取歌词不支持 wait=false：%s", path);
    return false;
  }

  AudioRequest* request = audio_request_new(true);
  if (!request) return false;
  request->type = CMD_FETCH_LYRICS;
  if (!audio_request_set_path(request, path)) {
    audio_request_release(request);
    return false;
  }

  const bool ok = dispatch_request(request, true);
  if (ok) {
    *out_text = request->result_text;
    *out_len = request->result_text_len;
    request->result_text = nullptr; // 结果所有权转交给调用方
    request->result_text_len = 0;
  }
  audio_request_release(request);
  return ok;
}

bool audio_service_fetch_cover(CoverSource cover_source,
                               const char* audio_path,
                               const char* cover_path,
                               uint32_t cover_offset,
                               uint32_t cover_size,
                               uint8_t** out_buf,
                               size_t* out_len,
                               bool* out_is_png,
                               bool wait)
{
  if (!out_buf || !out_len || !out_is_png) return false;
  *out_buf = nullptr;
  *out_len = 0;
  *out_is_png = false;

  if (!wait) {
    LOGW("[音频] 读取封面不支持 wait=false");
    return false;
  }

  AudioRequest* request = audio_request_new(true);
  if (!request) return false;
  request->type = CMD_FETCH_COVER;
  request->cover_source = cover_source;
  request->cover_offset = cover_offset;
  request->cover_size = cover_size;
  if (audio_path && !audio_request_set_path(request, audio_path)) {
    audio_request_release(request);
    return false;
  }
  if (cover_path) {
    strncpy(request->cover_path, cover_path, sizeof(request->cover_path) - 1);
    request->cover_path[sizeof(request->cover_path) - 1] = '\0';
  }

  const bool ok = dispatch_request(request, true);
  if (ok) {
    *out_buf = request->result_buf;
    *out_len = request->result_buf_len;
    *out_is_png = request->result_is_png;
    request->result_buf = nullptr; // 结果所有权转交给调用方
    request->result_buf_len = 0;
  }
  audio_request_release(request);
  return ok;
}

static bool audio_service_dispatch_control(AudioCmdType type,
                                           bool enabled,
                                           AudioOutputRoute route,
                                           uint8_t volume,
                                           bool wait,
                                           bool output_route_noop_if_same = false)
{
  AudioRequest* request = audio_request_new(wait);
  if (!request) return false;

  request->type = type;
  request->enabled = enabled;
  request->output_route = route;
  request->volume = volume;
  request->output_route_noop_if_same = output_route_noop_if_same;

  const bool ok = dispatch_request(request, wait);
  audio_request_release(request);
  return ok;
}

bool audio_service_pause(bool wait)
{
  return audio_service_dispatch_control(CMD_PAUSE, false, AudioOutputRoute::Speaker, 0, wait);
}

bool audio_service_resume(bool wait)
{
  return audio_service_dispatch_control(CMD_RESUME, false, AudioOutputRoute::Speaker, 0, wait);
}

static bool audio_service_queue_seek_request(uint32_t target_ms,
                                             bool wait,
                                             uint32_t* out_request_id,
                                             uint32_t expected_playback_revision = 0)
{
  if (out_request_id) *out_request_id = 0;

  AudioRequest* request = audio_request_new(wait);
  if (!request) return false;
  request->type = CMD_SEEK_MS;
  request->seek_target_ms = target_ms;
  request->playback_revision = expected_playback_revision != 0
      ? expected_playback_revision
      : audio_service_playback_revision_snapshot();

  const uint32_t request_id = request->request_id;
  audio_seek_request_mark_latest(request_id);
  const bool ok = dispatch_request(request, wait);
  if (ok && out_request_id) *out_request_id = request_id;
  if (!ok) audio_seek_request_clear_if_latest(request_id);
  audio_request_release(request);
  return ok;
}

bool audio_service_seek_ms(uint32_t target_ms, bool wait)
{
  return audio_service_queue_seek_request(target_ms, wait, nullptr);
}

bool audio_service_seek_ms_async(uint32_t target_ms, uint32_t* out_request_id)
{
  return audio_service_queue_seek_request(target_ms, false, out_request_id);
}

bool audio_service_seek_ms_async_if_revision(uint32_t target_ms,
                                             uint32_t expected_playback_revision,
                                             uint32_t* out_request_id)
{
  if (expected_playback_revision == 0) {
    if (out_request_id) *out_request_id = 0;
    return false;
  }

  return audio_service_queue_seek_request(target_ms,
                                          false,
                                          out_request_id,
                                          expected_playback_revision);
}

bool audio_service_set_output_route(AudioOutputRoute route, bool wait)
{
  if (route != AudioOutputRoute::HeadphoneOnly &&
      route != AudioOutputRoute::Speaker &&
      route != AudioOutputRoute::BluetoothTx) {
    LOGW("[音频] 拒绝无效输出路线=%u", (unsigned)route);
    return false;
  }
  return audio_service_dispatch_control(CMD_SET_OUTPUT_ROUTE, false, route, 0, wait);
}

bool audio_service_set_output_route_idempotent(AudioOutputRoute route, bool wait)
{
  if (route != AudioOutputRoute::HeadphoneOnly &&
      route != AudioOutputRoute::Speaker &&
      route != AudioOutputRoute::BluetoothTx) {
    LOGW("[音频] 拒绝无效输出路线=%u", (unsigned)route);
    return false;
  }
  return audio_service_dispatch_control(CMD_SET_OUTPUT_ROUTE, false, route, 0, wait, true);
}

bool audio_service_set_amp_mute(bool enabled, bool wait)
{
  return audio_service_dispatch_control(CMD_SET_AMP_MUTE, enabled, AudioOutputRoute::Speaker, 0, wait);
}

bool audio_service_set_amp_shutdown(bool enabled, bool wait)
{
  return audio_service_dispatch_control(CMD_SET_AMP_SHUTDOWN, enabled, AudioOutputRoute::Speaker, 0, wait);
}


bool audio_service_set_user_volume(uint8_t value, bool wait)
{
  if (value > 100) value = 100;
  return audio_service_dispatch_control(CMD_SET_USER_VOLUME, false, AudioOutputRoute::Speaker, value, wait);
}

bool audio_service_step_user_volume(int delta, bool wait)
{
  if (delta < -100) delta = -100;
  if (delta > 100) delta = 100;

  AudioRequest* request = audio_request_new(wait);
  if (!request) return false;

  request->type = CMD_STEP_USER_VOLUME;
  request->volume_delta = static_cast<int16_t>(delta);

  const bool ok = dispatch_request(request, wait);
  audio_request_release(request);
  return ok;
}

bool audio_service_is_paused(void)
{
  return audio_service_read_state_snapshot().paused;
}

float audio_service_get_fade_gain(void)
{
  // 解码器在 AudioTask 内取增益时直接读取任务私有状态，避免快照延迟一帧。
  if (s_task && xTaskGetCurrentTaskHandle() == s_task) {
    return s_task_fade_gain;
  }
  return audio_service_read_state_snapshot().fade_gain;
}

TaskHandle_t audio_service_get_task_handle(void)
{
  return s_task;
}
