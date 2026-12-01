/*
 * SPDX-FileCopyrightText: 2021-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "esp_partition.h"
#include "esp_idf_version.h"
#include "esp_diagnostics.h"
#include "esp_log.h"
#include "sys/time.h"
#include "esp_system.h"
#include <esp_crc.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/soc_memory_layout.h"
#include "esp_debug_helpers.h"
#include "esp_diagnostics_metrics.h"
#include "esp_diagnostics_variables.h"

#include "esp_chip_info.h"
#include <esp_rom_crc.h>
#define ESP_CRC32_LE(crc, buf, len) esp_rom_crc32_le(crc, buf, len)
#define TASK_GET_NAME(handle) pcTaskGetName(handle)

#define TASK_SNAP_TAG       "task_snap"
#define TASK_INFO_FMT       "task:%s state:%" PRIu32 " high_watermark:%" PRIu32 " "
#define BT_FMT              "bt:"
#define BT_DEPTH_FMT_1      "0x%" PRIx32 " "
#define BT_DEPTH_FMT_2      "0x%" PRIx32 " 0x%" PRIx32 " "
#define BT_DEPTH_FMT_3      "0x%" PRIx32 " 0x%" PRIx32 " 0x%" PRIx32 " "
#define BT_DEPTH_FMT_4      "0x%" PRIx32 " 0x%" PRIx32 " 0x%" PRIx32 " 0x%" PRIx32 " "
#define BT_DEPTH_FMT_8      BT_DEPTH_FMT_4 BT_DEPTH_FMT_4
#define BT_DEPTH_FMT_16     BT_DEPTH_FMT_8 BT_DEPTH_FMT_8

/* Available in ESP-IDF >= 5.1 */
#include <esp_app_desc.h>
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include <esp_cpu_utils.h>
#endif

/* TaskSnapshot_t / uxTaskGetSnapshotAll: header moved across ESP-IDF versions.
 * 5.1: freertos/task_snapshot.h (public)
 * 5.2: esp_private/freertos_debug.h (task_snapshot.h deprecated)
 * 6.0: freertos/freertos_debug.h (made public again) */
#include "esp_idf_version.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include "freertos/freertos_debug.h"
#elif ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0)
#include "esp_private/freertos_debug.h"
#else
#include "freertos/task_snapshot.h"
#endif

#if !CONFIG_FREERTOS_UNICORE
#include "esp_ipc.h"
#endif

esp_err_t esp_diag_device_info_get(esp_diag_device_info_t *device_info)
{
    esp_chip_info_t chip;
    const esp_app_desc_t *app_desc;

    if (!device_info) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_chip_info(&chip);
    device_info->chip_model = chip.model;
    device_info->chip_rev = chip.revision;
    device_info->reset_reason = esp_reset_reason();
    app_desc = esp_app_get_description();
    const uint8_t* src = app_desc->app_elf_sha256;
    memcpy((uint8_t *)device_info->app_elf_sha256, src, DIAG_SHA_SIZE);
    strlcpy(device_info->app_version, app_desc->version, sizeof(device_info->app_version));
    strlcpy(device_info->project_name, app_desc->project_name, sizeof(device_info->project_name));
    return ESP_OK;
}

uint64_t esp_diag_timestamp_get(void)
{
    struct timeval tv_now;
    if (gettimeofday(&tv_now, NULL) == 0) {
        return ((uint64_t)tv_now.tv_sec * 1000000L + (uint64_t)tv_now.tv_usec);
    } else {
        /* esp_log_timestamp returns timestamp in milliseconds */
        return ((uint64_t)esp_log_timestamp() * 1000);
    }
}

#ifndef CONFIG_IDF_TARGET_ARCH_RISCV
/* Walks the stack from `frame` into bt_info */
static void diag_bt_from_frame(esp_diag_task_bt_t *bt_info, esp_backtrace_frame_t frame);

