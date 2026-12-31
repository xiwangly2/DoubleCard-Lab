/**
 * @file board.h
 * @brief 板级引脚与模组端口描述（ESP32-C3 + ML307R/ML307A）。
 *
 * 所有与硬件相关的引脚编号集中在此；运行时按 slot 取端口见 modem_port.h。
 *
 * 控制台必须使用芯片内置 USB-Serial/JTAG（GPIO18/19），**不再保留 UART0 给日志**：
 * 双卡方案里 UART0 要留给 SIM1 的模组；at_client 里有编译期 guard 防止改回 UART 控制台。
 */
#pragma once

#include "sdkconfig.h"

/* 模组实例数上限（编译期）：单卡 1 / 双卡 2。放在 board 层，config 等 core 组件
 * 也能按槽定义数组（SIM PIN），不必反向依赖 modem 组件。 */
#if CONFIG_SMSF_BOARD_DUAL_ML307A
#define MODEM_SLOT_MAX 2
#else
#define MODEM_SLOT_MAX 1
#endif

#if CONFIG_SMSF_BOARD_DUAL_ML307A
/* ---- 双卡板（2 × ML307A）：CONFIG_SMSF_BOARD_DUAL_ML307A=y 时启用 ---- */
#define BOARD_MODEM_COUNT 2

/* SIM1：UART0 + GPIO matrix（双卡板厂商接线） */
#define BOARD_SIM1_UART_NUM 0
#define BOARD_SIM1_TX_GPIO 6
#define BOARD_SIM1_RX_GPIO 7
#define BOARD_SIM1_EN_GPIO 10
#define BOARD_SIM1_EN_ON 1
#define BOARD_SIM1_BAUD 115200

/* SIM2：UART1（上游单卡板的引脚） */
#define BOARD_SIM2_UART_NUM 1
#define BOARD_SIM2_TX_GPIO 3
#define BOARD_SIM2_RX_GPIO 4
#define BOARD_SIM2_EN_GPIO 5
#define BOARD_SIM2_EN_ON 1
#define BOARD_SIM2_BAUD 115200

/* 旧固件在双卡板上实际驱动的是 SIM2（GPIO3/4/5），兼容别名指向它 */
#define BOARD_MODEM_UART_NUM BOARD_SIM2_UART_NUM
#define BOARD_MODEM_TX_GPIO BOARD_SIM2_TX_GPIO
#define BOARD_MODEM_RX_GPIO BOARD_SIM2_RX_GPIO
#define BOARD_MODEM_EN_GPIO BOARD_SIM2_EN_GPIO
#define BOARD_MODEM_EN_ON BOARD_SIM2_EN_ON
#define BOARD_MODEM_EN_OFF (!BOARD_MODEM_EN_ON)
#define BOARD_MODEM_BAUD BOARD_SIM2_BAUD
#else
/* ---- 单卡板（默认，与上游行为一致）---- */
#define BOARD_MODEM_COUNT 1

#define BOARD_SIM1_UART_NUM 1 /* UART1；控制台走 USB-Serial/JTAG，不占 UART */
#define BOARD_SIM1_TX_GPIO 3  /* ESP32 TX -> 模组 RX */
#define BOARD_SIM1_RX_GPIO 4  /* ESP32 RX <- 模组 TX */
#define BOARD_SIM1_EN_GPIO 5
#define BOARD_SIM1_EN_ON 1
#define BOARD_SIM1_BAUD 115200

/* 兼容别名（旧代码/文档引用） */
#define BOARD_MODEM_UART_NUM BOARD_SIM1_UART_NUM
#define BOARD_MODEM_TX_GPIO BOARD_SIM1_TX_GPIO
#define BOARD_MODEM_RX_GPIO BOARD_SIM1_RX_GPIO
#define BOARD_MODEM_EN_GPIO BOARD_SIM1_EN_GPIO
#define BOARD_MODEM_EN_ON BOARD_SIM1_EN_ON
#define BOARD_MODEM_EN_OFF (!BOARD_MODEM_EN_ON)
#define BOARD_MODEM_BAUD BOARD_SIM1_BAUD
#endif

/* ---- 板载 LED（低电平点亮）---- */
#define BOARD_LED_GPIO 8
#define BOARD_LED_ON 0
#define BOARD_LED_OFF 1
