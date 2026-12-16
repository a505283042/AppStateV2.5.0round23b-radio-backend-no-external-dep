#include "menu/quick_menu_page_system.h"

#include <Arduino.h>
#include <stdio.h>
#include <esp_heap_caps.h>
#include <esp32-hal-psram.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "audio/audio_service.h"
#include "hal/board_hw_control.h"
#include "hal/bq27441.h"
#include "hal/mcp23017_u3.h"
#include "hal/pcf85063.h"
#include "ui/ui.h"
#include "utils/log.h"

namespace {

#define MENU_COUNT(arr) static_cast<uint8_t>(sizeof(arr) / sizeof((arr)[0]))

const char* value_open()
{
    return "打开";
}

const char* value_placeholder()
{
    return "占位";
}

const char* value_firmware_version()
{
    return "2.5.0";
}

const char* value_mcp23017_status()
{
    return mcp23017_u3_is_ready() ? "OK" : "ERR";
}

const char* value_i2c_status()
{
    return mcp23017_u3_is_ready() ? "OK" : "ERR";
}

const char* value_bq27441_status()
{
    const BatteryUiStatus bat =
        board_hw_get_battery_status_cached();

    if (bat.runtime_estimate_state ==
        BatteryRuntimeEstimateState::BluetoothEstimated) {
        return "TX估算";
    }

    if (bq27441_is_ready()) return "OK";

    // 仍有上一份有效电池缓存时表示通信正在恢复，不把瞬时 NACK 直接显示成硬件 ERR。
    return bat.valid ? "重试" : "ERR";
}

const char* value_pcf85063_status()
{
    return pcf85063_is_ready() ? pcf85063_status_label() : "ERR";
}

static constexpr uint32_t RTC_MENU_CACHE_MS = 1000;
static Pcf85063Status s_rtc_cache{};
static bool s_rtc_cache_ok = false;
static uint32_t s_rtc_cache_ms = 0;

static void update_rtc_menu_cache()
{
    const uint32_t now = millis();
    if (s_rtc_cache_ms != 0 && now - s_rtc_cache_ms < RTC_MENU_CACHE_MS) {
        return;
    }
    s_rtc_cache_ok = pcf85063_read_status(&s_rtc_cache);
    s_rtc_cache_ms = now;
}

static const Pcf85063Status& rtc_menu_status()
{
    update_rtc_menu_cache();
    return s_rtc_cache;
}

const char* value_rtc_time()
{
    const Pcf85063Status& st = rtc_menu_status();
    if (!s_rtc_cache_ok || !st.time_valid) {
        if (st.oscillator_stopped) return "未设置";
        return "未知";
    }
    return pcf85063_datetime_to_text(st.time);
}

const char* value_rtc_alarm()
{
    const Pcf85063Status& st = rtc_menu_status();
    if (!s_rtc_cache_ok) return "未知";
    if (st.alarm_pending) return "已触发";
    if (st.alarm_enabled) return "已启用";
    return "关闭";
}

const char* value_rtc_int_level()
{
    const Pcf85063Status& st = rtc_menu_status();
    if (!s_rtc_cache_ok || !st.rtc_int_level_known) return "未接";
    return st.rtc_int_level ? "高" : "低";
}

const char* value_rtc_boot_alarm()
{
    return pcf85063_boot_alarm_was_pending() ? "是" : "否";
}

const char* value_rtc_control2()
{
    static char buf[16];
    const Pcf85063Status& st = rtc_menu_status();
    if (!s_rtc_cache_ok) return "未知";
    snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(st.control2));
    return buf;
}

const char* value_rtc_flags_text()
{
    const Pcf85063Status& st = rtc_menu_status();
    if (!s_rtc_cache_ok) return "未知";
    if (st.oscillator_stopped) return "晶振停止";
    if (st.alarm_pending) return "闹钟触发";
    if (st.timer_pending) return "定时器触发";
    if (st.time_valid) return "正常";
    return "待校时";
}

const char* value_heap_free()
{
    static char buf[24];
    snprintf(buf, sizeof(buf), "%luK",
             static_cast<unsigned long>(ESP.getFreeHeap() / 1024));
    return buf;
}

const char* value_heap_min()
{
    static char buf[24];
    snprintf(buf, sizeof(buf), "%luK",
             static_cast<unsigned long>(ESP.getMinFreeHeap() / 1024));
    return buf;
}

const char* value_psram_free()
{
    static char buf[24];

    if (!psramFound()) {
        return "无";
    }

    const float mb = static_cast<float>(ESP.getFreePsram()) / 1024.0f / 1024.0f;
    snprintf(buf, sizeof(buf), "%.1fM", mb);
    return buf;
}

const char* value_psram_total()
{
    static char buf[24];

    if (!psramFound()) {
        return "无";
    }

    const float mb = static_cast<float>(ESP.getPsramSize()) / 1024.0f / 1024.0f;
    snprintf(buf, sizeof(buf), "%.1fM", mb);
    return buf;
}