/* Backtrace of a task that is not running, from its saved context */
static void diag_task_get_bt(esp_diag_task_bt_t *bt_info, void *top_of_stack)
{
    esp_backtrace_frame_t frame = {0};
    const XtExcFrame *exc_frame = (const XtExcFrame *) top_of_stack;
    if (exc_frame->exit == 0) {
        /* A task switched out by vPortYield() saves a solicited frame (exit == 0) at
         * vPortYield()'s stack pointer. Its pc is the return address into the function
         * that yielded. vPortYield() spills the register windows, so that function's
         * a0 and a1 are in the base save area just below the frame.
         */
        const XtSolFrame *sol_frame = (const XtSolFrame *) top_of_stack;
        const uint32_t *base_save = (const uint32_t *) top_of_stack;
        frame.pc = sol_frame->pc;
        frame.next_pc = base_save[-4];
        frame.sp = base_save[-3];
    } else {
        frame.pc = exc_frame->pc;
        frame.sp = exc_frame->a1;
        frame.next_pc = exc_frame->a0;
    }
    diag_bt_from_frame(bt_info, frame);
}

static void diag_bt_from_frame(esp_diag_task_bt_t *bt_info, esp_backtrace_frame_t frame)
{
    const uint32_t max_depth = sizeof(bt_info->bt) / sizeof(bt_info->bt[0]);
    uint32_t i = 0;
    bool corrupted = !(esp_stack_ptr_is_sane(frame.sp) &&
                     esp_ptr_executable((void *)esp_cpu_process_stack_pc(frame.pc)));

    bt_info->bt[i++] = esp_cpu_process_stack_pc(frame.pc);
    while (i < max_depth && frame.next_pc && !corrupted) {
        if (!esp_backtrace_get_next_frame(&frame)) {
            corrupted = true;
        } else {
            bt_info->bt[i++] = esp_cpu_process_stack_pc(frame.pc);
        }
    }
    bt_info->depth = i;
    bt_info->corrupted = corrupted;
}
#endif /* !CONFIG_IDF_TARGET_ARCH_RISCV */

/* Spare snapshot slots for tasks created while the snapshot is taken */
#define TASK_SNAPSHOT_SPARE 4

/* The task running on each core while the snapshot is taken, and where its backtrace starts */
typedef struct {
#if !CONFIG_FREERTOS_UNICORE
    volatile bool other_core_ready;
    volatile bool snapshot_done;
#endif
    struct {
        TaskHandle_t handle;
#ifndef CONFIG_IDF_TARGET_ARCH_RISCV
        esp_backtrace_frame_t start;
#endif
    } running[portNUM_PROCESSORS];
} snapshot_ctrl_t;

/* Records the task running on this core. Call with the scheduler suspended.
 * esp_backtrace_get_start() returns the frame of the caller of this function, that is
 * esp_diag_task_snapshot_get() or snapshot_other_core(). Both stay live until the
 * backtrace is walked.
 */
static void snapshot_record_running(snapshot_ctrl_t *ctrl)
{
    BaseType_t core = xPortGetCoreID();
    ctrl->running[core].handle = xTaskGetCurrentTaskHandle();
#ifndef CONFIG_IDF_TARGET_ARCH_RISCV
    /* flushes the register windows to the stack */
    esp_backtrace_get_start(&ctrl->running[core].start.pc, &ctrl->running[core].start.sp,
                            &ctrl->running[core].start.next_pc);
#endif
}

#if !CONFIG_FREERTOS_UNICORE
/* Runs on the other core: keeps it in this task, with its scheduler suspended,
 * until the snapshot is done. No kernel lock is held meanwhile.
 */
static void snapshot_other_core(void *arg)
{
    snapshot_ctrl_t *ctrl = arg;
    vTaskSuspendAll();
    snapshot_record_running(ctrl);
    ctrl->other_core_ready = true;
    while (!ctrl->snapshot_done) {
        ;
    }
    xTaskResumeAll();
}
#endif

/* The snapshot allocates, blocks on the IPC call and suspends the scheduler.
 * This does not detect a call from inside a critical section.
 */
