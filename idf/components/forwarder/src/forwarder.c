#include "forwarder/forwarder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/log.h"
#include "core/health.h"
#include "core/util.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "modem/modem.h"
#include "modem/sms_assembler.h"
#include "notify/notify.h"
#include "sdkconfig.h"

#define FWD_QUEUE_DEPTH 4
#define FWD_CALL_QUEUE_DEPTH 2
#define FWD_TEXT_MAX SMS_RECORD_CAP
#define FWD_SENDER_MAX 40
#define FWD_TIME_MAX 32
#define FWD_CALL_NUMBER_MAX 33 /* 32 字节号码 + 结束符（与 AT_CALL_NUMBER_MAX 对齐） */

typedef struct {
    uint8_t slot; /* 来源卡（P1b 起通知/推送按卡区分） */
    char sender[FWD_SENDER_MAX];
    char timestamp[FWD_TIME_MAX];
    char text[FWD_TEXT_MAX];
} sms_event_t;

/* P8 来电事件：很小，直接按值入队（队列深度 2，约 80 字节堆），不阻塞 URC 回调 */
typedef struct {
    uint8_t slot;
    char number[FWD_CALL_NUMBER_MAX];
} call_event_t;

static QueueHandle_t s_queue;
static QueueHandle_t s_call_queue;

static void handle_admin_command(int slot, const char *sender, const char *text)
{
    (void)sender;
    char cmd[FWD_TEXT_MAX];
    snprintf(cmd, sizeof(cmd), "%s", text);
    util_trim(cmd);
    log_line("处理管理员命令: %s", cmd);
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    log_line("管理员命令将在卡%d上执行（来源卡）", slot + 1);
#endif

    if (util_starts_with(cmd, "SMS:")) {
        char *first = strchr(cmd, ':');
        char *second = first ? strchr(first + 1, ':') : NULL;
        if (!second) {
            log_line("SMS 命令格式错误，应为 SMS:号码:内容");
            notify_email(slot, "命令执行失败", "SMS 命令格式错误，正确格式: SMS:号码:内容");
            return;
        }
        *second = '\0';
        char *phone = first + 1;
        char *content = second + 1;
        util_trim(phone);
        util_trim(content);

        if (!phone[0] || !content[0]) {
            log_line("SMS 命令参数为空");
            notify_email(slot, "命令执行失败", "号码或内容为空");
            return;
        }

        log_line("目标号码: %s", phone);
        log_line("短信内容: %s", content);
        bool ok = modem_send_sms(slot, phone, content, 30000);

        char body[768];
        snprintf(body, sizeof(body),
                 "管理员命令执行结果:\n命令: %.160s\n目标号码: %.32s\n短信内容: %.400s\n执行结果: %s",
                 cmd, phone, content, ok ? "成功" : "失败");
        notify_email(slot, ok ? "短信发送成功" : "短信发送失败", body);
        return;
    }

    if (util_equals_ci(cmd, "RESET")) {
#if CONFIG_SMSF_BOARD_DUAL_ML307A
        /* 双卡：先逐张硬复位（EN 序列 + AT 探活 + CFUN=1,1 兜底），再通知并整机重启。
         * 单卡保持原顺序/原文案（见 #else），避免行为与通知文案变化。 */
        const int slots = modem_slot_count();
        log_line("执行 RESET 命令：依次复位 %d 张卡后重启整机", slots);
        bool reset_ok[MODEM_SLOT_MAX] = {false};
        for (int i = 0; i < slots && i < MODEM_SLOT_MAX; i++) {
            log_line("RESET：正在复位卡%d（EN 序列 + CFUN=1,1 兜底）...", i + 1);
            reset_ok[i] = modem_hard_reset(i, 60000);
            log_line("RESET：卡%d 复位%s", i + 1,
                     reset_ok[i] ? "完成" : "超时/失败，继续下一张");
        }
        char body[384];
        int n = snprintf(body, sizeof(body), "收到 RESET 命令，已依次复位 %d 张卡：", slots);
        for (int i = 0; i < slots && i < MODEM_SLOT_MAX && n > 0 && (size_t)n < sizeof(body); i++) {
            n += snprintf(body + n, sizeof(body) - (size_t)n, "\n卡%d：%s", i + 1,
                          reset_ok[i] ? "复位完成" : "复位超时/失败");
        }
        if (n > 0 && (size_t)n < sizeof(body)) {
            bool all_ok = true;
            for (int i = 0; i < slots && i < MODEM_SLOT_MAX; i++) {
                all_ok = all_ok && reset_ok[i];
            }
            const char *tail = slots > 1
                ? (all_ok ? "\n两张卡已复位后重启..." : "\n复位流程已执行（有卡超时/失败），设备即将重启...")
                : "\n模组已复位，设备即将重启...";
            snprintf(body + n, sizeof(body) - (size_t)n, "%s", tail);
        }
        notify_email(slot, "重启命令已执行", body);
        notify_drain(15000);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
#else
        log_line("执行 RESET 命令，重启模组与整机");
        notify_email(slot, "重启命令已执行", "收到 RESET 命令，设备即将重启...");
        notify_drain(15000);
        modem_hard_reset(slot, 60000);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
#endif
    }

    log_line("未知命令: %s", cmd);
}

