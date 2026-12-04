/**
 * @file test_tickless.c
 * @brief Tickless Idle 预期空闲计算、睡眠确认、步进补偿与 32 位回绕的主机侧单元测试。
 */

#include "unity.h"

#include <stdint.h>
#include <string.h>

#include "core_cm3.h"
#include "htkernel_internal.h"
#include "htlist.h"
#include "htos.h"
#include "htscheduler.h"
#include "httask.h"
#include "htutils.h"

void htHostTestYieldHook(void) {}
void vPortStartFirstTask(void) {}
void htTrace(const char *pcMessage)
{
	(void)pcMessage;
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

static uint32_t s_pre_sleep_calls;
static uint32_t s_post_sleep_calls;
static TickType_t s_last_completed_ticks;
static TickType_t s_override_pre_sleep_ticks;
static uint8_t s_use_override_pre_sleep;

void htPreSleepProcessing(TickType_t *pxExpectedIdleTime)
{
	s_pre_sleep_calls++;
	if ((s_use_override_pre_sleep != 0U) && (pxExpectedIdleTime != NULL)) {
		*pxExpectedIdleTime = s_override_pre_sleep_ticks;
	}
}

void htPostSleepProcessing(TickType_t xCompletedTicks)
{
	s_post_sleep_calls++;
	s_last_completed_ticks = xCompletedTicks;
}

static StackType_t s_stack_worker[128];
static htTCB_t s_tcb_worker;
static StackType_t s_stack_extra_idle[128];
static htTCB_t s_tcb_extra_idle;

static void prv_dummy_task(void *arg)
{
	(void)arg;
	for (;;) {
	}
}

static void prv_setup_idle_baseline(void)
{
	memset(&htHostDwt, 0, sizeof(htHostDwt));
	memset(&htHostCoreDebug, 0, sizeof(htHostCoreDebug));
	memset(&htHostSysTick, 0, sizeof(htHostSysTick));

	s_pre_sleep_calls = 0U;
	s_post_sleep_calls = 0U;
	s_last_completed_ticks = 0U;
	s_override_pre_sleep_ticks = 0U;
	s_use_override_pre_sleep = 0U;

	pxCurrentTCB = NULL;
	uxCurrentNumberOfTasks = 0U;
	xTickCount = 0U;

	{
		extern int gOSInitialized;
		extern int gOSRunning;
		gOSInitialized = 0;
		gOSRunning = 0;
	}
	TEST_ASSERT_EQUAL(0, htOSInit());
	TEST_ASSERT_EQUAL(htPASS, htprvCreateIdleTask());

	/* 把当前运行任务切到空闲任务并启动调度器（主机桩 vPortStartFirstTask 会直接返回），使状态处于 RUNNING。 */
	pxCurrentTCB = (htTCB_t *)htTaskGetIdleHandle();
	TEST_ASSERT_NOT_NULL(pxCurrentTCB);
	htStartScheduler();
	pxCurrentTCB->uxTaskState = HT_TASK_RUNNING;
}

static void test_expected_idle_time_and_confirm_status(void)
{
	prv_setup_idle_baseline();

	/* 无任何延时任务且只有空闲任务就绪 -> htBLOCKED_INDEFINITELY & NO_TASKS_WAITING_TIMEOUT */
	TEST_ASSERT(htTaskGetExpectedIdleTime() == htBLOCKED_INDEFINITELY);
	TEST_ASSERT_EQUAL(HT_SLEEP_NO_TASKS_WAITING_TIMEOUT, htTaskConfirmSleepModeStatus());

	/* 加入一个高优先级就绪任务 -> 立刻中止睡眠（返回 0 和 HT_SLEEP_ABORT） */
	TaskHandle_t worker =
			htTaskCreateStatic(prv_dummy_task, "worker", 128U, NULL, HT_NORMAL_TASK, s_stack_worker, &s_tcb_worker);
	TEST_ASSERT_NOT_NULL(worker);
	TEST_ASSERT(htTaskGetExpectedIdleTime() == 0U);
	TEST_ASSERT_EQUAL(HT_SLEEP_ABORT, htTaskConfirmSleepModeStatus());

	/* 让高优先级任务阻塞 50 ticks -> 预期休眠时间精确为 50 */
	pxCurrentTCB = (htTCB_t *)worker;
	htTaskDelay(50U);
	pxCurrentTCB = (htTCB_t *)htTaskGetIdleHandle();

	TEST_ASSERT(htTaskGetExpectedIdleTime() == 50U);
	TEST_ASSERT_EQUAL(HT_SLEEP_STANDARD, htTaskConfirmSleepModeStatus());

	/* 空闲同级多了第二个就绪任务 -> 需要轮转，不得入睡 */
	TaskHandle_t idle2 = htTaskCreateStatic(
			prv_dummy_task, "idle2", 128U, NULL, HT_IDLE_TASK, s_stack_extra_idle, &s_tcb_extra_idle);
	TEST_ASSERT_NOT_NULL(idle2);
	TEST_ASSERT(htTaskGetExpectedIdleTime() == 0U);
	TEST_ASSERT_EQUAL(HT_SLEEP_ABORT, htTaskConfirmSleepModeStatus());
}

static void test_expected_idle_time_clamps_before_wraparound(void)
{
	prv_setup_idle_baseline();

	TaskHandle_t worker =
			htTaskCreateStatic(prv_dummy_task, "wrapW", 128U, NULL, HT_NORMAL_TASK, s_stack_worker, &s_tcb_worker);
	TEST_ASSERT_NOT_NULL(worker);

	/* 设置 tick 接近 32 位上限，延时 20 ticks 将落入溢出链表（wake = 14）。 */
	xTickCount = 0xFFFFFFFAUL;
	pxCurrentTCB = (htTCB_t *)worker;
	htTaskDelay(20U);
	pxCurrentTCB = (htTCB_t *)htTaskGetIdleHandle();

	TEST_ASSERT(htListGetCurrentNumberOfItems(pxDelayedTaskList) == 0U);
	TEST_ASSERT(htListGetCurrentNumberOfItems(pxOverflowDelayedTaskList) == 1U);

	/* 尽管当前延时链表为空，因为溢出链表有人等，最多只能睡到 0xFFFFFFFF（5 ticks）。 */
	TEST_ASSERT(htTaskGetExpectedIdleTime() == 5U);

	/* 刚好停在 0xFFFFFFFF 时不再进入 Tickless，留给下一次 SysTick 完成链表交换。 */
	xTickCount = 0xFFFFFFFFUL;
	TEST_ASSERT(htTaskGetExpectedIdleTime() == 0U);
}

static void test_step_tick_partial_full_clamping_and_wraparound(void)
{
	prv_setup_idle_baseline();

	const uint32_t sleep_before = htTicklessGetSleepCount();
	const uint32_t sup_before = htTicklessGetSuppressedTicks();

	TaskHandle_t worker =
			htTaskCreateStatic(prv_dummy_task, "stepW", 128U, NULL, HT_HIGH_TASK, s_stack_worker, &s_tcb_worker);
	TEST_ASSERT_NOT_NULL(worker);

	/* 先建立一次运行统计采样基准。 */
	htRunTimeSample();

	pxCurrentTCB = (htTCB_t *)worker;
	htTaskDelay(30U);
	pxCurrentTCB = (htTCB_t *)htTaskGetIdleHandle();
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, htTaskGetState(worker));

	/* 挂起调度器模拟 Tickless 睡眠期间被提前唤醒（只睡了 10 ticks）。 */
	htSuspendScheduler();
	htTaskStepTick(10U);
	TEST_ASSERT(xTickCount == 10U);
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, htTaskGetState(worker));
	TEST_ASSERT_EQUAL(htFALSE, htSchedulerHasPendingYield());

	/* 再睡 50 ticks（故意大于剩余 20），应被安全夹紧到 20，同时唤醒高优先级任务并置 xYieldPending。 */
	htTaskStepTick(50U);
	TEST_ASSERT(xTickCount == 30U);
	TEST_ASSERT_EQUAL(HT_TASK_READY, htTaskGetState(worker));
	TEST_ASSERT_EQUAL(htTRUE, htSchedulerHasPendingYield());
	htResumeScheduler();

	TEST_ASSERT(htTicklessGetSleepCount() == (sleep_before + 2U));
	TEST_ASSERT(htTicklessGetSuppressedTicks() == (sup_before + 30U));
	TEST_ASSERT(htGetIdleRunTimePercent() == 100U);

	/* 验证跨越 0xFFFFFFFF 回绕边界时的步进与溢出链表唤醒。 */
	xTickCount = 0xFFFFFFFAUL;
	pxCurrentTCB = (htTCB_t *)worker;
	htTaskDelay(20U); /* wake = 14 on overflow list */
	pxCurrentTCB = (htTCB_t *)htTaskGetIdleHandle();
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, htTaskGetState(worker));

	htSuspendScheduler();
	htTaskStepTick(20U);
	TEST_ASSERT(xTickCount == 14U);
	TEST_ASSERT_EQUAL(HT_TASK_READY, htTaskGetState(worker));
	htResumeScheduler();

	/* 验证睡眠钩子在主机侧的默认弱符号替换链路可正常接入。 */
	TickType_t exp = 15U;
	s_use_override_pre_sleep = 1U;
	s_override_pre_sleep_ticks = 8U;
	htPreSleepProcessing(&exp);
	htPostSleepProcessing(exp);
	TEST_ASSERT(s_pre_sleep_calls == 1U);
	TEST_ASSERT(s_post_sleep_calls == 1U);
	TEST_ASSERT(s_last_completed_ticks == 8U);
}

int main(void)
{
	UnityBegin(__FILE__);
	RUN_TEST(test_expected_idle_time_and_confirm_status);
	RUN_TEST(test_expected_idle_time_clamps_before_wraparound);
	RUN_TEST(test_step_tick_partial_full_clamping_and_wraparound);
	return UnityEnd();
}
