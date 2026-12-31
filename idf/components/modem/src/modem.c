#include "modem/modem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/log.h"
#include "core/util.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "modem/at_client.h"
#include "modem/modem_hw.h"
#include "modem/modem_internal.h"
#include "modem/modem_log.h"
#include "modem/modem_port.h"
#include "modem/modem_quirks.h"
#include "modem/pdu.h"
#include "modem/sms_assembler.h"

#define MODEM_QUEUE_DEPTH 4
#define MODEM_JOB_ARG_MAX 128
#define MODEM_JOB_TEXT_MAX 1024
#define MODEM_AT_RESP_MAX 4096

#define MODEM_URC_PDU_WAIT_MAX_LINES 16
#define MODEM_URC_PDU_WAIT_MAX_MS 5000

typedef enum {
    JOB_INIT = 0,
    JOB_SEND_SMS,
    JOB_HARD_RESET,
    JOB_SOFT_RESET,
    JOB_AT,
    JOB_PING,
    JOB_HTTP_GET,
    JOB_SIM_UNLOCK,
} modem_job_type_t;

typedef struct {
    modem_job_type_t type;
    char arg[MODEM_JOB_ARG_MAX];
    char text[MODEM_JOB_TEXT_MAX];
    uint32_t timeout_ms;
    bool ok;
    char *result;
    modem_ping_result_t ping;
    modem_http_result_t http;
    SemaphoreHandle_t done;
    volatile bool abandoned; /* 调用方等待超时：作业仍归 worker，由 worker 释放 */
} modem_job_t;

/* 实例数由板级 profile 决定：MODEM_SLOT_MAX 在 modem.h（单卡 1 / 双卡 2）。 */
static modem_ctx_t s_ctx[MODEM_SLOT_MAX];
static modem_call_cb_t s_call_cb; /* P8 来电通知：forwarder 在 modem_start 前注册 */

void modem_set_call_handler(modem_call_cb_t cb)
{
    s_call_cb = cb;
}

/** at_client 来电回调 → modem 层上抛（仅转发，不阻塞、不发 AT）。 */
static void on_at_call(void *user, int slot, const char *caller)
{
    (void)user;
    if (s_call_cb) {
        s_call_cb(slot, caller);
    }
}

modem_ctx_t *modem_ctx_get(int slot)
{
    if (slot < 0 || slot >= MODEM_SLOT_MAX) {
        log_line("[MODEM] 无效 slot=%d（有效范围 0..%d）", slot, MODEM_SLOT_MAX - 1);
        return NULL;
    }
    return &s_ctx[slot];
}

int modem_slot_count(void)
{
    int ports = modem_port_count();
    return ports < MODEM_SLOT_MAX ? ports : MODEM_SLOT_MAX;
}

static modem_job_t *job_new(modem_job_type_t type);
static bool sim_unlock_ctx(modem_ctx_t *ctx);

/* ---- URC：短信上报 ---- */

/* 从 AT+CPIN? 应答里解析出状态字段（READY / SIM PIN / SIM PUK / NOT READY / …）。 */
static bool cpin_parse_status(const char *resp, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    const char *p = resp ? strstr(resp, "+CPIN:") : NULL;
    if (!p) {
        return false;
    }
    p += 6;
    while (*p == ' ') p++;
    size_t n = 0;
    while (p[n] && p[n] != '\r' && p[n] != '\n' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = '\0';
    util_trim(out);
    return out[0] != '\0';
}

/**
 * URC 里收到 `+CPIN: SIM PIN` 时排队一次解锁（不能在这里直接发 AT：
 * URC 回调可能运行在别人的 AT 事务里，重入会打乱应答）。已配置 PIN 才入队。
 */
static void enqueue_sim_unlock_job(modem_ctx_t *ctx)
{
    if (!ctx || !ctx->jobs || ctx->pin_unlock_pending || ctx->pin_attempts >= 2) {
        return;
    }
    char pin[9] = {0};
    bool configured = config_get_sim_pin(ctx->port->slot, pin, sizeof(pin));
    memset(pin, 0, sizeof(pin));
    if (!configured) {
        return;
    }
    modem_job_t *job = job_new(JOB_SIM_UNLOCK);
    if (!job) {
        return;
    }
    modem_job_t *ptr = job;
    if (xQueueSend(ctx->jobs, &ptr, 0) != pdTRUE) {
        free(job);
        return;
    }
    ctx->pin_unlock_pending = true;
}

/**
 * SIM PIN 自动解锁（只在 worker 上下文调用：do_init 或 JOB_SIM_UNLOCK）。
 *
 * - 未配置 PIN：直接返回 true，不发任何 AT、不打日志（默认空 = 原行为）；
 * - 仅当 `AT+CPIN?` 恰为 `SIM PIN` 时尝试；每槽每次启动最多 2 次；
 * - `SIM PUK`/`SIM PUK2` 只报错一次，绝不给 PUK 猜测；
 * - 成功后再查一次 `AT+CPIN?` 确认 READY，并清零计数；
 * - 日志只打印“尝试/成功/失败”与槽号，**任何地方都不打印 PIN**；
 * - `AT+CPIN="…"` 用 at_command_masked，日志里只有掩码，回显行也丢弃。
 */
static bool sim_unlock_ctx(modem_ctx_t *ctx)
{
    if (!ctx) {
        return false;
    }
    char pin[9] = {0};
    if (!config_get_sim_pin(ctx->port->slot, pin, sizeof(pin))) {
        return true; /* 未配置 PIN：保持原行为 */
    }
    if (!config_sim_pin_valid(pin)) {
        /* 防御：绝不把非法内容拼进 AT 命令（正常路径 load/Web 已校验） */
        memset(pin, 0, sizeof(pin));
        if (!ctx->pin_fail_logged) {
            MODEM_LOG_LINE(ctx->port->slot, "Slot %d 的 PIN 配置格式非法，已忽略", ctx->port->slot + 1);
            ctx->pin_fail_logged = true;
        }
        return false;
    }

    char resp[256] = {0};
    char status[32] = {0};
    at_result_t r = at_command(&ctx->at, "AT+CPIN?", resp, sizeof(resp), 3000);
    bool parsed = (r != AT_RESULT_TIMEOUT) && cpin_parse_status(resp, status, sizeof(status));
    if (!parsed) {
        memset(pin, 0, sizeof(pin));
        return false;
    }
    if (strcmp(status, "READY") == 0) {
        ctx->pin_attempts = 0;
        ctx->pin_fail_logged = false;
        memset(pin, 0, sizeof(pin));
        return true;
    }
    if (strstr(status, "PUK")) {
        if (!ctx->pin_fail_logged) {
            MODEM_LOG_LINE(ctx->port->slot,
                           "Slot %d 的 SIM 处于 %s 状态：需要 PUK 人工解锁，固件不会自动尝试",
                           ctx->port->slot + 1, status);
            ctx->pin_fail_logged = true;
        }
        memset(pin, 0, sizeof(pin));
        return false;
    }
    if (strcmp(status, "SIM PIN") != 0) {
        /* NOT READY / NOT INSERTED / SIM PIN2 等：不猜测、不消耗尝试次数 */
        memset(pin, 0, sizeof(pin));
        return false;
    }
    if (ctx->pin_attempts >= 2) {
        if (!ctx->pin_fail_logged) {
            MODEM_LOG_LINE(ctx->port->slot, "Slot %d 本次启动已尝试解锁 SIM PIN 2 次，不再重试",
                           ctx->port->slot + 1);
            ctx->pin_fail_logged = true;
        }
        memset(pin, 0, sizeof(pin));
        return false;
    }

    ctx->pin_attempts++;
    MODEM_LOG_LINE(ctx->port->slot, "Slot %d 尝试解锁 SIM PIN（第 %d/2 次，PIN 不回显）",
                   ctx->port->slot + 1, ctx->pin_attempts);

    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CPIN=\"%s\"", pin);
    memset(pin, 0, sizeof(pin));
    const char *masked = "AT+CPIN=\"****\"";
    char unlock_resp[256] = {0};
    at_result_t ur = at_command_masked(&ctx->at, cmd, masked, unlock_resp, sizeof(unlock_resp), 15000);
    memset(cmd, 0, sizeof(cmd));

    bool ready = false;
    if (ur == AT_RESULT_OK) {
        char verify[256] = {0};
        if (at_command(&ctx->at, "AT+CPIN?", verify, sizeof(verify), 3000) == AT_RESULT_OK &&
            cpin_parse_status(verify, status, sizeof(status)) && strcmp(status, "READY") == 0) {
            ready = true;
        }
    }
    if (ready) {
        MODEM_LOG_LINE(ctx->port->slot, "Slot %d SIM PIN 解锁成功", ctx->port->slot + 1);
        ctx->pin_attempts = 0;
        ctx->pin_fail_logged = false;
        return true;
    }
    if (!ctx->pin_fail_logged) {
        MODEM_LOG_LINE(ctx->port->slot,
                       "Slot %d SIM PIN 解锁失败，请检查配置（本次启动最多尝试 2 次，不会无限重试）",
                       ctx->port->slot + 1);
        ctx->pin_fail_logged = true;
    }
    return false;
}