const char* value_internal_free()
{
    static char buf[24];

    const uint32_t free_internal =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    snprintf(buf, sizeof(buf), "%luK",
             static_cast<unsigned long>(free_internal / 1024));

    return buf;
}

const char* value_dma_free()
{
    static char buf[24];

    const uint32_t free_dma =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);

    snprintf(buf, sizeof(buf), "%luK",
             static_cast<unsigned long>(free_dma / 1024));

    return buf;
}

const char* stack_free_label(TaskHandle_t handle)
{
    static char buf[24];

    if (!handle) {
        return "无";
    }

    const uint32_t free_bytes = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(handle));

    snprintf(buf, sizeof(buf), "%luB",
             static_cast<unsigned long>(free_bytes));

    return buf;
}

const char* value_stack_audio()
{
    return stack_free_label(audio_service_get_task_handle());
}

const char* value_stack_ui()
{
    return stack_free_label(ui_get_task_handle());
}

const char* value_stack_loop()
{
    return stack_free_label(xTaskGetHandle("loopTask"));
}

const char* value_stack_net_cover()
{
    return stack_free_label(xTaskGetHandle("NetCoverTask"));
}

const char* value_stack_flac_prefetch()
{
    return stack_free_label(xTaskGetHandle("FlacNetTask"));
}

const char* value_stack_asset()
{
    return stack_free_label(xTaskGetHandle("PlayerAssetTask"));
}

const char* value_stack_rescan()
{
    return stack_free_label(xTaskGetHandle("rescan_v3"));
}

static constexpr uint32_t BATTERY_MENU_CACHE_MS = 800;

static BatteryUiStatus s_battery_cache{};
static ChargerStatus s_charger_cache{};
static uint32_t s_battery_cache_ms = 0;
static Bq27441Diagnostics s_bq_diag_cache{};
static bool s_bq_diag_cache_ok = false;
static uint32_t s_bq_diag_cache_ms = 0;
static uint32_t s_battery_diag_log_ms = 0;

static void update_battery_menu_cache()
{
    const uint32_t now = millis();

    if (s_battery_cache_ms != 0 &&
        now - s_battery_cache_ms < BATTERY_MENU_CACHE_MS) {
        return;
    }

    board_hw_battery_status_tick();
    s_battery_cache = board_hw_get_battery_status_cached();
    s_charger_cache = board_hw_get_charger_status_cached();

    // Data Memory 参数低频只读；不进入CFGUPDATE、不修改充电或电量计配置。
    if (s_bq_diag_cache_ms == 0 ||
        now - s_bq_diag_cache_ms >= 5000UL) {
        s_bq_diag_cache_ok = bq27441_read_diagnostics(&s_bq_diag_cache);
        s_bq_diag_cache_ms = now;
    }

    // 仅在电池信息页被访问时输出诊断日志，避免后台持续刷屏。
    if (s_battery_diag_log_ms == 0 ||
        now - s_battery_diag_log_ms >= 5000UL) {
        s_battery_diag_log_ms = now;
        const char* charger_state =
            !s_charger_cache.valid ? "invalid" :
            !s_charger_cache.external_power_good ? "no-input" :
            s_charger_cache.stat_blinking ? "stat-blink" :
            s_charger_cache.charging ? "charging" : "stat-high";
        LOGI("[BAT_DIAG] BQ25606 pins PGn=%u CHG_STAT_MCP=%u STAT_pin=%u power_good=%d state=%s blink=%d edges=%u; BQ27441 valid=%d V=%s%umV SOC=%s%u Flags=%s0x%04X FC=%d CHG_allowed=%d Iavg=%s%d RM=%s%u FCC=%s%u CTRL=%s0x%04X OP=%s0x%04X TermV=%s%umV TaperRate=%s%u TaperV=%s%umV",
             s_charger_cache.pg_level ? 1u : 0u,
             s_charger_cache.chg_level ? 1u : 0u,
             s_charger_cache.stat_raw_high ? 1u : 0u,
             s_charger_cache.external_power_good ? 1 : 0,
             charger_state,
             s_charger_cache.stat_blinking ? 1 : 0,
             static_cast<unsigned>(s_charger_cache.stat_edge_count),
             s_bq_diag_cache_ok ? 1 : 0,
             s_bq_diag_cache.voltage_valid ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.voltage_mv),
             s_bq_diag_cache.soc_valid ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.soc_percent),
             s_bq_diag_cache.flags_valid ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.flags),
             (s_bq_diag_cache.flags & BQ27441_FLAG_FC) ? 1 : 0,
             (s_bq_diag_cache.flags & BQ27441_FLAG_CHG) ? 1 : 0,
             s_bq_diag_cache.average_current_valid ? "valid:" : "invalid:",
             static_cast<int>(s_bq_diag_cache.average_current_ma),
             s_bq_diag_cache.remaining_capacity_valid ? "valid:" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.remaining_capacity_mah),
             s_bq_diag_cache.full_charge_capacity_valid ? "valid:" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.full_charge_capacity_mah),
             (s_bq_diag_cache_ok && s_bq_diag_cache.control_status_valid) ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.control_status),
             (s_bq_diag_cache_ok && s_bq_diag_cache.op_config_valid) ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.op_config),
             (s_bq_diag_cache_ok && s_bq_diag_cache.state_data_valid) ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.terminate_voltage_mv),
             (s_bq_diag_cache_ok && s_bq_diag_cache.state_data_valid) ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.taper_rate),
             (s_bq_diag_cache_ok && s_bq_diag_cache.state_data_valid) ? "" : "invalid:",
             static_cast<unsigned>(s_bq_diag_cache.taper_voltage_mv));
    }

    s_battery_cache_ms = now;
}

