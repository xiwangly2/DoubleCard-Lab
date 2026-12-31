/**
 * @file health.h
 * @brief 运行期可观测性：启动次数、复位原因、任务栈高水位、周期健康日志。
 *
 * 设计目标：只读快照，不创建常驻大缓冲；/health 的任务列表由调用方用
 * health_task_snapshot() 临时分配/释放（快照一次），周期日志由现有 sched
 * 任务每秒级的 tick 驱动，不额外创建健康任务。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_system.h"

#define HEALTH_TASK_MAX 10

/* 本次启动累计事件，不保留号码、正文或历史。 */
void health_note_inbound(int slot, bool call);
void health_inbound(int slot, uint32_t *sms, uint32_t *calls);

/** 一个关键任务的剩余栈高水位（单位：FreeRTOS StackType_t 字数）。 */
typedef struct {
    const char *name;
    uint32_t high_water_words;
} health_task_t;

/**
 * 初始化：在 NVS（namespace `sms_state`，键 `bootCount`）上把启动次数 +1，
 * 并设置首次周期日志的截止时间。必须在 config_init()（NVS 可用）之后调用。
 */
void health_init(void);

/** 本次启动的持久化启动次数（NVS 失败时返回本次 RAM 计数）。 */
uint32_t health_boot_count(void);

/** 固件版本（esp_app_desc_t.version，构建/CI 注入）。 */
const char *health_version(void);

/** 编译期 profile："dual" 或 "single"。 */
const char *health_profile_name(void);

/** esp_reset_reason 的稳定文本（与 /health 的 reset_reason 字段一致）。 */
const char *health_reset_reason_text(esp_reset_reason_t reason);

/**
 * 取关键任务高水位快照（一次 uxTaskGetSystemState，临时堆数组，返回前释放）。
 * 只返回实际存在的任务；缺失的 slot/任务跳过。返回值 <= max。
 */
int health_task_snapshot(health_task_t *out, int max);

/**
 * 由 sched 的 20 秒循环调用：距上次日志满 30 分钟时打一条
 * `[HEALTH] heap free=... min=... largest=... | task name=...`。
 * 未初始化/未到时间直接返回。
 */
void health_tick(void);
