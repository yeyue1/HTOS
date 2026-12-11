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

#include "hteventgroup.h"
#include "htlist.h"
#include "htmem.h"
#include "htos.h"
#include "htqueue.h"
#include "htschedpolicy.h"
#include "htscheduler.h"
#include "htsemaphore.h"
#include "htstreambuf.h"
#include "httask.h"
#include "htutils.h"
#include "htPort.h"
#include "htkernel_internal.h"

static UBaseType_t s_yield_count;
static UBaseType_t s_start_first_task_calls;
static UBaseType_t s_trace_calls;
static void (*s_yield_callback)(void);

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
static UBaseType_t s_overflow_hook_calls;
static TaskHandle_t s_overflow_hook_task;
static char s_overflow_hook_name[16];

void htStackOverflowHook(TaskHandle_t xTask, const char *pcTaskName)
{
	s_overflow_hook_calls++;
	s_overflow_hook_task = xTask;
	size_t i = 0U;
	if (pcTaskName != NULL) {
		while (i < (sizeof(s_overflow_hook_name) - 1U) && pcTaskName[i] != '\0') {
			s_overflow_hook_name[i] = pcTaskName[i];
			i++;
		}
	}
	s_overflow_hook_name[i] = '\0';
}
#endif

/* 捕获 htTaskYield() 与 vPortStartFirstTask()，避免主机侧触碰 Cortex-M 异常。 */
void htHostTestYieldHook(void)
{
	s_yield_count++;
	if (s_yield_callback != NULL) {
		void (*cb)(void) = s_yield_callback;
		s_yield_callback = NULL;
		cb();
	}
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
	s_yield_callback = NULL;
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

static htTCB_t *s_eg_owner_tcb;
static htTCB_t *s_eg_high_tcb;
static SemaphoreHandle_t s_eg_mutex;
static EventGroupHandle_t s_eg_group;
static UBaseType_t s_eg_inherited_prio;
static EventBits_t s_eg_partial_bits_result;
static htTaskStatus_t s_eg_state_after_partial;
static UBaseType_t s_eg_prio_after_set;

static void prv_eg_pi_observe_while_high_blocked(void)
{
	/* 此刻 H 已阻塞在 s_eg_mutex 上并触发真实优先级继承，L 应已提升到 prio 5。 */
	s_eg_inherited_prio = s_eg_owner_tcb->uxPriority;

	/* 仅置位 bit0 (0x01)：若 L 的事件掩码/WAIT_ALL 位未被破坏，则不应唤醒 L。 */
	s_eg_partial_bits_result = htEventGroupSetBits(s_eg_group, 0x01U);
	s_eg_state_after_partial = (htTaskStatus_t)s_eg_owner_tcb->uxTaskState;

	/* 再置位 bit2 (0x04)：凑齐 0x05，L 应被唤醒且事件位被 ClearOnExit 清零。 */
	(void)htEventGroupSetBits(s_eg_group, 0x04U);

	/* 唤醒间隙（L 尚未恢复运行读取快照）改 L 基优先级为 2，验证生效优先级保持 5 且快照仍受 IN_USE 保护。 */
	htTaskPrioritySet((TaskHandle_t)s_eg_owner_tcb, 2U);
	s_eg_prio_after_set = s_eg_owner_tcb->uxPriority;

	/* 推进 5 tick 令 H 超时退出 htSemaphoreTakeMutex()，并触发超时回退验证回退路径同样不覆写快照。 */
	xTickCount += 5U;
}

static void prv_eg_pi_yield_step(void)
{
	/* L 正持锁 s_eg_mutex 且阻塞于 s_eg_group(WAIT_ALL=0x05 | CLEAR_ON_EXIT)。
	   切到高优任务 H 竞争 s_eg_mutex（有限超时 5 tick），在 H 阻塞让出时完成观测与事件唤醒。 */
	s_yield_callback = prv_eg_pi_observe_while_high_blocked;
	pxCurrentTCB = s_eg_high_tcb;
	(void)htSemaphoreTakeMutex(s_eg_mutex, 5U);

	/* 切回 L 完成 htEventGroupWaitBits() 收尾。 */
	pxCurrentTCB = s_eg_owner_tcb;
}

/**
 * @brief 集成回归：任务持互斥锁并阻塞于事件组时触发优先级继承与动态改优先级，绝不破坏事件掩码或唤醒快照。
 */
static void test_mutex_pi_does_not_corrupt_event_group_wait_bits(void)
{
	static StackType_t low_stack[configMINIMAL_STACK_SIZE];
	static StackType_t high_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t low_tcb;
	static htTCB_t high_tcb;
	static htQUEUE_t mutex_buf;
	static htEventGroup_t eg_buf;

	reset_scheduler_fixture();
	TaskHandle_t low =
			htTaskCreateStatic(dummy_task_entry, "egL", configMINIMAL_STACK_SIZE, NULL, 1U, low_stack, &low_tcb);
	TaskHandle_t high =
			htTaskCreateStatic(dummy_task_entry, "egH", configMINIMAL_STACK_SIZE, NULL, 5U, high_stack, &high_tcb);
	TEST_ASSERT_NOT_NULL(low);
	TEST_ASSERT_NOT_NULL(high);

	SemaphoreHandle_t m = htSemaphoreCreateMutexStatic(&mutex_buf);
	EventGroupHandle_t eg = htEventGroupCreateStatic(&eg_buf);
	TEST_ASSERT_NOT_NULL(m);
	TEST_ASSERT_NOT_NULL(eg);

	pxCurrentTCB = &low_tcb;
	TEST_ASSERT_EQUAL(htPASS, htSemaphoreTakeMutex(m, 0U));

	s_eg_owner_tcb = &low_tcb;
	s_eg_high_tcb = &high_tcb;
	s_eg_mutex = m;
	s_eg_group = eg;
	s_eg_inherited_prio = 0U;
	s_eg_partial_bits_result = 0U;
	s_eg_state_after_partial = HT_TASK_INVALID;
	s_eg_prio_after_set = 0U;
	s_yield_callback = prv_eg_pi_yield_step;

	const EventBits_t matched = htEventGroupWaitBits(eg, 0x05U, htTRUE, htTRUE, htBLOCKED_INDEFINITELY);
	TEST_ASSERT_EQUAL(5U, s_eg_inherited_prio);
	TEST_ASSERT_EQUAL(0x01U, s_eg_partial_bits_result);
	TEST_ASSERT_EQUAL(HT_TASK_BLOCKED, s_eg_state_after_partial);
	TEST_ASSERT_EQUAL(5U, s_eg_prio_after_set);
	TEST_ASSERT_EQUAL(0x05U, matched);
	TEST_ASSERT_EQUAL(0U, htEventGroupGetBits(eg));
	/* 离开 WaitBits 后，xEventListItem.xItemValue 必须清除 IN_USE 位并恢复为优先级排序值。 */
	TEST_ASSERT_EQUAL(
			(TickType_t)(configMAX_PRIORITIES - low_tcb.uxPriority), htListGetItemValue(&(low_tcb.xEventListItem)));

	TEST_ASSERT_EQUAL(htPASS, htSemaphoreGiveMutex(m));
	TEST_ASSERT_EQUAL(2U, low_tcb.uxPriority);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

/**
 * @brief 集成回归：阻塞在流缓冲区的任务被外部挂起或删除后，等待槽必须自动清空，后续写入无悬空解引用或错醒。
 */
static void test_stream_waiter_suspend_and_delete_clears_wait_slot(void)
{
	static StackType_t rx_stack[configMINIMAL_STACK_SIZE];
	static StackType_t tx_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t rx_tcb;
	static htTCB_t tx_tcb;
	static uint8_t sb_storage[16];
	static htStreamBuffer_t sb_buf;

	reset_scheduler_fixture();
	htMemInit();
	TaskHandle_t rx_task =
			htTaskCreateStatic(dummy_task_entry, "sbRx", configMINIMAL_STACK_SIZE, NULL, 3U, rx_stack, &rx_tcb);
	TaskHandle_t tx_task =
			htTaskCreateStatic(dummy_task_entry, "sbTx", configMINIMAL_STACK_SIZE, NULL, 2U, tx_stack, &tx_tcb);
	TEST_ASSERT_NOT_NULL(rx_task);
	TEST_ASSERT_NOT_NULL(tx_task);

	StreamBufferHandle_t sb = htStreamBufferCreateStatic(sizeof(sb_storage), 1U, sb_storage, &sb_buf);
	TEST_ASSERT_NOT_NULL(sb);

	/* 场景 1：rx_task 阻塞在流缓冲等待读，外部挂起它后等待槽自动清零，生产者写入不得将其拉回就绪态。 */
	htListRemove(&(rx_tcb.xStateListItem));
	htSchedClearReadyPriorityIfEmpty(rx_tcb.uxPriority);
	rx_tcb.uxTaskState = HT_TASK_BLOCKED;
	sb_buf.pxTaskWaitingToReceive = &rx_tcb;
	rx_tcb.ppxStreamWaitSlot = &(sb_buf.pxTaskWaitingToReceive);

	pxCurrentTCB = &tx_tcb;
	htTaskSuspend(rx_task);
	TEST_ASSERT_NULL(sb_buf.pxTaskWaitingToReceive);
	TEST_ASSERT_NULL(rx_tcb.ppxStreamWaitSlot);
	TEST_ASSERT_EQUAL(HT_TASK_SUSPENDED, rx_tcb.uxTaskState);

	TEST_ASSERT_EQUAL(4U, htStreamBufferSend(sb, "ping", 4U, 0U));
	TEST_ASSERT_EQUAL(HT_TASK_SUSPENDED, rx_tcb.uxTaskState);

	/* 排空缓冲区准备场景 2 */
	uint8_t drain[8] = {0};
	TEST_ASSERT_EQUAL(4U, htStreamBufferReceive(sb, drain, sizeof(drain), 0U));

	/* 场景 2：动态任务阻塞在流缓冲等待读，被外部 htTaskDelete() 删除释放内存后，生产者写入必须安全无 UAF。 */
	TaskHandle_t dyn_rx = NULL;
	TEST_ASSERT_EQUAL(htPASS, htTaskCreate(dummy_task_entry, "dynRx", configMINIMAL_STACK_SIZE, NULL, 4U, &dyn_rx));
	TEST_ASSERT_NOT_NULL(dyn_rx);
	htTCB_t *dyn_tcb = (htTCB_t *)dyn_rx;
	htListRemove(&(dyn_tcb->xStateListItem));
	htSchedClearReadyPriorityIfEmpty(dyn_tcb->uxPriority);
	dyn_tcb->uxTaskState = HT_TASK_BLOCKED;
	sb_buf.pxTaskWaitingToReceive = dyn_tcb;
	dyn_tcb->ppxStreamWaitSlot = &(sb_buf.pxTaskWaitingToReceive);

	pxCurrentTCB = &tx_tcb;
	htTaskDelete(dyn_rx);
	TEST_ASSERT_NULL(sb_buf.pxTaskWaitingToReceive);

	s_yield_count = 0U;
	TEST_ASSERT_EQUAL(4U, htStreamBufferSend(sb, "safe", 4U, 0U));
	TEST_ASSERT_EQUAL(0U, s_yield_count);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

/**
 * @brief 集成回归：任务自删除 htTaskDelete(NULL) 释放孤儿锁，且删除延时表头任务立即刷新 xNextTaskUnblockTime。
 */
static void test_self_delete_releases_mutex_and_delete_delayed_head_refreshes_unblock(void)
{
	static StackType_t owner_stack[configMINIMAL_STACK_SIZE];
	static StackType_t waiter_stack[configMINIMAL_STACK_SIZE];
	static StackType_t d1_stack[configMINIMAL_STACK_SIZE];
	static StackType_t d2_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t owner_tcb;
	static htTCB_t waiter_tcb;
	static htTCB_t d1_tcb;
	static htTCB_t d2_tcb;
	static htQUEUE_t m_buf;

	reset_scheduler_fixture();
	TaskHandle_t owner =
			htTaskCreateStatic(dummy_task_entry, "self", configMINIMAL_STACK_SIZE, NULL, 2U, owner_stack, &owner_tcb);
	TaskHandle_t waiter =
			htTaskCreateStatic(dummy_task_entry, "w", configMINIMAL_STACK_SIZE, NULL, 4U, waiter_stack, &waiter_tcb);
	TaskHandle_t d1 = htTaskCreateStatic(dummy_task_entry, "d1", configMINIMAL_STACK_SIZE, NULL, 1U, d1_stack, &d1_tcb);
	TaskHandle_t d2 = htTaskCreateStatic(dummy_task_entry, "d2", configMINIMAL_STACK_SIZE, NULL, 1U, d2_stack, &d2_tcb);
	TEST_ASSERT_NOT_NULL(owner);
	TEST_ASSERT_NOT_NULL(waiter);
	TEST_ASSERT_NOT_NULL(d1);
	TEST_ASSERT_NOT_NULL(d2);

	htStartScheduler();
	SemaphoreHandle_t m = htSemaphoreCreateMutexStatic(&m_buf);
	TEST_ASSERT_NOT_NULL(m);

	/* d1 延时 5 tick（表头），d2 延时 20 tick（次项）。 */
	xTickCount = 100U;
	pxCurrentTCB = &d1_tcb;
	htTaskDelay(5U);
	pxCurrentTCB = &d2_tcb;
	htTaskDelay(20U);
	TEST_ASSERT_EQUAL(105U, xNextTaskUnblockTime);

	/* 外部删除延时表头 d1：xNextTaskUnblockTime 必须立即推进至 120。 */
	pxCurrentTCB = &owner_tcb;
	htTaskDelete(d1);
	TEST_ASSERT_EQUAL(120U, xNextTaskUnblockTime);

	/* owner 持锁 m，waiter 阻塞等待 m；owner 调用 htTaskDelete(NULL) 自删除后 m 必须释放并唤醒 waiter。 */
	TEST_ASSERT_EQUAL(htPASS, htSemaphoreTakeMutex(m, 0U));
	htListRemove(&(waiter_tcb.xStateListItem));
	htSchedClearReadyPriorityIfEmpty(waiter_tcb.uxPriority);
	htListSetItemValue(&(waiter_tcb.xEventListItem), configMAX_PRIORITIES - waiter_tcb.uxPriority);
	htListInsert(&(m_buf.xTasksWaitingToReceive), &(waiter_tcb.xEventListItem));
	waiter_tcb.pxWaitingMutex = &m_buf;
	waiter_tcb.uxTaskState = HT_TASK_BLOCKED;

	s_yield_count = 0U;
	htTaskDelete(NULL);
	TEST_ASSERT_NULL(htSemaphoreGetMutexHolder(m));
	TEST_ASSERT_EQUAL(1U, htSemaphoreGetCount(m));
	TEST_ASSERT_EQUAL(HT_TASK_READY, waiter_tcb.uxTaskState);
	TEST_ASSERT_NULL(waiter_tcb.pxWaitingMutex);
	TEST_ASSERT_EQUAL(1U, s_yield_count);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

static void test_scheduler_init_paints_isr_stack_and_detects_msp_overflow(void)
{
	static StackType_t t_stack[configMINIMAL_STACK_SIZE];
	static htTCB_t t_tcb;

	reset_scheduler_fixture();
#if (configCHECK_FOR_STACK_OVERFLOW > 0)
	s_overflow_hook_calls = 0U;
	s_overflow_hook_task = (TaskHandle_t)&t_tcb;
	s_overflow_hook_name[0] = '\0';
#endif
	htHostIsrStackWords = 0U;

	TaskHandle_t h = htTaskCreateStatic(dummy_task_entry, "t1", configMINIMAL_STACK_SIZE, NULL, 2U, t_stack, &t_tcb);
	TEST_ASSERT_NOT_NULL(h);
	htStartScheduler();

	TEST_ASSERT_EQUAL(configISR_STACK_SIZE_WORDS, htGetISRStackHighWaterMark());
#if (configCHECK_FOR_STACK_OVERFLOW > 0)
	TEST_ASSERT_EQUAL(0U, s_overflow_hook_calls);

	/* 模拟中断嵌套写穿 MSP 栈底哨兵：下一次上下文切换必须捕获并报告 "ISR_MSP"。 */
	htHostIsrStack[0] = 0xBAD0BEEFUL;
	htTaskSwitchContext();
	TEST_ASSERT_EQUAL(1U, s_overflow_hook_calls);
	TEST_ASSERT_NULL(s_overflow_hook_task);
	TEST_ASSERT_EQUAL(0, strcmp(s_overflow_hook_name, "ISR_MSP"));
	htPortInitISRStack();
#endif
}

int main(void)
{
	UnityBegin("test_scheduler.c");
	RUN_TEST(test_os_init_is_idempotent_and_start_requires_task);
	RUN_TEST(test_critical_section_nesting_and_isr_isolation);
	RUN_TEST(test_suspend_scheduler_blocks_switch_and_replays_pending_yield);
	RUN_TEST(test_suspend_scheduler_defers_ticks_and_replays_on_resume);
	RUN_TEST(test_deleting_mutex_owner_releases_mutex_and_wakes_waiter);
	RUN_TEST(test_mutex_pi_does_not_corrupt_event_group_wait_bits);
	RUN_TEST(test_stream_waiter_suspend_and_delete_clears_wait_slot);
	RUN_TEST(test_self_delete_releases_mutex_and_delete_delayed_head_refreshes_unblock);
	RUN_TEST(test_scheduler_init_paints_isr_stack_and_detects_msp_overflow);
	return UnityEnd();
}
