#include "modem/modem_quirks.h"

#include <string.h>

/* ML307 系列（ML307Y / ML307R / ML307A / ML307A-A …），按 P0 实测校准：
 * - CGACT 不支持（CME ERROR 100，不重启也不去附着）→ 初始化/自愈直接跳过；
 * - CSMS=1 可用 → 保持 AT+CSMS=1 + 每 PDU AT+CNMA=0；
 * - EN 不能给运行中的模组断电（低/高阻 8~30 s 无效，只有冷态高阻才断电）；
 * - OK 后 400 ms 补收数据行（上游已验证的时序）；
 * - EN 释放后 6 s 启动预算（冷启动实测 2.5 s，2 s 探活窗口不会误判）；
 * - CFUN=1,1 后 AT 恢复实测 5.2/5.8 s → 8 s 预算。 */
static const modem_quirks_t s_ml307 = {
    .cgact_supported = false,
    .csms_supported = true,
    .en_can_power_off = false,
    .ok_drain_ms = 400,
    .boot_wait_ms = 6000,
    .cfun_recover_wait_ms = 8000,
};

/* 未知/非 ML307：保持上游原有行为（下发 CGACT、按可断电处理、软重启后等 12 s）。 */
static const modem_quirks_t s_default = {
    .cgact_supported = true,
    .csms_supported = true,
    .en_can_power_off = true,
    .ok_drain_ms = 400,
    .boot_wait_ms = 6000,
    .cfun_recover_wait_ms = 12000,
};

const modem_quirks_t *modem_quirks_for(const char *model)
{
    if (model && strncmp(model, "ML307", 5) == 0) {
        return &s_ml307;
    }
    return &s_default;
}
