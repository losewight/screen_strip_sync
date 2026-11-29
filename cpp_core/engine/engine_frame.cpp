#include "engine_internal.h"

#include "dxgi_capture.h"
#include "helper_lifecycle.h"
#include "letterbox_detect.h"
#include "seg_gate.h"
#include "serial_port.h"
#include "subtitle_detect.h"
#include "wall_comp.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <timeapi.h>

// 静态桌面 / 静止黑屏兜底：DXGI AcquireTimeout 表示画面未变化；
// 若 EMA 尚未收敛或 seg_gate 仍在亮灯/收尾，用最近一次有效采样推进直到稳态。
static unsigned char g_last_raw_rgb[10][3] = {};
static bool g_last_raw_valid = false;
static SyncPath g_last_raw_path = SyncPath::Map;
static int g_timeout_settle_steps = 0;
static constexpr int kMaxTimeoutSettleSteps = 500;

// D1 诊断：原始 0↔非0 跳变 vs 暗门翻转（每 5s 打一次）
static int g_diag_raw_edge[10] = {};
static int g_diag_gate_flip[10] = {};
static bool g_diag_raw_nz[10] = {};
static bool g_diag_raw_have[10] = {};
static DWORD g_diag_last_log = 0;

static void reset_seg_gates() {
  for (int i = 0; i < 10; ++i) {
    seg_gate_reset(&g_seg_gate[i]);
    g_diag_raw_edge[i] = 0;
    g_diag_gate_flip[i] = 0;
    g_diag_raw_nz[i] = false;
    g_diag_raw_have[i] = false;
  }
  g_diag_last_log = 0;
  g_last_raw_valid = false;
  g_timeout_settle_steps = 0;
  std::memset(g_last_raw_rgb, 0, sizeof(g_last_raw_rgb));
}

static void diag_note_raw(int i, float r, float g, float b) {
  const bool nz = (r > 0.5f) || (g > 0.5f) || (b > 0.5f);
  if (g_diag_raw_have[i] && nz != g_diag_raw_nz[i])
    ++g_diag_raw_edge[i];
  g_diag_raw_nz[i] = nz;
  g_diag_raw_have[i] = true;
}

static void diag_maybe_log() {
  const DWORD now = GetTickCount();
  if (g_diag_last_log != 0 && now - g_diag_last_log < 5000)
    return;
  g_diag_last_log = now;
  int raw_sum = 0, flip_sum = 0;
  for (int i = 0; i < 10; ++i) {
    raw_sum += g_diag_raw_edge[i];
    flip_sum += g_diag_gate_flip[i];
    g_diag_raw_edge[i] = 0;
    g_diag_gate_flip[i] = 0;
  }
  printf("seg_gate diag 5s: raw_0nz_edges=%d gate_flips=%d\n", raw_sum,
         flip_sum);
}

// D2：非对称时间平滑。α≥1（无平滑）旁路；否则亮起更柔 / 变暗更干脆。
// 报告量级：α=0.25 → α_up=0.15 / α_down=0.35。方向用 max(R,G,B)，三通道同系数。
static constexpr float kAsymUp = 0.6f;
static constexpr float kAsymDown = 1.4f;

static inline float channel_max3(float r, float g, float b) {
  float m = r;
  if (g > m)
    m = g;
  if (b > m)
    m = b;
  return m;
}

static inline float asym_tracking_alpha(float alpha, float L_new, float L_old) {
  if (alpha >= 1.f)
    return alpha;
  const float scaled =
      (L_new > L_old) ? (alpha * kAsymUp) : (alpha * kAsymDown);
  if (scaled < 0.f)
    return 0.f;
  if (scaled > 1.f)
    return 1.f;
  return scaled;
}

// 为什么：先由暗门依据纯净屏幕采样与显示色判定开灭、防抖与色相锁；
// 判定为 ON 的段在最终输出前统一做一次墙色补偿，避免物理校准侵入状态机与无谓算力开销。
// 返回暗门是否 ON（供线性 BRT 用段亮度；灭段按 0）。
static bool seg_finish(int i, float sample_r, float sample_g, float sample_b,
                       float disp_r, float disp_g, float disp_b,
                       unsigned char out_rgb[3]) {
  diag_note_raw(i, sample_r, sample_g, sample_b);

  float out[3];
  const bool on = seg_gate_step(&g_seg_gate[i], sample_r, sample_g, sample_b,
                                disp_r, disp_g, disp_b, out);
  if (g_seg_gate[i].flipped)
    ++g_diag_gate_flip[i];

  if (on) {
    wall_comp_apply(&out[0], &out[1], &out[2]);
  }

  out_rgb[0] = (unsigned char)(out[0] + 0.5f);
  out_rgb[1] = (unsigned char)(out[1] + 0.5f);
  out_rgb[2] = (unsigned char)(out[2] + 0.5f);
  return on;
}

