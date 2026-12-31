/**
 * @file modem.h
 * @brief 4G 模组服务：按 slot 初始化、收发短信、AT 转发、软/硬重启。
 *
 * 实例数由板级 profile 决定：单卡（默认）1 个 slot，双卡（CONFIG_SMSF_BOARD_DUAL_ML307A）
 * 2 个 slot，各自一套 UART/at_client/worker/netmon。所有 API 都带 `int slot`；
 * 传入越界 slot 会返回失败/NULL 并记日志。
 *
 * 所有耗时操作都投递到对应实例的工作队列（modem 任务）执行，调用方同步等待结果，
 * 因此 HTTP 处理器和转发逻辑都不会直接和串口时序纠缠。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "core/board.h"
#include "modem/sim_watch.h"
#include "esp_err.h"
#include "modem/at_client.h"

#define MODEM_MODEL_MAX 32
#define MODEM_VERSION_MAX 64

/** 当前启用的模组实例数（单卡 1 / 双卡 2，按端口表与 profile 取较小值）。 */
int modem_slot_count(void);

/** 启动模组服务（创建任务与队列，并投递初始化任务）。 */
esp_err_t modem_start(void);

/**
 * 取该 slot 的 AT 通道句柄（eSIM 等需要直接跑 AT 的模块使用）。
 * slot 越界返回 NULL。
 */
at_client_t *modem_at_client(int slot);

/**
 * 该 slot 是否可用：初始化完成且当前已注册基站（由网络守护维护）。
 */
bool modem_ready(int slot);

/** 任意一个 slot 就绪（首页总状态用；单卡时等同于 modem_ready(0)）。 */
bool modem_any_ready(void);

/** 该 slot 的开机初始化流程是否已结束（无论成功失败）。 */
bool modem_init_done(int slot);

/** 供网络守护更新就绪状态（重连成功/确认掉线时调用）。 */
void modem_set_ready(int slot, bool ready);

/**
 * 模组独占操作窗口（切卡等自管复位与驻网等待的流程）：计数式，
 * modem_busy() 为「计数 > 0」。窗口内网络守护暂停自愈升级
 * （射频重启/软重启/硬重启），避免与操作流程互踩。
 * - begin/end 必须成对；计数用原子操作增减，允许 begin 与 end 分处不同任务
 *   （如 Web 切换在异步任务 begin、其复位任务 end）；end 在计数为 0 时被调用
 *   会记一行日志，便于排查配对错误。
 * - try_begin：计数为 0 才 +1 并返回 true，已有窗口在跑返回 false。上层流程
 *   （sched 定时切卡 / Web 手动切换）用它互斥：同一时刻只允许一个切卡流程，
 *   拿到 false 的一方直接放弃/稍后重试，不要再 begin 叠一层。
 * - kick：长流程在等待循环里刷新心跳（begin 自带一次）。守护只看「距最后
 *   一次心跳多久」判卡死，与流程总时长解耦——正常长流程不会被误放行，
 *   真卡死（持有方异常退出、end 没执行）也能被及时识别。
 */
void modem_busy_begin(int slot);
bool modem_busy_try_begin(int slot);
void modem_busy_end(int slot);
void modem_busy_kick(int slot);
bool modem_busy(int slot);
/** 窗口在跑、但心跳已超过 120 秒未刷新：视为持有方卡死。 */
bool modem_busy_stalled(int slot);

/* ---- 基站连接状态（网络守护维护）---- */

typedef struct {
    bool at_ok;      /* 模组是否响应 AT */
    dc_card_t card;  /* 模组读卡状态，与基站注册分开 */
    bool sim_ready;  /* AT+CPIN? 是否 READY */
    bool registered; /* CREG 或 CEREG 为 1(本地)/5(漫游) */
    bool flight;     /* 用户手动开启了飞行模式（CFUN=4），守护不介入 */
    int stat;        /* 注册状态码 0..5，-1 未知 */
    int csq;         /* 0..31 信号强度，99 无信号，-1 未知 */
} modem_reg_t;

/** 最近一次基站检测结果。 */
void modem_net_info(int slot, modem_reg_t *out);

