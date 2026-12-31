#pragma once
#include "esp_err.h"

/** 启动首次设置。热点密码只通过本地 USB 输出，完成后自动重启。 */
esp_err_t wifi_portal_start(void);
const char *wifi_portal_ssid(void);