static const BatteryUiStatus& battery_menu_sample()
{
    update_battery_menu_cache();
    return s_battery_cache;
}

static const ChargerStatus& charger_menu_status()
{
    update_battery_menu_cache();
    return s_charger_cache;
}

const char* value_battery_voltage()
{
    static char buf[24];

    const BatteryUiStatus& bat = battery_menu_sample();
    const uint32_t voltage_mv =
        s_bq_diag_cache_ok && s_bq_diag_cache.voltage_valid
            ? s_bq_diag_cache.voltage_mv
            : bat.mv_battery;
    if ((!bat.valid && !(s_bq_diag_cache_ok && s_bq_diag_cache.voltage_valid)) ||
        voltage_mv == 0) {
        return "未知";
    }

    snprintf(buf, sizeof(buf), "%lu.%02luV",
             static_cast<unsigned long>(voltage_mv / 1000),
             static_cast<unsigned long>((voltage_mv % 1000) / 10));

    return buf;
}

const char* value_battery_percent()
{
    static char buf[16];

    const BatteryUiStatus& bat = battery_menu_sample();
    const uint16_t soc =
        s_bq_diag_cache_ok && s_bq_diag_cache.soc_valid
            ? s_bq_diag_cache.soc_percent
            : bat.percent;
    if (!bat.valid && !(s_bq_diag_cache_ok && s_bq_diag_cache.soc_valid)) {
        return "未知";
    }

    snprintf(buf, sizeof(buf), "%u%%", static_cast<unsigned>(soc));
    return buf;
}

const char* value_battery_current()
{
    static char buf[20];

    const BatteryUiStatus& bat = battery_menu_sample();
    if (!bat.valid &&
        !(s_bq_diag_cache_ok && s_bq_diag_cache.average_current_valid)) {
        return "未知";
    }

    if (bat.runtime_estimate_state ==
        BatteryRuntimeEstimateState::BluetoothEstimated &&
        !(s_bq_diag_cache_ok && s_bq_diag_cache.average_current_valid)) {
        snprintf(buf,
                 sizeof(buf),
                 "约%dmA",
                 static_cast<int>(bat.average_current_ma));
    } else {
        if (!s_bq_diag_cache_ok || !s_bq_diag_cache.average_current_valid) return "--";
        snprintf(buf, sizeof(buf), "%dmA",
                 static_cast<int>(s_bq_diag_cache.average_current_ma));
    }
    return buf;
}

const char* value_battery_runtime()
{
    static char buf[24];
    const BatteryUiStatus& bat = battery_menu_sample();

    if (bat.runtime_estimate_state != BatteryRuntimeEstimateState::Ready &&
        bat.runtime_estimate_state !=
            BatteryRuntimeEstimateState::BluetoothEstimated) {
        return board_hw_battery_runtime_state_label(bat.runtime_estimate_state);
    }

    const uint32_t minutes = bat.estimated_runtime_minutes;
    if (minutes == 0) return "不可用";
    if (minutes >= 24UL * 60UL) return "超过24小时";
    if (minutes < 60) {
        snprintf(buf, sizeof(buf), "约%lu分钟", (unsigned long)minutes);
        return buf;
    }

    const uint32_t hours = minutes / 60UL;
    const uint32_t remain_minutes = minutes % 60UL;
    snprintf(buf,
             sizeof(buf),
             "约%lu时%lu分",
             (unsigned long)hours,
             (unsigned long)remain_minutes);
    return buf;
}

const char* value_battery_estimate_current()
{
    static char buf[20];
    const BatteryUiStatus& bat = battery_menu_sample();

    if ((bat.runtime_estimate_state != BatteryRuntimeEstimateState::Ready &&
         bat.runtime_estimate_state != BatteryRuntimeEstimateState::Stabilizing &&
         bat.runtime_estimate_state !=
             BatteryRuntimeEstimateState::BluetoothEstimated) ||
        bat.estimated_discharge_current_ma == 0) {
        return "--";
    }

    snprintf(buf,
             sizeof(buf),
             bat.runtime_estimate_state ==
                     BatteryRuntimeEstimateState::BluetoothEstimated
                 ? "约-%umA"
                 : "-%umA",
             static_cast<unsigned>(bat.estimated_discharge_current_ma));
    return buf;
}

