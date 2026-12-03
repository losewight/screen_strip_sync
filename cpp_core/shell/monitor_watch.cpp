#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cfgmgr32.h>
#include <lowlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>

#include "monitor_watch.h"

#include "config_store.h"
#include "dxgi_capture.h"
#include "helper_lifecycle.h"
#include "monitor_power_state.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// {E6F07B5F-EE97-4A90-B076-33F57BF4EAA7}
constexpr GUID kGuidDevInterfaceMonitor = {
    0xE6F07B5F,
    0xEE97,
    0x4A90,
    {0xB0, 0x76, 0x33, 0xF5, 0x7B, 0xF4, 0xEA, 0xA7},
};

constexpr DWORD kPollIntervalMs = 1200;
constexpr DWORD kDdcciBackoffMs = 15000;

struct TargetDisplay {
  bool found = false;
  bool available = false;
  HMONITOR hmon = nullptr;
  std::wstring device_path;
};

struct WatchState {
  std::mutex mu;
  std::condition_variable cv;
  std::thread worker;
  bool started = false;
  bool stop_requested = false;
  bool os_enabled = false;
  bool hw_enabled = false;
  bool suspended = false;
  bool os_display_off = false;
  bool os_woke = false;
  bool dirty = false;
  bool pnp_changed = false;
};

WatchState g_mw;
HCMNOTIFICATION g_pnp_notify = nullptr;

std::wstring to_lower(std::wstring s) {
  for (wchar_t &c : s) {
    if (c >= L'A' && c <= L'Z')
      c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  return s;
}

std::wstring utf8_to_wide(const char *s) {
  if (!s || !s[0])
    return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  if (n <= 1)
    return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  const int written = MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], n);
  if (written <= 1)
    return {};
  out.resize(static_cast<size_t>(written - 1));
  return out;
}

BOOL CALLBACK enum_hmon_cb(HMONITOR hmon, HDC, LPRECT, LPARAM lp) {
  auto *list = reinterpret_cast<std::vector<std::pair<HMONITOR, MONITORINFOEXW>> *>(lp);
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (GetMonitorInfoW(hmon, &mi))
    list->push_back({hmon, mi});
  return TRUE;
}

// 解析当前「抓屏显示器」对应的目标显示路径与 HMONITOR。
// auto 模式下若已锁定过硬件 device_path，优先按硬件路径跟踪，防止双屏主屏迁走误亮。
TargetDisplay find_target_display(const std::wstring &locked_path,
                                  bool *out_ccd_ok) {
  TargetDisplay res;
  *out_ccd_ok = false;

  UINT32 pc = 0, mc = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pc, &mc) !=
      ERROR_SUCCESS) {
    return res;
  }
  *out_ccd_ok = true;
  if (pc == 0)
    return res;

  std::vector<DISPLAYCONFIG_PATH_INFO> paths(pc);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mc > 0 ? mc : 1);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pc, paths.data(), &mc,
                         modes.data(), nullptr) != ERROR_SUCCESS) {
    *out_ccd_ok = false;
    return res;
  }

  HelperConfig cfg{};
  config_copy(&cfg);
  const bool want_named =
      cfg.captureOutput[0] != '\0' && std::strcmp(cfg.captureOutput, "auto") != 0;
  std::wstring wanted_gdi = want_named ? utf8_to_wide(cfg.captureOutput) : L"";
  if (!want_named && locked_path.empty()) {
    CaptureOutputInfo cur{};
    if (dxgi_current_output(&cur) && cur.device_name[0] != '\0')
      wanted_gdi = utf8_to_wide(cur.device_name);
  }

  std::vector<std::pair<HMONITOR, MONITORINFOEXW>> hmons;
  EnumDisplayMonitors(nullptr, nullptr, enum_hmon_cb,
                      reinterpret_cast<LPARAM>(&hmons));

  auto find_hmon = [&](const WCHAR *gdi) -> HMONITOR {
    for (const auto &it : hmons) {
      if (_wcsicmp(it.second.szDevice, gdi) == 0)
        return it.first;
    }
    return nullptr;
  };

  std::wstring primary_gdi;
  for (const auto &it : hmons) {
    if (it.second.dwFlags & MONITORINFOF_PRIMARY) {
      primary_gdi = it.second.szDevice;
      break;
    }
  }

  int pick = -1;
  std::vector<std::wstring> dev_paths(pc);
  std::vector<std::wstring> gdi_names(pc);
  for (UINT32 i = 0; i < pc; ++i) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
    src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src.header.size = sizeof(src);
    src.header.adapterId = paths[i].sourceInfo.adapterId;
    src.header.id = paths[i].sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS)
      continue;
    gdi_names[i] = src.viewGdiDeviceName;

    DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
    tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tgt.header.size = sizeof(tgt);
    tgt.header.adapterId = paths[i].targetInfo.adapterId;
    tgt.header.id = paths[i].targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS)
      dev_paths[i] = to_lower(tgt.monitorDevicePath);

    if (!want_named && !locked_path.empty() && dev_paths[i] == locked_path) {
      pick = static_cast<int>(i);
      break;
    }
    if (!wanted_gdi.empty() && _wcsicmp(gdi_names[i].c_str(), wanted_gdi.c_str()) == 0) {
      pick = static_cast<int>(i);
      break;
    }
  }

  if (pick < 0 && !want_named && locked_path.empty()) {
    for (UINT32 i = 0; i < pc; ++i) {
      if (!primary_gdi.empty() &&
          _wcsicmp(gdi_names[i].c_str(), primary_gdi.c_str()) == 0) {
        pick = static_cast<int>(i);
        break;
      }
    }
    if (pick < 0 && !gdi_names[0].empty())
      pick = 0;
  }

  if (pick >= 0) {
    res.found = true;
    res.available = (paths[pick].targetInfo.targetAvailable != FALSE);
    res.hmon = find_hmon(gdi_names[pick].c_str());
    res.device_path = dev_paths[pick];
  }
  return res;
}

