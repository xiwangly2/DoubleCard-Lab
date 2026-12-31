/**
 * @file modem_log.h
 * @brief modem 组件内部日志宏：双卡 profile 自动加 `[S1]`/`[S2]` 前缀。
 *
 * 单卡 profile 展开后就是原来的 `log_line(...)`，日志逐字节不变；
 * 双卡 profile 在行首加 `[S<slot+1>] `，便于区分两条 UART/两套 worker 的输出。
 * 前缀会占用 LOG_LINE_MAX 的宽度（与原来一样按整行截断）。
 */
#pragma once

#include "core/log.h"
#include "sdkconfig.h"

#if CONFIG_SMSF_BOARD_DUAL_ML307A
#define MODEM_LOG_LINE(slot, fmt, ...) log_line("[S%d] " fmt, (slot) + 1, ##__VA_ARGS__)
#else
#define MODEM_LOG_LINE(slot, fmt, ...) log_line(fmt, ##__VA_ARGS__)
#endif
