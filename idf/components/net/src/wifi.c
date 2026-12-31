#include "net/wifi.h"
#include "net/profiles.h"
#include "net/recovery.h"
#include "net/captive.h"
#include "net/scan.h"
#include "driver/gpio.h"
#include "esp_random.h"
#include "lwip/sockets.h"

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>

#include "lwip/inet.h"

#include "core/config.h"
#include "core/log.h"
#include "net/mdns.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "freertos/event_groups.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_TRIAL_FAILED BIT1

static EventGroupHandle_t s_events;
static esp_netif_t *s_netif;
static esp_timer_handle_t s_reconnect_timer;
static volatile bool s_connected;
static char s_ip[16] = "0.0.0.0";

/* 账号优先级：NVS（网页配网 / 运行时修改） > menuconfig 编译期常量 */
#define WIFI_NVS_NS "sms_wifi"
#define WIFI_KEY_SSID "ssid"
#define WIFI_KEY_PASS "pass"
#define WIFI_KEY_FAILS "fails"
static char s_ssid[33];
static char s_pass[65];
static bool s_loaded;
static bool s_wpa3_only;
static volatile bool s_switched;
static volatile bool s_trial, s_rescue_up;
static dc_profiles_t profiles;
static dc_roam_t roam={.candidate=-1};
static int requested=-1;
static uint32_t request_at;
static void use_pair(const saved_pair_t *p)
{
    strlcpy(s_ssid,p->ssid,sizeof(s_ssid));
    strlcpy(s_pass,p->pass,sizeof(s_pass));
    s_wpa3_only=p->wpa3==1;
    s_loaded=true;
}
static int s_fails;
static bool s_fails_loaded;

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (!s_trial && !s_connected) esp_wifi_connect();
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;

    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_CONNECTED:
            log_line("WiFi 已连上 AP，等待获取 IP...");
            break;
        case WIFI_EVENT_STA_STOP:
            s_connected=false;
            strlcpy(s_ip,"0.0.0.0",sizeof(s_ip));
            if (s_events) xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            s_connected = false;
            s_ip[0] = '\0';
            snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
            if (s_events) {
                xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
            }
            if (s_trial) {
                if (s_events)xEventGroupSetBits(s_events,WIFI_TRIAL_FAILED);
                break;
            }
            log_line("WiFi 断开，3 秒后重连");
            if (s_reconnect_timer) {
                esp_timer_stop(s_reconnect_timer);
                esp_timer_start_once(s_reconnect_timer, 3 * 1000 * 1000);
            }
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        s_connected=false;
        strlcpy(s_ip,"0.0.0.0",sizeof(s_ip));
        if (s_events) xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
        if (!s_trial) esp_wifi_disconnect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&evt->ip_info.ip));
        s_connected = true;
        log_line("WiFi 已连接，IP: %s", s_ip);
        if (!s_trial) { printf("\nDC_READY http://%s/\n",s_ip); fflush(stdout); }
        if (s_events) {
            xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
        }
    }
}

static void fails_load(void)
{
    if (s_fails_loaded) {
        return;
    }
    s_fails_loaded = true;
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, WIFI_KEY_FAILS, &v) == ESP_OK && v > 0) {
            s_fails = (int)v;
        }
        nvs_close(h);
    }
}

