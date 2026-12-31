#include "net/wifi_portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/inbox.h"
#include "core/util.h"
#include "esp_check.h"
#include "esp_random.h"
#include "lwip/sockets.h"
#include "net/mdns.h"
#include "nvs.h"
#include "setup_form.h"
#include <strings.h>
#include "core/log.h"
#include "esp_http_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net/wifi.h"

#define PORTAL_AP_MAX 20
#define PORTAL_BODY_MAX 2048

typedef struct {
    char ssid[33];
    int rssi;
} portal_ap_t;

static httpd_handle_t s_server;
static char s_ap_ssid[33];
static portal_ap_t s_aps[PORTAL_AP_MAX];
static int s_ap_count;

static void scan_nearby(void)
{
    s_ap_count = 0;
    wifi_scan_config_t cfg = {0};
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) {
        return;
    }
    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num == 0) {
        return;
    }
    if (num > PORTAL_AP_MAX) {
        num = PORTAL_AP_MAX;
    }
    wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
    if (!recs) {
        return;
    }
    if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
        for (int i = 0; i < (int)num && s_ap_count < PORTAL_AP_MAX; i++) {
            if (recs[i].ssid[0] == '\0') {
                continue;
            }
            bool dup = false;
            for (int j = 0; j < s_ap_count; j++) {
                if (strcmp(s_aps[j].ssid, (const char *)recs[i].ssid) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            snprintf(s_aps[s_ap_count].ssid, sizeof(s_aps[s_ap_count].ssid), "%s",
                     (const char *)recs[i].ssid);
            s_aps[s_ap_count].rssi = recs[i].rssi;
            s_ap_count++;
        }
        /* 信号强的排前面，一眼就能认出家里的网络 */
        for (int i = 1; i < s_ap_count; i++) {
            portal_ap_t cur = s_aps[i];
            int j = i - 1;
            while (j >= 0 && s_aps[j].rssi < cur.rssi) {
                s_aps[j + 1] = s_aps[j];
                j--;
            }
            s_aps[j + 1] = cur;
        }
    }
    free(recs);
}

/* 只在首次配网时运行。连接路由器期间保留热点，成功后留出记录地址的时间。 */
extern const char _binary_setup_html_start[];
static char address[16], hostname[33];
static esp_netif_t *sta;

static bool on_setup_ap(httpd_req_t *req)
{
    struct sockaddr_in local = {0};
    socklen_t len = sizeof(local);
    esp_netif_ip_info_t ap;
    esp_netif_t *net = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    return net && esp_netif_get_ip_info(net, &ap) == ESP_OK &&
           getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &len) == 0 &&
           local.sin_family == AF_INET && local.sin_addr.s_addr == ap.ip.addr;
}

