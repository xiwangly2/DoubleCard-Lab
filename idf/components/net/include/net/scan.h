#pragma once
#include "esp_http_server.h"
#include "esp_wifi.h"
#include <string.h>

static inline void dc_security(wifi_sta_config_t *sta, const char *security)
{
    sta->threshold.authmode = !sta->password[0] ? WIFI_AUTH_OPEN :
        !strcmp(security,"wpa3") ? WIFI_AUTH_WPA3_PSK : WIFI_AUTH_WPA2_PSK;
    sta->sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    sta->pmf_cfg.capable=true;
    sta->pmf_cfg.required=sta->threshold.authmode==WIFI_AUTH_WPA3_PSK;
}

static inline bool dc_matches(wifi_auth_mode_t auth, const char *password, const char *security)
{
    if (!password[0]) return auth==WIFI_AUTH_OPEN;
    if (!strcmp(security,"wpa3")) return auth==WIFI_AUTH_WPA3_PSK;
    return auth==WIFI_AUTH_WPA2_PSK || auth==WIFI_AUTH_WPA_WPA2_PSK ||
           auth==WIFI_AUTH_WPA2_WPA3_PSK || auth==WIFI_AUTH_WPA3_PSK;
}
esp_err_t dc_scan_response(httpd_req_t *req);
esp_err_t dc_scan_script(httpd_req_t *req);
