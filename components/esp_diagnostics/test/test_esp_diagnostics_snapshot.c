/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <inttypes.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <unity.h>
#include <esp_diagnostics.h>

#define GUARD_BYTE 0x5A

TEST_CASE("diag snapshot: never writes past the given size", "[esp_diagnostics][snapshot]")
{
    /* There are always more than 2 tasks (main, idle, ipc, timer) */
    TEST_ASSERT_GREATER_THAN(2, uxTaskGetNumberOfTasks());

    esp_diag_task_info_t tasks[3];
    memset(tasks, GUARD_BYTE, sizeof(tasks));
    uint32_t count = esp_diag_task_snapshot_get(tasks, 2);

    TEST_ASSERT_EQUAL(2, count);
    const uint8_t *guard = (const uint8_t *) &tasks[2];
    for (size_t i = 0; i < sizeof(tasks[2]); i++) {
        TEST_ASSERT_EQUAL_HEX8_MESSAGE(GUARD_BYTE, guard[i], "snapshot wrote past the array");
    }
}

TEST_CASE("diag snapshot: returns every task when the array is large", "[esp_diagnostics][snapshot]")
{
    size_t n = uxTaskGetNumberOfTasks() + 4;
    esp_diag_task_info_t *tasks = calloc(n, sizeof(esp_diag_task_info_t));
    TEST_ASSERT_NOT_NULL(tasks);
    uint32_t count = esp_diag_task_snapshot_get(tasks, n);
    TEST_ASSERT_EQUAL(uxTaskGetNumberOfTasks(), count);
    bool found_idle = false;
    for (uint32_t i = 0; i < count; i++) {
        if (strncmp(tasks[i].name, "IDLE", 4) == 0) {
            found_idle = true;
        }
    }
    free(tasks);
    TEST_ASSERT_TRUE(found_idle);
}

TEST_CASE("diag snapshot: returns 0 while the scheduler is suspended", "[esp_diagnostics][snapshot]")
{
    esp_diag_task_info_t tasks[2];
    vTaskSuspendAll();
    uint32_t count = esp_diag_task_snapshot_get(tasks, 2);
    xTaskResumeAll();
    TEST_ASSERT_EQUAL(0, count);
}

#ifndef CONFIG_IDF_TARGET_ARCH_RISCV
#define DEEP_TASK_NAME "diag_deep"

static SemaphoreHandle_t s_deep_wait;

/* Recurse, then block, so the task's saved stack has more than 16 frames. */
static int __attribute__((noinline)) deep_recurse(int n)
{
    if (n == 0) {
        xSemaphoreTake(s_deep_wait, portMAX_DELAY);
        return 0;
    }
    /* a volatile read after the call keeps the compiler from turning the recursion into a loop */
    volatile int here = 1;
    int r = deep_recurse(n - 1);
    return r + here;
}

static void deep_task(void *arg)
{
    deep_recurse(24);
    vTaskSuspend(NULL);
}

TEST_CASE("diag snapshot: backtrace of a blocked deep task", "[esp_diagnostics][snapshot]")
{
    s_deep_wait = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_deep_wait);
    TaskHandle_t handle;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(deep_task, DEEP_TASK_NAME, 4096, NULL, 5, &handle));
    vTaskDelay(pdMS_TO_TICKS(50));   /* let it recurse and block */

    size_t n = uxTaskGetNumberOfTasks() + 4;
    esp_diag_task_info_t *tasks = calloc(n, sizeof(esp_diag_task_info_t));
    TEST_ASSERT_NOT_NULL(tasks);
    uint32_t count = esp_diag_task_snapshot_get(tasks, n);

    esp_diag_task_bt_t bt = {0};
    bool found = false;
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(tasks[i].name, DEEP_TASK_NAME) == 0) {
            bt = tasks[i].bt_info;
            found = true;
        }
    }
    free(tasks);
    xSemaphoreGive(s_deep_wait);
    vTaskDelay(pdMS_TO_TICKS(10));
    vTaskDelete(handle);
    vSemaphoreDelete(s_deep_wait);

    TEST_ASSERT_TRUE(found);
    printf("deep task backtrace depth %" PRIu32 ", corrupted %d\n", bt.depth, bt.corrupted);
    /* the array holds 16 entries, the depth must never exceed that */
    TEST_ASSERT_LESS_OR_EQUAL(16, bt.depth);
    /* a blocked task saves a solicited frame; walking it must reach the recursion */
    TEST_ASSERT_EQUAL(16, bt.depth);
    TEST_ASSERT_FALSE(bt.corrupted);
}

#define CHAIN_TASK_NAME "diag_chain"

static SemaphoreHandle_t s_chain_wait;