/** 当前是否已注册基站（网络守护维护，未检测过时为 true）。 */
bool modem_registered(int slot);

typedef enum {
    MODEM_NET_FAILED = 0, /* 射频/软/硬重启多轮都救不回来：此时才通知用户 */
    MODEM_SIM_STATUS,
    MODEM_NET_RESTORED,   /* 发过失败通知后又自动恢复 */
} modem_net_event_t;

typedef bool (*modem_net_cb_t)(int slot, modem_net_event_t ev, const char *detail);

/**
 * 注册网络事件回调。
 * 持续读卡变化、网络状态变化和自愈结果按卡上报。Wi-Fi 未连接时返回 false。
 *
 * 回调带 slot（按卡上抛；单卡固定 0）。
 */
void modem_set_net_event_handler(modem_net_cb_t cb);

/**
 * 注册来电通知回调（P8）：at_client 识别到来电号码后按 slot 上抛。
 * 回调在 URC 分发上下文执行，**必须非阻塞**、不得发起 AT 事务。
 */
typedef void (*modem_call_cb_t)(int slot, const char *caller);
void modem_set_call_handler(modem_call_cb_t cb);

/** 型号/固件版本（初始化前为空串）。 */
const char *modem_model(int slot);
const char *modem_version(int slot);

/** 发送短信（阻塞，直到模组返回 OK/ERROR 或超时）。 */
bool modem_send_sms(int slot, const char *phone, const char *text, uint32_t timeout_ms);

/** 执行任意 AT 指令，返回 malloc 的应答文本（调用者 free）。 */
char *modem_at(int slot, const char *cmd, uint32_t timeout_ms);

/** 硬重启（EN 断电）+ 重新初始化。 */
bool modem_hard_reset(int slot, uint32_t timeout_ms);
/** 软重启（AT+CFUN=1,1）+ 重新初始化。 */
bool modem_soft_reset(int slot, uint32_t timeout_ms);

/** 重新执行初始化流程（例如注册失败后）。 */
bool modem_reinit(int slot, uint32_t timeout_ms);

/**
 * 按 slot 配置尝试 SIM PIN 自动解锁（走该槽的 worker 队列，阻塞到完成）。
 * 未配置 PIN 时立即返回 true（不产生任何 AT/日志）；每槽每次启动最多 2 次；
 * 日志绝不打印 PIN。slot 越界返回 false。
 */
bool modem_try_unlock_sim(int slot);

typedef struct {
    bool success;
    char detail[128];
} modem_ping_result_t;

/**
 * 临时激活数据连接并 ping 指定目标，完成后自动关闭数据连接。
 * @param ip 目标 IP 或域名；为 NULL/空时默认 8.8.8.8。
 */
bool modem_ping_ip(int slot, const char *ip, modem_ping_result_t *out, uint32_t timeout_ms);

/** 兼容旧调用：ping 默认目标。 */
bool modem_ping(int slot, modem_ping_result_t *out, uint32_t timeout_ms);

typedef struct {
    bool success;
    char detail[160];
    int bytes; /* 实际收到的 body 字节数，-1 表示未知 */
} modem_http_result_t;

/**
 * 主动访问 http/https 网址（保号 / 消耗少量流量）。
 * 用模组 MHTTP 指令发起 GET，统计响应字节数，完成后删除实例并关闭数据连接。
 * @param url 形如 https://host/path，path 支持 ?a=b 查询串。
 */
bool modem_http_get(int slot, const char *url, modem_http_result_t *out, uint32_t timeout_ms);

/**
 * 复核「短信直报」配置（+CNMI=2,2 / +CMGF=0），被模组清掉就重新下发。
 *
 * ML307Y 在 CFUN 复位后（SIM 重新 +CPIN: READY 前后）会把 +CNMI 恢复成默认的
 * 0,0,0,0,0，之后不再上报 +CMT，表现为「收不到短信且日志毫无动静」。网络守护
 * 每分钟调一次即可；配置正常时只是多一条 AT+CNMI? 查询。
 */
void modem_sms_config_check(int slot);
