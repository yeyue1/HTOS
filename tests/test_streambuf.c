/**
 * @file tests/test_streambuf.c
 * @brief SPSC 流缓冲区与变长消息缓冲区（kernel/htstreambuf.c）的主机侧单元测试。
 */
#include "unity.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "htkernel_internal.h"
#include "htlist.h"
#include "htschedpolicy.h"
#include "htscheduler.h"
#include "htstreambuf.h"
#include "httask.h"

htTCB_t *pxCurrentTCB = NULL;
TickType_t xTickCount = 0U;
htList_t pxReadyTasksLists[configMAX_PRIORITIES];
static htList_t s_delayed_list;
static htList_t s_overflow_delayed_list;
htList_t *pxDelayedTaskList = &s_delayed_list;
htList_t *pxOverflowDelayedTaskList = &s_overflow_delayed_list;
TickType_t xNextTaskUnblockTime = htBLOCKED_INDEFINITELY;
volatile UBaseType_t uxCriticalNesting = 0U;

static UBaseType_t s_isr_critical_nesting = 0U;
static size_t s_alloc_count = 0U;
static size_t s_free_count = 0U;
static UBaseType_t s_yield_count = 0U;
static TickType_t s_yield_tick_advance = 0U;

typedef enum {
	YIELD_ACTION_NONE = 0,
	YIELD_ACTION_SEND_BYTES,
	YIELD_ACTION_DRAIN_BYTES,
	YIELD_ACTION_SEND_MSG
} YieldAction_t;

static YieldAction_t s_yield_action = YIELD_ACTION_NONE;
static StreamBufferHandle_t s_yield_sb = NULL;
static const uint8_t *s_yield_tx = NULL;
static size_t s_yield_len = 0U;

void *htPortMalloc(size_t size)
{
	s_alloc_count++;
	return malloc(size);
}

void htPortFree(void *ptr)
{
	if (ptr != NULL) {
		s_free_count++;
		free(ptr);
	}
}

void htEnterCritical(void)
{
	uxCriticalNesting++;
}

void htExitCritical(void)
{
	if (uxCriticalNesting > 0U) {
		uxCriticalNesting--;
	}
}

UBaseType_t htEnterCriticalFromISR(void)
{
	const UBaseType_t uxPrev = s_isr_critical_nesting;
	s_isr_critical_nesting++;
	return uxPrev;
}

void htExitCriticalFromISR(UBaseType_t uxSavedStatus)
{
	s_isr_critical_nesting = uxSavedStatus;
}

void htSchedRecordReadyPriority(UBaseType_t uxPriority)
{
	(void)uxPriority;
}

void htSchedClearReadyPriorityIfEmpty(UBaseType_t uxPriority)
{
	(void)uxPriority;
}

void htSchedNotifyTaskEnqueued(htTCB_t *pxTask)
{
	(void)pxTask;
}

void htTaskYield(void)
{
	s_yield_count++;
	if (s_yield_tick_advance > 0U) {
		xTickCount += s_yield_tick_advance;
	}

	const YieldAction_t action = s_yield_action;
	s_yield_action = YIELD_ACTION_NONE;
	if (action == YIELD_ACTION_SEND_BYTES && s_yield_sb != NULL && s_yield_tx != NULL) {
		(void)htStreamBufferSend(s_yield_sb, s_yield_tx, s_yield_len, 0U);
	} else if (action == YIELD_ACTION_DRAIN_BYTES && s_yield_sb != NULL) {
		uint8_t sink[16];
		(void)htStreamBufferReceive(s_yield_sb, sink, s_yield_len, 0U);
	} else if (action == YIELD_ACTION_SEND_MSG && s_yield_sb != NULL && s_yield_tx != NULL) {
		(void)htMessageBufferSend(s_yield_sb, s_yield_tx, s_yield_len, 0U);
	}
}

static void init_task(htTCB_t *pxTCB, UBaseType_t uxPriority)
{
	memset(pxTCB, 0, sizeof(*pxTCB));
	htListItemInit(&(pxTCB->xStateListItem));
	htListItemInit(&(pxTCB->xEventListItem));
	htListSetItemOwner(&(pxTCB->xStateListItem), pxTCB);
	htListSetItemOwner(&(pxTCB->xEventListItem), pxTCB);
	pxTCB->uxPriority = uxPriority;
	pxTCB->uxBasePriority = uxPriority;
	pxTCB->uxTaskState = HT_TASK_READY;
	htListInsertEnd(&(pxReadyTasksLists[uxPriority]), &(pxTCB->xStateListItem));
}