bool read_vcp_d6(HMONITOR hmon, DWORD *out_val) {
  if (!hmon)
    return false;
  DWORD count = 0;
  if (!GetNumberOfPhysicalMonitorsFromHMONITOR(hmon, &count) || count == 0)
    return false;
  std::vector<PHYSICAL_MONITOR> mons(count);
  if (!GetPhysicalMonitorsFromHMONITOR(hmon, count, mons.data()))
    return false;

  BOOL ok = FALSE;
  DWORD cur = 0, max_v = 0;
  MC_VCP_CODE_TYPE vct = MC_MOMENTARY;
  for (DWORD i = 0; i < count; ++i) {
    if (GetVCPFeatureAndVCPFeatureReply(mons[i].hPhysicalMonitor, 0xD6, &vct,
                                        &cur, &max_v)) {
      ok = TRUE;
      break;
    }
  }
  DestroyPhysicalMonitors(count, mons.data());
  if (ok && out_val)
    *out_val = cur;
  return ok != FALSE;
}

DWORD CALLBACK pnp_callback(HCMNOTIFICATION, PVOID, CM_NOTIFY_ACTION action,
                            PCM_NOTIFY_EVENT_DATA, DWORD) {
  if (action != CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL &&
      action != CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {
    return ERROR_SUCCESS;
  }
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    if (!g_mw.hw_enabled)
      return ERROR_SUCCESS;
    g_mw.dirty = true;
    g_mw.pnp_changed = true;
  }
  g_mw.cv.notify_one();
  return ERROR_SUCCESS;
}

// 必须在状态机动作完成后再读取 last_action_reason()，避免 C++ 实参求值顺序导致日志错位滞后一拍
void emit_action(MonitorPowerAction act, const MonitorPowerStateMachine &sm) {
  if (act == MonitorPowerAction::TurnOff) {
    const char *reason = sm.last_action_reason();
    printf("monitor_watch: -> OFF (%s)\n",
           (reason && reason[0]) ? reason : "off");
    helper_on_monitor_off();
  } else if (act == MonitorPowerAction::TurnOn) {
    const char *reason = sm.last_action_reason();
    printf("monitor_watch: -> ON (%s)\n",
           (reason && reason[0]) ? reason : "on");
    helper_on_monitor_on();
  }
}