// packed：bit16=线性；bit8..15=lo；bit0..7=hi。全亮度固定 0x63。
static unsigned frame_brightness(unsigned packed, const float level[10]) {
  if ((packed & (1u << 16)) == 0)
    return 0x63u;
  const unsigned lo = (packed >> 8) & 0xffu;
  const unsigned hi = packed & 0xffu;
  float sum = 0.f;
  for (int i = 0; i < 10; ++i)
    sum += level[i];
  float t = sum / (10.f * 255.f);
  if (t < 0.f)
    t = 0.f;
  if (t > 1.f)
    t = 1.f;
  unsigned brt = lo + (unsigned)((float)(hi - lo) * t + 0.5f);
  if (brt > 100u)
    brt = 100u;
  return brt;
}

// 为什么：DXGI 超时表示桌面自上一帧后未变化；若 EMA 仍在过渡或暗门尚未收尾，
// 需用上次采样继续推进直到状态稳定（严格 L_raw > kGateOn，防 L==4 浮点渐近死等）。
static bool can_settle_on_timeout(SyncPath path) {
  if (!g_ema_inited || !g_last_raw_valid || g_last_raw_path != path ||
      g_timeout_settle_steps >= kMaxTimeoutSettleSteps) {
    return false;
  }
  for (int i = 0; i < 10; ++i) {
    const float r = (float)g_last_raw_rgb[i][0];
    const float g = (float)g_last_raw_rgb[i][1];
    const float b = (float)g_last_raw_rgb[i][2];
    const float L_raw = channel_max3(r, g, b);
    const SegGate &sg = g_seg_gate[i];
    if (sg.on && L_raw < kGateOn)
      return true;
    if (!sg.on && L_raw > kGateOn)
      return true;
    if (sg.on && (std::fabs(g_ema_r[i] - r) > 0.2f ||
                  std::fabs(g_ema_g[i] - g) > 0.2f ||
                  std::fabs(g_ema_b[i] - b) > 0.2f)) {
      return true;
    }
  }
  return false;
}

// 抓屏 → EMA → 饱和度 → seg_gate。
DxgiErr map_sample_step(int timeout_ms, unsigned char out_rgb[10][3],
                        float out_level[10]) {
  if (!out_rgb)
    return DxgiErr::AcquireFailed;
  unsigned char rgb[10][3] = {};
  bool custom = false;
  SegmentRect rects[kSegmentCount];
  engine_copy_map_snapshot(&custom, rects);
  DxgiErr e =
      dxgi_grab_and_sample((UINT)timeout_ms, rgb, custom ? rects : nullptr);
  if (e == DxgiErr::Ok) {
    std::memcpy(g_last_raw_rgb, rgb, sizeof(rgb));
    g_last_raw_valid = true;
    g_last_raw_path = SyncPath::Map;
    g_timeout_settle_steps = 0;
  } else if (e == DxgiErr::AcquireTimeout &&
             can_settle_on_timeout(SyncPath::Map)) {
    std::memcpy(rgb, g_last_raw_rgb, sizeof(rgb));
    ++g_timeout_settle_steps;
  } else {
    return e;
  }

  const float alpha = g_alpha.load();
  const float sat = g_saturation.load();

  for (int i = 0; i < 10; ++i) {
    const float r = (float)rgb[i][0];
    const float g = (float)rgb[i][1];
    const float b = (float)rgb[i][2];

    if (!g_ema_inited) {
      g_ema_r[i] = r;
      g_ema_g[i] = g;
      g_ema_b[i] = b;
    } else {
      const float L_new = channel_max3(r, g, b);
      const float L_old = channel_max3(g_ema_r[i], g_ema_g[i], g_ema_b[i]);
      const float a = asym_tracking_alpha(alpha, L_new, L_old);
      g_ema_r[i] = a * r + (1.f - a) * g_ema_r[i];
      g_ema_g[i] = a * g + (1.f - a) * g_ema_g[i];
      g_ema_b[i] = a * b + (1.f - a) * g_ema_b[i];
    }

    // 线性 BRT：EMA 后 / sat 前的 max；暗门灭时写 0
    const float level_pre = channel_max3(g_ema_r[i], g_ema_g[i], g_ema_b[i]);

    float or_ = g_ema_r[i];
    float og = g_ema_g[i];
    float ob = g_ema_b[i];
    const float k = sat > 1.f ? (sat - 1.f) : 0.f;
    if (k > 0.f) {
      float m = or_;
      if (og < m)
        m = og;
      if (ob < m)
        m = ob;
      or_ -= k * m;
      og -= k * m;
      ob -= k * m;
      if (or_ < 0.f)
        or_ = 0.f;
      else if (or_ > 255.f)
        or_ = 255.f;
      if (og < 0.f)
        og = 0.f;
      else if (og > 255.f)
        og = 255.f;
      if (ob < 0.f)
        ob = 0.f;
      else if (ob > 255.f)
        ob = 255.f;
    }

    const bool on = seg_finish(i, r, g, b, or_, og, ob, out_rgb[i]);
    if (out_level)
      out_level[i] = on ? level_pre : 0.f;
  }
  g_ema_inited = true;
  diag_maybe_log();
  return DxgiErr::Ok;
}

