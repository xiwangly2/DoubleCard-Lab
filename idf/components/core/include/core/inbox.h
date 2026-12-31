#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "core/config.h"

#define BOX_COUNT 28
#define BOX_EMAIL PUSH_CHANNEL_MAX
#define BOX_DESTS (PUSH_CHANNEL_MAX + 1)
#define BOX_BIT(n) (UINT64_C(1) << (n))

typedef struct {
    uint64_t plan;
    uint32_t id;
    uint32_t target[BOX_DESTS];
    uint8_t slot;
    uint8_t call;
    char sender[40];
    char stamp[32];
    char text[1600];
} box_payload_t;

typedef struct {
    uint32_t magic, crc;
    uint64_t remaining, automatic;
    uint32_t visible, reserved;
    box_payload_t msg;
} box_record_t;

typedef struct {
    uint32_t newest, lost, damaged;
    unsigned count, pending, failed;
    bool ready;
} box_stats_t;

void box_init(void);
void box_stats(box_stats_t *out);
bool box_store(int slot, bool call, const char *sender, const char *stamp, const char *text);
bool box_read(uint32_t id, int slot, uint32_t before, box_record_t *out);
bool box_action(uint32_t id, const char *action);
bool box_claim(box_record_t *out, unsigned *dest, uint32_t now);
typedef enum { BOX_OK, BOX_AGAIN, BOX_STOP } box_result_t;
void box_finish(uint32_t id, unsigned dest, box_result_t result, uint32_t now);

/* 调用方持有 config_lock()。仅匹配收件时的目标和当前允许的事件。 */
bool box_allowed(const box_payload_t *m, const app_config_t *cfg, unsigned dest);
uint8_t box_rule(unsigned dest);
bool box_set_rule(unsigned dest, uint8_t mask);