static void fails_store(int value)
{
    s_fails = value;
    s_fails_loaded = true;
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, WIFI_KEY_FAILS, value);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_credentials(void)
{
    if (s_loaded) {
        return;
    }
    s_loaded = true;
    bool from_nvs = false;
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t bytes=sizeof(profiles);
        if(nvs_get_blob(h,"wlans2",&profiles,&bytes)==ESP_OK && bytes==sizeof(profiles) &&
           dc_profiles_valid(&profiles)) {
            use_pair(&profiles.entries[0]);
            nvs_close(h);
            return;
        }
        explicit_bzero(&profiles,sizeof(profiles));
        saved_pair_t pair={0};
        size_t len=sizeof(pair);
        if (nvs_get_blob(h,"profile1",&pair,&len)==ESP_OK && (len==sizeof(pair) || len==offsetof(saved_pair_t,wpa3)) &&
            pair.ssid[0] && pair.ssid[32]==0 && pair.pass[64]==0) {
            profiles.count=1;
            profiles.entries[0]=pair;
            s_wpa3_only=pair.wpa3==1;
            strlcpy(s_ssid,pair.ssid,sizeof(s_ssid));
            strlcpy(s_pass,pair.pass,sizeof(s_pass));
            explicit_bzero(&pair,sizeof(pair));
            nvs_close(h);
            return;
        }
        len = sizeof(s_ssid);
        if (nvs_get_str(h, WIFI_KEY_SSID, s_ssid, &len) == ESP_OK && s_ssid[0] != '\0') {
            from_nvs = true;
            len = sizeof(s_pass);
            if (nvs_get_str(h, WIFI_KEY_PASS, s_pass, &len) != ESP_OK) {
                s_pass[0] = '\0';
            }
        }
        nvs_close(h);
    }
    if(from_nvs){
        profiles.count=1;
        strlcpy(profiles.entries[0].ssid,s_ssid,33);
        strlcpy(profiles.entries[0].pass,s_pass,65);
    }
    if (!from_nvs) {
        char ssid[33];
        char pass[65];
        snprintf(ssid, sizeof(ssid), "%s", CONFIG_WIFI_SSID);
        snprintf(pass, sizeof(pass), "%s", CONFIG_WIFI_PASSWORD);
        snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
        snprintf(s_pass, sizeof(s_pass), "%s", pass);
        /* 编译期账号（menuconfig）以前只在内存里用，从没落盘。
           一旦 OTA 到不带 CONFIG_WIFI_* 的固件（比如 CI 包），设备就会变回"未配置"
           并进配网模式——看起来就像配置全丢了。首次使用就写进 NVS，之后任何固件都能连上。 */
        if (ssid[0] != '\0') {
            if (wifi_save_credentials(ssid, pass, "") == ESP_OK) {
                log_line("WiFi 账号来自编译期配置，已写入 NVS 保存（%s）", ssid);
            } else {
                log_line("WiFi 账号来自编译期配置，写入 NVS 失败");
            }
        }
    }
}

bool wifi_configured(void)
{
    load_credentials();
    return s_ssid[0] != '\0';
}

const char *wifi_ssid(void)
{
    load_credentials();
    return s_ssid;
}

int wifi_boot_fails(void)
{
    fails_load();
    return s_fails;
}

static esp_err_t persist_profiles(const dc_profiles_t *next)
{
    if(!dc_profiles_valid(next))return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err=nvs_open(WIFI_NVS_NS,NVS_READWRITE,&h);
    if(err!=ESP_OK)return err;
    err=nvs_set_blob(h,"wlans2",next,sizeof(*next));
    if(err==ESP_OK)err=nvs_commit(h);
    if(err==ESP_OK){
        profiles=*next;
        roam=(dc_roam_t){.candidate=-1,.checked=(uint32_t)(esp_timer_get_time()/1000)};
        requested=-1;
        // Keep the primary readable by the previous single-network firmware.
        if(nvs_set_blob(h,"profile1",next->entries,sizeof(saved_pair_t))!=ESP_OK ||
           nvs_commit(h)!=ESP_OK)log_line("旧版 Wi-Fi 兼容副本未更新");
    }
    nvs_close(h);
    return err;
}

esp_err_t wifi_save_credentials(const char *ssid, const char *pass, const char *auth)
{
    if(!ssid || !*ssid || strlen(ssid)>32 || (pass && strlen(pass)>64))return ESP_ERR_INVALID_ARG;
    load_credentials();
    dc_profiles_t next=profiles;
    saved_pair_t value={.wpa3=!strcmp(auth,"wpa3")};
    strlcpy(value.ssid,ssid,sizeof(value.ssid));
    strlcpy(value.pass,pass?pass:"",sizeof(value.pass));
    esp_err_t err=dc_put(&next,&value,true)?persist_profiles(&next):ESP_ERR_NO_MEM;
    if(err==ESP_OK){
        use_pair(&value);
        s_fails=0;
        s_fails_loaded=true;
    }
    explicit_bzero(&next,sizeof(next));
    explicit_bzero(&value,sizeof(value));
    return err;
}

/* ---- 静态 IP ---- */

static bool parse_ipv4(const char *s, uint32_t *out)
{
    if (!s || s[0] == '\0') {
        return false;
    }
    uint32_t v = esp_ip4addr_aton(s);
    if (v == 0) {
        return false; /* 0.0.0.0 或格式错误 */
    }
    *out = v;
    return true;
}