void watch_thread_main() {
  MonitorPowerStateMachine sm;
  std::wstring locked_path;
  std::string last_cfg_output;
  bool prev_os_on = false;
  bool last_ccd_active = false;
  bool was_enabled = false;
  std::uint64_t next_poll_ms = 0;
  std::uint64_t ddcci_backoff_until_ms = 0;

  for (;;) {
    bool stop = false, os_on = false, hw_on = false, suspended = false;
    bool os_off = false, os_woke = false, dirty = false, pnp_changed = false;

    {
      std::unique_lock<std::mutex> lock(g_mw.mu);
      for (;;) {
        if (g_mw.stop_requested) {
          stop = true;
          break;
        }
        const bool any_on = g_mw.os_enabled || g_mw.hw_enabled;
        if (g_mw.dirty || g_mw.os_woke || any_on != was_enabled)
          break;
        if (!any_on || g_mw.suspended) {
          g_mw.cv.wait(lock);
          continue;
        }
        const std::uint64_t now = GetTickCount64();
        std::uint64_t wake_at = sm.has_pending_off() ? sm.pending_off_deadline_ms() : 0;
        const bool need_poll = g_mw.hw_enabled && !(g_mw.os_enabled && g_mw.os_display_off);
        if (need_poll && (wake_at == 0 || next_poll_ms < wake_at))
          wake_at = next_poll_ms;
        if (wake_at == 0) {
          g_mw.cv.wait(lock);
          continue;
        }
        if (now >= wake_at)
          break;
        g_mw.cv.wait_for(lock, std::chrono::milliseconds(wake_at - now));
      }
      if (stop)
        break;
      os_on = g_mw.os_enabled;
      hw_on = g_mw.hw_enabled;
      suspended = g_mw.suspended;
      os_off = g_mw.os_display_off;
      os_woke = g_mw.os_woke;
      dirty = g_mw.dirty;
      pnp_changed = g_mw.pnp_changed;
      g_mw.os_woke = false;
      g_mw.dirty = false;
      g_mw.pnp_changed = false;
    }

    const std::uint64_t now = GetTickCount64();
    const bool any_on = os_on || hw_on;
    const bool os_just_disabled = (prev_os_on && !os_on);
    prev_os_on = os_on;
    if (os_just_disabled)
      os_woke = true;
    if (!any_on) {
      if (was_enabled) {
        was_enabled = false;
        sm.reset(false);
        locked_path.clear();
        last_ccd_active = false;
        ddcci_backoff_until_ms = 0;
        helper_on_monitor_on();
      }
      continue;
    }
    if (!was_enabled) {
      was_enabled = true;
      sm.reset(false);
      locked_path.clear();
      last_ccd_active = false;
      ddcci_backoff_until_ms = 0;
      next_poll_ms = now;
    }
    if (suspended) {
      sm.reset(true);
      last_ccd_active = false;
      continue;
    }

    // 1. OS 息屏联动（screen_off_sync）
    if (os_on) {
      if (os_off) {
        sm.report_off_strong(now, "os display off", false);
      } else if (!hw_on) {
        emit_action(sm.report_on(now, "os display on", false), sm);
      }
    }

    // 2. 物理显示器电源联动（monitor_power_sync）
    // 去抖到期时也强制复检一次 CCD/DDC，防止窗口末段已恢复却因尚未到 next_poll_ms 而误熄灯
    const bool off_deadline_due =
        sm.has_pending_off() && now >= sm.pending_off_deadline_ms();
    if (hw_on && !(os_on && os_off) &&
        (dirty || off_deadline_due || now >= next_poll_ms)) {
      HelperConfig cfg{};
      config_copy(&cfg);
      if (last_cfg_output != cfg.captureOutput) {
        last_cfg_output = cfg.captureOutput;
        locked_path.clear();
        sm.set_ddcci_supported(false);
        ddcci_backoff_until_ms = 0;
      }
      if (pnp_changed)
        ddcci_backoff_until_ms = 0;

      bool ccd_ok = false;
      const TargetDisplay td = find_target_display(locked_path, &ccd_ok);
      if (ccd_ok) {
        if (!td.found || !td.available) {
          last_ccd_active = false;
          sm.report_off_strong(now, "ccd target off");
        } else {
          if (!td.device_path.empty() && td.device_path != locked_path) {
            if (!locked_path.empty())
              sm.set_ddcci_supported(false);
            locked_path = td.device_path;
            ddcci_backoff_until_ms = 0;
          }
          const bool became_active = !last_ccd_active;
          const bool was_unknown = (sm.emitted_state() == MonitorTargetState::Unknown);
          last_ccd_active = true;

          if (became_active && !was_unknown) {
            emit_action(sm.report_on(now, "monitor active", true), sm);
          } else {
            bool got_d6 = false;
            DWORD d6_val = 0;
            if (td.hmon && (os_woke || dirty || was_unknown ||
                            now >= ddcci_backoff_until_ms)) {
              if (read_vcp_d6(td.hmon, &d6_val)) {
                got_d6 = true;
                ddcci_backoff_until_ms = 0;
                if (d6_val == 0x01) {
                  emit_action(sm.report_ddcci_ok_on(now), sm);
                } else if (d6_val >= 0x02 && d6_val <= 0x05) {
                  sm.report_ddcci_ok_off(now);
                }
              } else if (sm.is_ddcci_supported()) {
                sm.report_ddcci_error(now, "ddcci failed");
              } else {
                ddcci_backoff_until_ms = now + kDdcciBackoffMs;
              }
            }
            if (!got_d6 && (was_unknown || os_woke)) {
              emit_action(sm.report_on(now, "ccd active", os_woke), sm);
            }
          }
        }
      }
      next_poll_ms = GetTickCount64() + kPollIntervalMs;
    }

    emit_action(sm.tick(GetTickCount64()), sm);
  }
}

} // namespace

