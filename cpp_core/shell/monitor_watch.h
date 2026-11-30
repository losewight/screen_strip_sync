#pragma once

// 显示器电源感知后台线程：
// - screen_off_sync（系统息屏）：OS 电源广播（GUID_CONSOLE_DISPLAY_STATE / GUID_MONITOR_POWER_ON）
// - monitor_power_sync（显示器电源联动）：CfgMgr32 PnP 热插拔 + CCD + DDC/CI (VCP 0xD6)

void monitor_watch_start();
void monitor_watch_stop();

void monitor_watch_set_os_enabled(bool on);
void monitor_watch_set_hw_enabled(bool on);

void monitor_watch_on_os_power(bool display_on);
void monitor_watch_on_display_change();
void monitor_watch_on_suspend();
void monitor_watch_on_resume();
