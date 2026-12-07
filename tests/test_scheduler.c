/**
 * @file tests/test_scheduler.c
 * @brief 调度器状态机（kernel/htscheduler.c）与内核入口（kernel/htos.c）的集成单元测试。
 *
 * 重点覆盖：
 * - htOSInit() 幂等性；
 * - htOSStart() 在无任务时安全拒绝启动；
 * - htSuspendScheduler() / htResumeScheduler() 嵌套计数、挂起期间阻断
 *   htTaskSwitchContext() 与 htSchedulerNeedsSwitch()，以及最外层恢复时补发 xYieldPending；
 * - htEnterCritical() / htExitCritical() 嵌套配对与下溢防护；
 * - htEnterCriticalFromISR() / htExitCriticalFromISR() 不干扰任务侧 uxCriticalNesting。
 */
#include "unity.h"

#include <string.h>

#include "htlist.h"
#include "htos.h"
#include "htqueue.h"
#include "htschedpolicy.h"
#include "htscheduler.h"
#include "htsemaphore.h"
#include "httask.h"
#include "htkernel_internal.h"

static UBaseType_t s_yield_count;
static UBaseType_t s_start_first_task_calls;
static UBaseType_t s_trace_calls;

/* MinGW PE-COFF 链接器不原生回退弱符号，测试侧提供强符号顺便计数断言。 */
void htTrace(const char *pcMessage)
{
	(void)pcMessage;
	s_trace_calls++;
}

void htTraceValue(const char *pcTag, uint32_t ulValue)
{
	(void)pcTag;
	(void)ulValue;
}

#if (configCHECK_FOR_STACK_OVERFLOW > 0)
void htStackOverflowHook(TaskHandle_t xTask, const char *pcTaskName)
{
	(void)xTask;
	(void)pcTaskName;
}
#endif

/* 捕获 htTaskYield() 与 vPortStartFirstTask()，避免主机侧触碰 Cortex-M 异常。 */
void htHostTestYieldHook(void)
{
	s_yield_count++;
}

void vPortStartFirstTask(void)
{
	s_start_first_task_calls++;
}

static void dummy_task_entry(void *pvParameters)
{
	(void)pvParameters;
	for (;;) {
	}
}

static void reset_scheduler_fixture(void)
{
	s_yield_count = 0U;
	s_start_first_task_calls = 0U;
	s_trace_calls = 0U;
	pxCurrentTCB = NULL;
	uxCurrentNumberOfTasks = 0U;
	xTickCount = 0U;
	htSchedulerInit();
	(void)htSchedSetPolicy(&htSchedPolicyFixedPriority);
}

static void test_os_init_is_idempotent_and_start_requires_task(void)
{
	reset_scheduler_fixture();

	TEST_ASSERT_EQUAL(0, htOSInit());
	TEST_ASSERT_EQUAL(0, htOSInit());
	TEST_ASSERT_EQUAL(htFALSE, htSchedulerIsStarted());

	/* 无任务时启动必须失败，不能把系统误标为运行中。 */
	TEST_ASSERT_EQUAL(-1, htOSStart());
	TEST_ASSERT_EQUAL(0U, s_start_first_task_calls);
	TEST_ASSERT_EQUAL(htFALSE, htSchedulerIsStarted());
}

static void test_critical_section_nesting_and_isr_isolation(void)
{
	reset_scheduler_fixture();

	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
	htEnterCritical();
	TEST_ASSERT_EQUAL(1U, uxCriticalNesting);
	htEnterCritical();
	TEST_ASSERT_EQUAL(2U, uxCriticalNesting);

	/* ISR 临界区不得修改任务侧嵌套计数。 */
	const UBaseType_t uxSaved = htEnterCriticalFromISR();
	TEST_ASSERT_EQUAL(2U, uxCriticalNesting);
	htExitCriticalFromISR(uxSaved);
	TEST_ASSERT_EQUAL(2U, uxCriticalNesting);

	htExitCritical();
	TEST_ASSERT_EQUAL(1U, uxCriticalNesting);
	htExitCritical();
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);

	/* 额外退出不得下溢。 */
	htExitCritical();
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

