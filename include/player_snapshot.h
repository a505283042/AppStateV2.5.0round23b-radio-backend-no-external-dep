#pragma once

#include <Arduino.h>
#include <stdint.h>

struct PlayerPersistSnapshot {
    uint8_t version = 3;
    uint8_t volume = 100;
    uint8_t play_mode = 0;
    int current_group_idx = -1;
    int track_idx = -1;
    String track_path;
    uint8_t ui_view = 1;
    bool user_paused = true;
};

struct PlayerNetPersistSnapshot {
    uint8_t version = 2;
    uint8_t play_mode = 0;
    int track_idx = -1;
    uint32_t total_count = 0;
    uint32_t duration_ms = 0;
    String encoded_path;
    String url;
    String title;
    String artist;
    String album;
    String format;
    bool active = false;
    bool user_paused = true;
};

struct PlayerRadioPersistSnapshot {
    uint8_t version = 1;
    int radio_idx = -1;
    String name;
    String url;
    String format;
    String region;
    String logo;
    bool active = false;
    bool user_paused = true;
};

enum class PlayerSnapshotSource : uint8_t {
    None = 0,
    LocalTrack = 1,
    NetTrack = 2,
    NetRadio = 3,
};

enum PlayerSnapshotRestorePollResult {
    PLAYER_SNAPSHOT_RESTORE_NONE = 0,
    PLAYER_SNAPSHOT_RESTORE_WAITING,
    PLAYER_SNAPSHOT_RESTORE_DONE,
    PLAYER_SNAPSHOT_RESTORE_FAILED,
};

bool player_snapshot_load_pending_from_nvs();
bool player_snapshot_capture_current_source();
bool player_snapshot_save_to_nvs();
bool player_snapshot_reload_net_context_for_active_source();
bool player_snapshot_apply_local_context();
bool player_snapshot_apply_net_context();

int player_snapshot_local_track_index();
int player_snapshot_net_track_index();
int player_snapshot_resolve_net_track_index(int requested_idx);

bool player_snapshot_local_should_resume();
bool player_snapshot_net_should_resume();
bool player_snapshot_get_radio(PlayerRadioPersistSnapshot* out_snapshot);
bool player_snapshot_radio_should_resume();

PlayerSnapshotSource player_snapshot_last_source();
bool player_snapshot_begin_restore_on_player_enter();
PlayerSnapshotRestorePollResult player_snapshot_poll_restore();