const char* value_battery_estimate_state()
{
    const BatteryUiStatus& bat = battery_menu_sample();
    return board_hw_battery_runtime_state_label(bat.runtime_estimate_state);
}

const char* value_battery_capacity()
{
    static char buf[24];

    const BatteryUiStatus& bat = battery_menu_sample();
    if (!bat.valid && !s_bq_diag_cache_ok) return "未知";

    const bool rm_valid = s_bq_diag_cache_ok
        ? s_bq_diag_cache.remaining_capacity_valid
        : bat.remaining_capacity_valid;
    const uint16_t rm = s_bq_diag_cache_ok
        ? s_bq_diag_cache.remaining_capacity_mah
        : bat.remaining_capacity_mah;
    const bool fcc_valid = s_bq_diag_cache_ok
        ? s_bq_diag_cache.full_charge_capacity_valid
        : bat.full_charge_capacity_valid;
    const uint16_t fcc = s_bq_diag_cache_ok
        ? s_bq_diag_cache.full_charge_capacity_mah
        : bat.full_charge_capacity_mah;
    const bool design_valid = s_bq_diag_cache_ok
        ? s_bq_diag_cache.design_capacity_valid
        : bat.design_capacity_valid;
    const uint16_t design = s_bq_diag_cache_ok
        ? s_bq_diag_cache.design_capacity_mah
        : bat.design_capacity_mah;

    if (!rm_valid) return "--";
    if (fcc_valid && fcc > 0) {
        snprintf(buf, sizeof(buf), "%u/%umAh",
                 static_cast<unsigned>(rm), static_cast<unsigned>(fcc));
    } else if (design_valid && design > 0) {
        snprintf(buf, sizeof(buf), "%u/%umAh",
                 static_cast<unsigned>(rm), static_cast<unsigned>(design));
    } else {
        snprintf(buf, sizeof(buf), "%umAh", static_cast<unsigned>(rm));
    }
    return buf;
}

const char* value_bq_flags_text()
{
    const BatteryUiStatus& bat = battery_menu_sample();
    const bool flags_valid = s_bq_diag_cache_ok
        ? s_bq_diag_cache.flags_valid
        : bat.valid;
    const uint16_t flags = s_bq_diag_cache_ok
        ? s_bq_diag_cache.flags
        : bat.flags;
    if (!flags_valid) return "未知";
    return bq27441_flags_to_text(flags);
}

const char* value_bq_design_capacity()
{
    static char buf[16];
    const BatteryUiStatus& bat = battery_menu_sample();
    const uint16_t driver_capacity =
        s_bq_diag_cache_ok && s_bq_diag_cache.design_capacity_valid
            ? s_bq_diag_cache.design_capacity_mah
            : bq27441_design_capacity_mah();
    const uint16_t cap = driver_capacity ? driver_capacity : bat.design_capacity_mah;
    if (cap == 0) return "未知";
    snprintf(buf, sizeof(buf), "%umAh", static_cast<unsigned>(cap));
    return buf;
}


static constexpr uint16_t BATTERY_CAPACITY_MIN_MAH = 100;
static constexpr uint16_t BATTERY_CAPACITY_MAX_MAH = 5000;
static constexpr uint16_t BATTERY_CAPACITY_STEP_MAH = 100;

static uint16_t s_battery_capacity_draft_mah = 500;
static bool s_battery_capacity_draft_loaded = false;
static bool s_battery_capacity_draft_dirty = false;

static void load_battery_capacity_draft_if_needed()
{
    if (s_battery_capacity_draft_loaded) return;
    s_battery_capacity_draft_mah = bq27441_target_design_capacity_mah();
    s_battery_capacity_draft_loaded = true;
    s_battery_capacity_draft_dirty = false;
}

const char* value_battery_target_capacity()
{
    static char buf[16];
    snprintf(buf,
             sizeof(buf),
             "%umAh%s",
             (unsigned)bq27441_target_design_capacity_mah(),
             s_battery_capacity_draft_dirty ? "*" : "");
    return buf;
}

const char* value_battery_capacity_draft()
{
    static char buf[16];
    load_battery_capacity_draft_if_needed();
    snprintf(buf,
             sizeof(buf),
             "%umAh%s",
             (unsigned)s_battery_capacity_draft_mah,
             s_battery_capacity_draft_dirty ? "*" : "");
    return buf;
}

const char* value_battery_capacity_edit_state()
{
    load_battery_capacity_draft_if_needed();
    return s_battery_capacity_draft_dirty ? "未保存" : "已保存";
}

bool action_battery_capacity_increase()
{
    load_battery_capacity_draft_if_needed();
    if (s_battery_capacity_draft_mah >= BATTERY_CAPACITY_MAX_MAH) return false;
    s_battery_capacity_draft_mah = static_cast<uint16_t>(
        s_battery_capacity_draft_mah + BATTERY_CAPACITY_STEP_MAH);
    s_battery_capacity_draft_dirty = true;
    return true;
}