/* 掩码必须「前面全 1、后面全 0」：按网络字节序从最高位看，不能出现 0 之后又有 1。 */
static bool mask_contiguous(uint32_t m)
{
    /* esp_ip4addr_aton 返回的是网络字节序，按位判断连续性前要转成本机序 */
    uint32_t v = ntohl(m);
    if (v == 0 || v == 0xFFFFFFFFu) {
        return false;
    }
    bool zero_seen = false;
    for (int i = 0; i < 32; i++) {
        bool bit = (v >> (31 - i)) & 1u;
        if (!bit) {
            zero_seen = true;
        } else if (zero_seen) {
            return false;
        }
    }
    return true;
}

bool wifi_net_config_check(const char *ip, const char *gw, const char *mask, const char *dns,
                           char *err, size_t errcap)
{
    if (err && errcap) {
        err[0] = '\0';
    }
    uint32_t a = 0, g = 0, m = 0, d = 0;
    if (!parse_ipv4(ip, &a)) {
        snprintf(err, errcap, "IP 地址格式不正确");
        return false;
    }
    if (!parse_ipv4(gw, &g)) {
        snprintf(err, errcap, "默认网关格式不正确");
        return false;
    }
    if (!parse_ipv4(mask, &m)) {
        snprintf(err, errcap, "子网掩码格式不正确");
        return false;
    }
    if (!mask_contiguous(m)) {
        snprintf(err, errcap, "子网掩码不连续（例如 255.255.255.0）");
        return false;
    }
    if ((a & m) != (g & m)) {
        snprintf(err, errcap, "IP 与网关不在同一网段");
        return false;
    }
    if (a == g) {
        snprintf(err, errcap, "IP 不能与网关相同");
        return false;
    }
    uint32_t host = a & ~m;
    if (host == 0) {
        snprintf(err, errcap, "IP 不能是网络地址");
        return false;
    }
    if (host == ~m) {
        snprintf(err, errcap, "IP 不能是广播地址");
        return false;
    }
    if (dns && dns[0] && !parse_ipv4(dns, &d)) {
        snprintf(err, errcap, "DNS 地址格式不正确");
        return false;
    }
    return true;
}

void wifi_apply_net_config(void)
{
    if (!s_netif) {
        return;
    }
    bool use_static;
    char ip[16], gw[16], mask[16], dns[16];
    app_config_t *cfg = config_lock();
    use_static = cfg->net_static;
    snprintf(ip, sizeof(ip), "%s", cfg->net_ip);
    snprintf(gw, sizeof(gw), "%s", cfg->net_gw);
    snprintf(mask, sizeof(mask), "%s", cfg->net_mask);
    snprintf(dns, sizeof(dns), "%s", cfg->net_dns);
    config_unlock();

    if (!use_static) {
        esp_err_t err = esp_netif_dhcpc_start(s_netif);
        if (err == ESP_OK || err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            log_line("WiFi 地址由 DHCP 自动获取");
        } else {
            log_line("启用 DHCP 失败: %s", esp_err_to_name(err));
        }
        return;
    }

    char reason[96] = {0};
    if (!wifi_net_config_check(ip, gw, mask, dns, reason, sizeof(reason))) {
        log_line("静态 IP 配置无效（%s），改用 DHCP", reason);
        esp_netif_dhcpc_start(s_netif);
        return;
    }

    esp_err_t err = esp_netif_dhcpc_stop(s_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        log_line("停止 DHCP 失败: %s，改用 DHCP", esp_err_to_name(err));
        esp_netif_dhcpc_start(s_netif);
        return;
    }

    esp_netif_ip_info_t info = {0};
    info.ip.addr = esp_ip4addr_aton(ip);
    info.gw.addr = esp_ip4addr_aton(gw);
    info.netmask.addr = esp_ip4addr_aton(mask);
    err = esp_netif_set_ip_info(s_netif, &info);
    if (err != ESP_OK) {
        log_line("设置静态 IP 失败: %s，改用 DHCP", esp_err_to_name(err));
        esp_netif_dhcpc_start(s_netif);
        return;
    }

    /* DHCP 已停用，DNS 不会自动下发；没填 DNS 就用网关（绝大多数路由器都做 DNS 转发） */
    esp_netif_dns_info_t dinfo = {0};
    dinfo.ip.type = ESP_IPADDR_TYPE_V4;
    dinfo.ip.u_addr.ip4.addr = esp_ip4addr_aton((dns[0] != '\0') ? dns : gw);
    esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dinfo);
    log_line("使用静态 IP %s，网关 %s，掩码 %s，DNS %s", ip, gw, mask,
             (dns[0] != '\0') ? dns : gw);
}

