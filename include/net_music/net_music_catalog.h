#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <vector>

/**
 * @brief NAS/HTTP 网络歌曲条目。
 *
 * encoded_path 保存 FakePod V2 索引中的原始 UTF-8 相对路径（不含音乐根 URL）。
 * 曲库声明 track_alias_version>=1 时，播放 URL 使用 FakePod_Custom 的 FNV1A64 短 ID 硬链接；
 * 未声明短 ID 别名时，回退到原始相对路径并进行逐字节百分号编码。
 */
struct NetMusicItem {
  String title;
  String encoded_path;
  String format;
  String artist;
  String album;
  uint32_t duration_ms = 0;
  bool valid = false;
};

struct NetMusicSearchHit {
  uint32_t idx = 0;
  NetMusicItem item;
};

/** NAS 曲库源。list_name 现在表示 FakePod V2 索引目录，默认 _FakePod/music-index。 */
struct NetMusicSourceInfo {
  String name;
  String relative_path;
  String list_name;
  bool valid = false;
};

/**
 * @brief 搜索 NAS 歌曲。
 *
 * 在已验证的 FakePod V2 索引中搜索，query 匹配 title / artist / album。
 *
 * @return 实际匹配总数，不一定等于 out->size()。
 */
uint32_t net_music_catalog_search(const String& query,
                                  uint16_t limit,
                                  std::vector<NetMusicSearchHit>* out);

/**
 * @brief 加载 NAS 根地址和曲库源配置，开机阶段调用。
 *
 * 配置文件：
 * - /System/config/net_music_base.txt
 * - /System/config/net_music_sources.txt
 *
 * 这里只读取 WebDAV 根地址、Basic Auth 凭据和曲库源配置，不联网下载索引。
 */
bool net_music_catalog_load_base();

/** 已配置的 NAS 曲库源数量。配置缺失时自动提供一个兼容旧版的根目录源。 */
uint8_t net_music_catalog_source_count();

/** 读取指定 NAS 曲库源。 */
bool net_music_catalog_source_get(uint8_t idx, NetMusicSourceInfo* out);

/** 当前选中的 NAS 曲库源索引。 */
uint8_t net_music_catalog_active_source_index();

/** 当前选中的 NAS 曲库源名称。 */
String net_music_catalog_active_source_name();

/**
 * @brief 切换 NAS 曲库源。
 *
 * 切换时会立即释放旧 net_music.txt 和偏移表，但不会同时加载其它源。
 */
bool net_music_catalog_select_source(uint8_t idx);

/**
 * @brief 读取 FakePod V2 曲库。
 *
 * 先读取 fakepod_catalog.meta，再按 revision/CRC 判断本地缓存是否可复用；
 * 必要时下载并校验 music_index_v2.bin 与 music_manifest_v2.bin 后原子替换缓存。
 * 运行时仅把曲目需要的字符串池和轻量行索引放入 PSRAM。
 */
bool net_music_catalog_load();

/**
 * @brief 检查当前 WebDAV 曲库的 FakePod V2 revision，并在有更新时同步。
 *
 * 使用事务式替换：新索引和 manifest 完整下载、CRC 校验通过后才替换旧缓存；
 * 失败时保留当前已加载曲库。
 */
bool net_music_catalog_reload();

/** 当前网络歌曲索引是否已加载。 */
bool net_music_catalog_is_loaded();

/** 网络歌曲数量。 */
uint32_t net_music_catalog_count();

/** 按全局 index 读取某一首歌，内部通过 offset seek，不全量加载列表。 */
bool net_music_catalog_get(uint32_t idx, NetMusicItem* out);

/** 构建播放 URL：优先使用 FakePod_Custom V2 短 ID 别名，否则使用原始 UTF-8 相对路径。 */
String net_music_catalog_build_url(const NetMusicItem& item);

/** 当前选中曲库源的 WebDAV 音乐根 URL，末尾始终带 /。 */
String net_music_catalog_base_url();

/** 最近一次错误。 */
String net_music_catalog_error();

/** 当前加载的 FakePod V2 索引缓存路径。 */
const char* net_music_catalog_path();

/** base URL 文件路径。 */
const char* net_music_catalog_base_path();

/** NAS 曲库源配置文件路径。 */
const char* net_music_catalog_sources_path();

/** 读取当前 WebDAV Basic Auth 用户名/密码；调用方只用于 HTTP 请求，不得写入日志。 */
String net_music_catalog_username();
String net_music_catalog_password();

/** 清空运行时曲库索引；保留已加载的根地址和曲库源配置。 */
void net_music_catalog_clear();