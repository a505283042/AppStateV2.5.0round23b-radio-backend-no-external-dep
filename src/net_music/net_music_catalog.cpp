#include "net_music/net_music_catalog.h"
#include "ui/ui.h"

#include <HTTPClient.h>
#include <Preferences.h>
#include <SdFat.h>
#include <WiFi.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <esp_heap_caps.h>

#include "storage/storage.h"
#include "storage/storage_io.h"
#include "storage/system_paths.h"
#include "utils/log.h"

extern SdFat sd;

namespace {

static constexpr uint8_t kMaxNetMusicSources = 8;
static constexpr uint32_t kMaxCatalogTracks = 100000U;
static constexpr uint32_t kMaxCatalogIndexBytes = 64U * 1024U * 1024U;
static constexpr uint32_t kMaxCatalogStringPoolBytes = 32U * 1024U * 1024U;
static constexpr uint32_t kMaxCatalogMetaBytes = 4096U;
static constexpr uint32_t kHttpTimeoutMs = 12000U;
static constexpr uint32_t kHttpIdleTimeoutMs = 15000U;
static constexpr size_t kHttpChunkBytes = 4096U;
static constexpr const char* kDefaultCatalogDirectory = "_FakePod/music-index";
static constexpr const char* kCatalogMetaName = "fakepod_catalog.meta";
static constexpr const char* kCatalogIndexName = "music_index_v2.bin";
static constexpr const char* kCatalogManifestName = "music_manifest_v2.bin";
static constexpr const char* kNetMusicPrefsNs = "netmusic";
static constexpr const char* kNetMusicSourcePrefKey = "source";

struct NetMusicTrackRow {
  uint32_t path_off = 0;
  uint32_t title_off = 0;
  uint32_t artist_off = UINT32_MAX;
  uint32_t album_off = UINT32_MAX;
  uint32_t duration_ms = 0;
  uint8_t format = 0;
};

struct CatalogCandidate {
  char* pool = nullptr;
  uint32_t pool_size = 0;
  NetMusicTrackRow* tracks = nullptr;
  uint32_t track_count = 0;
  uint32_t source_track_count = 0;
  uint32_t index_crc32 = 0;
  uint32_t manifest_crc32 = 0;
  uint64_t revision = 0;
};

struct RemoteCatalogMeta {
  uint32_t catalog_version = 0;
  uint32_t track_count = 0;
  uint32_t index_size = 0;
  uint32_t index_crc32 = 0;
  uint32_t manifest_size = 0;
  uint32_t manifest_crc32 = 0;
  uint32_t track_alias_version = 0;
  uint64_t revision = 0;
};

#pragma pack(push, 1)
struct CatalogFileHeaderV2 {
  char magic[8];
  uint16_t version;
  uint16_t header_size;
  uint16_t section_entry_size;
  uint16_t section_count;
  uint32_t file_size;
  uint32_t payload_crc32;
  uint32_t signature_mode;
  uint32_t track_count;
  uint32_t artist_count;
  uint32_t album_count;
  uint32_t track_artist_ref_count;
  uint32_t lyrics_ref_count;
  uint32_t artwork_ref_count;
};

struct CatalogSectionV2 {
  uint32_t type;
  uint32_t offset;
  uint32_t size;
  uint32_t count;
  uint16_t row_size;
  uint16_t flags;
  uint32_t crc32;
};

struct AlbumDiskRowV2 {
  uint32_t title_off;
  uint32_t display_artist_off;
  uint32_t album_artist_id;
  uint32_t artwork_track_id;
  uint32_t flags;
  uint16_t release_year;
  uint16_t original_year;
};

struct TrackDiskRowV2 {
  uint32_t path_off;
  uint32_t title_off;
  uint32_t display_artist_off;
  uint32_t artist_ref_start;
  uint16_t artist_ref_count;
  uint16_t reserved0;
  uint32_t lyrics_ref_start;
  uint16_t lyrics_ref_count;
  uint16_t reserved1;
  uint32_t album_id;
  uint32_t artwork_ref_id;
  uint32_t metadata_flags;
  uint16_t track_number;
  uint16_t track_total;
  uint16_t disc_number;
  uint16_t disc_total;
  uint16_t release_year;
  uint16_t original_year;
  uint8_t format;
  uint8_t channels;
  uint8_t bits_per_sample;
  uint8_t reserved2;
  uint32_t technical_flags;
  uint64_t file_size_bytes;
  uint32_t sample_rate_hz;
  uint32_t bitrate_kbps;
  uint32_t duration_ms;
  uint64_t total_frames;
  uint64_t audio_data_offset;
  uint64_t metadata_end_offset;
  uint64_t artwork_offset;
  uint32_t artwork_size;
  uint32_t max_frame_size;
  uint16_t max_block_size;
  uint16_t samples_per_frame;
};

struct ManifestFileHeaderV2 {
  char magic[8];
  uint16_t version;
  uint16_t header_size;
  uint16_t record_size;
  uint16_t reserved0;
  uint32_t record_count;
  uint32_t index_payload_crc32;
  uint32_t payload_crc32;
  uint32_t signature_mode;
};

struct ManifestDiskRowV2 {
  uint32_t track_index;
  uint8_t format;
  uint8_t reserved[3];
  uint64_t file_size_bytes;
  int64_t modified_time;
};
#pragma pack(pop)

static_assert(sizeof(CatalogFileHeaderV2) == 52, "FakePod V2 catalog header layout mismatch");
static_assert(sizeof(CatalogSectionV2) == 24, "FakePod V2 section layout mismatch");
static_assert(sizeof(AlbumDiskRowV2) == 24, "FakePod V2 album row layout mismatch");
static_assert(sizeof(TrackDiskRowV2) == 124, "FakePod V2 track row layout mismatch");
static_assert(sizeof(ManifestFileHeaderV2) == 32, "FakePod V2 manifest header layout mismatch");
static_assert(sizeof(ManifestDiskRowV2) == 24, "FakePod V2 manifest row layout mismatch");

static NetMusicTrackRow* s_tracks = nullptr;
static uint32_t s_track_count = 0;
static char* s_pool = nullptr;
static uint32_t s_pool_size = 0;
static bool s_loaded = false;
static bool s_base_loaded = false;
static String s_error;
static String s_base_url;
static String s_username;
static String s_password;
static NetMusicSourceInfo s_sources[kMaxNetMusicSources];
static uint8_t s_source_count = 0;
static uint8_t s_active_source_idx = 0;
static uint32_t s_source_track_count = 0;
static uint32_t s_index_crc32 = 0;
static uint32_t s_manifest_crc32 = 0;
static uint32_t s_track_alias_version = 0;
static uint64_t s_revision = 0;

static String trim_copy(const String& value) {
  String result = value;
  result.trim();
  return result;
}

static void strip_utf8_bom(String& value) {
  if (value.length() >= 3 &&
      static_cast<uint8_t>(value[0]) == 0xEF &&
      static_cast<uint8_t>(value[1]) == 0xBB &&
      static_cast<uint8_t>(value[2]) == 0xBF) {
    value.remove(0, 3);
  }
}

static bool text_path_safe(const String& value) {
  if (value == ".." || value.startsWith("../") ||
      value.indexOf("/../") >= 0 || value.endsWith("/..")) return false;
  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t ch = static_cast<uint8_t>(value[i]);
    if (ch == 0 || ch == '\r' || ch == '\n' || ch < 0x20 || ch == '|') return false;
  }
  return true;
}