static void handle_call_event(const call_event_t *cev)
{
    log_line("=== 处理来电（卡%d）===", cev->slot + 1);
    health_note_inbound(cev->slot, true);
    if (!config_call_notify_enabled(cev->slot)) {
        log_line("卡%d 来电通知已关闭，忽略", cev->slot + 1);
        return;
    }
    /* 与短信共用现有黑名单匹配（含 +86 前缀规则）；命中只记日志不推送 */
    if (config_sender_blocked(cev->slot, cev->number)) {
        log_line("主叫号码在卡%d 黑名单中，忽略来电通知", cev->slot + 1);
        return;
    }
    notify_call(cev->slot, cev->number);
}

static void forwarder_task(void *arg)
{
    (void)arg;
    while (1) {
        /* 来电事件优先处理；100ms 轮询间隔换来不额外建任务/不增大栈 */
        call_event_t cev;
        if (s_call_queue && xQueueReceive(s_call_queue, &cev, 0) == pdTRUE) {
            handle_call_event(&cev);
            continue;
        }
        sms_event_t *ev = NULL;
        if (xQueueReceive(s_queue, &ev, pdMS_TO_TICKS(100)) != pdTRUE || !ev) {
            continue;
        }
        health_note_inbound(ev->slot, false);
        log_line("=== 处理短信（卡%d）===", ev->slot + 1);
        log_line("短信已进入策略处理，正文仅在收件箱显示");

        if (config_sender_blocked(ev->slot, ev->sender)) {
            log_line("发送者在号码黑名单中，忽略该短信");
            free(ev);
            continue;
        }

        if (config_sender_is_admin(ev->slot, ev->sender)) {
            char trimmed[FWD_TEXT_MAX];
            snprintf(trimmed, sizeof(trimmed), "%s", ev->text);
            util_trim(trimmed);
            if (util_starts_with(trimmed, "SMS:") || util_equals_ci(trimmed, "RESET")) {
                handle_admin_command(ev->slot, ev->sender, ev->text);
                free(ev);
                continue;
            }
        }

        notify_sms(ev->slot, ev->sender, ev->text, ev->timestamp);
        free(ev);
    }
}

/**
 * 长短信完成回调：可能跑在 esp_timer 任务（超时合并路径）上，其栈只有
 * CONFIG_ESP_TIMER_TASK_STACK_SIZE=3584。事件结构约 1.7 KB，不能放在栈上，
 * 改为堆分配并把指针投进队列，由 forwarder 任务处理完释放（评审 F22，
 * 选择堆分配而不是把 timer 任务栈加到 4 KB，省全局静态/运行期 RAM）。
 */
static void on_sms_complete(int slot, const char *sender, const char *text, size_t bytes,
                            const char *timestamp, const char *prefix)
{
    if (!s_queue) {
        return;
    }
    sms_event_t *ev = calloc(1, sizeof(*ev));
    if (!ev) {
        log_line("转发事件内存不足，丢弃短信");
        return;
    }
    ev->slot = (uint8_t)slot;
    snprintf(ev->sender, sizeof(ev->sender), "%s", sender);
    snprintf(ev->timestamp, sizeof(ev->timestamp), "%s", timestamp);
    size_t head = strlen(prefix);
    if (head + bytes >= sizeof(ev->text)) {
        log_line("短信块超过收件箱记录容量");
        free(ev);
        return;
    }
    memcpy(ev->text, prefix, head);
    memcpy(ev->text + head, text, bytes);
    ev->text[head + bytes] = 0;
    if (xQueueSend(s_queue, &ev, pdMS_TO_TICKS(1000)) != pdTRUE) {
        log_line("转发队列已满，丢弃短信");
        free(ev);
    }
}

/**
 * modem 来电回调（在 URC 分发上下文执行）：只做一次非阻塞入队，绝不阻塞 reader。
 * 队列满时丢弃并记日志（来电通知属尽力而为，不影响短信转发）。
 */
static void on_call_event(int slot, const char *caller)
{
    if (!s_call_queue || !caller || !caller[0]) {
        return;
    }
    call_event_t cev = {0};
    cev.slot = (uint8_t)slot;
    snprintf(cev.number, sizeof(cev.number), "%s", caller);
    if (xQueueSend(s_call_queue, &cev, 0) != pdTRUE) {
        log_line("来电事件队列已满，丢弃本次来电通知");
    }
}

void forwarder_init(void)
{
    s_queue = xQueueCreate(FWD_QUEUE_DEPTH, sizeof(sms_event_t *));
    if (!s_queue) {
        log_line("转发队列创建失败");
        return;
    }
    s_call_queue = xQueueCreate(FWD_CALL_QUEUE_DEPTH, sizeof(call_event_t));
    if (!s_call_queue) {
        log_line("来电事件队列创建失败（来电通知不可用）");
    }
    modem_set_call_handler(on_call_event);
    xTaskCreate(forwarder_task, "forwarder", 6144, NULL, 3, NULL);
    sms_assembler_init(on_sms_complete);
    log_line("短信转发策略已就绪");
}

void forwarder_notify_device_ex(const char *title, const char *detail, const char *device_url,
                                push_time_filter_t filter)
{
    char body[256];
    snprintf(body, sizeof(body), "%s\n设备地址: %s", detail ? detail : "",
             device_url ? device_url : "");
    notify_system_ex(-1, title, body, filter);
}

void forwarder_notify_device(const char *title, const char *detail, const char *device_url)
{
    forwarder_notify_device_ex(title, detail, device_url, PUSH_FILTER_ALL);
}