// 为什么：produce = 抓屏采样；AccessLost 交给 frame_loop 拆再建；
// timeout / 其它失败跳过本帧
static DxgiErr produce_colors_map(int frame_index, char *out_frame,
                                  size_t out_cap) {
  unsigned char out_rgb[10][3] = {};
  float levels[10] = {};
  DxgiErr e = map_sample_step(50, out_rgb, levels);
  if (e != DxgiErr::Ok)
    return e;

  char colors[10][7] = {};
  for (int i = 0; i < 10; ++i)
    snprintf(colors[i], sizeof(colors[i]), "%02x%02x%02x", out_rgb[i][0],
             out_rgb[i][1], out_rgb[i][2]);

  const unsigned brt = frame_brightness(g_map_brightness.load(), levels);
  const unsigned frame_id = (unsigned)frame_index & 0xFFFFu;
  if (!build_rgb_pc_frame(frame_id, brt, colors, 0, out_frame, out_cap))
    return DxgiErr::AcquireFailed;
  return DxgiErr::Ok;
}

// Python 惯性：out = s*prev + (1-s)*target；s 高更钝（与 map α 极性相反）
static DxgiErr produce_colors_region(int frame_index, char *out_frame,
                                     size_t out_cap) {
  int l, t, w, h;
  {
    std::lock_guard<std::mutex> lock(g_region_bbox_mu);
    l = g_region_l;
    t = g_region_t;
    w = g_region_w;
    h = g_region_h;
  }
  unsigned char rgb[10][3] = {};
  DxgiErr e = dxgi_grab_and_sample_region(50, l, t, w, h, g_region_algo.load(),
                                          g_region_blur.load(),
                                          g_region_dark.load(), rgb);
  if (e == DxgiErr::Ok) {
    std::memcpy(g_last_raw_rgb, rgb, sizeof(rgb));
    g_last_raw_valid = true;
    g_last_raw_path = SyncPath::Region;
    g_timeout_settle_steps = 0;
  } else if (e == DxgiErr::AcquireTimeout &&
             can_settle_on_timeout(SyncPath::Region)) {
    std::memcpy(rgb, g_last_raw_rgb, sizeof(rgb));
    ++g_timeout_settle_steps;
  } else {
    return e;
  }

  const float smooth = g_region_smooth.load();
  char colors[10][7] = {};
  float levels[10] = {};

  for (int i = 0; i < 10; ++i) {
    const float r = (float)rgb[i][0];
    const float g = (float)rgb[i][1];
    const float b = (float)rgb[i][2];

    if (!g_ema_inited) {
      g_ema_r[i] = r;
      g_ema_g[i] = g;
      g_ema_b[i] = b;
    } else {
      // smooth → α_eq=1-s；套 map 同款非对称后再换回惯性
      const float alpha_eq = 1.f - smooth;
      const float L_new = channel_max3(r, g, b);
      const float L_old = channel_max3(g_ema_r[i], g_ema_g[i], g_ema_b[i]);
      const float a = asym_tracking_alpha(alpha_eq, L_new, L_old);
      const float s = 1.f - a;
      g_ema_r[i] = s * g_ema_r[i] + (1.f - s) * r;
      g_ema_g[i] = s * g_ema_g[i] + (1.f - s) * g;
      g_ema_b[i] = s * g_ema_b[i] + (1.f - s) * b;
    }

    const float level_pre = channel_max3(g_ema_r[i], g_ema_g[i], g_ema_b[i]);
    float or_ = g_ema_r[i];
    float og = g_ema_g[i];
    float ob = g_ema_b[i];
    unsigned char out_rgb[3];
    const bool on = seg_finish(i, r, g, b, or_, og, ob, out_rgb);
    levels[i] = on ? level_pre : 0.f;
    snprintf(colors[i], sizeof(colors[i]), "%02x%02x%02x", out_rgb[0],
             out_rgb[1], out_rgb[2]);
  }
  g_ema_inited = true;
  diag_maybe_log();

  const unsigned brt = frame_brightness(g_region_brightness.load(), levels);
  const unsigned frame_id = (unsigned)frame_index & 0xFFFFu;
  if (!build_rgb_pc_frame(frame_id, brt, colors, 0, out_frame, out_cap))
    return DxgiErr::AcquireFailed;
  return DxgiErr::Ok;
}

