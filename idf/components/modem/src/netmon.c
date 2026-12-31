/**
 * @file netmon.c
 * @brief 蜂窝网络守护：定期确认 SIM 卡是否还注册在基站上，掉线自动分级自愈。
 *
 * 检测方式全部是 AT 信令查询（AT+CREG? / AT+CEREG? / AT+CSQ / AT+CPIN?），
 * 不上网、不发短信，因此不产生流量与话费；也不需要 SIM 卡支持任何增值业务。
 *
 * 自愈阶梯（仅在连续 2 次确认掉线后触发）：
 *   1. 射频重启：AT+CFUN=4 → AT+CFUN=1 → AT+COPS（按配置重新选网，最轻量）
 *   2. 软重启：AT+CFUN=1,1，等模组自己重启后重新初始化
 *   3. 硬重启：EN 引脚断电，彻底复位模组
 * 三级都失败 → 5 分钟后从第 1 级重新开始，避免无 SIM 卡时无休止地断电。
 *
 * 读卡与驻网分开确认。无卡、锁卡或读卡故障时暂停射频重启。
 * 普通变化按状态通知，多轮自愈失败仍有独立告警。
 *
 * 所有状态在 modem_ctx_t 里（每个 slot 一份），每个 slot 各起一个 netmon 任务；
 * 单卡 profile 只有 slot0，双卡 profile 为 netmon0/netmon1。
 */
#include "modem/modem_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <time.h>

#include "core/config.h"
#include "core/log.h"
#include "core/util.h"
#include "modem/modem_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modem/modem_hw.h"

#define NETMON_FIRST_DELAY_MS 30000    /* 启动后先等初始化，再开始检测 */
#define NETMON_INIT_WAIT_MS 300000     /* 等初始化结束的上限 */
#define NETMON_INTERVAL_MS 60000       /* 在线时的检测间隔 */
#define NETMON_CONFIRM 2               /* 连续失败多少次才判定掉线 */
#define NETMON_REG_WAIT_MS 90000       /* 每级自愈后等待注册的时间 */
#define NETMON_STEP_GAP_MS 4000        /* 一级失败到下一级的间隔 */
#define NETMON_ROUND_BACKOFF_MS 300000 /* 三级都失败后的冷却时间 */
/* 连续多少轮（每轮含一次飞行模式重启）都失败后才提醒用户，避免频繁打扰 */
#define NETMON_ALERT_ROUNDS 5
#define NETMON_RESET_TIMEOUT_MS 240000 /* 软/硬重启作业的等待上限 */
/* 飞行模式保持时长：类似 TCP 退避，首次 10 秒，每失败一次翻倍，上限 5 分钟 */
#define NETMON_AIR_HOLD_MIN_MS 10000
#define NETMON_AIR_HOLD_MAX_MS 300000

static void emit(modem_ctx_t *ctx, modem_net_event_t ev, const char *detail)
{
    if (ctx->net_cb) {
        ctx->net_cb(ctx->port->slot, ev, detail);
    }
}

static const char *reg_text(int stat)
{
    switch (stat) {
    case 0: return "未注册，未搜索";
    case 1: return "已注册，本地网络";
    case 2: return "未注册，正在搜索";
    case 3: return "注册被拒绝";
    case 4: return "注册状态未知";
    case 5: return "已注册，漫游";
    default: return "查询失败";
    }
}

static void csq_text(int csq, char *out, size_t cap)
{
    if (csq < 0) {
        snprintf(out, cap, "信号未知");
    } else if (csq == 99) {
        snprintf(out, cap, "信号未知");
    } else {
        snprintf(out, cap, "信号 %d", csq);
    }
}

/** 解析 +CREG/+CEREG 查询应答中的 <stat>（格式 <n>,<stat>[,...]）。 */
static int parse_reg_stat(const char *resp, const char *prefix)
{
    const char *line = resp ? strstr(resp, prefix) : NULL;
    if (!line) {
        return -1;
    }
    const char *p = strchr(line, ':');
    if (!p) {
        return -1;
    }
    p++;
    char buf[96];
    size_t n = 0;
    while (*p && *p != '\r' && *p != '\n' && n + 1 < sizeof(buf)) {
        buf[n++] = *p++;
    }
    buf[n] = '\0';

    int fields[4] = {-1, -1, -1, -1};
    int cnt = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok && cnt < 4; tok = strtok_r(NULL, ",", &save)) {
        util_trim(tok);
        fields[cnt++] = atoi(tok);
    }
    if (cnt >= 2) {
        return fields[1];
    }
    return cnt == 1 ? fields[0] : -1;
}

