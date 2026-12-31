/**
 * @file modem_hw.h
 * @brief 模组电源（EN 引脚）与板载 LED 控制。
 *
 * EN 引脚与极性来自每 slot 的端口描述（modem_port.h），不再直接读 BOARD_MODEM_*。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "modem/modem_port.h"

void modem_hw_init(const modem_port_t *port);

/** 断电（EN 拉到 en_on_level 的反电平）。 */
void modem_power_off(const modem_port_t *port);
/** 上电（EN 拉到 en_on_level）。 */
void modem_power_on(const modem_port_t *port);
/**
 * 断电 1.2s 再上电（不在这里等待启动完成）。
 * 释放 EN 后的 AT 探活与就绪轮询由 modem.c 的 power_cycle_and_wait() 负责。
 */
void modem_power_cycle(const modem_port_t *port);

void led_set(bool on);
/** 按 slot 汇总的“异常”灯：任一张卡离线就点亮，全部恢复才熄灭。
 *  单卡与 led_set() 等价；双卡避免一张卡恢复时把另一张卡的告警灯清掉。 */
void led_set_slot(int slot, bool on);
void led_blink(uint32_t gap_ms);