static bool snapshot_allowed(void)
{
    return !xPortInIsrContext() && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

uint32_t esp_diag_task_snapshot_get(esp_diag_task_info_t *tasks, size_t size)
{
    if (!tasks || !size) {
        return 0;
    }
    if (!snapshot_allowed()) {
        return 0;
    }
    uint32_t capacity = uxTaskGetNumberOfTasks() + TASK_SNAPSHOT_SPARE;
    TaskSnapshot_t *snapshots = calloc(capacity, sizeof(TaskSnapshot_t));
    if (!snapshots) {
        return 0;
    }
    snapshot_ctrl_t ctrl = {0};

    /* Suspend the scheduler on both cores, as esp_backtrace_print_all_tasks() does.
     * Stalling the other core instead could stop it while it holds the kernel lock,
     * which eTaskGetState() then waits on forever.
     */
#if !CONFIG_FREERTOS_UNICORE
    if (esp_ipc_call(!xPortGetCoreID(), snapshot_other_core, &ctrl) != ESP_OK) {
        free(snapshots);
        return 0;
    }
    while (!ctrl.other_core_ready) {
        ;
    }
#endif
    vTaskSuspendAll();
    snapshot_record_running(&ctrl);

    size_t tcb_size; /* unused */
    uint32_t count = uxTaskGetSnapshotAll(snapshots, capacity, &tcb_size);
    if (count > size) {
        count = size;
    }
    for (uint32_t i = 0; i < count; i++) {
        TaskHandle_t handle = (TaskHandle_t)snapshots[i].pxTCB;
        memset(&tasks[i], 0, sizeof(tasks[i]));
        char *name = TASK_GET_NAME(handle);
        if (name && *name) {
            strlcpy(tasks[i].name, name, sizeof(tasks[i].name));
        }
        tasks[i].state = eTaskGetState(handle);
        tasks[i].high_watermark = uxTaskGetStackHighWaterMark(handle);
#ifndef CONFIG_IDF_TARGET_ARCH_RISCV
        /* A running task's saved context is stale. Start from where it recorded itself. */
        bool running = false;
        for (int core = 0; core < portNUM_PROCESSORS; core++) {
            if (handle == ctrl.running[core].handle) {
                diag_bt_from_frame(&tasks[i].bt_info, ctrl.running[core].start);
                running = true;
            }
        }
        if (!running) {
            diag_task_get_bt(&tasks[i].bt_info, snapshots[i].pxTopOfStack);
        }
#endif /* !CONFIG_IDF_TARGET_ARCH_RISCV */
    }

    xTaskResumeAll();
#if !CONFIG_FREERTOS_UNICORE
    ctrl.snapshot_done = true;
#endif
    free(snapshots);
    return count;
}

#if CONFIG_IDF_TARGET_ARCH_RISCV
static void print_task_info(esp_diag_task_info_t *task)
{
    ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT, task->name, task->state, task->high_watermark);
}
#else
static void print_task_info(esp_diag_task_info_t *task)
{
    switch(task->bt_info.depth) {
        case 1:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_1,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0]);
            break;
        case 2:
             ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_2,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1]);
            break;
        case 3:
             ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_3,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2]);
            break;
        case 4:
             ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_4,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3]);
            break;
        case 5:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_4 BT_DEPTH_FMT_1,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4]);
            break;
        case 6:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_4 BT_DEPTH_FMT_2,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5]);
            break;
        case 7:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_4 BT_DEPTH_FMT_3,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6]);
            break;
        case 8:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7]);
            break;
        case 9:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_1,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8]);
            break;
        case 10:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_2,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9]);
            break;
        case 11:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_3,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9], task->bt_info.bt[10]);
            break;
        case 12:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_4,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9], task->bt_info.bt[10], task->bt_info.bt[11]);
            break;
        case 13:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_4 BT_DEPTH_FMT_1,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9], task->bt_info.bt[10], task->bt_info.bt[11],
                           task->bt_info.bt[12]);
            break;
        case 14:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_4 BT_DEPTH_FMT_2,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9], task->bt_info.bt[10], task->bt_info.bt[11],
                           task->bt_info.bt[12], task->bt_info.bt[13]);
            break;
        case 15:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_8 BT_DEPTH_FMT_4 BT_DEPTH_FMT_3,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9], task->bt_info.bt[10], task->bt_info.bt[11],
                           task->bt_info.bt[12], task->bt_info.bt[13], task->bt_info.bt[14]);
            break;
        case 16:
            ESP_DIAG_EVENT(TASK_SNAP_TAG, TASK_INFO_FMT BT_FMT BT_DEPTH_FMT_16,
                           task->name, task->state, task->high_watermark,
                           task->bt_info.bt[0], task->bt_info.bt[1], task->bt_info.bt[2], task->bt_info.bt[3],
                           task->bt_info.bt[4], task->bt_info.bt[5], task->bt_info.bt[6], task->bt_info.bt[7],
                           task->bt_info.bt[8], task->bt_info.bt[9], task->bt_info.bt[10], task->bt_info.bt[11],
                           task->bt_info.bt[12], task->bt_info.bt[13], task->bt_info.bt[14], task->bt_info.bt[15]);
            break;
    }
}
#endif /* CONFIG_IDF_TARGET_ARCH_RISCV */

