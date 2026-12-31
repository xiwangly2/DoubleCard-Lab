/**
 * @file modem_port.h
 * @brief 模组端口表：每个 slot 的 UART / 引脚 / 波特率。
 *
 * 单卡 profile（默认）1 项：UART1 / TX3 / RX4 / EN5，与上游单卡板一致；
 * 双卡 profile（CONFIG_SMSF_BOARD_DUAL_ML307A）2 项：SIM1 走 UART0/6/7/EN10，
 * SIM2 走 UART1/3/4/EN5。双卡接线/电平仍需真机验证。
 */
#pragma once

#include <stdint.h>

#include "driver/uart.h"

typedef struct modem_port {
    uint8_t slot;          /* 0/1，内部下标 */
    const char *name;      /* "SIM1"/"SIM2"，仅日志/调试用 */
    uart_port_t uart;      /* UART_NUM_0 / UART_NUM_1 */
    int tx_gpio;           /* ESP32 TX -> 模组 RX */
    int rx_gpio;           /* ESP32 RX <- 模组 TX */
    int en_gpio;           /* -1 表示该端口没有 EN 电源控制 */
    int en_on_level;       /* EN 拉到此电平为「上电」 */
    uint32_t baud;         /* 115200 */
} modem_port_t;

/** 端口数量（等于 BOARD_MODEM_COUNT，单卡 profile 为 1）。 */
int modem_port_count(void);

/** 取端口描述；slot 越界返回 NULL。 */
const modem_port_t *modem_port_get(int slot);
