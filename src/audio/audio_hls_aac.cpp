#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Client.h>
#include <HTTPClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "audio/audio_hls_aac.h"
#include "audio/audio_i2s.h"
#include "audio/audio_mp3_source_audiotools.h"
#include "utils/log.h"

#include "esp_aac_dec.h"
#include "esp_audio_dec.h"
#include "esp_audio_simple_dec.h"
#include "esp_ts_dec.h"

namespace {

static constexpr size_t kRingBytes = 256U * 1024U;
static constexpr size_t kRingWriteChunkBytes = 2048U;
static constexpr size_t kInputBytes = 24U * 1024U;
static constexpr size_t kPcmInitialBytes = 16U * 1024U;
// 64 kbps / 7 s AAC segments are about 56 KB each; prefill roughly two segments.
static constexpr size_t kStartupPrefillBytes = 96U * 1024U;
// Raw HTTP AAC-ADTS streams have no segment boundary; a small prefill keeps startup fast.
static constexpr size_t kRawAacPrefillBytes = 16U * 1024U;
// 192 kbps / 10 s AAC segments (CNR live streams) are about 246 KB each.
static constexpr size_t kMaxSegmentBytes = 384U * 1024U;
static constexpr uint32_t kStartupTimeoutMs = 20000U;
static constexpr uint32_t kNoDataTimeoutMs = 30000U;
static constexpr uint32_t kConnectTimeoutMs = 10000U;
static constexpr uint32_t kPlaylistReadTimeoutMs = 10000U;
static constexpr uint32_t kSegmentReadTimeoutMs = 20000U;
static constexpr uint32_t kPlaylistMaxBytes = 16U * 1024U;
static constexpr size_t kPlaylistMaxSegments = 16U;
static constexpr uint32_t kNetTaskStackBytes = 12288U;
static constexpr uint32_t kNetTaskStopTimeoutMs = 3000U;

enum class HlsContainer : uint8_t { Unknown = 0, AacAdts, MpegTs };
enum class DecoderKind : uint8_t { None = 0, Aac, Ts };

static uint8_t* s_ring = nullptr;
static uint8_t* s_segment = nullptr;
static size_t s_segment_capacity = 0;
static size_t s_ring_read = 0;
static size_t s_ring_write = 0;
static size_t s_ring_count = 0;
static SemaphoreHandle_t s_ring_mutex = nullptr;
static TaskHandle_t s_net_task = nullptr;
static SemaphoreHandle_t s_net_task_done = nullptr;
static SemaphoreHandle_t s_active_client_mutex = nullptr;
static Client* s_active_client = nullptr;
static volatile uint32_t s_net_task_done_operation_id = 0;
static volatile bool s_stop_requested = false;
static String s_initial_url;
static size_t s_prefill_threshold = kStartupPrefillBytes;
static volatile bool s_active = false;
static uint32_t s_operation_id = 0;
static portMUX_TYPE s_snapshot_mux = portMUX_INITIALIZER_UNLOCKED;
static AudioHlsAacSnapshot s_snapshot{};
static char s_error[96] = {0};

static uint8_t* s_input = nullptr;
static size_t s_input_capacity = 0;
static bool s_input_is_psram = false;
static size_t s_input_offset = 0;
static size_t s_input_length = 0;
static uint8_t* s_pcm = nullptr;
static size_t s_pcm_capacity = 0;
static bool s_pcm_is_psram = false;
static size_t s_pcm_pending_offset_frames = 0;
static size_t s_pcm_pending_frames = 0;
static uint32_t s_sample_rate = 0;
static uint8_t s_channels = 0;
static HlsContainer s_container = HlsContainer::Unknown;
static DecoderKind s_decoder_kind = DecoderKind::None;
static void* s_decoder = nullptr;
static AudioPlaybackEndReason s_end_reason = AudioPlaybackEndReason::None;
static uint32_t s_decode_error_count = 0;
static bool s_codec_registered = false;

static bool operation_current()
{
  return !s_stop_requested &&
         s_operation_id != 0 &&
         audio_mp3_audiotools_source_operation_is_current(s_operation_id);
}

static const char* buffer_region(const void* ptr, bool is_psram)
{
  if (!ptr) return "none";
  // These buffers are allocated explicitly from either the PSRAM or internal heap.
  return is_psram ? "PSRAM" : "INTERNAL";
}

static void log_hls_memory(const char* stage)
{
  LOGI("[HLS][RAM] %s input=%uB/%s pcm=%uB/%s internal_free=%uB psram_free=%uB",
       stage ? stage : "memory",
       (unsigned)s_input_capacity,
       buffer_region(s_input, s_input_is_psram),
       (unsigned)s_pcm_capacity,
       buffer_region(s_pcm, s_pcm_is_psram),
       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
       (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

static void release_decode_buffers()
{
  log_hls_memory("before-release");
  if (s_input) free(s_input);
  s_input = nullptr;
  s_input_capacity = 0;
  s_input_is_psram = false;
  s_input_offset = 0;
  s_input_length = 0;

  if (s_pcm) free(s_pcm);
  s_pcm = nullptr;
  s_pcm_capacity = 0;
  s_pcm_is_psram = false;
  s_pcm_pending_offset_frames = 0;
  s_pcm_pending_frames = 0;
  log_hls_memory("after-release");
}

static bool register_active_client(Client* client)
{
  if (!client || !s_active_client_mutex ||
      xSemaphoreTake(s_active_client_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  const bool available = s_active_client == nullptr;
  if (available) s_active_client = client;
  xSemaphoreGive(s_active_client_mutex);
  return available;
}

static void unregister_active_client(Client* client)
{
  if (!client || !s_active_client_mutex) return;
  if (xSemaphoreTake(s_active_client_mutex, portMAX_DELAY) != pdTRUE) return;
  if (s_active_client == client) s_active_client = nullptr;
  xSemaphoreGive(s_active_client_mutex);
}

static void abort_active_client()
{
  if (!s_active_client_mutex) return;
  if (xSemaphoreTake(s_active_client_mutex, portMAX_DELAY) != pdTRUE) return;
  if (s_active_client) {
    LOGI("[HLS] 正在中断活动 HTTP 客户端");
    s_active_client->stop();
  }
  xSemaphoreGive(s_active_client_mutex);
}

class HlsActiveClientGuard {
 public:
  explicit HlsActiveClientGuard(Client* client)
      : client_(client), registered_(register_active_client(client)) {}
  ~HlsActiveClientGuard()
  {
    if (registered_) unregister_active_client(client_);
  }
  bool active() const { return registered_; }

 private:
  Client* client_;
  bool registered_;
};

static void clear_error()
{
  s_error[0] = '\0';
  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.error[0] = '\0';
  portEXIT_CRITICAL(&s_snapshot_mux);
}

static void set_error(const char* value)
{
  const char* text = (value && *value) ? value : "hls_failed";
  strncpy(s_error, text, sizeof(s_error) - 1U);
  s_error[sizeof(s_error) - 1U] = '\0';

  portENTER_CRITICAL(&s_snapshot_mux);
  strncpy(s_snapshot.error, s_error, sizeof(s_snapshot.error) - 1U);
  s_snapshot.error[sizeof(s_snapshot.error) - 1U] = '\0';
  portEXIT_CRITICAL(&s_snapshot_mux);
}

static void set_snapshot_flags(bool open, bool connected, bool waiting,
                               bool reconnecting, bool eof)
{
  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.open = open;
  s_snapshot.transport_connected = connected;
  s_snapshot.waiting_for_data = waiting;
  s_snapshot.reconnecting = reconnecting;
  s_snapshot.eof = eof;
  portEXIT_CRITICAL(&s_snapshot_mux);
}

static size_t ring_count_snapshot()
{
  if (!s_ring_mutex || xSemaphoreTake(s_ring_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
    return 0;
  }
  const size_t count = s_ring_count;
  xSemaphoreGive(s_ring_mutex);
  return count;
}

static bool ring_write(const uint8_t* data, size_t length)
{
  if (!data || length == 0 || !s_ring || !s_ring_mutex) return false;

  size_t written = 0;
  while (written < length && operation_current()) {
    if (xSemaphoreTake(s_ring_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
      vTaskDelay(1);
      continue;
    }

    const size_t free_bytes = kRingBytes - s_ring_count;
    size_t count = length - written;
    if (count > free_bytes) count = free_bytes;
    if (count > kRingWriteChunkBytes) count = kRingWriteChunkBytes;

    if (count > 0) {
      size_t first = count;
      const size_t tail = kRingBytes - s_ring_write;
      if (first > tail) first = tail;
      memcpy(s_ring + s_ring_write, data + written, first);
      if (count > first) {
        memcpy(s_ring, data + written + first, count - first);
      }
      s_ring_write = (s_ring_write + count) % kRingBytes;
      s_ring_count += count;
      written += count;
    }
    const size_t now_count = s_ring_count;
    xSemaphoreGive(s_ring_mutex);

    if (count == 0) {
      vTaskDelay(1);
      continue;
    }

    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot.available_bytes = static_cast<uint32_t>(now_count);
    s_snapshot.waiting_for_data = false;
    s_snapshot.last_data_ms = millis();
    if (now_count >= s_prefill_threshold) s_snapshot.prefetch_complete = true;
    portEXIT_CRITICAL(&s_snapshot_mux);
  }
  return written == length;
}

static size_t ring_read(uint8_t* out, size_t capacity)
{
  if (!out || capacity == 0 || !s_ring || !s_ring_mutex) return 0;
  if (xSemaphoreTake(s_ring_mutex, pdMS_TO_TICKS(2)) != pdTRUE) return 0;

  size_t count = capacity;
  if (count > s_ring_count) count = s_ring_count;
  size_t first = count;
  const size_t tail = kRingBytes - s_ring_read;
  if (first > tail) first = tail;
  if (first > 0) memcpy(out, s_ring + s_ring_read, first);
  if (count > first) memcpy(out + first, s_ring, count - first);
  s_ring_read = (s_ring_read + count) % kRingBytes;
  s_ring_count -= count;
  const size_t remaining = s_ring_count;
  xSemaphoreGive(s_ring_mutex);

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.available_bytes = static_cast<uint32_t>(remaining);
  s_snapshot.waiting_for_data = remaining == 0;
  portEXIT_CRITICAL(&s_snapshot_mux);
  return count;
}

static void reset_ring()
{
  if (!s_ring_mutex) return;
  if (xSemaphoreTake(s_ring_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    s_ring_read = 0;
    s_ring_write = 0;
    s_ring_count = 0;
    xSemaphoreGive(s_ring_mutex);
  }
}

static bool ensure_buffers()
{
  if (!s_ring_mutex) s_ring_mutex = xSemaphoreCreateMutex();
  if (!s_net_task_done) s_net_task_done = xSemaphoreCreateBinary();
  if (!s_active_client_mutex) s_active_client_mutex = xSemaphoreCreateMutex();
  if (!s_ring_mutex || !s_net_task_done || !s_active_client_mutex) {
    set_error("hls_sync_alloc_failed");
    return false;
  }

  if (!s_ring) {
    s_ring = static_cast<uint8_t*>(heap_caps_malloc(
        kRingBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (!s_ring) {
    set_error("hls_psram_ring_alloc_failed");
    return false;
  }

  if (!s_segment) {
    s_segment = static_cast<uint8_t*>(heap_caps_malloc(
        kMaxSegmentBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_segment) s_segment_capacity = kMaxSegmentBytes;
  }
  if (!s_segment) {
    set_error("hls_psram_segment_alloc_failed");
    return false;
  }

  if (!s_input) {
    s_input = static_cast<uint8_t*>(heap_caps_malloc(
        kInputBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_input_is_psram = (s_input != nullptr);
    if (!s_input) {
      s_input = static_cast<uint8_t*>(heap_caps_malloc(
          kInputBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!s_input) {
      set_error("hls_input_alloc_failed");
      return false;
    }
    s_input_capacity = kInputBytes;
  }

  if (!s_pcm) {
    s_pcm = static_cast<uint8_t*>(heap_caps_malloc(
        kPcmInitialBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_pcm_is_psram = (s_pcm != nullptr);
    if (!s_pcm) {
      s_pcm = static_cast<uint8_t*>(heap_caps_malloc(
          kPcmInitialBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!s_pcm) {
      set_error("hls_pcm_alloc_failed");
      return false;
    }
    s_pcm_capacity = kPcmInitialBytes;
  }

  log_hls_memory("allocated");
  return true;
}

static String resolve_url(const String& base, const String& reference)
{
  String ref = reference;
  ref.trim();
  if (!ref.length()) return String();
  if (ref.startsWith("http://") || ref.startsWith("https://")) return ref;

  const int scheme_end = base.indexOf("://");
  if (scheme_end < 0) return String();
  const String scheme = base.substring(0, scheme_end);
  const int host_start = scheme_end + 3;
  const int path_start = base.indexOf('/', host_start);
  const String origin = path_start < 0 ? base : base.substring(0, path_start);

  if (ref.startsWith("//")) return scheme + ":" + ref;
  if (ref.startsWith("/")) return origin + ref;

  String base_path = path_start < 0 ? String("/") : base.substring(path_start);
  const int query = base_path.indexOf('?');
  if (query >= 0) base_path = base_path.substring(0, query);
  const int slash = base_path.lastIndexOf('/');
  const String directory = slash >= 0 ? base_path.substring(0, slash + 1) : String("/");
  return origin + directory + ref;
}

struct HlsPlaylist {
  String variant_url;
  String segments[kPlaylistMaxSegments];
  uint64_t media_sequence = 0;
  uint32_t target_duration_s = 3;
  size_t segment_count = 0;
  uint32_t selected_bandwidth = 0;
  bool is_master = false;
  bool end_list = false;
  bool encrypted = false;
  bool fmp4 = false;
  bool byte_range = false;
};

static uint32_t parse_attribute_u32(const String& line, const char* key)
{
  String needle = String(key) + "=";
  int p = line.indexOf(needle);
  if (p < 0) return 0;
  p += needle.length();
  int end = line.indexOf(',', p);
  String value = end < 0 ? line.substring(p) : line.substring(p, end);
  value.replace("\"", "");
  return static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 10));
}

static bool parse_playlist(const String& body, const String& playlist_url,
                           HlsPlaylist& out)
{
  out = HlsPlaylist{};
  if (!body.startsWith("#EXTM3U")) return false;

  bool expect_segment_uri = false;
  bool expect_variant_uri = false;
  uint32_t pending_bandwidth = 0;
  String first_variant;
  uint32_t first_bandwidth = 0;

  int pos = 0;
  while (pos < static_cast<int>(body.length())) {
    int end = body.indexOf('\n', pos);
    if (end < 0) end = body.length();
    String line = body.substring(pos, end);
    pos = end + 1;
    line.trim();
    if (!line.length()) continue;

    if (line.startsWith("#EXT-X-MEDIA-SEQUENCE:")) {
      out.media_sequence = strtoull(line.substring(22).c_str(), nullptr, 10);
    } else if (line.startsWith("#EXT-X-TARGETDURATION:")) {
      const uint32_t duration = static_cast<uint32_t>(
          strtoul(line.substring(22).c_str(), nullptr, 10));
      if (duration > 0 && duration < 30) out.target_duration_s = duration;
    } else if (line.startsWith("#EXT-X-KEY:")) {
      if (line.indexOf("METHOD=NONE") < 0) out.encrypted = true;
    } else if (line.startsWith("#EXT-X-MAP:")) {
      out.fmp4 = true;
    } else if (line.startsWith("#EXT-X-BYTERANGE:")) {
      out.byte_range = true;
    } else if (line == "#EXT-X-ENDLIST") {
      out.end_list = true;
    } else if (line.startsWith("#EXT-X-STREAM-INF:")) {
      expect_variant_uri = true;
      pending_bandwidth = parse_attribute_u32(line, "BANDWIDTH");
    } else if (line.startsWith("#EXTINF:")) {
      expect_segment_uri = true;
    } else if (line[0] != '#') {
      if (expect_variant_uri) {
        const String candidate = resolve_url(playlist_url, line);
        if (!candidate.length()) return false;
        if (!first_variant.length() || pending_bandwidth > first_bandwidth) {
          first_variant = candidate;
          first_bandwidth = pending_bandwidth;
        }
        expect_variant_uri = false;
      } else if (expect_segment_uri) {
        if (out.segment_count < kPlaylistMaxSegments) {
          out.segments[out.segment_count++] = resolve_url(playlist_url, line);
        } else {
          // 保留最新分片，避免长播放列表占用动态内存。
          for (size_t i = 1; i < kPlaylistMaxSegments; ++i) {
            out.segments[i - 1] = out.segments[i];
          }
          out.segments[kPlaylistMaxSegments - 1] = resolve_url(playlist_url, line);
          ++out.media_sequence;
        }
        expect_segment_uri = false;
      }
    }
  }

  if (first_variant.length()) {
    out.is_master = true;
    out.variant_url = first_variant;
    out.selected_bandwidth = first_bandwidth;
    return true;
  }
  if (out.encrypted || out.fmp4 || out.byte_range) return true;
  return out.segment_count > 0;
}

template <typename ClientT>
static bool fetch_playlist_with_client(ClientT& client, const String& url,
                                       String& body, int& status)
{
  HlsActiveClientGuard active_client(&client);
  if (!active_client.active()) {
    set_error("hls_active_client_busy");
    return false;
  }

  HTTPClient http;
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kPlaylistReadTimeoutMs);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("Mozilla/5.0 (ESP32-S3; HLS Radio)");
  if (!http.begin(client, url)) return false;

  status = http.GET();
  if (status < 200 || status >= 300) {
    http.end();
    return false;
  }
  const int size = http.getSize();
  if (size > static_cast<int>(kPlaylistMaxBytes)) {
    http.end();
    return false;
  }
  body = http.getString();
  http.end();
  return body.length() > 0 && body.length() <= kPlaylistMaxBytes;
}

static bool fetch_playlist(const String& url, String& body, int& status)
{
  if (!WiFi.isConnected()) {
    set_error("wifi_disconnected");
    return false;
  }
  if (url.startsWith("https://")) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(kPlaylistReadTimeoutMs);
    return fetch_playlist_with_client(client, url, body, status);
  }
  if (url.startsWith("http://")) {
    WiFiClient client;
    client.setTimeout(kPlaylistReadTimeoutMs);
    return fetch_playlist_with_client(client, url, body, status);
  }
  set_error("hls_url_scheme_unsupported");
  return false;
}

// Stage one complete HLS segment before publishing it to the decoder ring.
// A dropped HTTP response must never leave a partial segment in the live AAC stream.
class HlsSegmentSink : public Stream {
 public:
  explicit HlsSegmentSink(uint32_t operation_id) : operation_id_(operation_id) {}

  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}

  size_t write(uint8_t value) override {
    return write(&value, 1);
  }

  size_t write(const uint8_t* data, size_t length) override {
    if (!data || !length || !operation_current() ||
        operation_id_ != s_operation_id) return 0;
    if (!s_segment || size_ > s_segment_capacity ||
        length > s_segment_capacity - size_) {
      overflow_ = true;
      return 0;
    }
    memcpy(s_segment + size_, data, length);
    size_ += length;
    return length;
  }

  size_t size() const { return size_; }
  const uint8_t* data() const { return s_segment; }
  bool overflow() const { return overflow_; }

 private:
  uint32_t operation_id_;
  size_t size_ = 0;
  bool overflow_ = false;
};

template <typename ClientT>
static bool download_segment_with_client(ClientT& client, const String& url,
                                         uint32_t operation_id, int& status)
{
  HlsActiveClientGuard active_client(&client);
  if (!active_client.active()) {
    set_error("hls_active_client_busy");
    return false;
  }

  HTTPClient http;
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kSegmentReadTimeoutMs);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("Mozilla/5.0 (ESP32-S3; HLS Radio)");
  if (!http.begin(client, url)) return false;

  status = http.GET();
  if (status < 200 || status >= 300) {
    http.end();
    return false;
  }

  const int expected_size = http.getSize();
  if (expected_size > static_cast<int>(s_segment_capacity)) {
    http.end();
    set_error("hls_segment_too_large");
    return false;
  }

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.transport_connected = true;
  s_snapshot.waiting_for_data = true;
  portEXIT_CRITICAL(&s_snapshot_mux);

  HlsSegmentSink sink(operation_id);
  const int written = http.writeToStream(&sink);
  http.end();

  if (!operation_current()) return false;
  if (sink.overflow()) {
    set_error("hls_segment_too_large");
    return false;
  }
  if (written < 0 || sink.size() == 0 ||
      (expected_size > 0 &&
       sink.size() != static_cast<size_t>(expected_size))) {
    return false;
  }

  return ring_write(sink.data(), sink.size());
}

static bool download_segment(const String& url, uint32_t operation_id)
{
  if (!WiFi.isConnected()) {
    set_error("wifi_disconnected");
    return false;
  }

  int status = 0;
  bool ok = false;
  if (url.startsWith("https://")) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(kSegmentReadTimeoutMs);
    ok = download_segment_with_client(client, url, operation_id, status);
  } else if (url.startsWith("http://")) {
    WiFiClient client;
    client.setTimeout(kSegmentReadTimeoutMs);
    ok = download_segment_with_client(client, url, operation_id, status);
  } else {
    set_error("hls_segment_url_invalid");
    return false;
  }

  if (!ok) {
    if (status >= 400) {
      char error[48];
      snprintf(error, sizeof(error), "http_status_%d", status);
      set_error(error);
    } else if (operation_current() && s_error[0] == '\0') {
      set_error("hls_segment_download_failed");
    }
    return false;
  }

  portENTER_CRITICAL(&s_snapshot_mux);
  ++s_snapshot.segment_count;
  s_snapshot.transport_connected = true;
  s_snapshot.waiting_for_data = false;
  portEXIT_CRITICAL(&s_snapshot_mux);
  return true;
}

static void delay_while_operation_current(uint32_t delay_ms, uint32_t operation_id)
{
  while (delay_ms > 0 && operation_current() && operation_id == s_operation_id) {
    const uint32_t slice_ms = delay_ms > 50U ? 50U : delay_ms;
    vTaskDelay(pdMS_TO_TICKS(slice_ms));
    delay_ms -= slice_ms;
  }
}

static void hls_network_task(void* arg)
{
  const uint32_t operation_id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(arg));
  // The initial URL is copied before task creation; the task owns its local copy.
  String playlist_url = s_initial_url;

  uint64_t last_sequence = 0;
  bool have_last_sequence = false;
  bool first_media_playlist = true;
  uint32_t last_success_ms = millis();

  while (operation_current() && operation_id == s_operation_id) {
    if (!WiFi.isConnected()) {
      set_error("wifi_disconnected");
      set_snapshot_flags(true, false, true, true, false);
      delay_while_operation_current(1000U, operation_id);
      if ((uint32_t)(millis() - last_success_ms) >= kNoDataTimeoutMs) break;
      continue;
    }

    String body;
    int status = 0;
    if (!fetch_playlist(playlist_url, body, status)) {
      if (status > 0) {
        char error[48];
        snprintf(error, sizeof(error), "http_status_%d", status);
        set_error(error);
      } else if (s_error[0] == '\0') {
        set_error("hls_playlist_fetch_failed");
      }
      set_snapshot_flags(true, false, true, true, false);
      delay_while_operation_current(1000U, operation_id);
      if ((uint32_t)(millis() - last_success_ms) >= kNoDataTimeoutMs) break;
      continue;
    }

    HlsPlaylist parsed;
    if (!parse_playlist(body, playlist_url, parsed)) {
      set_error("hls_playlist_parse_failed");
      break;
    }
    if (parsed.encrypted) {
      set_error("hls_encrypted_playlist_unsupported");
      break;
    }
    if (parsed.fmp4) {
      set_error("hls_fmp4_playlist_unsupported");
      break;
    }
    if (parsed.byte_range) {
      set_error("hls_byterange_unsupported");
      break;
    }

    clear_error();
    const bool ring_empty = ring_count_snapshot() == 0;
    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot.open = true;
    s_snapshot.transport_connected = true;
    s_snapshot.reconnecting = false;
    ++s_snapshot.playlist_refresh_count;
    s_snapshot.waiting_for_data = ring_empty;
    portEXIT_CRITICAL(&s_snapshot_mux);

    if (parsed.is_master) {
      playlist_url = parsed.variant_url;
      first_media_playlist = true;
      have_last_sequence = false;
      delay_while_operation_current(100U, operation_id);
      continue;
    }

    if (first_media_playlist) {
      size_t start_index = parsed.segment_count > 2 ? parsed.segment_count - 2 : 0;
      if (start_index > 0) {
        last_sequence = parsed.media_sequence + start_index - 1;
        have_last_sequence = true;
      }
      first_media_playlist = false;
    }

    bool downloaded_any = false;
    for (size_t i = 0; i < parsed.segment_count; ++i) {
      const uint64_t sequence = parsed.media_sequence + i;
      if (have_last_sequence && sequence <= last_sequence) continue;
      if (!operation_current() || operation_id != s_operation_id) break;

      set_snapshot_flags(true, true, true, false, false);
      if (!download_segment(parsed.segments[i], operation_id)) {
        set_snapshot_flags(true, false, true, true, false);
        break;
      }

      last_sequence = sequence;
      have_last_sequence = true;
      downloaded_any = true;
      last_success_ms = millis();
      clear_error();
      portENTER_CRITICAL(&s_snapshot_mux);
      s_snapshot.reconnecting = false;
      s_snapshot.transport_connected = true;
      s_snapshot.waiting_for_data = false;
      portEXIT_CRITICAL(&s_snapshot_mux);

    }

    if (parsed.end_list) {
      set_snapshot_flags(true, false, false, false, true);
      break;
    }

    // Reload live playlists at roughly half the target duration.
    uint32_t poll_ms = parsed.target_duration_s * 500U;
    if (poll_ms < 500U) poll_ms = 500U;
    if (poll_ms > 5000U) poll_ms = 5000U;
    if (!downloaded_any) delay_while_operation_current(poll_ms, operation_id);
  }

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.transport_connected = false;
  if (!s_stop_requested && !s_snapshot.eof) s_snapshot.reconnecting = false;
  portEXIT_CRITICAL(&s_snapshot_mux);

  portENTER_CRITICAL(&s_snapshot_mux);
  s_net_task = nullptr;
  s_net_task_done_operation_id = operation_id;
  portEXIT_CRITICAL(&s_snapshot_mux);
  if (s_net_task_done) xSemaphoreGive(s_net_task_done);
  vTaskDelete(nullptr);
}

// Raw HTTP AAC-ADTS live stream (e.g. audio/aac Icecast/Revma endpoints).
// The server keeps one long-lived HTTP response open; bytes are streamed straight into the ring.
class RawAacSink : public Stream {
 public:
  RawAacSink(uint32_t operation_id, bool* got_data)
      : operation_id_(operation_id), got_data_(got_data) {}

  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}

  size_t write(uint8_t value) override {
    return write(&value, 1);
  }

  size_t write(const uint8_t* data, size_t length) override {
    if (!data || !length || !operation_current() ||
        operation_id_ != s_operation_id) return 0;
    if (!ring_write(data, length)) return 0;
    if (got_data_ && !*got_data_) *got_data_ = true;
    return length;
  }

 private:
  uint32_t operation_id_;
  bool* got_data_;
};

template <typename ClientT>
static bool raw_aac_stream_with_client(ClientT& client, const String& url,
                                       uint32_t operation_id, int& status,
                                       bool& got_data, bool& terminal)
{
  terminal = false;
  HlsActiveClientGuard active_client(&client);
  if (!active_client.active()) {
    set_error("hls_active_client_busy");
    return false;
  }

  HTTPClient http;
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kSegmentReadTimeoutMs);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("Mozilla/5.0 (ESP32-S3; AAC Radio)");
  if (!http.begin(client, url)) {
    set_error("http_connect_failed");
    return false;
  }
  static const char* kRawHeaders[] = {"Content-Type"};
  http.collectHeaders(kRawHeaders, 1);

  status = http.GET();
  if (status < 200 || status >= 300) {
    http.end();
    return false;
  }

  String content_type = http.header("Content-Type");
  content_type.toLowerCase();
  if (content_type.startsWith("text/") || content_type.indexOf("mpegurl") >= 0) {
    http.end();
    set_error("aac_stream_not_audio");
    terminal = true;
    return false;
  }

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.open = true;
  s_snapshot.transport_connected = true;
  s_snapshot.reconnecting = false;
  s_snapshot.eof = false;
  portEXIT_CRITICAL(&s_snapshot_mux);

  RawAacSink sink(operation_id, &got_data);
  const int written = http.writeToStream(&sink);
  http.end();

  if (!operation_current() || operation_id != s_operation_id) return false;
  if (written < 0 || !got_data) {
    if (s_error[0] == '\0') set_error("stream_read_failed");
    return false;
  }
  // 直播流不会正常结束；保留已写入的数据并交给外层重连。
  return true;
}

static bool raw_aac_stream_fetch(const String& url, uint32_t operation_id,
                                 int& status, bool& got_data, bool& terminal)
{
  if (!WiFi.isConnected()) {
    set_error("wifi_disconnected");
    return false;
  }
  if (url.startsWith("https://")) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(kSegmentReadTimeoutMs);
    return raw_aac_stream_with_client(client, url, operation_id, status, got_data, terminal);
  }
  if (url.startsWith("http://")) {
    WiFiClient client;
    client.setTimeout(kSegmentReadTimeoutMs);
    return raw_aac_stream_with_client(client, url, operation_id, status, got_data, terminal);
  }
  set_error("aac_stream_url_invalid");
  terminal = true;
  return false;
}

static bool http_status_is_retryable(int status)
{
  return status == 408 || status == 425 || status == 429 ||
         (status >= 500 && status <= 599);
}

static void aac_raw_network_task(void* arg)
{
  const uint32_t operation_id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(arg));
  const String url = s_initial_url;
  uint32_t last_success_ms = millis();

  while (operation_current() && operation_id == s_operation_id) {
    if (!WiFi.isConnected()) {
      set_error("wifi_disconnected");
      set_snapshot_flags(true, false, true, true, false);
      delay_while_operation_current(1000U, operation_id);
      if ((uint32_t)(millis() - last_success_ms) >= kNoDataTimeoutMs) break;
      continue;
    }

    int status = 0;
    bool got_data = false;
    bool terminal = false;
    const bool ok = raw_aac_stream_fetch(url, operation_id, status, got_data, terminal);
    if (!operation_current() || operation_id != s_operation_id) break;

    if (ok) {
      clear_error();
      last_success_ms = millis();
    } else {
      if (status >= 400) {
        char error[48];
        snprintf(error, sizeof(error), "http_status_%d", status);
        set_error(error);
        if (!http_status_is_retryable(status)) terminal = true;
      } else if (!terminal && s_error[0] == '\0') {
        set_error(got_data ? "stream_interrupted" : "stream_read_failed");
      }
      if (got_data) last_success_ms = millis();
    }

    if (terminal) {
      set_snapshot_flags(true, false, false, false, false);
      break;
    }

    set_snapshot_flags(true, false, true, true, false);
    delay_while_operation_current(1000U, operation_id);
    if ((uint32_t)(millis() - last_success_ms) >= kNoDataTimeoutMs) break;
  }

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.transport_connected = false;
  if (!s_stop_requested && !s_snapshot.eof) s_snapshot.reconnecting = false;
  portEXIT_CRITICAL(&s_snapshot_mux);

  portENTER_CRITICAL(&s_snapshot_mux);
  s_net_task = nullptr;
  s_net_task_done_operation_id = operation_id;
  portEXIT_CRITICAL(&s_snapshot_mux);
  if (s_net_task_done) xSemaphoreGive(s_net_task_done);
  vTaskDelete(nullptr);
}

static bool ensure_codec_registration()
{
  if (s_codec_registered) return true;

  esp_audio_err_t aac_ret = esp_aac_dec_register();
  if (aac_ret != ESP_AUDIO_ERR_OK && aac_ret != ESP_AUDIO_ERR_ALREADY_EXIST) {
    set_error("aac_decoder_register_failed");
    return false;
  }

  esp_audio_err_t ts_ret = esp_ts_dec_register();
  if (ts_ret != ESP_AUDIO_ERR_OK && ts_ret != ESP_AUDIO_ERR_ALREADY_EXIST) {
    set_error("ts_decoder_register_failed");
    return false;
  }

  s_codec_registered = true;
  return true;
}

static void close_decoder()
{
  if (!s_decoder) {
    s_decoder_kind = DecoderKind::None;
    return;
  }
  if (s_decoder_kind == DecoderKind::Aac) {
    (void)esp_aac_dec_close(s_decoder);
  } else if (s_decoder_kind == DecoderKind::Ts) {
    esp_audio_simple_dec_close(static_cast<esp_audio_simple_dec_handle_t>(s_decoder));
  }
  s_decoder = nullptr;
  s_decoder_kind = DecoderKind::None;
}

static bool open_decoder(HlsContainer container)
{
  if (!ensure_codec_registration()) return false;

  if (container == HlsContainer::AacAdts) {
    esp_aac_dec_cfg_t cfg{};
    cfg.sample_rate = 44100;
    cfg.channel = 2;
    cfg.bits_per_sample = 16;
    cfg.no_adts_header = false;
    cfg.aac_plus_enable = true;
    const esp_audio_err_t ret = esp_aac_dec_open(&cfg, sizeof(cfg), &s_decoder);
    if (ret != ESP_AUDIO_ERR_OK || !s_decoder) {
      set_error("aac_decoder_open_failed");
      return false;
    }
    s_decoder_kind = DecoderKind::Aac;
    LOGI("[HLS] AAC ADTS 解码器已打开（AAC-Plus enabled）");
    return true;
  }

  if (container == HlsContainer::MpegTs) {
    esp_ts_dec_cfg_t cfg{};
    cfg.aac_plus_enable = true;
    esp_audio_simple_dec_cfg_t simple_cfg{};
    simple_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_TS;
    simple_cfg.dec_cfg = &cfg;
    simple_cfg.cfg_size = sizeof(cfg);
    simple_cfg.use_frame_dec = false;
    esp_audio_simple_dec_handle_t handle = nullptr;
    const esp_audio_err_t ret = esp_audio_simple_dec_open(&simple_cfg, &handle);
    if (ret != ESP_AUDIO_ERR_OK || !handle) {
      set_error("ts_aac_decoder_open_failed");
      return false;
    }
    s_decoder = handle;
    s_decoder_kind = DecoderKind::Ts;
    LOGI("[HLS] MPEG-TS/AAC 解复用解码器已打开");
    return true;
  }

  set_error("hls_container_unknown");
  return false;
}

static bool ensure_pcm_capacity(size_t needed)
{
  if (needed <= s_pcm_capacity) return true;
  size_t requested = needed + 4096U;
  uint8_t* next = static_cast<uint8_t*>(heap_caps_malloc(
      requested, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  const bool next_is_psram = (next != nullptr);
  if (!next) {
    next = static_cast<uint8_t*>(heap_caps_malloc(
        requested, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  if (!next) return false;
  if (s_pcm) {
    memcpy(next, s_pcm, s_pcm_capacity);
    free(s_pcm);
  }
  s_pcm = next;
  s_pcm_capacity = requested;
  s_pcm_is_psram = next_is_psram;
  return true;
}

static bool fill_input()
{
  if (!s_input || s_input_capacity == 0) return false;
  if (s_input_offset + s_input_length == s_input_capacity && s_input_offset > 0) {
    memmove(s_input, s_input + s_input_offset, s_input_length);
    s_input_offset = 0;
  }
  const size_t free_bytes = s_input_capacity - (s_input_offset + s_input_length);
  if (free_bytes == 0) return true;
  const size_t got = ring_read(s_input + s_input_offset + s_input_length, free_bytes);
  s_input_length += got;
  return true;
}

static HlsContainer detect_container()
{
  if (s_input_length < 4) return HlsContainer::Unknown;
  const uint8_t* p = s_input + s_input_offset;

  if (s_input_length >= 3 && p[0] == 'I' && p[1] == 'D' && p[2] == '3') {
    if (s_input_length >= 10) {
      const size_t tag_size =
          ((size_t)(p[6] & 0x7F) << 21) |
          ((size_t)(p[7] & 0x7F) << 14) |
          ((size_t)(p[8] & 0x7F) << 7) |
          ((size_t)(p[9] & 0x7F));
      const size_t skip = 10U + tag_size;
      if (skip < s_input_length) {
        s_input_offset += skip;
        s_input_length -= skip;
        p = s_input + s_input_offset;
      }
    }
  }

  if (p[0] == 0x47 &&
      (s_input_length < 189 || p[188] == 0x47)) {
    return HlsContainer::MpegTs;
  }
  if (p[0] == 0xFF && (p[1] & 0xF6) == 0xF0) {
    return HlsContainer::AacAdts;
  }
  return HlsContainer::Unknown;
}

static void consume_input(size_t count)
{
  if (count > s_input_length) count = s_input_length;
  s_input_offset += count;
  s_input_length -= count;
  if (s_input_length == 0) s_input_offset = 0;
}

static bool resync_input()
{
  const uint8_t* p = s_input + s_input_offset;
  if (s_decoder_kind == DecoderKind::Ts) {
    for (size_t i = 1; i + 188 < s_input_length; ++i) {
      if (p[i] == 0x47 && p[i + 188] == 0x47) {
        consume_input(i);
        return true;
      }
    }
    if (s_input_length > 188) consume_input(s_input_length - 188);
    return false;
  }

  for (size_t i = 1; i + 1 < s_input_length; ++i) {
    if (p[i] == 0xFF && (p[i + 1] & 0xF6) == 0xF0) {
      consume_input(i);
      return true;
    }
  }
  if (s_input_length > 1) consume_input(s_input_length - 1);
  return false;
}

static bool write_pending_pcm()
{
  if (s_pcm_pending_frames == 0) return true;
  const int16_t* samples = reinterpret_cast<const int16_t*>(s_pcm);
  const size_t written = audio_i2s_write_frames(
      samples + s_pcm_pending_offset_frames * 2U,
      s_pcm_pending_frames);
  if (written == SIZE_MAX) {
    s_end_reason = AudioPlaybackEndReason::OutputError;
    set_error("hls_i2s_write_failed");
    return false;
  }
  s_pcm_pending_offset_frames += written;
  s_pcm_pending_frames -= written;
  return true;
}

static bool publish_pcm(size_t decoded_bytes, uint32_t sample_rate,
                        uint8_t channels, uint8_t bits_per_sample)
{
  if (decoded_bytes == 0) return true;
  if (bits_per_sample != 16 || sample_rate < 8000 ||
      (channels != 1 && channels != 2)) {
    set_error("hls_pcm_format_unsupported");
    s_end_reason = AudioPlaybackEndReason::DecodeError;
    return false;
  }

  size_t sample_count = decoded_bytes / sizeof(int16_t);
  if (channels == 1) {
    const size_t frames = sample_count;
    if (!ensure_pcm_capacity(frames * 2U * sizeof(int16_t))) {
      set_error("hls_pcm_expand_alloc_failed");
      s_end_reason = AudioPlaybackEndReason::DecodeError;
      return false;
    }
    int16_t* pcm = reinterpret_cast<int16_t*>(s_pcm);
    for (size_t i = frames; i > 0; --i) {
      const int16_t value = pcm[i - 1U];
      pcm[(i - 1U) * 2U] = value;
      pcm[(i - 1U) * 2U + 1U] = value;
    }
    s_channels = 2;
    s_pcm_pending_frames = frames;
  } else {
    s_channels = 2;
    s_pcm_pending_frames = sample_count / 2U;
  }

  s_pcm_pending_offset_frames = 0;
  if (sample_rate != s_sample_rate) {
    if (!audio_i2s_set_sample_rate(static_cast<int>(sample_rate))) {
      set_error("hls_i2s_sample_rate_failed");
      s_end_reason = AudioPlaybackEndReason::OutputError;
      return false;
    }
    s_sample_rate = sample_rate;
  }
  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.sample_rate = sample_rate;
  s_snapshot.channels = channels;
  portEXIT_CRITICAL(&s_snapshot_mux);
  return write_pending_pcm();
}

static bool decode_one()
{
  if (!s_decoder || s_container == HlsContainer::Unknown) return true;
  if (s_input_length < 512) return true;

  esp_audio_err_t ret = ESP_AUDIO_ERR_FAIL;
  size_t consumed = 0;
  size_t decoded_bytes = 0;
  uint32_t sample_rate = 0;
  uint8_t channels = 0;
  uint8_t bits = 16;

  if (s_decoder_kind == DecoderKind::Aac) {
    esp_audio_dec_in_raw_t raw{};
    raw.buffer = s_input + s_input_offset;
    raw.len = static_cast<uint32_t>(s_input_length);
    esp_audio_dec_out_frame_t frame{};
    frame.buffer = s_pcm;
    frame.len = static_cast<uint32_t>(s_pcm_capacity);
    esp_audio_dec_info_t info{};
    ret = esp_aac_dec_decode(s_decoder, &raw, &frame, &info);
    consumed = raw.consumed;
    decoded_bytes = frame.decoded_size;
    sample_rate = info.sample_rate;
    channels = info.channel;
    bits = info.bits_per_sample;
    if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && frame.needed_size > s_pcm_capacity) {
      if (!ensure_pcm_capacity(frame.needed_size)) {
        set_error("hls_pcm_realloc_failed");
        s_end_reason = AudioPlaybackEndReason::DecodeError;
        return false;
      }
      return true;
    }
  } else if (s_decoder_kind == DecoderKind::Ts) {
    esp_audio_simple_dec_raw_t raw{};
    raw.buffer = s_input + s_input_offset;
    raw.len = static_cast<uint32_t>(s_input_length);
    esp_audio_simple_dec_out_t frame{};
    frame.buffer = s_pcm;
    frame.len = static_cast<uint32_t>(s_pcm_capacity);
    ret = esp_audio_simple_dec_process(
        static_cast<esp_audio_simple_dec_handle_t>(s_decoder), &raw, &frame);
    consumed = raw.consumed;
    decoded_bytes = frame.decoded_size;
    esp_audio_simple_dec_info_t info{};
    if (decoded_bytes > 0 &&
        esp_audio_simple_dec_get_info(
            static_cast<esp_audio_simple_dec_handle_t>(s_decoder), &info) == ESP_AUDIO_ERR_OK) {
      sample_rate = info.sample_rate;
      channels = info.channel;
      bits = info.bits_per_sample;
    }
    if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && frame.needed_size > s_pcm_capacity) {
      if (!ensure_pcm_capacity(frame.needed_size)) {
        set_error("hls_pcm_realloc_failed");
        s_end_reason = AudioPlaybackEndReason::DecodeError;
        return false;
      }
      return true;
    }
  }

  if (consumed > 0) consume_input(consumed);
  if (ret == ESP_AUDIO_ERR_DATA_LACK) return true;
  if (ret != ESP_AUDIO_ERR_OK) {
    ++s_decode_error_count;
    if (s_decode_error_count > 64) {
      set_error("hls_aac_decode_failed");
      s_end_reason = AudioPlaybackEndReason::DecodeError;
      return false;
    }
    if (consumed == 0) (void)resync_input();
    return true;
  }
  if (decoded_bytes > 0) {
    s_decode_error_count = 0;
    return publish_pcm(decoded_bytes, sample_rate, channels, bits);
  }
  if (consumed == 0) return true;
  return true;
}

static bool stop_network_task()
{
  s_stop_requested = true;
  const uint32_t operation_id = s_operation_id;
  if (operation_id == 0 || s_net_task_done_operation_id == operation_id) return true;
  if (!s_net_task_done) {
    LOGW("[HLS] 网络任务完成信号不可用，不能确认停止");
    return false;
  }

  // 先关闭当前 socket，打断 HTTPClient 的阻塞读取，再等待网络任务释放栈和局部对象。
  abort_active_client();

  const uint32_t started = millis();
  while (s_net_task_done_operation_id != operation_id &&
         (uint32_t)(millis() - started) < kNetTaskStopTimeoutMs) {
    (void)xSemaphoreTake(s_net_task_done, pdMS_TO_TICKS(50));
  }
  if (s_net_task_done_operation_id != operation_id) {
    LOGW("[HLS] 网络任务停止等待超时；保留共享缓冲，禁止启动第二个网络音源 op=%lu",
         (unsigned long)operation_id);
    return false;
  }

  LOGI("[HLS] 网络任务已退出 op=%lu 耗时=%lums",
       (unsigned long)operation_id,
       (unsigned long)(millis() - started));
  return true;
}

}  // namespace

static bool start_url_common(const char* url, uint32_t operation_id, bool raw_mode)
{
  if (!audio_hls_aac_stop()) {
    set_error("hls_previous_network_task_busy");
    return false;
  }
  if (s_operation_id != 0) {
    set_error("hls_previous_network_task_busy");
    return false;
  }
  s_end_reason = AudioPlaybackEndReason::None;
  s_error[0] = '\0';
  if (!url || !*url || operation_id == 0) {
    set_error("hls_invalid_url_or_operation");
    return false;
  }
  if (!ensure_buffers()) {
    (void)audio_hls_aac_stop();
    return false;
  }
  if (!audio_mp3_audiotools_source_operation_is_current(operation_id)) {
    set_error("cancelled");
    (void)audio_hls_aac_stop();
    return false;
  }

  reset_ring();
  s_operation_id = operation_id;
  s_stop_requested = false;
  s_active = false;
  s_input_offset = 0;
  s_input_length = 0;
  s_pcm_pending_offset_frames = 0;
  s_pcm_pending_frames = 0;
  s_sample_rate = 0;
  s_channels = 0;
  s_container = HlsContainer::Unknown;
  s_decoder_kind = DecoderKind::None;
  s_decoder = nullptr;
  s_decode_error_count = 0;
  s_prefill_threshold = raw_mode ? kRawAacPrefillBytes : kStartupPrefillBytes;
  s_initial_url = String(url);

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot = AudioHlsAacSnapshot{};
  s_snapshot.buffer_capacity_bytes = kRingBytes;
  s_snapshot.waiting_for_data = true;
  portEXIT_CRITICAL(&s_snapshot_mux);

  (void)xSemaphoreTake(s_net_task_done, 0);
  const BaseType_t created = xTaskCreatePinnedToCore(
      raw_mode ? aac_raw_network_task : hls_network_task,
      raw_mode ? "AacNetTask" : "HlsNetTask",
      kNetTaskStackBytes,
      reinterpret_cast<void*>(static_cast<uintptr_t>(operation_id)),
      3, &s_net_task, 1);
  if (created != pdPASS || !s_net_task) {
    s_net_task = nullptr;
    s_net_task_done_operation_id = operation_id;
    set_error("hls_network_task_create_failed");
    (void)audio_hls_aac_stop();
    return false;
  }

  const uint32_t started = millis();
  bool ready = false;
  while ((uint32_t)(millis() - started) < kStartupTimeoutMs) {
    AudioHlsAacSnapshot snapshot{};
    (void)audio_hls_aac_get_snapshot(&snapshot);
    if (snapshot.prefetch_complete && snapshot.available_bytes > 0) {
      ready = true;
      break;
    }
    if (snapshot.error[0] && !snapshot.reconnecting) break;
    if (!audio_mp3_audiotools_source_operation_is_current(operation_id)) {
      set_error("cancelled");
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }

  if (!ready) {
    if (!s_error[0]) set_error("hls_startup_prefill_timeout");
    (void)audio_hls_aac_stop();
    return false;
  }

  if (!fill_input()) {
    set_error("hls_input_read_failed");
    (void)audio_hls_aac_stop();
    return false;
  }
  s_container = detect_container();
  if (s_container == HlsContainer::Unknown) {
    set_error("hls_unknown_segment_format");
    (void)audio_hls_aac_stop();
    return false;
  }
  if (!open_decoder(s_container)) {
    (void)audio_hls_aac_stop();
    return false;
  }

  audio_i2s_reset_play_pos();
  s_active = true;
  LOGI("[HLS] 起播成功：模式=%s 容器=%s 缓冲=%u/%u URL=%s",
       raw_mode ? "RAW-AAC" : "HLS",
       s_container == HlsContainer::MpegTs ? "MPEG-TS/AAC" : "AAC-ADTS",
       (unsigned)ring_count_snapshot(),
       (unsigned)kRingBytes,
       url);
  return true;
}

bool audio_hls_aac_start_url(const char* url, uint32_t operation_id)
{
  return start_url_common(url, operation_id, false);
}

bool audio_hls_aac_start_raw_url(const char* url, uint32_t operation_id)
{
  return start_url_common(url, operation_id, true);
}

bool audio_hls_aac_stop()
{
  const uint32_t started = millis();
  const uint32_t operation_id = s_operation_id;
  s_active = false;
  close_decoder();

  if (!stop_network_task()) {
    LOGW("[HLS] 停止未完成，保留解码缓冲以避免网络任务访问已释放内存");
    return false;
  }

  s_operation_id = 0;
  s_input_offset = 0;
  s_input_length = 0;
  s_pcm_pending_offset_frames = 0;
  s_pcm_pending_frames = 0;
  s_container = HlsContainer::Unknown;
  s_sample_rate = 0;
  s_channels = 0;
  reset_ring();
  release_decode_buffers();
  s_initial_url = String();
  s_prefill_threshold = kStartupPrefillBytes;
  set_snapshot_flags(false, false, false, false, false);

  LOGI("[HLS] 停止完成 op=%lu 总耗时=%lums",
       (unsigned long)operation_id,
       (unsigned long)(millis() - started));
  return true;
}

bool audio_hls_aac_loop()
{
  if (!s_active || !s_decoder) return false;

  if (!write_pending_pcm()) return false;
  if (s_pcm_pending_frames > 0) return true;

  if (s_input_length < 4096U) {
    (void)fill_input();
  }

  if (s_container == HlsContainer::Unknown) {
    s_container = detect_container();
    if (s_container == HlsContainer::Unknown && s_input_length > 4096U) {
      set_error("hls_unknown_segment_format");
      s_end_reason = AudioPlaybackEndReason::DecodeError;
      return false;
    }
  }

  if (s_input_length == 0) {
    AudioHlsAacSnapshot snapshot{};
    (void)audio_hls_aac_get_snapshot(&snapshot);
    if (snapshot.eof) {
      s_end_reason = AudioPlaybackEndReason::NaturalEof;
      return false;
    }
    if (!snapshot.reconnecting && snapshot.last_data_ms != 0 &&
        (uint32_t)(millis() - snapshot.last_data_ms) > kNoDataTimeoutMs) {
      set_error("hls_stream_no_data_timeout");
      s_end_reason = AudioPlaybackEndReason::SourceIoError;
      return false;
    }
    return true;
  }

  return decode_one();
}

AudioPlaybackEndReason audio_hls_aac_get_end_reason()
{
  return s_end_reason;
}

bool audio_hls_aac_is_active()
{
  return s_active;
}

uint32_t audio_hls_aac_get_sample_rate()
{
  return s_sample_rate;
}

uint8_t audio_hls_aac_get_channels()
{
  return s_channels;
}

const char* audio_hls_aac_get_last_error()
{
  return s_error;
}

bool audio_hls_aac_get_snapshot(AudioHlsAacSnapshot* out_snapshot)
{
  if (!out_snapshot) return false;
  portENTER_CRITICAL(&s_snapshot_mux);
  *out_snapshot = s_snapshot;
  portEXIT_CRITICAL(&s_snapshot_mux);

  out_snapshot->available_bytes = static_cast<uint32_t>(ring_count_snapshot());
  out_snapshot->buffer_capacity_bytes = kRingBytes;
  out_snapshot->waiting_for_data = out_snapshot->available_bytes == 0;
  return true;
}
