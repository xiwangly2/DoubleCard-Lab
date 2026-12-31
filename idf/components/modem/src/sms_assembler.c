#include "modem/sms_assembler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* 单个分段解码后的 UTF-8 文本上限。一条 UCS2 分段最多 70 字符≈210 字节；
 * 一条 GSM7 分段最多 160 字符，若整段都是占 2 字节 UTF-8 的字符≈320 字节；
 * 再留点余量取 384。 */
#define PART_TEXT_MAX 384

typedef struct {
    bool used;
    uint8_t slot;       /* 来源卡（P1b 起分组键的一部分） */
    int ref;
    int base; /* 当前窗口之前的网络分段数 */
    int total;          /* 实际参与拼接的段数（已按缓冲上限裁剪） */
    int total_reported; /* 网络上报的原始段数，作为分组合并的判据 */
    int received;
    char sender[PDU_SENDER_MAX];
    char timestamp[PDU_TIME_MAX];
    int64_t last_ms;    /* 最近一次收到分段的时刻，用于超时续期 */
    bool valid[SMS_CONCAT_MAX_PARTS];
    char parts[SMS_CONCAT_MAX_PARTS][PART_TEXT_MAX];
} concat_group_t;

static concat_group_t s_groups[SMS_CONCAT_MAX_GROUPS];
static sms_complete_cb_t s_cb;
static SemaphoreHandle_t s_mutex;
static esp_timer_handle_t s_timer;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void group_clear(concat_group_t *g)
{
    g->used = false;
    g->slot = 0;
    g->ref = 0;
    g->base = 0;
    g->total = 0;
    g->total_reported = 0;
    g->received = 0;
    g->last_ms = 0;
    g->sender[0] = '\0';
    g->timestamp[0] = '\0';
    for (int i = 0; i < SMS_CONCAT_MAX_PARTS; i++) {
        g->valid[i] = false;
        g->parts[i][0] = '\0';
    }
}

/**
 * 把组内分段拼成一条文本（含缺失段占位）。失败返回 NULL 并记日志。
 * 调用方必须持有 s_mutex；结果在堆上（最大约 6KB，esp_timer 任务栈放不下）。
 */
static char *group_merge(concat_group_t *g)
{
    char *merged = calloc(1, SMS_CONCAT_MAX_PARTS * PART_TEXT_MAX);
    if (!merged) {
        log_line("内存不足，无法合并长短信");
        return NULL;
    }
    size_t merged_cap = SMS_CONCAT_MAX_PARTS * PART_TEXT_MAX;
    size_t used = 0;
    for (int i = 0; i < g->total; i++) {
        if (g->valid[i]) {
            size_t n = strlen(g->parts[i]);
            if (used + n + 1 < merged_cap) {
                memcpy(merged + used, g->parts[i], n);
                used += n;
                merged[used] = '\0';
            }
        } else {
            char miss[32];
            int n = snprintf(miss, sizeof(miss), "[缺失分段%d]", g->base + i + 1);
            if (used + (size_t)n + 1 < merged_cap) {
                memcpy(merged + used, miss, (size_t)n);
                used += (size_t)n;
                merged[used] = '\0';
            }
        }
    }
    return merged;
}

/** 回调必须在锁外执行（F5）：forwarder 队列满时 xQueueSend 可能阻塞 1 s。 */
/* 只切 UTF-8 码点边界，不为每块复制一份合并缓冲。保留片头空间。 */
static size_t chunk_bytes(const char *text, size_t len)
{
    size_t n = SMS_RECORD_CAP - 64;
    if (len <= n) return len;
    while (n && ((uint8_t)text[n] & 0xc0) == 0x80) --n;
    return n;
}

static void group_emit(uint8_t slot, const char *sender, const char *text,
                       const char *timestamp, int ref, int base, int total)
{
    if (!s_cb) return;
    size_t len = strlen(text);
    if (len < SMS_RECORD_CAP && total <= SMS_CONCAT_MAX_PARTS) {
        s_cb(slot, sender, text, len, timestamp, "");
        return;
    }
    unsigned chunks = 0;
    for (size_t off = 0; off < len; ++chunks) {
        size_t n = chunk_bytes(text + off, len - off);
        if (!n) { log_line("短信编码异常，无法按字符分片"); return; }
        off += n;
    }
    size_t off = 0;
    for (unsigned i = 1; i <= chunks; ++i) {
        size_t n = chunk_bytes(text + off, len - off);
        char prefix[64];
        if (total > SMS_CONCAT_MAX_PARTS) {
            int end = base + SMS_CONCAT_MAX_PARTS;
            snprintf(prefix, sizeof(prefix), "[长短信#%d 段%d-%d/%d %u/%u] ",
                     ref, base + 1, end < total ? end : total, total, i, chunks);
        } else {
            snprintf(prefix, sizeof(prefix), "[长短信#%d %u/%u] ", ref, i, chunks);
        }
        s_cb(slot, sender, text + off, n, timestamp, prefix);
        off += n;
    }
}