/** PDU 是纯十六进制、够长；用来和夹在中间的 AT 应答区分开 */
static bool looks_like_pdu(const char *line)
{
    size_t n = strlen(line);
    return n >= 20 && (n % 2) == 0 && util_is_hex_string(line);
}

static void handle_urc(void *user, const char *line)
{
    modem_ctx_t *ctx = user;
    if (!ctx) {
        return;
    }
    if (ctx->expect_pdu) {
        if (line[0] == '\0') {
            return; /* 空行忽略，继续等 PDU */
        }
        if (looks_like_pdu(line)) {
            ctx->expect_pdu = false;
            MODEM_LOG_LINE(ctx->port->slot, "收到 PDU，%u 字节", (unsigned)strlen(line) / 2);
            sms_deliver_t *msg = calloc(1, sizeof(*msg));
            if (!msg) {
                MODEM_LOG_LINE(ctx->port->slot, "内存不足，丢弃该条短信");
                /* 已消费这条 +CMT：即使丢弃也要确认，否则模组可能不再上报后续短信（F2） */
                at_cnma_ack(&ctx->at);
                return;
            }
            if (!pdu_decode_deliver(line, msg)) {
                if ((msg->dcs & 0x0c) == 0x04) {
                    MODEM_LOG_LINE(ctx->port->slot, "跳过 8 位二进制短信，不下载彩信附件");
                } else {
                    MODEM_LOG_LINE(ctx->port->slot, "无法解码短信 PDU");
                }
                free(msg);
                at_cnma_ack(&ctx->at);
                return;
            }
            MODEM_LOG_LINE(ctx->port->slot, "收到文本短信，%u 字节", (unsigned)strlen(msg->text));
            ctx->rx_count++;
            sms_assembler_feed(ctx->port->slot, msg);
            free(msg);
            /* +CSMS=1 时模组要等 AT+CNMA 才认为这条短信已送达；由 at_reader
             * 空闲时逐条补发，避免此处正好处在别的 AT 事务中时重入串口。
             * 一条 +CMT 恰好一次确认（F2）。 */
            at_cnma_ack(&ctx->at);
            return;
        }
        /* 模组会先把 +CMT 报上来，再回当前 AT 命令的应答（+CPIN: READY 等），
           PDU 夹在它后面。这里不能当成状态错位直接放弃，否则整条短信就丢了。 */
        if (ctx->pdu_wait_lines == 0) {
            ctx->pdu_wait_ms = esp_timer_get_time() / 1000;
        }
        ctx->pdu_wait_lines++;
        if (ctx->pdu_wait_lines > MODEM_URC_PDU_WAIT_MAX_LINES ||
            esp_timer_get_time() / 1000 - ctx->pdu_wait_ms > MODEM_URC_PDU_WAIT_MAX_MS) {
            ctx->expect_pdu = false;
            MODEM_LOG_LINE(ctx->port->slot, "等待 PDU 超时（夹了 %d 行其它数据），该条短信已丢弃", ctx->pdu_wait_lines);
            /* 放弃这条 +CMT 同样要确认一次（F2） */
            at_cnma_ack(&ctx->at);
        }
        /* 这一行仍按普通 URC 继续解析（注册状态等） */
    }

    if (util_starts_with(line, "+CMT:")) {
        /* 上一条 +CMT 还没等到 PDU 就又来一条：前一条按丢失处理并确认（F2） */
        if (ctx->expect_pdu) {
            ctx->expect_pdu = false;
            MODEM_LOG_LINE(ctx->port->slot, "上一条 +CMT 未等到 PDU 就收到新 +CMT，按丢弃处理并确认");
            at_cnma_ack(&ctx->at);
        }
        ctx->expect_pdu = true;
        ctx->pdu_wait_lines = 0;
        ctx->pdu_wait_ms = 0;
        return;
    }
    if (util_starts_with(line, "+CMTI:")) {
        MODEM_LOG_LINE(ctx->port->slot, "收到 +CMTI（短信存储通知）: %s", line);
        return;
    }
    /* SIM 重新 READY（CFUN 循环、模组自重启）时，模组会把 +CNMI 恢复成默认的
     * 0,0,0,0,0——短信从此不再上报，日志里连 +CMT 都没有。标记一下让守护任务复核。
     *
     * 注意必须按状态字段精确分类：`strstr(line, "READY")` 会把
     * `+CPIN: NOT READY`（SIM 启动过渡期）也当成 READY，过早触发 CNMI 重下发，
     * 而这次下发又会被模组随后的复位覆盖，等于白忙并掩盖真正的问题。
     * 依据：verify-report-20261224 §2.2 #2 / §3 #2。 */
    if (util_starts_with(line, "+CPIN:")) {
        const char *st = line + 6;
        while (*st == ' ') st++;
        char status[32];
        snprintf(status, sizeof(status), "%s", st);
        util_trim(status);
        // URCs only wake the guard. A fresh CPIN query confirms any change.
        dc_card_t hint=dc_card_parse(line);
        if(ctx->netmon && hint!=CARD_UNKNOWN && hint!=ctx->last.card)xTaskNotifyGive(ctx->netmon);
        if (strcmp(status, "READY") == 0) {
            ctx->sms_cfg_dirty = true;
            MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: READY，复核短信直报配置");
        } else if (strcmp(status, "NOT READY") == 0) {
            MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: NOT READY（SIM 初始化过渡期，不触发直报复核）");
        } else if (strcmp(status, "NOT INSERTED") == 0) {
            MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: NOT INSERTED（未插卡）");
        } else if (strcmp(status, "SIM PIN") == 0) {
            char pin[9] = {0};
            bool configured = config_get_sim_pin(ctx->port->slot, pin, sizeof(pin));
            memset(pin, 0, sizeof(pin));
            if (configured) {
                MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: SIM PIN（已配置 PIN，排队自动解锁）");
                enqueue_sim_unlock_job(ctx);
            } else {
                /* 未配置 PIN：日志与旧版逐字节一致 */
                MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: %s（SIM 已锁定，需要解锁）", status);
            }
        } else if (strstr(status, "PUK")) {
            char pin[9] = {0};
            bool configured = config_get_sim_pin(ctx->port->slot, pin, sizeof(pin));
            memset(pin, 0, sizeof(pin));
            if (configured) {
                MODEM_LOG_LINE(ctx->port->slot,
                               "[SIM] +CPIN: %s（需要 PUK 人工解锁，固件不会自动尝试）", status);
            } else {
                MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: %s（SIM 已锁定，需要解锁）", status);
            }
        } else if (strstr(status, "PIN")) {
            MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: %s（SIM 已锁定，需要解锁）", status);
        } else {
            MODEM_LOG_LINE(ctx->port->slot, "[SIM] +CPIN: %s", status);
        }
        return;
    }
    /* 网络守护每分钟轮询的应答：不逐条记录，只在注册状态真正变化时打一行 */
    if (util_starts_with(line, "+CSQ:") || util_starts_with(line, "+CFUN:")) {
        return;
    }
    if (util_starts_with(line, "+CREG:") || util_starts_with(line, "+CEREG:") ||
        util_starts_with(line, "+CGREG:")) {
        int stat = -1;
        const char *p = strchr(line, ':');
        if (p) {
            const char *q = p + 1;
            while (*q == ' ') q++;
            char buf[64];
            size_t n = 0;
            while (*q && *q != '\r' && *q != '\n' && n + 1 < sizeof(buf)) {
                buf[n++] = *q++;
            }
            buf[n] = '\0';
            int first = -1, second = -1;
            char *save = NULL;
            char *tok = strtok_r(buf, ",", &save);
            if (tok) {
                util_trim(tok);
                first = atoi(tok);
                tok = strtok_r(NULL, ",", &save);
                if (tok) {
                    util_trim(tok);
                    second = atoi(tok);
                }
            }
            stat = second >= 0 ? second : first;
        }
        if (stat >= 0 && stat != ctx->last_urc_stat) {
            ctx->last_urc_stat = stat;
            MODEM_LOG_LINE(ctx->port->slot, "模组注册状态变化: %s", line);
        }
        return;
    }

    /* 只记录真正的主动上报，避免 AT 应答行被当成 URC 刷屏 */
    if (line[0] == '+' || util_starts_with(line, "RDY") || util_starts_with(line, "RING") ||
        util_starts_with(line, "NO CARRIER")) {
        MODEM_LOG_LINE(ctx->port->slot, "模组> %s", line);
    }
}