static void reset_env(void)
{
	for (UBaseType_t i = 0U; i < configMAX_PRIORITIES; i++) {
		htListInit(&(pxReadyTasksLists[i]));
	}
	htListInit(&s_delayed_list);
	htListInit(&s_overflow_delayed_list);
	pxCurrentTCB = NULL;
	xTickCount = 0U;
	xNextTaskUnblockTime = htBLOCKED_INDEFINITELY;
	uxCriticalNesting = 0U;
	s_isr_critical_nesting = 0U;
	s_alloc_count = 0U;
	s_free_count = 0U;
	s_yield_count = 0U;
	s_yield_tick_advance = 0U;
	s_yield_action = YIELD_ACTION_NONE;
	s_yield_sb = NULL;
	s_yield_tx = NULL;
	s_yield_len = 0U;
}

static void test_stream_create_validation_and_static_allocation(void)
{
	reset_env();
	uint8_t storage[8];
	htStreamBuffer_t static_sb;

	TEST_ASSERT_NULL(htStreamBufferCreate(0U, 1U));
	TEST_ASSERT_NULL(htStreamBufferCreate(8U, 9U));
	TEST_ASSERT_NULL(htStreamBufferCreateStatic(0U, 1U, storage, &static_sb));
	TEST_ASSERT_NULL(htStreamBufferCreateStatic(8U, 9U, storage, &static_sb));
	TEST_ASSERT_NULL(htStreamBufferCreateStatic(8U, 1U, NULL, &static_sb));
	TEST_ASSERT_NULL(htStreamBufferCreateStatic(8U, 1U, storage, NULL));

	StreamBufferHandle_t sb = htStreamBufferCreateStatic(sizeof(storage), 0U, storage, &static_sb);
	TEST_ASSERT_NOT_NULL(sb);
	TEST_ASSERT_EQUAL(0U, s_alloc_count);
	TEST_ASSERT_EQUAL(htTRUE, htStreamBufferIsEmpty(sb));
	TEST_ASSERT_EQUAL(htFALSE, htStreamBufferIsFull(sb));
	TEST_ASSERT_EQUAL(8U, htStreamBufferSpacesAvailable(sb));

	htStreamBufferDelete(sb);
	TEST_ASSERT_EQUAL(0U, s_free_count);
}

static void test_stream_ring_wraparound_and_partial_transfer(void)
{
	reset_env();
	StreamBufferHandle_t sb = htStreamBufferCreate(10U, 1U);
	TEST_ASSERT_NOT_NULL(sb);

	const uint8_t first[7] = {'a', 'b', 'c', 'd', 'e', 'f', 'g'};
	uint8_t rx[12] = {0};

	size_t xfer = htStreamBufferSend(sb, first, 7U, 0U);
	TEST_ASSERT_EQUAL(7U, xfer);
	TEST_ASSERT_EQUAL(7U, htStreamBufferBytesAvailable(sb));
	TEST_ASSERT_EQUAL(3U, htStreamBufferSpacesAvailable(sb));

	/* 读走前 5 字节使 tail 前移，再写入 7 字节迫使 head 跨尾回绕。 */
	xfer = htStreamBufferReceive(sb, rx, 5U, 0U);
	TEST_ASSERT_EQUAL(5U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "abcde", 5U));

	const uint8_t second[8] = {'1', '2', '3', '4', '5', '6', '7', '8'};
	xfer = htStreamBufferSend(sb, second, 7U, 0U);
	TEST_ASSERT_EQUAL(7U, xfer);
	TEST_ASSERT_EQUAL(htFALSE, htStreamBufferIsFull(sb));
	TEST_ASSERT_EQUAL(9U, htStreamBufferBytesAvailable(sb));
	TEST_ASSERT_EQUAL(1U, htStreamBufferSpacesAvailable(sb));

	/* 仅剩 1 字节空间时请求写 3 字节：仅写入可用 1 字节打满缓冲。 */
	xfer = htStreamBufferSend(sb, &second[7], 3U, 0U);
	TEST_ASSERT_EQUAL(1U, xfer);
	TEST_ASSERT_EQUAL(htTRUE, htStreamBufferIsFull(sb));
	xfer = htStreamBufferSend(sb, "X", 1U, 0U);
	TEST_ASSERT_EQUAL(0U, xfer);

	memset(rx, 0, sizeof(rx));
	xfer = htStreamBufferReceive(sb, rx, sizeof(rx), 0U);
	TEST_ASSERT_EQUAL(10U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "fg12345678", 10U));
	TEST_ASSERT_EQUAL(htTRUE, htStreamBufferIsEmpty(sb));

	htStreamBufferDelete(sb);
	TEST_ASSERT_EQUAL(s_alloc_count, s_free_count);
}