static void assembler_tick(void *arg)
{
    (void)arg;
    /* 逐个处理超时组：锁内只做“摘除 + 拼接”，释放锁后再回调（F5）。
     * 这样另一张卡的 reader 不会被本卡慢回调堵在 s_mutex 上。 */
    while (s_mutex) {
        if (xSemaphoreTake(s_mutex, 0) != pdTRUE) {
            return;
        }
        int64_t now = now_ms();
        concat_group_t *g = NULL;
        for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
            if (s_groups[i].used && now - s_groups[i].last_ms >= SMS_CONCAT_TIMEOUT_MS) {
                g = &s_groups[i];
                break;
            }
        }
        if (!g) {
            xSemaphoreGive(s_mutex);
            return;
        }
        if (g->received == 0) {
            /* 一段都没收进槽位：多半是分段号全部越界，或与别的消息撞了参考号。
             * 这种空组别再吐一条「[缺失分段1][缺失分段2]…」，纯噪音。 */
            log_line("长短信组为空（ref=%d，应为 %d 段），丢弃不转发", g->ref,
                     g->total_reported);
            group_clear(g);
            xSemaphoreGive(s_mutex);
            continue;
        }
        log_line("长短信超时，强制转发不完整消息（ref=%d %d/%d）", g->ref,
                 g->received, g->total);
        uint8_t slot = g->slot;
        char sender[PDU_SENDER_MAX];
        char timestamp[PDU_TIME_MAX];
        snprintf(sender, sizeof(sender), "%s", g->sender);
        snprintf(timestamp, sizeof(timestamp), "%s", g->timestamp);
        int ref = g->ref, base = g->base, reported = g->total_reported;
        char *merged = group_merge(g);
        group_clear(g);
        xSemaphoreGive(s_mutex);
        if (merged) {
            group_emit(slot, sender, merged, timestamp, ref, base, reported);
            free(merged);
        }
    }
}

void sms_assembler_init(sms_complete_cb_t cb)
{
    s_cb = cb;
    memset(s_groups, 0, sizeof(s_groups));
    s_mutex = xSemaphoreCreateMutex();
    const esp_timer_create_args_t args = {
        .callback = assembler_tick,
        .name = "sms_concat",
    };
    esp_timer_create(&args, &s_timer);
    esp_timer_start_periodic(s_timer, 1000 * 1000);
}

void sms_assembler_reset(int slot)
{
    if (slot < 0) {
        log_line("长短信 reset 的 slot 非法（%d），忽略", slot);
        return;
    }
    /* 双卡 profile 下两个 modem worker 可能同时重新初始化，必须和 timer/feed
     * 一样走互斥；init 之前（s_mutex 还没创建）只有主任务在跑，直接清即可。 */
    if (s_mutex) {
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
            return;
        }
    }
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        if (s_groups[i].used && s_groups[i].slot == (uint8_t)slot) {
            group_clear(&s_groups[i]);
        }
    }
    if (s_mutex) {
        xSemaphoreGive(s_mutex);
    }
}

static concat_group_t *group_for(uint8_t slot, int ref, const char *sender, int total_reported, int base)
{
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        concat_group_t *g = &s_groups[i];
        /* 按 (slot, 参考号, 发送者) 归组。slot 是 P1b 的双卡隔离维度；
         * 上报段数仍不进 key——个别网关同一条消息跨段 total 不一致时
         * 会把一段拆到另一个组，反而丢字。 */
        if (g->used && g->slot == slot && g->ref == ref && g->base == base && strcmp(g->sender, sender) == 0) {
            return g;
        }
    }
    concat_group_t *chosen = NULL;
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        if (!s_groups[i].used) {
            chosen = &s_groups[i];
            break;
        }
    }
    if (!chosen) {
        /* F5：优先淘汰本卡最老组；本卡没有可淘汰组时才动另一张卡的最老组并记日志，
         * 避免一卡的长短信把另一卡正在拼的组挤掉。 */
        concat_group_t *same_slot = NULL;
        concat_group_t *any_slot = NULL;
        for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
            concat_group_t *g = &s_groups[i];
            if (!g->used) {
                continue;
            }
            if (g->slot == slot && (!same_slot || g->last_ms < same_slot->last_ms)) {
                same_slot = g;
            }
            if (!any_slot || g->last_ms < any_slot->last_ms) {
                any_slot = g;
            }
        }
        chosen = same_slot ? same_slot : any_slot;
        if (chosen->slot != slot) {
            log_line("长短信缓存已满且本卡无可淘汰组，覆盖其它卡最老槽位（slot=%u，丢掉 ref=%d，已收 %d/%d）",
                     chosen->slot, chosen->ref, chosen->received, chosen->total_reported);
        } else {
            log_line("长短信缓存已满，覆盖最老槽位（丢掉 ref=%d，已收 %d/%d）", chosen->ref,
                     chosen->received, chosen->total_reported);
        }
    }
    group_clear(chosen);
    chosen->used = true;
    chosen->slot = slot;
    chosen->ref = ref;
    snprintf(chosen->sender, sizeof(chosen->sender), "%s", sender);
    chosen->base = base;
    chosen->total_reported = total_reported;
    chosen->total = total_reported - base;
    if (chosen->total > SMS_CONCAT_MAX_PARTS) chosen->total = SMS_CONCAT_MAX_PARTS;
    chosen->last_ms = now_ms();
    return chosen;
}

