#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/log.h"
#include "core/sbuf.h"
#include "core/util.h"
#include "esim/esim.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modem/modem.h"
#include "web_internal.h"

/* eSIM 管理：EID/配置列表、启用、删除、APDU 透传。 */
/* ---- eSIM 管理 ---- */

#define ESIM_APDU_HEX_MAX 520 /* 255 字节 APDU → 510 个十六进制字符 + NUL */

static void esim_reset_task(void *arg)
{
    const int slot = (int)(intptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(2000));
    log_line("eSIM 已切换，软重启模组以重新注册网络");
    modem_soft_reset(slot, 90000);
    modem_busy_end(slot); /* 与 enable 处的 modem_busy_begin 成对 */
    vTaskDelete(NULL);
}

static void esim_json_fail(sbuf_t *out, int slot)
{
    sbuf_append(out, "{\"success\":false,\"message\":\"");
    util_json_escape(out, esim_last_error(slot));
    sbuf_append(out, "\"}");
}

static void esim_async(web_async_ctx_t *ctx, sbuf_t *out, const char **content_type)
{
    (void)content_type;
    const int slot = ctx->slot;
    /* 切卡后的软重启窗口（modem_busy 仍持有）不要去碰 eUICC：通道随时会被复位 */
    if (modem_busy(slot)) {
        sbuf_append(out, "{\"success\":false,\"message\":\"该卡模组正在重启或切卡，请稍后重试\"}");
        return;
    }
    if (strcmp(ctx->arg3, "delete") == 0) {
        esim_err_t e = esim_delete_profile(slot, ctx->arg1);
        if (e != ESIM_OK) {
            esim_json_fail(out, slot);
            log_line("eSIM 删除失败：%s", esim_last_error(slot));
            return;
        }
        sbuf_append(out, "{\"success\":true,\"message\":\"已删除该配置\"}");
        return;
    }
    if (strcmp(ctx->arg3, "enable") == 0) {
        int ecc = -1;
        /* 锁序：先全局 eSIM 事务锁，再本槽 modem_busy。事务锁覆盖启用
         * 操作本身；随后 20 秒的软重启驻网不再占用它（只占 modem_busy）。 */
        if (!esim_txn_begin()) {
            sbuf_append(out, "{\"success\":false,\"message\":\"eSIM 正忙，请稍后再试\"}");
            log_line("eSIM 切换被拒绝：另一个 eSIM 事务正在进行");
            return;
        }
        /* 切卡 + 随后的软重启驻网期间请网络守护暂停自愈（与 sched 切卡同理）；
         * 用 try_begin 与定时切卡互斥：已有切卡流程在跑就直接拒绝，
         * 两个流程同时切卡/复位同一模组必然互撞 */
        if (!modem_busy_try_begin(slot)) {
            esim_txn_end();
            sbuf_append(out, "{\"success\":false,\"message\":\"正在执行其它切卡操作，请稍后重试\"}");
            log_line("eSIM 切换被拒绝：已有切卡流程在进行中");
            return;
        }
        /* 先按「带刷新」切；有的模组会回 CAT busy（5），再按不带刷新重试 */
        esim_err_t e = esim_enable_profile(slot, ctx->arg1, true, &ecc);
        if (e == ESIM_ERR_CARD && ecc == 5) {
            log_line("eSIM 切换返回 CAT busy，改为不带刷新重试");
            e = esim_enable_profile(slot, ctx->arg1, false, &ecc);
        }
        if (e != ESIM_OK) {
            modem_busy_end(slot);
            esim_txn_end();
            esim_json_fail(out, slot);
            log_line("eSIM 切换失败：%s", esim_last_error(slot));
            return;
        }
        sbuf_append(out, "{\"success\":true,\"message\":\"已切换，模组正在重新注册网络（约 20 秒）\"}");
        esim_txn_end();
        if (xTaskCreate(esim_reset_task, "esim_reset", 3072, (void *)(intptr_t)slot, 4, NULL) != pdPASS) {
            modem_busy_end(slot);
            log_line("eSIM 切换成功，但创建重启任务失败，请手动重启模组");
        }
        return;
    }

    char eid[40] = {0};
    esim_profile_t *list = calloc(ESIM_MAX_PROFILES, sizeof(*list));
    if (!list) {
        sbuf_append(out, "{\"success\":false,\"message\":\"内存不足，请稍后重试\"}");
        return;
    }
    int count = -1;
    esim_err_t eid_err = esim_read_all(slot, eid, sizeof(eid), list, ESIM_MAX_PROFILES, &count);

    /* 普通 SIM 开不出 ISD-R 通道时返回专用错误码，页面据此显示「非 eUICC」，
     * 与“模组不支持 / 飞行模式 / 无卡”区分开。 */
    bool no_euicc = (eid_err == ESIM_ERR_NO_EUICC);
    sbuf_printf(out, "{\"success\":true,\"supported\":%s,\"euicc\":%s,\"eid\":\"",
                esim_supported(slot) ? "true" : "false", no_euicc ? "false" : "true");
    util_json_escape(out, eid);
    sbuf_printf(out, "\",\"busy\":%s,\"profiles\":[", esim_busy(slot) ? "true" : "false");
    if (count > 0) {
        for (int i = 0; i < count; i++) {
            if (i) {
                sbuf_append(out, ",");
            }
            sbuf_append(out, "{\"iccid\":\"");
            util_json_escape(out, list[i].iccid);
            sbuf_append(out, "\",\"aid\":\"");
            util_json_escape(out, list[i].aid);
            sbuf_append(out, "\",\"name\":\"");
            util_json_escape(out, list[i].name);
            sbuf_append(out, "\",\"provider\":\"");
            util_json_escape(out, list[i].provider);
            sbuf_printf(out, "\",\"state\":%d,\"class\":%d}", list[i].state, list[i].profile_class);
        }
    }
    sbuf_append(out, "],\"message\":\"");
    if (count < 0 || eid_err != ESIM_OK) {
        util_json_escape(out, esim_last_error(slot));
    }
    sbuf_append(out, "\"}");
    free(list);
}