static void test_stream_trigger_level_blocking_timeout_and_reset(void)
{
	reset_env();
	htTCB_t consumer;
	init_task(&consumer, 2U);
	pxCurrentTCB = &consumer;

	StreamBufferHandle_t sb = htStreamBufferCreate(16U, 4U);
	TEST_ASSERT_NOT_NULL(sb);
	TEST_ASSERT_EQUAL(htFAIL, htStreamBufferSetTriggerLevel(sb, 0U));
	TEST_ASSERT_EQUAL(htFAIL, htStreamBufferSetTriggerLevel(sb, 17U));
	TEST_ASSERT_EQUAL(htPASS, htStreamBufferSetTriggerLevel(sb, 5U));

	/* 先写入 2 字节（低于触发水位 5）：阻塞等待期间若达到 5 字节则唤醒读取。 */
	const uint8_t hdr[2] = {'H', 'I'};
	const uint8_t tail[3] = {'!', '?', '#'};
	TEST_ASSERT_EQUAL(2U, htStreamBufferSend(sb, hdr, sizeof(hdr), 0U));

	/* 未达水位前如果配置为不等待，仍可直接读走零星字节 */
	uint8_t out[8] = {0};
	TEST_ASSERT_EQUAL(2U, htStreamBufferReceive(sb, out, sizeof(out), 0U));
	TEST_ASSERT_EQUAL(0, memcmp(out, "HI", 2U));

	/* 重新塞 2 字节后带超时阻塞，yield 时补充 3 字节触发水位 5 */
	TEST_ASSERT_EQUAL(2U, htStreamBufferSend(sb, hdr, sizeof(hdr), 0U));
	s_yield_action = YIELD_ACTION_SEND_BYTES;
	s_yield_sb = sb;
	s_yield_tx = tail;
	s_yield_len = sizeof(tail);
	s_yield_tick_advance = 2U;

	memset(out, 0, sizeof(out));
	TEST_ASSERT_EQUAL(5U, htStreamBufferReceive(sb, out, sizeof(out), 10U));
	TEST_ASSERT_EQUAL(0, memcmp(out, "HI!?#", 5U));
	TEST_ASSERT_EQUAL(1U, s_yield_count);

	/* 超时但缓冲区仍有小于 trigger level 的零星字节时，退出前尽量返回可用字节。 */
	TEST_ASSERT_EQUAL(2U, htStreamBufferSend(sb, hdr, sizeof(hdr), 0U));
	s_yield_action = YIELD_ACTION_NONE;
	s_yield_tick_advance = 5U;
	memset(out, 0, sizeof(out));
	TEST_ASSERT_EQUAL(2U, htStreamBufferReceive(sb, out, sizeof(out), 5U));
	TEST_ASSERT_EQUAL(0, memcmp(out, "HI", 2U));

	/* 发送端满缓冲阻塞等待，yield 排空后完成写入。 */
	uint8_t full_buf[16];
	memset(full_buf, 'A', sizeof(full_buf));
	TEST_ASSERT_EQUAL(16U, htStreamBufferSend(sb, full_buf, sizeof(full_buf), 0U));
	s_yield_action = YIELD_ACTION_DRAIN_BYTES;
	s_yield_sb = sb;
	s_yield_len = 4U;
	s_yield_tick_advance = 1U;
	const uint8_t extra[4] = {'Z', 'Z', 'Z', 'Z'};
	TEST_ASSERT_EQUAL(4U, htStreamBufferSend(sb, extra, sizeof(extra), 5U));

	/* Reset 正常复位；当存在等待任务指针时拒绝复位。 */
	TEST_ASSERT_EQUAL(htPASS, htStreamBufferReset(sb));
	TEST_ASSERT_EQUAL(0U, htStreamBufferBytesAvailable(sb));
	sb->pxTaskWaitingToReceive = &consumer;
	TEST_ASSERT_EQUAL(htFAIL, htStreamBufferReset(sb));
	sb->pxTaskWaitingToReceive = NULL;

	htStreamBufferDelete(sb);
	TEST_ASSERT_EQUAL(s_alloc_count, s_free_count);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

static void test_stream_isr_wakes_higher_priority_task(void)
{
	reset_env();
	htTCB_t current;
	htTCB_t rx_task;
	init_task(&current, 1U);
	init_task(&rx_task, 4U);
	pxCurrentTCB = &current;

	StreamBufferHandle_t sb = htStreamBufferCreate(16U, 3U);
	TEST_ASSERT_NOT_NULL(sb);

	/* 模拟 prio 4 任务阻塞等待在接收槽位 */
	htListRemove(&(rx_task.xStateListItem));
	rx_task.uxTaskState = HT_TASK_BLOCKED;
	sb->pxTaskWaitingToReceive = &rx_task;

	/* 先写入 2 字节（低于水位 3）：不应唤醒 */
	BaseType_t woken = htTRUE;
	TEST_ASSERT_EQUAL(2U, htStreamBufferSendFromISR(sb, "ab", 2U, &woken));
	TEST_ASSERT_EQUAL(htFALSE, woken);
	TEST_ASSERT_NOT_NULL(sb->pxTaskWaitingToReceive);

	/* 再写入 2 字节（累计 4 >= 3）：唤醒 rx_task 且要求抢占 */
	TEST_ASSERT_EQUAL(2U, htStreamBufferSendFromISR(sb, "cd", 2U, &woken));
	TEST_ASSERT_EQUAL(htTRUE, woken);
	TEST_ASSERT_NULL(sb->pxTaskWaitingToReceive);
	TEST_ASSERT_EQUAL(HT_TASK_READY, rx_task.uxTaskState);

	/* ReceiveFromISR 排空缓冲区并测试读空返回 0 */
	uint8_t rx[8] = {0};
	TEST_ASSERT_EQUAL(4U, htStreamBufferReceiveFromISR(sb, rx, sizeof(rx), &woken));
	TEST_ASSERT_EQUAL(0, memcmp(rx, "abcd", 4U));
	TEST_ASSERT_EQUAL(0U, htStreamBufferReceiveFromISR(sb, rx, sizeof(rx), &woken));

	htStreamBufferDelete(sb);
	TEST_ASSERT_EQUAL(0U, s_isr_critical_nesting);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

static void test_message_buffer_framing_wraparound_and_small_rx_buffer(void)
{
	reset_env();
	htTCB_t task;
	init_task(&task, 2U);
	pxCurrentTCB = &task;

	/* 仅能容下帧头都不够的尺寸被拒绝 */
	TEST_ASSERT_NULL(htMessageBufferCreate(sizeof(size_t)));

	/* 跨 32/64 位自适应容量（2 个帧头 + 18 字节负载），确保可同时驻留 2 条消息并触发回绕 */
	const size_t mb_cap = (2U * sizeof(size_t)) + 18U;
	MessageBufferHandle_t mb = htMessageBufferCreate(mb_cap);
	TEST_ASSERT_NOT_NULL(mb);

	const char msg1[] = "hello";
	const char msg2[] = "world1234";
	size_t xfer = htMessageBufferSend(mb, msg1, 5U, 0U);
	TEST_ASSERT_EQUAL(5U, xfer);
	TEST_ASSERT_EQUAL(5U, htMessageBufferNextLengthBytes(mb));
	xfer = htMessageBufferSend(mb, msg2, 9U, 0U);
	TEST_ASSERT_EQUAL(9U, xfer);

	/* 单条负载超过总容量上限时直接失败 */
	uint8_t big[48] = {0};
	TEST_ASSERT_EQUAL(0U, htMessageBufferSend(mb, big, sizeof(big), 0U));

	/* 接收缓冲区太小（4 < 5）：不得消费 msg1，必须保持原样 */
	char rx[16] = {0};
	xfer = htMessageBufferReceive(mb, rx, 4U, 0U);
	TEST_ASSERT_EQUAL(0U, xfer);
	TEST_ASSERT_EQUAL(5U, htMessageBufferNextLengthBytes(mb));

	/* 正常读出 msg1 后，在缓冲尾部写入回绕消息 msg3（8 字节负载） */
	xfer = htMessageBufferReceive(mb, rx, sizeof(rx), 0U);
	TEST_ASSERT_EQUAL(5U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "hello", 5U));

	const char msg3[] = "wrapmsg!";
	xfer = htMessageBufferSend(mb, msg3, 8U, 0U);
	TEST_ASSERT_EQUAL(8U, xfer);

	memset(rx, 0, sizeof(rx));
	xfer = htMessageBufferReceive(mb, rx, sizeof(rx), 0U);
	TEST_ASSERT_EQUAL(9U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "world1234", 9U));

	memset(rx, 0, sizeof(rx));
	xfer = htMessageBufferReceive(mb, rx, sizeof(rx), 0U);
	TEST_ASSERT_EQUAL(8U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "wrapmsg!", 8U));
	TEST_ASSERT_EQUAL(htTRUE, htMessageBufferIsEmpty(mb));
	TEST_ASSERT_EQUAL(mb_cap - sizeof(size_t), htMessageBufferSpaceAvailable(mb));

	/* 阻塞接收等待下一条完整消息 */
	s_yield_action = YIELD_ACTION_SEND_MSG;
	s_yield_sb = mb;
	s_yield_tx = (const uint8_t *)"wake";
	s_yield_len = 4U;
	s_yield_tick_advance = 1U;
	memset(rx, 0, sizeof(rx));
	xfer = htMessageBufferReceive(mb, rx, sizeof(rx), 5U);
	TEST_ASSERT_EQUAL(4U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "wake", 4U));

	/* ISR 收发完整消息 */
	BaseType_t woken = htFALSE;
	xfer = htMessageBufferSendFromISR(mb, "isr", 3U, &woken);
	TEST_ASSERT_EQUAL(3U, xfer);
	memset(rx, 0, sizeof(rx));
	xfer = htMessageBufferReceiveFromISR(mb, rx, sizeof(rx), &woken);
	TEST_ASSERT_EQUAL(3U, xfer);
	TEST_ASSERT_EQUAL(0, memcmp(rx, "isr", 3U));

	htMessageBufferDelete(mb);
	TEST_ASSERT_EQUAL(s_alloc_count, s_free_count);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
	TEST_ASSERT_EQUAL(0U, s_isr_critical_nesting);
}