static String normalize_relative_path(const String& raw) {
  String value = trim_copy(raw);
  value.replace('\\', '/');
  while (value.startsWith("./")) value.remove(0, 2);
  while (value.startsWith("/")) value.remove(0, 1);
  while (value.endsWith("/") && value.length()) value.remove(value.length() - 1);
  return value;
}

static bool parse_u32(const String& raw, uint32_t* out) {
  if (!out) return false;
  String value = trim_copy(raw);
  if (!value.length()) return false;
  char* end = nullptr;
  const unsigned long parsed = strtoul(value.c_str(), &end, 0);
  if (end == value.c_str() || *end != '\0' || parsed > UINT32_MAX) return false;
  *out = static_cast<uint32_t>(parsed);
  return true;
}

static bool parse_u64(const String& raw, uint64_t* out) {
  if (!out) return false;
  String value = trim_copy(raw);
  if (!value.length()) return false;
  char* end = nullptr;
  const unsigned long long parsed = strtoull(value.c_str(), &end, 0);
  if (end == value.c_str() || *end != '\0') return false;
  *out = static_cast<uint64_t>(parsed);
  return true;
}

static bool read_text_file(const char* path,
                           size_t max_bytes,
                           String& output,
                           bool* missing = nullptr) {
  output.remove(0);
  if (missing) *missing = false;
  StorageSdLockGuard guard(2500);
  if (!guard) {
    s_error = "sd_lock_timeout_read_config";
    return false;
  }

  File32 file;
  if (!file.open(path, O_RDONLY)) {
    if (missing) *missing = true;
    return true;
  }
  const uint64_t size = file.fileSize();
  if (size > max_bytes) {
    file.close();
    s_error = "nas_config_file_too_large";
    return false;
  }
  if (!output.reserve(static_cast<size_t>(size) + 1U)) {
    file.close();
    s_error = "nas_config_alloc_failed";
    return false;
  }
  while (file.available()) {
    const int value = file.read();
    if (value < 0) break;
    output += static_cast<char>(value);
    if (output.length() > max_bytes) {
      file.close();
      output.remove(0);
      s_error = "nas_config_file_too_large";
      return false;
    }
  }
  file.close();
  return true;
}

static bool parse_base_config(const String& text) {
  s_base_url.remove(0);
  s_username.remove(0);
  s_password.remove(0);

  size_t start = 0;
  while (start <= text.length()) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = static_cast<int>(text.length());
    String line = text.substring(start, static_cast<size_t>(end));
    if (line.endsWith("\r")) line.remove(line.length() - 1);
    strip_utf8_bom(line);

    String check = trim_copy(line);
    if (check.length() && !check.startsWith("#") && !check.startsWith(";")) {
      const int equals = line.indexOf('=');
      if (equals >= 0) {
        String key = trim_copy(line.substring(0, equals));
        key.toLowerCase();
        String value = line.substring(equals + 1);
        if (key == "base_url") {
          value.trim();
          s_base_url = value;
        } else if (key == "username") {
          value.trim();
          s_username = value;
        } else if (key == "password") {
          s_password = value;
        }
      } else if (!s_base_url.length()) {
        s_base_url = check;  // 兼容旧版只有一行 URL 的配置文件。
      }
    }

    if (static_cast<size_t>(end) >= text.length()) break;
    start = static_cast<size_t>(end) + 1U;
  }

  if (!s_base_url.startsWith("http://") || s_base_url.length() <= 7U) {
    s_error = "nas_base_url_must_be_http";
    return false;
  }
  if (s_username.length() > 63U || s_password.length() > 95U) {
    s_error = "nas_webdav_credentials_too_long";
    return false;
  }
  if (!s_base_url.endsWith("/")) s_base_url += "/";
  return true;
}

static bool parse_source_line(const String& raw, NetMusicSourceInfo& source) {
  String line = trim_copy(raw);
  strip_utf8_bom(line);
  line.trim();
  if (!line.length() || line.startsWith("#") || line.startsWith(";")) return false;

  const int p1 = line.indexOf('|');
  const int p2 = p1 >= 0 ? line.indexOf('|', p1 + 1) : -1;
  source = NetMusicSourceInfo{};
  if (p1 < 0) {
    source.name = line;
    source.relative_path = line;
  } else {
    source.name = trim_copy(line.substring(0, p1));
    source.relative_path = p2 < 0
        ? trim_copy(line.substring(p1 + 1))
        : trim_copy(line.substring(p1 + 1, p2));
    if (p2 >= 0) source.list_name = trim_copy(line.substring(p2 + 1));
  }

  source.relative_path = normalize_relative_path(source.relative_path);
  // Read only the FakePod_Custom V2 catalog directory; ignore legacy list paths.
  source.list_name = kDefaultCatalogDirectory;
  if (!source.name.length()) {
    source.name = source.relative_path.length() ? source.relative_path : String("NAS音乐");
  }
  if (source.name.length() > 96U || source.relative_path.length() > 384U ||
      source.list_name.length() > 192U ||
      !text_path_safe(source.name) ||
      !text_path_safe(source.relative_path) ||
      !text_path_safe(source.list_name)) {
    return false;
  }
  source.valid = true;
  return true;
}

static void install_default_source() {
  s_source_count = 1;
  s_sources[0] = NetMusicSourceInfo{};
  s_sources[0].name = "NAS音乐";
  s_sources[0].relative_path = "";
  s_sources[0].list_name = kDefaultCatalogDirectory;
  s_sources[0].valid = true;
  s_active_source_idx = 0;
}

static bool parse_sources_config(const String& text) {
  s_source_count = 0;
  size_t start = 0;
  while (start <= text.length()) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = static_cast<int>(text.length());
    String line = text.substring(start, static_cast<size_t>(end));
    String check = trim_copy(line);
    strip_utf8_bom(check);
    check.trim();
    if (check.length() && !check.startsWith("#") && !check.startsWith(";")) {
      NetMusicSourceInfo source;
      if (parse_source_line(line, source) && s_source_count < kMaxNetMusicSources) {
        s_sources[s_source_count++] = source;
      }
    }
    if (static_cast<size_t>(end) >= text.length()) break;
    start = static_cast<size_t>(end) + 1U;
  }
  if (!s_source_count) install_default_source();
  return true;
}

