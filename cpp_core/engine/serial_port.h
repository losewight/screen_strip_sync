#pragma once

#include <cstddef>
#include <windows.h>

bool open_com(const char *port_name, HANDLE *out_handle);
bool send_one_frame(HANDLE handle, const char *data, DWORD frame_len);
// QPC 时钟与下一帧允许 WriteFile 的目标 tick（未发送过或句柄无效返回 0）
LONGLONG serial_qpc_freq();
LONGLONG serial_qpc_now();
LONGLONG serial_next_frame_qpc(HANDLE handle);
void close_com(HANDLE handle);
size_t read_response_text(HANDLE handle, char *out_buf, size_t out_cap,
                          DWORD timeout_ms, const char *find_str = nullptr);
bool read_response_ok(HANDLE handle, DWORD timeout_ms = 500);