bool action_battery_capacity_decrease()
{
    load_battery_capacity_draft_if_needed();
    if (s_battery_capacity_draft_mah <= BATTERY_CAPACITY_MIN_MAH) return false;
    s_battery_capacity_draft_mah = static_cast<uint16_t>(
        s_battery_capacity_draft_mah - BATTERY_CAPACITY_STEP_MAH);
    s_battery_capacity_draft_dirty = true;
    return true;
}

bool action_battery_capacity_default()
{
    load_battery_capacity_draft_if_needed();
    s_battery_capacity_draft_mah = 500;
    s_battery_capacity_draft_dirty =
        s_battery_capacity_draft_mah != bq27441_target_design_capacity_mah();
    return true;
}

bool action_battery_capacity_save()
{
    load_battery_capacity_draft_if_needed();
    const bool ok = bq27441_set_design_capacity_mah(s_battery_capacity_draft_mah);
    if (ok) {
        s_battery_capacity_draft_dirty = false;
        s_battery_cache_ms = 0;
    }
    return ok;
}

const char* value_battery_soh()
{
    static char buf[16];

    const BatteryUiStatus& bat = battery_menu_sample();
    if (!bat.valid || bat.state_of_health_percent == 0) {
        return "未知";
    }

    snprintf(buf, sizeof(buf), "%u%%", static_cast<unsigned>(bat.state_of_health_percent));
    return buf;
}

const char* value_bq_gpout_level()
{
    const BatteryUiStatus& bat = battery_menu_sample();
    return bat.gpout_level ? "高" : "低";
}

const char* value_bq_flags()
{
    static char buf[16];

    const BatteryUiStatus& bat = battery_menu_sample();
    const bool flags_valid = s_bq_diag_cache_ok
        ? s_bq_diag_cache.flags_valid
        : bat.valid;
    const uint16_t flags = s_bq_diag_cache_ok
        ? s_bq_diag_cache.flags
        : bat.flags;
    if (!flags_valid) return "未知";

    snprintf(buf, sizeof(buf), "0x%04X", static_cast<unsigned>(flags));
    return buf;
}

const char* value_battery_state()
{
    const BatteryUiStatus& bat = battery_menu_sample();
    if (!bat.valid && !(s_bq_diag_cache_ok && s_bq_diag_cache.soc_valid)) {
        return "未知";
    }

    if (board_hw_battery_power_state(bat) == BatteryPowerState::Charged) {
        return "满电";
    }

    const uint16_t percent =
        s_bq_diag_cache_ok && s_bq_diag_cache.soc_valid
            ? s_bq_diag_cache.soc_percent
            : bat.percent;
    if (percent >= 95) return "满电";
    if (percent >= 40) return "正常";
    if (percent >= 20) return "偏低";
    if (percent >= 10) return "低电量";
    return "过低";
}

const char* value_external_power()
{
    const ChargerStatus& chg = charger_menu_status();

    if (!chg.valid) {
        return "未知";
    }

    return chg.external_power_good ? "有" : "无";
}

const char* value_charge_state()
{
    const ChargerStatus& chg = charger_menu_status();

    if (!chg.valid) {
        return "未知";
    }

    if (chg.updated_ms == 0 || millis() - chg.updated_ms > 1200UL) {
        return "状态超时";
    }
    if (!chg.external_power_good) {
        return "未接电";
    }
    if (chg.stat_blinking) {
        return "暂停/故障闪烁";
    }
    if (chg.charging) {
        return "充电中";
    }

    // STAT 稳定高时，若 SOC 接近满则按充电芯片已判满显示；否则保留模糊状态。
    const BatteryUiStatus& bat = battery_menu_sample();
    if (chg.stat_raw_high &&
        board_hw_battery_power_state(bat) == BatteryPowerState::Charged) {
        return "已充满";
    }
    return "完成/禁用/休眠";
}

const char* value_pg_level()
{
    const ChargerStatus& chg = charger_menu_status();

    if (!chg.valid) {
        return "未知";
    }

    return chg.pg_level ? "高" : "低";
}

const char* value_chg_level()
{
    const ChargerStatus& chg = charger_menu_status();

    if (!chg.valid) {
        return "未知";
    }

    return chg.chg_level ? "高" : "低";
}

const char* value_bq_stat_raw_level()
{
    const ChargerStatus& chg = charger_menu_status();
    if (!chg.valid) return "未知";
    return chg.stat_raw_high ? "高" : "低";
}

const char* value_charger_stat_diagnostic()
{
    const ChargerStatus& chg = charger_menu_status();
    if (!chg.valid) return "读取失败";
    if (chg.updated_ms == 0 || millis() - chg.updated_ms > 1200UL) return "状态超时";
    if (!chg.external_power_good) return "无有效输入";
    if (chg.stat_blinking) return "1Hz闪烁：暂停/故障";
    return chg.stat_raw_high ? "稳定高：完成/禁用/休眠" : "稳定低：充电中";
}