static void release_candidate(CatalogCandidate& candidate) {
  if (candidate.pool) heap_caps_free(candidate.pool);
  if (candidate.tracks) heap_caps_free(candidate.tracks);
  candidate = CatalogCandidate{};
}

static void clear_loaded_catalog() {
  if (s_tracks) heap_caps_free(s_tracks);
  if (s_pool) heap_caps_free(s_pool);
  s_tracks = nullptr;
  s_track_count = 0;
  s_pool = nullptr;
  s_pool_size = 0;
  s_loaded = false;
  s_source_track_count = 0;
  s_index_crc32 = 0;
  s_manifest_crc32 = 0;
  s_track_alias_version = 0;
  s_revision = 0;
}

static uint32_t crc32_update(uint32_t crc, const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    crc ^= bytes[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return crc;
}

static uint32_t crc32_end(uint32_t crc) {
  return crc ^ 0xFFFFFFFFU;
}

static uint16_t expected_section_row_size(uint32_t type) {
  switch (type) {
    case 1: return 1;
    case 2: return 8;
    case 3: return 24;
    case 4: return 8;
    case 5: return 28;
    case 6: return 36;
    case 7: return 124;
    default: return 0;
  }
}

static uint32_t expected_section_count(uint32_t type, const CatalogFileHeaderV2& header) {
  switch (type) {
    case 1: return UINT32_MAX; // String-pool count is its byte length.
    case 2: return header.artist_count;
    case 3: return header.album_count;
    case 4: return header.track_artist_ref_count;
    case 5: return header.lyrics_ref_count;
    case 6: return header.artwork_ref_count;
    case 7: return header.track_count;
    default: return 0;
  }
}

static bool section_table_valid(const CatalogFileHeaderV2& header,
                                const CatalogSectionV2 sections[7]) {
  uint64_t next_offset = sizeof(CatalogFileHeaderV2) +
                         sizeof(CatalogSectionV2) * 7U;
  for (uint32_t i = 0; i < 7U; ++i) {
    const CatalogSectionV2& section = sections[i];
    if (section.type != i + 1U ||
        section.row_size != expected_section_row_size(section.type) ||
        section.offset != next_offset) return false;

    const uint32_t expected_count = expected_section_count(section.type, header);
    if (expected_count != UINT32_MAX && section.count != expected_count) return false;
    if (section.type == 1U && section.count != section.size) return false;

    const uint64_t expected_size =
        static_cast<uint64_t>(section.count) * section.row_size;
    if (expected_size != section.size) return false;
    next_offset += section.size;
    if (next_offset > header.file_size) return false;
  }
  return next_offset == header.file_size;
}

static bool read_exact(File32& file, void* out, size_t bytes) {
  return file.read(out, bytes) == bytes;
}

static bool validate_index_file(File32& file,
                                const RemoteCatalogMeta* expected,
                                CatalogFileHeaderV2& header,
                                CatalogSectionV2 sections[7]) {
  if (!file.seek(0) ||
      !read_exact(file, &header, sizeof(header)) ||
      !read_exact(file, sections, sizeof(CatalogSectionV2) * 7U)) {
    s_error = "v2_index_header_read_failed";
    return false;
  }

  const uint64_t local_size = file.fileSize();
  if (memcmp(header.magic, "FPCATV2", 7) != 0 ||
      header.version != 6U ||
      header.header_size != sizeof(CatalogFileHeaderV2) ||
      header.section_entry_size != sizeof(CatalogSectionV2) ||
      header.section_count != 7U ||
      header.signature_mode != 1U ||
      header.track_count > kMaxCatalogTracks ||
      header.artist_count > kMaxCatalogTracks ||
      header.album_count > kMaxCatalogTracks ||
      header.track_artist_ref_count > 1000000U ||
      header.lyrics_ref_count > 400000U ||
      header.artwork_ref_count > kMaxCatalogTracks ||
      header.file_size != local_size ||
      header.file_size > kMaxCatalogIndexBytes ||
      !section_table_valid(header, sections)) {
    s_error = "v2_index_header_invalid_or_unsupported";
    return false;
  }

  if (expected &&
      (header.file_size != expected->index_size ||
       header.track_count != expected->track_count ||
       header.payload_crc32 != expected->index_crc32)) {
    s_error = "v2_index_meta_mismatch";
    return false;
  }

  uint8_t scratch[1024];
  uint32_t payload_crc = 0xFFFFFFFFU;
  for (uint32_t i = 0; i < 7U; ++i) {
    const CatalogSectionV2& section = sections[i];
    if (!file.seek(section.offset)) {
      s_error = "v2_index_section_seek_failed";
      return false;
    }
    uint32_t section_crc = 0xFFFFFFFFU;
    uint32_t remaining = section.size;
    while (remaining) {
      const size_t request = remaining < sizeof(scratch) ? remaining : sizeof(scratch);
      const size_t got = file.read(scratch, request);
      if (got != request) {
        s_error = "v2_index_section_read_failed";
        return false;
      }
      section_crc = crc32_update(section_crc, scratch, got);
      payload_crc = crc32_update(payload_crc, scratch, got);
      remaining -= static_cast<uint32_t>(got);
    }
    if (crc32_end(section_crc) != section.crc32) {
      s_error = "v2_index_section_crc_mismatch";
      return false;
    }
  }
  if (crc32_end(payload_crc) != header.payload_crc32) {
    s_error = "v2_index_payload_crc_mismatch";
    return false;
  }
  return true;
}

static bool validate_manifest_file(File32& index_file,
                                   File32& manifest_file,
                                   const CatalogFileHeaderV2& index_header,
                                   const CatalogSectionV2 sections[7],
                                   const RemoteCatalogMeta* expected,
                                   uint32_t* out_manifest_crc) {
  ManifestFileHeaderV2 header{};
  const uint64_t local_size = manifest_file.fileSize();
  if (!manifest_file.seek(0) ||
      !read_exact(manifest_file, &header, sizeof(header)) ||
      memcmp(header.magic, "FPMNFV2", 7) != 0 ||
      header.version != 2U ||
      header.header_size != sizeof(ManifestFileHeaderV2) ||
      header.record_size != sizeof(ManifestDiskRowV2) ||
      header.record_count != index_header.track_count ||
      header.record_count > kMaxCatalogTracks ||
      header.index_payload_crc32 != index_header.payload_crc32 ||
      header.signature_mode != 1U ||
      local_size != sizeof(ManifestFileHeaderV2) +
          static_cast<uint64_t>(header.record_count) * sizeof(ManifestDiskRowV2)) {
    s_error = "v2_manifest_header_invalid";
    return false;
  }

  if (expected &&
      (local_size != expected->manifest_size ||
       header.payload_crc32 != expected->manifest_crc32)) {
    s_error = "v2_manifest_meta_mismatch";
    return false;
  }

  if (!index_file.seek(sections[6].offset)) {
    s_error = "v2_manifest_track_seek_failed";
    return false;
  }

  uint32_t crc = 0xFFFFFFFFU;
  for (uint32_t i = 0; i < header.record_count; ++i) {
    TrackDiskRowV2 track{};
    ManifestDiskRowV2 row{};
    if (!read_exact(index_file, &track, sizeof(track)) ||
        !read_exact(manifest_file, &row, sizeof(row))) {
      s_error = "v2_manifest_row_read_failed";
      return false;
    }
    crc = crc32_update(crc, &row, sizeof(row));
    if (row.track_index != i ||
        row.format != track.format ||
        row.file_size_bytes != track.file_size_bytes ||
        row.format > 6U) {
      s_error = "v2_manifest_row_mismatch";
      return false;
    }
  }

  crc = crc32_end(crc);
  if (crc != header.payload_crc32) {
    s_error = "v2_manifest_payload_crc_mismatch";
    return false;
  }
  if (out_manifest_crc) *out_manifest_crc = crc;
  return true;
}

static bool valid_pool_string(const char* pool,
                              uint32_t pool_size,
                              uint32_t offset,
                              bool allow_empty) {
  if (offset == UINT32_MAX) return allow_empty;
  if (!pool || offset >= pool_size) return false;
  if (!allow_empty && pool[offset] == '\0') return false;
  return memchr(pool + offset, '\0', pool_size - offset) != nullptr;
}

static bool safe_track_path(const char* path) {
  if (!path || !path[0]) return false;
  const char* relative = path[0] == '/' ? path + 1 : path;
  if (!relative[0] || strstr(relative, "../") ||
      strcmp(relative, "..") == 0) return false;
  if (strstr(relative, "/..") && relative[strlen(relative) - 1U] == '.') return false;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(relative);
       *p; ++p) {
    if (*p < 0x20U || *p == '\\') return false;
  }
  return true;
}