esp_err_t wifi_save_net_config(bool use_static, const char *ip, const char *gw, const char *mask,
                               const char *dns, char *err, size_t errcap)
{
    if (use_static && !wifi_net_config_check(ip, gw, mask, dns, err, errcap)) {
        return ESP_ERR_INVALID_ARG;
    }
    app_config_t *cfg = config_lock();
    cfg->net_static = use_static;
    if (use_static) {
        snprintf(cfg->net_ip, sizeof(cfg->net_ip), "%s", ip ? ip : "");
        snprintf(cfg->net_gw, sizeof(cfg->net_gw), "%s", gw ? gw : "");
        snprintf(cfg->net_mask, sizeof(cfg->net_mask), "%s",
                 (mask && mask[0]) ? mask : "255.255.255.0");
        snprintf(cfg->net_dns, sizeof(cfg->net_dns), "%s", dns ? dns : "");
    }
    config_save_locked();
    config_unlock();
    return ESP_OK;
}

esp_err_t wifi_start(uint32_t timeout_ms)
{
    if (!wifi_configured()) {
        log_line("WiFi 未配置：请执行 idf.py menuconfig → 短信转发器配置 → WiFi SSID / 密码");
        return ESP_ERR_INVALID_STATE;
    }
    s_events = xEventGroupCreate();
    if (!s_events) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), "wifi", "netif init");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    s_netif = esp_netif_create_default_wifi_sta();
    if (!s_netif) {
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), "wifi", "wifi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), "wifi", "wifi RAM");

    /* DHCP 主机名与 mDNS 保持一致：路由器客户端列表里也能看到设备名 */
    {
        char host[33];
        net_device_name(host, sizeof(host));
        esp_netif_set_hostname(s_netif, host);
        log_line("设备名: %s（mDNS 地址 http://%s.local/）", host, host);
    }

    /* 固定 IP 要在 esp_wifi_start 之前设好，DHCP 客户端必须先停掉 */
    wifi_apply_net_config();

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            event_handler, NULL, NULL),
                        "wifi", "register wifi event");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                            event_handler, NULL, NULL),
                        "wifi", "register ip event");

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                                            event_handler, NULL, NULL),
                        "wifi", "register lost ip event");

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconnect",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &s_reconnect_timer), "wifi", "timer");

    wifi_config_t wifi_cfg = {0};
    load_credentials();
    memcpy(wifi_cfg.sta.ssid, s_ssid, strlen(s_ssid));
    memcpy(wifi_cfg.sta.password, s_pass, strlen(s_pass));
    dc_security(&wifi_cfg.sta,s_wpa3_only?"wpa3":"");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), "wifi", "set mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg), "wifi", "set config");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), "wifi", "disable power save");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), "wifi", "wifi start");

    log_line("正在连接首选 Wi-Fi");
    EventBits_t bits = xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    if (bits & WIFI_CONNECTED_BIT) {
        if (wifi_boot_fails() != 0) {
            fails_store(0);
        }
        return ESP_OK;
    }
    fails_load();
    fails_store(s_fails + 1);
    log_line("WiFi 连接超时（连续第 %d 次）", s_fails);
    return ESP_ERR_TIMEOUT;
}

bool wifi_connected(void)
{
    return s_connected && !s_trial;
}

const char *wifi_ip(void)
{
    return s_ip;
}