const char* value_charger_stat_edges()
{
    const ChargerStatus& chg = charger_menu_status();
    if (!chg.valid) return "未知";
    static char buf[20];
    snprintf(buf, sizeof(buf), "%u次",
             static_cast<unsigned>(chg.stat_edge_count));
    return buf;
}

const char* value_bq_current_read_status()
{
    (void)battery_menu_sample();
    if (!s_bq_diag_cache_ok) return "诊断读取失败";
    return s_bq_diag_cache.average_current_valid ? "有效" : "读取失败";
}

const char* value_bq_control_status()
{
    (void)battery_menu_sample();
    static char buf[20];
    if (!s_bq_diag_cache_ok || !s_bq_diag_cache.control_status_valid) return "读取失败";
    snprintf(buf, sizeof(buf), "0x%04X",
             static_cast<unsigned>(s_bq_diag_cache.control_status));
    return buf;
}

const char* value_bq_op_config()
{
    (void)battery_menu_sample();
    static char buf[20];
    if (!s_bq_diag_cache_ok || !s_bq_diag_cache.op_config_valid) return "读取失败";
    snprintf(buf, sizeof(buf), "0x%04X",
             static_cast<unsigned>(s_bq_diag_cache.op_config));
    return buf;
}

const char* value_bq_terminate_voltage()
{
    (void)battery_menu_sample();
    static char buf[28];
    if (!s_bq_diag_cache_ok || !s_bq_diag_cache.state_data_valid) return "读取失败";
    snprintf(buf, sizeof(buf), "%u/%umV",
             static_cast<unsigned>(s_bq_diag_cache.terminate_voltage_mv),
             static_cast<unsigned>(s_bq_diag_cache.target_terminate_voltage_mv));
    return buf;
}

const char* value_bq_taper_rate()
{
    static char buf[32];
    (void)battery_menu_sample();
    if (!s_bq_diag_cache_ok || !s_bq_diag_cache.state_data_valid ||
        s_bq_diag_cache.taper_rate == 0) return "读取失败";

    const uint16_t design_capacity =
        s_bq_diag_cache.design_capacity_valid && s_bq_diag_cache.design_capacity_mah > 0
            ? s_bq_diag_cache.design_capacity_mah
            : s_bq_diag_cache.target_design_capacity_mah;
    const uint32_t taper_current_ma =
        (static_cast<uint32_t>(design_capacity) * 10UL +
         s_bq_diag_cache.taper_rate / 2UL) /
        s_bq_diag_cache.taper_rate;
    snprintf(buf, sizeof(buf), "%u/%u≈%lumA",
             static_cast<unsigned>(s_bq_diag_cache.taper_rate),
             static_cast<unsigned>(s_bq_diag_cache.target_taper_rate),
             static_cast<unsigned long>(taper_current_ma));
    return buf;
}

const char* value_bq_taper_voltage()
{
    (void)battery_menu_sample();
    static char buf[20];
    if (!s_bq_diag_cache_ok || !s_bq_diag_cache.state_data_valid) return "读取失败";
    snprintf(buf, sizeof(buf), "%umV",
             static_cast<unsigned>(s_bq_diag_cache.taper_voltage_mv));
    return buf;
}

const char* value_bq_config_match()
{
    (void)battery_menu_sample();
    if (!s_bq_diag_cache_ok || !s_bq_diag_cache.state_data_valid ||
        !s_bq_diag_cache.design_capacity_valid) return "读取不完整";

    const bool match =
        s_bq_diag_cache.design_capacity_mah == s_bq_diag_cache.target_design_capacity_mah &&
        s_bq_diag_cache.terminate_voltage_mv == s_bq_diag_cache.target_terminate_voltage_mv &&
        s_bq_diag_cache.taper_rate == s_bq_diag_cache.target_taper_rate;
    return match ? "目标参数一致" : "与固件目标不一致";
}

const char* value_bq_config_attempt_state()
{
    (void)battery_menu_sample();
    if (!s_bq_diag_cache_ok) return "诊断读取失败";
    if (s_bq_diag_cache.config_ok_this_boot) return "本次开机已确认";
    if (s_bq_diag_cache.config_attempted_this_boot) return "配置尝试未成功";
    return "本次开机未执行";
}

const QuickMenuItem SYSTEM_ITEMS[] = {
    {"固件版本", QuickMenuItemType::Status, QuickMenuPage::SystemInfo, "", value_firmware_version, nullptr, true, false},
    {"电池信息", QuickMenuItemType::SubPage, QuickMenuPage::BatteryInfo, "", value_battery_percent, nullptr, true, false},
    {"运行内存", QuickMenuItemType::SubPage, QuickMenuPage::MemoryInfo, "", value_open, nullptr, true, false},
    {"任务余量", QuickMenuItemType::SubPage, QuickMenuPage::StackInfo, "", value_open, nullptr, true, false},
    {"扩展芯片", QuickMenuItemType::Status, QuickMenuPage::SystemInfo, "", value_mcp23017_status, nullptr, true, false},
    {"电量计", QuickMenuItemType::Status, QuickMenuPage::SystemInfo, "", value_bq27441_status, nullptr, true, false},
    {"RTC时钟", QuickMenuItemType::SubPage, QuickMenuPage::RtcInfo, "", value_pcf85063_status, nullptr, true, false},
    {"I2C通信", QuickMenuItemType::Status, QuickMenuPage::SystemInfo, "", value_i2c_status, nullptr, true, false},
    {"恢复出厂", QuickMenuItemType::SubPage, QuickMenuPage::FactoryResetConfirm, "确认", nullptr, nullptr, true, false},
    {"返回", QuickMenuItemType::Back, QuickMenuPage::Root, "", nullptr, nullptr, true, false},
};

