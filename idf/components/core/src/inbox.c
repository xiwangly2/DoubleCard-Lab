#include "core/inbox.h"
#include "core/log.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifndef BOX_HOST_TEST
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

/* 每条独占半扇区，先写载荷，最后写提交标记。记录确认只清位，不擦除。
 * 仅在整个扇区没有待发记录时回收。通知任务不持锁访问网络。 */
#define MAGIC 0x31424344u
#define STRIDE 2048u
#define SECTOR (STRIDE * 2)
_Static_assert(sizeof(box_record_t) <= STRIDE, "inbox record too large");
_Static_assert(BOX_DESTS < 64, "destination bitmap too small");

typedef struct {
    uint64_t pending, failed, retry, delayed;
    uint32_t id, due;
    uint8_t backoff, cursor, slot;
    bool used, visible, active;
} entry_t;

static const esp_partition_t *part;
static SemaphoreHandle_t guard;
static entry_t index_cache[BOX_COUNT];
static unsigned hand, next_delivery;
static uint32_t serial, lost, damaged;
static uint8_t rules[BOX_DESTS];
static bool rules_ready;

static uint32_t sum(uint32_t prev, const void *p, size_t n)
{
    return esp_rom_crc32_le(prev, p, n);
}

static uint32_t field(uint32_t prev, const char *s)
{
    return sum(prev, s, strlen(s) + 1);
}

/* 路由发生变更时不能把待发的旧短信发给新接收方。此标记只用于检测
 * 配置变化，不保存完整 URL、密码或模板，也不代替管理认证。 */
static uint32_t fingerprint(const app_config_t *c, unsigned d)
{
    if (d == BOX_EMAIL) {
        uint32_t v = sum(0, &c->smtp_port, sizeof(c->smtp_port));
        return field(field(field(v, c->smtp_server), c->smtp_user), c->smtp_to);
    }
    const push_channel_t *ch = &c->channels[d];
    uint32_t v = sum(0, &ch->type, sizeof(ch->type));
    return field(field(field(field(v, ch->url), ch->key1), ch->key2), ch->custom_body);
}

static bool selected(const box_payload_t *m, const app_config_t *c, unsigned d)
{
    if (d >= BOX_DESTS || !rules_ready ||
        !(rules[d] & (1u << (m->slot + 2 * m->call)))) return false;
    if (m->call && !c->modems[m->slot].call_notify) return false;
    return d == BOX_EMAIL ? config_mail_active(c) :
           (d < c->channel_count && config_push_channel_valid(&c->channels[d]));
}

bool box_allowed(const box_payload_t *m, const app_config_t *c, unsigned d)
{
    return selected(m, c, d) && (m->plan & BOX_BIT(d)) && m->target[d] == fingerprint(c, d);
}

uint8_t box_rule(unsigned d)
{
    return d < BOX_DESTS && rules_ready ? rules[d] : 0;
}

bool box_set_rule(unsigned d, uint8_t mask)
{
    if (d >= BOX_DESTS || mask > 15 || !rules_ready) return false;
    config_lock();
    nvs_handle_t h;
    bool ok = nvs_open("dc_rules", NVS_READWRITE, &h) == ESP_OK;
    if (ok) {
        uint8_t saved = rules[d];
        rules[d] = mask;
        ok = nvs_set_blob(h, "masks", rules, sizeof(rules)) == ESP_OK && nvs_commit(h) == ESP_OK;
        if (!ok) rules[d] = saved;
        nvs_close(h);
    }
    config_unlock();
    return ok;
}

static void load_rules(void)
{
    nvs_handle_t h;
    memset(rules, 15, sizeof(rules));
    esp_err_t err = nvs_open("dc_rules", NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t n = sizeof(rules);
        err = nvs_get_blob(h, "masks", rules, &n);
        nvs_close(h);
        if (err == ESP_OK && n != sizeof(rules)) { rules_ready = false; return; }
    }
    rules_ready = err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
    if (!rules_ready) log_line("分卡规则读取失败，仅本地保存");
}

static bool valid(const box_record_t *r)
{
    const box_payload_t *m = &r->msg;
    return r->magic == MAGIC && m->id && m->slot < 2 && m->call <= 1 &&
           !(m->plan >> BOX_DESTS) && !m->sender[sizeof(m->sender)-1] &&
           !m->stamp[sizeof(m->stamp)-1] && !m->text[sizeof(m->text)-1] &&
           r->crc == sum(0, m, sizeof(*m));
}

static void remember(entry_t *e, const box_record_t *r)
{
    e->used = true;
    e->id = r->msg.id;
    e->slot = r->msg.slot;
    e->visible = r->visible == UINT32_MAX;
    e->pending = e->visible ? r->remaining & r->msg.plan & r->automatic : 0;
    e->failed = e->visible ? r->remaining & r->msg.plan & ~r->automatic : 0;
}