static esp_err_t response(httpd_req_t *req, const char *error)
{
    char json[288];
    if (error) {
        httpd_resp_set_status(req, "400 Bad Request");
        snprintf(json, sizeof(json), "{\"saved\":false,\"error\":\"%s\"}", error);
    } else {
        snprintf(json, sizeof(json), "{\"saved\":%s,\"ip\":\"%s\",\"host\":\"%s\"}",
                 *address ? "true" : "false", address, hostname);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t handler_get(httpd_req_t *req)
{
    if (!on_setup_ap(req)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Setup AP only");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!strcmp(req->uri, "/result")) return response(req, NULL);
    if (!strcmp(req->uri, "/scan")) {
        sbuf_t out;
        sbuf_init(&out);
        sbuf_append(&out,"[");
        for (int i = 0; i < s_ap_count; ++i) {
            if (i) sbuf_append_char(&out, ',');
            sbuf_append_char(&out,'"');
            util_json_escape(&out, s_aps[i].ssid);
            sbuf_append_char(&out,'"');
        }
        sbuf_append(&out,"]");
        httpd_resp_set_type(req, "application/json");
        esp_err_t rc=httpd_resp_sendstr(req, out.oom ? "[]" : sbuf_cstr(&out));
        sbuf_free(&out);
        return rc;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req,"X-Frame-Options","DENY");
    return httpd_resp_sendstr(req, _binary_setup_html_start);
}

static bool connect_trial(const setup_form_t *f, char *ip, size_t cap)
{
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, f->ssid, strlen(f->ssid));
    memcpy(cfg.sta.password, f->pass, strlen(f->pass));
    cfg.sta.threshold.authmode = f->pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    bool valid = esp_wifi_set_config(WIFI_IF_STA, &cfg) == ESP_OK;
    explicit_bzero(&cfg,sizeof(cfg));
    if (!valid || esp_wifi_connect() != ESP_OK) return false;
    for (unsigned i=0;i<72;i++) {
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_netif_ip_info_t info = {0};
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
            !strcmp((const char *)ap.ssid, f->ssid) &&
            esp_netif_is_netif_up(sta) && esp_netif_get_ip_info(sta, &info)==ESP_OK && info.ip.addr) {
            snprintf(ip,cap,IPSTR,IP2STR(&info.ip));
            return true;
        }
    }
    esp_wifi_disconnect();
    return false;
}

/* 先记录安装未完成状态。写入失败或断电时重新进入向导，不能带半套配置上线。 */
static esp_err_t persist(const setup_form_t *f)
{
    nvs_handle_t h;
    esp_err_t err=nvs_open("sms_config",NVS_READWRITE,&h);
    if (err!=ESP_OK) return err;
    config_lock();
#define STEP(call) do { if (err == ESP_OK) err = (call); } while (0)
    STEP(nvs_set_u8(h,"dcPending",1));
    STEP(nvs_commit(h));
    STEP(wifi_save_credentials(f->ssid,f->pass));
    STEP(nvs_set_u8(h,"netStatic",0));
    if (f->hook[0]) {
        if (err==ESP_OK && !box_set_rule(0,(uint8_t)f->mask)) err=ESP_FAIL;
        STEP(nvs_set_u8(h,"push0type",PUSH_TYPE_FEISHU));
        STEP(nvs_set_str(h,"push0name","飞书"));
        STEP(nvs_set_str(h,"push0url",f->hook));
        STEP(nvs_set_str(h,"push0k1",f->sign));
        STEP(nvs_set_str(h,"push0k2",f->style));
        STEP(nvs_set_u8(h,"push0en",1));
    } else {
        STEP(nvs_set_u8(h,"push0en",0));
        STEP(nvs_set_str(h,"push0url",""));
        STEP(nvs_set_str(h,"push0k1",""));
        STEP(nvs_set_str(h,"push0k2",""));
    }
    STEP(nvs_set_str(h,"webUser",DEFAULT_WEB_USER));
    STEP(nvs_set_str(h,"webPass",f->admin));
    STEP(nvs_commit(h));
    STEP(nvs_set_u8(h,"dcPending",0));
    STEP(nvs_commit(h));
#undef STEP
    config_unlock();
    nvs_close(h);
    return err;
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(30000));
    esp_restart();
}

