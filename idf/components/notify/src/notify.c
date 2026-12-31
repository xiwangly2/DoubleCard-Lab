#include "notify/notify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/config.h"
#include "core/log.h"
#include "net/wifi.h"
#include "net/time_sync.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "notify/email.h"
#include "notify/push.h"
#include "sdkconfig.h"

#define NOTIFY_QUEUE_DEPTH 2
#define NOTIFY_SUBJECT_MAX 200
#define NOTIFY_BODY_MAX 2048
#define NOTIFY_SENDER_MAX 64
#define NOTIFY_TIME_MAX 32
#define NOTIFY_MESSAGE_MAX 1640

typedef struct {
    int slot; /* 短信来源卡；-1=系统通知/邮件 */
    bool do_email;
    bool do_push;
    push_kind_t kind; /* 短信 / 系统通知 / 来电通知（P8） */
    char sender[NOTIFY_SENDER_MAX];
    char timestamp[NOTIFY_TIME_MAX];
    char subject[NOTIFY_SUBJECT_MAX];
    char body[NOTIFY_BODY_MAX];
    char message[NOTIFY_MESSAGE_MAX];
    push_time_filter_t filter; /* 见 push_time_filter_t：只发依赖/不依赖系统时间的通道 */
} notify_job_t;

static QueueHandle_t s_queue;
static volatile int s_pending;

static void slot_tag(int slot, char *tag, size_t cap);

/* 与系统通知共用一个网络任务，避免两个 TLS 握手同时耗尽内部堆。
 * 单次只处理一个目的地，落盘确认后再取下一条。 */
typedef struct {
    char server[64], user[96], pass[96], to[96];
    uint16_t port;
} smtp_copy_t;

