#pragma once

#include "config_store.h"

#include <windows.h>

// 为什么：Ctrl / 电源消息 / main 尾部共用同一套关灯顺序，防重复释放
// 串口 HANDLE 进程级属主；禁止放在 WinMain 栈上再让唤醒线程写
HANDLE *helper_serial();
void helper_shutdown(bool turn_off_lights = true);
bool helper_is_shutting_down();

// sleep_sync=0：休眠完全不插手（不拆 COM/DXGI、不关灯、唤醒也不恢复）
void helper_set_sleep_sync(bool on);
bool helper_get_sleep_sync();

// screen_off_sync: 控制 Windows 系统息屏时是否关灯（与 sleep_sync 独立）
void helper_set_screen_off_sync(bool on);
bool helper_get_screen_off_sync();

// monitor_power_sync: 控制外接显示器物理电源开关/热插拔时是否关灯（PnP + DDC/CI）
void helper_set_monitor_power_sync(bool on);
bool helper_get_monitor_power_sync();

// 当前是否处于息屏/关屏暂灭状态（供 IPC / 托盘按 soft_off 展示，不改内部 g_intent）
bool helper_is_monitor_blanked();

// 显示器关屏：异步停引擎 + 发黑帧，不污染 g_intent / lastScene
void helper_on_monitor_off();
// 显示器开启：异步按 g_intent 恢复（含 DXGI 重试与锁屏兼容）
void helper_on_monitor_on();
// 用户通过 UI / 托盘手动切换灯效或关灯时调用，清除暂灭标记防止后续误恢复
void helper_note_manual_light_command();

void helper_on_suspend();
void helper_resume_from_sleep();
// reconnect / 唤醒成功后清除「已拆资源」旗标，允许下次再 suspend
void helper_note_resources_ready();

// 启动期：串口开口 + lastScene 丢到短命线程，主路径可先 listen 拉 UI
void helper_boot_serial_async(const HelperConfig &boot_cfg);
// reconnect / shutdown：等 boot 结束，禁止与开口并行
void helper_boot_serial_wait();
// 连接快照：boot / reconnect 仍在开口时推 reconnecting，勿当失败
bool helper_boot_serial_busy();
// IPC `reconnect`：与 boot 共用串口 worker；忙则挂 pending，IPC 线程立即返回
void helper_reconnect_serial_async();