static esp_err_t handler_save(httpd_req_t *req)
{
    char marker[8];
    if (!on_setup_ap(req) ||
        httpd_req_get_hdr_value_str(req,"X-DoubleCard-Setup",marker,sizeof(marker))!=ESP_OK ||
        strcmp(marker,"1")) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Setup AP only");
    if (*address) return response(req,NULL);
    if (!req->content_len || req->content_len > PORTAL_BODY_MAX) return response(req,"输入长度不正确");
    char *body=calloc(req->content_len+1,1);
    if (!body) return response(req,"内存不足，请稍后重试");
    size_t got=0;
    while (got < req->content_len) {
        int n=httpd_req_recv(req,body+got,req->content_len-got);
        if (n<=0) break;
        got+=(size_t)n;
    }
    setup_form_t form={0};
    const char *error = got==req->content_len && strlen(body)==got ?
                        setup_parse(body,&form) : "表单不完整，请重试";
    explicit_bzero(body,req->content_len);
    free(body);
    char ip[16]={0};
    if (!error && !connect_trial(&form, ip, sizeof(ip))) error="未取得地址。请核对网络、密码和 2.4 GHz 信号后重试。";
    if (!error && persist(&form)!=ESP_OK) error="保存失败，请重试";
    explicit_bzero(&form,sizeof(form));
    if (error) return response(req,error);
    strlcpy(address,ip,sizeof(address));
    net_device_name(hostname,sizeof(hostname));
    for (char *p=hostname; *p; ++p) if (!isalnum((unsigned char)*p) && *p!='-') {hostname[0]=0;break;}
    log_line("首次设置完成，管理地址 http://%s/", address);
    esp_err_t result = response(req,NULL);
    if (xTaskCreate(reboot_task,"setup_exit",2048,NULL,3,NULL)!=pdPASS) {
        log_line("请手动按 EN 重启，已保存配置");
    }
    return result;
}

esp_err_t wifi_portal_start(void)
{
    if (s_server) return ESP_OK;
    ESP_RETURN_ON_ERROR(esp_netif_init(),"setup","netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(),"setup","event loop");
    sta=esp_netif_create_default_wifi_sta();
    if (!sta || !esp_netif_create_default_wifi_ap()) return ESP_FAIL;
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init),"setup","init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM),"setup","temporary settings");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA),"setup","STA");
    ESP_RETURN_ON_ERROR(esp_wifi_start(),"setup","radio");
    /* 无线电启动后生成每次启动独立的临时 WPA2 密码，只输出到物理 USB。 */
    uint8_t mac[6]={0};
    ESP_RETURN_ON_ERROR(esp_wifi_get_mac(WIFI_IF_STA,mac),"setup","MAC");
    snprintf(s_ap_ssid,sizeof(s_ap_ssid),"DoubleCard-%02X%02X",mac[4],mac[5]);
    uint8_t s_pin[12];
    esp_fill_random(s_pin,sizeof(s_pin));
    scan_nearby();
    ESP_RETURN_ON_ERROR(esp_wifi_stop(),"setup","stop STA");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA),"setup","APSTA");
    wifi_config_t ap={0};
    strlcpy((char *)ap.ap.ssid,s_ap_ssid,sizeof(ap.ap.ssid));
    ap.ap.channel=6;
    ap.ap.max_connection=1;
    ap.ap.authmode=WIFI_AUTH_WPA2_PSK;
    const char letters[]="ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    /* 扫描前的 RF 随机数，停止 STA 后不重新取熵。 */
    for (int i=0;i<12;i++) ap.ap.password[i]=letters[s_pin[i]&31];
    explicit_bzero(s_pin,sizeof(s_pin));
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP,&ap),"setup","AP");
    ESP_RETURN_ON_ERROR(esp_wifi_start(),"setup","start");
    httpd_config_t cfg=HTTPD_DEFAULT_CONFIG();
    cfg.stack_size=8192;
    cfg.max_open_sockets=3;
    cfg.lru_purge_enable=true;
    cfg.uri_match_fn=httpd_uri_match_wildcard;
    ESP_RETURN_ON_ERROR(httpd_start(&s_server,&cfg),"setup","web");
    httpd_uri_t save={.uri="/save",.method=HTTP_POST,.handler=handler_save};
    httpd_uri_t pages={.uri="/*",.method=HTTP_GET,.handler=handler_get};
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server,&save),"setup","/save");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server,&pages),"setup","pages");
    /* 不进入 log_line 的 Web 日志环。 */
    printf("\nDC_SETUP %s %s http://192.168.4.1/\n",s_ap_ssid,ap.ap.password);
    fflush(stdout);
    explicit_bzero(&ap,sizeof(ap));
    return ESP_OK;
}

const char *wifi_portal_ssid(void) { return s_ap_ssid; }
