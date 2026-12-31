#include "modem/at_client.h"

#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "core/util.h"
#include "modem/modem_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* 控制台必须走 USB-Serial/JTAG：双卡方案里 UART0 要留给 SIM1 的模组，
 * 一旦把控制台改回 UART 就会和模组抢串口（日志灌进模组/AT 应答被控制台吃掉）。 */
#if !CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#error "本项目要求 CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y（UART0 要留给双卡方案的 SIM1 模组）"
#endif
/* 即使 USB-JTAG 开着，也不允许任何 UART 控制台占用 UART0：
 * IDF 在 USB-JTAG 控制台下把 CONFIG_ESP_CONSOLE_UART_NUM 设为 -1。 */
#if defined(CONFIG_ESP_CONSOLE_UART_DEFAULT) || defined(CONFIG_ESP_CONSOLE_UART_CUSTOM) || \
    (defined(CONFIG_ESP_CONSOLE_UART_NUM) && CONFIG_ESP_CONSOLE_UART_NUM >= 0)
#error "检测到 UART 控制台：UART0 必须留给 SIM1 的模组，请改用 USB-Serial/JTAG 控制台"
#endif

#define AT_UART_RX_BUF 2048
#define AT_UART_TX_BUF 1024

/* URC 行缓冲。+CMT 的 PDU 是完整十六进制整行，一条满段 UCS2 PDU 约 330~360
 * 个 hex 字符。旧的 400 上限对个别长报文（长 SMSC + 长字母数字发送方）会截断，
 * 截断后 hex 变奇数、looks_like_pdu 直接判失败 → 整段丢失。这里与 AT_LINE_MAX
 * 对齐到 512，留足余量。 */
#define AT_URC_LINE_MAX 512

/* OK 后补收数据行的默认窗口；主线按 quirks 覆盖（ML307 系列为 400ms）。 */
#define AT_DEFAULT_OK_DRAIN_MS 400

/* 有的模组（ML307Y）会先回 OK，再把 CCHO/CGLA 的数据行吐出来；收到 OK 后再等这么久 */
#define AT_PAYLOAD_GRACE_MS 3000

typedef struct {
    char line[AT_URC_LINE_MAX];
} at_urc_item_t;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ---- 来电 URC 状态机（P8）----
 *
 * ML307A 真机实测：来电时上报
 *   RING
 *   +CLCC: 1,1,4,0,0,"13800138000",129,"",0,0
 *   NO CARRIER
 * +CLCC 字段按 3GPP TS 27.007：call_id,dir,stat,mode,mpty,"number",type,"alpha",priority,privacy。
 * 只认 MT 来电振铃（dir=1 被叫、stat=4 incoming）且号码非空；同一振铃周期同一号码只回调一次。
 * NO CARRIER 结束周期；若丢失，90 秒安全超时或收到非 4 状态的 +CLCC 自动解除，避免永久吞掉后续来电。
 * 绝不在这里发任何 AT（不接听、不挂断），只把号码交给上层。
 */
#define AT_CALL_RING_TIMEOUT_MS 90000

/* 取下一个逗号分隔字段；带引号的字段去掉两端引号（不处理引号内逗号，号码/状态字段不需要）。 */
static bool clcc_next_field(const char **pp, char *out, size_t cap)
{
    const char *p = *pp;
    if (!p || cap == 0) {
        return false;
    }
    while (*p == ' ') p++;
    size_t n = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') {
            if (n + 1 < cap) out[n++] = *p;
            p++;
        }
        if (*p == '"') p++;
        while (*p && *p != ',') p++;
    } else {
        while (*p && *p != ',') {
            if (n + 1 < cap) out[n++] = *p;
            p++;
        }
        while (n > 0 && out[n - 1] == ' ') n--;
    }
    out[n] = '\0';
    if (*p == ',') p++;
    *pp = p;
    return true;
}

static bool clcc_parse(const char *line, int *dir, int *stat, char *number, size_t cap)
{
    const char *p = strchr(line, ':');
    if (!p) {
        return false;
    }
    p++;
    char field[AT_CALL_NUMBER_MAX + 1];
    if (!clcc_next_field(&p, field, sizeof(field))) return false; /* call_id */
    if (!clcc_next_field(&p, field, sizeof(field))) return false;
    *dir = atoi(field);
    if (!clcc_next_field(&p, field, sizeof(field))) return false;
    *stat = atoi(field);
    if (!clcc_next_field(&p, field, sizeof(field))) return false; /* mode */
    if (!clcc_next_field(&p, field, sizeof(field))) return false; /* mpty */
    if (!clcc_next_field(&p, number, cap)) return false;
    return true;
}