void wifi_get_info(wifi_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->connected = s_connected;

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(out->ssid, sizeof(out->ssid), "%s", (const char *)ap.ssid);
        snprintf(out->bssid, sizeof(out->bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                 ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
        out->rssi = ap.rssi;
        out->channel = ap.primary;
    } else {
        snprintf(out->ssid, sizeof(out->ssid), "%s", s_ssid);
    }

    esp_netif_ip_info_t ip = {0};
    if (s_netif && esp_netif_get_ip_info(s_netif, &ip) == ESP_OK) {
        snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&ip.ip));
        snprintf(out->gateway, sizeof(out->gateway), IPSTR, IP2STR(&ip.gw));
        snprintf(out->netmask, sizeof(out->netmask), IPSTR, IP2STR(&ip.netmask));
    }
    esp_netif_dns_info_t dns = {0};
    if (s_netif && esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
        snprintf(out->dns, sizeof(out->dns), IPSTR, IP2STR(&dns.ip.u_addr.ip4));
    }
    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(out->mac, sizeof(out->mac), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
                 mac[2], mac[3], mac[4], mac[5]);
    }
}

void wifi_kick(void)
{
    if (s_trial || s_rescue_up) return;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_wifi_connect();
}

esp_err_t wifi_reconnect(uint32_t timeout_ms)
{
    if (s_trial || s_rescue_up) return ESP_ERR_INVALID_STATE;
    if (!s_events) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 网页上改了静态 IP / 切回 DHCP 后，重连时生效 */
    wifi_apply_net_config();

    xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_wifi_connect();
    log_line("正在重新连接 WiFi...");
    EventBits_t bits = xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & WIFI_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/* 在已有 STA 上按需打开临时 AP。与正常管理共用 httpd，不另开监听端口。 */
static dc_recovery_t rescue;
static volatile bool s_help;
static volatile uint32_t s_help_session;
bool wifi_recovery_help(void) { return s_help; }
uint32_t wifi_help_session(void) { return s_help_session; }
#if !CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_SOFTAP
#error "Encrypted recovery requires OWE SoftAP"
#endif
static SemaphoreHandle_t rescue_lock;
static volatile bool rescue_request;
static esp_netif_t *rescue_if;

bool wifi_recovery_key(char out[17])
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    size_t len=17;
    esp_err_t rc=nvs_get_str(h, "rescue", out, &len);
    if (rc==ESP_ERR_NVS_NOT_FOUND) {
        const char alphabet[]="ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        uint8_t bytes[16];
        esp_fill_random(bytes, sizeof(bytes));
        for (int i=0; i<16; ++i) out[i]=alphabet[bytes[i]&31];
        out[16]=0;
        rc=nvs_set_str(h, "rescue", out);
        if (rc==ESP_OK) rc=nvs_commit(h);
    }
    nvs_close(h);
    return rc==ESP_OK && strlen(out)==16;
}

bool wifi_switched(void) { return s_switched && s_rescue_up && wifi_connected(); }
bool wifi_recovery_busy(void) { return s_trial; }
/* The driver holds one result list, shared by automatic and interactive scans.
 * First-run setup has no roaming task. */
bool wifi_scan_acquire(void)
{
    return !rescue_lock || xSemaphoreTake(rescue_lock,0)==pdTRUE;
}
void wifi_scan_release(void)
{
    if(rescue_lock)xSemaphoreGive(rescue_lock);
}
bool wifi_recovery_active(void) { return s_rescue_up; }
bool wifi_recovery_open(void)
{
    if (!rescue_lock || s_help) return false;
    rescue_request = true;
    return true;
}

bool wifi_recovery_on_ap(int fd)
{
    return s_rescue_up && dc_ap_socket(fd);
}