static DxgiErr produce_colors(int frame_index, char *out_frame,
                              size_t out_cap) {
  const SyncPath path = g_sync_path.load();
  if (path == SyncPath::Region)
    return produce_colors_region(frame_index, out_frame, out_cap);
  return produce_colors_map(frame_index, out_frame, out_cap);
}

// 须持 g_engine_mu；join worker
static void stop_worker_locked() {
  g_running.store(false);
  if (g_worker.joinable())
    g_worker.join();
  g_ema_inited = false;
  reset_seg_gates();
}

// 为什么：整段 Sleep(2000) 会让 engine_stop 的 join 卡死；50ms 切片才能看见 g_running
static void sleep_while_running(DWORD ms) {
  const DWORD slice = 50;
  const DWORD start = GetTickCount();
  while (g_running.load()) {
    const DWORD elapsed = GetTickCount() - start;
    if (elapsed >= ms)
      break;
    DWORD left = ms - elapsed;
    if (left > slice)
      left = slice;
    Sleep(left);
  }
}

struct MmTimer1ms {
  MmTimer1ms() { timeBeginPeriod(1); }
  ~MmTimer1ms() { timeEndPeriod(1); }
};

// 为什么：在发帧前用 15ms 切片睡掉等待窗口，既保证 engine_stop 迅速响应，
// 又把抓屏采样贴近 60ms 发帧时刻（减少帧陈旧度）。
static void sleep_until_qpc_while_running(LONGLONG target_qpc, LONGLONG freq) {
  while (g_running.load()) {
    const LONGLONG now = serial_qpc_now();
    if (now >= target_qpc)
      break;
    const double remain_ms = (double)(target_qpc - now) * 1000.0 / (double)freq;
    if (remain_ms >= 2.0) {
      DWORD chunk = (DWORD)(remain_ms - 1.0);
      if (chunk > 15)
        chunk = 15;
      Sleep(chunk);
    } else {
      Sleep(0);
    }
  }
}