/* ---- 初始化流程 ---- */
static bool wait_at_ready(modem_ctx_t *ctx)
{
    for (int i = 0; i < 30; i++) {
        modem_busy_kick(ctx->port->slot); /* 切卡窗口内跑到这里时顺手续心跳（窗口外无副作用） */
        if (at_command_ok(&ctx->at, "AT", 1000)) {
            return true;
        }
        MODEM_LOG_LINE(ctx->port->slot, "AT 未响应，重试...");
        led_blink(500);
    }
    return false;
}

/**
 * 硬复位：EN 序列 → 先探活，再轮询等 AT 就绪。
 *
 * P0 实测：ML307 硬复位/上电必须把 EN 拉高；但运行中拉低或高阻都不能断电，
 * 所以“硬重启”实际只能靠探活识别并转 `AT+CFUN=1,1`（恢复实测 5.2/5.8 s）。
 *
 * - 探活仍应答：每次启动只记一次「EN 未切断供电」，转 CFUN=1,1，
 *   并把等待预算改为 quirks->cfun_recover_wait_ms（8 s），避免 6 s 预算不够
 *   又落回 wait_at_ready 再折腾一轮；
 * - 轮询超过预算仍未就绪：保持原行为，交给 do_init 的 3 次重试流程。
 */
static void power_cycle_and_wait(modem_ctx_t *ctx)
{
    const modem_quirks_t *q = ctx->quirks; /* modem_slot_start 已置默认表，这里仍防御空指针 */
    modem_power_cycle(ctx->port); /* EN 拉低 1.2 秒，再拉高（高电平是上电必要条件） */

    /* 探活窗口 2 秒（8 × 250ms）：冷启动到 AT 就绪实测 2.5~2.6 s，2 秒内应答
     * 只可能说明模组根本没停过（EN 未断电）。依据：P0 报告 §3.6。 */
    const uint32_t boot_wait_ms = q ? q->boot_wait_ms : 6000;
    uint32_t wait_budget_ms = boot_wait_ms; /* 末尾日志按实际预算打印（F15） */
    int64_t deadline = esp_timer_get_time() / 1000 + boot_wait_ms;
    bool alive = false;
    for (int i = 0; i < 8 && esp_timer_get_time() / 1000 < deadline; i++) {
        modem_busy_kick(ctx->port->slot);
        if (at_command_ok(&ctx->at, "AT", 250)) {
            alive = true;
            break;
        }
    }
    if (alive) {
        /* 首次初始化（ATI 还没拿到型号、quirks 仍是默认表）不打印误导性的
         * “硬件异常”；型号确认后再按 en_can_power_off 解释（F17）。 */
        if (!ctx->en_not_cut_logged && ctx->model[0]) {
            if (q && q->en_can_power_off) { /* 与相邻 NULL 判断风格统一（F16） */
                MODEM_LOG_LINE(ctx->port->slot,
                               "[ML307] 释放 EN 后模组仍在应答：EN 未切断供电（硬件异常），改用 AT+CFUN=1,1 软恢复");
            } else {
                MODEM_LOG_LINE(ctx->port->slot,
                               "[ML307] 型号不支持 EN 断电（P0 实测）：释放 EN 后仍在应答，硬重启改为 AT+CFUN=1,1 软恢复");
            }
            ctx->en_not_cut_logged = true;
        }
        if (!at_command_ok(&ctx->at, "AT+CFUN=1,1", 15000)) {
            MODEM_LOG_LINE(ctx->port->slot, "[ML307] AT+CFUN=1,1 无应答，按原流程继续等待模组");
        }
        /* CFUN=1,1 后真实恢复 5.2/5.8 s：把等待预算换成 cfun_recover_wait_ms，
         * 不再沿用 6 s 上电预算（那会让下一轮重试误判为“未就绪”）。 */
        wait_budget_ms = q ? q->cfun_recover_wait_ms : 8000;
        deadline = esp_timer_get_time() / 1000 + wait_budget_ms;
    }

    while (esp_timer_get_time() / 1000 < deadline) {
        modem_busy_kick(ctx->port->slot);
        if (at_command_ok(&ctx->at, "AT", 1000)) {
            MODEM_LOG_LINE(ctx->port->slot, "模组已在启动预算内响应 AT");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    /* F15：alive 分支实际等的是 cfun_recover_wait_ms（8 s），不能固定打印 6 秒 */
    MODEM_LOG_LINE(ctx->port->slot, "模组 %d 秒内未就绪，按原有重试流程继续", (int)(wait_budget_ms / 1000));
}

static void parse_ati(modem_ctx_t *ctx, const char *resp)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", resp);
    int line_no = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        util_trim(line);
        if (!line[0] || strcmp(line, "ATI") == 0 || strcmp(line, "OK") == 0) {
            continue;
        }
        line_no++;
        if (line_no == 1) {
            /* 制造商，忽略 */
        } else if (line_no == 2) {
            snprintf(ctx->model, sizeof(ctx->model), "%s", line);
        } else if (line_no == 3) {
            snprintf(ctx->version, sizeof(ctx->version), "%s", line);
        }
    }
}

/** 从应答中逐行解析注册状态，只认 +CEREG/+CREG 行的第 2 字段（stat 1=本地 / 5=漫游）。 */
static bool reg_registered(const char *resp)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", resp);
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        util_trim(line);
        if (!util_starts_with(line, "+CEREG:") && !util_starts_with(line, "+CREG:")) {
            continue;
        }
        const char *colon = strchr(line, ':');
        if (!colon) continue;
        /* 查询应答格式 <n>,<stat>[,...]；URC 格式 <stat>[,...]（CREG=2 时 stat 后直接是 LAC） */
        int first = -1, second = -1;
        char fields[8][32] = {{0}};
        int cnt = 0;
        char f[128];
        snprintf(f, sizeof(f), "%s", colon + 1);
        char *fsave = NULL;
        char *tok = strtok_r(f, ",", &fsave);
        while (tok && cnt < 8) {
            util_trim(tok);
            snprintf(fields[cnt], sizeof(fields[cnt]), "%s", tok);
            if (cnt == 0) first = atoi(fields[cnt]);
            if (cnt == 1) second = atoi(fields[cnt]);
            cnt++;
            tok = strtok_r(NULL, ",", &fsave);
        }
        int stat = -1;
        if (cnt >= 2 && fields[1][0] >= '0' && fields[1][0] <= '9') {
            stat = second;           /* 查询应答：<n>,<stat> */
        } else if (cnt >= 1) {
            stat = first;            /* URC：<stat>,"<lac>",... */
        }
        if (stat == 1 || stat == 5) return true;
    }
    return false;
}

static bool wait_registered(modem_ctx_t *ctx)
{
    for (int i = 0; i < 30; i++) {
        modem_busy_kick(ctx->port->slot); /* 同 wait_at_ready：窗口内续心跳 */
        char resp[512] = {0};
        if (at_command(&ctx->at, "AT+CEREG?", resp, sizeof(resp), 2000) != AT_RESULT_TIMEOUT) {
            if (reg_registered(resp)) {
                return true;
            }
        }
        MODEM_LOG_LINE(ctx->port->slot, "等待网络注册... (%d/30)", i + 1);
        led_blink(500);
    }
    return false;
}

/* 应用数据 APN 与可选认证：APN 留空表示由模组按 SIM 自动选择（推荐）。
 * 境外卡 / 物联网卡自动 APN 不对时，用户可以在网页上手动填写。
 * 模组的 +CGAUTH 只支持 PAP / CHAP，这里统一用 PAP（绝大多数运营商是 PAP）；
 * 用户名/密码上限 16 字符，见 AT+CGAUTH=? 的 (0-16)。 */