static bool load_candidate_from_pair(const char* index_path,
                                     const char* manifest_path,
                                     const RemoteCatalogMeta* expected,
                                     CatalogCandidate& candidate) {
  release_candidate(candidate);
  StorageSdLockGuard guard(8000);
  if (!guard) {
    s_error = "sd_lock_timeout_load_v2_catalog";
    return false;
  }

  File32 index_file;
  File32 manifest_file;
  if (!index_file.open(index_path, O_RDONLY)) {
    s_error = "v2_index_cache_missing";
    return false;
  }
  if (!manifest_file.open(manifest_path, O_RDONLY)) {
    index_file.close();
    s_error = "v2_manifest_cache_missing";
    return false;
  }

  CatalogFileHeaderV2 header{};
  CatalogSectionV2 sections[7]{};
  uint32_t manifest_crc = 0;
  bool ok = validate_index_file(index_file, expected, header, sections) &&
            validate_manifest_file(index_file, manifest_file, header, sections,
                                   expected, &manifest_crc);
  if (!ok) {
    index_file.close();
    manifest_file.close();
    return false;
  }

  const CatalogSectionV2& pool_section = sections[0];
  if (pool_section.size == 0U ||
      pool_section.size > kMaxCatalogStringPoolBytes) {
    index_file.close();
    manifest_file.close();
    s_error = "v2_string_pool_size_invalid";
    return false;
  }

  candidate.pool = static_cast<char*>(heap_caps_malloc(
      pool_section.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!candidate.pool) {
    index_file.close();
    manifest_file.close();
    s_error = "v2_string_pool_psram_alloc_failed";
    return false;
  }
  candidate.pool_size = pool_section.size;
  if (!index_file.seek(pool_section.offset)) {
    index_file.close();
    manifest_file.close();
    release_candidate(candidate);
    s_error = "v2_string_pool_seek_failed";
    return false;
  }
  size_t pool_read = 0;
  while (pool_read < candidate.pool_size) {
    const size_t request = candidate.pool_size - pool_read < 4096U
        ? candidate.pool_size - pool_read : 4096U;
    const size_t got = index_file.read(
        candidate.pool + pool_read, request);
    if (got != request) {
      index_file.close();
      manifest_file.close();
      release_candidate(candidate);
      s_error = "v2_string_pool_read_failed";
      return false;
    }
    pool_read += got;
  }

  uint32_t* album_title_offsets = nullptr;
  if (header.album_count) {
    album_title_offsets = static_cast<uint32_t*>(heap_caps_malloc(
        static_cast<size_t>(header.album_count) * sizeof(uint32_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!album_title_offsets) {
      index_file.close();
      manifest_file.close();
      release_candidate(candidate);
      s_error = "v2_album_offsets_psram_alloc_failed";
      return false;
    }
    if (!index_file.seek(sections[2].offset)) {
      heap_caps_free(album_title_offsets);
      index_file.close();
      manifest_file.close();
      release_candidate(candidate);
      s_error = "v2_album_section_seek_failed";
      return false;
    }
    for (uint32_t i = 0; i < header.album_count; ++i) {
      AlbumDiskRowV2 album{};
      if (!read_exact(index_file, &album, sizeof(album))) {
        heap_caps_free(album_title_offsets);
        index_file.close();
        manifest_file.close();
        release_candidate(candidate);
        s_error = "v2_album_row_read_failed";
        return false;
      }
      album_title_offsets[i] = album.title_off;
    }
  }

  if (header.track_count) {
    candidate.tracks = static_cast<NetMusicTrackRow*>(heap_caps_malloc(
        static_cast<size_t>(header.track_count) * sizeof(NetMusicTrackRow),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!candidate.tracks) {
      if (album_title_offsets) heap_caps_free(album_title_offsets);
      index_file.close();
      manifest_file.close();
      release_candidate(candidate);
      s_error = "v2_track_rows_psram_alloc_failed";
      return false;
    }
  }

  if (!index_file.seek(sections[6].offset)) {
    if (album_title_offsets) heap_caps_free(album_title_offsets);
    index_file.close();
    manifest_file.close();
    release_candidate(candidate);
    s_error = "v2_track_section_seek_failed";
    return false;
  }

  uint32_t supported_count = 0;
  for (uint32_t i = 0; i < header.track_count; ++i) {
    TrackDiskRowV2 disk{};
    if (!read_exact(index_file, &disk, sizeof(disk))) {
      if (album_title_offsets) heap_caps_free(album_title_offsets);
      index_file.close();
      manifest_file.close();
      release_candidate(candidate);
      s_error = "v2_track_row_read_failed";
      return false;
    }
    if (disk.format != 1U && disk.format != 2U) continue;

    if (!valid_pool_string(candidate.pool, candidate.pool_size,
                           disk.path_off, false) ||
        !valid_pool_string(candidate.pool, candidate.pool_size,
                           disk.title_off, false) ||
        !valid_pool_string(candidate.pool, candidate.pool_size,
                           disk.display_artist_off, true) ||
        !safe_track_path(candidate.pool + disk.path_off)) {
      if (album_title_offsets) heap_caps_free(album_title_offsets);
      index_file.close();
      manifest_file.close();
      release_candidate(candidate);
      s_error = "v2_track_string_or_path_invalid";
      return false;
    }

    uint32_t album_off = UINT32_MAX;
    if (disk.album_id != UINT32_MAX) {
      if (disk.album_id >= header.album_count) {
        if (album_title_offsets) heap_caps_free(album_title_offsets);
        index_file.close();
        manifest_file.close();
        release_candidate(candidate);
        s_error = "v2_track_album_id_invalid";
        return false;
      }
      album_off = album_title_offsets[disk.album_id];
      if (!valid_pool_string(candidate.pool, candidate.pool_size,
                             album_off, true)) album_off = UINT32_MAX;
    }

    // Avoid aggregate initialization: this project is also built with toolchains
    // whose C++ language mode does not treat structs with default member
    // initializers as aggregates.
    NetMusicTrackRow track;
    track.path_off = disk.path_off;
    track.title_off = disk.title_off;
    track.artist_off = disk.display_artist_off;
    track.album_off = album_off;
    track.duration_ms = disk.duration_ms;
    track.format = disk.format;
    candidate.tracks[supported_count++] = track;
  }

  if (album_title_offsets) heap_caps_free(album_title_offsets);
  index_file.close();
  manifest_file.close();

  candidate.track_count = supported_count;
  candidate.source_track_count = header.track_count;
  candidate.index_crc32 = header.payload_crc32;
  candidate.manifest_crc32 = manifest_crc;
  candidate.revision = expected ? expected->revision : 0ULL;
  return true;
}

static String encode_path_component_string(const String& raw) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  String encoded;
  if (!encoded.reserve(raw.length() * 3U + 1U)) return String();
  for (size_t i = 0; i < raw.length(); ++i) {
    const uint8_t ch = static_cast<uint8_t>(raw[i]);
    const bool unreserved =
        (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
        ch == '_' || ch == '~';
    if (unreserved || ch == '/') {
      encoded += static_cast<char>(ch);
    } else {
      encoded += '%';
      encoded += kHex[(ch >> 4U) & 0x0FU];
      encoded += kHex[ch & 0x0FU];
    }
  }
  return encoded;
}

static bool append_encoded_path(String& url, const String& raw_path) {
  String path = raw_path;
  while (path.startsWith("/")) path.remove(0, 1);
  if (!path.length()) return true;
  String encoded = encode_path_component_string(path);
  if (!encoded.length()) return false;
  if (!url.endsWith("/")) url += '/';
  url += encoded;
  return true;
}

static String build_active_source_root_url() {
  if (!s_base_url.length() || s_active_source_idx >= s_source_count) return String();
  String url = s_base_url;
  if (!append_encoded_path(url, s_sources[s_active_source_idx].relative_path)) {
    s_error = "nas_source_path_encode_failed";
    return String();
  }
  if (!url.endsWith("/")) url += '/';
  return url;
}

static String build_catalog_file_url(const char* filename) {
  if (!filename || !*filename || s_active_source_idx >= s_source_count) return String();
  String url = build_active_source_root_url();
  if (!url.length()) return String();
  if (!append_encoded_path(url, s_sources[s_active_source_idx].list_name)) {
    s_error = "nas_catalog_directory_encode_failed";
    return String();
  }
  if (!url.endsWith("/")) url += '/';
  url += filename;
  return url;
}

static void apply_webdav_auth(HTTPClient& http) {
  if (s_username.length()) {
    http.setAuthorization(s_username.c_str(), s_password.c_str());
  }
}

static bool http_get_text(const String& url, size_t max_bytes, String& output) {
  output.remove(0);
  if (!WiFi.isConnected()) {
    s_error = "wifi_disconnected";
    return false;
  }
  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  http.setReuse(false);
  if (!http.begin(url)) {
    s_error = "webdav_http_begin_failed";
    return false;
  }
  apply_webdav_auth(http);
  http.addHeader("Cache-Control", "no-cache");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    s_error = String("webdav_meta_http_") + String(code);
    http.end();
    return false;
  }
  const int content_size = http.getSize();
  if (content_size > 0 && static_cast<size_t>(content_size) > max_bytes) {
    s_error = "webdav_meta_too_large";
    http.end();
    return false;
  }
  output = http.getString();
  http.end();
  if (!output.length() || output.length() > max_bytes) {
    s_error = "webdav_meta_body_invalid";
    output.remove(0);
    return false;
  }
  return true;
}

static bool parse_remote_meta(const String& text, RemoteCatalogMeta& meta) {
  meta = RemoteCatalogMeta{};
  bool magic_ok = false;
  size_t start = 0;
  while (start <= text.length()) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = static_cast<int>(text.length());
    String line = trim_copy(text.substring(start, static_cast<size_t>(end)));
    strip_utf8_bom(line);
    line.trim();
    if (line == "FAKEPOD_NAS_V1") {
      magic_ok = true;
    } else if (line.length() && !line.startsWith("#")) {
      const int equals = line.indexOf('=');
      if (equals >= 0) {
        String key = trim_copy(line.substring(0, equals));
        String value = trim_copy(line.substring(equals + 1));
        if (key == "catalog_version") (void)parse_u32(value, &meta.catalog_version);
        else if (key == "revision") (void)parse_u64(value, &meta.revision);
        else if (key == "tracks") (void)parse_u32(value, &meta.track_count);
        else if (key == "index_size") (void)parse_u32(value, &meta.index_size);
        else if (key == "index_crc32") (void)parse_u32(value, &meta.index_crc32);
        else if (key == "manifest_size") (void)parse_u32(value, &meta.manifest_size);
        else if (key == "manifest_crc32") (void)parse_u32(value, &meta.manifest_crc32);
        else if (key == "track_alias_version" || key == "track_map_version") {
          (void)parse_u32(value, &meta.track_alias_version);
        }
      }
    }
    if (static_cast<size_t>(end) >= text.length()) break;
    start = static_cast<size_t>(end) + 1U;
  }

  const uint64_t expected_manifest_size =
      sizeof(ManifestFileHeaderV2) +
      static_cast<uint64_t>(meta.track_count) * sizeof(ManifestDiskRowV2);
  return magic_ok &&
         meta.catalog_version == 6U &&
         meta.revision != 0ULL &&
         meta.track_count <= kMaxCatalogTracks &&
         meta.index_size >= sizeof(CatalogFileHeaderV2) + sizeof(CatalogSectionV2) * 7U &&
         meta.index_size <= kMaxCatalogIndexBytes &&
         meta.manifest_size == expected_manifest_size &&
         meta.manifest_size <= sizeof(ManifestFileHeaderV2) +
             static_cast<uint64_t>(kMaxCatalogTracks) * sizeof(ManifestDiskRowV2);
}

static bool download_binary_to_file(const String& url,
                                    const char* destination_path,
                                    uint32_t expected_size) {
  if (!WiFi.isConnected()) {
    s_error = "wifi_disconnected";
    return false;
  }

  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  http.setReuse(false);
  if (!http.begin(url)) {
    s_error = "webdav_http_begin_failed";
    return false;
  }
  apply_webdav_auth(http);
  http.addHeader("Cache-Control", "no-cache");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    s_error = String("webdav_catalog_http_") + String(code);
    http.end();
    return false;
  }
  const int content_size = http.getSize();
  if (content_size > 0 && static_cast<uint32_t>(content_size) != expected_size) {
    s_error = "webdav_catalog_content_length_mismatch";
    http.end();
    return false;
  }

  File32 file;
  {
    StorageSdLockGuard guard(2500);
    if (!guard) {
      s_error = "sd_lock_timeout_open_catalog_tmp";
      http.end();
      return false;
    }
    (void)sd.remove(destination_path);
    if (!file.open(destination_path, O_WRONLY | O_CREAT | O_TRUNC)) {
      s_error = "catalog_tmp_open_failed";
      http.end();
      return false;
    }
  }

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buffer[kHttpChunkBytes];
  uint32_t total = 0;
  uint32_t last_data_ms = millis();
  bool ok = stream != nullptr;
  while (ok && total < expected_size) {
    const int available = stream->available();
    if (available > 0) {
      size_t request = static_cast<size_t>(available);
      if (request > sizeof(buffer)) request = sizeof(buffer);
      if (request > expected_size - total) request = expected_size - total;
      const size_t got = stream->readBytes(buffer, request);
      if (!got) {
        ok = false;
        s_error = "webdav_catalog_stream_read_failed";
        break;
      }
      {
        StorageSdLockGuard guard(2500);
        if (!guard || file.write(buffer, got) != got) {
          ok = false;
          s_error = "catalog_tmp_write_failed";
          break;
        }
      }
      total += static_cast<uint32_t>(got);
      last_data_ms = millis();
    } else {
      if (!http.connected()) {
        ok = false;
        s_error = "webdav_catalog_stream_truncated";
        break;
      }
      if (static_cast<uint32_t>(millis() - last_data_ms) > kHttpIdleTimeoutMs) {
        ok = false;
        s_error = "webdav_catalog_stream_timeout";
        break;
      }
      delay(1);
    }
  }

  {
    StorageSdLockGuard guard(2500);
    if (guard) {
      if (ok && total == expected_size && file.sync()) {
        file.close();
      } else {
        file.close();
        ok = false;
      }
    } else {
      ok = false;
      s_error = "sd_lock_timeout_close_catalog_tmp";
    }
  }
  http.end();

  if (!ok || total != expected_size) {
    StorageSdLockGuard guard(2500);
    if (guard) (void)sd.remove(destination_path);
    if (!s_error.length()) s_error = "webdav_catalog_download_incomplete";
    return false;
  }
  return true;
}

static bool ensure_library_directory() {
  StorageSdLockGuard guard(2500);
  if (!guard) {
    s_error = "sd_lock_timeout_create_library_dir";
    return false;
  }
  if (!sd.exists(SystemPaths::kLibraryDir)) {
    if (!sd.mkdir(SystemPaths::kLibraryDir)) {
      s_error = "library_directory_create_failed";
      return false;
    }
  }
  return true;
}

static bool promote_catalog_pair() {
  const String index_path = SystemPaths::kNasCatalogIndexV2;
  const String manifest_path = SystemPaths::kNasCatalogManifestV2;
  const String index_tmp = index_path + ".tmp";
  const String manifest_tmp = manifest_path + ".tmp";
  const String index_bak = index_path + ".bak";
  const String manifest_bak = manifest_path + ".bak";

  StorageSdLockGuard guard(4000);
  if (!guard) {
    s_error = "sd_lock_timeout_promote_catalog";
    return false;
  }
  (void)sd.remove(index_bak.c_str());
  (void)sd.remove(manifest_bak.c_str());
  const bool had_index = sd.exists(index_path.c_str());
  const bool had_manifest = sd.exists(manifest_path.c_str());

  if (had_index && !sd.rename(index_path.c_str(), index_bak.c_str())) {
    s_error = "catalog_index_backup_failed";
    return false;
  }
  if (had_manifest && !sd.rename(manifest_path.c_str(), manifest_bak.c_str())) {
    if (had_index) (void)sd.rename(index_bak.c_str(), index_path.c_str());
    s_error = "catalog_manifest_backup_failed";
    return false;
  }

  if (!sd.rename(index_tmp.c_str(), index_path.c_str())) {
    if (had_index) (void)sd.rename(index_bak.c_str(), index_path.c_str());
    if (had_manifest) (void)sd.rename(manifest_bak.c_str(), manifest_path.c_str());
    s_error = "catalog_index_promote_failed";
    return false;
  }
  if (!sd.rename(manifest_tmp.c_str(), manifest_path.c_str())) {
    (void)sd.remove(index_path.c_str());
    if (had_index) (void)sd.rename(index_bak.c_str(), index_path.c_str());
    if (had_manifest) (void)sd.rename(manifest_bak.c_str(), manifest_path.c_str());
    s_error = "catalog_manifest_promote_failed";
    return false;
  }

  (void)sd.remove(index_bak.c_str());
  (void)sd.remove(manifest_bak.c_str());
  return true;
}

static void publish_candidate(CatalogCandidate& candidate) {
  clear_loaded_catalog();
  s_pool = candidate.pool;
  s_pool_size = candidate.pool_size;
  s_tracks = candidate.tracks;
  s_track_count = candidate.track_count;
  s_source_track_count = candidate.source_track_count;
  s_index_crc32 = candidate.index_crc32;
  s_manifest_crc32 = candidate.manifest_crc32;
  s_revision = candidate.revision;
  s_loaded = true;
  candidate = CatalogCandidate{};
}

static bool sync_and_load_catalog() {
  ui_update_nas_loading_popup("正在准备 NAS 连接...");
  if (!s_base_loaded && !net_music_catalog_load_base()) return false;

  if (!WiFi.isConnected()) {
    if (s_loaded) return true;
    ui_update_nas_loading_popup("正在读取本地曲库缓存...");
    CatalogCandidate cached;
    if (load_candidate_from_pair(SystemPaths::kNasCatalogIndexV2,
                                 SystemPaths::kNasCatalogManifestV2,
                                 nullptr, cached)) {
      publish_candidate(cached);
      s_error = "wifi_disconnected_using_cached_v2_catalog";
      return true;
    }
    s_error = "wifi_disconnected_and_no_valid_v2_cache";
    return false;
  }

  const String meta_url = build_catalog_file_url(kCatalogMetaName);
  if (!meta_url.length()) {
    if (!s_error.length()) s_error = "webdav_meta_url_build_failed";
    return false;
  }

  String meta_text;
  ui_update_nas_loading_popup("正在连接 NAS，读取曲库版本...");
  if (!http_get_text(meta_url, kMaxCatalogMetaBytes, meta_text)) {
    if (s_loaded) return false;
    ui_update_nas_loading_popup("正在读取本地曲库缓存...");
    CatalogCandidate cached;
    if (load_candidate_from_pair(SystemPaths::kNasCatalogIndexV2,
                                 SystemPaths::kNasCatalogManifestV2,
                                 nullptr, cached)) {
      publish_candidate(cached);
      s_error = "webdav_meta_unavailable_using_cached_v2_catalog";
      return true;
    }
    return false;
  }

  RemoteCatalogMeta meta{};
  if (!parse_remote_meta(meta_text, meta)) {
    s_error = "fakepod_catalog_meta_invalid_or_unsupported_version";
    return false;
  }

  if (s_loaded &&
      s_index_crc32 == meta.index_crc32 &&
      s_manifest_crc32 == meta.manifest_crc32 &&
      s_source_track_count == meta.track_count) {
    s_track_alias_version = meta.track_alias_version;
    s_revision = meta.revision;
    s_error.remove(0);
    return true;
  }

  ui_update_nas_loading_popup("正在检查本地索引缓存...");
  CatalogCandidate candidate;
  if (load_candidate_from_pair(SystemPaths::kNasCatalogIndexV2,
                               SystemPaths::kNasCatalogManifestV2,
                               &meta, candidate)) {
    publish_candidate(candidate);
    s_track_alias_version = meta.track_alias_version;
    s_error.remove(0);
    LOGI("[NAS V2] 使用本地缓存：曲目=%lu 支持=%lu revision=0x%016llX",
         (unsigned long)s_source_track_count,
         (unsigned long)s_track_count,
         static_cast<unsigned long long>(s_revision));
    return true;
  }

  if (!ensure_library_directory()) return false;

  const String index_url = build_catalog_file_url(kCatalogIndexName);
  const String manifest_url = build_catalog_file_url(kCatalogManifestName);
  const String index_tmp = String(SystemPaths::kNasCatalogIndexV2) + ".tmp";
  const String manifest_tmp = String(SystemPaths::kNasCatalogManifestV2) + ".tmp";
  if (!index_url.length() || !manifest_url.length()) {
    s_error = "webdav_catalog_url_build_failed";
    return false;
  }

  ui_update_nas_loading_popup("正在下载歌曲索引...");
  if (!download_binary_to_file(index_url, index_tmp.c_str(), meta.index_size)) {
    StorageSdLockGuard guard(2500);
    if (guard) (void)sd.remove(manifest_tmp.c_str());
    return false;
  }
  ui_update_nas_loading_popup("正在下载索引校验清单...");
  if (!download_binary_to_file(manifest_url, manifest_tmp.c_str(), meta.manifest_size)) {
    StorageSdLockGuard guard(2500);
    if (guard) (void)sd.remove(index_tmp.c_str());
    return false;
  }

  ui_update_nas_loading_popup("正在校验索引与歌曲清单...");
  if (!load_candidate_from_pair(index_tmp.c_str(),
                                manifest_tmp.c_str(),
                                &meta, candidate)) {
    StorageSdLockGuard guard(2500);
    if (guard) {
      (void)sd.remove(index_tmp.c_str());
      (void)sd.remove(manifest_tmp.c_str());
    }
    return false;
  }

  ui_update_nas_loading_popup("正在保存本地曲库缓存...");
  if (!promote_catalog_pair()) {
    release_candidate(candidate);
    StorageSdLockGuard guard(2500);
    if (guard) {
      (void)sd.remove(index_tmp.c_str());
      (void)sd.remove(manifest_tmp.c_str());
    }
    return false;
  }

  publish_candidate(candidate);
  s_track_alias_version = meta.track_alias_version;
  s_error.remove(0);
  LOGI("[NAS V2] 已同步 FakePod 曲库：源曲目=%lu 支持MP3/FLAC=%lu index=%luB manifest=%luB revision=0x%016llX",
       (unsigned long)s_source_track_count,
       (unsigned long)s_track_count,
       (unsigned long)meta.index_size,
       (unsigned long)meta.manifest_size,
       static_cast<unsigned long long>(s_revision));
  return true;
}

static const char* pool_string(uint32_t offset) {
  if (!s_pool || offset == UINT32_MAX || offset >= s_pool_size) return "";
  return s_pool + offset;
}

static uint8_t lower_ascii(uint8_t ch) {
  return ch < 0x80U ? static_cast<uint8_t>(tolower(ch)) : ch;
}

static bool contains_case_insensitive(const char* text, const char* query) {
  if (!text || !query || !query[0]) return false;
  for (const char* start = text; *start; ++start) {
    const char* a = start;
    const char* b = query;
    while (*a && *b &&
           lower_ascii(static_cast<uint8_t>(*a)) ==
           lower_ascii(static_cast<uint8_t>(*b))) {
      ++a;
      ++b;
    }
    if (!*b) return true;
  }
  return false;
}

}  // namespace