static int query_reg(modem_ctx_t *ctx, const char *cmd, const char *prefix)
{
    char *resp = modem_at(ctx->port->slot, cmd, 4000);
    int stat = parse_reg_stat(resp, prefix);
    free(resp);
    return stat;
}

static bool at_ok(modem_ctx_t *ctx, const char *cmd, uint32_t timeout_ms)
{
    char *resp = modem_at(ctx->port->slot, cmd, timeout_ms);
    bool ok = resp != NULL && strstr(resp, "OK") != NULL;
    free(resp);
    return ok;
}

/** 采集一次基站连接状态（4 条 AT，约 1~2 秒，不产生任何资费）。 */
static void net_check(modem_ctx_t *ctx, modem_reg_t *r)
{
    memset(r, 0, sizeof(*r));
    r->stat = -1;
    r->csq = -1;

    char *resp = modem_at(ctx->port->slot, "AT", 4000);
    r->at_ok = resp != NULL;
    free(resp);
    if (!r->at_ok) {
        ctx->last = *r;
        return;
    }

    resp = modem_at(ctx->port->slot, "AT+CPIN?", 4000);
    r->card=dc_card_parse(resp);
    r->sim_ready=r->card==CARD_READY;
    free(resp);

    int creg = query_reg(ctx, "AT+CREG?", "+CREG:");
    int cereg = query_reg(ctx, "AT+CEREG?", "+CEREG:");
    r->stat = cereg >= 0 ? cereg : creg;
    r->registered = r->sim_ready && (creg == 1 || creg == 5 || cereg == 1 || cereg == 5);

    resp = modem_at(ctx->port->slot, "AT+CSQ", 4000);
    if (resp) {
        const char *p = strstr(resp, "+CSQ:");
        if (p) {
            r->csq = atoi(p + 5);
        }
    }
    free(resp);

    /* 飞行模式是用户的明确选择（Web 开关），守护不能把它"修"回来 */
    resp = modem_at(ctx->port->slot, "AT+CFUN?", 4000);
    if (resp) {
        const char *p = strstr(resp, "+CFUN:");
        r->flight = p && atoi(p + 6) == 4;
    }
    free(resp);

    ctx->last = *r;
}

static bool wait_registered(modem_ctx_t *ctx, uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() / 1000 + timeout_ms;
    while (esp_timer_get_time() / 1000 < deadline) {
        modem_reg_t r;
        net_check(ctx, &r);
        if (r.registered) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(8000));
    }
    return false;
}

/** 飞行模式保持时长退避：每失败一次翻倍，到 5 分钟为止。 */
static void air_hold_escalate(modem_ctx_t *ctx)
{
    uint32_t next = ctx->air_hold_ms * 2;
    ctx->air_hold_ms = next > NETMON_AIR_HOLD_MAX_MS ? NETMON_AIR_HOLD_MAX_MS : next;
}

/** 注册恢复后回到最短保持时间，下次掉线仍从 10 秒起步。 */
static void air_hold_reset(modem_ctx_t *ctx)
{
    ctx->air_hold_ms = NETMON_AIR_HOLD_MIN_MS;
}

/**
 * 第 1 级：飞行模式保持一段时间后恢复射频并重新选网（最轻量，不重启模组）。
 * 保持时长按 TCP 式退避递增：10s → 20s → 40s → … → 最多 300s，
 * 让模组有更长时间彻底脱离旧小区再重新附着。
 */
