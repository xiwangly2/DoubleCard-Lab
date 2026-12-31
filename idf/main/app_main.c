#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/health.h"
#include "core/inbox.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "core/log.h"
#include "esim/esim.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "forwarder/forwarder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modem/modem.h"
#include "net/heartbeat.h"
#include "net/mdns.h"
#include "net/time_sync.h"
#include "net/wifi.h"
#include "net/recovery.h"
#include "net/wifi_portal.h"
#include "notify/notify.h"
#include "ota/ota.h"
#include "sched/sched.h"
#include "web/web_server.h"

/** 启动通知里的加签通道最多等 NTP 多久；超时也照发（签名可能被服务器拒绝） */
#define BOOT_TIME_WAIT_MS 30000

/* The two modem workers start independently of the station connection. */
static void on_net_event(heartbeat_event_t ev, const char *ip)
{
    char url[40];
    snprintf(url, sizeof(url), "http://%s/", ip);
    if (ev == HB_EVENT_IP_CHANGED) {
        forwarder_notify_device("设备网络地址已变化", "DHCP 重新分配了地址，请使用新地址访问", url);
    } else if (ev == HB_EVENT_RECOVERED) {
        forwarder_notify_device("设备网络已恢复", "网络心跳连续失败后已自动恢复", url);
    }
}

/* Confirmed per-slot changes and prolonged recovery failures. */
static bool on_modem_event(int slot, modem_net_event_t ev, const char *detail)
{
    if (ev==MODEM_SIM_STATUS && !wifi_connected())return false;
    char url[48];
    snprintf(url, sizeof(url), "http://%s/", wifi_ip());
    char body[288];
    snprintf(body, sizeof(body), "%s\n设备地址: %s", detail ? detail : "", url);
    /* 双卡时 notify_system_ex(slot) 会在标题/正文前加 [标签]/[卡N]；
     * 单卡 profile 不产生前缀，正文与 P4 之前保持一致。 */
    const char *title = ev==MODEM_SIM_STATUS ? "SIM 卡状态变化" : ev == MODEM_NET_FAILED ? "4G 网络无法自动重连" : "4G 网络已恢复";
    notify_system_ex(slot, title, body, PUSH_FILTER_ALL);
    return true;
}

typedef struct {
    bool ip_changed;
    char ip[16];
    char last_ip[16];
} boot_notice_t;

static boot_notice_t s_boot_notice;

/* 启动通知要发到哪几类通道：indep=不依赖时间（邮件/普通推送），time_dep=依赖时间（钉钉/飞书加签） */
static void boot_notice_targets(bool *indep, bool *time_dep)
{
    app_config_t *cfg = config_lock();
    bool i = config_mail_active(cfg);
    bool t = false;
    for (int n = 0; n < cfg->channel_count; n++) {
        const push_channel_t *ch = &cfg->channels[n];
        if (!config_push_channel_valid(ch)) {
            continue;
        }
        if (push_channel_needs_time(ch)) {
            t = true;
        } else {
            i = true;
        }
    }
    config_unlock();
    *indep = i;
    *time_dep = t;
}

/**
 * 双卡 profile 的启动通知汇总每卡状态（单卡保持原文案不变）。
 * 只读各自的 modem_ready()/modem_init_done()，不同 slot 之间不共享状态。
 * 卡标签/更细的文案留 P3。
 */
static void boot_modem_summary(char *out, size_t cap)
{
    out[0] = '\0';
    const int slots = modem_slot_count();
    if (slots <= 1) {
        return;
    }
    size_t used = 0;
    for (int i = 0; i < slots && used + 1 < cap; i++) {
        const char *st = modem_ready(i) ? "已就绪"
                          : (modem_init_done(i) ? "未就绪" : "初始化中");
        int n = snprintf(out + used, cap - used, "%s4G#%d %s", i ? "，" : "", i + 1, st);
        if (n < 0) {
            break;
        }
        used += (size_t)n;
        if (used >= cap) {
            used = cap - 1;
        }
    }
}

static void send_boot_notice(push_time_filter_t filter)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/", s_boot_notice.ip);
    char mod[96];
    boot_modem_summary(mod, sizeof(mod));
    if (s_boot_notice.ip_changed) {
        char detail[192];
        snprintf(detail, sizeof(detail), "地址已变化：%s → %s%s%s", s_boot_notice.last_ip,
                 s_boot_notice.ip, mod[0] ? "；" : "", mod);
        forwarder_notify_device_ex("设备网络地址已变化", detail, url, filter);
    } else {
        char detail[160];
        snprintf(detail, sizeof(detail), "设备已启动%s%s", mod[0] ? "；" : "", mod);
        forwarder_notify_device_ex("短信转发器已启动", detail, url, filter);
    }
}