static bool open_recovery(bool help)
{
    wifi_config_t ap={0};
    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_STA,mac)!=ESP_OK) return false;
    if (help) {
        // Only an explicit local long press can select OWE. Never downgrade to OPEN.
        snprintf((char *)ap.ap.ssid,sizeof(ap.ap.ssid),"DoubleCard-Help-%02X%02X",mac[4],mac[5]);
        ap.ap.authmode=WIFI_AUTH_OWE;
        ap.ap.pmf_cfg.required=true;
        ap.ap.pmf_cfg.capable=true;
    } else {
        if (!wifi_recovery_key((char *)ap.ap.password)) return false;
        snprintf((char *)ap.ap.ssid,sizeof(ap.ap.ssid),"DoubleCard-%02X%02X",mac[4],mac[5]);
        ap.ap.authmode=WIFI_AUTH_WPA2_PSK;
    }
    ap.ap.channel=6;
    ap.ap.max_connection=1;
    if (!rescue_if) rescue_if=esp_netif_create_default_wifi_ap();
    if (!rescue_if) return false;
    if (!s_rescue_up || s_help!=help || help) {
        s_trial=true;
        esp_timer_stop(s_reconnect_timer);
        if (s_rescue_up) dc_captive_stop();
        // Restrict HTTP before radio changes. Only lift restrictions once OWE is off.
        if (help) { ++s_help_session; s_help=true; }
        s_rescue_up=false;
        wifi_config_t check={0};
        bool ok=esp_wifi_stop()==ESP_OK && esp_wifi_set_mode(WIFI_MODE_APSTA)==ESP_OK &&
                esp_wifi_set_config(WIFI_IF_AP,&ap)==ESP_OK &&
                esp_wifi_get_config(WIFI_IF_AP,&check)==ESP_OK &&
                check.ap.authmode==ap.ap.authmode && (!help || check.ap.pmf_cfg.required) &&
                esp_wifi_start()==ESP_OK;
        explicit_bzero(&check,sizeof(check));
        s_trial=false;
        if (!ok) {
            esp_wifi_stop();
            if (esp_wifi_set_mode(WIFI_MODE_STA)==ESP_OK) s_help=false;
            esp_wifi_start();
            esp_wifi_connect();
            explicit_bzero(&ap,sizeof(ap));
            return false;
        }
        s_help=help;
        s_rescue_up=true;
        dc_captive_start(rescue_if);
        if (!s_connected) esp_timer_start_once(s_reconnect_timer,3*1000*1000);
    }
    s_switched=false;
    if (help) {
        printf("\nDC_HELP %s http://192.168.4.1/\n",ap.ap.ssid);
    } else {
        printf("\nDC_RESCUE %s %s http://192.168.4.1/\n",ap.ap.ssid,ap.ap.password);
    }
    fflush(stdout);
    explicit_bzero(&ap,sizeof(ap));
    log_line("%s",help?"已开启增强开放换网热点，限时 3 分钟":"已开放换网热点，最多 15 分钟");
    return true;
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time()/1000); }

static bool (*update_busy)(void);
static void auto_roam(uint32_t tick);

static void recovery_loop(void *arg)
{
    (void)arg;
    rescue.since=now_ms();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (xSemaphoreTake(rescue_lock,0)!=pdTRUE) continue;
        uint32_t tick=now_ms();
        dc_transition_t action=dc_tick(&rescue,tick,wifi_connected(),gpio_get_level(GPIO_NUM_9)==0);
        if (rescue_request) {
            rescue_request=false;
            if (action==DC_NOOP && !s_help) action=DC_MANUAL;
        }
        if (action==DC_OPEN || action==DC_MANUAL || action==DC_HELP) {
            if (open_recovery(action==DC_HELP))
                dc_opened(&rescue,now_ms(),action!=DC_OPEN,action==DC_HELP);
            else log_line("换网热点未能启动，继续尝试原网络");
        } else if (action==DC_CLOSE && esp_wifi_set_mode(WIFI_MODE_STA)==ESP_OK) {
            dc_captive_stop();
            s_rescue_up=false;
            s_help=false;
            log_line("已关闭换网热点");
        }
        rescue.active=s_rescue_up;
        if (!s_rescue_up && !s_trial && !rescue.down && !rescue_request &&
            action==DC_NOOP && profiles.count>1 && (!update_busy || !update_busy()))auto_roam(tick);
        xSemaphoreGive(rescue_lock);
    }
}

void wifi_recovery_start(bool (*updating)(void))
{
    update_busy=updating;
    if (!s_events || rescue_lock) return;
    const gpio_config_t cfg={.pin_bit_mask=1ULL<<GPIO_NUM_9,.mode=GPIO_MODE_INPUT,
        .pull_up_en=GPIO_PULLUP_ENABLE,.intr_type=GPIO_INTR_DISABLE};
    if (gpio_config(&cfg)!=ESP_OK) return;
    rescue_lock=xSemaphoreCreateMutex();
    if (!rescue_lock || xTaskCreate(recovery_loop,"wifi_recover",4096,NULL,2,NULL)!=pdPASS) {
        if (rescue_lock) vSemaphoreDelete(rescue_lock);
        rescue_lock=NULL;
        log_line("换网任务创建失败");
    }
}

