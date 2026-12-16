#pragma once

#include <Arduino.h>
#include <stdint.h>

/**
 * @brief PCB1 板载硬件控制验证层。
 *
 * 这一层只负责最基础的硬件读写：
 * - BQ27441 电池电量计读取
 * - BT_PWR_EN 蓝牙电源控制
 * - BT_MODE_CTRL 蓝牙发射/接收模式控制
 * - BT_LINK 蓝牙连接状态读取
 * - MUTE_EN 功放静音控制
 * - SHDN_EN 功放关断控制
 *
 * 注意：
 * 1. 第一版不保存 NVS。
 * 2. MUTE_EN / SHDN_EN / BT_PWR_EN 的有效电平先按"高=使能"做验证。
 * 3. 如果实测逻辑相反，只改这里，不改菜单层。
 */

struct BatterySample {
    bool valid = false;

    uint16_t raw = 0;
    uint32_t mv_adc = 0;
    uint32_t mv_battery = 0;

    uint8_t soc_percent = 0;
    int16_t average_current_ma = 0;
    bool average_current_valid = false;
    uint16_t remaining_capacity_mah = 0;
    bool remaining_capacity_valid = false;
    uint16_t full_charge_capacity_mah = 0;
    bool full_charge_capacity_valid = false;
    uint16_t design_capacity_mah = 0;
    bool design_capacity_valid = false;
    uint16_t flags = 0;
    uint16_t state_of_health_percent = 0;
    bool state_of_health_valid = false;
    bool gpout_level = true;
};

struct ChargerStatus {
    bool valid = false;

    bool pg_level = true;
    bool chg_level = true;

    bool external_power_good = false;
    bool charging = false;

    // CHG_STAT 经 Q4 反相后进入 MCP23017；stat_raw_high 是 BQ25606 STAT 引脚实际逻辑电平。
    bool stat_raw_high = true;
    bool stat_blinking = false;
    uint8_t stat_edge_count = 0;
    uint32_t updated_ms = 0;
};

enum class BatteryPowerState : uint8_t {
    Unknown = 0,
    Discharging,
    Charging,
    ChargeSuspended,
    Charged,
    ExternalPower,
};

enum class BatteryRuntimeEstimateState : uint8_t {
    Unavailable = 0,
    Charging,
    ExternalPower,
    LowCurrent,
    Stabilizing,
    BluetoothEstimated,
    Ready,
};

struct BatteryUiStatus {
    bool valid = false;

    uint32_t mv_battery = 0;
    uint32_t mv_adc = 0;
    uint16_t raw = 0;

    uint8_t percent = 0;
    int16_t average_current_ma = 0;
    bool average_current_valid = false;
    uint16_t remaining_capacity_mah = 0;
    bool remaining_capacity_valid = false;
    uint16_t full_charge_capacity_mah = 0;
    bool full_charge_capacity_valid = false;
    uint16_t design_capacity_mah = 0;
    bool design_capacity_valid = false;
    uint16_t flags = 0;
    uint16_t state_of_health_percent = 0;
    bool state_of_health_valid = false;
    bool gpout_level = true;

    bool external_power_good = false;
    bool charging = false;
    bool stat_blinking = false;
    bool stat_raw_high = true;

    BatteryRuntimeEstimateState runtime_estimate_state =
        BatteryRuntimeEstimateState::Unavailable;
    uint16_t estimated_discharge_current_ma = 0;
    uint32_t estimated_runtime_minutes = 0;
    uint32_t estimate_stable_ms = 0;
    uint32_t estimate_updated_ms = 0;

    uint32_t updated_ms = 0;
};

BatteryPowerState board_hw_battery_power_state(const BatteryUiStatus& status);
const char* board_hw_battery_power_state_label(BatteryPowerState state);

// 主循环高频维护：处理 I2C 总线恢复和 MCP23017 重新初始化。
void board_hw_i2c_service();

void board_hw_battery_status_tick();
void board_hw_charger_status_service();
ChargerStatus board_hw_get_charger_status_cached();
BatteryUiStatus board_hw_get_battery_status_cached();
const char* board_hw_battery_runtime_state_label(BatteryRuntimeEstimateState state);
void board_hw_battery_estimate_notify_load_change();

enum class BatteryShutdownReason : uint8_t {
    None = 0,
    SocFinal,
    SocCritical,
    VoltageCritical,
    GpoutLow,
};

BatteryShutdownReason board_hw_battery_shutdown_reason();
const char* board_hw_battery_shutdown_reason_label(BatteryShutdownReason reason);

ChargerStatus board_hw_read_charger_status();

bool board_hw_control_begin();

BatterySample board_hw_read_battery();

bool board_hw_set_bt_power(bool enabled);
bool board_hw_get_bt_power();

bool board_hw_set_bt_mode(bool transmit);
bool board_hw_get_bt_mode();

bool board_hw_read_bt_link(bool* linked);
bool board_hw_is_bt_linked();

bool board_hw_set_bt_switch(bool level);
bool board_hw_get_bt_switch();

bool board_hw_set_backlight(bool enabled);
bool board_hw_get_backlight();

void board_hw_power_off();

bool board_hw_pulse_bt_switch(uint32_t pulse_ms = 200);

bool board_hw_set_amp_mute(bool enabled);
bool board_hw_get_amp_mute();
// 从 MCP23017 GPIOA 实际读回 MUTE 控制脚，返回 true 表示本次读回有效。
bool board_hw_read_amp_mute(bool* enabled);

bool board_hw_set_amp_shutdown(bool enabled);
bool board_hw_get_amp_shutdown();
// 从 MCP23017 GPIOA 实际读回 SHDN 控制脚，返回 true 表示本次读回有效。
bool board_hw_read_amp_shutdown(bool* enabled);

enum class SolenoidDirection : uint8_t {
    A = 0,
    B = 1,
};

bool board_hw_solenoid_begin();

bool board_hw_solenoid_stop();

bool board_hw_solenoid_pulse_a(uint32_t pulse_ms = 220);

bool board_hw_solenoid_pulse_b(uint32_t pulse_ms = 220);

bool board_hw_solenoid_flip(uint32_t pulse_ms = 220);

/** 设置机械方向映射。true 表示交换 A/B 对应的“靠近/离开”方向。 */
void board_hw_solenoid_set_direction_inverted(bool inverted);

/** 当前是否交换 A/B 机械方向。 */
bool board_hw_solenoid_get_direction_inverted();

/** 按机械语义驱动摆臂磁铁靠近霍尔；内部处理 A/B 方向反转。 */
bool board_hw_solenoid_move_hall_near(uint32_t pulse_ms = 220);

/** 按机械语义驱动摆臂磁铁离开霍尔；内部处理 A/B 方向反转。 */
bool board_hw_solenoid_move_hall_far(uint32_t pulse_ms = 220);

void board_hw_solenoid_tick();

bool board_hw_solenoid_is_busy();

void board_hw_debug_dump();