static void apply_apn(modem_ctx_t *ctx)
{
    char apn[sizeof(((app_config_t *)0)->apn)];
    char user[sizeof(((app_config_t *)0)->apn_user)];
    char pass[sizeof(((app_config_t *)0)->apn_pass)];
    config_lock();
    modem_cfg_t *m = config_modem(ctx->port->slot);
    snprintf(apn, sizeof(apn), "%s", m ? m->apn : "");
    snprintf(user, sizeof(user), "%s", m ? m->apn_user : "");
    snprintf(pass, sizeof(pass), "%s", m ? m->apn_pass : "");
    config_unlock();
    util_trim(apn);
    util_trim(user);
    util_trim(pass);
    if (strchr(apn, '\"') || strchr(user, '\"') || strchr(pass, '\"') ||
        strchr(user, '\\') || strchr(pass, '\\')) {
        MODEM_LOG_LINE(ctx->port->slot, "APN 配置含有非法字符，忽略该配置");
        return;
    }

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    if (!at_command_ok(&ctx->at, cmd, 20000)) {
        MODEM_LOG_LINE(ctx->port->slot, "设置 APN 失败，继续使用模组当前配置");
        return;
    }
    if (apn[0] == '\0') {
        MODEM_LOG_LINE(ctx->port->slot, "APN 使用自动选择（模组按 SIM 决定）");
        at_command_ok(&ctx->at, "AT+CGAUTH=1,0", 5000); /* 清掉之前可能残留的认证 */
        return;
    }
    if (user[0] != '\0' || pass[0] != '\0') {
        snprintf(cmd, sizeof(cmd), "AT+CGAUTH=1,1,\"%s\",\"%s\"", user, pass);
        if (at_command_ok(&ctx->at, cmd, 10000)) {
            MODEM_LOG_LINE(ctx->port->slot, "APN 已设置为 %s（PAP 认证，用户名 %s）", apn, user);
        } else {
            MODEM_LOG_LINE(ctx->port->slot, "APN 已设置为 %s，但认证信息下发失败", apn);
        }
    } else {
        at_command_ok(&ctx->at, "AT+CGAUTH=1,0", 5000);
        MODEM_LOG_LINE(ctx->port->slot, "APN 已设置为 %s（无需认证）", apn);
    }
}

/** 按配置应用选网：自动 AT+COPS=0；手动 AT+COPS=1,2,"PLMN",<AcT>。 */
static void apply_operator_selection(modem_ctx_t *ctx)
{
    uint8_t mode;
    uint8_t act;
    char plmn[sizeof(((app_config_t *)0)->operator_code)];
    config_lock();
    modem_cfg_t *m = config_modem(ctx->port->slot);
    mode = m ? m->operator_mode : OPERATOR_MODE_AUTO;
    act = m ? m->operator_act : OPERATOR_ACT_DEFAULT;
    snprintf(plmn, sizeof(plmn), "%s", m ? m->operator_code : "");
    config_unlock();

    if (mode == OPERATOR_MODE_MANUAL && plmn[0] != '\0') {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "AT+COPS=1,2,\"%s\",%u", plmn, (unsigned)act);
        MODEM_LOG_LINE(ctx->port->slot, "应用选网配置：手动 PLMN %s（%s）", plmn,
                 act == OPERATOR_ACT_2G ? "2G" : act == OPERATOR_ACT_3G ? "3G" : "LTE");
        if (!at_command_ok(&ctx->at, cmd, 60000)) {
            MODEM_LOG_LINE(ctx->port->slot, "手动选网命令未成功，等待网络自行注册");
        }
    } else {
        if (mode == OPERATOR_MODE_MANUAL) {
            MODEM_LOG_LINE(ctx->port->slot, "手动选网模式但未填写 PLMN，回退为自动选网");
        }
        MODEM_LOG_LINE(ctx->port->slot, "应用选网配置：自动选择（AT+COPS=0）");
        if (!at_command_ok(&ctx->at, "AT+COPS=0", 60000)) {
            MODEM_LOG_LINE(ctx->port->slot, "自动选网命令未成功，继续等待注册");
        }
    }
}

/* 从 AT+CNUM 应答里取出本机号码；SIM 卡未存储号码时返回 false */
static bool query_self_phone(modem_ctx_t *ctx, char *out, size_t cap)
{
    char resp[512] = {0};
    if (at_command(&ctx->at, "AT+CNUM", resp, sizeof(resp), 3000) != AT_RESULT_OK) {
        return false;
    }
    const char *line = strstr(resp, "+CNUM:");
    if (!line) {
        return false;
    }
    const char *quote = strstr(line, ",\"");
    if (!quote) {
        return false;
    }
    const char *begin = quote + 2;
    const char *end = strchr(begin, '"');
    if (!end || end == begin) {
        return false;
    }
    size_t n = (size_t)(end - begin);
    if (n >= cap) {
        return false;
    }
    memcpy(out, begin, n);
    out[n] = '\0';
    util_trim(out);
    return out[0] != '\0';
}

/**
 * 本机号码：用户没填时尝试从 SIM 卡自动读取并落盘；已填写则保留用户值，
 * 仅在两者不一致时提示，避免换卡后悄悄改掉手填的号码。
 */
static void detect_self_phone(modem_ctx_t *ctx)
{
    char num[24] = {0};
    if (!query_self_phone(ctx, num, sizeof(num))) {
        MODEM_LOG_LINE(ctx->port->slot, "未能自动获取本机号码（AT+CNUM 无结果），可在后台「本机号码」手动填写");
        return;
    }

    char configured_num[sizeof(((app_config_t *)0)->self_phone)] = {0};
    config_lock();
    modem_cfg_t *m = config_modem(ctx->port->slot);
    snprintf(configured_num, sizeof(configured_num), "%s", m ? m->self_phone : "");
    bool configured = configured_num[0] != '\0';
    if (!configured && m) {
        /* 只写该卡；slot0 同时刷新旧全局镜像（status/push/旧脚本兼容） */
        snprintf(m->self_phone, sizeof(m->self_phone), "%s", num);
        config_sync_legacy_mirror();
        config_save_locked();
    }
    config_unlock();

    if (!configured) {
        MODEM_LOG_LINE(ctx->port->slot, "本机号码已自动获取: %s", num);
    } else if (strcmp(configured_num, num) != 0) {
        MODEM_LOG_LINE(ctx->port->slot, "SIM 卡号码 %s 与配置的本机号码 %s 不同，保留配置值", num, configured_num);
    }
}

/* ---- 短信直报（+CNMI / +CMGF） ---- */

/* 读回 +CNMI，确认仍是「模式 2 + MT 直报(+CMT)」；0,0,0,0,0 就代表短信不再上报。 */
static bool sms_config_intact(modem_ctx_t *ctx)
{
    char resp[128] = {0};
    if (at_command(&ctx->at, "AT+CNMI?", resp, sizeof(resp), 3000) != AT_RESULT_OK) {
        return false;
    }
    const char *p = strstr(resp, "+CNMI:");
    int mode = -1, mt = -1;
    if (!p || sscanf(p, "+CNMI: %d,%d", &mode, &mt) != 2) {
        return false;
    }
    return mode == 2 && mt == 2;
}

/* 短信配置重试上限：模组持续拒绝（SIM 未就绪/射频关闭）时不能无限循环，
 * 否则 worker 永久卡在这里，后续短信/Ping/HTTP/复位作业全部排队。
 * 依据：verify-report-20261224 §3 #1。 */
#define SMS_CFG_RETRIES 10
#define SMS_CFG_RETRY_GAP_MS 1000

/**
 * 下发短信直报配置（CSMS + CNMI 直报 + PDU 模式）。
 * @return true = CNMI 与 CMGF 都成功（CSMS 失败不阻塞短信配置，仅关闭 CNMA）。
 *
 * 失败时只打一条汇总日志：旧实现每次重试各打一行，SIM 未就绪/飞行模式下会
 * 每分钟刷 20+ 行（评审 F7）。调用方负责 dirty 标记与降频。
 */