static void __attribute__((noinline)) chain_level2(void)
{
    xSemaphoreTake(s_chain_wait, portMAX_DELAY);
    __asm__ __volatile__("nop");    /* keep the call from being the last instruction */
}

static void __attribute__((noinline)) chain_level1(void)
{
    chain_level2();
    __asm__ __volatile__("nop");
}

static void chain_task(void *arg)
{
    chain_level1();
    vTaskSuspend(NULL);
}

/* Returns the index of the first backtrace entry inside fn, or -1 */
static int bt_index_in(const esp_diag_task_bt_t *bt, void (*fn)(void))
{
    uint32_t start = (uint32_t) fn;
    for (uint32_t i = 0; i < bt->depth; i++) {
        if (bt->bt[i] >= start && bt->bt[i] < start + 64) {
            return i;
        }
    }
    return -1;
}

TEST_CASE("diag snapshot: backtrace of a blocked task has every caller", "[esp_diagnostics][snapshot]")
{
    s_chain_wait = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_chain_wait);
    TaskHandle_t handle;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(chain_task, CHAIN_TASK_NAME, 4096, NULL, 5, &handle));
    vTaskDelay(pdMS_TO_TICKS(50));   /* let it block */

    size_t n = uxTaskGetNumberOfTasks() + 4;
    esp_diag_task_info_t *tasks = calloc(n, sizeof(esp_diag_task_info_t));
    TEST_ASSERT_NOT_NULL(tasks);
    uint32_t count = esp_diag_task_snapshot_get(tasks, n);
    esp_diag_task_bt_t bt = {0};
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(tasks[i].name, CHAIN_TASK_NAME) == 0) {
            bt = tasks[i].bt_info;
        }
    }
    free(tasks);
    xSemaphoreGive(s_chain_wait);
    vTaskDelay(pdMS_TO_TICKS(10));
    vTaskDelete(handle);
    vSemaphoreDelete(s_chain_wait);

    printf("chain task backtrace:");
    for (uint32_t i = 0; i < bt.depth; i++) {
        printf(" 0x%08" PRIx32, bt.bt[i]);
    }
    printf("\nchain_level2 %p chain_level1 %p chain_task %p\n", chain_level2, chain_level1, chain_task);
    int l2 = bt_index_in(&bt, chain_level2);
    int l1 = bt_index_in(&bt, chain_level1);
    int t = bt_index_in(&bt, (void (*)(void)) chain_task);
    TEST_ASSERT_GREATER_OR_EQUAL(0, l2);
    TEST_ASSERT_EQUAL(l2 + 1, l1);
    TEST_ASSERT_EQUAL(l1 + 1, t);
}
/* The calling task is running. Its backtrace must start in the snapshot call and
 * reach every caller below it.
 */
static esp_diag_task_bt_t s_self_bt;
static bool s_self_found;

static void __attribute__((noinline)) self_level2(void)
{
    size_t n = uxTaskGetNumberOfTasks() + 4;
    esp_diag_task_info_t *tasks = calloc(n, sizeof(esp_diag_task_info_t));
    TEST_ASSERT_NOT_NULL(tasks);
    uint32_t count = esp_diag_task_snapshot_get(tasks, n);
    const char *self = pcTaskGetName(NULL);
    s_self_found = false;
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(tasks[i].name, self) == 0 && tasks[i].state == eRunning) {
            s_self_bt = tasks[i].bt_info;
            s_self_found = true;
        }
    }
    free(tasks);
    __asm__ __volatile__("nop");
}

static void __attribute__((noinline)) self_level1(void)
{
    self_level2();
    __asm__ __volatile__("nop");
}

static void __attribute__((noinline)) self_level0(void)
{
    self_level1();
    __asm__ __volatile__("nop");
}

TEST_CASE("diag snapshot: backtrace of the calling task has every caller", "[esp_diagnostics][snapshot]")
{
    self_level0();
    TEST_ASSERT_TRUE(s_self_found);
    const esp_diag_task_bt_t *bt = &s_self_bt;
    printf("calling task backtrace:");
    for (uint32_t i = 0; i < bt->depth; i++) {
        printf(" 0x%08" PRIx32, bt->bt[i]);
    }
    printf("\nself_level2 %p self_level1 %p self_level0 %p\n", self_level2, self_level1, self_level0);
    int l2 = bt_index_in(bt, self_level2);
    int l1 = bt_index_in(bt, self_level1);
    int l0 = bt_index_in(bt, self_level0);
    TEST_ASSERT_GREATER_OR_EQUAL(0, l2);
    TEST_ASSERT_EQUAL(l2 + 1, l1);
    TEST_ASSERT_EQUAL(l1 + 1, l0);
    TEST_ASSERT_FALSE(bt->corrupted);
}