static uint32_t seconds_now(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

static void drain_one(notify_job_t *job)
{
    if (!wifi_connected()) return;
    box_stats_t stats;
    box_stats(&stats);
    if (!stats.pending || esp_get_free_heap_size() < 18000) return;
    box_record_t *r = malloc(sizeof(*r));
    if (!r) return;
    unsigned d;
    if (!box_claim(r, &d, seconds_now())) { free(r); return; }
    box_payload_t *m = &r->msg;
    uint32_t id = m->id;
    union { push_channel_t ch; smtp_copy_t mail; } target;
    char tag[32];
    slot_tag(m->slot, tag, sizeof(tag));
    app_config_t *cfg = config_lock();
    bool enabled = box_allowed(m, cfg, d);
    if (enabled && d == BOX_EMAIL) {
        strlcpy(target.mail.server, cfg->smtp_server, sizeof(target.mail.server));
        strlcpy(target.mail.user, cfg->smtp_user, sizeof(target.mail.user));
        strlcpy(target.mail.pass, cfg->smtp_pass, sizeof(target.mail.pass));
        strlcpy(target.mail.to, cfg->smtp_to, sizeof(target.mail.to));
        target.mail.port = cfg->smtp_port;
    } else if (enabled) target.ch = cfg->channels[d];
    config_unlock();
    if (!enabled) {
        free(r);
        box_finish(id, d, BOX_STOP, seconds_now());
        log_line("[收件箱] #%u 目标 %u 已关闭或变更，停止投递", (unsigned)id, d + 1);
        return;
    }
    job->slot = m->slot;
    job->kind = m->call ? PUSH_KIND_CALL : PUSH_KIND_SMS;
    strlcpy(job->sender, m->sender, sizeof(job->sender));
    strlcpy(job->timestamp, m->stamp, sizeof(job->timestamp));
    snprintf(job->message, sizeof(job->message), "%s%s", tag, m->text);
    if (d == BOX_EMAIL) {
        snprintf(job->subject, sizeof(job->subject), "%s%s %.40s", tag,
                 m->call ? "来电" : "短信", m->sender);
        snprintf(job->body, sizeof(job->body), "%s来自：%s，时间：%s，内容：%s", tag,
                 m->sender, m->stamp, m->text);
    }
    free(r);
    box_result_t result;
    if (d == BOX_EMAIL) {
        result = email_send_direct(target.mail.server, target.mail.port, target.mail.user,
                                   target.mail.pass, target.mail.to, job->subject, job->body)
                 ? BOX_OK : BOX_AGAIN;
    } else if (push_channel_needs_time(&target.ch) && !time_sync_ready()) {
        result = BOX_AGAIN;
    } else {
        result = push_deliver_once(&target.ch, job->slot, job->sender, job->message,
                                   job->timestamp, job->kind);
    }
    box_finish(id, d, result, seconds_now());
    log_line("[收件箱] #%u 卡%d 目标%u %s", (unsigned)id, job->slot + 1, d + 1,
             result == BOX_OK ? "已送达" : result == BOX_AGAIN ? "稍后重试" : "平台拒绝");
}

static void notify_worker(void *arg)
{
    (void)arg;
    notify_job_t *job = malloc(sizeof(notify_job_t));
    if (!job) {
        log_line("通知任务内存不足");
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        drain_one(job);
        if (xQueueReceive(s_queue, job, pdMS_TO_TICKS(500)) != pdTRUE) {
            continue;
        }
        if (job->do_push) {
            push_send_all_filtered(job->slot, job->sender, job->message, job->timestamp,
                                   job->kind, job->filter);
        }
        if (job->do_email) {
            email_send(job->subject, job->body);
        }
        __sync_sub_and_fetch(&s_pending, 1);
    }
}

void notify_init(void)
{
    s_queue = xQueueCreate(NOTIFY_QUEUE_DEPTH, sizeof(notify_job_t));
    if (!s_queue) {
        log_line("通知队列创建失败");
        return;
    }
    xTaskCreate(notify_worker, "notify", 9216, NULL, 3, NULL);
    log_line("通知任务已启动");
}

static void enqueue(notify_job_t *job)
{
    if (!s_queue) {
        return;
    }
    __sync_add_and_fetch(&s_pending, 1);
    if (xQueueSend(s_queue, job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        __sync_sub_and_fetch(&s_pending, 1);
        log_line("通知队列已满，丢弃本次通知");
    }
}

/* 双卡 profile：来源卡标签优先用用户配置的名称，为空回退“卡N”。
 * 单卡 profile 不读配置、tag 保持空串，内容与旧版逐字节一致。 */
static void slot_tag(int slot, char *tag, size_t cap)
{
    tag[0] = '\0';
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    if (slot >= 0) {
        char label[sizeof(((modem_cfg_t *)0)->label)];
        config_lock();
        config_modem_label(slot, label, sizeof(label));
        config_unlock();
        if (label[0]) {
            snprintf(tag, cap, "[%s] ", label);
        }
    }
#else
    (void)slot;
    (void)cap;
#endif
}

void notify_sms(int slot, const char *sender, const char *message, const char *timestamp)
{
    if (!box_store(slot, false, sender, timestamp, message)) {
        log_line("卡%d 收件箱已满或写入失败，请检查待发记录", slot + 1);
    }
}

static void notification_time(char *dst, size_t cap)
{
    time_t now=time(NULL);
    if (now < 1600000000) {
        snprintf(dst,cap,"未校时 · 启动%us",(unsigned)seconds_now());
        return;
    }
    struct tm local;
    localtime_r(&now,&local);
    strftime(dst,cap,"%y/%m/%d %H:%M:%S",&local);
}

void notify_call(int slot, const char *caller)
{
    char stamp[32], body[128];
    notification_time(stamp, sizeof(stamp));
    snprintf(body, sizeof(body), "来电：%.40s（仅通知，不接听）", caller);
    if (!box_store(slot, true, caller, stamp, body)) {
        log_line("卡%d 来电记录写入失败", slot + 1);
    }
}

/* 通道是否符合本次筛选：ALL 全要，其余按是否依赖系统时间分两类 */
static bool channel_matches(const push_channel_t *ch, push_time_filter_t filter)
{
    if (filter == PUSH_FILTER_ALL) {
        return true;
    }
    const bool needs_time = push_channel_needs_time(ch);
    return filter == PUSH_FILTER_TIME_DEPENDENT ? needs_time : !needs_time;
}

void notify_system_ex(int slot, const char *title, const char *body, push_time_filter_t filter)
{
    app_config_t *cfg = config_lock();
    /* 加签通知单独发的那一份不能再带邮件，否则一封邮件会收到两次 */
    bool do_email = config_mail_active(cfg) && filter != PUSH_FILTER_TIME_DEPENDENT;
    bool do_push = false;
    for (int i = 0; i < cfg->channel_count && !do_push; i++) {
        const push_channel_t *ch = &cfg->channels[i];
        do_push = config_push_channel_valid(ch) && channel_matches(ch, filter);
    }
    config_unlock();

    if (!do_email && !do_push) {
        log_line("未配置邮件或推送通道，系统通知仅记录在日志中");
        return;
    }

    notify_job_t *job = calloc(1, sizeof(notify_job_t));
    if (!job) {
        log_line("通知内存不足，丢弃");
        return;
    }
    job->slot = slot;
    job->do_email = do_email;
    job->do_push = do_push;
    job->kind = PUSH_KIND_NOTICE;
    job->filter = filter;

    /* slot>=0 表示与具体卡相关（如短信管理命令的结果）：双卡时同样加 [卡N]；
     * 系统级通知传 -1，保持无标签。单卡 tag 为空，内容逐字节不变（F23）。 */
    char tag[32];
    slot_tag(slot, tag, sizeof(tag));
    snprintf(job->sender, sizeof(job->sender), "%s%s", tag, title);
    snprintf(job->subject, sizeof(job->subject), "%s%s", tag, title);
    snprintf(job->body, sizeof(job->body), "%s%s", tag, body);
    snprintf(job->message, sizeof(job->message), "%s%s", tag, body);

    notification_time(job->timestamp, sizeof(job->timestamp));

    enqueue(job);
    free(job);
}

void notify_system(const char *title, const char *body)
{
    notify_system_ex(-1, title, body, PUSH_FILTER_ALL);
}

void notify_email(int slot, const char *subject, const char *body)
{
    app_config_t *cfg = config_lock();
    bool do_email = config_mail_active(cfg);
    config_unlock();
    if (!do_email) {
        log_line("邮件配置不完整，跳过发送");
        return;
    }

    notify_job_t *job = calloc(1, sizeof(notify_job_t));
    if (!job) {
        return;
    }
    job->slot = slot;
    job->do_email = true;
    /* 管理员命令结果等也按来源卡加前缀（双卡）；单卡 tag 为空，内容逐字节不变。 */
    char tag[32];
    slot_tag(slot, tag, sizeof(tag));
    snprintf(job->subject, sizeof(job->subject), "%s%s", tag, subject);
    snprintf(job->body, sizeof(job->body), "%s%s", tag, body);
    enqueue(job);
    free(job);
}

bool notify_drain(uint32_t timeout_ms)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (s_pending > 0 && xTaskGetTickCount() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return s_pending == 0;
}