static bool apply_sms_config(modem_ctx_t *ctx)
{
    /* CSMS=1：PDU 模式直推后模组会等 AT+CNMA 确认。P0 实测 ML307 支持
     * （`AT+CSMS?` 0,1,1,1 → `AT+CSMS=1` → 1,1,1,1）；不支持/失败时只记日志继续，
     * 后续不再发 CNMA，行为回到原样。用带 resp 的 at_command：ML307A 可能先回 OK
     * 再吐 +CSMS 数据行，这样收尾窗口能把它收干净，不会滑进下一条命令。 */
    if (ctx->quirks->csms_supported) {
        char csms[128] = {0};
        if (at_command(&ctx->at, "AT+CSMS=1", csms, sizeof(csms), 3000) == AT_RESULT_OK) {
            at_cnma_set_enabled(&ctx->at, true);
            MODEM_LOG_LINE(ctx->port->slot, "[ML307] 已开启 AT+CSMS=1（PDU 直推后补 AT+CNMA=0）");
        } else {
            at_cnma_set_enabled(&ctx->at, false);
            MODEM_LOG_LINE(ctx->port->slot, "[ML307] AT+CSMS=1 失败，保持默认 CSMS；后续不发送 AT+CNMA=0（长短信可靠性可能受影响）");
        }
    } else {
        at_cnma_set_enabled(&ctx->at, false);
        MODEM_LOG_LINE(ctx->port->slot, "[ML307] 型号不支持 AT+CSMS=1，跳过；不发送 AT+CNMA=0");
    }

    bool cnmi_ok = false;
    int cnmi_fail = 0;
    for (int i = 0; i < SMS_CFG_RETRIES; i++) {
        if (at_command_ok(&ctx->at, "AT+CNMI=2,2,0,0,0", 1000)) {
            cnmi_ok = true;
            break;
        }
        cnmi_fail++;
        led_blink(300);
        vTaskDelay(pdMS_TO_TICKS(SMS_CFG_RETRY_GAP_MS));
    }
    if (cnmi_ok) {
        MODEM_LOG_LINE(ctx->port->slot, "短信直报已开启（CNMI=2,2,0,0,0）");
    }

    bool cmgf_ok = false;
    int cmgf_fail = 0;
    for (int i = 0; i < SMS_CFG_RETRIES; i++) {
        if (at_command_ok(&ctx->at, "AT+CMGF=0", 1000)) {
            cmgf_ok = true;
            break;
        }
        cmgf_fail++;
        led_blink(300);
        vTaskDelay(pdMS_TO_TICKS(SMS_CFG_RETRY_GAP_MS));
    }
    if (cmgf_ok) {
        MODEM_LOG_LINE(ctx->port->slot, "PDU 模式已设置（CMGF=0）");
    }

    if (cnmi_ok && cmgf_ok) {
        return true;
    }
    /* F7：一轮失败只汇总一行；重试次数与结果都在这条里，便于定位又不刷屏 */
    MODEM_LOG_LINE(ctx->port->slot,
                   "短信直报配置下发失败（CNMI %s，失败 %d 次；CMGF %s，失败 %d 次），稍后由守护复核重试",
                   cnmi_ok ? "成功" : "失败", cnmi_fail, cmgf_ok ? "成功" : "失败", cmgf_fail);
    return false;
}

/**
 * 复核短信直报配置，被模组清掉就补上。
 *
 * 实测 ML307Y：AT+CFUN=1 之后约 8 秒（SIM 重新 +CPIN: READY 时）模组会把 +CNMI
 * 恢复成默认的 0,0,0,0,0，这条链路上从此不再报 +CMT——表现为「收不到短信，
 * 日志里一点动静都没有」。自愈流程在 CFUN=1 后 2 秒就补发 CNMI，正好被这次
 * 清零覆盖。所以除了 +CPIN READY 时打标记，还要定期读一次 +CNMI? 兜底。
 */
void modem_sms_config_check(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx || !ctx->init_done) {
        return;
    }

    bool was_dirty = ctx->sms_cfg_dirty;
    if (!was_dirty) {
        /* 正常情况下不做事：每 10 轮（约 10 分钟）查一次 */
        if (++ctx->sms_check_tick < 10) {
            return;
        }
        ctx->sms_check_tick = 0;
    } else if (ctx->sms_cfg_fail_count >= 3) {
        /* F7：连续失败 ≥3 次后降频为每 10 轮（约 10 分钟）再试，避免每分钟
         * 跑满 CSMS + 10×CNMI + 10×CMGF 的重试把守护周期和日志拖垮。 */
        if (++ctx->sms_cfg_backoff_tick < 10) {
            return;
        }
        ctx->sms_cfg_backoff_tick = 0;
    }

    if (sms_config_intact(ctx)) {
        ctx->sms_cfg_dirty = false;
        ctx->sms_cfg_fail_count = 0;
        ctx->sms_cfg_backoff_tick = 0;
        return;
    }
    if (!was_dirty) {
        MODEM_LOG_LINE(ctx->port->slot, "短信直报配置被模组复位（+CNMI 不是 2,2），重新开启");
        ctx->sms_cfg_dirty = true;
    }

    if (apply_sms_config(ctx)) {
        ctx->sms_cfg_dirty = false;
        ctx->sms_cfg_fail_count = 0;
        ctx->sms_cfg_backoff_tick = 0;
    } else {
        ctx->sms_cfg_fail_count++;
        if (ctx->sms_cfg_fail_count == 3) {
            MODEM_LOG_LINE(ctx->port->slot, "短信直报配置连续 3 次下发失败，降频为每 10 轮复核一次");
        }
    }
}

/**
 * @param power_cycle true=硬复位（EN 断电）；false=仅软复位后的重新配置，
 *                    用于 AT+CFUN=1,1 之后的重新初始化。
 */