void box_init(void)
{
    load_rules();
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "dc_inbox");
    if (!p || p->address != 0x12000 || p->size != STRIDE * BOX_COUNT || p->encrypted) {
        log_line("收件箱分区不匹配，禁止写入"); return;
    }
    guard = xSemaphoreCreateMutex();
    box_record_t *r = malloc(sizeof(*r));
    if (!guard || !r) { free(r); return; }
    for (unsigned i = 0; i < BOX_COUNT; ++i) {
        if (esp_partition_read(p, i * STRIDE, r, sizeof(*r)) != ESP_OK) {
            free(r); log_line("收件箱分区不可读"); return;
        }
        if (valid(r)) {
            remember(&index_cache[i], r);
            if (r->msg.id > serial) { serial = r->msg.id; hand = (i + 1) % BOX_COUNT; }
        } else {
            const uint8_t *b = (const uint8_t *)r;
            for (unsigned j = 0; j < sizeof(*r); ++j) {
                if (b[j] != 0xff) { index_cache[i].used = true; break; }
            }
            if (r->magic == MAGIC) ++damaged;
        }
    }
    free(r);
    part = p;
    log_line("本地收件箱已就绪，容量 %u，校验异常 %u", BOX_COUNT, (unsigned)damaged);
}

void box_stats(box_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!part) return;
    xSemaphoreTake(guard, portMAX_DELAY);
    out->ready = true;
    out->newest = serial;
    out->lost = lost;
    out->damaged = damaged;
    for (unsigned i = 0; i < BOX_COUNT; ++i) {
        const entry_t *e = index_cache + i;
        out->count += e->visible;
        out->pending += e->pending != 0 || e->retry;
        out->failed += e->failed != 0;
    }
    xSemaphoreGive(guard);
}

static int allocate_record(void)
{
    for (unsigned k = 0; k < BOX_COUNT; ++k) {
        unsigned i = (hand + k) % BOX_COUNT;
        if (!index_cache[i].used) return (int)i;
    }
    int best = -1;
    uint32_t oldest = UINT32_MAX;
    for (unsigned i = 0; i < BOX_COUNT; i += 2) {
        entry_t *a = index_cache + i, *b = a + 1;
        if (a->active || b->active || a->pending || b->pending || a->retry || b->retry) continue;
        uint32_t last = a->id > b->id ? a->id : b->id;
        if (last < oldest && (!serial || last != serial)) { oldest = last; best = i; }
    }
    if (best < 0 || esp_partition_erase_range(part, best * STRIDE, SECTOR) != ESP_OK) return -1;
    memset(index_cache + best, 0, 2 * sizeof(entry_t));
    return best;
}

bool box_store(int slot, bool call, const char *sender, const char *stamp, const char *text)
{
    if (!part || slot < 0 || slot > 1) return false;
    box_record_t *r = malloc(sizeof(*r));
    if (!r) {
        xSemaphoreTake(guard, portMAX_DELAY); ++lost; xSemaphoreGive(guard);
        return false;
    }
    memset(r, 0xff, sizeof(*r));
    box_payload_t *m = &r->msg;
    memset(m, 0, sizeof(*m));
    m->slot = slot;
    m->call = call;
    snprintf(m->sender, sizeof(m->sender), "%s", sender);
    snprintf(m->stamp, sizeof(m->stamp), "%s", stamp);
    snprintf(m->text, sizeof(m->text), "%s", text);
    app_config_t *cfg = config_lock();
    for (unsigned d = 0; d < BOX_DESTS; ++d) {
        if (!selected(m, cfg, d)) continue;
        m->plan |= BOX_BIT(d);
        m->target[d] = fingerprint(cfg, d);
    }
    config_unlock();
    xSemaphoreTake(guard, portMAX_DELAY);
    int i = serial == UINT32_MAX ? -1 : allocate_record();
    bool ok = false;
    if (i >= 0) {
        m->id = serial + 1;
        r->crc = sum(0, m, sizeof(*m));
        r->magic = MAGIC;
        unsigned addr = i * STRIDE;
        index_cache[i].used = true;
        ok = esp_partition_write(part, addr + 4, &r->crc, sizeof(*r)-4) == ESP_OK &&
             esp_partition_write(part, addr, &r->magic, 4) == ESP_OK;
        if (ok) {
            ++serial;
            remember(&index_cache[i], r);
            hand = (i + 1) % BOX_COUNT;
        }
    }
    if (!ok) ++lost;
    xSemaphoreGive(guard);
    free(r);
    return ok;
}