static bool rf_cycle(modem_ctx_t *ctx)
{
    MODEM_LOG_LINE(ctx->port->slot, "自愈 1/3：飞行模式保持 %u 秒后恢复射频并重新选网（上次失败会翻倍，最多 %u 秒）",
             (unsigned)(ctx->air_hold_ms / 1000), (unsigned)(NETMON_AIR_HOLD_MAX_MS / 1000));
    if (!at_ok(ctx, "AT+CFUN=4", 8000)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(ctx->air_hold_ms));
    if (!at_ok(ctx, "AT+CFUN=1", 20000)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2000));

    /* 恢复选网：自动 -> AT+COPS=0；手动 -> 按 PLMN 重新锁定。
     * 不能无条件 COPS=0，否则会覆盖用户保存的手动选网配置。 */
    uint8_t op_mode, op_act;
    char op_plmn[8] = {0};
    config_lock();
    modem_cfg_t *m = config_modem(ctx->port->slot);
    op_mode = m ? m->operator_mode : OPERATOR_MODE_AUTO;
    op_act = m ? m->operator_act : OPERATOR_ACT_DEFAULT;
    snprintf(op_plmn, sizeof(op_plmn), "%s", m ? m->operator_code : "");
    config_unlock();
    char *resp;
    if (op_mode == OPERATOR_MODE_MANUAL && op_plmn[0] != '\0') {
        char cops[64];
        snprintf(cops, sizeof(cops), "AT+COPS=1,2,\"%s\",%u", op_plmn, (unsigned)op_act);
        resp = modem_at(ctx->port->slot, cops, 60000);
    } else {
        resp = modem_at(ctx->port->slot, "AT+COPS=0", 30000);
    }
    free(resp);

    /* CFUN 循环会丢掉运行期设置：短信直报、PDU 模式、禁用数据连接。
     * 注意顺序：实测 ML307Y 要等 SIM 重新 READY（CFUN=1 后约 8 秒）才把 +CNMI
     * 清回默认值，太早下发会被这次清零覆盖，之后就一直收不到短信。
     * 所以先等 SIM 就绪，再多等几秒再配置。 */
    for (int i = 0; i < 10; i++) {
        char *sim = modem_at(ctx->port->slot, "AT+CPIN?", 3000);
        bool ready = dc_card_parse(sim)==CARD_READY;
        free(sim);
        if (ready) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    vTaskDelay(pdMS_TO_TICKS(3000));
    at_ok(ctx, "AT+CNMI=2,2,0,0,0", 3000);
    at_ok(ctx, "AT+CMGF=0", 3000);
    /* 与初始化同一口径：ML307 系列（含 ML307A）保守跳过 AT+CGACT=0,1。
     * 依据：verify-report-20261224 §2.2 #6。 */
    if (ctx->quirks->cgact_supported) {
        at_ok(ctx, "AT+CGACT=0,1", 8000);
    } else if (!ctx->cgact_skip_logged) {
        MODEM_LOG_LINE(ctx->port->slot, "[ML307] rf_cycle：型号 %s 不支持 AT+CGACT=0,1（P0 实测），跳过",
                 ctx->model[0] ? ctx->model : "未知");
        ctx->cgact_skip_logged = true;
    }
    MODEM_LOG_LINE(ctx->port->slot, "射频已重启，等待重新注册...");
    return true;
}

/** 掉线起点：优先用墙上时间（NTP 已同步），否则退回设备运行时长。 */
static void offline_stamp(const time_t *wall, int64_t up_s, char *out, size_t cap)
{
    if (wall && *wall > 1700000000) {
        struct tm tmv;
        if (localtime_r(wall, &tmv)) {
            strftime(out, cap, "%m-%d %H:%M", &tmv);
            return;
        }
    }
    snprintf(out, cap, "启动后 %lld 分钟", (long long)(up_s / 60));
}

static int offline_minutes(int64_t up_s)
{
    int64_t now_s = esp_timer_get_time() / 1000000;
    return (int)((now_s > up_s ? now_s - up_s : 0) / 60);
}

static const char *change_text(dc_sim_change_t change,const modem_reg_t *r)
{
    switch(change){
    case SIM_LOST: return "模组连续两次未检测到 SIM 卡，请检查卡槽和接触情况。";
    case SIM_SEEN: return r->registered?"SIM 卡已重新就绪，蜂窝网络已注册。":"SIM 卡已重新就绪，正在等待网络注册。";
    case SIM_PIN_REQUIRED: return "SIM 卡已锁定，请检查 PIN 或 PUK 状态。";
    case SIM_IO_ERROR: return "模组报告 SIM 读取异常，请检查卡片或触点。";
    case SIM_UNREGISTERED: return r->stat==3?"SIM 卡已就绪，运营商拒绝注册。":"SIM 卡已就绪，暂未注册蜂窝网络，请检查信号或运营商服务。";
    case SIM_BACK: return "SIM 卡已就绪，蜂窝网络已恢复注册。";
    default: return "";
    }
}

