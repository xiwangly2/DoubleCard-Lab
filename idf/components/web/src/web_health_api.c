#include <stdio.h>

#include "core/health.h"
#include "core/sbuf.h"
#include "core/util.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "web_internal.h"

/* 稳定性仪表：一次只读快照，任务数组由 health_task_snapshot 临时分配后释放。 */
esp_err_t handler_health(httpd_req_t *req)
{
    if (!web_require_auth(req)) {
        return ESP_OK;
    }
    esp_reset_reason_t reason = esp_reset_reason();
    int64_t uptime_s = esp_timer_get_time() / 1000000;

    sbuf_t out;
    sbuf_init(&out);
    sbuf_printf(&out, "{\"success\":true,\"uptime_s\":%lld,\"reset_reason\":\"",
                (long long)uptime_s);
    util_json_escape(&out, health_reset_reason_text(reason));
    sbuf_printf(&out, "\",\"reset_code\":%d,\"boot_count\":%u,\"version\":\"", (int)reason,
                (unsigned)health_boot_count());
    util_json_escape(&out, health_version());
    sbuf_printf(&out, "\",\"profile\":\"%s\",\"heap_free\":%u,\"heap_min\":%u,"
                      "\"heap_largest\":%u,\"tasks\":{",
                health_profile_name(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    health_task_t tasks[HEALTH_TASK_MAX];
    int n = health_task_snapshot(tasks, HEALTH_TASK_MAX);
    for (int i = 0; i < n; i++) {
        sbuf_printf(&out, "%s\"%s\":%u", i ? "," : "", tasks[i].name,
                    (unsigned)tasks[i].high_water_words);
    }
    sbuf_append(&out, "}}");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, sbuf_cstr(&out), out.len);
    sbuf_free(&out);
    return ESP_OK;
}
