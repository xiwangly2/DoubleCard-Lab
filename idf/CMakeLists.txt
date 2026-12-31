cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 固定长度缓冲区上的 snprintf 截断是有意为之（配置/日志字段限长），
# 这类告警在 -Werror 下会阻断构建，这里显式关闭。
add_compile_options(-Wno-format-truncation)

# 固件版本号 = 构建时间（UTC），格式 YYYYMMDD.HHMM。
# 定宽纯数字，字典序即时间序，OTA 页面和 manifest 直接按字符串比较。
# CI 会用环境变量 PROJECT_VER 覆盖，保证"发布版本号 = CI 构建时间"。
# 注意 CMake 的 DEFINED 只看缓存/普通变量，不看环境变量，这里要显式读 $ENV{PROJECT_VER}。
if(NOT DEFINED PROJECT_VER OR PROJECT_VER STREQUAL "")
  if(DEFINED ENV{PROJECT_VER} AND NOT "$ENV{PROJECT_VER}" STREQUAL "")
    set(PROJECT_VER "$ENV{PROJECT_VER}")
  else()
    string(TIMESTAMP PROJECT_VER "%Y%m%d.%H%M" UTC)
  endif()
endif()
# 仅接收这个系列的双卡 OTA，避免误装单卡或其它分支。
if(NOT PROJECT_VER MATCHES "^[0-9]+[.][0-9]+$")
  message(FATAL_ERROR "DoubleCard Lab expects a timestamp version (YYYYMMDD.HHMM)")
endif()
set(PROJECT_VER "${PROJECT_VER}-dc2")
message(STATUS "固件版本号: ${PROJECT_VER}")

project(sms_forwarder)