bool net_music_catalog_load_base() {
  clear_loaded_catalog();
  s_base_loaded = false;
  s_error.remove(0);
  s_base_url.remove(0);
  s_username.remove(0);
  s_password.remove(0);
  s_source_count = 0;
  s_active_source_idx = 0;

  if (!storage_is_ready()) {
    s_error = "tf_card_not_ready";
    return false;
  }

  String base_text;
  bool base_missing = false;
  if (!read_text_file(SystemPaths::kNetMusicBase, 2048U, base_text, &base_missing)) {
    return false;
  }
  if (base_missing || !parse_base_config(base_text)) {
    if (!s_error.length()) s_error = "nas_base_config_missing";
    return false;
  }

  String sources_text;
  bool sources_missing = false;
  if (!read_text_file(SystemPaths::kNetMusicSources, 12U * 1024U,
                      sources_text, &sources_missing)) {
    return false;
  }
  if (sources_missing) install_default_source();
  else parse_sources_config(sources_text);

  Preferences prefs;
  if (prefs.begin(kNetMusicPrefsNs, true)) {
    const uint8_t saved = prefs.getUChar(kNetMusicSourcePrefKey, 0);
    prefs.end();
    s_active_source_idx = saved < s_source_count ? saved : 0;
  }

  s_base_loaded = true;
  LOGI("[NAS V2] 配置加载完成：根=%s 用户名=%s 曲库源=%u 当前=%u 索引目录=%s",
       s_base_url.c_str(),
       s_username.length() ? "已配置" : "未配置",
       (unsigned)s_source_count,
       (unsigned)s_active_source_idx,
       s_sources[s_active_source_idx].list_name.c_str());
  return true;
}

