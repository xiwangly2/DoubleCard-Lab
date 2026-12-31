/**
 * @file modem_internal.h
 * @brief modem 组件内部上下文（不对外暴露，Web/业务层只包含 modem.h）。
 *
 * 单卡 profile 实例化 1 个 ctx，双卡 profile（CONFIG_SMSF_BOARD_DUAL_ML307A）实例化 2 个；
 * MODEM_SLOT_MAX 与端口表由板级 profile 决定，modem_start() 按端口表逐个启动。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "modem/at_client.h"
#include "modem/modem.h"
#include "modem/modem_port.h"
#include "modem/modem_quirks.h"

typedef struct modem_ctx {
    const modem_port_t *port;
    bool inited;

    /* ---- AT 通道（每卡一份：锁/URC 队列/行缓冲/CNMA 状态）---- */
    at_client_t at;

    /* ---- 作业队列与 worker ---- */
    QueueHandle_t jobs;
    TaskHandle_t worker;
    volatile bool ready;
    volatile bool init_done;
    char model[MODEM_MODEL_MAX];
    char version[MODEM_VERSION_MAX];

    /* ---- URC：短信上报状态机 ---- */
    bool expect_pdu;
    volatile bool sms_cfg_dirty; /* 需要复核 +CNMI（SIM 重新初始化后会丢） */
    int pdu_wait_lines;          /* +CMT 之后夹进来的非 PDU 行数 */
    int64_t pdu_wait_ms;         /* 开始等 PDU 的时刻 */
    int last_urc_stat;
    int sms_check_tick;          /* 未 dirty 时每 10 轮复核一次的计数 */
    int sms_cfg_fail_count;      /* 连续下发失败次数（F7 降频依据） */
    int sms_cfg_backoff_tick;    /* 失败 ≥3 次后，每 10 轮才尝试一次的计数 */

    /* ---- SIM PIN 自动解锁（每槽独立；每次启动最多 2 次）---- */
    int pin_attempts;
    bool pin_fail_logged;
    volatile bool pin_unlock_pending; /* URC 队列入队的去重标志 */

    /* ---- 独占窗口（切卡等长流程）---- */
    int busy_count;
    volatile int64_t busy_kick_us;

    /* ---- 型号怪癖（parse_ati 后指向对应静态表）---- */
    const modem_quirks_t *quirks;
    bool cgact_skip_logged;  /* “本型号不支持 CGACT”→ 每次启动只说明一次 */
    bool en_not_cut_logged;  /* “EN 未切断供电，已转 CFUN=1,1”→ 每次启动只说明一次 */

    /* ---- 统计（P3 内部计数，Web 展示留 P4）---- */
    volatile uint32_t rx_count; /* 成功解码并投递的 +CMT PDU 数 */
    volatile uint32_t tx_count; /* 发送短信成功次数 */

    /* ---- netmon（网络守护）状态 ---- */
    modem_net_cb_t net_cb;
    volatile bool registered; /* 首次检测前不改变 modem_ready() 的判断 */
    uint32_t air_hold_ms;     /* 当前飞行模式保持时长 */
    modem_reg_t last;
    int fail;
    int step;
    int round;
    int weak; /* 已注册但 CSQ=99 的连续次数 */
    bool flight_logged;
    bool busy_logged;         /* 已记过「模组忙，守护暂停」日志 */
    bool busy_timeout_logged; /* 已记过「窗口无心跳放行」日志 */
    bool alerted;             /* 已发过"无法重连"通知（避免重复打扰） */
    int64_t offline_up;       /* 掉线起点的 uptime（秒），0 表示当前在线 */
    time_t offline_wall;
    TaskHandle_t netmon;
} modem_ctx_t;

/** 取 slot 对应的上下文；越界返回 NULL 并记一行日志。 */
modem_ctx_t *modem_ctx_get(int slot);

/** 启动该 ctx 的网络守护任务（内部 API，由 modem_start 调用）。 */
void modem_netmon_start(modem_ctx_t *ctx);
