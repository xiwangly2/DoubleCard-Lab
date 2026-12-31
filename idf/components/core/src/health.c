#include "core/health.h"

#include "sdkconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/log.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#define HEALTH_NS "sms_state"
#define HEALTH_BOOT_KEY "bootCount"
#define HEALTH_LOG_PERIOD_US (30LL * 60LL * 1000000LL)
#define HEALTH_TASK_LOG_MAX 160

/* 已知的任务名（FreeRTOS 名称上限 16 字符）：顺序即 JSON/日志输出顺序。
 * 单卡 profile 中 at_rd1/modem1/netmon1 不存在，快照时自然跳过。 */
static const char *const s_task_names[] = {
    "at_rd0", "at_rd1", "modem0", "modem1", "netmon0",
    "netmon1", "httpd", "notify", "forwarder", "main",
};

static portMUX_TYPE s_inbound_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_received[2][2];

void health_note_inbound(int slot, bool call)
{
    if (slot < 0 || slot >= 2) return;
    portENTER_CRITICAL(&s_inbound_lock);
    ++s_received[slot][call ? 1 : 0];
    portEXIT_CRITICAL(&s_inbound_lock);
}

void health_inbound(int slot, uint32_t *sms, uint32_t *calls)
{
    portENTER_CRITICAL(&s_inbound_lock);
    *sms = slot >= 0 && slot < 2 ? s_received[slot][0] : 0;
    *calls = slot >= 0 && slot < 2 ? s_received[slot][1] : 0;
    portEXIT_CRITICAL(&s_inbound_lock);
}

static uint32_t s_boot_count;
static int64_t s_next_log_us;
static bool s_inited;

void health_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;

    uint32_t count = 0;
    nvs_handle_t h;
    esp_err_t err = nvs_open(HEALTH_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        (void)nvs_get_u32(h, HEALTH_BOOT_KEY, &count);
        count = (count == UINT32_MAX) ? 1 : count + 1; /* 每次启动 +1，避开 0 */
        esp_err_t werr = nvs_set_u32(h, HEALTH_BOOT_KEY, count);
        if (werr == ESP_OK) {
            werr = nvs_commit(h);
        }
        if (werr != ESP_OK) {
            log_line("[HEALTH] boot_count 写入 NVS 失败：%s", esp_err_to_name(werr));
        }
        nvs_close(h);
    } else {
        count = 1;
        log_line("[HEALTH] boot_count 打开 NVS 失败：%s（本次仅 RAM 计数）",
                 esp_err_to_name(err));
    }
    s_boot_count = count;
    s_next_log_us = esp_timer_get_time() + HEALTH_LOG_PERIOD_US;
}

uint32_t health_boot_count(void)
{
    return s_boot_count;
}

const char *health_version(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    return (desc && desc->version[0]) ? desc->version : "unknown";
}

const char *health_profile_name(void)
{
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    return "dual";
#else
    return "single";
#endif
}

const char *health_reset_reason_text(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    case ESP_RST_EFUSE: return "efuse";
    case ESP_RST_PWR_GLITCH: return "pwr_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    case ESP_RST_UNKNOWN:
    default: return "unknown";
    }
}

int health_task_snapshot(health_task_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    UBaseType_t total = uxTaskGetNumberOfTasks();
    if (total == 0) {
        return 0;
    }
    TaskStatus_t *tasks = malloc((size_t)total * sizeof(*tasks));
    if (!tasks) {
        return 0;
    }
    UBaseType_t got = uxTaskGetSystemState(tasks, total, NULL);
    int n = 0;
    const int wanted = (int)(sizeof(s_task_names) / sizeof(s_task_names[0]));
    for (int w = 0; w < wanted && n < max; w++) {
        for (UBaseType_t i = 0; i < got; i++) {
            if (strcmp(tasks[i].pcTaskName, s_task_names[w]) == 0) {
                out[n].name = s_task_names[w];
                out[n].high_water_words = (uint32_t)tasks[i].usStackHighWaterMark;
                n++;
                break; /* 同名任务只取第一个 */
            }
        }
    }
    free(tasks);
    return n;
}

static void format_tasks(char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    health_task_t tasks[HEALTH_TASK_MAX];
    int n = health_task_snapshot(tasks, HEALTH_TASK_MAX);
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        int wrote = snprintf(out + used, cap - used, " %s=%u", tasks[i].name,
                             (unsigned)tasks[i].high_water_words);
        if (wrote < 0 || (size_t)wrote >= cap - used) {
            break;
        }
        used += (size_t)wrote;
    }
}

void health_tick(void)
{
    if (!s_inited) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now < s_next_log_us) {
        return;
    }
    s_next_log_us += HEALTH_LOG_PERIOD_US;
    if (s_next_log_us <= now) {
        /* 设备曾经卡住/日志调用错过多个周期：不要补打一串，直接从当前时间重新计时 */
        s_next_log_us = now + HEALTH_LOG_PERIOD_US;
    }

    char tasks[HEALTH_TASK_LOG_MAX];
    format_tasks(tasks, sizeof(tasks));
    log_line("[HEALTH] heap free=%u min=%u largest=%u |%s",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), tasks);
}