static void test_message_buffer_static_and_receive_from_isr_wakes_sender(void)
{
	reset_env();
	htTCB_t curr;
	htTCB_t sender;
	init_task(&curr, 1U);
	init_task(&sender, 5U);

	/* 静态消息缓冲区零堆分配校验 */
	static uint8_t mb_storage[32];
	static htStreamBuffer_t mb_struct;
	MessageBufferHandle_t mb = htMessageBufferCreateStatic(sizeof(mb_storage), mb_storage, &mb_struct);
	TEST_ASSERT_NOT_NULL(mb);
	TEST_ASSERT_EQUAL(0U, s_alloc_count);

	const char msg[] = "static-msg";
	TEST_ASSERT_EQUAL(10U, htMessageBufferSend(mb, msg, 10U, 0U));
	char out[16] = {0};
	TEST_ASSERT_EQUAL(10U, htMessageBufferReceive(mb, out, sizeof(out), 0U));
	TEST_ASSERT_EQUAL(0, memcmp(out, msg, 10U));
	htMessageBufferDelete(mb);
	TEST_ASSERT_EQUAL(0U, s_free_count);

	/* 满流缓冲区：高优先级发送者阻塞在 pxTaskWaitingToSend，由 ReceiveFromISR 腾出空间唤醒 */
	static uint8_t sb_storage[8];
	static htStreamBuffer_t sb_struct;
	StreamBufferHandle_t sb = htStreamBufferCreateStatic(sizeof(sb_storage), 1U, sb_storage, &sb_struct);
	TEST_ASSERT_NOT_NULL(sb);
	TEST_ASSERT_EQUAL(8U, htStreamBufferSend(sb, "12345678", 8U, 0U));
	TEST_ASSERT_EQUAL(htTRUE, htStreamBufferIsFull(sb));

	htListRemove(&(sender.xStateListItem));
	sender.uxTaskState = HT_TASK_BLOCKED;
	sb_struct.pxTaskWaitingToSend = &sender;
	sender.ppxStreamWaitSlot = &(sb_struct.pxTaskWaitingToSend);

	pxCurrentTCB = &curr;
	BaseType_t woken = htFALSE;
	uint8_t rx[4] = {0};
	TEST_ASSERT_EQUAL(4U, htStreamBufferReceiveFromISR(sb, rx, sizeof(rx), &woken));
	TEST_ASSERT_EQUAL(0, memcmp(rx, "1234", 4U));
	TEST_ASSERT_EQUAL(htTRUE, woken);
	TEST_ASSERT_EQUAL(HT_TASK_READY, sender.uxTaskState);
	TEST_ASSERT_NULL(sb_struct.pxTaskWaitingToSend);
	TEST_ASSERT_NULL(sender.ppxStreamWaitSlot);

	htStreamBufferDelete(sb);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
	TEST_ASSERT_EQUAL(0U, s_isr_critical_nesting);
}