static void do_init(modem_ctx_t *ctx, bool power_cycle)
{
    ctx->ready = false;
    ctx->init_done = false;
    ctx->expect_pdu = false;
    at_call_state_reset(&ctx->at);
    sms_assembler_reset(ctx->port->slot);

    if (power_cycle) {
        power_cycle_and_wait(ctx);
    }

    int cycles = 0;
    while (!wait_at_ready(ctx)) {
        if (++cycles >= 3) {
            MODEM_LOG_LINE(ctx->port->slot, "模组连续 3 次无响应，放弃本次初始化（可稍后点“硬重启模组”）");
            ctx->init_done = true;
            return;
        }
        MODEM_LOG_LINE(ctx->port->slot, "模组仍无响应，尝试重新上电");
        power_cycle_and_wait(ctx);
    }
    MODEM_LOG_LINE(ctx->port->slot, "模组 AT 响应正常");

    char resp[512] = {0};
    at_command(&ctx->at, "ATI", resp, sizeof(resp), 2000);
    MODEM_LOG_LINE(ctx->port->slot, "ATI 响应: %s", resp);
    parse_ati(ctx, resp);
    ctx->quirks = modem_quirks_for(ctx->model);
    at_set_ok_drain_ms(&ctx->at, ctx->quirks->ok_drain_ms);
    MODEM_LOG_LINE(ctx->port->slot, "模组型号: %s，固件: %s", ctx->model[0] ? ctx->model : "未知",
             ctx->version[0] ? ctx->version : "未知");

    /* SIM PIN：仅在槽配置了 PIN 时动作（未配置时 helper 直接返回，不发 AT/不记日志）。
     * 必须在 CSMS/CNMI/CMGF 与注册等待之前，否则 PIN 锁定时这些命令都会失败。 */
    sim_unlock_ctx(ctx);

    /* 模组可能停在飞行模式（自愈的射频重启被复位打断会遗留 CFUN=4）：
     * 这里强制拉回正常射频，否则 netmon 会把它当成用户主动开飞行模式而一直暂停。 */
    char cfun[128] = {0};
    if (at_command(&ctx->at, "AT+CFUN?", cfun, sizeof(cfun), 3000) == AT_RESULT_OK &&
        strstr(cfun, "+CFUN: 4")) {
        MODEM_LOG_LINE(ctx->port->slot, "模组停留在飞行模式，恢复为正常射频（AT+CFUN=1）");
        at_command_ok(&ctx->at, "AT+CFUN=1", 20000);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    /* P0 实测（2026-12-24）：ML307A 执行 `AT+CGACT=0,1` 返回 `+CME ERROR: 100`，
     * 命令后 10 s 每 250 ms 探活均有应答，无重启/无去附着 —— 该命令在 ML307 系
     * 根本不支持。因此 ML307 直接跳过（不重试、不刷错误日志，启动时说明一次）；
     * 非 ML307 保持上游原逻辑（下发 + 10 次上限）。依据：P0 报告 §3.4、方案 §3.14。 */
    if (ctx->quirks->cgact_supported) {
        /* 必须有上限：某张卡让模组一直拒这条命令时，无限重试会把 worker 永久
         * 卡死在这里，后面所有模组作业（短信/Ping/HTTP/复位）一起排队死。
         * 试满 10 次（约 50 秒）就放弃禁用、继续初始化，数据连接可能仍开着，
         * 日志写明，用户可凭面板流量自行留意。 */
        int cgact_tries = 0;
        while (!at_command_ok(&ctx->at, "AT+CGACT=0,1", 5000)) {
            if (++cgact_tries >= 10) {
                MODEM_LOG_LINE(ctx->port->slot, "禁用数据连接连续 10 次失败，放弃重试继续初始化（数据连接可能仍开启）");
                break;
            }
            MODEM_LOG_LINE(ctx->port->slot, "禁用数据连接失败，重试...");
            led_blink(500);
        }
        if (cgact_tries < 10) {
            MODEM_LOG_LINE(ctx->port->slot, "已禁用数据连接（AT+CGACT=0,1），避免消耗流量");
        }
    } else {
        if (!ctx->cgact_skip_logged) {
            MODEM_LOG_LINE(ctx->port->slot, "[ML307] 型号 %s 不支持 AT+CGACT=0,1（P0 实测 CME ERROR 100，不重启），跳过",
                     ctx->model[0] ? ctx->model : "未知");
            ctx->cgact_skip_logged = true;
        }
    }

    /* N4：初始化阶段下发成功时清零连续失败计数/降频计数，否则末尾的
     * modem_sms_config_check() 会被旧计数带去降频分支，dirty 记账延后约 10 分钟。 */
    if (apply_sms_config(ctx)) {
        if (ctx->sms_cfg_fail_count > 0) {
            MODEM_LOG_LINE(ctx->port->slot, "初始化时短信直报配置下发成功，清零连续失败计数（原 %d）",
                           ctx->sms_cfg_fail_count);
        }
        ctx->sms_cfg_fail_count = 0;
        ctx->sms_cfg_backoff_tick = 0;
    }

    /* 本机号码：用户未配置时尝试自动读取，失败就保持为空 */
    detect_self_phone(ctx);

    /* 打开注册状态主动上报：小区切换/掉线会立刻在日志里出现 +CREG/+CEREG */
    at_command_ok(&ctx->at, "AT+CREG=2", 2000);
    at_command_ok(&ctx->at, "AT+CEREG=2", 2000);
    MODEM_LOG_LINE(ctx->port->slot, "注册状态上报已开启（CREG=2 / CEREG=2）");

    /* 先设 APN 再选网：选网命令可能阻塞到注册完成，APN 提前下发更稳妥 */
    apply_apn(ctx);

    /* 应用持久化的选网配置（默认自动选择） */
    apply_operator_selection(ctx);

    if (wait_registered(ctx)) {
        MODEM_LOG_LINE(ctx->port->slot, "网络已注册，模组就绪");
        ctx->ready = true;
        led_set_slot(ctx->port->slot, false);
    } else {
        MODEM_LOG_LINE(ctx->port->slot, "网络注册超时（无 SIM 卡或信号差），模组功能不可用");
        ctx->ready = false;
        led_set_slot(ctx->port->slot, true);
    }
    ctx->init_done = true;
    /* 注册/附着过程中模组可能又把 +CNMI 清回默认值，这里强制复核一次 */
    ctx->sms_cfg_dirty = true;
    modem_sms_config_check(ctx->port->slot);
}

/* 解析 +MPING: <result>,<ip>,<len>,<time>,<ttl> */
static bool parse_mping(const char *line, char *detail, size_t cap)
{
    const char *p = strchr(line, ':');
    if (!p) {
        snprintf(detail, cap, "Ping 响应格式异常");
        return false;
    }
    p++;
    while (*p == ' ') p++;

    char buf[192];
    snprintf(buf, sizeof(buf), "%s", p);
    char *fields[6] = {0};
    int count = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok && count < 6; tok = strtok_r(NULL, ",", &save)) {
        util_trim(tok);
        fields[count++] = tok;
    }
    if (count < 2) {
        snprintf(detail, cap, "Ping 响应不完整: %s", line);
        return false;
    }

    int result = atoi(fields[0]);
    if (count >= 4 && (result == 0 || result == 1)) {
        char ip[64] = {0};
        snprintf(ip, sizeof(ip), "%s", fields[1]);
        size_t ilen = strlen(ip);
        if (ilen >= 2 && ip[0] == '"' && ip[ilen - 1] == '"') {
            memmove(ip, ip + 1, ilen - 2);
            ip[ilen - 2] = '\0';
        }
        const char *time_ms = fields[3];
        const char *ttl = count >= 5 ? fields[4] : "N/A";
        snprintf(detail, cap, "目标: %s, 延迟: %sms, TTL: %s", ip, time_ms, ttl);
        return true;
    }
    snprintf(detail, cap, "Ping 超时或目标不可达（错误码 %d）", result);
    return false;
}

/* ---- 保号 HTTP：URL 拆分与 MHTTP URC 解析 ---- */
static void hex_encode(const char *s, char *out, size_t cap)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t n = 0;
    while (*s && n + 2 < cap) {
        out[n++] = HEX[((unsigned char)*s >> 4) & 0xF];
        out[n++] = HEX[(unsigned char)*s & 0xF];
        s++;
    }
    out[n] = '\0';
}

/** 把 http(s)://host[:port]/path 拆成 scheme / host / path。 */
static bool split_url(const char *url, char *scheme, size_t sch_cap,
                      char *host, size_t host_cap, char *path, size_t path_cap)
{
    const char *p = url ? url : "";
    bool https = false;
    if (strncmp(p, "https://", 8) == 0) { https = true; p += 8; }
    else if (strncmp(p, "http://", 7) == 0) { p += 7; }
    else return false;

    snprintf(scheme, sch_cap, "%s", https ? "https" : "http");
    const char *slash = strchr(p, '/');
    size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hlen == 0 || hlen >= host_cap) return false;
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    snprintf(path, path_cap, "%s", slash ? slash : "/");
    return true;
}

/**
 * 解析 +MHTTPURC: "content",<id>,<len>,... 或 "err",<id>,<code>。
 * @return true=收到内容（bytes 有效）；false=错误（err 有效）。
 */
static bool parse_mhttp_urc(const char *line, int *bytes, int *err)
{
    if (bytes) *bytes = -1;
    if (err) *err = -1;
    const char *p = strchr(line, ':');
    if (!p) return false;
    char buf[160];
    snprintf(buf, sizeof(buf), "%s", p + 1);
    char *fields[8] = {0};
    int cnt = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok && cnt < 8;
         tok = strtok_r(NULL, ",", &save)) {
        util_trim(tok);
        fields[cnt++] = tok;
    }
    if (cnt < 3) return false;
    if (strstr(fields[0], "content")) {
        if (bytes) *bytes = atoi(fields[2]);
        return true;
    }
    if (strstr(fields[0], "err")) {
        if (err) *err = atoi(fields[2]);
        return false;
    }
    return false;
}