static void netmon_task(void *arg)
{
    modem_ctx_t *ctx = arg;
    const int slot = ctx->port->slot;
    MODEM_LOG_LINE(ctx->port->slot, "蜂窝网络守护已启动：每 %d 秒查询一次基站注册（纯信令，不产生短信/流量）",
             NETMON_INTERVAL_MS / 1000);

    vTaskDelay(pdMS_TO_TICKS(NETMON_FIRST_DELAY_MS));
    for (int i = 0; i < NETMON_INIT_WAIT_MS / 2000 && !modem_init_done(slot); i++) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    dc_sim_watch_t watch={0};
    dc_sim_change_t pending=SIM_SILENT;
    while (1) {
        modem_reg_t r;
        net_check(ctx, &r);
        char csq[24];
        csq_text(r.csq, csq, sizeof(csq));

        bool paused=r.flight || modem_busy(slot) || !modem_init_done(slot);
        dc_sim_change_t change=dc_observe(&watch,r.card,r.registered,r.stat,paused);
        if(change!=SIM_SILENT){
            MODEM_LOG_LINE(slot,"[SIM] %s",change_text(change,&r));
            if(change==SIM_SEEN)ctx->sms_cfg_dirty=true;
            if(change!=SIM_BACK || !ctx->alerted)pending=change;
        }
        // Keep only the latest confirmed change per slot while Wi-Fi is down.
        if(!paused && r.card!=CARD_UNKNOWN && r.card!=CARD_BUSY &&
           watch.candidate==SIM_UNSURE && pending!=SIM_SILENT && ctx->net_cb &&
           ctx->net_cb(slot,MODEM_SIM_STATUS,change_text(pending,&r)))pending=SIM_SILENT;
        if (r.flight) {
            if (!ctx->flight_logged) {
                MODEM_LOG_LINE(ctx->port->slot, "飞行模式已开启，暂停基站检测（关闭飞行模式后自动恢复）");
                modem_set_ready(slot, false); /* 射频关闭，首页不能显示「已就绪」 */
                ctx->flight_logged = true;
            }
            ctx->fail = 0;
            ctx->weak = 0;
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(NETMON_INTERVAL_MS));
            continue;
        }
        if (ctx->flight_logged) {
            MODEM_LOG_LINE(ctx->port->slot, "飞行模式已关闭，恢复基站检测");
            ctx->flight_logged = false;
        }

        if(!paused && (r.card==CARD_MISSING || r.card==CARD_LOCKED || r.card==CARD_ERROR)){
            if(r.card==CARD_LOCKED)modem_try_unlock_sim(slot);
            ctx->registered=false;
            modem_set_ready(slot,false);
            led_set_slot(slot,true);
            ctx->fail=ctx->step=ctx->round=ctx->weak=0;
            ctx->offline_up=0;
            ctx->alerted=false;
            vTaskDelay(pdMS_TO_TICKS(3000));
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(watch.candidate?1000:12000));
            continue;
        }
        if(!paused && watch.candidate!=SIM_UNSURE && watch.candidate!=SIM_NO_SERVICE){
            vTaskDelay(pdMS_TO_TICKS(4000));
            continue;
        }
        /* 已注册但连续读不到信号：注册状态是卡死前的残留值，需要重启射频 */
        if (r.registered && r.csq == 99) {
            if (++ctx->weak >= 3) {
                MODEM_LOG_LINE(ctx->port->slot, "已注册但连续 %d 次读不到信号（CSQ 99），判定为射频卡死", ctx->weak);
                r.registered = false;
                ctx->weak = 0;
            }
        } else if (r.registered) {
            ctx->weak = 0;
        }

        /* F6：短信直报复核放在 busy/注册判定之后。模组正忙（切卡/软重启窗口）时
         * 跳过：该检查是直连 at_command，不看 worker 队列，若在长事务里插队重试
         * 20 次会把切卡/驻网拖慢。注册与掉线两种状态都在这里覆盖。 */
        bool busy = modem_busy(slot);
        if (!busy) {
            /* 无 SIM 就绪时先尝试按配置解锁 SIM PIN（未配置 PIN 时 helper 立即返回，
             * 不发 AT）；随后再做短信直报复核。 */
            if (!r.sim_ready) {
                modem_try_unlock_sim(slot);
            }
            modem_sms_config_check(slot);
        }

        if (r.registered) {
            if (ctx->offline_up > 0) {
                char stamp[40];
                offline_stamp(&ctx->offline_wall, ctx->offline_up, stamp, sizeof(stamp));
                int mins = offline_minutes(ctx->offline_up);
                MODEM_LOG_LINE(ctx->port->slot, "基站注册已恢复（%s，掉线约 %d 分钟）", csq, mins);
                if (ctx->alerted) {
                    char detail[192];
                    snprintf(detail, sizeof(detail),
                             "自 %s 起掉线、多次重连失败，现已自动恢复，掉线约 %d 分钟", stamp,
                             mins);
                    emit(ctx, MODEM_NET_RESTORED, detail);
                    ctx->alerted = false;
                }
            }
            ctx->fail = 0;
            ctx->step = 0;
            ctx->round = 0;
            if(r.csq!=99)ctx->weak=0;
            ctx->busy_logged = false;
            ctx->busy_timeout_logged = false;
            ctx->offline_up = 0;
            ctx->offline_wall = 0;
            air_hold_reset(ctx);
            ctx->registered = true;
            modem_set_ready(slot, true);
            led_set_slot(slot, false);
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(NETMON_INTERVAL_MS));
            continue;
        }

        /* 两条注册查询都无应答（固件不支持）时不下结论，只记日志 */
        if (r.at_ok && (r.stat < 0 || !r.sim_ready)) {
            MODEM_LOG_LINE(ctx->port->slot, "SIM 或网络状态暂时无法确认，跳过本轮检测");
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(NETMON_INTERVAL_MS));
            continue;
        }

        ctx->fail++;
        MODEM_LOG_LINE(ctx->port->slot, "基站检测异常 %d/%d：AT %s，SIM %s，%s，%s", ctx->fail, NETMON_CONFIRM,
                 r.at_ok ? "正常" : "无应答", r.sim_ready ? "就绪" : "未就绪",
                 reg_text(r.stat), csq);

        if (ctx->fail < NETMON_CONFIRM) {
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(NETMON_INTERVAL_MS));
            continue;
        }

        /* 已连续确认掉线：记录掉线起点，开始自愈（日常掉线只记日志，不打扰用户） */
        if (ctx->offline_up == 0) {
            ctx->offline_up = esp_timer_get_time() / 1000000;
            time_t now = time(NULL);
            ctx->offline_wall = now > 1700000000 ? now : 0;
            char stamp[40];
            offline_stamp(&ctx->offline_wall, ctx->offline_up, stamp, sizeof(stamp));
            MODEM_LOG_LINE(ctx->port->slot, "确认掉线（自 %s 起），开始自动重连", stamp);
        }

        /* 切卡等模组独占操作进行中：其流程自管复位与驻网等待，
         * 守护此时升级自愈（尤其 EN 断电）只会互踩，本轮不介入。
         * 卡死判据用心跳而非窗口总时长：持有方在等待循环里持续 kick，
         * 正常长流程（最坏十几分钟）不会误放行；心跳超 120 秒未刷新
         * （持有方异常退出、end 没执行等）才按卡死处理、放行自愈，
         * 避免守护被泄漏的窗口永久关停 */
        bool stalled = busy && modem_busy_stalled(slot);
        if (busy && !stalled) {
            if (!ctx->busy_logged) {
                MODEM_LOG_LINE(ctx->port->slot, "模组正忙（切卡等操作进行中），守护暂停自愈");
                ctx->busy_logged = true;
            }
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(NETMON_INTERVAL_MS));
            continue;
        }
        if (stalled) {
            if (!ctx->busy_timeout_logged) {
                MODEM_LOG_LINE(ctx->port->slot, "独占窗口 120 秒无心跳刷新，按卡死处理，放行自愈");
                ctx->busy_timeout_logged = true;
            }
            /* 落穿到下面的自愈流程 */
        } else {
            ctx->busy_timeout_logged = false;
            if (ctx->busy_logged) {
                MODEM_LOG_LINE(ctx->port->slot, "模组操作已结束，守护恢复自愈");
                ctx->busy_logged = false;
            }
        }
        ctx->registered = false;
        modem_set_ready(slot, false);
        led_set_slot(slot, true);

        ctx->step++;
        if (ctx->step > 3) {
            /* 一轮 = 射频重启 + 软重启 + 硬重启全部失败：此时才值得打扰用户 */
            ctx->step = 1;
            ctx->round++;
            char stamp[40];
            offline_stamp(&ctx->offline_wall, ctx->offline_up, stamp, sizeof(stamp));
            if (ctx->round < NETMON_ALERT_ROUNDS) {
                MODEM_LOG_LINE(ctx->port->slot, "自愈第 %d 轮失败（未达 %d 次飞行模式重连阈值，继续重试），%d 秒后重试",
                         ctx->round, NETMON_ALERT_ROUNDS, NETMON_ROUND_BACKOFF_MS / 1000);
            } else if (!ctx->alerted) {
                char detail[192];
                snprintf(detail, sizeof(detail),
                         "自 %s 起掉线，已连续 %d 次飞行模式重连（含软/硬重启）均未成功，仍在持续重试",
                         stamp, ctx->round);
                MODEM_LOG_LINE(ctx->port->slot, "自愈 %d 轮均失败，发送一次通知：%s", ctx->round, detail);
                emit(ctx, MODEM_NET_FAILED, detail);
                ctx->alerted = true;
            } else {
                MODEM_LOG_LINE(ctx->port->slot, "自愈第 %d 轮仍失败（已通知过，不再重复发送），%d 秒后重试", ctx->round,
                         NETMON_ROUND_BACKOFF_MS / 1000);
            }
            vTaskDelay(pdMS_TO_TICKS(NETMON_ROUND_BACKOFF_MS));
        }

        bool ok = false;
        if (ctx->step == 1) {
            ok = rf_cycle(ctx) && wait_registered(ctx, NETMON_REG_WAIT_MS);
            if (!ok) {
                air_hold_escalate(ctx); /* 这次飞行模式没能救回来：下次保持更久 */
            }
        } else if (ctx->step == 2) {
            MODEM_LOG_LINE(ctx->port->slot, "自愈 2/3：软重启模组（AT+CFUN=1,1）");
            ok = modem_soft_reset(slot, NETMON_RESET_TIMEOUT_MS);
        } else {
            MODEM_LOG_LINE(ctx->port->slot, "自愈 3/3：硬重启模组（EN 断电）");
            ok = modem_hard_reset(slot, NETMON_RESET_TIMEOUT_MS);
        }

        if (ok) {
            MODEM_LOG_LINE(ctx->port->slot, "基站重连成功（第 %d 级措施，掉线约 %d 分钟）", ctx->step,
                     offline_minutes(ctx->offline_up));
            ctx->fail = 0;
            ctx->step = 0;
            ctx->round = 0;
            air_hold_reset(ctx);
            ctx->registered = true;
            modem_set_ready(slot, true);
            led_set_slot(slot, false);
        } else {
            MODEM_LOG_LINE(ctx->port->slot, "第 %d 级基站重连失败，继续升级处理", ctx->step);
            vTaskDelay(pdMS_TO_TICKS(NETMON_STEP_GAP_MS));
        }
    }
}