static void test_stream_buffer_delete_aborts_blocked_sender_and_receiver_cleanly(void)
{
	reset_env();
	htTCB_t curr;
	htTCB_t rx_waiter;
	htTCB_t tx_waiter;
	init_task(&curr, 1U);
	init_task(&rx_waiter, 3U);
	init_task(&tx_waiter, 4U);
	pxCurrentTCB = &curr;

	StreamBufferHandle_t sb = htStreamBufferCreate(16U, 4U);
	TEST_ASSERT_NOT_NULL(sb);

	htListRemove(&(rx_waiter.xStateListItem));
	rx_waiter.uxTaskState = HT_TASK_BLOCKED;
	sb->pxTaskWaitingToReceive = &rx_waiter;
	rx_waiter.ppxStreamWaitSlot = &(sb->pxTaskWaitingToReceive);

	htListRemove(&(tx_waiter.xStateListItem));
	tx_waiter.uxTaskState = HT_TASK_BLOCKED;
	sb->pxTaskWaitingToSend = &tx_waiter;
	tx_waiter.ppxStreamWaitSlot = &(sb->pxTaskWaitingToSend);

	s_yield_count = 0U;
	htStreamBufferDelete(sb);

	TEST_ASSERT_EQUAL(s_alloc_count, s_free_count);
	TEST_ASSERT_EQUAL(HT_TASK_READY, rx_waiter.uxTaskState);
	TEST_ASSERT_EQUAL(HT_TASK_READY, tx_waiter.uxTaskState);
	TEST_ASSERT_EQUAL(1U, rx_waiter.ucWaitAborted);
	TEST_ASSERT_EQUAL(1U, tx_waiter.ucWaitAborted);
	TEST_ASSERT_NULL(rx_waiter.ppxStreamWaitSlot);
	TEST_ASSERT_NULL(tx_waiter.ppxStreamWaitSlot);
	TEST_ASSERT_EQUAL(1U, s_yield_count);
	TEST_ASSERT_EQUAL(0U, uxCriticalNesting);
}

int main(void)
{
	UnityBegin("test_streambuf.c");
	RUN_TEST(test_stream_create_validation_and_static_allocation);
	RUN_TEST(test_stream_ring_wraparound_and_partial_transfer);
	RUN_TEST(test_stream_trigger_level_blocking_timeout_and_reset);
	RUN_TEST(test_stream_isr_wakes_higher_priority_task);
	RUN_TEST(test_message_buffer_framing_wraparound_and_small_rx_buffer);
	RUN_TEST(test_message_buffer_static_and_receive_from_isr_wakes_sender);
	RUN_TEST(test_stream_buffer_delete_aborts_blocked_sender_and_receiver_cleanly);
	return UnityEnd();
}
