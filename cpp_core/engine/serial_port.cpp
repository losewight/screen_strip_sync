#include "serial_port.h"
#include <cstdio>
#include <cstring>
#include <mutex>

static std::mutex g_serial_mtx; // 串口互斥锁

// 实测 60ms 为固件稳定收帧底线（<60ms 会粘帧）；以 WriteFile 起点到下一帧起点为准
static constexpr double kMinFramePeriodMs = 60.0;
static HANDLE g_last_tx_handle = INVALID_HANDLE_VALUE;
static LONGLONG g_last_tx_qpc = 0;

LONGLONG serial_qpc_freq() {
  static const LONGLONG freq = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart > 0 ? f.QuadPart : 1;
  }();
  return freq;
}

LONGLONG serial_qpc_now() {
  LARGE_INTEGER t{};
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}

static inline LONGLONG min_period_ticks() {
  return (LONGLONG)(kMinFramePeriodMs * (double)serial_qpc_freq() / 1000.0 +
                    0.5);
}

// 为什么：保护「仍有效」句柄集合；外部 g_serial_handle 无锁，
// WriteFile/Close 只信任登记过的值，拒绝已 close 或被系统复用的旧句柄。
static HANDLE g_live[4] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE,
                           INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};

static bool live_contains_unlocked(HANDLE h) {
  if (h == INVALID_HANDLE_VALUE || h == nullptr)
    return false;
  for (int i = 0; i < 4; ++i) {
    if (g_live[i] == h)
      return true;
  }
  return false;
}

static bool live_register_unlocked(HANDLE h) {
  if (h == INVALID_HANDLE_VALUE || h == nullptr)
    return false;
  for (int i = 0; i < 4; ++i) {
    if (g_live[i] == h)
      return true;
  }
  for (int i = 0; i < 4; ++i) {
    if (g_live[i] == INVALID_HANDLE_VALUE) {
      g_live[i] = h;
      return true;
    }
  }
  return false;
}

static bool live_unregister_unlocked(HANDLE h) {
  for (int i = 0; i < 4; ++i) {
    if (g_live[i] == h) {
      g_live[i] = INVALID_HANDLE_VALUE;
      return true;
    }
  }
  return false;
}

// 打开串口，设置串口参数，返回句柄
bool open_com(const char *port_name, HANDLE *out_handle) {
  char path[32];
  snprintf(path, sizeof(path), "\\\\.\\%s", port_name);
  HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  DCB dcb{};
  dcb.DCBlength = sizeof(DCB);
  // 获取串口参数
  if (!GetCommState(h, &dcb)) {
    CloseHandle(h);
    return false;
  }
  // 设置串口参数
  dcb.BaudRate = 230400;
  dcb.ByteSize = 8;
  dcb.Parity = NOPARITY;
  dcb.StopBits = ONESTOPBIT;
  dcb.fDtrControl = DTR_CONTROL_ENABLE;
  dcb.fRtsControl = RTS_CONTROL_DISABLE;
  dcb.fOutxCtsFlow = FALSE;
  dcb.fOutxDsrFlow = FALSE;
  dcb.fOutX = FALSE;
  dcb.fInX = FALSE;
  // 写回串口参数
  if (!SetCommState(h, &dcb)) {
    CloseHandle(h);
    return false;
  }

  COMMTIMEOUTS timeouts{};
  // 读：非阻塞轮询（MAXDWORD + 0/0）；握手/关灯用 read_response_ok 自己 Sleep
  timeouts.ReadIntervalTimeout = MAXDWORD;
  timeouts.ReadTotalTimeoutConstant = 0;
  timeouts.ReadTotalTimeoutMultiplier = 0;
  // 为什么：无写超时则设备卡住时 WriteFile 永不返回，握着 g_serial_mtx，join 退不出
  timeouts.WriteTotalTimeoutMultiplier = 0;
  timeouts.WriteTotalTimeoutConstant = 200;
  if (!SetCommTimeouts(h, &timeouts)) {
    CloseHandle(h);
    return false;
  }
  /// 设置串口读事件掩码
  if (!SetCommMask(h, EV_RXCHAR | EV_TXEMPTY | EV_DSR)) {
    CloseHandle(h);
    return false;
  }

  // 清空串口缓冲区
  PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);

  {
    std::lock_guard<std::mutex> lock(g_serial_mtx);
    if (!live_register_unlocked(h)) {
      // 表满：正常路径最多 1 个活口；失败则关句柄防泄漏
      CloseHandle(h);
      return false;
    }
    g_last_tx_handle = INVALID_HANDLE_VALUE;
    g_last_tx_qpc = 0;
  }
  *out_handle = h;
  return true;
} // open_com

