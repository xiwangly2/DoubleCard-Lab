/**
 * @file sms_assembler.h
 * @brief 长短信（Concatenated SMS）合并。
 *
 * 单条短信直接回调。长短信按卡、参考号、发送者及分段窗口隔离；
 * 各窗口独立聚合，超时标记缺段。超出单记录的文本按 UTF-8 边界分片。
 */
#pragma once

#include "modem/pdu.h"
#include "sdkconfig.h"
#include <stdint.h>

/* 长短信池容量（静态数组，每个 concat_group_t 约 6KB）：
 *  - 单卡：16 段 × 5 组（与历史版本一致，约 30KB）；
 *  - 双卡：12 段 × 4 组，为 TLS 腾出约 12KB 静态 DRAM（32KB→19KB 级）。
 * 3GPP 允许 255 段，真实网关极少超过 10 段；12 段约 804 个 UCS2 字符，
 * 覆盖正常长短信。total 可上调语义与 (slot, ref, sender) 分组键不变。 */
#if CONFIG_SMSF_BOARD_DUAL_ML307A
#define SMS_CONCAT_MAX_PARTS 12
#define SMS_CONCAT_MAX_GROUPS 4
#else
#define SMS_CONCAT_MAX_PARTS 16
#define SMS_CONCAT_MAX_GROUPS 5
#endif
#define SMS_CONCAT_TIMEOUT_MS 30000

#define SMS_RECORD_CAP 1600
/* text 为切片，必须读取恰好 bytes 个字节。prefix 为本地编号，不属于运营商正文。 */
typedef void (*sms_complete_cb_t)(int slot, const char *sender, const char *text, size_t bytes,
                                  const char *timestamp, const char *prefix);

void sms_assembler_init(sms_complete_cb_t cb);
/** 喂入一条短信；slot 用于长短信分组隔离（P1b 起同 ref+sender 的两卡短信不会串组）。 */
void sms_assembler_feed(int slot, const sms_deliver_t *msg);
/** 清空该 slot 未完成的长短信组（模组复位/重新初始化时调用）。 */
void sms_assembler_reset(int slot);