void monitor_watch_start() {
  std::lock_guard<std::mutex> lock(g_mw.mu);
  if (g_mw.started)
    return;
  g_mw.stop_requested = false;
  g_mw.started = true;

  if (!g_pnp_notify) {
    CM_NOTIFY_FILTER filter{};
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    filter.u.DeviceInterface.ClassGuid = kGuidDevInterfaceMonitor;
    if (CM_Register_Notification(&filter, nullptr, pnp_callback, &g_pnp_notify) !=
        CR_SUCCESS) {
      g_pnp_notify = nullptr;
    }
  }
  g_mw.worker = std::thread(watch_thread_main);
}

void monitor_watch_stop() {
  std::thread to_join;
  HCMNOTIFICATION h = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    if (!g_mw.started)
      return;
    g_mw.stop_requested = true;
    to_join = std::move(g_mw.worker);
    h = g_pnp_notify;
    g_pnp_notify = nullptr;
  }
  g_mw.cv.notify_all();
  if (to_join.joinable())
    to_join.join();
  if (h)
    CM_Unregister_Notification(h);
  std::lock_guard<std::mutex> lock(g_mw.mu);
  g_mw.started = false;
}

void monitor_watch_set_os_enabled(bool on) {
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    g_mw.os_enabled = on;
    g_mw.dirty = true;
  }
  g_mw.cv.notify_one();
}

void monitor_watch_set_hw_enabled(bool on) {
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    g_mw.hw_enabled = on;
    g_mw.dirty = true;
  }
  g_mw.cv.notify_one();
}

void monitor_watch_on_os_power(bool display_on) {
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    g_mw.os_display_off = !display_on;
    if (display_on)
      g_mw.os_woke = true;
    g_mw.dirty = true;
  }
  g_mw.cv.notify_one();
}

void monitor_watch_on_display_change() {
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    g_mw.dirty = true;
  }
  g_mw.cv.notify_one();
}

void monitor_watch_on_suspend() {
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    g_mw.suspended = true;
    g_mw.dirty = true;
  }
  g_mw.cv.notify_one();
}

void monitor_watch_on_resume() {
  {
    std::lock_guard<std::mutex> lock(g_mw.mu);
    g_mw.suspended = false;
    g_mw.dirty = true;
  }
  g_mw.cv.notify_one();
}