const QuickMenuItem MEMORY_ITEMS[] = {
    {"当前内存", QuickMenuItemType::Status, QuickMenuPage::MemoryInfo, "", value_heap_free, nullptr, true, false},
    {"最低内存", QuickMenuItemType::Status, QuickMenuPage::MemoryInfo, "", value_heap_min, nullptr, true, false},
    {"内部内存", QuickMenuItemType::Status, QuickMenuPage::MemoryInfo, "", value_internal_free, nullptr, true, false},
    {"音频内存", QuickMenuItemType::Status, QuickMenuPage::MemoryInfo, "", value_dma_free, nullptr, true, false},
    {"外部内存", QuickMenuItemType::Status, QuickMenuPage::MemoryInfo, "", value_psram_free, nullptr, true, false},
    {"外部总量", QuickMenuItemType::Status, QuickMenuPage::MemoryInfo, "", value_psram_total, nullptr, true, false},
    {"返回", QuickMenuItemType::Back, QuickMenuPage::SystemInfo, "", nullptr, nullptr, true, false},
};

const QuickMenuItem STACK_ITEMS[] = {
    {"音频任务", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_audio, nullptr, true, false},
    {"屏幕任务", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_ui, nullptr, true, false},
    {"主循环/监控", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_loop, nullptr, true, false},
    {"资源任务", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_asset, nullptr, true, false},
    {"网络封面", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_net_cover, nullptr, true, false},
    {"FLAC预取", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_flac_prefetch, nullptr, true, false},
    {"扫描任务", QuickMenuItemType::Status, QuickMenuPage::StackInfo, "", value_stack_rescan, nullptr, true, false},
    {"返回", QuickMenuItemType::Back, QuickMenuPage::SystemInfo, "", nullptr, nullptr, true, false},
};

const QuickMenuItem BATTERY_ITEMS[] = {
    {"容量设置", QuickMenuItemType::SubPage, QuickMenuPage::BatteryCapacity, "", value_battery_target_capacity, nullptr, true, false},
    {"电池电压", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_voltage, nullptr, true, false},
    {"剩余电量", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_percent, nullptr, true, false},
    {"电池状态", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_state, nullptr, true, false},
    {"平均电流", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_current, nullptr, true, false},
    {"预计续航", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_runtime, nullptr, true, false},
    {"估算电流", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_estimate_current, nullptr, true, false},
    {"估算状态", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_estimate_state, nullptr, true, false},
    {"剩余容量", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_capacity, nullptr, true, false},
    {"芯片容量", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_design_capacity, nullptr, true, false},
    {"健康度", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_battery_soh, nullptr, true, false},
    {"输入电源", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_external_power, nullptr, true, false},
    {"充电状态", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_charge_state, nullptr, true, false},
    {"PGn电平", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_pg_level, nullptr, true, false},
    {"CHG_STAT(MCP)", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_chg_level, nullptr, true, false},
    {"BQ25606 STAT电平", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_stat_raw_level, nullptr, true, false},
    {"STAT波形诊断", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_charger_stat_diagnostic, nullptr, true, false},
    {"STAT边沿计数", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_charger_stat_edges, nullptr, true, false},
    {"GPOUT电平", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_gpout_level, nullptr, true, false},
    {"BQ标志", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_flags, nullptr, true, false},
    {"标志说明", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_flags_text, nullptr, true, false},
    {"电流读取状态", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_current_read_status, nullptr, true, false},
    {"BQ控制状态", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_control_status, nullptr, true, false},
    {"BQ OpConfig", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_op_config, nullptr, true, false},
    {"终止电压实际/目标", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_terminate_voltage, nullptr, true, false},
    {"TaperRate实际/目标", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_taper_rate, nullptr, true, false},
    {"TaperVoltage", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_taper_voltage, nullptr, true, false},
    {"参数一致性", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_config_match, nullptr, true, false},
    {"配置执行状态", QuickMenuItemType::Status, QuickMenuPage::BatteryInfo, "", value_bq_config_attempt_state, nullptr, true, false},
    {"返回", QuickMenuItemType::Back, QuickMenuPage::SystemInfo, "", nullptr, nullptr, true, false},
};

