/**
 * @file at_client.h
 * @brief AT 指令通道实例：UART 读写串行化 + 主动上报（URC）分发。
 *
 * 设计要点：
 *  - 每个实例（slot）一把递归锁、一份行缓冲、一个 URC 队列、一个读任务；
 *  - 所有 AT 交互都经过实例的锁，天然串行，避免同端口的事务互踩；
 *  - 事务等待期间收到的非应答行（如 +CMT:）会转交 URC 回调，不会丢短信；
 *  - 空闲时由独立读任务把 URC 分发给上层，并补发 +CMT 的 AT+CNMA 确认。
 *
 * 实例数由板级 profile 决定（单卡 1 / 双卡 2），每实例持有自己的锁、行缓冲、
 * URC 队列与读任务；URC 回调由 URC 互斥串行化。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/uart.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "modem/modem_port.h"
#include "sdkconfig.h"

#define AT_LINE_MAX 512
/* 来电号码缓冲（P8）：固定 32 字节 + 结束符，不动态分配 */
#define AT_CALL_NUMBER_MAX 32
/* URC 队列深度（每实例，队列在堆上）：单卡 8；双卡每卡 6，两台共省约 2KB 堆
 * （6×512 vs 8×512 每实例，双实例）。队列满走同步 fallback，深度仍远大于
 * 单条短信的两行（+CMT + PDU）。 */
#if CONFIG_SMSF_BOARD_DUAL_ML307A
#define AT_URC_QUEUE_DEPTH 6
#else
#define AT_URC_QUEUE_DEPTH 8
#endif

typedef enum {
    AT_RESULT_OK = 0,
    AT_RESULT_ERROR,
    AT_RESULT_TIMEOUT,
} at_result_t;

/** URC 回调：user 为注册时传入的上下文（modem 层传 modem_ctx_t *）。 */
typedef void (*at_urc_cb_t)(void *user, const char *line);

/** 空闲回调：at_reader 排空 URC 队列后、不在任何 AT 事务期间调用。 */
typedef void (*at_idle_cb_t)(void *user);

/**
 * 来电回调（P8）：仅在识别到 MT 来电振铃（+CLCC dir=1 stat=4）且号码非空时触发，
 * 同一振铃周期同一号码只回调一次。
 *
 * 在 URC 互斥内执行（可能来自 at_reader 或事务 fallback），**必须非阻塞**、不得发起
 * AT 事务；caller 指向实例内固定缓冲，回调返回后可能被改写，需要保留请自行拷贝。
 */
typedef void (*at_call_cb_t)(void *user, int slot, const char *caller);

typedef struct at_client {
    const modem_port_t *port;

    SemaphoreHandle_t lock;
    /** URC 状态机互斥：reader drain 与队列满同步 fallback 都经它串行（锁序 AT→URC）。 */
    SemaphoreHandle_t urc_lock;
    TaskHandle_t reader;
    QueueHandle_t urc_queue;

    at_urc_cb_t urc_cb;
    void *urc_user;
    at_idle_cb_t idle_cb;
    void *idle_user;
    at_call_cb_t call_cb;
    void *call_user;

    char line[AT_LINE_MAX];
    size_t line_len;

    /* ---- 来电 URC 状态机（P8，由 urc_lock 保护）---- */
    volatile bool call_ringing; /* 当前振铃周期有效（收到 RING 或 +CLCC 来电） */
    bool call_notified;         /* 本周期已回调过号码（去重依据） */
    char call_number[AT_CALL_NUMBER_MAX + 1];
    volatile int64_t call_cycle_ms; /* 当前周期起点（ms）；超时自动解除 */

    /** OK 后继续等尾随数据行的窗口（来自 quirks，默认 400ms）。 */
    uint32_t ok_drain_ms;

    /** +CMT 直推确认（AT+CSMS=1 成功后才发 AT+CNMA=0）。 */
    bool cnma_enabled;
    volatile int cnma_pending;

    /* 低频诊断计数（只用于控制日志频率，不参与逻辑） */
    volatile uint32_t urc_fallback_count; /* URC 队列满、同步处理的次数 */
    volatile uint32_t partial_drop_count; /* 事务开始前丢弃半行的次数 */
} at_client_t;