void sms_assembler_feed(int slot, const sms_deliver_t *msg)
{
    if (!msg || slot < 0) {
        log_line("长短信组包参数非法（slot=%d），丢弃", slot);
        return;
    }
    const uint8_t src = (uint8_t)slot;
    if (!msg->concat_total || msg->concat_total <= 1 || msg->concat_part <= 0) {
        if (msg->concat_total > 1 && msg->concat_part <= 0) {
            log_line("分段号非标准（part=%d，total=%d，ref=%d，发送方 %s）：疑似按 0 起编号，"
                     "无法与 1 起编号的段合并，按单条处理", msg->concat_part,
                     msg->concat_total, msg->concat_ref, msg->sender);
        }
        if (s_cb) {
            s_cb(src, msg->sender, msg->text, strlen(msg->text), msg->timestamp, "");
        }
        return;
    }

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }

    int base = ((msg->concat_part - 1) / SMS_CONCAT_MAX_PARTS) * SMS_CONCAT_MAX_PARTS;
    int reported = msg->concat_total > msg->concat_part ? msg->concat_total : msg->concat_part;
    concat_group_t *g = group_for(src, msg->concat_ref, msg->sender, reported, base);
    if (reported > g->total_reported) g->total_reported = reported;
    if (!g->timestamp[0]) {
        snprintf(g->timestamp, sizeof(g->timestamp), "%s", msg->timestamp);
    }

    int part = msg->concat_part - base;
    /* 网关把 total 少报时，以实际见到的最大段号为准；后续分段上报了更大的总段数也要跟上，
     * 否则先按小的 total 判「收齐」把组清掉，后面的段只能各自超时、吐一堆缺失占位。
     * 两者都按缓冲上限裁剪。 */
    int total_now =
        reported - base > SMS_CONCAT_MAX_PARTS ? SMS_CONCAT_MAX_PARTS : reported - base;
    int total_new = g->total;
    if (total_now > total_new) {
        total_new = total_now;
    }
    if (part > total_new && part <= SMS_CONCAT_MAX_PARTS) {
        total_new = part;
    }
    int idx = part - 1;
    if (idx < 0 || idx >= SMS_CONCAT_MAX_PARTS) {
        log_line("分段 %d/%d（ref=%d）超出缓冲上限 %d，未能缓存", part, msg->concat_total,
                 msg->concat_ref, SMS_CONCAT_MAX_PARTS);
    } else {
        /* 任何一段（含重复段/冲突段）上报了更大的总段数都要跟上：网关有时会先按短 total
         * 发一段、下一条才改成真实总段数，漏掉这个修正就会按旧 total 提前拼完、清组。 */
        if (total_new != g->total) {
            log_line("长短信总段数更新 %d -> %d（ref=%d）", g->total, total_new, g->ref);
            g->total = total_new;
        }
        if (!g->valid[idx]) {
            g->valid[idx] = true;
            snprintf(g->parts[idx], PART_TEXT_MAX, "%s", msg->text);
            g->received++;
            /* 只有真正缓存了新分段才续期：只要相邻两段间隔不到 30 秒，慢速到达也不会被
             * 中途超时切断；重复、冲突、越界的段不能把超时一直往后推。 */
            g->last_ms = now_ms();
            log_line("收到长短信分段 %d/%d（ref=%d，已收 %d）", msg->concat_part, msg->concat_total,
                     msg->concat_ref, g->received);
        } else if (strcmp(g->parts[idx], msg->text) == 0) {
            log_line("分段 %d 重复，忽略", part);
        } else {
            log_line("分段 %d 冲突（同序号不同内容，ref=%d），保留先到的", part, msg->concat_ref);
        }
    }

    if (g->received >= g->total) {
        log_line("长短信已收齐，开始合并转发");
        /* F5：锁内只摘除组，释放锁后再回调；回调里的 xQueueSend 不得持 s_mutex。 */
        uint8_t gslot = g->slot;
        char sender[PDU_SENDER_MAX];
        char timestamp[PDU_TIME_MAX];
        snprintf(sender, sizeof(sender), "%s", g->sender);
        snprintf(timestamp, sizeof(timestamp), "%s", g->timestamp);
        int ref = g->ref;
        reported = g->total_reported;
        char *merged = group_merge(g);
        group_clear(g);
        xSemaphoreGive(s_mutex);
        if (merged) {
            group_emit(gslot, sender, merged, timestamp, ref, base, reported);
            free(merged);
        }
        return;
    }

    xSemaphoreGive(s_mutex);
}