const QuickMenuItem BATTERY_CAPACITY_ITEMS[] = {
    {"目标容量", QuickMenuItemType::Status, QuickMenuPage::BatteryCapacity, "", value_battery_capacity_draft, nullptr, true, false},
    {"增加100mAh", QuickMenuItemType::Action, QuickMenuPage::BatteryCapacity, "", nullptr, action_battery_capacity_increase, true, false},
    {"减少100mAh", QuickMenuItemType::Action, QuickMenuPage::BatteryCapacity, "", nullptr, action_battery_capacity_decrease, true, false},
    {"设为500mAh", QuickMenuItemType::Action, QuickMenuPage::BatteryCapacity, "", nullptr, action_battery_capacity_default, true, false},
    {"保存并应用", QuickMenuItemType::Action, QuickMenuPage::BatteryCapacity, "", nullptr, action_battery_capacity_save, true, false},
    {"修改状态", QuickMenuItemType::Status, QuickMenuPage::BatteryCapacity, "", value_battery_capacity_edit_state, nullptr, true, false},
    {"返回", QuickMenuItemType::Back, QuickMenuPage::BatteryInfo, "", nullptr, nullptr, true, false},
};

const QuickMenuItem RTC_ITEMS[] = {
    {"RTC时间", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_rtc_time, nullptr, true, false},
    {"RTC状态", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_pcf85063_status, nullptr, true, false},
    {"闹钟状态", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_rtc_alarm, nullptr, true, false},
    {"开机闹钟", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_rtc_boot_alarm, nullptr, true, false},
    {"RTC_INT", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_rtc_int_level, nullptr, true, false},
    {"控制寄存器", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_rtc_control2, nullptr, true, false},
    {"状态说明", QuickMenuItemType::Status, QuickMenuPage::RtcInfo, "", value_rtc_flags_text, nullptr, true, false},
    {"返回", QuickMenuItemType::Back, QuickMenuPage::SystemInfo, "", nullptr, nullptr, true, false},
};

const QuickMenuItem FACTORY_RESET_CONFIRM_ITEMS[] = {
    {"确认清除", QuickMenuItemType::Placeholder, QuickMenuPage::FactoryResetConfirm, "待接入", nullptr, nullptr, false, true},
    {"取消返回", QuickMenuItemType::Back, QuickMenuPage::SystemInfo, "", nullptr, nullptr, true, false},
};

} // namespace

void quick_menu_reset_battery_capacity_draft()
{
    s_battery_capacity_draft_mah = bq27441_target_design_capacity_mah();
    s_battery_capacity_draft_loaded = false;
    s_battery_capacity_draft_dirty = false;
}

const QuickMenuPageDef& quick_menu_get_system_page()
{
    static const QuickMenuPageDef page = {
        "系统信息",
        QuickMenuPage::SystemInfo,
        QuickMenuPage::Root,
        SYSTEM_ITEMS,
        MENU_COUNT(SYSTEM_ITEMS),
    };

    return page;
}

const QuickMenuPageDef& quick_menu_get_memory_page()
{
    static const QuickMenuPageDef page = {
        "运行内存",
        QuickMenuPage::MemoryInfo,
        QuickMenuPage::SystemInfo,
        MEMORY_ITEMS,
        MENU_COUNT(MEMORY_ITEMS),
    };

    return page;
}

const QuickMenuPageDef& quick_menu_get_stack_page()
{
    static const QuickMenuPageDef page = {
        "任务余量",
        QuickMenuPage::StackInfo,
        QuickMenuPage::SystemInfo,
        STACK_ITEMS,
        MENU_COUNT(STACK_ITEMS),
    };

    return page;
}

const QuickMenuPageDef& quick_menu_get_battery_page()
{
    static const QuickMenuPageDef page = {
        "电池详细信息",
        QuickMenuPage::BatteryInfo,
        QuickMenuPage::SystemInfo,
        BATTERY_ITEMS,
        MENU_COUNT(BATTERY_ITEMS),
    };

    return page;
}

const QuickMenuPageDef& quick_menu_get_battery_capacity_page()
{
    static const QuickMenuPageDef page = {
        "电池容量设置",
        QuickMenuPage::BatteryCapacity,
        QuickMenuPage::BatteryInfo,
        BATTERY_CAPACITY_ITEMS,
        MENU_COUNT(BATTERY_CAPACITY_ITEMS),
    };

    return page;
}

const QuickMenuPageDef& quick_menu_get_rtc_page()
{
    static const QuickMenuPageDef page = {
        "RTC时钟",
        QuickMenuPage::RtcInfo,
        QuickMenuPage::SystemInfo,
        RTC_ITEMS,
        MENU_COUNT(RTC_ITEMS),
    };

    return page;
}

const QuickMenuPageDef& quick_menu_get_factory_reset_confirm_page()
{
    static const QuickMenuPageDef page = {
        "恢复出厂",
        QuickMenuPage::FactoryResetConfirm,
        QuickMenuPage::SystemInfo,
        FACTORY_RESET_CONFIRM_ITEMS,
        MENU_COUNT(FACTORY_RESET_CONFIRM_ITEMS),
    };

    return page;
}