#pragma once
#include <stdbool.h>
#include "esp_http_server.h"
#include "esp_netif.h"

bool dc_ap_socket(int fd);
bool dc_portal_canonical(httpd_req_t *req);
esp_err_t dc_portal_redirect(httpd_req_t *req);
void dc_captive_start(esp_netif_t *ap);
void dc_captive_stop(void);
