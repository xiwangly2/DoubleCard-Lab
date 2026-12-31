#include "net/scan.h"
#include "core/util.h"
#include "esp_timer.h"
#include "net/wifi.h"
#include "net/recovery.h"
#include <stdlib.h>

extern const char _binary_networks_js_start[];
static const char *mode(wifi_auth_mode_t auth)
{
    switch(auth) {
        case WIFI_AUTH_OPEN: return "open";
        case WIFI_AUTH_WPA2_PSK:
        case WIFI_AUTH_WPA_WPA2_PSK: return "wpa2";
        case WIFI_AUTH_WPA3_PSK: return "wpa3";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "mixed";
        case WIFI_AUTH_OWE: return "owe";
        case WIFI_AUTH_WPA2_ENTERPRISE:
        case WIFI_AUTH_WPA3_ENTERPRISE:
        case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
        case WIFI_AUTH_WPA3_ENT_192: return "enterprise";
        default: return "unsupported";
    }
}

esp_err_t dc_scan_script(httpd_req_t *req)
{
    httpd_resp_set_type(req,"application/javascript; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return httpd_resp_sendstr(req,_binary_networks_js_start);
}

typedef struct { char name[33]; const char *mode; } seen_t;
esp_err_t dc_scan_response(httpd_req_t *req)
{
    /* A single httpd task serializes scans. Read records one by one to bound RAM. */
    static int64_t previous;
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_type(req,"application/json; charset=utf-8");
    int64_t now=esp_timer_get_time();
    if (wifi_recovery_busy() || (previous && now-previous<4000000))
        return httpd_resp_sendstr(req,"{\"busy\":true}");
    previous=now;
    wifi_scan_config_t cfg={0};
    cfg.scan_time.active.min=45;
    cfg.scan_time.active.max=110;
    if (!wifi_scan_acquire())return httpd_resp_sendstr(req,"{\"busy\":true}");
    if (esp_wifi_scan_start(&cfg,true)!=ESP_OK){
        wifi_scan_release();
        return httpd_resp_sendstr(req,"{\"busy\":true}");
    }
    seen_t seen[20];
    unsigned used=0;
    sbuf_t out;
    sbuf_init(&out);
    sbuf_append(&out,"[");
    wifi_ap_record_t ap;
    while (used<20 && esp_wifi_scan_get_ap_record(&ap)==ESP_OK) {
        const char *name=(const char *)ap.ssid;
        const char *auth=mode(ap.authmode);
        if (!*name || !util_is_valid_utf8(name)) continue;
        bool dup=false;
        for(unsigned i=0;i<used;i++)
            if(!strcmp(seen[i].name,name) && !strcmp(seen[i].mode,auth)) {dup=true;break;}
        if (dup) continue;
        strlcpy(seen[used].name,name,sizeof(seen[used].name));
        seen[used].mode=auth;
        if (used++) sbuf_append_char(&out,',');
        sbuf_append(&out,"{\"ssid\":\"");
        util_json_escape(&out,name);
        sbuf_printf(&out,"\",\"mode\":\"%s\",\"channel\":%u,\"rssi\":%d}",auth,ap.primary,ap.rssi);
    }
    esp_wifi_clear_ap_list();
    wifi_scan_release();
    sbuf_append(&out,"]");
    esp_err_t rc=httpd_resp_sendstr(req,out.oom?"{\"busy\":true}":sbuf_cstr(&out));
    sbuf_free(&out);
    return rc;
}