LONGLONG serial_next_frame_qpc(HANDLE handle) {
  std::lock_guard<std::mutex> lock(g_serial_mtx);
  if (!live_contains_unlocked(handle))
    return 0;
  if (g_last_tx_handle != handle || g_last_tx_qpc <= 0)
    return 0;
  return g_last_tx_qpc + min_period_ticks();
}

// 发送一帧数据。写前在锁内补齐 ≥60ms 起点到起点间隔：
// 既保证任意线程不 0ms 连写，又让上层可以在抓屏前睡掉大头等待，写前采到最新画面。
bool send_one_frame(HANDLE handle, const char *data, DWORD frame_len) {
  if (data == nullptr || frame_len >= 120)
    return false;
  if (frame_len < 2 || data[frame_len - 2] != '\r' ||
      data[frame_len - 1] != '\n')
    return false;
  std::lock_guard<std::mutex> lock(g_serial_mtx);
  // 为什么：未登记 = 已 close 或从未 open；拒写防旧值复用后写到别的内核对象
  if (!live_contains_unlocked(handle))
    return false;

  if (g_last_tx_handle == handle && g_last_tx_qpc > 0) {
    const LONGLONG freq = serial_qpc_freq();
    const LONGLONG target = g_last_tx_qpc + min_period_ticks();
    for (;;) {
      const LONGLONG now = serial_qpc_now();
      if (now >= target)
        break;
      const double remain_ms = (double)(target - now) * 1000.0 / (double)freq;
      if (remain_ms >= 2.0) {
        Sleep((DWORD)(remain_ms - 1.0));
      } else {
        Sleep(0);
      }
    }
  }

  const LONGLONG tx_start = serial_qpc_now();
  DWORD written = 0;
  BOOL ok = WriteFile(handle, data, frame_len, &written, nullptr);
  g_last_tx_handle = handle;
  g_last_tx_qpc = tx_start;
  if (!ok || written != frame_len) {
    // 为什么：短写会把半帧留在设备缓冲；不清 + 不补 CRLF，下一帧会拼死机
    printf("WriteFile failed: GetLastError=%lu written=%lu/%lu\n",
           (unsigned long)GetLastError(), (unsigned long)written,
           (unsigned long)frame_len);
    PurgeComm(handle, PURGE_TXCLEAR | PURGE_RXCLEAR);
    if (written > 0) {
      DWORD crlf = 0;
      WriteFile(handle, "\r\n", 2, &crlf, nullptr);
      g_last_tx_qpc = serial_qpc_now();
    }
    return false;
  }
  return true;
}

size_t read_response_text(HANDLE handle, char *out_buf, size_t out_cap,
                          DWORD timeout_ms, const char *find_str) {
  if (!out_buf || out_cap == 0)
    return 0;
  out_buf[0] = '\0';
  size_t total_len = 0;
  DWORD start_time = GetTickCount();

  while (GetTickCount() - start_time < timeout_ms) {
    DWORD nread = 0;
    DWORD cap = (DWORD)(out_cap - 1 - total_len);
    if (cap == 0)
      break;
    if (!ReadFile(handle, out_buf + total_len, cap, &nread, nullptr))
      break;
    if (nread > 0) {
      total_len += nread;
      out_buf[total_len] = '\0';
      if (find_str && strstr(out_buf, find_str) != nullptr)
        return total_len;
      if (!find_str && strstr(out_buf, "\r\n") != nullptr)
        return total_len;
    }
    Sleep(1);
  }
  return total_len;
}

bool read_response_ok(HANDLE handle, DWORD timeout_ms) {
  // 为什么：读是轮询+Sleep，若占着写锁，发帧线程会被卡住几百 ms；
  // 握手/关灯路径本就是「先 write 再 read」，同线程不会并发写读交错。
  char buf[256] = {0};
  size_t n = read_response_text(handle, buf, sizeof(buf), timeout_ms, "ok\r\n");
  return n > 0 && strstr(buf, "ok\r\n") != nullptr;
}

// 关闭串口。与 WriteFile 同锁，避免 close 与短写补 CRLF 交错。
void close_com(HANDLE handle) {
  std::lock_guard<std::mutex> lock(g_serial_mtx);
  // 未登记：已关过或无效，直接返回防 double-close
  if (!live_unregister_unlocked(handle))
    return;
  if (g_last_tx_handle == handle) {
    g_last_tx_handle = INVALID_HANDLE_VALUE;
    g_last_tx_qpc = 0;
  }
  CloseHandle(handle);
}
