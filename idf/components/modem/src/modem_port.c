#include "modem/modem_port.h"

#include "core/board.h"

/* 端口表与板级宏一一对应；引脚只在 board.h 定义，避免散落。
 * 单卡 profile 1 项（UART1/3/4/5），双卡 profile 2 项（UART0/6/7/10 + UART1/3/4/5）。 */
static const modem_port_t s_ports[BOARD_MODEM_COUNT] = {
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    {
        .slot = 0,
        .name = "SIM1",
        .uart = UART_NUM_0,
        .tx_gpio = BOARD_SIM1_TX_GPIO,
        .rx_gpio = BOARD_SIM1_RX_GPIO,
        .en_gpio = BOARD_SIM1_EN_GPIO,
        .en_on_level = BOARD_SIM1_EN_ON,
        .baud = BOARD_SIM1_BAUD,
    },
    {
        .slot = 1,
        .name = "SIM2",
        .uart = UART_NUM_1,
        .tx_gpio = BOARD_SIM2_TX_GPIO,
        .rx_gpio = BOARD_SIM2_RX_GPIO,
        .en_gpio = BOARD_SIM2_EN_GPIO,
        .en_on_level = BOARD_SIM2_EN_ON,
        .baud = BOARD_SIM2_BAUD,
    },
#else
    {
        .slot = 0,
        .name = "SIM1",
        .uart = UART_NUM_1,
        .tx_gpio = BOARD_SIM1_TX_GPIO,
        .rx_gpio = BOARD_SIM1_RX_GPIO,
        .en_gpio = BOARD_SIM1_EN_GPIO,
        .en_on_level = BOARD_SIM1_EN_ON,
        .baud = BOARD_SIM1_BAUD,
    },
#endif
};

int modem_port_count(void)
{
    return BOARD_MODEM_COUNT;
}

const modem_port_t *modem_port_get(int slot)
{
    if (slot < 0 || slot >= BOARD_MODEM_COUNT) {
        return NULL;
    }
    return &s_ports[slot];
}
