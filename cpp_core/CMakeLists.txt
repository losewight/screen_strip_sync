# 1. 指定 CMake 的最低版本要求，防止因为语法差异导致构建失败
cmake_minimum_required(VERSION 3.10)

project(ScreenStripSyncCore)

# 供 clangd / IDE：尽量导出编译数据库（VS 生成器偶发无效时靠 cpp_core/.clangd）
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 源码按职责分子目录；废案 / backup 不编入。
# WIN32 = /SUBSYSTEM:WINDOWS，托盘常驻不能挂黑控制台
add_executable(helper WIN32
  app/helper_main.cpp
  app/app_paths.cpp
  app/helper_log.cpp
  app/helper_lifecycle.cpp
  app/monitor_power_state.cpp
  config/config_store.cpp
  config/config_apply.cpp
  config/config_persist.cpp
  config/config_json.cpp
  config/autostart.cpp
  engine/serial_port.cpp
  engine/engine_params.cpp
  engine/engine_serial.cpp
  engine/engine_frame.cpp
  engine/engine_intent.cpp
  engine/wall_comp.cpp
  engine/seg_gate.cpp
  engine/rgb_frame_builder.cpp
  ipc/ipc_loop.cpp
  ipc/ipc_push.cpp
  ipc/ipc_dispatch.cpp
  ipc/ipc_dispatch_set.cpp
  ipc/ipc_dispatch_capture.cpp
  capture/dxgi_capture.cpp
  capture/dxgi_output.cpp
  capture/dxgi_map_sample.cpp
  capture/dxgi_region.cpp
  capture/letterbox_detect.cpp
  capture/subtitle_detect.cpp
  capture/hdr_convert.cpp
  shell/tray_icon.cpp
  shell/monitor_watch.cpp
  shell/ui_launcher.cpp
  shell/helper.rc
)

# 为什么：各模块互引用仍写 "foo.h"，不强制 ../engine/... 相对路径
target_include_directories(helper PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/app
  ${CMAKE_CURRENT_SOURCE_DIR}/config
  ${CMAKE_CURRENT_SOURCE_DIR}/engine
  ${CMAKE_CURRENT_SOURCE_DIR}/capture
  ${CMAKE_CURRENT_SOURCE_DIR}/ipc
  ${CMAKE_CURRENT_SOURCE_DIR}/shell
)

target_link_libraries(helper PRIVATE kernel32 user32 shell32 ole32 uuid comctl32 advapi32 ws2_32 d3d11 dxgi dxva2 cfgmgr32)

# 为什么：GUI 子系统下原生 printf 无控制台；/FI 宏转到 g_helper_log
# /utf-8：源文件与执行字符集均按 UTF-8，消掉中文注释触发的 C4819（代码页 936）
target_compile_options(helper PRIVATE
  "/FI${CMAKE_CURRENT_SOURCE_DIR}/app/helper_log.h"
  /utf-8
)

# D1 暗门离线回放（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/seg_gate_test/seg_gate_test.cpp")
  add_executable(seg_gate_test
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/seg_gate_test/seg_gate_test.cpp
    engine/seg_gate.cpp
  )
  target_include_directories(seg_gate_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/engine
  )
  target_compile_options(seg_gate_test PRIVATE /utf-8)
endif()

# 组帧逻辑与多米数 Step 离线断言测试（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/rgb_frame_test/rgb_frame_test.cpp")
  add_executable(rgb_frame_test
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/rgb_frame_test/rgb_frame_test.cpp
    engine/rgb_frame_builder.cpp
  )
  target_include_directories(rgb_frame_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/engine
  )
  target_compile_options(rgb_frame_test PRIVATE /utf-8)
endif()


# 慢变黑极光色诊断（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/fade_aurora_diag/fade_aurora_diag.cpp")
  add_executable(fade_aurora_diag
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/fade_aurora_diag/fade_aurora_diag.cpp
    engine/seg_gate.cpp
  )
  target_include_directories(fade_aurora_diag PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/engine
  )
  target_compile_options(fade_aurora_diag PRIVATE /utf-8)
endif()

# E1：HDR half→sRGB8 离线断言（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/hdr_convert_test/hdr_convert_test.cpp")
  add_executable(hdr_convert_test
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/hdr_convert_test/hdr_convert_test.cpp
    capture/hdr_convert.cpp
  )
  target_include_directories(hdr_convert_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/capture
  )
  target_compile_options(hdr_convert_test PRIVATE /utf-8)
endif()

# 墙色补偿离线断言测试（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/wall_comp_test/wall_comp_test.cpp")
  add_executable(wall_comp_test
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/wall_comp_test/wall_comp_test.cpp
    engine/wall_comp.cpp
  )
  target_include_directories(wall_comp_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/engine
  )
  target_compile_options(wall_comp_test PRIVATE /utf-8)
endif()

# 端到端流水线离线断言测试（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/pipeline_test/pipeline_test.cpp")
  add_executable(pipeline_test
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/pipeline_test/pipeline_test.cpp
    engine/seg_gate.cpp
    engine/wall_comp.cpp
  )
  target_include_directories(pipeline_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/engine
  )
  target_compile_options(pipeline_test PRIVATE /utf-8)
endif()

# 显示器电源融合状态机离线断言测试（控制台；不编入 helper；仅本地存在 experiments 时配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../experiments/monitor_power_test/monitor_power_test.cpp")
  add_executable(monitor_power_test
    ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/monitor_power_test/monitor_power_test.cpp
    app/monitor_power_state.cpp
  )
  target_include_directories(monitor_power_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/app
  )
  target_compile_options(monitor_power_test PRIVATE /utf-8)
endif()

# experiments/frame_interval_limit：极限帧间隔摸底（控制台，不编入 helper）
# add_executable(interval_limit_test
#   ${CMAKE_CURRENT_SOURCE_DIR}/../experiments/frame_interval_limit/interval_limit_test.cpp
#   engine/serial_port.cpp
# )
# target_include_directories(interval_limit_test PRIVATE
#   ${CMAKE_CURRENT_SOURCE_DIR}/engine
# )
# target_link_libraries(interval_limit_test PRIVATE kernel32 winmm)
# target_compile_options(interval_limit_test PRIVATE /utf-8)