static void test_suspend_scheduler_blocks_switch_and_replays_pending_yield(void)
{
	static StackType_t low_stack[configMINIMAL_STACK_SIZE];
	static StackType_t high_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t low_tcb;
	static htTCB_t high_tcb;

	reset_scheduler_fixture();
	TaskHandle_t low =
			htTaskCreateStatic(dummy_task_entry, "low", configMINIMAL_STACK_SIZE, NULL, 1U, low_stack, &low_tcb);
	TaskHandle_t high =
			htTaskCreateStatic(dummy_task_entry, "high", configMINIMAL_STACK_SIZE, NULL, 3U, high_stack, &high_tcb);
	TEST_ASSERT_NOT_NULL(low);
	TEST_ASSERT_NOT_NULL(high);

	/* 启动调度器（主机桩 vPortStartFirstTask 会直接返回）：高优先级任务应被选为当前任务。 */
	htStartScheduler();
	TEST_ASSERT_EQUAL(1U, s_start_first_task_calls);
	TEST_ASSERT_EQUAL(htTRUE, htSchedulerIsStarted());
	TEST_ASSERT(pxCurrentTCB == &high_tcb);

	/* 模拟当前正在运行低优先级任务，同时高优先级任务处于就绪态。 */
	pxCurrentTCB = &low_tcb;
	s_yield_count = 0U;

	/* 嵌套挂起两层调度器。 */
	htSuspendScheduler();
	htSuspendScheduler();

	/* 挂起期间：htSchedulerNeedsSwitch() 必须返回 htFALSE，但要记录待补切换。 */
	TEST_ASSERT_EQUAL(htFALSE, htSchedulerNeedsSwitch());

	/* 挂起期间：显式 htTaskSwitchContext() 也必须拒绝切换当前任务。 */
	htTaskSwitchContext();
	TEST_ASSERT(pxCurrentTCB == &low_tcb);

	/* 仅恢复第一层：仍处于挂起态，不得触发补切。 */
	htResumeScheduler();
	TEST_ASSERT_EQUAL(0U, s_yield_count);
	htTaskSwitchContext();
	TEST_ASSERT(pxCurrentTCB == &low_tcb);

	/* 最外层恢复：必须补发一次 htTaskYield()，且恢复后可正常切到高优先级任务。 */
	htResumeScheduler();
	TEST_ASSERT_EQUAL(1U, s_yield_count);
	TEST_ASSERT_EQUAL(htTRUE, htSchedulerNeedsSwitch());
	htTaskSwitchContext();
	TEST_ASSERT(pxCurrentTCB == &high_tcb);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

/**
 * @brief K2：调度器挂起期间 htTaskTickInc() 仅 O(1) 累记 uxPendedTicks、不触碰任务表，
 *        最外层 htResumeScheduler() 按序回放并唤醒到期高优先级任务。
 */
static void test_suspend_scheduler_defers_ticks_and_replays_on_resume(void)
{
	static StackType_t low_stack[configMINIMAL_STACK_SIZE];
	static StackType_t high_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t low_tcb;
	static htTCB_t high_tcb;

	reset_scheduler_fixture();
	TaskHandle_t low =
			htTaskCreateStatic(dummy_task_entry, "low", configMINIMAL_STACK_SIZE, NULL, 1U, low_stack, &low_tcb);
	TaskHandle_t high =
			htTaskCreateStatic(dummy_task_entry, "high", configMINIMAL_STACK_SIZE, NULL, 4U, high_stack, &high_tcb);
	TEST_ASSERT_NOT_NULL(low);
	TEST_ASSERT_NOT_NULL(high);

	htStartScheduler();
	/* 让 high 延时 3 tick，随后切到 low 运行。 */
	pxCurrentTCB = &high_tcb;
	htTaskDelay(3U);
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, high_tcb.uxTaskState);
	htTaskSwitchContext();
	TEST_ASSERT(pxCurrentTCB == &low_tcb);
	s_yield_count = 0U;

	/* 嵌套挂起两层调度器并模拟 4 次 SysTick 中断：xTickCount 与 high 状态均不可变。 */
	htSuspendScheduler();
	htSuspendScheduler();
	for (int i = 0; i < 4; i++) {
		htTaskTickInc();
	}
	TEST_ASSERT_EQUAL(0U, xTickCount);
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, high_tcb.uxTaskState);

	/* 释放内层挂起：仍处于挂起态，节拍尚未回放。 */
	htResumeScheduler();
	TEST_ASSERT_EQUAL(0U, xTickCount);
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, high_tcb.uxTaskState);
	TEST_ASSERT_EQUAL(0U, s_yield_count);

	/* 释放最外层挂起：4 个推迟节拍完整回放，high 唤醒且触发一次补切。 */
	htResumeScheduler();
	TEST_ASSERT_EQUAL(4U, xTickCount);
	TEST_ASSERT_EQUAL(HT_TASK_READY, high_tcb.uxTaskState);
	TEST_ASSERT_EQUAL(1U, s_yield_count);
	htTaskSwitchContext();
	TEST_ASSERT(pxCurrentTCB == &high_tcb);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

/**
 * @brief K1：删除持有互斥量的任务时自动释放孤儿锁并唤醒高优先级等待者，杜绝永久死锁。
 */