esp_err_t handler_esim(httpd_req_t *req)
{
    if (!web_require_auth(req)) {
        return ESP_OK;
    }
    char sim_s[8] = {0};
    web_query_get(req, "sim", sim_s, sizeof(sim_s));
    int slot = 0;
    if (!web_sim_value_to_slot(sim_s, &slot)) {
        web_sim_reject(req);
        return ESP_OK;
    }
    web_spawn_async3_ex_slot(req, esim_async, "", "", "list", 4096, (uint8_t)slot);
    return ESP_OK;
}

esp_err_t handler_esim_enable(httpd_req_t *req)
{
    if (!web_require_auth(req)) {
        return ESP_OK;
    }
    char *body = web_read_body(req);
    char id[48] = {0};
    char action[16] = {0};
    char sim_s[8] = {0};
    bool got = web_form_get(body, "id", id, sizeof(id));
    web_form_get(body, "action", action, sizeof(action));
    if (!web_query_get(req, "sim", sim_s, sizeof(sim_s)) && body) {
        web_form_get(body, "sim", sim_s, sizeof(sim_s));
    }
    free(body);
    int slot = 0;
    if (!web_sim_value_to_slot(sim_s, &slot)) {
        web_sim_reject(req);
        return ESP_OK;
    }
    const bool del = strcmp(action, "delete") == 0;
    if (!got || !id[0]) {
        web_send_json(req, false, del ? "缺少要删除的 ICCID / AID" : "缺少要切换的 ICCID / AID");
        return ESP_OK;
    }
    if (esim_busy(slot)) {
        web_send_json(req, false, "eSIM 正忙，请稍后再试");
        return ESP_OK;
    }
    web_spawn_async3_ex_slot(req, esim_async, id, "", del ? "delete" : "enable", 4096,
                             (uint8_t)slot);
    return ESP_OK;
}

/**
 * 原始 APDU 透传：给 PC 上的 lpac 用（tools/esim_bridge.py）。
 * 表单：func=connect|logic_channel_open|logic_channel_close|transmit|disconnect
 *       param=<AID 十六进制 | 通道号十六进制 | APDU 十六进制>
 * 返回：{"success":true,"ecode":<通道号/0>,"data":"<应答十六进制>"}
 */
esp_err_t handler_esim_apdu(httpd_req_t *req)
{
    if (!web_require_auth(req)) {
        return ESP_OK;
    }
    char *body = web_read_body(req);
    char func[32] = {0};
    char sim_s[8] = {0};
    if (!web_query_get(req, "sim", sim_s, sizeof(sim_s)) && body) {
        web_form_get(body, "sim", sim_s, sizeof(sim_s));
    }
    bool got_func = body && web_form_get(body, "func", func, sizeof(func));
    int slot = 0;
    if (!web_sim_value_to_slot(sim_s, &slot)) {
        free(body);
        web_sim_reject(req);
        return ESP_OK;
    }
    if (modem_busy(slot)) {
        free(body);
        web_send_json(req, false, "该卡模组正在重启或切卡，请稍后重试");
        return ESP_OK;
    }
    if (!got_func) {
        free(body);
        web_send_json(req, false, "缺少 func");
        return ESP_OK;
    }
    char *param = calloc(1, 600);
    if (!param) {
        free(body);
        web_send_json(req, false, "内存不足");
        return ESP_OK;
    }
    web_form_get(body, "param", param, 600);
    free(body);

    sbuf_t out;
    sbuf_init(&out);
    int ecode = 0;
    bool ok = true;
    char *data = NULL;

    if (strcmp(func, "connect") == 0 || strcmp(func, "disconnect") == 0) {
        /* 连接/断开只做状态检查；真正的逻辑通道由 logic_channel_open 建立 */
    } else if (strcmp(func, "logic_channel_open") == 0) {
        int ch = 0;
        if (esim_channel_open(slot, param, &ch) == ESIM_OK) {
            ecode = ch;
        } else {
            ok = false;
        }
    } else if (strcmp(func, "logic_channel_close") == 0) {
        int ch = (int)strtol(param, NULL, 16);
        if (ch > 0) {
            esim_channel_close(slot, ch);
        } else {
            ok = false;
        }
    } else if (strcmp(func, "transmit") == 0) {
        int ch = esim_last_channel(slot);
        if (ch <= 0) {
            ok = false;
        } else {
            data = calloc(1, ESIM_APDU_HEX_MAX);
            if (!data || esim_transmit(slot, ch, param, data, ESIM_APDU_HEX_MAX, NULL) != ESIM_OK) {
                ok = false;
            }
        }
    } else {
        ok = false;
    }

    if (!ok) {
        sbuf_append(&out, "{\"success\":false,\"message\":\"");
        util_json_escape(&out, esim_last_error(slot));
        sbuf_append(&out, "\"}");
    } else {
        sbuf_printf(&out, "{\"success\":true,\"ecode\":%d", ecode);
        if (data) {
            sbuf_append(&out, ",\"data\":\"");
            util_json_escape(&out, data);
            sbuf_append(&out, "\"");
        }
        sbuf_append(&out, "}");
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_send(req, sbuf_cstr(&out), out.len);
    sbuf_free(&out);
    free(data);
    free(param);
    return ESP_OK;
}