uint8_t net_music_catalog_source_count() {
  return s_source_count;
}

bool net_music_catalog_source_get(uint8_t idx, NetMusicSourceInfo* out) {
  if (!out || idx >= s_source_count) return false;
  *out = s_sources[idx];
  return true;
}

uint8_t net_music_catalog_active_source_index() {
  return s_active_source_idx;
}

String net_music_catalog_active_source_name() {
  if (s_active_source_idx >= s_source_count) return String();
  return s_sources[s_active_source_idx].name;
}

bool net_music_catalog_select_source(uint8_t idx) {
  if (idx >= s_source_count) return false;
  if (idx == s_active_source_idx) return true;

  clear_loaded_catalog();
  s_active_source_idx = idx;
  Preferences prefs;
  if (prefs.begin(kNetMusicPrefsNs, false)) {
    prefs.putUChar(kNetMusicSourcePrefKey, idx);
    prefs.end();
  }
  s_error.remove(0);
  LOGI("[NAS V2] 已切换曲库源：%u %s 路径=%s 索引目录=%s",
       (unsigned)idx,
       s_sources[idx].name.c_str(),
       s_sources[idx].relative_path.c_str(),
       s_sources[idx].list_name.c_str());
  return true;
}

bool net_music_catalog_load() {
  if (s_loaded) return true;
  s_error.remove(0);
  ui_show_nas_loading_popup("正在连接 NAS...");
  const bool ok = sync_and_load_catalog();
  ui_hide_nas_loading_popup();
  if (!ok) {
    ui_show_notice_popup("NAS 曲库加载失败", "请检查网络、WebDAV 权限及曲库文件");
  }
  return ok;
}