/* ---- 任务与作业 ---- */
static void modem_worker(void *arg)
{
    modem_ctx_t *ctx = arg;
    modem_job_t *job = NULL;
    while (1) {
        if (xQueueReceive(ctx->jobs, &job, portMAX_DELAY) != pdTRUE || !job) {
            continue;
        }
        job->ok = false;
        job->result = NULL;
        switch (job->type) {
        case JOB_INIT:
            do_init(ctx, true);
            job->ok = ctx->ready;
            break;
        case JOB_SEND_SMS: {
            char pdu[1024];
            int tpdu_len = pdu_encode_submit(job->arg, job->text, pdu, sizeof(pdu));
            if (tpdu_len == -2) {
                MODEM_LOG_LINE(ctx->port->slot, "短信内容过长：单条最多 70 个汉字（或 160 个英文字符）");
                break;
            }
            if (tpdu_len < 0) {
                MODEM_LOG_LINE(ctx->port->slot, "PDU 编码失败（号码或内容非法）");
                break;
            }
            MODEM_LOG_LINE(ctx->port->slot, "发送短信到 %s，TPDU %d 字节", job->arg, tpdu_len);
            job->ok = at_send_pdu(&ctx->at, pdu, tpdu_len, job->timeout_ms);
            if (job->ok) {
                ctx->tx_count++;
            }
            MODEM_LOG_LINE(ctx->port->slot, "%s", job->ok ? "短信发送成功" : "短信发送失败");
            break;
        }
        case JOB_AT:
            job->result = malloc(MODEM_AT_RESP_MAX);
            if (job->result) {
                at_command(&ctx->at, job->arg, job->result, MODEM_AT_RESP_MAX, job->timeout_ms);
                job->ok = job->result[0] != '\0';
            }
            break;
        case JOB_PING: {
            const char *ip = (job->arg[0] != '\0') ? job->arg : "qq.com";
            /* 不碰 AT+CGACT：ML307 不支持该命令（P0：CME ERROR 100），初始化也跳过了；
             * 模组注册后数据连接默认可用。 */
            MODEM_LOG_LINE(ctx->port->slot, "Ping %s ...", ip);
            char line[256] = {0};
            char cmd[160] = {0};
            snprintf(cmd, sizeof(cmd), "AT+MPING=\"%s\",30,1", ip);
            bool got = at_command_wait_for(&ctx->at, cmd, "+MPING:", line, sizeof(line),
                                           job->timeout_ms);
            if (got) {
                MODEM_LOG_LINE(ctx->port->slot, "收到 MPING 结果: %s", line);
                job->ping.success = parse_mping(line, job->ping.detail, sizeof(job->ping.detail));
            } else {
                snprintf(job->ping.detail, sizeof(job->ping.detail), "Ping 超时或目标不可达");
            }
            job->ok = job->ping.success;
            break;
        }
        case JOB_HTTP_GET: {
            char scheme[8] = {0}, host[128] = {0}, path[256] = {0};
            char pathhex[512] = {0}, cmd[320] = {0};
            job->http.bytes = -1;
            if (!split_url(job->text, scheme, sizeof(scheme), host, sizeof(host),
                           path, sizeof(path))) {
                snprintf(job->http.detail, sizeof(job->http.detail),
                         "网址格式不正确，需以 http:// 或 https:// 开头");
                break;
            }
            hex_encode(path, pathhex, sizeof(pathhex));

            /* 不碰 AT+CGACT：ML307 不支持该命令（P0 实测），初始化也跳过了 */
            MODEM_LOG_LINE(ctx->port->slot, "保号访问 %s ...", job->text);

            at_command_ok(&ctx->at, "AT+MHTTPDEL=0", 3000);
            snprintf(cmd, sizeof(cmd), "AT+MHTTPCREATE=\"%s://%s\"", scheme, host);
            at_command_ok(&ctx->at, cmd, 10000);
            if (strcmp(scheme, "https") == 0) {
                at_command_ok(&ctx->at, "AT+MHTTPCFG=\"ssl\",0,1,0", 3000);
            }
            at_command_ok(&ctx->at, "AT+MHTTPCFG=\"encoding\",0,0,0", 3000);
            at_command_ok(&ctx->at, "AT+MHTTPCFG=\"encoding\",0,1,1", 3000);

            snprintf(cmd, sizeof(cmd), "AT+MHTTPREQUEST=0,1,0,%s", pathhex);
            char urc[512] = {0};
            bool got = at_command_wait_for(&ctx->at, cmd, "+MHTTPURC:", urc, sizeof(urc),
                                           job->timeout_ms);
            MODEM_LOG_LINE(ctx->port->slot, "保号访问模组应答: %s", urc[0] ? urc : "（无）");

            int bytes = -1, err = -1;
            bool content = got && parse_mhttp_urc(urc, &bytes, &err);
            if (content) {
                job->http.bytes = bytes;
                job->http.success = true;
                snprintf(job->http.detail, sizeof(job->http.detail),
                         "访问成功，收到 %d 字节数据", bytes);
            } else if (err >= 0) {
                snprintf(job->http.detail, sizeof(job->http.detail),
                         "访问失败（模组错误码 %d），请检查网址是否可达", err);
            } else {
                snprintf(job->http.detail, sizeof(job->http.detail),
                         "访问超时或模组无应答，请检查网址与 SIM 数据连接");
            }

            at_command_ok(&ctx->at, "AT+MHTTPDEL=0", 3000);
            job->ok = job->http.success;
            break;
        }
        case JOB_SIM_UNLOCK:
            ctx->pin_unlock_pending = false;
            job->ok = sim_unlock_ctx(ctx);
            break;
        case JOB_HARD_RESET:
            MODEM_LOG_LINE(ctx->port->slot, "正在硬重启模组（EN 断电重启）...");
            do_init(ctx, true);
            job->ok = ctx->ready;
            break;
        case JOB_SOFT_RESET: {
            MODEM_LOG_LINE(ctx->port->slot, "正在软重启模组（AT+CFUN=1,1）...");
            bool cmd_ok = at_command_ok(&ctx->at, "AT+CFUN=1,1", 15000);
            if (!cmd_ok) {
                MODEM_LOG_LINE(ctx->port->slot, "软重启指令无应答，直接改为硬重启");
            }
            /* 等模组自己重启（P0：CFUN=1,1 后 AT 恢复实测 5.2/5.8 s，取 quirks 8 s）；
             * 硬复位由 do_init(power_cycle) 负责，这里不再断电 */
            const uint32_t recover_ms = ctx->quirks ? ctx->quirks->cfun_recover_wait_ms : 12000;
            vTaskDelay(pdMS_TO_TICKS(cmd_ok ? recover_ms : 2000));
            do_init(ctx, !cmd_ok);
            job->ok = ctx->ready;
            break;
        }
        }
        if (!job->done || job->abandoned) {
            /* 无人等待 / 调用方已超时放弃：由 worker 释放，绝不回写已释放内存 */
            free(job->result);
            if (job->done) {
                vSemaphoreDelete(job->done);
            }
            free(job);
        } else {
            xSemaphoreGive(job->done);
        }
    }
}

static esp_err_t modem_slot_start(int slot, const modem_port_t *port)
{
    modem_ctx_t *ctx = &s_ctx[slot];
    ctx->port = port;
    ctx->inited = false;
    ctx->ready = false;
    ctx->init_done = false;
    ctx->expect_pdu = false;
    ctx->sms_cfg_dirty = true; /* 首次初始化后要下发 CNMI */
    ctx->pdu_wait_lines = 0;
    ctx->pdu_wait_ms = 0;
    ctx->last_urc_stat = -1;
    ctx->sms_check_tick = 0;
    ctx->sms_cfg_fail_count = 0;
    ctx->sms_cfg_backoff_tick = 0;
    ctx->pin_attempts = 0;
    ctx->pin_fail_logged = false;
    ctx->pin_unlock_pending = false;
    ctx->busy_count = 0;
    ctx->busy_kick_us = 0;
    ctx->quirks = modem_quirks_for("");
    ctx->model[0] = '\0';
    ctx->version[0] = '\0';

    modem_hw_init(port);
    ESP_RETURN_ON_ERROR(at_client_init(&ctx->at, port), "modem", "AT 通道初始化失败");
    at_set_urc_handler(&ctx->at, handle_urc, ctx);
    at_set_call_handler(&ctx->at, on_at_call, ctx);

    ctx->jobs = xQueueCreate(MODEM_QUEUE_DEPTH, sizeof(modem_job_t *));
    if (!ctx->jobs) {
        return ESP_ERR_NO_MEM;
    }
    char name[16];
    snprintf(name, sizeof(name), "modem%u", (unsigned)port->slot);
    if (xTaskCreate(modem_worker, name, 8192, ctx, 4, &ctx->worker) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    modem_job_t *job = job_new(JOB_INIT);
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    xQueueSend(ctx->jobs, &job, 0); /* done == NULL：worker 执行完后自行释放 */

    modem_netmon_start(ctx);
    ctx->inited = true;
    return ESP_OK;
}

esp_err_t modem_start(void)
{
    const int slots = modem_slot_count();
    for (int slot = 0; slot < slots; slot++) {
        const modem_port_t *port = modem_port_get(slot);
        if (!port) {
            log_line("[MODEM] 端口表缺少 slot=%d，启动中止", slot);
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t err = modem_slot_start(slot, port);
        if (err != ESP_OK) {
            return err;
        }
    }
    return slots > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

at_client_t *modem_at_client(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx ? &ctx->at : NULL;
}

bool modem_ready(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx && ctx->ready;
}

bool modem_any_ready(void)
{
    int slots = modem_slot_count();
    for (int slot = 0; slot < slots; slot++) {
        if (s_ctx[slot].ready) {
            return true;
        }
    }
    return false;
}

bool modem_init_done(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx && ctx->init_done;
}

void modem_set_ready(int slot, bool ready)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (ctx) {
        ctx->ready = ready;
    }
}

void modem_busy_kick(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (ctx) {
        ctx->busy_kick_us = esp_timer_get_time();
    }
}

void modem_busy_begin(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return;
    }
    __atomic_add_fetch(&ctx->busy_count, 1, __ATOMIC_SEQ_CST);
    modem_busy_kick(slot);
}

bool modem_busy_try_begin(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return false;
    }
    int expected = 0;
    if (!__atomic_compare_exchange_n(&ctx->busy_count, &expected, 1, false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return false;
    }
    modem_busy_kick(slot);
    return true;
}

void modem_busy_end(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return;
    }
    int prev = __atomic_fetch_sub(&ctx->busy_count, 1, __ATOMIC_SEQ_CST);
    if (prev <= 0) {
        /* 没配对的 end：把误减的 1 原子加回。用加回而不是强设 0——
         * 强设 0 会踩掉恰好在此刻并发 begin 的计数 */
        __atomic_add_fetch(&ctx->busy_count, 1, __ATOMIC_SEQ_CST);
        MODEM_LOG_LINE(ctx->port->slot, "modem_busy_end 在计数为 0 时被调用，begin/end 可能不配对");
    }
}

