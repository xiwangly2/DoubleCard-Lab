/**
 * @file modem_quirks.h
 * @brief 按模组型号选择 AT 时序/能力怪癖（P0 真机实测校准，2026-12-24）。
 *
 * P0 实测（双 ML307A，`X:\testprojects\sms_at_bridge\p0-bridge-report.md`）：
 *  - `AT+CGACT=0,1` → `+CME ERROR: 100`；命令后 10 s 每 250 ms 探活均有应答，
 *    无重启、无去附着 → ML307 系不支持该命令，直接跳过即可，不必再“防重启”式重试。
 *  - `AT+CSMS?`=`0,1,1,1`，`AT+CSMS=1` 成功 → `1,1,1,1`；PDU 直推 + `AT+CNMA` 可用。
 *  - `AT+CGSN=1`/`AT+GSN=1` 返回 15 位 IMEI；裸 `AT+CGSN` 是 20 位字母数字序列号。
 *  - EN 高电平是上电/启动的必要条件；冷启动 EN 高 → 首个 `AT OK` 约 2.51–2.64 s。
 *    运行中 EN 拉低 15/30 s、EN 高阻 8 s 都不断电（AT 一直应答）→ 软件不能靠 EN
 *    给运行中的模组断电；硬复位只能靠探活发现“EN 未切断”后转 `AT+CFUN=1,1`。
 *  - `AT+CFUN=1,1`：约 1.2 s 真掉线，AT 恢复在 **5.21 / 5.82 s** → 恢复等待至少 6 s，
 *    这里取 8 s 留裕量。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    /** 是否支持/安全执行 `AT+CGACT=0,1`。ML307 实测返回 CME ERROR 100 → false。 */
    bool cgact_supported;
    /** 是否支持 `AT+CSMS=1`（PDU 直推后补 AT+CNMA=0）。ML307 实测可用 → true。 */
    bool csms_supported;
    /**
     * EN 能否给运行中的模组断电。ML307 实测拉低/高阻都不断电 → false：
     * 硬复位仍会走 EN 序列，但探活发现“仍在应答”时只记一次说明并转 CFUN=1,1。
     */
    bool en_can_power_off;
    /** 收到 OK 后继续等尾随数据行的窗口（ML307A 先回 OK 再吐数据行）。 */
    uint32_t ok_drain_ms;
    /** EN 释放后等待模组 AT 就绪的总预算（冷启动实测 2.5 s，保留原 6 s）。 */
    uint32_t boot_wait_ms;
    /** `AT+CFUN=1,1` 后等待 AT 恢复的预算（实测 5.2/5.8 s → 8 s）。 */
    uint32_t cfun_recover_wait_ms;
} modem_quirks_t;

/** 按型号选表：前缀 "ML307" 返回 ML307 系列表；其它/未知返回默认表。 */
const modem_quirks_t *modem_quirks_for(const char *model);