bool net_music_catalog_reload() {
  s_error.remove(0);
  ui_show_nas_loading_popup("正在检查曲库更新...");
  const bool ok = sync_and_load_catalog();
  ui_hide_nas_loading_popup();
  if (!ok) {
    ui_show_notice_popup("NAS 曲库更新失败", "原有曲库保持不变，请检查 NAS 连接");
  }
  return ok;
}

bool net_music_catalog_is_loaded() {
  return s_loaded;
}

uint32_t net_music_catalog_count() {
  return s_track_count;
}

bool net_music_catalog_get(uint32_t idx, NetMusicItem* out) {
  if (!out || !s_loaded || idx >= s_track_count || !s_tracks || !s_pool) return false;
  const NetMusicTrackRow& row = s_tracks[idx];
  out->title = pool_string(row.title_off);
  out->encoded_path = pool_string(row.path_off);
  out->artist = pool_string(row.artist_off);
  out->album = pool_string(row.album_off);
  out->format = row.format == 2U ? "flac" : "mp3";
  out->duration_ms = row.duration_ms;
  out->valid = out->encoded_path.length() > 0 && out->title.length() > 0;
  return out->valid;
}


static uint64_t fakepod_track_short_id(const String& relative_path)
{
  uint64_t value = 0xCBF29CE484222325ULL;
  for (size_t i = 0; i < relative_path.length(); ++i) {
    value ^= static_cast<uint8_t>(relative_path[i]);
    value *= 0x100000001B3ULL;
  }
  return value;
}