/* Caller owns rescue_lock. Trial and rollback share the exact SSID, security and IP checks. */
static bool switch_locked(const char *ssid,const char *pass,const char *auth,char ip[16],bool manual)
{
    s_trial=true;
    esp_timer_stop(s_reconnect_timer);
    s_switched=false;
    if(manual){rescue.manual=true;rescue.opened=now_ms();}
    wifi_config_t old={0}, next={0};
    bool have_old=esp_wifi_get_config(WIFI_IF_STA,&old)==ESP_OK;
    bool ok=false;
    if (have_old) {
        memcpy(next.sta.ssid,ssid,strlen(ssid));
        memcpy(next.sta.password,pass,strlen(pass));
        dc_security(&next.sta,auth);
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
        xEventGroupClearBits(s_events,WIFI_CONNECTED_BIT|WIFI_TRIAL_FAILED);
        esp_netif_dhcpc_start(s_netif);
        if (esp_wifi_set_config(WIFI_IF_STA,&next)==ESP_OK && esp_wifi_connect()==ESP_OK) {
            EventBits_t b=xEventGroupWaitBits(s_events,WIFI_CONNECTED_BIT|WIFI_TRIAL_FAILED,pdFALSE,pdFALSE,pdMS_TO_TICKS(18000));
            wifi_ap_record_t current={0};
            ok=(b & WIFI_CONNECTED_BIT) && esp_wifi_sta_get_ap_info(&current)==ESP_OK &&
               !strcmp((const char *)current.ssid,ssid) && strcmp(wifi_ip(),"0.0.0.0") &&
               dc_matches(current.authmode,pass,auth) && (!manual || wifi_save_credentials(ssid,pass,auth)==ESP_OK);
        }
        if (ok && !manual) {
            int idx=dc_find(&profiles,ssid);
            use_pair(&profiles.entries[idx]);
            log_line("Wi-Fi 已自动连接优先级 %d，地址 http://%s/",idx+1,wifi_ip());
        } else if (ok) {
            strlcpy(ip,wifi_ip(),16);
            app_config_t *cfg=config_lock();
            if (cfg->net_static) {cfg->net_static=false;config_save_locked();}
            config_unlock();
            s_switched=true;
            rescue.manual=false;
            rescue.opened=now_ms();
            log_line("已切换 Wi-Fi，管理地址 http://%s/", ip);
        } else {
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_wifi_set_config(WIFI_IF_STA,&old);
            wifi_apply_net_config();
            esp_wifi_connect();
            log_line("换网失败，保留原有网络设置");
        }
    }
    explicit_bzero(&old,sizeof(old));
    explicit_bzero(&next,sizeof(next));
    s_trial=false;
    if (!wifi_connected()) esp_timer_start_once(s_reconnect_timer,3*1000*1000);
    return ok;
}

bool wifi_change_network(const char *ssid,const char *pass,const char *auth,char ip[16])
{
    if (!rescue_lock || !s_rescue_up || !*ssid || strlen(ssid)>32 || strlen(pass)>64 ||
        xSemaphoreTake(rescue_lock,0)!=pdTRUE) return false;
    bool allowed=s_rescue_up && (!s_help || (!s_switched &&
        now_ms()-rescue.help_start < (DC_HELP_LIFE-21u)*1000u));
    bool ok=allowed && switch_locked(ssid,pass,auth,ip,true);
    xSemaphoreGive(rescue_lock);
    return ok;
}

static bool fixed_ip(void)
{
    app_config_t *cfg=config_lock();
    bool fixed=cfg->net_static;
    config_unlock();
    return fixed;
}

bool wifi_saved_list(wifi_saved_t *out)
{
    if(!rescue_lock || xSemaphoreTake(rescue_lock,0)!=pdTRUE)return false;
    out->fixed=fixed_ip();
    out->current=wifi_connected()?dc_find(&profiles,s_ssid):-1;
    out->count=profiles.count;
    for(int i=0;i<out->count;i++){
        saved_pair_t *v=&profiles.entries[i];
        strlcpy(out->rows[i].ssid,v->ssid,sizeof(out->rows[i].ssid));
        out->rows[i].protected_net=v->pass[0]!=0;
        out->rows[i].wpa3=v->wpa3;
    }
    xSemaphoreGive(rescue_lock);
    return true;
}