/** 安装该实例的 UART 驱动并启动 URC 读任务。 */
esp_err_t at_client_init(at_client_t *at, const modem_port_t *port);

/** 执行一条 AT 指令，收集应答到 resp（可为 NULL），直到 OK/ERROR/超时。 */
at_result_t at_command(at_client_t *at, const char *cmd, char *resp, size_t resp_cap,
                       uint32_t timeout_ms);

/**
 * 敏感指令（如 `AT+CPIN="1234"`）：实际发送 cmd，但日志只打印 log_cmd，
 * 并丢弃模组回显的整行 cmd，保证 PIN 不进入日志/Web 日志环。
 */
at_result_t at_command_masked(at_client_t *at, const char *cmd, const char *log_cmd,
                              char *resp, size_t resp_cap, uint32_t timeout_ms);

/** 便捷封装：只关心是否返回 OK。 */
bool at_command_ok(at_client_t *at, const char *cmd, uint32_t timeout_ms);

/**
 * PDU 模式发送短信：AT+CMGS=<tpdu_len> → 等待 '>' → 发送 PDU + Ctrl-Z。
 * @param pdu_hex  十六进制 PDU（不含 SMSC 前缀的 TPDU 也行，由上层决定）
 * @param tpdu_len TPDU 字节数（即 AT+CMGS 的参数）
 */
bool at_send_pdu(at_client_t *at, const char *pdu_hex, int tpdu_len, uint32_t timeout_ms);

/**
 * 发送指令并等待“包含 keyword 的行”，把该行拷到 line_out。
 * 期间收到的不相关行继续交给 URC 回调（例如 ping 等待 +MPING 上报）。
 */
bool at_command_wait_for(at_client_t *at, const char *cmd, const char *keyword,
                         char *line_out, size_t cap, uint32_t timeout_ms);

/**
 * 发送指令并捕获“含 prefix 的那一行”的完整原文（不含换行）。
 *
 * 专供 +CGLA / +CSIM 这类单行可达数 KB 的应答使用：不走 AT_LINE_MAX 的定长行缓冲，
 * 直接按字节写入调用方给的 out（cap 至少 2×最大 APDU 应答 + 32）。
 * 返回 AT_RESULT_OK 表示拿到了该行且模组返回 OK；out 为空表示没有匹配行。
 */
at_result_t at_command_capture(at_client_t *at, const char *cmd, const char *prefix,
                               char *out, size_t cap, uint32_t timeout_ms);

/**
 * 同上，但允许多一种匹配方式：纯数字行（部分模组的 +CCHO 应答不带前缀，只回一个通道号）。
 */
at_result_t at_command_capture_ex(at_client_t *at, const char *cmd, const char *prefix,
                                  bool numeric_line, char *out, size_t cap,
                                  uint32_t timeout_ms);

void at_set_urc_handler(at_client_t *at, at_urc_cb_t cb, void *user);

/** 注册来电回调（P8，见 at_call_cb_t 说明）。 */
void at_set_call_handler(at_client_t *at, at_call_cb_t cb, void *user);

/** 清除当前来电振铃状态（模组重新初始化时调用，避免残留状态吞掉后续来电）。 */
void at_call_state_reset(at_client_t *at);

/**
 * 注册空闲回调（只能有一个）：at_reader 排空 URC 队列后调用。
 *
 * 用于「收到 URC 后需要回一条 AT，但回调本身可能运行在别的 AT 事务里」
 * 的场景：URC 处理里只置标志，真正的命令放到空闲回调里发，就不会在事务
 * 中途重入串口、抢走上一条命令的应答。
 */
void at_set_idle_handler(at_client_t *at, at_idle_cb_t cb, void *user);

/** OK→数据行 的收尾窗口（来自 quirks）。 */
void at_set_ok_drain_ms(at_client_t *at, uint32_t ms);

/** 开启/关闭 +CMT 的 CNMA 确认（AT+CSMS=1 成功时为 true）。 */
void at_cnma_set_enabled(at_client_t *at, bool enabled);

/** 记录一条待确认的 +CMT；由 at_reader 空闲时逐条发 AT+CNMA=0。 */
void at_cnma_ack(at_client_t *at);

/** 多步操作期间独占串口（递归锁，可嵌套）。 */
void at_lock(at_client_t *at);
void at_unlock(at_client_t *at);
