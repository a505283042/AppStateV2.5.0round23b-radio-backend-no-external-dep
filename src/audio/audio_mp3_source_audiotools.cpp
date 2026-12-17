// MP3 HTTP stream source adapter
// 职责：
// 1) 使用 WiFiClient 直接打开 HTTP MP3/ICY 网络流
// 2) 解析并跳过 HTTP 响应头，支持 301/302/307/308 一次跳转
// 3) 适配为 AudioMp3Source
// 4) 不负责 MP3 解码

#include "audio/audio_mp3_source_audiotools.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/log.h"

#define LOG_TAG "APP"

namespace {

static WiFiClient g_client;
static String s_url;
static String s_auth_username;
static String s_auth_password;
static String s_auth_origin;
static bool s_open = false;
static portMUX_TYPE s_snapshot_mux = portMUX_INITIALIZER_UNLOCKED;
static AudioMp3HttpSourceSnapshot s_snapshot;
static portMUX_TYPE s_operation_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_operation_generation = 1;
static uint32_t s_active_operation_id = 0;
static uint32_t s_stream_opened_ms = 0;
static uint32_t s_last_body_data_ms = 0;
static uint32_t s_total_size = 0;
static uint32_t s_current_offset = 0;
static uint32_t s_audio_data_offset = 0;
static uint32_t s_header_content_length = 0;
static uint32_t s_header_content_range_total = 0;
static String s_header_content_type;
static bool s_header_accept_ranges = false;
static char s_last_error[64] = {0};

static void clear_source_error()
{
  s_last_error[0] = '\0';
}

static void set_source_error(const char* error)
{
  if (!error || !*error) {
    clear_source_error();
    return;
  }

  strncpy(s_last_error, error, sizeof(s_last_error) - 1);
  s_last_error[sizeof(s_last_error) - 1] = '\0';
}

static void set_http_status_error(int status_code)
{
  snprintf(s_last_error, sizeof(s_last_error), "http_status_%d", status_code);
  s_last_error[sizeof(s_last_error) - 1] = '\0';
}

constexpr uint16_t kDefaultHttpPort = 80;
constexpr uint32_t kConnectTimeoutMs = 5000;
constexpr uint32_t kConnectSliceMs = 500;
constexpr uint32_t kConnectRetryDelayMs = 25;
constexpr uint32_t kHeaderTimeoutMs = 6000;
constexpr uint32_t kStartupProbeTimeoutMs = 1500;
// HTTP 连接仍然存在但响应体长期没有新数据时，主动退出，避免界面永久停在播放中。
constexpr uint32_t kStreamNoDataTimeoutMs = 12000;
constexpr uint32_t kMaxStartupSkipBytes = 2 * 1024 * 1024u;
constexpr int kMaxRedirects = 2;
constexpr uint32_t kReconnectPollMs = 50;
constexpr uint32_t kReconnectDelaysMs[] = {1000, 2000, 4000, 8000, 15000};
constexpr size_t kReconnectDelayCount =
    sizeof(kReconnectDelaysMs) / sizeof(kReconnectDelaysMs[0]);

struct ParsedUrl {
  String host;
  String path;
  uint16_t port = kDefaultHttpPort;
};

static bool operation_is_current(uint32_t operation_id)
{
  if (operation_id == 0) return false;

  bool current = false;
  portENTER_CRITICAL(&s_operation_mux);
  current = (operation_id == s_operation_generation);
  portEXIT_CRITICAL(&s_operation_mux);
  return current;
}

static bool source_error_is_retryable(const char* error)
{
  if (!error || !*error) return false;

  if (strcmp(error, "wifi_disconnected") == 0 ||
      strcmp(error, "http_connect_failed") == 0 ||
      strcmp(error, "http_header_timeout") == 0 ||
      strcmp(error, "http_header_disconnected") == 0 ||
      strcmp(error, "http_status_line_missing") == 0 ||
      strcmp(error, "tcp_closed_before_eof") == 0 ||
      strcmp(error, "stream_no_data_timeout") == 0) {
    return true;
  }

  static const char kHttpPrefix[] = "http_status_";
  if (strncmp(error, kHttpPrefix, sizeof(kHttpPrefix) - 1u) == 0) {
    const int status = atoi(error + sizeof(kHttpPrefix) - 1u);
    return status == 408 || status == 425 || status == 429 ||
           status == 500 || status == 502 || status == 503 || status == 504;
  }

  return false;
}

static void publish_source_snapshot(bool open,
                                    bool transport_connected,
                                    bool waiting_for_data,
                                    bool eof,
                                    uint32_t available_bytes,
                                    bool mark_data_activity = false)
{
  const uint32_t now_ms = millis();

  portENTER_CRITICAL(&s_snapshot_mux);
  s_snapshot.open = open;
  s_snapshot.transport_connected = transport_connected;
  s_snapshot.waiting_for_data = waiting_for_data;
  s_snapshot.eof = eof;
  s_snapshot.available_bytes = available_bytes;
  if (!open && !eof) {
    // 主动关闭或新连接开始时清空上一条流的数据时间，避免状态页显示旧值。
    s_snapshot.last_data_ms = 0;
  } else if (mark_data_activity) {
    s_snapshot.last_data_ms = now_ms;
  }
  s_snapshot.last_update_ms = now_ms;
  portEXIT_CRITICAL(&s_snapshot_mux);
}

static bool parse_http_url(const char* url, ParsedUrl& out)
{
  if (!url || !*url) {
    set_source_error("invalid_url");
    return false;
  }

  String u(url);
  u.trim();

  const char* prefix = "http://";
  if (!u.startsWith(prefix)) {
    if (u.startsWith("https://")) {
      set_source_error("https_not_supported");
      LOGE("[电台] 暂不支持 HTTPS 流：%s", url);
    } else {
      set_source_error("unsupported_url_scheme");
      LOGE("[电台] 不支持的 URL 协议：%s", url);
    }
    return false;
  }

  String rest = u.substring(strlen(prefix));
  const int slash = rest.indexOf('/');
  String host_port = slash >= 0 ? rest.substring(0, slash) : rest;
  out.path = slash >= 0 ? rest.substring(slash) : String("/");

  if (host_port.length() == 0) {
    set_source_error("invalid_url");
    return false;
  }

  const int colon = host_port.lastIndexOf(':');
  if (colon > 0) {
    out.host = host_port.substring(0, colon);
    const int port = host_port.substring(colon + 1).toInt();
    if (port <= 0 || port > 65535) {
      set_source_error("invalid_url_port");
      return false;
    }
    out.port = static_cast<uint16_t>(port);
  } else {
    out.host = host_port;
    out.port = kDefaultHttpPort;
  }

  if (out.host.length() == 0 || out.path.length() == 0) {
    set_source_error("invalid_url");
    return false;
  }
  return true;
}

static bool read_line_with_timeout(String& line, uint32_t timeout_ms, uint32_t operation_id)
{
  line = "";
  const uint32_t start = millis();

  while (millis() - start < timeout_ms) {
    if (!operation_is_current(operation_id)) {
      set_source_error("cancelled");
      LOGD("[电台] HTTP 头读取已取消：操作=%lu", (unsigned long)operation_id);
      return false;
    }

    while (g_client.available() > 0) {
      const char c = static_cast<char>(g_client.read());
      if (c == '\r') continue;
      if (c == '\n') return true;
      line += c;
      if (line.length() > 512) {
        set_source_error("http_header_line_too_long");
        LOGW("[电台] HTTP 头行过长");
        return false;
      }
    }

    if (!g_client.connected()) {
      if (line.length() == 0) {
        set_source_error("http_header_disconnected");
      }
      return line.length() > 0;
    }

    delay(5);
  }

  set_source_error("http_header_timeout");
  LOGW("[电台] HTTP 头读取超时");
  return false;
}

static uint32_t id3_synchsafe32(const uint8_t* p)
{
  if (!p) return 0;
  return ((uint32_t)(p[0] & 0x7F) << 21) |
         ((uint32_t)(p[1] & 0x7F) << 14) |
         ((uint32_t)(p[2] & 0x7F) << 7) |
         ((uint32_t)(p[3] & 0x7F));
}

static bool read_body_exact(uint8_t* dst,
                            size_t len,
                            uint32_t timeout_ms,
                            uint32_t operation_id)
{
  if (!dst || len == 0) return false;

  size_t copied = 0;
  const uint32_t started_ms = millis();
  while (copied < len && millis() - started_ms < timeout_ms) {
    if (!operation_is_current(operation_id) || !WiFi.isConnected()) {
      return false;
    }

    const int available = g_client.available();
    if (available > 0) {
      size_t want = len - copied;
      if ((size_t)available < want) want = (size_t)available;
      const int n = g_client.read(dst + copied, want);
      if (n > 0) {
        copied += (size_t)n;
        continue;
      }
    }

    if (!g_client.connected() && g_client.available() <= 0) {
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }

  return copied == len;
}

static int parse_status_code(const String& status_line)
{
  // 支持 HTTP/1.x 200，也兼容部分 ICY 200 OK 响应。
  if (status_line.startsWith("ICY ")) {
    return status_line.substring(4, 7).toInt();
  }

  const int first_space = status_line.indexOf(' ');
  if (first_space < 0 || first_space + 3 > status_line.length()) return 0;
  return status_line.substring(first_space + 1, first_space + 4).toInt();
}

static String make_redirect_url(const ParsedUrl& current, const String& location)
{
  String loc = location;
  loc.trim();

  if (loc.startsWith("http://") || loc.startsWith("https://")) {
    return loc;
  }

  if (loc.startsWith("/")) {
    String base = "http://" + current.host;
    if (current.port != kDefaultHttpPort) {
      base += ":";
      base += String(current.port);
    }
    return base + loc;
  }

  // 相对路径：按当前目录拼接。
  String dir = current.path;
  const int last_slash = dir.lastIndexOf('/');
  dir = last_slash >= 0 ? dir.substring(0, last_slash + 1) : String("/");

  String base = "http://" + current.host;
  if (current.port != kDefaultHttpPort) {
    base += ":";
    base += String(current.port);
  }
  return base + dir + loc;
}

static bool read_response_header(const ParsedUrl& current, int& status_code, String& location, uint32_t operation_id)
{
  s_header_content_length = 0;
  s_header_content_range_total = 0;
  s_header_content_type.remove(0);
  s_header_accept_ranges = false;
  const uint32_t header_started_ms = millis();
  String line;

  auto remaining_timeout_ms = [&]() -> uint32_t {
    const uint32_t elapsed_ms = millis() - header_started_ms;
    return elapsed_ms < kHeaderTimeoutMs ? (kHeaderTimeoutMs - elapsed_ms) : 0;
  };

  uint32_t remaining_ms = remaining_timeout_ms();
  if (remaining_ms == 0 || !read_line_with_timeout(line, remaining_ms, operation_id)) {
    if (s_last_error[0] == '\0') set_source_error("http_status_line_missing");
    LOGE("[电台] 缺少 HTTP 状态行");
    return false;
  }

  status_code = parse_status_code(line);
  if (status_code <= 0) {
    set_source_error("http_status_invalid");
    LOGE("[电台] HTTP 状态行无效：%s", line.c_str());
    return false;
  }
  LOGD("[电台] HTTP 状态: %s", line.c_str());

  for (;;) {
    remaining_ms = remaining_timeout_ms();
    if (remaining_ms == 0 || !read_line_with_timeout(line, remaining_ms, operation_id)) {
      break;
    }

    if (line.length() == 0) {
      return true;
    }

    const int colon = line.indexOf(':');
    if (colon > 0) {
      String key = line.substring(0, colon);
      String value = line.substring(colon + 1);
      key.trim();
      value.trim();
      key.toLowerCase();

      if (key == "location") {
        location = make_redirect_url(current, value);
      } else if (key == "content-length") {
        const uint64_t parsed = strtoull(value.c_str(), nullptr, 10);
        if (parsed <= UINT32_MAX) s_header_content_length = static_cast<uint32_t>(parsed);
      } else if (key == "content-range") {
        const int slash = value.lastIndexOf('/');
        if (slash >= 0 && slash + 1 < value.length()) {
          const uint64_t parsed = strtoull(value.substring(slash + 1).c_str(), nullptr, 10);
          if (parsed <= UINT32_MAX) s_header_content_range_total = static_cast<uint32_t>(parsed);
        }
      } else if (key == "accept-ranges") {
        value.toLowerCase();
        s_header_accept_ranges = value.indexOf("bytes") >= 0;
      } else if (key == "content-type") {
        s_header_content_type = value;
        LOGD("[电台] HTTP 内容类型：%s", value.c_str());
      } else if (key == "icy-name") {
        LOGD("[电台] ICY 名称: %s", value.c_str());
      }
    }
  }

  if (s_last_error[0] == '\0') set_source_error("http_header_incomplete");
  LOGE("[电台] HTTP 头未完整读取，总超时=%lums", (unsigned long)kHeaderTimeoutMs);
  return false;
}


static bool build_basic_auth_header(const ParsedUrl& parsed, char* out, size_t out_size)
{
  if (!out || out_size == 0 || !s_auth_username.length()) return false;

  String origin = parsed.host;
  origin += ':';
  origin += String(parsed.port);
  if (!s_auth_origin.length()) s_auth_origin = origin;
  if (origin != s_auth_origin) return false;  // 不向跨主机重定向目标泄露凭据。

  char raw[160];
  const size_t user_len = s_auth_username.length();
  const size_t pass_len = s_auth_password.length();
  if (user_len + 1U + pass_len >= sizeof(raw)) return false;
  memcpy(raw, s_auth_username.c_str(), user_len);
  raw[user_len] = ':';
  if (pass_len) memcpy(raw + user_len + 1U, s_auth_password.c_str(), pass_len);
  const size_t raw_len = user_len + 1U + pass_len;

  static constexpr char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char encoded[224];
  size_t encoded_len = 0;
  for (size_t i = 0; i < raw_len; i += 3U) {
    const uint32_t a = static_cast<uint8_t>(raw[i]);
    const uint32_t b = i + 1U < raw_len ? static_cast<uint8_t>(raw[i + 1U]) : 0U;
    const uint32_t c = i + 2U < raw_len ? static_cast<uint8_t>(raw[i + 2U]) : 0U;
    const uint32_t triple = (a << 16U) | (b << 8U) | c;
    encoded[encoded_len++] = alphabet[(triple >> 18U) & 0x3FU];
    encoded[encoded_len++] = alphabet[(triple >> 12U) & 0x3FU];
    encoded[encoded_len++] = i + 1U < raw_len ? alphabet[(triple >> 6U) & 0x3FU] : '=';
    encoded[encoded_len++] = i + 2U < raw_len ? alphabet[triple & 0x3FU] : '=';
  }
  encoded[encoded_len] = '\0';
  const int written = snprintf(out, out_size, "Authorization: Basic %s\r\n", encoded);
  return written > 0 && static_cast<size_t>(written) < out_size;
}

static bool open_http_stream_once(const char* url, uint32_t start_offset, uint32_t operation_id, String& redirect_url)
{
  redirect_url = String();

  if (!operation_is_current(operation_id)) {
    set_source_error("cancelled");
    return false;
  }

  ParsedUrl parsed{};
  if (!parse_http_url(url, parsed)) {
    LOGE("[电台] 无效 流 URL: %s", url ? url : "<null>");
    return false;
  }

  LOGD("[电台] HTTP 连接 主机=%s 端口=%u 路径=%s", parsed.host.c_str(), parsed.port, parsed.path.c_str());

  g_client.stop();
  // setTimeout() 的单位是秒，只影响 Stream 读取；TCP connect 使用下方毫秒超时重载。
  g_client.setTimeout((kHeaderTimeoutMs + 999u) / 1000u);

  bool connected = false;
  const uint32_t connect_started_ms = millis();
  while (operation_is_current(operation_id) &&
         WiFi.isConnected() &&
         millis() - connect_started_ms < kConnectTimeoutMs) {
    const uint32_t elapsed_ms = millis() - connect_started_ms;
    const uint32_t remaining_ms = kConnectTimeoutMs > elapsed_ms
        ? (kConnectTimeoutMs - elapsed_ms)
        : 0;
    const uint32_t slice_ms = remaining_ms < kConnectSliceMs ? remaining_ms : kConnectSliceMs;
    if (slice_ms == 0) break;

    g_client.stop();
    if (g_client.connect(parsed.host.c_str(), parsed.port, static_cast<int32_t>(slice_ms))) {
      connected = true;
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(kConnectRetryDelayMs));
  }

  if (!connected) {
    if (!operation_is_current(operation_id)) {
      set_source_error("cancelled");
      LOGD("[电台] HTTP 连接已取消：操作=%lu", (unsigned long)operation_id);
    } else if (!WiFi.isConnected()) {
      set_source_error("wifi_disconnected");
      LOGE("[电台] HTTP 连接期间 WiFi 已断开");
    } else {
      set_source_error("http_connect_failed");
      LOGE("[电台] HTTP 连接失败 主机=%s 端口=%u", parsed.host.c_str(), parsed.port);
    }
    g_client.stop();
    return false;
  }

  if (!operation_is_current(operation_id)) {
    set_source_error("cancelled");
    g_client.stop();
    return false;
  }

  // 使用 HTTP/1.0，避免部分电台 chunked/keep-alive 行为导致流读取不稳定。
  g_client.print("GET ");
  g_client.print(parsed.path);
  g_client.print(" HTTP/1.0\r\n");
  g_client.print("Host: ");
  g_client.print(parsed.host);
  if (parsed.port != kDefaultHttpPort) {
    g_client.print(":");
    g_client.print(parsed.port);
  }
  g_client.print("\r\n");
  char auth_header[256] = {};
  if (build_basic_auth_header(parsed, auth_header, sizeof(auth_header))) {
    g_client.print(auth_header);
  }
  g_client.print("User-Agent: ESP32S3-Player/1.0\r\n");
  g_client.print("Accept: audio/mpeg, audio/mp3, */*\r\n");
  if (start_offset > 0) {
    g_client.print("Range: bytes=");
    g_client.print(start_offset);
    g_client.print("-\r\n");
  }
  g_client.print("Icy-MetaData: 0\r\n");
  g_client.print("Connection: close\r\n\r\n");

  int status_code = 0;
  String location;
  if (!read_response_header(parsed, status_code, location, operation_id)) {
    g_client.stop();
    return false;
  }

  if (status_code == 301 || status_code == 302 || status_code == 307 || status_code == 308) {
    if (location.length() == 0) {
      set_source_error("redirect_missing_location");
      LOGE("[电台] HTTP 重定向缺少 Location");
      g_client.stop();
      return false;
    }

    LOGD("[电台] HTTP 重定向 -> %s", location.c_str());
    redirect_url = location;
    g_client.stop();
    return false;
  }

  if (start_offset > 0 && status_code != 206) {
    set_source_error("http_range_not_supported");
    LOGW("[电台] Range 起播被服务器拒绝或忽略 状态=%d offset=%lu URL=%s",
         status_code,
         (unsigned long)start_offset,
         url);
    g_client.stop();
    return false;
  }

  if (status_code < 200 || status_code >= 300) {
    set_http_status_error(status_code);
    LOGE("[电台] HTTP 状态异常=%d URL=%s", status_code, url);
    g_client.stop();
    return false;
  }

  // 携带 audio/aac 的直播流不是 MP3，交给电台层切到 AAC 直连后端。
  String content_type = s_header_content_type;
  content_type.toLowerCase();
  if (content_type.indexOf("aac") >= 0) {
    set_source_error("stream_aac_requires_aac_format");
    LOGW("[电台] 服务器返回 AAC 流，需切换到 AAC 直连后端：Content-Type=%s",
         s_header_content_type.c_str());
    g_client.stop();
    return false;
  }

  if (status_code == 206 && s_header_content_range_total > 0) {
    s_total_size = s_header_content_range_total;
  } else if (status_code == 200 && s_header_content_length > 0) {
    s_total_size = s_header_content_length;
  }
  s_current_offset = start_offset;

  clear_source_error();
  return true;
}

static bool reopen_http_at_offset(uint32_t absolute_offset)
{
  if (!s_open || s_active_operation_id == 0 || !operation_is_current(s_active_operation_id)) {
    set_source_error("cancelled");
    return false;
  }
  if (s_total_size == 0 || absolute_offset >= s_total_size) {
    set_source_error("seek_out_of_range");
    return false;
  }

  const uint32_t operation_id = s_active_operation_id;
  String current_url = s_url;
  bool ok = false;
  for (int attempt = 0; attempt <= kMaxRedirects; ++attempt) {
    String redirect_url;
    ok = open_http_stream_once(current_url.c_str(), absolute_offset, operation_id, redirect_url);
    if (ok) break;
    if (redirect_url.length() == 0) break;
    current_url = redirect_url;
  }
  if (!ok) return false;

  s_url = current_url;
  s_open = true;
  s_active_operation_id = operation_id;
  s_stream_opened_ms = millis();
  const int available = g_client.available();
  s_last_body_data_ms = available > 0 ? s_stream_opened_ms : 0;
  publish_source_snapshot(true,
                          g_client.connected() || available > 0,
                          available <= 0,
                          false,
                          available > 0 ? static_cast<uint32_t>(available) : 0,
                          available > 0);
  LOGI("[NAS MP3] Range seek 已打开：offset=%lu total=%lu",
       (unsigned long)absolute_offset,
       (unsigned long)s_total_size);
  return true;
}

static bool wait_before_reconnect(uint32_t operation_id, uint32_t delay_ms)
{
  const uint32_t started_ms = millis();
  while ((uint32_t)(millis() - started_ms) < delay_ms) {
    if (!operation_is_current(operation_id)) {
      set_source_error("cancelled");
      return false;
    }

    const uint32_t elapsed = millis() - started_ms;
    const uint32_t remaining = elapsed < delay_ms ? delay_ms - elapsed : 0;
    const uint32_t slice = remaining < kReconnectPollMs ? remaining : kReconnectPollMs;
    if (slice == 0) break;
    publish_source_snapshot(true, false, true, false, 0);
    vTaskDelay(pdMS_TO_TICKS(slice));
  }
  return operation_is_current(operation_id);
}

static bool reconnect_http_at_current_offset(const char* trigger_error)
{
  const uint32_t operation_id = s_active_operation_id;
  const uint32_t resume_offset = s_current_offset;
  char cause[64] = {0};
  strncpy(cause,
          trigger_error && *trigger_error ? trigger_error : "tcp_closed_before_eof",
          sizeof(cause) - 1u);

  if (operation_id == 0 || !operation_is_current(operation_id)) {
    set_source_error("cancelled");
    return false;
  }
  if (s_total_size == 0 || resume_offset >= s_total_size) {
    return false;
  }
  if (!source_error_is_retryable(cause)) {
    set_source_error(cause);
    return false;
  }

  g_client.stop();
  LOGW("[NAS MP3] 网络中断：原因=%s offset=%lu/%lu，准备 Range 续传",
       cause,
       (unsigned long)resume_offset,
       (unsigned long)s_total_size);

  for (size_t i = 0; i < kReconnectDelayCount; ++i) {
    LOGW("[NAS MP3] 准备 Range 续传：尝试=%u/%u 延迟=%lums offset=%lu 原因=%s",
         (unsigned)(i + 1u),
         (unsigned)kReconnectDelayCount,
         (unsigned long)kReconnectDelaysMs[i],
         (unsigned long)resume_offset,
         cause);

    if (!wait_before_reconnect(operation_id, kReconnectDelaysMs[i])) {
      set_source_error("cancelled");
      return false;
    }

    if (reopen_http_at_offset(resume_offset)) {
      clear_source_error();
      LOGI("[NAS MP3] Range 续传成功：offset=%lu 尝试=%u/%u",
           (unsigned long)resume_offset,
           (unsigned)(i + 1u),
           (unsigned)kReconnectDelayCount);
      return true;
    }

    const char* latest = s_last_error[0] ? s_last_error : "http_reconnect_failed";
    strncpy(cause, latest, sizeof(cause) - 1u);
    cause[sizeof(cause) - 1u] = '\0';
    LOGW("[NAS MP3] Range 续传失败：尝试=%u/%u offset=%lu 错误=%s WiFi=%d",
         (unsigned)(i + 1u),
         (unsigned)kReconnectDelayCount,
         (unsigned long)resume_offset,
         cause,
         WiFi.isConnected() ? 1 : 0);
    if (!source_error_is_retryable(cause)) break;
  }

  LOGE("[NAS MP3] Range 续传失败达到上限：offset=%lu 最后错误=%s",
       (unsigned long)resume_offset,
       cause);
  set_source_error("mp3_reconnect_exhausted");
  g_client.stop();
  s_open = false;
  s_active_operation_id = 0;
  s_stream_opened_ms = 0;
  s_last_body_data_ms = 0;
  publish_source_snapshot(false, false, false, false, 0);
  return false;
}

static bool source_is_at_known_eof()
{
  return s_total_size > 0 && s_current_offset >= s_total_size;
}

static int close_source_as_eof(const char* reason)
{
  LOGI("[NAS MP3] HTTP 音源到达结尾：原因=%s offset=%lu total=%lu URL=%s",
       reason && *reason ? reason : "eof",
       (unsigned long)s_current_offset,
       (unsigned long)s_total_size,
       s_url.c_str());
  g_client.stop();
  s_open = false;
  s_active_operation_id = 0;
  s_stream_opened_ms = 0;
  s_last_body_data_ms = 0;
  clear_source_error();
  publish_source_snapshot(false, false, false, true, 0);
  return AUDIO_MP3_SOURCE_EOF;
}

static int http_source_read(void* ctx, uint8_t* dst, size_t bytes)
{
  auto* client = static_cast<WiFiClient*>(ctx);
  if (!client || !dst || bytes == 0) {
    set_source_error("source_read_invalid_argument");
    return AUDIO_MP3_SOURCE_ERROR;
  }
  if (!s_open) return AUDIO_MP3_SOURCE_EOF;

  if (s_active_operation_id == 0 || !operation_is_current(s_active_operation_id)) {
    client->stop();
    s_open = false;
    s_active_operation_id = 0;
    s_stream_opened_ms = 0;
    s_last_body_data_ms = 0;
    publish_source_snapshot(false, false, false, true, 0);
    return AUDIO_MP3_SOURCE_EOF;
  }

  // WiFi 被动断开属于网络读取错误，不能伪装成正常 EOF。
  // 用户主动停止会先使 operation_id 失效，并走上面的取消分支。
  if (!WiFi.isConnected()) {
    if (reconnect_http_at_current_offset("wifi_disconnected")) {
      return AUDIO_MP3_SOURCE_WOULD_BLOCK;
    }
    if (source_is_at_known_eof()) return close_source_as_eof("known_size");
    if (s_last_error[0] == '\0') set_source_error("wifi_disconnected");
    return AUDIO_MP3_SOURCE_ERROR;
  }

  const uint32_t now_ms = millis();
  int avail = client->available();
  if (avail <= 0) {
    if (!client->connected()) {
      // 已读取到 Content-Length/Content-Range 末尾才是真正 EOF；
      // 提前关闭属于传输中断，使用当前位置发起 Range 续传。
      if (source_is_at_known_eof()) {
        return close_source_as_eof("known_size");
      }
      if (s_total_size > 0 && reconnect_http_at_current_offset("tcp_closed_before_eof")) {
        return AUDIO_MP3_SOURCE_WOULD_BLOCK;
      }
      if (s_total_size > 0) return AUDIO_MP3_SOURCE_ERROR;

      // 极少数没有长度信息的直播流仍沿用关闭即 EOF 的旧语义。
      return close_source_as_eof("unknown_size_transport_closed");
    }

    const uint32_t activity_base_ms = s_last_body_data_ms != 0
        ? s_last_body_data_ms
        : s_stream_opened_ms;
    if (activity_base_ms != 0 &&
        (uint32_t)(now_ms - activity_base_ms) >= kStreamNoDataTimeoutMs) {
      LOGW("[NAS MP3] HTTP 流长期无数据：等待=%lums offset=%lu/%lu URL=%s",
           (unsigned long)(now_ms - activity_base_ms),
           (unsigned long)s_current_offset,
           (unsigned long)s_total_size,
           s_url.c_str());
      if (reconnect_http_at_current_offset("stream_no_data_timeout")) {
        return AUDIO_MP3_SOURCE_WOULD_BLOCK;
      }
      if (s_last_error[0] == '\0') set_source_error("stream_no_data_timeout");
      return AUDIO_MP3_SOURCE_ERROR;
    }

    // 网络流暂时没数据时不要在 AudioTask 里紧密轮询 available()。
    // 这里短暂让出 CPU0，避免 IDLE0 长时间无法运行导致 task_wdt。
    publish_source_snapshot(true, true, true, false, 0);
    delay(1);
    return AUDIO_MP3_SOURCE_WOULD_BLOCK;
  }

  size_t want = bytes;
  if ((size_t)avail < want) want = (size_t)avail;

  const int n = client->read(dst, want);
  if (n > 0) {
    s_current_offset += static_cast<uint32_t>(n);
    s_last_body_data_ms = millis();
    const int remaining = avail > n ? (avail - n) : 0;
    const bool transport_connected = client->connected() || remaining > 0;
    publish_source_snapshot(true,
                            transport_connected,
                            false,
                            false,
                            static_cast<uint32_t>(remaining),
                            true);
    return n;
  }

  if (!WiFi.isConnected()) {
    if (reconnect_http_at_current_offset("wifi_disconnected")) {
      return AUDIO_MP3_SOURCE_WOULD_BLOCK;
    }
    if (source_is_at_known_eof()) return close_source_as_eof("known_size");
    if (s_last_error[0] == '\0') set_source_error("wifi_disconnected");
    return AUDIO_MP3_SOURCE_ERROR;
  }

  if (!client->connected()) {
    if (source_is_at_known_eof()) {
      return close_source_as_eof("known_size");
    }
    if (s_total_size > 0 && reconnect_http_at_current_offset("tcp_closed_before_eof")) {
      return AUDIO_MP3_SOURCE_WOULD_BLOCK;
    }
    if (s_total_size > 0) return AUDIO_MP3_SOURCE_ERROR;

    return close_source_as_eof("unknown_size_transport_closed");
  }

  const uint32_t activity_base_ms = s_last_body_data_ms != 0
      ? s_last_body_data_ms
      : s_stream_opened_ms;
  if (activity_base_ms != 0 &&
      (uint32_t)(millis() - activity_base_ms) >= kStreamNoDataTimeoutMs) {
    LOGW("[NAS MP3] HTTP 流读取长期无进展：offset=%lu/%lu URL=%s",
         (unsigned long)s_current_offset,
         (unsigned long)s_total_size,
         s_url.c_str());
    if (reconnect_http_at_current_offset("stream_no_data_timeout")) {
      return AUDIO_MP3_SOURCE_WOULD_BLOCK;
    }
    if (s_last_error[0] == '\0') set_source_error("stream_no_data_timeout");
    return AUDIO_MP3_SOURCE_ERROR;
  }

  // read() 没拿到数据但连接仍在，给系统一点调度时间；下一轮继续执行无数据超时检查。
  publish_source_snapshot(true, true, true, false, 0);
  delay(1);
  return AUDIO_MP3_SOURCE_WOULD_BLOCK;
}

static bool http_source_seek(void* ctx, uint32_t absolute_offset)
{
  (void)ctx;
  return reopen_http_at_offset(absolute_offset);
}

static uint32_t http_source_tell(void* ctx)
{
  (void)ctx;
  return s_current_offset;
}

static uint32_t http_source_size(void* ctx)
{
  (void)ctx;
  return s_total_size;
}

static void http_source_close_impl(void* ctx)
{
  auto* client = static_cast<WiFiClient*>(ctx);
  if (client) {
    client->stop();
  }
  s_open = false;
  s_active_operation_id = 0;
  s_stream_opened_ms = 0;
  s_last_body_data_ms = 0;
  s_total_size = 0;
  s_current_offset = 0;
  s_audio_data_offset = 0;
  s_url = String();
  publish_source_snapshot(false, false, false, false, 0);
}

} // namespace

void audio_mp3_audiotools_source_set_auth(const char* username, const char* password)
{
  s_auth_username = username ? username : "";
  s_auth_password = password ? password : "";
  s_auth_origin.remove(0);
}

uint32_t audio_mp3_audiotools_source_begin_operation()
{
  uint32_t operation_id = 0;
  portENTER_CRITICAL(&s_operation_mux);
  ++s_operation_generation;
  if (s_operation_generation == 0) {
    s_operation_generation = 1;
  }
  operation_id = s_operation_generation;
  portEXIT_CRITICAL(&s_operation_mux);
  return operation_id;
}

void audio_mp3_audiotools_source_cancel_operation()
{
  (void)audio_mp3_audiotools_source_begin_operation();
}

bool audio_mp3_audiotools_source_operation_is_current(uint32_t operation_id)
{
  return operation_is_current(operation_id);
}

bool audio_mp3_audiotools_source_probe_audio_start_offset(const char* url,
                                                           uint32_t operation_id,
                                                           uint32_t* out_offset)
{
  if (out_offset) *out_offset = 0;
  if (!out_offset || !url || !*url || !operation_is_current(operation_id)) {
    return false;
  }

  String current_url(url);
  bool opened = false;
  for (int attempt = 0; attempt <= kMaxRedirects; ++attempt) {
    String redirect_url;
    opened = open_http_stream_once(current_url.c_str(), 0, operation_id, redirect_url);
    if (opened) break;
    if (redirect_url.length() == 0) break;
    current_url = redirect_url;
  }

  if (!opened) {
    g_client.stop();
    return false;
  }

  uint8_t header[10] = {0};
  const bool read_ok = read_body_exact(header, sizeof(header), kStartupProbeTimeoutMs, operation_id);
  g_client.stop();
  if (!read_ok) {
    LOGW("[网络歌曲] AudioTask 起播 ID3 探测失败，回退普通起播 URL=%s", url);
    return false;
  }

  if (header[0] != 'I' || header[1] != 'D' || header[2] != '3') {
    LOGD("[网络歌曲] AudioTask 起播 ID3 探测：无 ID3v2");
    return true;
  }

  const uint8_t major = header[3];
  const uint8_t flags = header[5];
  const uint32_t tag_size = id3_synchsafe32(header + 6);
  uint32_t offset = 10u + tag_size;
  if (major >= 4 && (flags & 0x10)) {
    offset += 10u;
  }

  if (offset <= 10u || offset > kMaxStartupSkipBytes) {
    LOGW("[网络歌曲] AudioTask 起播 ID3 offset 异常 version=2.%u tag=%lu offset=%lu",
         (unsigned)major,
         (unsigned long)tag_size,
         (unsigned long)offset);
    return false;
  }

  *out_offset = offset;
  LOGI("[网络歌曲] AudioTask 起播跳过 ID3v2.%u tag=%lu offset=%lu",
       (unsigned)major,
       (unsigned long)tag_size,
       (unsigned long)offset);
  return true;
}

bool audio_mp3_audiotools_source_open_from_offset(const char* url, uint32_t start_offset, uint32_t operation_id, AudioMp3Source& out_source)
{
  audio_mp3_audiotools_source_close();
  clear_source_error();
  s_total_size = 0;
  s_current_offset = start_offset;
  publish_source_snapshot(false, false, true, false, 0);

  if (!operation_is_current(operation_id)) {
    set_source_error("cancelled");
    LOGD("[电台] HTTP 音源打开请求已过期：操作=%lu", (unsigned long)operation_id);
    publish_source_snapshot(false, false, false, false, 0);
    return false;
  }

  if (!url || !*url) {
    set_source_error("invalid_url");
    LOGE("[电台] HTTP 音源打开失败：URL 为空");
    publish_source_snapshot(false, false, false, false, 0);
    return false;
  }

  if (!WiFi.isConnected()) {
    set_source_error("wifi_disconnected");
    LOGE("[电台] HTTP 音源打开失败：WiFi 未连接");
    publish_source_snapshot(false, false, false, false, 0);
    return false;
  }

  String current_url(url);
  bool ok = false;

  for (int attempt = 0; attempt <= kMaxRedirects; ++attempt) {
    String redirect_url;
    ok = open_http_stream_once(current_url.c_str(), start_offset, operation_id, redirect_url);
    if (ok) break;

    if (redirect_url.length() == 0) {
      break;
    }

    current_url = redirect_url;
  }

  if (!ok) {
    if (s_last_error[0] == '\0') {
      set_source_error("too_many_redirects");
    }
    LOGE("[电台] HTTP 流打开失败：%s offset=%lu 错误=%s",
         url,
         (unsigned long)start_offset,
         s_last_error);
    publish_source_snapshot(false, false, false, false, 0);
    return false;
  }

  clear_source_error();
  s_open = true;
  s_active_operation_id = operation_id;
  s_url = current_url;
  s_audio_data_offset = start_offset;
  s_current_offset = start_offset;
  s_stream_opened_ms = millis();

  const int available = g_client.available();
  if (available > 0) {
    s_last_body_data_ms = s_stream_opened_ms;
  } else {
    s_last_body_data_ms = 0;
  }
  const bool connected = g_client.connected() || available > 0;
  publish_source_snapshot(true,
                          connected,
                          available <= 0,
                          false,
                          available > 0 ? static_cast<uint32_t>(available) : 0,
                          available > 0);

  out_source = AudioMp3Source{};
  out_source.ctx = &g_client;
  out_source.read = http_source_read;
  out_source.seek = http_source_seek;
  out_source.tell = http_source_tell;
  out_source.size = http_source_size;
  out_source.close = http_source_close_impl;
  out_source.debug_name = s_url.c_str();
  out_source.is_stream = true;
  out_source.audio_data_offset = s_audio_data_offset;

  LOGD("[电台] HTTP 流打开成功：%s offset=%lu total=%lu ranges=%d",
       s_url.c_str(),
       (unsigned long)start_offset,
       (unsigned long)s_total_size,
       s_header_accept_ranges ? 1 : 0);
  return true;
}

bool audio_mp3_audiotools_source_open(const char* url, uint32_t operation_id, AudioMp3Source& out_source)
{
  return audio_mp3_audiotools_source_open_from_offset(url, 0, operation_id, out_source);
}

void audio_mp3_audiotools_source_close()
{
  if (s_open) {
    g_client.stop();
    s_open = false;
  }
  s_active_operation_id = 0;
  s_stream_opened_ms = 0;
  s_last_body_data_ms = 0;
  s_total_size = 0;
  s_current_offset = 0;
  s_audio_data_offset = 0;
  s_url = String();
  publish_source_snapshot(false, false, false, false, 0);
}

const char* audio_mp3_audiotools_source_get_last_error()
{
  return s_last_error;
}

bool audio_mp3_audiotools_source_get_snapshot(AudioMp3HttpSourceSnapshot* out_snapshot)
{
  if (!out_snapshot) return false;

  portENTER_CRITICAL(&s_snapshot_mux);
  *out_snapshot = s_snapshot;
  portEXIT_CRITICAL(&s_snapshot_mux);
  return true;
}