static void test_deleting_mutex_owner_releases_mutex_and_wakes_waiter(void)
{
	static StackType_t owner_stack[configMINIMAL_STACK_SIZE];
	static StackType_t waiter_stack[configMINIMAL_STACK_SIZE];
	static StackType_t deleter_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t owner_tcb;
	static htTCB_t waiter_tcb;
	static htTCB_t deleter_tcb;
	static htQUEUE_t m1_buf;
	static htQUEUE_t m2_buf;
	BaseType_t rc;

	reset_scheduler_fixture();
	TaskHandle_t owner =
			htTaskCreateStatic(dummy_task_entry, "owner", configMINIMAL_STACK_SIZE, NULL, 1U, owner_stack, &owner_tcb);
	TaskHandle_t deleter = htTaskCreateStatic(
			dummy_task_entry, "del", configMINIMAL_STACK_SIZE, NULL, 2U, deleter_stack, &deleter_tcb);
	TaskHandle_t waiter =
			htTaskCreateStatic(dummy_task_entry, "wait", configMINIMAL_STACK_SIZE, NULL, 4U, waiter_stack, &waiter_tcb);
	TEST_ASSERT_NOT_NULL(owner);
	TEST_ASSERT_NOT_NULL(deleter);
	TEST_ASSERT_NOT_NULL(waiter);

	SemaphoreHandle_t m1 = htSemaphoreCreateMutexStatic(&m1_buf);
	SemaphoreHandle_t m2 = htSemaphoreCreateRecursiveMutexStatic(&m2_buf);
	TEST_ASSERT_NOT_NULL(m1);
	TEST_ASSERT_NOT_NULL(m2);

	/* owner 同时持有 m1 和递归 m2（深度 2） */
	pxCurrentTCB = &owner_tcb;
	rc = htSemaphoreTakeMutex(m1, 0U);
	TEST_ASSERT_EQUAL(htPASS, rc);
	rc = htSemaphoreTakeRecursive(m2, 0U);
	TEST_ASSERT_EQUAL(htPASS, rc);
	rc = htSemaphoreTakeRecursive(m2, 0U);
	TEST_ASSERT_EQUAL(htPASS, rc);
	TEST_ASSERT(htSemaphoreGetMutexHolder(m1) == owner);
	TEST_ASSERT(htSemaphoreGetMutexHolder(m2) == owner);

	/* 将 waiter(prio 4) 挂在 m1 等待链表上模拟阻塞等待 */
	htListRemove(&(waiter_tcb.xStateListItem));
	htSchedClearReadyPriorityIfEmpty(waiter_tcb.uxPriority);
	htListSetItemValue(&(waiter_tcb.xEventListItem), configMAX_PRIORITIES - waiter_tcb.uxPriority);
	htListInsert(&(m1_buf.xTasksWaitingToReceive), &(waiter_tcb.xEventListItem));
	waiter_tcb.pxWaitingMutex = &m1_buf;
	waiter_tcb.uxTaskState = HT_TASK_BLOCKED;

	/* deleter(prio 2) 删除 owner：m1/m2 自动归还，waiter(prio 4) 被唤醒并请求抢占让出 */
	pxCurrentTCB = &deleter_tcb;
	s_yield_count = 0U;
	htTaskDelete(owner);

	TEST_ASSERT_NULL(htSemaphoreGetMutexHolder(m1));
	TEST_ASSERT_NULL(htSemaphoreGetMutexHolder(m2));
	TEST_ASSERT_EQUAL(1U, htSemaphoreGetCount(m1));
	TEST_ASSERT_EQUAL(1U, htSemaphoreGetCount(m2));
	TEST_ASSERT_EQUAL(HT_TASK_READY, waiter_tcb.uxTaskState);
	TEST_ASSERT_NULL(waiter_tcb.pxWaitingMutex);
	TEST_ASSERT_EQUAL(1U, s_yield_count);

	/* waiter 随后可顺利获得原本被 owner 占用的 m1 和 m2 */
	pxCurrentTCB = &waiter_tcb;
	rc = htSemaphoreTakeMutex(m1, 0U);
	TEST_ASSERT_EQUAL(htPASS, rc);
	rc = htSemaphoreTakeRecursive(m2, 0U);
	TEST_ASSERT_EQUAL(htPASS, rc);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

int main(void)
{
	UnityBegin("test_scheduler.c");
	RUN_TEST(test_os_init_is_idempotent_and_start_requires_task);
	RUN_TEST(test_critical_section_nesting_and_isr_isolation);
	RUN_TEST(test_suspend_scheduler_blocks_switch_and_replays_pending_yield);
	RUN_TEST(test_suspend_scheduler_defers_ticks_and_replays_on_resume);
	RUN_TEST(test_deleting_mutex_owner_releases_mutex_and_wakes_waiter);
	return UnityEnd();
}