void app_main(void)
{
    log_init();
#if !CONFIG_SMSF_BOARD_DUAL_ML307A
#error "DoubleCard Lab requires CONFIG_SMSF_BOARD_DUAL_ML307A"
#endif
    log_line("=== DoubleCard Lab · C3-AA 双卡网关 ===");

    config_init();
    health_init();
    esp_reset_reason_t reset = esp_reset_reason();
    log_line("[HEALTH] boot_count=%u reset_reason=%d(%s) version=%s profile=%s heap_free=%uKB",
             (unsigned)health_boot_count(), (int)reset, health_reset_reason_text(reset),
             health_version(), health_profile_name(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024));
    box_init();
    notify_init();
    forwarder_init();
    sched_init();
    ota_init(); /* 版本号、回滚确认、每日版本检查都在这里起步 */

    /* 两路模组独立于 Wi-Fi。已配网时保留 STA 的自动重连，不重启整板。 */
    modem_set_net_event_handler(on_modem_event);
    modem_start();
    esim_init();
    app_config_t *settings = config_lock();
    const bool needs_setup = strlen(settings->web_pass) < 10;
    config_unlock();
    uint8_t pending = 0;
    nvs_handle_t setup_nvs;
    if (nvs_open("sms_config", NVS_READONLY, &setup_nvs) == ESP_OK) {
        nvs_get_u8(setup_nvs, "dcPending", &pending);
        nvs_close(setup_nvs);
    }
    if (pending || needs_setup || !wifi_configured()) {
        /* 首次只在专用热点提供设置服务，成功后由向导重启。 */
        if (wifi_portal_start() != ESP_OK) log_line("启动向导失败，请检查 USB 日志");
        return;
    }
    esp_err_t err = wifi_start(12000);
    if (err == ESP_OK || err == ESP_ERR_TIMEOUT) {
        web_server_start();
        wifi_recovery_start(ota_busy);
    }
    if (err == ESP_ERR_TIMEOUT) {
        log_line("Wi-Fi 离线，双卡继续收信，恢复后补发");
        while (!wifi_connected()) vTaskDelay(pdMS_TO_TICKS(1000));
    } else if (err != ESP_OK) {
        log_line("Wi-Fi 初始化失败，保留本地收信");
        return;
    }

    time_sync_start();
    net_mdns_start();

    /* 重启后的地址变化也能发现：和上次记录的地址比一比 */
    const char *ip = wifi_ip();
    char last_ip[16];
    bool had_last = config_state_get_last_ip(last_ip, sizeof(last_ip));
    bool ip_changed = had_last && strcmp(last_ip, ip) != 0;

    heartbeat_start(on_net_event, ip);

#if CONFIG_SMSF_BOARD_DUAL_ML307A
    /* 双卡 profile 的内存诊断快照（单卡不打，保持日志逐字节不变）。
     * 注意 modem 初始化是异步的，这一行是 app_main 初始化完成时的即时值；
     * 待两卡都注册后可用 /status 或日志再核对稳态。 */
    log_line("DUAL HEAP: free=%uKB largest=%uKB min=%uKB",
             (unsigned)(esp_get_free_heap_size() / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024),
             (unsigned)(esp_get_minimum_free_heap_size() / 1024));
#endif

    if (!ip_changed && !config_any_valid()) {
        log_line("尚未配置通知方式，请访问 http://%s/ 完成配置", ip);
        return;
    }

    s_boot_notice.ip_changed = ip_changed;
    snprintf(s_boot_notice.ip, sizeof(s_boot_notice.ip), "%s", ip);
    snprintf(s_boot_notice.last_ip, sizeof(s_boot_notice.last_ip), "%s",
             had_last ? last_ip : "");

    if (ip_changed) {
        log_line("地址已变化：%s → %s", last_ip, ip);
    } else {
        log_line("配置有效，发送启动通知，设备地址 http://%s/", ip);
    }

    bool indep = false, time_dep = false;
    boot_notice_targets(&indep, &time_dep);

    /* 没有加签通道，或时间已经就绪：一次发完，不用等 */
    if (!time_dep || time_sync_ready()) {
        send_boot_notice(PUSH_FILTER_ALL);
        return;
    }

    /* 钉钉/飞书加签要用当前时间算签名，只有它们值得等；邮件和普通推送先发出去 */
    if (indep) {
        log_line("先发送不依赖时间的通道，钉钉/飞书加签通道等 NTP 同步后再发");
        send_boot_notice(PUSH_FILTER_INDEPENDENT);
    } else {
        log_line("仅有钉钉/飞书加签通道，等待 NTP 时间同步后发送启动通知");
    }

    if (!time_sync_wait(BOOT_TIME_WAIT_MS)) {
        log_line("等待 NTP 同步超时（%d 秒），加签通道仍尝试发送，签名可能被服务器拒绝",
                 BOOT_TIME_WAIT_MS / 1000);
    }
    send_boot_notice(PUSH_FILTER_TIME_DEPENDENT);
}