static bool append_fakepod_short_id_path(String& url,
                                         const String& relative_path)
{
  const int slash = relative_path.lastIndexOf('/');
  const int dot = relative_path.lastIndexOf('.');
  if (dot <= slash + 1 || dot < 0) return false;

  const String extension = relative_path.substring(static_cast<size_t>(dot));
  if (extension.length() < 2U || extension.length() > 8U) return false;
  for (size_t i = 1U; i < extension.length(); ++i) {
    const uint8_t ch = static_cast<uint8_t>(extension[i]);
    const bool alnum = (ch >= 'A' && ch <= 'Z') ||
                       (ch >= 'a' && ch <= 'z') ||
                       (ch >= '0' && ch <= '9');
    if (!alnum) return false;
  }

  char id[17] = {};
  snprintf(id, sizeof(id), "%016llX",
           static_cast<unsigned long long>(fakepod_track_short_id(relative_path)));
  const String alias_path = String("_FakePod/track/") + id + extension;
  return append_encoded_path(url, alias_path);
}

String net_music_catalog_build_url(const NetMusicItem& item) {
  if (!item.valid || !item.encoded_path.length()) return String();
  String url = build_active_source_root_url();
  if (!url.length()) {
    s_error = "nas_track_url_encode_failed";
    return String();
  }

  // FakePod_Custom V2 的 track_alias_version=1 表示 NAS 已生成
  // _FakePod/track/{FNV1A64}{原扩展名} 静态硬链接；与原始 UTF-8 路径哈希完全一致。
  if (s_track_alias_version >= 1U &&
      (item.format == "mp3" || item.format == "flac")) {
    if (!append_fakepod_short_id_path(url, item.encoded_path)) {
      s_error = "nas_track_short_id_path_invalid";
      return String();
    }
    return url;
  }

  // 未提供短 ID 别名的 V2 曲库，继续按原始相对路径访问。
  if (!append_encoded_path(url, item.encoded_path)) {
    s_error = "nas_track_url_encode_failed";
    return String();
  }
  return url;
}

String net_music_catalog_base_url() {
  return build_active_source_root_url();
}

String net_music_catalog_username() {
  return s_username;
}

String net_music_catalog_password() {
  return s_password;
}

String net_music_catalog_error() {
  return s_error;
}

uint32_t net_music_catalog_search(const String& query,
                                  uint16_t limit,
                                  std::vector<NetMusicSearchHit>* out) {
  if (out) out->clear();
  if (!s_loaded || !s_tracks || !s_pool) return 0;

  String normalized = trim_copy(query);
  if (!normalized.length()) return 0;
  uint32_t total = 0;
  for (uint32_t i = 0; i < s_track_count; ++i) {
    const NetMusicTrackRow& row = s_tracks[i];
    const bool matched =
        contains_case_insensitive(pool_string(row.title_off), normalized.c_str()) ||
        contains_case_insensitive(pool_string(row.artist_off), normalized.c_str()) ||
        contains_case_insensitive(pool_string(row.album_off), normalized.c_str());
    if (!matched) continue;

    if (out && out->size() < limit) {
      NetMusicSearchHit hit;
      hit.idx = i;
      if (net_music_catalog_get(i, &hit.item)) out->push_back(hit);
    }
    ++total;
  }
  return total;
}

const char* net_music_catalog_path() {
  return SystemPaths::kNasCatalogIndexV2;
}

const char* net_music_catalog_base_path() {
  return SystemPaths::kNetMusicBase;
}

const char* net_music_catalog_sources_path() {
  return SystemPaths::kNetMusicSources;
}

void net_music_catalog_clear() {
  clear_loaded_catalog();
}
