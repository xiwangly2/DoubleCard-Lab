#include "web_internal.h"
#include "core/inbox.h"
#include "core/util.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static esp_err_t fail(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    web_send_json(req, false, message);
    return ESP_OK;
}

static bool number(const char *s, uint32_t *out)
{
    if (!s || !*s || strspn(s, "0123456789") != strlen(s)) return false;
    errno = 0;
    unsigned long v = strtoul(s, NULL, 10);
    if (errno || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static bool parameter(httpd_req_t *req, const char *key, uint32_t *out)
{
    char value[32];
    return !web_query_get(req, key, value, sizeof(value)) || number(value, out);
}

static esp_err_t send_buffer(httpd_req_t *req, sbuf_t *out)
{
    esp_err_t result;
    if (out->oom) {
        result = fail(req, "503 Service Unavailable", "请稍后重试");
    } else {
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        result = httpd_resp_send(req, sbuf_cstr(out), out->len);
    }
    sbuf_free(out);
    return result;
}

static esp_err_t inbox_get(httpd_req_t *req)
{
    uint32_t before = 0, id = 0, sim = 0, limit = 6;
    if (!parameter(req, "id", &id) || !parameter(req, "sim", &sim) || sim > 2 ||
        !parameter(req, "before", &before) || !parameter(req, "limit", &limit) ||
        !limit || limit > 8) return fail(req, "400 Bad Request", "分页参数无效");
    box_stats_t st;
    box_stats(&st);
    if (!st.ready) return fail(req, "503 Service Unavailable", "存储分区不可用");
    box_record_t *r = malloc(sizeof(*r));
    if (!r) return fail(req, "503 Service Unavailable", "内存不足");
    sbuf_t out;
    sbuf_init(&out);
    sbuf_printf(&out, "{\"success\":true,\"capacity\":%u,\"count\":%u,\"pending\":%u,"
                "\"failed\":%u,\"lost\":%u,\"damaged\":%u,\"items\":[",
                BOX_COUNT, st.count, st.pending, st.failed, (unsigned)st.lost, (unsigned)st.damaged);
    unsigned n = 0;
    while (n < limit && box_read(id, (int)sim - 1, before, r)) {
        box_payload_t *m = &r->msg;
        uint64_t left = m->plan & r->remaining;
        sbuf_printf(&out, "%s{\"id\":%u,\"sim\":%u,\"type\":\"%s\",\"read\":%s,"
                    "\"pending\":%d,\"failed\":%d,\"sent\":%d,\"sender\":\"",
                    n ? "," : "", (unsigned)m->id, m->slot + 1, m->call ? "call" : "sms",
                    r->reserved ? "false" : "true", __builtin_popcountll(left & r->automatic),
                    __builtin_popcountll(left & ~r->automatic), __builtin_popcountll(m->plan & ~left));
        util_json_escape(&out, m->sender);
        sbuf_append(&out, "\",\"time\":\"");
        util_json_escape(&out, m->stamp);
        if (id) {
            sbuf_append(&out, "\",\"text\":\"");
            util_json_escape(&out, m->text);
        }
        sbuf_append(&out, "\"}");
        before = m->id;
        ++n;
        if (id) break;
    }
    bool more = !id && n == limit && box_read(0, (int)sim - 1, before, r);
    free(r);
    if (id && !n) {
        sbuf_free(&out);
        return fail(req, "404 Not Found", "记录不存在");
    }
    sbuf_printf(&out, "],\"next\":%u}", more ? (unsigned)before : 0);
    return send_buffer(req, &out);
}

static esp_err_t rules_get(httpd_req_t *req)
{
    sbuf_t out;
    sbuf_init(&out);
    sbuf_append(&out, "{\"success\":true,\"routes\":[");
    app_config_t *cfg = config_lock();
    for (int i = -1; i < cfg->channel_count; ++i) {
        const push_channel_t *ch = i < 0 ? NULL : &cfg->channels[i];
        bool enabled = ch ? config_push_channel_valid(ch) : config_mail_active(cfg);
        unsigned d = ch ? (unsigned)i : BOX_EMAIL;
        sbuf_printf(&out, "%s{\"channel\":%u,\"mask\":%u,\"active\":%s,\"name\":\"",
                    ch ? "," : "", i + 1, box_rule(d), enabled ? "true" : "false");
        util_json_escape(&out, ch ? ch->name : "SMTP");
        sbuf_append(&out, "\"}");
    }
    config_unlock();
    sbuf_append(&out, "]}");
    return send_buffer(req, &out);
}

static bool write_guard(httpd_req_t *req)
{
    char header[8];
    return httpd_req_get_hdr_value_str(req, "X-DoubleCard-Request", header, sizeof(header))
           == ESP_OK && strcmp(header, "1") == 0;
}

esp_err_t handler_box_api(httpd_req_t *req)
{
    if (!web_require_auth(req)) return ESP_OK;
    bool rules = strncmp(req->uri, "/api/v1/rules", 13) == 0;
    if (req->method == HTTP_GET) return rules ? rules_get(req) : inbox_get(req);
    if (!write_guard(req)) return fail(req, "403 Forbidden", "缺少操作标记");
    if (!req->content_len || req->content_len > 192) return fail(req, "400 Bad Request", "请求长度无效");
    char *body = web_read_body(req);
    if (!body) return fail(req, "400 Bad Request", "参数为空");
    char a[32], b[32];
    uint32_t value = 0, mask = 0;
    bool ok = web_form_get(body, rules ? "channel" : "id", a, sizeof(a)) &&
              web_form_get(body, rules ? "mask" : "action", b, sizeof(b)) && number(a, &value);
    free(body);
    if (ok && rules) {
        app_config_t *cfg = config_lock();
        ok = value <= (unsigned)cfg->channel_count && number(b, &mask) && mask <= 15;
        config_unlock();
        if (ok) ok = box_set_rule(value ? value - 1 : BOX_EMAIL, (uint8_t)mask);
    } else if (ok) {
        ok = value != 0 && box_action(value, b);
    }
    if (!ok) return fail(req, "409 Conflict", "参数无效、记录忙或无需重试");
    web_send_json(req, true, "已更新");
    return ESP_OK;
}

esp_err_t handler_sms_v1(httpd_req_t *req)
{
    if (!web_require_auth(req)) return ESP_OK;
    if (!write_guard(req)) return fail(req, "403 Forbidden", "缺少操作标记");
    if (req->content_len > 1023 || httpd_req_get_url_query_len(req) != 0)
        return fail(req, "400 Bad Request", "请将参数放在表单正文中");
    return handler_sendsms(req);
}