#if !CONFIG_FREERTOS_UNICORE
TEST_CASE("diag snapshot: backtrace of the task running on the other core", "[esp_diagnostics][snapshot]")
{
    size_t n = uxTaskGetNumberOfTasks() + 4;
    esp_diag_task_info_t *tasks = calloc(n, sizeof(esp_diag_task_info_t));
    TEST_ASSERT_NOT_NULL(tasks);
    uint32_t count = esp_diag_task_snapshot_get(tasks, n);
    const char *self = pcTaskGetName(NULL);
    int checked = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (tasks[i].state != eRunning || strcmp(tasks[i].name, self) == 0) {
            continue;
        }
        /* The other core runs the snapshot's IPC call. Its frames are all different.
         * A frame walked after its function returned repeats one return address.
         */
        const esp_diag_task_bt_t *bt = &tasks[i].bt_info;
        printf("%s backtrace:", tasks[i].name);
        for (uint32_t j = 0; j < bt->depth; j++) {
            printf(" 0x%08" PRIx32, bt->bt[j]);
        }
        printf("\n");
        TEST_ASSERT_GREATER_THAN(1, bt->depth);
        TEST_ASSERT_LESS_THAN(16, bt->depth);
        for (uint32_t j = 1; j < bt->depth; j++) {
            TEST_ASSERT_NOT_EQUAL(bt->bt[j - 1], bt->bt[j]);
        }
        checked++;
    }
    free(tasks);
    TEST_ASSERT_EQUAL(1, checked);
}
#endif /* !CONFIG_FREERTOS_UNICORE */

#if !CONFIG_FREERTOS_UNICORE
/* Two tasks on core 1 yield to each other with taskYIELD(). The one that is not
 * running was switched out by vPortYield(), which saves a solicited frame.
 */
static volatile bool s_yield_stop;

static void __attribute__((noinline)) yield_level2(void)
{
    while (!s_yield_stop) {
        taskYIELD();
    }
    __asm__ __volatile__("nop");
}

static void __attribute__((noinline)) yield_level1(void)
{
    yield_level2();
    __asm__ __volatile__("nop");
}

static void yield_task(void *arg)
{
    yield_level1();
    vTaskSuspend(NULL);
}

TEST_CASE("diag snapshot: backtrace of a task that yielded has every caller", "[esp_diagnostics][snapshot]")
{
    TaskHandle_t h[2];
    s_yield_stop = false;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreatePinnedToCore(yield_task, "diag_yield_a", 4096, NULL, 5, &h[0], 1));
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreatePinnedToCore(yield_task, "diag_yield_b", 4096, NULL, 5, &h[1], 1));
    vTaskDelay(pdMS_TO_TICKS(20));

    size_t n = uxTaskGetNumberOfTasks() + 4;
    esp_diag_task_info_t *tasks = calloc(n, sizeof(esp_diag_task_info_t));
    TEST_ASSERT_NOT_NULL(tasks);
    /* The snapshot runs a task on core 1 at the caller's priority. It must be above the
     * yielding tasks, or they keep it from running.
     */
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 10);
    int checked = 0;
    for (int round = 0; round < 10; round++) {
        uint32_t count = esp_diag_task_snapshot_get(tasks, n);
        for (uint32_t i = 0; i < count; i++) {
            /* the running task's saved frame is stale, so check only the ready one */
            if (strncmp(tasks[i].name, "diag_yield_", 11) != 0 || tasks[i].state != eReady) {
                continue;
            }
            const esp_diag_task_bt_t *bt = &tasks[i].bt_info;
            int l2 = bt_index_in(bt, yield_level2);
            int l1 = bt_index_in(bt, yield_level1);
            int t = bt_index_in(bt, (void (*)(void)) yield_task);
            if (l2 < 0 || l1 != l2 + 1 || t != l1 + 1) {
                printf("yield task backtrace:");
                for (uint32_t j = 0; j < bt->depth; j++) {
                    printf(" 0x%08" PRIx32, bt->bt[j]);
                }
                printf("\n");
            }
            TEST_ASSERT_GREATER_OR_EQUAL(0, l2);
            TEST_ASSERT_EQUAL(l2 + 1, l1);
            TEST_ASSERT_EQUAL(l1 + 1, t);
            checked++;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskPrioritySet(NULL, prio);
    free(tasks);
    s_yield_stop = true;
    vTaskDelay(pdMS_TO_TICKS(20));
    vTaskDelete(h[0]);
    vTaskDelete(h[1]);
    TEST_ASSERT_GREATER_THAN(0, checked);
}
#endif /* !CONFIG_FREERTOS_UNICORE */
#endif /* !CONFIG_IDF_TARGET_ARCH_RISCV */