void frame_loop(HANDLE h) {
  const MmTimer1ms timer_1ms;
  const LONGLONG freq = serial_qpc_freq();
  double est_produce_ms = 4.0;
  int i = 0;
  int recover_fails = 0;
  DWORD last_recover_log = 0;
  while (g_running.load()) {
    const LONGLONG next_tx = serial_next_frame_qpc(h);
    if (next_tx > 0) {
      const LONGLONG lead_ticks =
          (LONGLONG)((est_produce_ms + 1.0) * (double)freq / 1000.0);
      sleep_until_qpc_while_running(next_tx - lead_ticks, freq);
    }
    if (!g_running.load())
      break;

    const LONGLONG t_prod0 = serial_qpc_now();
    char frame_buf[128];
    DxgiErr e = produce_colors(i, frame_buf, sizeof(frame_buf));
    const double produce_ms =
        (double)(serial_qpc_now() - t_prod0) * 1000.0 / (double)freq;

    // DuplicateFailed：recover 拆掉后 init 失败，指针已空，须继续试再建
    if (e == DxgiErr::AccessLost || e == DxgiErr::DuplicateFailed) {
      // 为什么：ACCESS_LOST 后死指针仍非空，必须 recover 而非 ensure
      const DWORD now = GetTickCount();
      if (now - last_recover_log >= 2000) {
        printf("frame_loop: DXGI access lost, recovering\n");
        last_recover_log = now;
      }
      if (engine_recover_dxgi()) {
        recover_fails = 0;
        continue;
      }
      ++recover_fails;
      // 首败已立刻试过；之后 200ms 起，连续失败拉长，上限 2s
      DWORD sleep_ms = 200u * (DWORD)recover_fails;
      if (sleep_ms > 2000)
        sleep_ms = 2000;
      sleep_while_running(sleep_ms);
      continue;
    }
    if (e != DxgiErr::Ok) {
      sleep_while_running(2);
      continue;
    }
    if (produce_ms < 25.0) {
      double clamped = produce_ms;
      if (clamped < 1.0)
        clamped = 1.0;
      est_produce_ms = 0.3 * clamped + 0.7 * est_produce_ms;
    }
    // 为什么：produce 可能很慢；写出前再看一次，避免停机后又发一帧把灯点亮
    if (!g_running.load())
      break;
    if (!send_one_frame(h, frame_buf, (DWORD)strlen(frame_buf)))
      break;
    i++;
  }
  g_running.store(false);
}

bool engine_ensure_dxgi() {
  if (dxgi_is_ready())
    return true;
  DxgiErr e = dxgi_init();
  if (e != DxgiErr::Ok) {
    printf("engine_ensure_dxgi failed: %d\n", (int)e);
    return false;
  }
  printf("engine_ensure_dxgi: re-inited\n");
  return true;
}

bool engine_recover_dxgi() {
  // 为什么：ACCESS_LOST 后指针仍非空，ensure 会误判 ready；必须先拆再建
  dxgi_shutdown();
  DxgiErr e = dxgi_init();
  if (e != DxgiErr::Ok) {
    printf("engine_recover_dxgi failed: %d\n", (int)e);
    return false;
  }
  printf("engine_recover_dxgi: ok\n");
  return true;
}

static void engine_start_path(HANDLE h, SyncPath path) {
  std::lock_guard<std::mutex> lock(g_engine_mu);
  // 同路径已在跑：幂等（不新建线程）。关进程中即使同路径也要 join 掉。
  if (g_running.load() && g_sync_path.load() == path &&
      !helper_is_shutting_down())
    return;
  stop_worker_locked();
  if (helper_is_shutting_down())
    return;
  if (!dxgi_is_ready()) {
    DxgiErr e = dxgi_init();
    if (e != DxgiErr::Ok) {
      printf("engine_start_path: dxgi_init failed: %d\n", (int)e);
      return;
    }
  }
  g_sync_path.store(path);
  g_ema_inited = false;
  reset_seg_gates();
  letterbox_reset();
  subtitle_reset();
  g_running.store(true);
  g_worker = std::thread(frame_loop, h);
}

void engine_start(HANDLE h) { engine_start_path(h, SyncPath::Map); }

void engine_start_region(HANDLE h) { engine_start_path(h, SyncPath::Region); }

void engine_request_stop() { g_running.store(false); }

void engine_stop() {
  std::lock_guard<std::mutex> lock(g_engine_mu);
  stop_worker_locked();
}

void engine_stop_and_release_dxgi() {
  std::lock_guard<std::mutex> lock(g_engine_mu);
  stop_worker_locked();
  dxgi_shutdown();
}

DxgiErr engine_switch_capture_output(const char *name) {
  std::lock_guard<std::mutex> lock(g_engine_mu);
  stop_worker_locked();

  // 为什么：停发帧与拆/建 DXGI 同一把锁，避免中间被 start 插队
  dxgi_set_capture_output(name ? name : "auto");
  dxgi_shutdown();
  DxgiErr e = dxgi_init();
  if (e != DxgiErr::Ok) {
    printf("engine_switch_capture_output: init failed %d, retry auto\n",
           (int)e);
    dxgi_set_capture_output("auto");
    dxgi_shutdown();
    e = dxgi_init();
  }
  return e;
}
