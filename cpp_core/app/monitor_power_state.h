#pragma once

#include <cstdint>

struct MonitorPowerConfig {
  // 强关信号去抖延迟（统一 1.5~2.0s，过滤切分辨率/HDR/Rapid HPD 短暂黑屏）
  std::uint64_t off_debounce_ms = 1800;
  // Off -> On 醒屏后硬件链路稳定期：避免醒屏后 2s 内 DP/HDMI HPD 重协商误触熄灯又秒亮
  std::uint64_t post_wake_off_floor_ms = 4000;
  // DDC/CI 连续失败阈值（过滤单次 I2C 校验抖动）
  int ddcci_fail_threshold = 3;
  // 亮屏 / PnP 接入后 DDC/CI 预热宽限期（给显示器 MCU 启动时间）
  std::uint64_t ddcci_wake_grace_ms = 4000;
};

enum class MonitorTargetState {
  Unknown,
  On,
  Off,
};

enum class MonitorPowerAction {
  None,
  TurnOn,
  TurnOff,
};

// 纯 C++ 显示器电源融合与防抖状态机（无 Win32 依赖，可离线单测）。
class MonitorPowerStateMachine {
public:
  explicit MonitorPowerStateMachine(MonitorPowerConfig cfg = MonitorPowerConfig{});

  // 收到可信亮屏信号（OS PowerMonitorOn / PnP Arrival + CCD 激活等）。
  // Unknown -> On 不触发 TurnOn（避免冷启动误重发），仅 Off -> On 触发 TurnOn。
  MonitorPowerAction report_on(std::uint64_t now_ms, const char *reason,
                               bool start_wake_grace = true);

  // 收到强关屏信号（OS PowerMonitorOff / PnP Removal / CCD 失活等）。
  // honor_wake_floor=true 时，刚从 Off->On 醒屏后的短暂链路重协商期内至少等到 post_wake_off_floor_ms 再关。
  void report_off_strong(std::uint64_t now_ms, const char *reason,
                         bool honor_wake_floor = true);

  // DDC/CI 读到 VCP 0xD6 == 0x01（显示器明确在开机状态）。
  MonitorPowerAction report_ddcci_ok_on(std::uint64_t now_ms);

  // DDC/CI 读到 VCP 0xD6 关机态（0x02..0x05）。
  void report_ddcci_ok_off(std::uint64_t now_ms);

  // DDC/CI 通信失败；仅在确认支持 DDC/CI 且不在唤醒宽限期时累计。
  void report_ddcci_error(std::uint64_t now_ms, const char *err_desc);

  // 推进去抖定时器；到期返回 TurnOff（幂等）。
  MonitorPowerAction tick(std::uint64_t now_ms);

  void reset(bool keep_ddcci_supported = false);
  void set_ddcci_supported(bool supported);

  MonitorTargetState emitted_state() const { return emitted_; }
  bool is_emitted_off() const { return emitted_ == MonitorTargetState::Off; }
  bool has_pending_off() const { return pending_off_; }
  std::uint64_t pending_off_deadline_ms() const { return off_deadline_ms_; }
  const char *pending_reason() const { return pending_reason_; }
  const char *last_action_reason() const { return last_action_reason_; }
  bool is_ddcci_supported() const { return ddcci_supported_; }
  int ddcci_fail_count() const { return ddcci_fail_count_; }

private:
  void schedule_off(std::uint64_t now_ms, const char *reason,
                    bool honor_wake_floor = true);

  MonitorPowerConfig cfg_{};
  MonitorTargetState emitted_ = MonitorTargetState::Unknown;
  bool pending_off_ = false;
  std::uint64_t off_deadline_ms_ = 0;
  const char *pending_reason_ = "";
  const char *last_action_reason_ = "";

  bool ddcci_supported_ = false;
  int ddcci_fail_count_ = 0;
  std::uint64_t ddcci_grace_until_ms_ = 0;
  bool has_wake_floor_ = false;
  std::uint64_t last_wake_ms_ = 0;
};