bool modem_busy(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx && __atomic_load_n(&ctx->busy_count, __ATOMIC_SEQ_CST) > 0;
}

bool modem_busy_stalled(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx || !modem_busy(slot)) {
        return false;
    }
    return esp_timer_get_time() - ctx->busy_kick_us > 120LL * 1000 * 1000;
}

const char *modem_model(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx ? ctx->model : "";
}

const char *modem_version(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx ? ctx->version : "";
}

static modem_job_t *job_new(modem_job_type_t type)
{
    modem_job_t *job = calloc(1, sizeof(*job));
    if (job) {
        job->type = type;
    }
    return job;
}

typedef enum {
    SUBMIT_OK = 0,      /* 已完成，调用方读取结果后自行释放 */
    SUBMIT_TIMEOUT,     /* 等待超时，作业可能仍在队列/执行中：调用方不得再碰 job */
    SUBMIT_FAILED,      /* 未入队，调用方负责释放 */
} submit_result_t;

static submit_result_t submit(modem_ctx_t *ctx, modem_job_t *job, uint32_t wait_ms)
{
    if (!ctx || !ctx->jobs || !job) {
        return SUBMIT_FAILED;
    }
    job->done = xSemaphoreCreateBinary();
    if (!job->done) {
        return SUBMIT_FAILED;
    }
    modem_job_t *ptr = job;
    if (xQueueSend(ctx->jobs, &ptr, pdMS_TO_TICKS(2000)) != pdTRUE) {
        vSemaphoreDelete(job->done);
        job->done = NULL;
        return SUBMIT_FAILED;
    }
    if (xSemaphoreTake(job->done, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
        vSemaphoreDelete(job->done);
        job->done = NULL;
        return SUBMIT_OK;
    }

    /* 超时：作业可能仍在队列里或正在执行，所有权交给 worker，避免悬空指针 */
    job->abandoned = true;
    if (xSemaphoreTake(job->done, 0) == pdTRUE) {
        /* 极小概率：worker 恰在此刻完成，自己回收 */
        vSemaphoreDelete(job->done);
        job->done = NULL;
        job->abandoned = false;
        return SUBMIT_OK;
    }
    return SUBMIT_TIMEOUT;
}

bool modem_send_sms(int slot, const char *phone, const char *text, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return false;
    }
    modem_job_t *job = job_new(JOB_SEND_SMS);
    if (!job) {
        return false;
    }
    job->timeout_ms = timeout_ms;
    snprintf(job->arg, sizeof(job->arg), "%s", phone ? phone : "");
    snprintf(job->text, sizeof(job->text), "%s", text ? text : "");
    submit_result_t rc = submit(ctx, job, timeout_ms + 8000);
    bool ok = (rc == SUBMIT_OK) && job->ok;
    if (rc != SUBMIT_TIMEOUT) {
        free(job); /* 超时时作业仍归 worker */
    }
    return ok;
}

char *modem_at(int slot, const char *cmd, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return NULL;
    }
    modem_job_t *job = job_new(JOB_AT);
    if (!job) {
        return NULL;
    }
    job->timeout_ms = timeout_ms;
    snprintf(job->arg, sizeof(job->arg), "%s", cmd ? cmd : "");
    submit_result_t rc = submit(ctx, job, timeout_ms + 3000);
    if (rc == SUBMIT_TIMEOUT) {
        return NULL; /* 作业归 worker，结果丢弃 */
    }
    char *result = (rc == SUBMIT_OK) ? job->result : NULL;
    free(job);
    return result;
}

static bool reset_job(modem_ctx_t *ctx, modem_job_type_t type, uint32_t wait_ms)
{
    modem_job_t *job = job_new(type);
    if (!job) {
        return false;
    }
    submit_result_t rc = submit(ctx, job, wait_ms);
    bool ok = rc == SUBMIT_OK && job->ok;
    if (rc != SUBMIT_TIMEOUT) {
        free(job);
    }
    return ok;
}

bool modem_hard_reset(int slot, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx ? reset_job(ctx, JOB_HARD_RESET, timeout_ms) : false;
}

bool modem_soft_reset(int slot, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx ? reset_job(ctx, JOB_SOFT_RESET, timeout_ms) : false;
}

bool modem_reinit(int slot, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx ? reset_job(ctx, JOB_INIT, timeout_ms) : false;
}

bool modem_try_unlock_sim(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return false;
    }
    /* 未配置 PIN：立即返回，不建作业、不发 AT（默认空 = 原行为） */
    char pin[9] = {0};
    if (!config_get_sim_pin(slot, pin, sizeof(pin))) {
        return true;
    }
    memset(pin, 0, sizeof(pin));
    /* 本次启动已达 2 次：不再入队/查询，避免 netmon 每轮空跑 */
    if (ctx->pin_attempts >= 2) {
        return false;
    }

    modem_job_t *job = job_new(JOB_SIM_UNLOCK);
    if (!job) {
        return false;
    }
    submit_result_t rc = submit(ctx, job, 30000);
    bool ok = rc == SUBMIT_OK && job->ok;
    if (rc != SUBMIT_TIMEOUT) {
        free(job);
    }
    return ok;
}

bool modem_ping_ip(int slot, const char *ip, modem_ping_result_t *out, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return false;
    }
    modem_job_t *job = job_new(JOB_PING);
    if (!job) {
        return false;
    }
    if (ip && *ip) {
        snprintf(job->arg, sizeof(job->arg), "%s", ip);
    }
    job->timeout_ms = timeout_ms;
    submit_result_t rc = submit(ctx, job, timeout_ms + 20000);
    bool ok = rc == SUBMIT_OK && job->ping.success;
    if (out) {
        if (rc == SUBMIT_OK) {
            *out = job->ping;
        } else if (!out->detail[0]) {
            snprintf(out->detail, sizeof(out->detail), "操作超时");
        }
    }
    if (rc != SUBMIT_TIMEOUT) {
        free(job);
    }
    return ok;
}

bool modem_ping(int slot, modem_ping_result_t *out, uint32_t timeout_ms)
{
    return modem_ping_ip(slot, NULL, out, timeout_ms);
}

bool modem_http_get(int slot, const char *url, modem_http_result_t *out, uint32_t timeout_ms)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (!ctx) {
        return false;
    }
    modem_job_t *job = job_new(JOB_HTTP_GET);
    if (!job) {
        return false;
    }
    snprintf(job->text, sizeof(job->text), "%s", url ? url : "");
    job->timeout_ms = timeout_ms;
    submit_result_t rc = submit(ctx, job, timeout_ms + 20000);
    bool ok = rc == SUBMIT_OK && job->http.success;
    if (out) {
        if (rc == SUBMIT_OK) {
            *out = job->http;
        } else if (!out->detail[0]) {
            snprintf(out->detail, sizeof(out->detail), "操作超时");
        }
    }
    if (rc != SUBMIT_TIMEOUT) {
        free(job);
    }
    return ok;
}
