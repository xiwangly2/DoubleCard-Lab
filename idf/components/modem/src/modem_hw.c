#include "modem/modem_hw.h"

#include "core/board.h"
#include "core/log.h"
#include "modem/modem_log.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static bool port_has_en(const modem_port_t *port)
{
    return port && port->en_gpio >= 0;
}

void modem_hw_init(const modem_port_t *port)
{
    if (port_has_en(port)) {
        gpio_config_t en = {
            .pin_bit_mask = 1ULL << port->en_gpio,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&en);
    } else {
        MODEM_LOG_LINE(port ? port->slot : 0, "端口 %s 没有配置 EN 引脚，跳过电源控制初始化",
                 port && port->name ? port->name : "?");
    }

    gpio_config_t led = {
        .pin_bit_mask = 1ULL << BOARD_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&led);
    led_set(false);
}

void modem_power_off(const modem_port_t *port)
{
    if (port_has_en(port)) {
        gpio_set_level(port->en_gpio, !port->en_on_level);
    }
}

void modem_power_on(const modem_port_t *port)
{
    if (port_has_en(port)) {
        gpio_set_level(port->en_gpio, port->en_on_level);
    }
}

void modem_power_cycle(const modem_port_t *port)
{
    if (!port_has_en(port)) {
        MODEM_LOG_LINE(port ? port->slot : 0, "端口 %s 没有 EN 控制，无法执行断电重启",
                 port && port->name ? port->name : "?");
        return;
    }
    MODEM_LOG_LINE(port ? port->slot : 0, "EN 拉低：关闭模组");
    modem_power_off(port);
    vTaskDelay(pdMS_TO_TICKS(1200));
    /* 双卡上电错峰（方案 §3.10）：slot1 在 EN 拉高前多等 1.5 秒，避免两颗
     * Cat.1 模组同时启动/搜网的电流峰值叠加拉垮 5V 轨。单卡 profile 只有
     * slot0，不会走到这里。 */
    if (port->slot > 0) {
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    MODEM_LOG_LINE(port ? port->slot : 0, "EN 拉高：开启模组");
    modem_power_on(port);
    /* 启动等待交给 modem.c 的 power_cycle_and_wait()：释放 EN 后先探活确认
     * EN 真的断过电，再以轮询方式等 AT 就绪（总预算仍为约 6 秒）。
     * 依据：verify-report-20261224 §2.2 #3。 */
}

static portMUX_TYPE s_led_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_led_off_mask;

void led_set(bool on)
{
    gpio_set_level(BOARD_LED_GPIO, on ? BOARD_LED_ON : BOARD_LED_OFF);
}

void led_set_slot(int slot, bool on)
{
    if (slot < 0 || slot >= 32) {
        return;
    }
    const uint32_t bit = (uint32_t)1u << slot;
    bool any_off;
    taskENTER_CRITICAL(&s_led_mux);
    if (on) {
        s_led_off_mask |= bit;
    } else {
        s_led_off_mask &= ~bit;
    }
    any_off = s_led_off_mask != 0;
    taskEXIT_CRITICAL(&s_led_mux);
    led_set(any_off);
}

void led_blink(uint32_t gap_ms)
{
    led_set(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    bool any_off = false;
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    /* 双卡：闪烁结束后恢复“任一张卡离线”的汇总状态；
     * 单卡保持旧行为（闪完熄灭，随后由 netmon/初始化重新设置）。 */
    taskENTER_CRITICAL(&s_led_mux);
    any_off = s_led_off_mask != 0;
    taskEXIT_CRITICAL(&s_led_mux);
#endif
    led_set(any_off);
    vTaskDelay(pdMS_TO_TICKS(gap_ms));
}