static bool read_record(unsigned i, box_record_t *r)
{
    return esp_partition_read(part, i * STRIDE, r, sizeof(*r)) == ESP_OK &&
           valid(r) && r->msg.id == index_cache[i].id;
}

bool box_read(uint32_t id, int slot, uint32_t before, box_record_t *out)
{
    if (!part) return false;
    xSemaphoreTake(guard, portMAX_DELAY);
    int best = -1;
    uint32_t max = 0;
    for (unsigned i = 0; i < BOX_COUNT; ++i) {
        const entry_t *e = index_cache + i;
        if (!e->visible || e->id <= max || (id && e->id != id) ||
            (before && e->id >= before)) continue;
        if (slot >= 0 && e->slot != slot) continue;
        best = i;
        max = e->id;
    }
    bool found = best >= 0 && read_record((unsigned)best, out);
    xSemaphoreGive(guard);
    return found;
}

bool box_action(uint32_t id, const char *action)
{
    if (!part) return false;
    xSemaphoreTake(guard, portMAX_DELAY);
    bool ok = false;
    for (unsigned i = 0; i < BOX_COUNT; ++i) {
        entry_t *e = index_cache + i;
        if (!e->visible || e->id != id || e->active) continue;
        if (!strcmp(action, "retry") && (e->pending || e->failed)) {
            e->retry = e->failed;
            e->delayed = 0;
            e->due = 0;
            e->backoff = 0;
            ok = true;
        } else if (!strcmp(action, "delete") || !strcmp(action, "read")) {
            uint32_t zero = 0;
            bool del = !strcmp(action, "delete");
            unsigned off = del ? offsetof(box_record_t, visible) : offsetof(box_record_t, reserved);
            ok = esp_partition_write(part, i * STRIDE + off, &zero, 4) == ESP_OK;
            if (ok && del) { e->visible = false; e->retry = e->pending = e->failed = 0; }
        }
        break;
    }
    xSemaphoreGive(guard);
    return ok;
}

bool box_claim(box_record_t *out, unsigned *dest, uint32_t now)
{
    if (!part) return false;
    bool ok = false;
    xSemaphoreTake(guard, portMAX_DELAY);
    for (unsigned k = 0; k < BOX_COUNT; ++k) {
        unsigned i = (next_delivery + k) % BOX_COUNT;
        entry_t *e = index_cache + i;
        if (e->delayed && (int32_t)(now - e->due) >= 0) {
            e->delayed = 0;
            e->due = 0;
        }
        /* 同一条短信中，不让不可达通道挡住其余通道。 */
        uint64_t work = (e->pending | e->retry) & ~e->delayed;
        if (!work || e->active) continue;
        if (!read_record(i, out)) {
            e->delayed = work;
            e->due = now + 60;
            ++damaged;
            continue;
        }
        for (unsigned j = 0; j < BOX_DESTS; ++j) {
            unsigned d = (e->cursor + j) % BOX_DESTS;
            if (!(work & BOX_BIT(d))) continue;
            *dest = d;
            e->active = true;
            e->cursor = (d + 1) % BOX_DESTS;
            next_delivery = (i + 1) % BOX_COUNT;
            ok = true;
            break;
        }
        if (ok) break;
    }
    xSemaphoreGive(guard);
    return ok;
}

void box_finish(uint32_t id, unsigned d, box_result_t result, uint32_t now)
{
    if (!part || d >= BOX_DESTS) return;
    xSemaphoreTake(guard, portMAX_DELAY);
    for (unsigned i = 0; i < BOX_COUNT; ++i) {
        entry_t *e = index_cache + i;
        if (e->id != id || !e->active) continue;
        e->active = false;
        uint64_t bit = BOX_BIT(d);
        if (result != BOX_AGAIN) {
            unsigned off = result == BOX_OK ? offsetof(box_record_t, remaining) :
                                                offsetof(box_record_t, automatic);
            uint64_t mask = 0;
            unsigned address = i * STRIDE + off;
            if (esp_partition_read(part, address, &mask, sizeof(mask)) == ESP_OK) {
                mask &= ~bit;
                if (esp_partition_write(part, address, &mask, sizeof(mask)) == ESP_OK) {
                    e->pending &= ~bit;
                    if (result == BOX_OK) e->failed &= ~bit;
                    else e->failed |= bit;
                } else result = BOX_AGAIN;
            } else result = BOX_AGAIN;
        }
        if (result == BOX_AGAIN) {
            if (!e->delayed) {
                e->due = now + (15u << e->backoff);
                if (e->backoff < 6) ++e->backoff;
            }
            e->delayed |= bit;
        } else {
            e->retry &= ~bit;
            if (!e->pending && !e->retry) e->backoff = 0;
        }
        break;
    }
    xSemaphoreGive(guard);
}