static void call_state_clear(at_client_t *at)
{
    at->call_ringing = false;
    at->call_notified = false;
    at->call_number[0] = '\0';
    at->call_cycle_ms = 0;
}

static bool call_state_expired(const at_client_t *at, int64_t now)
{
    return at->call_ringing && at->call_cycle_ms > 0 &&
           now - at->call_cycle_ms >= AT_CALL_RING_TIMEOUT_MS;
}

static void call_expire_locked(at_client_t *at, int64_t now)
{
    if (!call_state_expired(at, now)) {
        return;
    }
    call_state_clear(at);
    MODEM_LOG_LINE(at->port->slot, "来电振铃状态超时（%d 秒未收到 NO CARRIER），已自动解除",
                   AT_CALL_RING_TIMEOUT_MS / 1000);
}

/** 空闲期由 at_reader 检查超时：仅在确实处于振铃周期时短暂取 URC 锁。 */
static void call_check_timeout(at_client_t *at)
{
    if (!at->call_ringing) {
        return;
    }
    if (!at->urc_lock) {
        call_expire_locked(at, now_ms());
        return;
    }
    if (xSemaphoreTake(at->urc_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    call_expire_locked(at, now_ms());
    xSemaphoreGive(at->urc_lock);
}

/** 在 URC 锁内处理一行来电相关 URC；不阻塞、不发起 AT。 */
static void call_process_line(at_client_t *at, const char *line)
{
    if (!line || !line[0]) {
        return;
    }
    int64_t now = now_ms();
    call_expire_locked(at, now);

    if (strcmp(line, "RING") == 0) {
        if (!at->call_ringing) {
            call_state_clear(at);
            at->call_ringing = true;
            at->call_cycle_ms = now;
            MODEM_LOG_LINE(at->port->slot, "检测到 RING（来电振铃，等待号码）");
        }
        return;
    }

    if (util_starts_with(line, "NO CARRIER")) {
        if (at->call_ringing) {
            call_state_clear(at);
            MODEM_LOG_LINE(at->port->slot, "来电结束（NO CARRIER）");
        }
        return;
    }

    if (!util_starts_with(line, "+CLCC:")) {
        return;
    }

    int dir = -1, stat = -1;
    char number[AT_CALL_NUMBER_MAX + 1];
    if (!clcc_parse(line, &dir, &stat, number, sizeof(number))) {
        return;
    }
    if (stat != 4) {
        /* NO CARRIER 丢失时的兜底：收到非来电振铃状态就解除去重状态 */
        if (at->call_ringing) {
            call_state_clear(at);
            MODEM_LOG_LINE(at->port->slot, "来电状态结束（+CLCC dir=%d stat=%d）", dir, stat);
        }
        return;
    }
    if (dir != 1) {
        return; /* 只处理被叫（MT）来电 */
    }
    if (number[0] == '\0') {
        if (!at->call_ringing) {
            call_state_clear(at);
            at->call_ringing = true;
            at->call_cycle_ms = now;
            MODEM_LOG_LINE(at->port->slot, "收到 +CLCC 来电振铃但号码为空，等待号码");
        }
        return;
    }
    if (at->call_notified && strcmp(at->call_number, number) == 0) {
        return; /* 同一振铃周期同一号码：已回调过，不重复推送 */
    }
    bool first_number = at->call_number[0] == '\0';
    if (!at->call_ringing) {
        call_state_clear(at);
        at->call_ringing = true;
    }
    snprintf(at->call_number, sizeof(at->call_number), "%s", number);
    at->call_notified = true;
    if (first_number) {
        at->call_cycle_ms = now; /* 安全超时从第一次看到号码算起 */
    }
    MODEM_LOG_LINE(at->port->slot, "来电：%s", at->call_number);
    if (at->call_cb) {
        at->call_cb(at->call_user, at->port->slot, at->call_number);
    }
}

/**
 * 事务期间读到的非应答行不直接回调，而是排队交给 at_reader 统一解析。
 * 这样 URC 状态机永远只在一个任务里运行，不会因为事务上下文而错位或丢短信。
 */
/**
 * URC 回调的唯一入口：reader drain 与队列满同步 fallback 都经这把实例级互斥，
 * 保证同一 ctx 的 URC 状态机不会被两个任务并发进入（F4）。
 *
 * 锁序固定为「AT 锁 → URC 锁」：调用方若持有 AT 锁（事务期间 fallback），
 * 这里再取 URC 锁；反向（先 URC 再 AT）绝不允许。回调内部不发起 AT 事务。
 */
static void urc_dispatch(at_client_t *at, const char *line)
{
    if (!at->urc_cb && !at->call_cb) {
        return;
    }
    bool locked = false;
    if (at->urc_lock) {
        if (xSemaphoreTake(at->urc_lock, portMAX_DELAY) != pdTRUE) {
            return;
        }
        locked = true;
    }
    if (at->urc_cb) {
        at->urc_cb(at->urc_user, line);
    }
    call_process_line(at, line);
    if (locked) {
        xSemaphoreGive(at->urc_lock);
    }
}

static void urc_defer(at_client_t *at, const char *line)
{
    if (!at->urc_queue) {
        urc_dispatch(at, line);
        return;
    }
    at_urc_item_t item;
    snprintf(item.line, sizeof(item.line), "%s", line);
    if (xQueueSend(at->urc_queue, &item, 0) != pdTRUE) {
        /* 队列满：宁可同步处理，也不要丢 URC（很可能是短信）。
         * 每条都打日志会刷屏，只打第 1 次与每 100 次（F4）。 */
        uint32_t n = __atomic_add_fetch(&at->urc_fallback_count, 1, __ATOMIC_SEQ_CST);
        if (n == 1 || n % 100 == 0) {
            MODEM_LOG_LINE(at->port->slot, "URC 队列满，改为同步处理（第 %u 次；深度 %d）",
                           (unsigned)n, AT_URC_QUEUE_DEPTH);
        }
        urc_dispatch(at, line);
    }
}

/**
 * 事务开始前丢弃上一次遗留的半行（F27）。
 *
 * read_line 会把未收完的一行留在 at->line；若新事务直接开始发送，命令应答的
 * 字节会拼到这条半行上，合成 `…+CMxOK` 之类的错误行，导致本次命令超时。
 * 事务边界上放弃半行并低频记日志，比“保留等它收完”可靠。
 */
static void drop_partial_line(at_client_t *at)
{
    if (at->line_len == 0) {
        return;
    }
    at->line_len = 0;
    uint32_t n = __atomic_add_fetch(&at->partial_drop_count, 1, __ATOMIC_SEQ_CST);
    if (n == 1 || n % 100 == 0) {
        MODEM_LOG_LINE(at->port->slot, "事务开始前丢弃未收完的 URC 半行（第 %u 次）", (unsigned)n);
    }
}

/** 读取一整行（去掉 \r\n）。返回值：1=拿到一行，0=超时/无数据。
 *  注意 timeout_ms 传 0 等于"只查 deadline 不读串口"（循环恒不成立），
 *  需要真正读串口的空闲路径必须传非零值。 */
static int read_line(at_client_t *at, char *out, size_t cap, uint32_t timeout_ms)
{
    int64_t deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        int64_t remain = deadline - now_ms();
        if (remain <= 0) {
            break;
        }
        uint8_t c = 0;
        int n = uart_read_bytes(at->port->uart, &c, 1,
                                pdMS_TO_TICKS(remain > 20 ? 20 : remain));
        if (n != 1) {
            continue;
        }
        if (c == '\n') {
            if (at->line_len > 0 && at->line[at->line_len - 1] == '\r') {
                at->line_len--;
            }
            at->line[at->line_len] = '\0';
            snprintf(out, cap, "%s", at->line);
            at->line_len = 0;
            return 1;
        }
        if (c == '\r' || c == 0) {
            continue;
        }
        if (at->line_len < sizeof(at->line) - 1) {
            at->line[at->line_len++] = (char)c;
        } else {
            /* 超长行保护：丢弃并重新对齐 */
            at->line_len = 0;
        }
    }
    return 0;
}

static void pump_available(at_client_t *at)
{
    char line[AT_LINE_MAX];
    /* 20ms：空闲期真正读串口；无数据时最多阻塞 20ms，事务开销可忽略 */
    while (read_line(at, line, sizeof(line), 20)) {
        urc_defer(at, line);
    }
}

/**
 * 补发 +CMT 的 AT+CNMA=0 确认。
 *
 * 只在 at_reader 排空 URC 队列、且不在任何 AT 事务期间调用，所以不会和
 * 正在等待应答的命令抢串口。确认失败只记日志——短信已经投递出去了。
 */
static void cnma_flush(at_client_t *at)
{
    int pending = __atomic_load_n(&at->cnma_pending, __ATOMIC_SEQ_CST);
    if (pending <= 0) {
        return;
    }
    if (!at->cnma_enabled) {
        /* CSMS 不支持/已被关掉：清掉计数，不再发 */
        __atomic_store_n(&at->cnma_pending, 0, __ATOMIC_SEQ_CST);
        return;
    }
    /* 一条 +CMT 对应一次确认；失败只记日志，短信已经投递出去了 */
    while (pending-- > 0) {
        __atomic_fetch_sub(&at->cnma_pending, 1, __ATOMIC_SEQ_CST);
        if (!at_command_ok(at, "AT+CNMA=0", 3000)) {
            MODEM_LOG_LINE(at->port->slot, "[ML307] AT+CNMA=0 确认失败（短信已投递，不影响转发）");
        }
    }
}

static void at_reader_task(void *arg)
{
    at_client_t *at = arg;
    char line[AT_LINE_MAX];
    at_urc_item_t item;
    while (1) {
        if (xSemaphoreTakeRecursive(at->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
            /* 20ms：空闲期真正读串口，+CMT 才能及时从 UART 缓冲进入 URC 队列 */
            while (read_line(at, line, sizeof(line), 20)) {
                urc_defer(at, line);
            }
            xSemaphoreGiveRecursive(at->lock);
        }
        /* 统一的 URC 消费点（含事务期间积压的行） */
        while (xQueueReceive(at->urc_queue, &item, 0) == pdTRUE) {
            urc_dispatch(at, item.line);
        }
        /* 来电振铃安全超时：NO CARRIER 丢失时 90 秒后自动解除去重状态 */
        call_check_timeout(at);
        /* 队列已排空且不持有 AT 锁：补发 +CMT 确认（及注册的空闲回调） */
        cnma_flush(at);
        if (at->idle_cb) {
            at->idle_cb(at->idle_user);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

esp_err_t at_client_init(at_client_t *at, const modem_port_t *port)
{
    if (!at || !port) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(at, 0, sizeof(*at));
    at->port = port;
    at->ok_drain_ms = AT_DEFAULT_OK_DRAIN_MS;

    at->lock = xSemaphoreCreateRecursiveMutex();
    at->urc_lock = xSemaphoreCreateMutex();
    at->urc_queue = xQueueCreate(AT_URC_QUEUE_DEPTH, sizeof(at_urc_item_t));
    if (!at->lock || !at->urc_lock || !at->urc_queue) {
        return ESP_ERR_NO_MEM;
    }

    const uart_config_t cfg = {
        .baud_rate = (int)port->baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_RETURN_ON_ERROR(uart_driver_install(port->uart, AT_UART_RX_BUF, AT_UART_TX_BUF, 0, NULL, 0),
                        "at", "uart_driver_install");
    ESP_RETURN_ON_ERROR(uart_param_config(port->uart, &cfg), "at", "uart_param_config");
    ESP_RETURN_ON_ERROR(uart_set_pin(port->uart, port->tx_gpio, port->rx_gpio,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        "at", "uart_set_pin");

    /* 任务名限 16 字符；按 slot 命名，双卡时日志/任务列表能区分 */
    char name[16];
    snprintf(name, sizeof(name), "at_rd%u", (unsigned)port->slot);
    BaseType_t ok = xTaskCreate(at_reader_task, name, 6144, at, 5, &at->reader);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    MODEM_LOG_LINE(port->slot, "AT 串口就绪（UART%d TX=%d RX=%d）", (int)port->uart,
                   port->tx_gpio, port->rx_gpio);
    return ESP_OK;
}

void at_set_urc_handler(at_client_t *at, at_urc_cb_t cb, void *user)
{
    if (!at) {
        return;
    }
    at->urc_cb = cb;
    at->urc_user = user;
}

void at_set_call_handler(at_client_t *at, at_call_cb_t cb, void *user)
{
    if (!at) {
        return;
    }
    at->call_cb = cb;
    at->call_user = user;
}

void at_call_state_reset(at_client_t *at)
{
    if (!at) {
        return;
    }
    if (!at->urc_lock) {
        call_state_clear(at);
        return;
    }
    if (xSemaphoreTake(at->urc_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    if (at->call_ringing) {
        MODEM_LOG_LINE(at->port->slot, "模组重新初始化，清除未结束的来电状态");
    }
    call_state_clear(at);
    xSemaphoreGive(at->urc_lock);
}

void at_set_idle_handler(at_client_t *at, at_idle_cb_t cb, void *user)
{
    if (!at) {
        return;
    }
    at->idle_cb = cb;
    at->idle_user = user;
}

void at_set_ok_drain_ms(at_client_t *at, uint32_t ms)
{
    if (at) {
        at->ok_drain_ms = ms;
    }
}

void at_cnma_set_enabled(at_client_t *at, bool enabled)
{
    if (at) {
        at->cnma_enabled = enabled;
    }
}

void at_cnma_ack(at_client_t *at)
{
    if (at && at->cnma_enabled) {
        __atomic_add_fetch(&at->cnma_pending, 1, __ATOMIC_SEQ_CST);
    }
}

void at_lock(at_client_t *at)
{
    xSemaphoreTakeRecursive(at->lock, portMAX_DELAY);
}

void at_unlock(at_client_t *at)
{
    xSemaphoreGiveRecursive(at->lock);
}

static void append_resp(char *resp, size_t cap, const char *line)
{
    if (!resp || cap == 0) {
        return;
    }
    size_t used = strlen(resp);
    if (used + strlen(line) + 2 >= cap) {
        return;
    }
    strcat(resp, line);
    strcat(resp, "\n");
}

/**
 * 把一次 AT 交互压成一行日志：AT> 命令 → 应答摘要。
 * 环形缓冲只有 120 行，逐应答行记录会把关键事件冲掉；这里每条命令固定一行，
 * 既保留完整交互又不会刷屏。URC（+CMT/+CEREG 等）单独由 at_reader 记录。
 */
static void at_log_xfer(at_client_t *at, const char *cmd, const char *resp,
                        at_result_t result)
{
    const char *tail = "超时";
    if (result == AT_RESULT_OK) tail = "OK";
    else if (result == AT_RESULT_ERROR) tail = "ERROR";

    /* 应答去掉换行，压平到一行；过长截断，保留开头关键信息 */
    char flat[160] = {0};
    if (resp && resp[0]) {
        snprintf(flat, sizeof(flat), "%s", resp);
        for (char *p = flat; *p; p++) {
            if (*p == '\r' || *p == '\n') *p = ' ';
        }
        while (strlen(flat) > 2 && flat[strlen(flat) - 1] == ' ') {
            flat[strlen(flat) - 1] = '\0';
        }
        /* 去掉末尾与 tail 重复的 OK/ERROR，避免 "OK → OK" */
        size_t n = strlen(flat);
        size_t tl = strlen(tail);
        if (n >= tl && strcmp(flat + n - tl, tail) == 0 &&
            (n == tl || flat[n - tl - 1] == ' ')) {
            flat[n - tl] = '\0';
            while (n > 1 && flat[n - 2] == ' ') flat[--n - 1] = '\0';
        }
    }
    if (flat[0]) {
        MODEM_LOG_LINE(at->port->slot, "AT> %s → %s [%s]", cmd, flat, tail);
    } else {
        MODEM_LOG_LINE(at->port->slot, "AT> %s → [%s]", cmd, tail);
    }
}

static at_result_t at_command_internal(at_client_t *at, const char *cmd, const char *log_cmd,
                                       bool drop_echo, char *resp, size_t resp_cap,
                                       uint32_t timeout_ms)
{
    if (!at || !at->lock) {
        return AT_RESULT_ERROR;
    }
    if (resp && resp_cap) {
        resp[0] = '\0';
    }
    at_lock(at);

    pump_available(at);
    /* 事务边界上放弃遗留半行：继续保留会让本次应答拼到半行上（F27）。 */
    drop_partial_line(at);

    char tx[AT_LINE_MAX];
    int n = snprintf(tx, sizeof(tx), "%s\r", cmd);
    uart_write_bytes(at->port->uart, tx, n);

    int64_t deadline = now_ms() + timeout_ms;
    at_result_t result = AT_RESULT_TIMEOUT;
    char line[AT_LINE_MAX];

    /* ML307A 等模组先回 OK、再隔几百毫秒才吐数据行：OK 后继续收尾随行，
     * 否则数据行会滑进下一条命令的应答里造成错位。
     * 只对「会返回数据行」的命令这么做——调用方要应答（resp 非空）或查询类（含 '?'）。
     * 没有尾随行时这段会一直等到窗口结束，设置类命令（at_command_ok，占绝大多数）
     * 全量多等 ok_drain_ms 会让初始化序列和每轮守护查询都白白变慢。 */
    const bool want_payload = (resp && resp_cap) || strchr(cmd, '?') != NULL;

    while (now_ms() < deadline) {
        int64_t remain = deadline - now_ms();
        if (!read_line(at, line, sizeof(line), (uint32_t)remain)) {
            break;
        }
        /* 敏感指令：模组若开了回显，整行 cmd 会含 PIN——直接丢弃，不记录也不进应答 */
        if (drop_echo && strcmp(line, cmd) == 0) {
            continue;
        }
        append_resp(resp, resp_cap, line);

        if (strcmp(line, "OK") == 0) {
            result = AT_RESULT_OK;
            if (!want_payload) {
                break;
            }
            /* 不越过调用方的 deadline；窗口内没等到新行就结束，不再续期 */
            int64_t drain_until = now_ms() + at->ok_drain_ms;
            if (drain_until > deadline) {
                drain_until = deadline;
            }
            while (1) {
                int64_t left = drain_until - now_ms();
                if (!read_line(at, line, sizeof(line), left > 0 ? (uint32_t)left : 1)) {
                    break;
                }
                append_resp(resp, resp_cap, line);
                /* OK 已到手，尾随行里的 ERROR 只记日志，不覆盖成功结果
                 *（迟到的 +CME ERROR 或 URC 文本可能碰巧含这个词） */
                if (strcmp(line, "OK") != 0) {
                    /* OK 后尾随的主动上报照常交给 at_reader，不丢短信 */
                    urc_defer(at, line);
                }
            }
            break;
        }
        if (strstr(line, "ERROR")) {
            result = AT_RESULT_ERROR;
            break;
        }
        /* 非应答行 = 主动上报（+CMT:、+CEREG: ...），排队交给 at_reader */
        urc_defer(at, line);
    }

    at_log_xfer(at, log_cmd ? log_cmd : "(敏感指令)", resp ? resp : "", result);
    at_unlock(at);
    return result;
}

at_result_t at_command(at_client_t *at, const char *cmd, char *resp, size_t resp_cap,
                       uint32_t timeout_ms)
{
    return at_command_internal(at, cmd, cmd, false, resp, resp_cap, timeout_ms);
}

at_result_t at_command_masked(at_client_t *at, const char *cmd, const char *log_cmd,
                              char *resp, size_t resp_cap, uint32_t timeout_ms)
{
    return at_command_internal(at, cmd, log_cmd, true, resp, resp_cap, timeout_ms);
}

bool at_command_ok(at_client_t *at, const char *cmd, uint32_t timeout_ms)
{
    return at_command(at, cmd, NULL, 0, timeout_ms) == AT_RESULT_OK;
}

bool at_command_wait_for(at_client_t *at, const char *cmd, const char *keyword,
                         char *line_out, size_t cap, uint32_t timeout_ms)
{
    if (!at || !at->lock) {
        return false;
    }
    if (line_out && cap) {
        line_out[0] = '\0';
    }
    at_lock(at);
    pump_available(at);
    drop_partial_line(at);

    char tx[AT_LINE_MAX];
    int n = snprintf(tx, sizeof(tx), "%s\r", cmd);
    uart_write_bytes(at->port->uart, tx, n);

    bool found = false;
    int64_t deadline = now_ms() + timeout_ms;
    char line[AT_LINE_MAX];
    char collected[160] = {0};
    while (now_ms() < deadline) {
        int64_t remain = deadline - now_ms();
        if (!read_line(at, line, sizeof(line), (uint32_t)remain)) {
            break;
        }
        if (collected[0] == '\0') {
            snprintf(collected, sizeof(collected), "%s", line);
        }
        if (strstr(line, keyword)) {
            if (line_out && cap) {
                snprintf(line_out, cap, "%s", line);
            }
            found = true;
            break;
        }
        if (strstr(line, "ERROR")) {
            if (line_out && cap) {
                snprintf(line_out, cap, "%s", line);
            }
            break;
        }
        urc_defer(at, line);
    }
    for (char *p = collected; *p; p++) {
        if (*p == '\r' || *p == '\n') *p = ' ';
    }
    MODEM_LOG_LINE(at->port->slot, "AT> %s → %s [%s]", cmd, collected[0] ? collected : "(无应答)",
             found ? "匹配" : "未匹配");
    at_unlock(at);
    return found;
}

/** 整个字符串都是数字（允许前后空白） */
static bool line_is_number(const char *s)
{
    while (*s == ' ') s++;
    if (!*s) return false;
    while (*s) {
        if (*s < '0' || *s > '9') return false;
        s++;
    }
    return true;
}

at_result_t at_command_capture_ex(at_client_t *at, const char *cmd, const char *prefix,
                                  bool numeric_line, char *out, size_t cap,
                                  uint32_t timeout_ms)
{
    if (!at || !at->lock || !out || cap < 2) {
        return AT_RESULT_ERROR;
    }
    out[0] = '\0';

    at_lock(at);
    pump_available(at);
    drop_partial_line(at);

    const size_t cmd_len = strlen(cmd);
    if (cmd_len <= 72) {
        MODEM_LOG_LINE(at->port->slot, "AT> %s", cmd);
    } else {
        MODEM_LOG_LINE(at->port->slot, "AT> %.60s…（%u 字符）", cmd, (unsigned)cmd_len);
    }
    uart_write_bytes(at->port->uart, cmd, cmd_len);
    uart_write_bytes(at->port->uart, "\r", 1);

    size_t len = 0;
    bool overflow = false;
    bool captured = false;
    bool saw_ok = false;
    const bool expect_payload = (prefix && prefix[0]) || numeric_line;
    at_result_t result = AT_RESULT_TIMEOUT;
    int64_t deadline = now_ms() + timeout_ms;

    while (now_ms() < deadline) {
        int64_t remain = deadline - now_ms();
        uint8_t c = 0;
        int n = uart_read_bytes(at->port->uart, &c, 1,
                                pdMS_TO_TICKS(remain > 20 ? 20 : (remain > 0 ? remain : 1)));
        if (n != 1) {
            continue;
        }
        if (c == '\r' || c == 0) {
            continue;
        }
        if (c == '\n') {
            out[len < cap ? len : cap - 1] = '\0';
            if (!overflow && prefix && prefix[0] && strstr(out, prefix)) {
                captured = true;
                result = AT_RESULT_OK;
                break;
            }
            if (!overflow && numeric_line && line_is_number(out)) {
                captured = true;
                result = AT_RESULT_OK;
                break;
            }
            if (!overflow && strcmp(out, "OK") == 0) {
                if (!expect_payload) {
                    result = AT_RESULT_OK;
                    break;
                }
                /* 要等数据行：ML307Y 偶尔先回 OK，随后才吐 +CGLA/+CCHO */
                if (!saw_ok) {
                    saw_ok = true;
                    int64_t grace = now_ms() + AT_PAYLOAD_GRACE_MS;
                    if (grace < deadline) {
                        deadline = grace;
                    }
                    MODEM_LOG_LINE(at->port->slot, "AT 先返回 OK，继续等待数据行（最多 %d ms）", AT_PAYLOAD_GRACE_MS);
                }
                len = 0;
                overflow = false;
                out[0] = '\0';
                continue;
            }
            if (!overflow && strstr(out, "ERROR")) {
                /* 保留这一行，调用方要拿它当失败原因 */
                result = AT_RESULT_ERROR;
                break;
            }
            if (overflow) {
                MODEM_LOG_LINE(at->port->slot, "AT 应答行过长（超过 %u 字节），已截断", (unsigned)cap);
            } else if (out[0]) {
                /* 事务期间的非应答行（+CMT 等）照常交给 URC 处理，不能丢短信 */
                urc_defer(at, out);
            }
            len = 0;
            overflow = false;
            out[0] = '\0';
            continue;
        }
        if (len + 1 < cap) {
            out[len++] = (char)c;
        } else {
            overflow = true;
        }
    }

    if (!captured) {
        if (saw_ok) {
            result = AT_RESULT_OK;
        }
        out[0] = '\0'; /* 只有最终 OK，没有匹配行 */
    }
    MODEM_LOG_LINE(at->port->slot, "AT> %s → %s", cmd_len <= 20 ? cmd : "(长指令)",
             captured ? "已捕获应答" : (result == AT_RESULT_OK ? "无目标行" : "失败"));
    at_unlock(at);
    return result;
}

at_result_t at_command_capture(at_client_t *at, const char *cmd, const char *prefix,
                               char *out, size_t cap, uint32_t timeout_ms)
{
    return at_command_capture_ex(at, cmd, prefix, false, out, cap, timeout_ms);
}

bool at_send_pdu(at_client_t *at, const char *pdu_hex, int tpdu_len, uint32_t timeout_ms)
{
    if (!at || !at->lock) {
        return false;
    }
    at_lock(at);
    pump_available(at);
    drop_partial_line(at);

    char tx[64];
    int n = snprintf(tx, sizeof(tx), "AT+CMGS=%d\r", tpdu_len);
    MODEM_LOG_LINE(at->port->slot, "AT> AT+CMGS=%d (PDU %d 字节)...", tpdu_len, tpdu_len);
    uart_write_bytes(at->port->uart, tx, n);

    /* 等待 '>' 提示符（不以换行结尾，必须按字节读取）。
     * 这期间模组可能插入 +CMT/+PDU 等 URC：按行收集并 urc_defer 上交，
     * 绝不能像旧实现那样把非 '>' 字节直接丢掉（F3）。
     * '>' 只在本行缓冲为空时才算提示符。 */
    bool got_prompt = false;
    int64_t deadline = now_ms() + 5000;
    while (now_ms() < deadline) {
        uint8_t c = 0;
        if (uart_read_bytes(at->port->uart, &c, 1, pdMS_TO_TICKS(20)) != 1) {
            continue;
        }
        if (c == '>' && at->line_len == 0) {
            got_prompt = true;
            break;
        }
        if (c == '\n') {
            if (at->line_len > 0) {
                if (at->line[at->line_len - 1] == '\r') {
                    at->line_len--;
                }
                at->line[at->line_len] = '\0';
                urc_defer(at, at->line);
            }
            at->line_len = 0;
            continue;
        }
        if (c == '\r' || c == 0) {
            continue;
        }
        if (at->line_len < sizeof(at->line) - 1) {
            at->line[at->line_len++] = (char)c;
        } else {
            at->line_len = 0; /* 超长行保护 */
        }
    }
    if (!got_prompt) {
        MODEM_LOG_LINE(at->port->slot, "未收到 > 提示符，短信发送失败");
        at_unlock(at);
        return false;
    }

    uart_write_bytes(at->port->uart, pdu_hex, strlen(pdu_hex));
    const uint8_t ctrl_z = 0x1A;
    uart_write_bytes(at->port->uart, (const char *)&ctrl_z, 1);

    bool success = false;
    deadline = now_ms() + (int64_t)timeout_ms;
    char line[AT_LINE_MAX];
    while (now_ms() < deadline) {
        int64_t remain = deadline - now_ms();
        if (!read_line(at, line, sizeof(line), (uint32_t)remain)) {
            break;
        }
        if (strcmp(line, "OK") == 0) {
            success = true;
            break;
        }
        if (strstr(line, "ERROR")) {
            success = false;
            break;
        }
        /* 非应答行（+CMT 等）排队交给 at_reader，避免等待窗口内吞掉新短信 */
        urc_defer(at, line);
    }

    at_unlock(at);
    return success;
}