const char *wifi_saved_edit(const char *action,const char *ssid,const char *pass,bool wpa3)
{
    if(!rescue_lock || xSemaphoreTake(rescue_lock,0)!=pdTRUE)return "换网中，请稍后重试";
    const char *err=NULL;
    dc_profiles_t next=profiles;
    int i=dc_find(&next,ssid);
    bool save=true;
    if(s_rescue_up || s_trial || rescue_request || requested>=0)err="请等换网结束后操作";
    else if(!*ssid || strlen(ssid)>32)err="网络名称长度不正确";
    else if(!strcmp(action,"save")){
        size_t n=strlen(pass);
        if(!strcmp(ssid,s_ssid))err="当前网络请通过换网热点试连后修改";
        else if(n<8 || n>63)err="备用网络需要 8–63 字节的密码";
        else if(i>=0 && next.entries[i].wpa3 && !wpa3)err="原网络仅限 WPA3，如要更改请先删除";
        else{
            saved_pair_t v={.wpa3=wpa3};
            strlcpy(v.ssid,ssid,sizeof(v.ssid));
            strlcpy(v.pass,pass,sizeof(v.pass));
            if(!dc_put(&next,&v,false))err="最多 4 个网络，请先删除不用的网络";
            explicit_bzero(&v,sizeof(v));
        }
    }else if(i<0)err="未找到该网络，请刷新";
    else if(!strcmp(action,"remove")){
        if(!strcmp(ssid,s_ssid) || next.count==1)err="不能删除当前网络或唯一网络";
        else dc_remove(&next,i);
    }else if(!strcmp(action,"prefer")){
        saved_pair_t v=next.entries[i];
        if(!v.pass[0])err="仅加密网络可设为自动连接的首选";
        else dc_put(&next,&v,true);
        explicit_bzero(&v,sizeof(v));
    }else if(!strcmp(action,"trial")){
        save=false;
        if(fixed_ip() || !strcmp(ssid,s_ssid) || !next.entries[i].pass[0] ||
           dc_find(&profiles,s_ssid)!=0)err="请从使用 DHCP 的首选网络试连加密备用网络";
        else { requested=i;request_at=now_ms(); }
    }else err="未知操作";
    if(!err && save && persist_profiles(&next)!=ESP_OK)err="配置未能保存，请检查存储";
    explicit_bzero(&next,sizeof(next));
    xSemaphoreGive(rescue_lock);
    return err;
}

static uint8_t stronger_profiles(int current)
{
    wifi_scan_config_t scan={0};
    scan.scan_time.active.min=35;
    scan.scan_time.active.max=75;
    if(esp_wifi_scan_start(&scan,true)!=ESP_OK)return 0;
    wifi_ap_record_t ap;
    uint8_t strong=0;
    while(esp_wifi_scan_get_ap_record(&ap)==ESP_OK){
        if(ap.rssi<DC_RETURN_DBM)continue;
        int i=dc_find(&profiles,(const char *)ap.ssid);
        if(i<0 || i>=current)continue;
        const saved_pair_t *v=&profiles.entries[i];
        if(v->pass[0] && dc_matches(ap.authmode,v->pass,v->wpa3?"wpa3":"manual"))strong|=1u<<i;
    }
    esp_wifi_clear_ap_list();
    return strong;
}

static void auto_roam(uint32_t tick)
{
    int current=dc_find(&profiles,s_ssid);
    bool online=wifi_connected();
    int target=-1;
    if(requested>=0){
        if(tick-request_at<1800u)return; // let the HTTP response leave before switching
        target=requested;
        requested=-1;
        if(!online || current!=0 || fixed_ip())return;
    }else{
        if(!dc_due(&roam,online,current,tick) || fixed_ip())return;
        uint8_t seen=online?stronger_profiles(current):0;
        if(online!=wifi_connected())return;
        target=dc_next(&roam,&profiles,current,online,seen,tick);
    }
    if(target<0 || target>=profiles.count || target==current)return;
    const saved_pair_t *v=&profiles.entries[target];
    bool ok=switch_locked(v->ssid,v->pass,v->wpa3?"wpa3":"manual",NULL,false);
    roam.checked=now_ms();
    roam.online=wifi_connected();
    roam.candidate=-1;
    if(!ok)dc_failed(&roam,target,roam.checked);
}