void modem_set_net_event_handler(modem_net_cb_t cb)
{
    /* 每个 slot 一份回调：双卡时任一张卡的自愈事件都要能上抛（回调里带 slot）。 */
    const int slots = modem_slot_count();
    for (int slot = 0; slot < slots; slot++) {
        modem_ctx_t *ctx = modem_ctx_get(slot);
        if (ctx) {
            ctx->net_cb = cb;
        }
    }
}

void modem_net_info(int slot, modem_reg_t *out)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    if (out) {
        if (ctx) {
            *out = ctx->last;
        } else {
            memset(out, 0, sizeof(*out));
            out->stat = -1;
            out->csq = -1;
        }
    }
}

bool modem_registered(int slot)
{
    modem_ctx_t *ctx = modem_ctx_get(slot);
    return ctx && ctx->registered;
}

void modem_netmon_start(modem_ctx_t *ctx)
{
    ctx->registered = true; /* 首次检测前不改变 modem_ready() 的判断 */
    ctx->air_hold_ms = NETMON_AIR_HOLD_MIN_MS;
    ctx->last.stat = -1;
    ctx->last.csq = -1;
    ctx->fail = 0;
    ctx->step = 0;
    ctx->round = 0;
    ctx->weak = 0;
    ctx->flight_logged = false;
    ctx->busy_logged = false;
    ctx->busy_timeout_logged = false;
    ctx->alerted = false;
    ctx->offline_up = 0;
    ctx->offline_wall = 0;

    char name[16];
    snprintf(name, sizeof(name), "netmon%u", (unsigned)ctx->port->slot);
    if (xTaskCreate(netmon_task, name, 4096, ctx, 3, &ctx->netmon) != pdPASS) {
        MODEM_LOG_LINE(ctx->port->slot, "蜂窝网络守护任务创建失败");
    }
}
