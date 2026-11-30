#include "monitor_power_state.h"

MonitorPowerStateMachine::MonitorPowerStateMachine(MonitorPowerConfig cfg)
    : cfg_(cfg) {
  if (cfg_.ddcci_fail_threshold < 1) {
    cfg_.ddcci_fail_threshold = 1;
  }
}

MonitorPowerAction MonitorPowerStateMachine::report_on(std::uint64_t now_ms,
                                                       const char *reason,
                                                       bool start_wake_grace) {
  ddcci_fail_count_ = 0;
  pending_off_ = false;
  pending_reason_ = "";

  if (start_wake_grace && cfg_.ddcci_wake_grace_ms > 0) {
    const std::uint64_t until = now_ms + cfg_.ddcci_wake_grace_ms;
    if (until > ddcci_grace_until_ms_) {
      ddcci_grace_until_ms_ = until;
    }
  }

  const bool was_off = (emitted_ == MonitorTargetState::Off);
  emitted_ = MonitorTargetState::On;
  if (was_off) {
    last_action_reason_ = reason ? reason : "monitor on";
    return MonitorPowerAction::TurnOn;
  }
  return MonitorPowerAction::None;
}

void MonitorPowerStateMachine::report_off_strong(std::uint64_t now_ms,
                                                 const char *reason) {
  ddcci_fail_count_ = 0;
  schedule_off(now_ms, reason ? reason : "strong off");
}

MonitorPowerAction
MonitorPowerStateMachine::report_ddcci_ok_on(std::uint64_t now_ms) {
  ddcci_supported_ = true;
  // 既然已读到 VCP 0xD6=0x01，说明显示器 MCU 已就绪，无需继续延长唤醒宽限期
  ddcci_grace_until_ms_ = 0;
  return report_on(now_ms, "ddcci vcp 0xd6=0x01", false);
}

void MonitorPowerStateMachine::report_ddcci_ok_off(std::uint64_t now_ms) {
  ddcci_supported_ = true;
  ddcci_grace_until_ms_ = 0;
  report_off_strong(now_ms, "ddcci vcp 0xd6=off");
}

void MonitorPowerStateMachine::report_ddcci_error(std::uint64_t now_ms,
                                                  const char *err_desc) {
  if (!ddcci_supported_) {
    return;
  }
  if (ddcci_grace_until_ms_ > 0 && now_ms < ddcci_grace_until_ms_) {
    return;
  }
  ++ddcci_fail_count_;
  if (ddcci_fail_count_ >= cfg_.ddcci_fail_threshold) {
    schedule_off(now_ms, err_desc ? err_desc : "ddcci consecutive errors");
  }
}

MonitorPowerAction MonitorPowerStateMachine::tick(std::uint64_t now_ms) {
  if (!pending_off_ || now_ms < off_deadline_ms_) {
    return MonitorPowerAction::None;
  }
  pending_off_ = false;
  const char *reason = pending_reason_;
  pending_reason_ = "";
  if (emitted_ == MonitorTargetState::Off) {
    return MonitorPowerAction::None;
  }
  emitted_ = MonitorTargetState::Off;
  last_action_reason_ = reason;
  return MonitorPowerAction::TurnOff;
}

void MonitorPowerStateMachine::reset(bool keep_ddcci_supported) {
  emitted_ = MonitorTargetState::Unknown;
  pending_off_ = false;
  off_deadline_ms_ = 0;
  pending_reason_ = "";
  last_action_reason_ = "";
  ddcci_fail_count_ = 0;
  ddcci_grace_until_ms_ = 0;
  if (!keep_ddcci_supported) {
    ddcci_supported_ = false;
  }
}

void MonitorPowerStateMachine::set_ddcci_supported(bool supported) {
  ddcci_supported_ = supported;
  ddcci_fail_count_ = 0;
}

void MonitorPowerStateMachine::schedule_off(std::uint64_t now_ms,
                                            const char *reason) {
  if (emitted_ == MonitorTargetState::Off || pending_off_) {
    return;
  }
  pending_off_ = true;
  off_deadline_ms_ = now_ms + cfg_.off_debounce_ms;
  pending_reason_ = reason ? reason : "off";
}