void esp_diag_task_snapshot_dump(void)
{
    int i;
    if (!snapshot_allowed()) {
        return;
    }
    size_t task_count = uxTaskGetNumberOfTasks();
    esp_diag_task_info_t *tasks = calloc(1, sizeof(esp_diag_task_info_t) * task_count);
    if (!tasks) {
        return;
    }
    uint32_t count = esp_diag_task_snapshot_get(tasks, task_count);
    for (i = 0; i < count; i++) {
        print_task_info(&tasks[i]);
    }
    free(tasks);
}

uint32_t esp_diag_data_size_get_crc(void)
{
    size_t diag_data_size = sizeof(esp_diag_data_pt_t) + sizeof(esp_diag_str_data_pt_t) + sizeof(esp_diag_log_data_t);
    uint32_t crc = 0;
    crc = esp_crc32_le(crc, (const unsigned char *)&diag_data_size, sizeof(diag_data_size));
    return crc;
}

uint32_t esp_diag_meta_crc_get(void)
{
    uint32_t crc = 0;
    const esp_app_desc_t *app_desc = esp_app_get_description();
    crc = ESP_CRC32_LE(crc, (const uint8_t *) app_desc->app_elf_sha256, sizeof(app_desc->app_elf_sha256));
#if CONFIG_DIAG_ENABLE_METRICS
    uint32_t metrics_len = 0;
    const esp_diag_metrics_meta_t *metrics = esp_diag_metrics_meta_get_all(&metrics_len);
    if (metrics) {
        uint32_t i;
        for (i = 0; i < metrics_len; i++) {
            crc = ESP_CRC32_LE(crc, (const uint8_t *)metrics[i].tag, strlen(metrics[i].tag));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)metrics[i].key, strlen(metrics[i].key));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)metrics[i].label, strlen(metrics[i].label));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)metrics[i].path, strlen(metrics[i].path));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)&metrics[i].type, sizeof(metrics[i].type));
        }
    }
#endif /* CONFIG_DIAG_ENABLE_METRICS */

#if CONFIG_DIAG_ENABLE_VARIABLES
    uint32_t variables_len = 0;
    const esp_diag_variable_meta_t *variables = esp_diag_variable_meta_get_all(&variables_len);
    if (variables) {
        uint32_t i;
        for (i = 0; i < variables_len; i++) {
            crc = ESP_CRC32_LE(crc, (const uint8_t *)variables[i].tag, strlen(variables[i].tag));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)variables[i].key, strlen(variables[i].key));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)variables[i].label, strlen(variables[i].label));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)variables[i].path, strlen(variables[i].path));
            crc = ESP_CRC32_LE(crc, (const uint8_t *)&variables[i].type, sizeof(variables[i].type));
        }
    }
#endif /* CONFIG_DIAG_ENABLE_VARIABLES */
    return crc;
}
