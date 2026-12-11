/**
 * @file htqueue.c
 * @brief 队列与计数信号量的实现，含阻塞等待/唤醒逻辑。
 *
 * 同一个结构 htQUEUE_t 靠 uxItemSize 是否为 0 在两种形态间切换：为 0 时走
 * union 里的 uxSemaphoreCount，只做计数加减，不做 memcpy。消息存储区是
 * 环形缓冲，写指针与读指针越过 pcTail 后各自绕回 pcHead 处。
 */
#include <string.h>
#include "htqueue.h"
#include "httask.h"
#include "htmem.h"
#include "htscheduler.h"
#include "htschedpolicy.h"
#include "htkernel_internal.h"
#include "htmutex_internal.h"

/**
 * @brief 初始化一块已分配的队列结构，动态创建与静态创建共用。
 *
 * @param[in] uxQueueLength 队列深度，即可容纳的消息条数。
 * @param[in] uxItemSize 单条消息字节数；为 0 表示这是计数信号量。
 * @param[in] pcQueueStorage 消息存储区首地址；信号量形态下可为 NULL。
 * @param[in,out] pxNewQueue 待初始化的队列结构。
 * @param[in] ucStaticallyAllocated 非 0 表示存储区是静态的，删除时不释放。
 *
 * @return 初始化成功返回 htPASS，参数非法返回 htFAIL。
 *
 * @note 先用 memset 把整块结构清零，再逐个字段置初值，避免残留脏值。
 */
static BaseType_t prvInitialiseNewQueue(UBaseType_t uxQueueLength, UBaseType_t uxItemSize, int8_t *pcQueueStorage,
		htQUEUE_t *pxNewQueue, uint8_t ucStaticallyAllocated)
{
	if (pxNewQueue != NULL && (pcQueueStorage != NULL || uxItemSize == 0U)) {
		memset(pxNewQueue, 0, sizeof(*pxNewQueue));
		pxNewQueue->pcHead = pcQueueStorage;
		pxNewQueue->uxLength = uxQueueLength;
		pxNewQueue->uxItemSize = uxItemSize;
		pxNewQueue->pcWriteTo = pxNewQueue->pcHead;
		pxNewQueue->uxMessagesWaiting = 0U;
		pxNewQueue->ucStaticallyAllocated = ucStaticallyAllocated;
		pxNewQueue->ucQueueType = htQUEUE_TYPE_BASE;

		/* 数据队列形态初始化读写指针；信号量形态直接使用 uxMessagesWaiting 计数。 */
		if (uxItemSize > 0U) {
			pxNewQueue->u.xQueue.pcTail = pxNewQueue->pcHead + ((size_t)uxQueueLength * (size_t)uxItemSize);
			pxNewQueue->u.xQueue.pcReadFrom = pxNewQueue->pcHead;
		}

		/* 两张等待链表：因队列满而阻塞的发送者、因队列空而阻塞的接收者各一张。 */
		htListInit(&(pxNewQueue->xTasksWaitingToSend));
		htListInit(&(pxNewQueue->xTasksWaitingToReceive));
		return htPASS;
	}

	return htFAIL;
}

/**
 * @brief 动态创建队列：分别分配队列结构与消息存储区。
 *
 * @param[in] uxQueueLength 队列深度，至少为 1。
 * @param[in] uxItemSize 单条消息字节数；为 0 表示创建计数信号量。
 *
 * @return 成功返回队列句柄，失败返回 NULL。
 *
 * @note 深度与项宽的乘积在相乘前用 SIZE_MAX / uxItemSize 检查上溢；
 *       初始化失败时会回滚已分配的两块内存。
 */
QueueHandle_t htQueueCreate(UBaseType_t uxQueueLength, UBaseType_t uxItemSize)
{
	htQUEUE_t *pxNewQueue;
	int8_t *pcQueueStorage = NULL;

	/* 深度至少为 1，且 深度 * 项宽 不得溢出。 */
	if (uxQueueLength < 1U || (uxItemSize != 0U && uxQueueLength > SIZE_MAX / uxItemSize)) {
		return NULL;
	}

	/* 先分配队列结构本身。 */
	pxNewQueue = (htQUEUE_t *)htPortMalloc(sizeof(htQUEUE_t));

	if (pxNewQueue != NULL) {
		if (uxItemSize != 0U) {
			pcQueueStorage = (int8_t *)htPortMalloc((size_t)uxQueueLength * (size_t)uxItemSize);
		}
		if (prvInitialiseNewQueue(uxQueueLength, uxItemSize, pcQueueStorage, pxNewQueue, 0U) != htPASS) {
			htPortFree(pcQueueStorage);
			htPortFree(pxNewQueue);
			pxNewQueue = NULL;
		}
	}

	return pxNewQueue;
}

/**
 * @brief 静态创建队列：存储区与队列结构均由调用者提供，不占堆空间。
 *
 * @param[in] uxQueueLength 队列深度，至少为 1。
 * @param[in] uxItemSize 单条消息字节数；为 0 表示计数信号量。
 * @param[in] pucQueueStorage 消息存储区首地址，容量至少为 深度 * 项宽。
 * @param[in,out] pxQueueBuffer 由调用者提供的队列结构。
 *
 * @return 成功返回 pxQueueBuffer，失败返回 NULL。
 *
 * @note configSUPPORT_STATIC_ALLOCATION 为 0 时本函数只吞掉参数并返回 NULL。
 */
QueueHandle_t htQueueCreateStatic(
		UBaseType_t uxQueueLength, UBaseType_t uxItemSize, uint8_t *pucQueueStorage, htQUEUE_t *pxQueueBuffer)
{
#if configSUPPORT_STATIC_ALLOCATION == 1
	if (pxQueueBuffer == NULL || uxQueueLength < 1U ||
			(uxItemSize != 0U && (pucQueueStorage == NULL || uxQueueLength > SIZE_MAX / uxItemSize))) {
		return NULL;
	}

	if (prvInitialiseNewQueue(uxQueueLength, uxItemSize, (int8_t *)pucQueueStorage, pxQueueBuffer, 1U) != htPASS) {
		return NULL;
	}
	return pxQueueBuffer;
#else
	(void)uxQueueLength;
	(void)uxItemSize;
	(void)pucQueueStorage;
	(void)pxQueueBuffer;
	return NULL;
#endif
}

/**
 * @brief 把一条消息写入队列的写指针处，并推进写指针。
 *
 * @param[in,out] pxQueue 目标队列。
 * @param[in] pvItemToQueue 待写入消息的地址；信号量形态下不使用。
 *
 * @note 本函数不唤醒任务，唤醒动作由调用者在临界区内另行完成。
 * @note 写指针越过 pcTail 后绕回 pcHead，形成环形缓冲。
 */
static void prvCopyDataToQueue(htQUEUE_t *pxQueue, const void *pvItemToQueue, BaseType_t xToFront)
{
	if (pxQueue->uxItemSize > 0U) {
		if (xToFront == htFALSE) {
			/* 队列尾部写入：按 uxItemSize 把消息拷到写指针处并推进。 */
			memcpy((void *)pxQueue->pcWriteTo, pvItemToQueue, pxQueue->uxItemSize);
			pxQueue->pcWriteTo += pxQueue->uxItemSize;
			if (pxQueue->pcWriteTo >= pxQueue->u.xQueue.pcTail) {
				pxQueue->pcWriteTo = pxQueue->pcHead;
			}
		} else {
			/* 队列头部插队：先将读指针回退一格，再将消息拷贝到新队头。 */
			if (pxQueue->u.xQueue.pcReadFrom <= pxQueue->pcHead) {
				pxQueue->u.xQueue.pcReadFrom = pxQueue->u.xQueue.pcTail - pxQueue->uxItemSize;
			} else {
				pxQueue->u.xQueue.pcReadFrom -= pxQueue->uxItemSize;
			}
			memcpy((void *)pxQueue->u.xQueue.pcReadFrom, pvItemToQueue, pxQueue->uxItemSize);
		}
	}

	/* 消息/信号量计数统一由 uxMessagesWaiting 维护。 */
	pxQueue->uxMessagesWaiting++;
}

/**
 * @brief 从队列的读指针处拷出一条消息，并推进读指针。
 *
 * @param[in,out] pxQueue 源队列。
 * @param[out] pvBuffer 接收缓冲区；信号量形态下不使用。
 *
 * @note 读指针越过 pcTail 后同样绕回 pcHead。
 */
static void prvCopyDataFromQueue(htQUEUE_t *pxQueue, void *pvBuffer)
{
	if (pxQueue->uxItemSize != 0U) {
		/* 队列形态：按 uxItemSize 拷到调用者提供的缓冲区。 */
		memcpy(pvBuffer, (void *)pxQueue->u.xQueue.pcReadFrom, pxQueue->uxItemSize);

		/* 推进读指针；越过尾部就绕回头部。 */
		pxQueue->u.xQueue.pcReadFrom += pxQueue->uxItemSize;
		if (pxQueue->u.xQueue.pcReadFrom >= pxQueue->u.xQueue.pcTail) {
			pxQueue->u.xQueue.pcReadFrom = pxQueue->pcHead;
		}
	}

	/* 消息/信号量计数减一。 */
	pxQueue->uxMessagesWaiting--;
}

/**
 * @brief 把当前任务阻塞到指定事件链表上，必要时同时挂入延时链表。
 *
 * @param[in,out] pxEventList 等待该队列/信号量的任务链表，按优先级排序。
 * @param[in] xTicksToWait 最长等待 tick 数；htBLOCKED_INDEFINITELY 表示无限等待。
 *
 * @return 阻塞成功返回 htPASS；无当前任务或延时链表未就绪返回 htFAIL。
 *
 * @warning 必须在持有内核临界区时调用，本函数自己不再关中断。
 * @note 事件项的值取 configMAX_PRIORITIES - uxPriority，使高优先级任务排在
 *       链表前部，唤醒方取表头即可。
 */
static BaseType_t prvBlockCurrentTask(htList_t *pxEventList, TickType_t xTicksToWait)
{
	if (pxCurrentTCB == NULL) {
		return htFAIL;
	}
	if (xTicksToWait != htBLOCKED_INDEFINITELY && (pxDelayedTaskList == NULL || pxOverflowDelayedTaskList == NULL)) {
		return htFAIL;
	}

	/* 先把任务从就绪链表与延时链表中摘出来，避免它同时挂在两处。 */
	htListRemove(&(pxCurrentTCB->xStateListItem));
	htSchedClearReadyPriorityIfEmpty(pxCurrentTCB->uxPriority);
	htListRemove(&(pxCurrentTCB->xEventListItem));

	/* 事件项值取优先级取反：高优先级任务排在链表前部，唤醒时取表头即可。 */
	htListSetItemValue(&(pxCurrentTCB->xEventListItem), configMAX_PRIORITIES - pxCurrentTCB->uxPriority);
	htListInsert(pxEventList, &(pxCurrentTCB->xEventListItem));

	/* 有限等待：把唤醒时刻写进状态项，按 tick 是否回绕放进当前或溢出延时链表。 */
	if (xTicksToWait != htBLOCKED_INDEFINITELY) {
		const TickType_t xTimeToWake = xTickCount + xTicksToWait;
		htListSetItemValue(&(pxCurrentTCB->xStateListItem), xTimeToWake);
		if (xTimeToWake > xTickCount) {
			htListInsert(pxDelayedTaskList, &(pxCurrentTCB->xStateListItem));
			if (xTimeToWake < xNextTaskUnblockTime) {
				xNextTaskUnblockTime = xTimeToWake;
			}
		} else {
			htListInsert(pxOverflowDelayedTaskList, &(pxCurrentTCB->xStateListItem));
		}
	}

	/* 标记为阻塞态并清零销毁中止标志，随后由调用者让出 CPU。 */
	pxCurrentTCB->ucWaitAborted = 0U;
	pxCurrentTCB->uxTaskState = HT_TASK_BLOCKED;
	return htPASS;
}

/**
 * @brief 从事件链表中取出排队最靠前的任务，并把它放回就绪链表。
 *
 * @param[in,out] pxEventList 等待该队列/信号量的任务链表。
 *
 * @return 被唤醒的任务控制块；链表为空或属主非法时返回 NULL。
 *
 * @warning 必须在队列/链表状态受保护时调用。
 * @note 取表头即可，因为阻塞时已按优先级倒序排好，表头就是最高优先级。
 */
static htTCB_t *prvUnblockFirstTask(htList_t *pxEventList)
{
	htListItem_t *pxItem = htListGetHead(pxEventList);
	if (pxItem == NULL) {
		return NULL;
	}

	htTCB_t *pxTCB = (htTCB_t *)htListGetItemOwner(pxItem);
	htListRemove(pxItem);
	if (pxTCB == NULL || pxTCB->uxPriority >= configMAX_PRIORITIES) {
		return NULL;
	}

	/* 被事件唤醒后必须撤销它的超时项，否则会在延时链表里留下悬空节点。 */
	htListRemove(&(pxTCB->xStateListItem));
	htListSetItemValue(&(pxTCB->xStateListItem), configMAX_PRIORITIES - pxTCB->uxPriority);
	pxTCB->uxTaskState = HT_TASK_READY;
	htListInsertEnd(&(pxReadyTasksLists[pxTCB->uxPriority]), &(pxTCB->xStateListItem));
	htSchedRecordReadyPriority(pxTCB->uxPriority);
	htSchedNotifyTaskEnqueued(pxTCB);
	return pxTCB;
}

#if (configUSE_QUEUE_SETS == 1)
static htTCB_t *prvQueueSetNotify(htQUEUE_t *pxQueue)
{
	htQUEUE_t *pxSet = pxQueue->pxQueueSetContainer;
	htTCB_t *pxUnblocked = NULL;

	/* 不是成员、或恰好是集合自己（集合不会再进别的集合）都直接跳过。 */
	if (pxSet != NULL && pxSet != pxQueue && pxSet->uxMessagesWaiting < pxSet->uxLength) {
		QueueSetMemberHandle_t xMember = pxQueue;
		prvCopyDataToQueue(pxSet, (const void *)&xMember, htFALSE);
		pxUnblocked = prvUnblockFirstTask(&(pxSet->xTasksWaitingToReceive));
	}

	return pxUnblocked;
}
#endif /* configUSE_QUEUE_SETS */

/**
 * @brief 判断被唤醒任务是否应立即触发抢占式切换。
 */
static BaseType_t prvShouldYieldForUnblocked(const htTCB_t *pxUnblocked)
{
#if (configUSE_PREEMPTION == 1)
	if (pxUnblocked != NULL && pxCurrentTCB != NULL && pxUnblocked->uxPriority > pxCurrentTCB->uxPriority) {
		return htTRUE;
	}
#else
	(void)pxUnblocked;
#endif
	return htFALSE;
}

static BaseType_t prvQueueGenericSend(
		QueueHandle_t xQueue, const void *pvItemToQueue, TickType_t xTicksToWait, BaseType_t xToFront)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	const TickType_t xStartTime = xTickCount;
	TickType_t xRemainingTicks = xTicksToWait;

	/* 检查参数有效性：队列非空；队列形态下消息地址也必须非空。 */
	if (pxQueue == NULL || (pxQueue->uxItemSize != 0U && pvItemToQueue == NULL)) {
		return htFAIL;
	}

	for (;;) {
		htEnterCritical();
		/* 队列未满：拷入消息，再从等待接收链表中唤醒一个任务。 */
		if (pxQueue->uxMessagesWaiting < pxQueue->uxLength) {
			BaseType_t xYieldRequired = htFALSE;
			prvCopyDataToQueue(pxQueue, pvItemToQueue, xToFront);
#if (configUSE_QUEUE_SETS == 1)
			/* 成员入队后先给集合投令牌，再唤醒本队列的接收者。 */
			if (prvShouldYieldForUnblocked(prvQueueSetNotify(pxQueue)) == htTRUE) {
				xYieldRequired = htTRUE;
			}
#endif
			if (prvShouldYieldForUnblocked(prvUnblockFirstTask(&(pxQueue->xTasksWaitingToReceive))) == htTRUE) {
				xYieldRequired = htTRUE;
			}
			htExitCritical();
			if (xYieldRequired == htTRUE) {
				htTaskYield();
			}
			return htPASS;
		}

		/* 队列已满：不等待则直接失败，否则把当前任务阻塞到发送等待链表。 */
		if (xRemainingTicks == 0U || prvBlockCurrentTask(&(pxQueue->xTasksWaitingToSend), xRemainingTicks) != htPASS) {
			htExitCritical();
			return htFAIL;
		}
		htExitCritical();
		htTaskYield();

		if (pxCurrentTCB != NULL && pxCurrentTCB->ucWaitAborted != 0U) {
			pxCurrentTCB->ucWaitAborted = 0U;
			return htFAIL;
		}

		if (xTicksToWait != htBLOCKED_INDEFINITELY) {
			const TickType_t xElapsed = xTickCount - xStartTime;
			if (xElapsed >= xTicksToWait) {
				return htFAIL;
			}
			xRemainingTicks = xTicksToWait - xElapsed;
		}
	}
}

BaseType_t htQueueSend(QueueHandle_t xQueue, const void *pvItemToQueue, TickType_t xTicksToWait)
{
	return prvQueueGenericSend(xQueue, pvItemToQueue, xTicksToWait, htFALSE);
}

BaseType_t htQueueSendToFront(QueueHandle_t xQueue, const void *pvItemToQueue, TickType_t xTicksToWait)
{
	return prvQueueGenericSend(xQueue, pvItemToQueue, xTicksToWait, htTRUE);
}

BaseType_t htQueueReceive(QueueHandle_t xQueue, void *pvBuffer, TickType_t xTicksToWait)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	const TickType_t xStartTime = xTickCount;
	TickType_t xRemainingTicks = xTicksToWait;
	/* 检查参数有效性：队列非空；队列形态下接收缓冲区也必须非空。 */
	if (pxQueue == NULL || (pxQueue->uxItemSize != 0U && pvBuffer == NULL)) {
		return htFAIL;
	}

	for (;;) {
		htEnterCritical();
		/* 有消息：拷出并唤醒一个因队列满而阻塞的发送者。 */
		if (pxQueue->uxMessagesWaiting > 0U) {
			prvCopyDataFromQueue(pxQueue, pvBuffer);
			const BaseType_t xYieldRequired =
					prvShouldYieldForUnblocked(prvUnblockFirstTask(&(pxQueue->xTasksWaitingToSend)));
			htExitCritical();
			if (xYieldRequired == htTRUE) {
				htTaskYield();
			}
			return htPASS;
		}

		/* 队列为空：不等待则直接失败，否则阻塞到接收等待链表。 */
		if (xRemainingTicks == 0U ||
				prvBlockCurrentTask(&(pxQueue->xTasksWaitingToReceive), xRemainingTicks) != htPASS) {
			htExitCritical();
			return htFAIL;
		}
		htExitCritical();
		htTaskYield();

		if (pxCurrentTCB != NULL && pxCurrentTCB->ucWaitAborted != 0U) {
			pxCurrentTCB->ucWaitAborted = 0U;
			return htFAIL;
		}

		if (xTicksToWait != htBLOCKED_INDEFINITELY) {
			const TickType_t xElapsed = xTickCount - xStartTime;
			if (xElapsed >= xTicksToWait) {
				return htFAIL;
			}
			xRemainingTicks = xTicksToWait - xElapsed;
		}
	}
}

static BaseType_t prvQueueGenericSendFromISR(
		QueueHandle_t xQueue, const void *pvItemToQueue, BaseType_t *pxHigherPriorityTaskWoken, BaseType_t xToFront)
{
	BaseType_t xReturn = htFAIL;
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;

	/* 检查参数有效性。 */
	if (pxQueue == NULL || (pxQueue->uxItemSize != 0U && pvItemToQueue == NULL)) {
		return htFAIL;
	}

	/* 先假定没有唤醒更高优先级的任务。 */
	if (pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htFALSE;
	}

	/* 保护中断嵌套：高优先级 ISR 可能抢占低优先级 ISR 并发访问同一队列。 */
	const UBaseType_t uxSavedStatus = htEnterCriticalFromISR();

	/* 还有空位才能入队；ISR 中不做任何等待。 */
	if (pxQueue->uxMessagesWaiting < pxQueue->uxLength) {
		/* 拷贝消息，并尝试唤醒一个等待接收的任务。 */
		prvCopyDataToQueue(pxQueue, pvItemToQueue, xToFront);

#if (configUSE_QUEUE_SETS == 1)
		/* 成员入队也会唤醒阻塞在集合上的任务，两者取优先级更高的那个。 */
		htTCB_t *pxSetUnblocked = prvQueueSetNotify(pxQueue);
#endif
		htTCB_t *pxUnblockedTCB = prvUnblockFirstTask(&(pxQueue->xTasksWaitingToReceive));

#if (configUSE_QUEUE_SETS == 1)
		if (pxSetUnblocked != NULL &&
				(pxUnblockedTCB == NULL || pxSetUnblocked->uxPriority > pxUnblockedTCB->uxPriority)) {
			pxUnblockedTCB = pxSetUnblocked;
		}
#endif

		/* 只有被唤醒任务的优先级高于当前任务时，才要求中断退出后切换。 */
		if (pxUnblockedTCB != NULL && (pxCurrentTCB == NULL || pxUnblockedTCB->uxPriority > pxCurrentTCB->uxPriority) &&
				pxHigherPriorityTaskWoken != NULL) {
			*pxHigherPriorityTaskWoken = htTRUE;
		}

		xReturn = htPASS;
	}

	htExitCriticalFromISR(uxSavedStatus);
	return xReturn;
}

BaseType_t htQueueSendFromISR(QueueHandle_t xQueue, const void *pvItemToQueue, BaseType_t *pxHigherPriorityTaskWoken)
{
	return prvQueueGenericSendFromISR(xQueue, pvItemToQueue, pxHigherPriorityTaskWoken, htFALSE);
}

BaseType_t htQueueSendToFrontFromISR(
		QueueHandle_t xQueue, const void *pvItemToQueue, BaseType_t *pxHigherPriorityTaskWoken)
{
	return prvQueueGenericSendFromISR(xQueue, pvItemToQueue, pxHigherPriorityTaskWoken, htTRUE);
}

BaseType_t htQueueReceiveFromISR(QueueHandle_t xQueue, void *pvBuffer, BaseType_t *pxHigherPriorityTaskWoken)
{
	BaseType_t xReturn = htFAIL;
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;

	/* 检查参数有效性。 */
	if (pxQueue == NULL || (pxQueue->uxItemSize != 0U && pvBuffer == NULL)) {
		return htFAIL;
	}

	/* 先假定没有唤醒更高优先级的任务。 */
	if (pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htFALSE;
	}

	const UBaseType_t uxSavedStatus = htEnterCriticalFromISR();

	/* 只有队列里确实有消息才能取走。 */
	if (pxQueue->uxMessagesWaiting > 0U) {
		/* 拷出消息，并尝试唤醒一个因队列满而阻塞的发送者。 */
		prvCopyDataFromQueue(pxQueue, pvBuffer);

		/* 只有被唤醒任务的优先级高于当前任务时，才要求中断退出后切换。 */
		htTCB_t *pxUnblockedTCB = prvUnblockFirstTask(&(pxQueue->xTasksWaitingToSend));
		if (pxUnblockedTCB != NULL && (pxCurrentTCB == NULL || pxUnblockedTCB->uxPriority > pxCurrentTCB->uxPriority) &&
				pxHigherPriorityTaskWoken != NULL) {
			*pxHigherPriorityTaskWoken = htTRUE;
		}

		xReturn = htPASS;
	}

	htExitCriticalFromISR(uxSavedStatus);
	return xReturn;
}

/**
 * @brief 查询队列中当前等待处理的消息条数。
 *
 * @param[in] xQueue 队列句柄，可为 NULL。
 *
 * @return 消息条数；句柄为 NULL 时返回 0。
 *
 * @note 读取时短暂进入临界区，保证拿到的是自洽快照。
 */
UBaseType_t htQueueMessagesWaiting(QueueHandle_t xQueue)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	UBaseType_t uxReturn;

	if (pxQueue == NULL) {
		return 0;
	}

	htEnterCritical();
	uxReturn = pxQueue->uxMessagesWaiting;
	htExitCritical();

	return uxReturn;
}

/**
 * @brief 查询队列还剩多少空间。
 *
 * @param[in] xQueue 队列句柄，可为 NULL。
 *
 * @return 还能再放多少条消息；句柄为 NULL 时返回 0。
 */
UBaseType_t htQueueSpacesAvailable(QueueHandle_t xQueue)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	UBaseType_t uxReturn;

	if (pxQueue == NULL) {
		return 0U;
	}

	htEnterCritical();
	uxReturn = pxQueue->uxMessagesWaiting < pxQueue->uxLength ? pxQueue->uxLength - pxQueue->uxMessagesWaiting : 0U;
	htExitCritical();
	return uxReturn;
}

static htTCB_t *prvQueueOverwriteLocked(htQUEUE_t *pxQueue, const void *pvItemToQueue)
{
	htTCB_t *pxWoken = NULL;

	if (pxQueue->uxMessagesWaiting == 0U) {
		prvCopyDataToQueue(pxQueue, pvItemToQueue, htFALSE);
#if (configUSE_QUEUE_SETS == 1)
		pxWoken = prvQueueSetNotify(pxQueue);
#endif
		htTCB_t *pxRxWoken = prvUnblockFirstTask(&(pxQueue->xTasksWaitingToReceive));
		if (pxRxWoken != NULL && (pxWoken == NULL || pxRxWoken->uxPriority > pxWoken->uxPriority)) {
			pxWoken = pxRxWoken;
		}
	} else {
		memcpy(pxQueue->pcHead, pvItemToQueue, pxQueue->uxItemSize);
		pxQueue->pcWriteTo = pxQueue->pcHead;
		pxQueue->u.xQueue.pcReadFrom = pxQueue->pcHead;
	}

	return pxWoken;
}

/**
 * @brief 覆盖写：只对长度为 1 的数据队列有效，已有数据时直接覆盖旧值。
 *
 * @param[in] xQueue 目标队列句柄。
 * @param[in] pvItemToQueue 新消息的地址。
 *
 * @return 成功返回 htPASS；队列长度不是 1、是信号量或参数非法返回 htFAIL。
 *
 * @note 覆盖时把读写指针一起复位到头部，队列里始终只保留这一条消息。
 */
BaseType_t htQueueOverwrite(QueueHandle_t xQueue, const void *pvItemToQueue)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	BaseType_t xYieldRequired = htFALSE;

	if (pxQueue == NULL || pvItemToQueue == NULL || pxQueue->uxLength != 1U || pxQueue->uxItemSize == 0U) {
		return htFAIL;
	}

	htEnterCritical();
	if (prvShouldYieldForUnblocked(prvQueueOverwriteLocked(pxQueue, pvItemToQueue)) == htTRUE) {
		xYieldRequired = htTRUE;
	}
	htExitCritical();

	if (xYieldRequired == htTRUE) {
		htTaskYield();
	}
	return htPASS;
}

BaseType_t htQueueOverwriteFromISR(
		QueueHandle_t xQueue, const void *pvItemToQueue, BaseType_t *pxHigherPriorityTaskWoken)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;

	if (pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htFALSE;
	}
	if (pxQueue == NULL || pvItemToQueue == NULL || pxQueue->uxLength != 1U || pxQueue->uxItemSize == 0U) {
		return htFAIL;
	}

	const UBaseType_t uxSavedStatus = htEnterCriticalFromISR();
	htTCB_t *pxWoken = prvQueueOverwriteLocked(pxQueue, pvItemToQueue);
	if (pxWoken != NULL && (pxCurrentTCB == NULL || pxWoken->uxPriority > pxCurrentTCB->uxPriority) &&
			pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htTRUE;
	}
	htExitCriticalFromISR(uxSavedStatus);

	return htPASS;
}

/**
 * @brief 清空队列：复位消息计数与读写指针，并解锁收发计数。
 *
 * @param[in] xQueue 队列句柄。
 *
 * @return 成功返回 htPASS；句柄为 NULL 返回 htFAIL。
 *
 * @note 信号量形态下同时把计数清零；已在等待链表上的任务不受影响。
 */
BaseType_t htQueueReset(QueueHandle_t xQueue)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;

	if (pxQueue == NULL) {
		return htFAIL;
	}

	htEnterCritical();

	/* 复位消息计数；仅数据队列形态才重置读指针，避免覆盖 union 内的递归互斥量状态。 */
	pxQueue->uxMessagesWaiting = 0U;
	pxQueue->pcWriteTo = pxQueue->pcHead;
	if (pxQueue->uxItemSize > 0U) {
		pxQueue->u.xQueue.pcReadFrom = pxQueue->pcHead;
	}

	htExitCritical();

	return htPASS;
}

/**
 * @brief 排空被销毁队列/信号量的等待链表，将全部等待者标记为中止并唤醒回就绪态（须在临界区内调用）。
 */
static BaseType_t prvAbortQueueWaitListLocked(htList_t *pxEventList)
{
	BaseType_t xYieldRequired = htFALSE;
	htListItem_t *pxItem;

	while ((pxItem = htListGetHead(pxEventList)) != NULL) {
		htTCB_t *pxTCB = (htTCB_t *)htListGetItemOwner(pxItem);
		htListRemove(pxItem);
		if (pxTCB == NULL) {
			continue;
		}

		pxTCB->ucWaitAborted = 1U;
#if (configUSE_MUTEXES == 1) || (configUSE_RECURSIVE_MUTEXES == 1)
		pxTCB->pxWaitingMutex = NULL;
#endif
		htListRemove(&(pxTCB->xStateListItem));
		if (pxTCB->uxPriority < configMAX_PRIORITIES) {
			htListSetItemValue(&(pxTCB->xStateListItem), configMAX_PRIORITIES - pxTCB->uxPriority);
			pxTCB->uxTaskState = HT_TASK_READY;
			htListInsertEnd(&(pxReadyTasksLists[pxTCB->uxPriority]), &(pxTCB->xStateListItem));
			htSchedRecordReadyPriority(pxTCB->uxPriority);
			htSchedNotifyTaskEnqueued(pxTCB);
			if (prvShouldYieldForUnblocked(pxTCB) == htTRUE) {
				xYieldRequired = htTRUE;
			}
		}
	}
	return xYieldRequired;
}

/**
 * @brief 删除队列/信号量/互斥量，安全唤醒残余阻塞任务并释放其占用的内存。
 *
 * @param[in] xQueue 队列句柄，可为 NULL。
 *
 * @note 若删除时仍有任务阻塞在该对象上，所有等待者均被立即唤醒并返回 htFAIL，
 *       且不会在唤醒后或原超时时刻解引用已释放的控制块。
 * @note 静态创建的队列只清字段、不释放内存，避免去释放用户自己的缓冲。
 * @note 参与队列集的句柄不会被真正删除：成员必须先 htQueueRemoveFromSet()，
 *       集合必须先摘空所有成员，否则调用被静默忽略（句柄仍然有效）。
 * @warning 删除后句柄立即失效，调用者不得再使用。
 */
void htQueueDelete(QueueHandle_t xQueue)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;

	if (pxQueue == NULL) {
		return;
	}

	BaseType_t xYieldRequired = htFALSE;
	uint8_t ucStatic = 0U;
	int8_t *pcStorage = NULL;

	htEnterCritical();
#if (configUSE_QUEUE_SETS == 1)
	/* 还是集合的成员，或集合里还有成员时拒绝删除。 */
	if ((pxQueue->pxQueueSetContainer != NULL) ||
			((pxQueue->ucIsQueueSet != 0U) && (pxQueue->uxQueueSetMembers > 0U))) {
		htExitCritical();
		return;
	}
#endif

	if (prvAbortQueueWaitListLocked(&(pxQueue->xTasksWaitingToSend)) == htTRUE) {
		xYieldRequired = htTRUE;
	}
	if (prvAbortQueueWaitListLocked(&(pxQueue->xTasksWaitingToReceive)) == htTRUE) {
		xYieldRequired = htTRUE;
	}

#if (configUSE_MUTEXES == 1) || (configUSE_RECURSIVE_MUTEXES == 1)
	if ((pxQueue->ucQueueType == htQUEUE_TYPE_MUTEX || pxQueue->ucQueueType == htQUEUE_TYPE_RECURSIVE_MUTEX) &&
			pxQueue->u.xMutex.xTaskHandle != NULL) {
		htTCB_t *pxOwner = pxQueue->u.xMutex.xTaskHandle;
		htQUEUE_t **ppxCur = &(pxOwner->pxHeldMutexList);
		while (*ppxCur != NULL) {
			if (*ppxCur == pxQueue) {
				*ppxCur = pxQueue->u.xMutex.pxNextHeldMutex;
				pxQueue->u.xMutex.pxNextHeldMutex = NULL;
				break;
			}
			ppxCur = &((*ppxCur)->u.xMutex.pxNextHeldMutex);
		}
		pxQueue->u.xMutex.xTaskHandle = NULL;
		pxQueue->u.xMutex.uxRecursiveCallCount = 0U;
		htMutexRecalculateChainLocked(pxOwner);
	}
#endif

	ucStatic = pxQueue->ucStaticallyAllocated;
	pcStorage = pxQueue->pcHead;
	pxQueue->pcHead = NULL;
	pxQueue->pcWriteTo = NULL;
	pxQueue->uxMessagesWaiting = 0U;
	pxQueue->uxLength = 0U;
	pxQueue->uxItemSize = 0U;
	htExitCritical();

	if (ucStatic == 0U) {
		if (pcStorage != NULL) {
			htPortFree(pcStorage);
		}
		htPortFree(pxQueue);
	}

	if (xYieldRequired == htTRUE) {
		htTaskYield();
	}
}

/**
 * @brief 查看队头消息但不移除；队列空时可限时阻塞等待。
 *
 * @param[in] xQueue 队列句柄。
 * @param[out] pvBuffer 接收缓冲区地址；信号量形态下可为 NULL。
 * @param[in] xTicksToWait 队列空时的最长等待 tick 数，0 表示不等待。
 *
 * @return 取到消息返回 htPASS；超时或参数错误返回 htFAIL。
 *
 * @note 只读 pcReadFrom 处的数据，不推进读指针、也不改消息计数。
 */
BaseType_t htQueuePeek(QueueHandle_t xQueue, void *pvBuffer, TickType_t xTicksToWait)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	const TickType_t xStartTime = xTickCount;
	TickType_t xRemainingTicks = xTicksToWait;

	/* 检查参数有效性。 */
	if (pxQueue == NULL || (pxQueue->uxItemSize != 0U && pvBuffer == NULL)) {
		return htFAIL;
	}

	for (;;) {
		htEnterCritical();
		/* 有消息：直接从读指针处拷贝，但不推进读指针。 */
		if (pxQueue->uxMessagesWaiting > 0U) {
			if (pxQueue->uxItemSize != 0U) {
				memcpy(pvBuffer, (void *)pxQueue->u.xQueue.pcReadFrom, pxQueue->uxItemSize);
			}
			htExitCritical();
			return htPASS;
		}

		/* 队列为空：不等待则直接失败，否则阻塞到接收等待链表。 */
		if (xRemainingTicks == 0U ||
				prvBlockCurrentTask(&(pxQueue->xTasksWaitingToReceive), xRemainingTicks) != htPASS) {
			htExitCritical();
			return htFAIL;
		}
		htExitCritical();
		htTaskYield();

		if (pxCurrentTCB != NULL && pxCurrentTCB->ucWaitAborted != 0U) {
			pxCurrentTCB->ucWaitAborted = 0U;
			return htFAIL;
		}

		if (xTicksToWait != htBLOCKED_INDEFINITELY) {
			const TickType_t xElapsed = xTickCount - xStartTime;
			if (xElapsed >= xTicksToWait) {
				return htFAIL;
			}
			xRemainingTicks = xTicksToWait - xElapsed;
		}
	}
}

BaseType_t htQueuePeekFromISR(QueueHandle_t xQueue, void *pvBuffer)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xQueue;
	BaseType_t xReturn = htFAIL;

	if (pxQueue == NULL || (pxQueue->uxItemSize != 0U && pvBuffer == NULL)) {
		return htFAIL;
	}

	const UBaseType_t uxSavedStatus = htEnterCriticalFromISR();
	if (pxQueue->uxMessagesWaiting > 0U) {
		if (pxQueue->uxItemSize != 0U) {
			memcpy(pvBuffer, (void *)pxQueue->u.xQueue.pcReadFrom, pxQueue->uxItemSize);
		}
		xReturn = htPASS;
	}
	htExitCriticalFromISR(uxSavedStatus);

	return xReturn;
}

#if (configUSE_QUEUE_SETS == 1)
/**
 * @brief 创建一个队列集。
 *
 * @param[in] uxEventQueueLength 集合容量，应不小于所有成员队列长度之和。
 *
 * @return 成功返回集合句柄；容量为 0 或创建时内存不足返回 NULL。
 *
 * @note 集合内部就是一个元素类型为 QueueSetMemberHandle_t 的普通队列：成员每次成功
 *       入队都会往这里投一个令牌。容量不足时令牌会被丢弃（发送方可能在中断里，不能
 *       阻塞），因此才会有上面那条容量约束。
 */
QueueSetHandle_t htQueueSetCreate(UBaseType_t uxEventQueueLength)
{
	htQUEUE_t *pxSet;

	if (uxEventQueueLength < 1U) {
		return NULL;
	}

	pxSet = (htQUEUE_t *)htQueueCreate(uxEventQueueLength, sizeof(QueueSetMemberHandle_t));
	if (pxSet == NULL) {
		return NULL;
	}

	/* 打上标记，后续用它拒绝"把集合当成员加入另一个集合"以及校验 select 的入参。 */
	pxSet->ucIsQueueSet = 1U;
	pxSet->uxQueueSetMembers = 0U;
	pxSet->pxQueueSetContainer = NULL;
	return pxSet;
}

/**
 * @brief 用调用方提供的存储区静态创建一个队列集（不申请堆）。
 *
 * @param[in] uxEventQueueLength 集合容量，应不小于所有成员队列长度之和。
 * @param[in] pucQueueStorage 令牌区，长度至少为 uxEventQueueLength * sizeof(QueueSetMemberHandle_t)。
 * @param[in] pxQueueSetBuffer 调用方提供的控制块。
 *
 * @return 成功返回集合句柄；容量为 0 或参数为空返回 NULL。
 *
 * @note 与 htQueueCreateStatic() 对称，供 configTOTAL_HEAP_SIZE == 0 的纯静态固件使用；
 *       删除时不会释放这块内存。
 */
QueueSetHandle_t htQueueSetCreateStatic(
		UBaseType_t uxEventQueueLength, uint8_t *pucQueueStorage, htQUEUE_t *pxQueueSetBuffer)
{
	htQUEUE_t *pxSet;

	if (uxEventQueueLength < 1U) {
		return NULL;
	}

	pxSet = (htQUEUE_t *)htQueueCreateStatic(
			uxEventQueueLength, sizeof(QueueSetMemberHandle_t), pucQueueStorage, pxQueueSetBuffer);
	if (pxSet == NULL) {
		return NULL;
	}

	pxSet->ucIsQueueSet = 1U;
	pxSet->uxQueueSetMembers = 0U;
	pxSet->pxQueueSetContainer = NULL;
	return pxSet;
}

/**
 * @brief 把一个队列或信号量加入集合。
 *
 * @param[in] xQueueOrSemaphore 待加入的成员。
 * @param[in] xQueueSet 目标集合。
 *
 * @return 加入成功返回 htPASS；参数非法、成员是集合、已属某个集合或当前非空返回 htFAIL。
 *
 * @note 要求成员为空：加入前就存在的数据不会产生令牌，集合会漏报，因此宁可拒绝。
 * @warning 加入后必须先 htQueueRemoveFromSet() 才能 htQueueDelete() 该成员。
 */
BaseType_t htQueueAddToSet(QueueSetMemberHandle_t xQueueOrSemaphore, QueueSetHandle_t xQueueSet)
{
	htQUEUE_t *pxMember = (htQUEUE_t *)xQueueOrSemaphore;
	htQUEUE_t *pxSet = (htQUEUE_t *)xQueueSet;
	BaseType_t xReturn = htFAIL;

	if ((pxMember == NULL) || (pxSet == NULL) || (pxMember == pxSet)) {
		return htFAIL;
	}

	htEnterCritical();
	if ((pxSet->ucIsQueueSet != 0U) && (pxMember->ucIsQueueSet == 0U) &&
			(pxMember->ucQueueType != htQUEUE_TYPE_MUTEX) && (pxMember->ucQueueType != htQUEUE_TYPE_RECURSIVE_MUTEX) &&
			(pxMember->pxQueueSetContainer == NULL) && (pxMember->uxMessagesWaiting == 0U)) {
		pxMember->pxQueueSetContainer = pxSet;
		pxSet->uxQueueSetMembers++;
		xReturn = htPASS;
	}
	htExitCritical();

	return xReturn;
}

/**
 * @brief 把成员从集合中摘出。
 *
 * @param[in] xQueueOrSemaphore 待摘除的成员。
 * @param[in] xQueueSet 它所属的集合。
 *
 * @return 摘除成功返回 htPASS；参数非法或该成员不在此集合返回 htFAIL。
 *
 * @note 摘除不影响集合里已经积累的令牌：那些令牌仍可能让 select 返回这个成员，
 *       调用方应把残留令牌抽干，或连同集合一起丢弃。
 */
BaseType_t htQueueRemoveFromSet(QueueSetMemberHandle_t xQueueOrSemaphore, QueueSetHandle_t xQueueSet)
{
	htQUEUE_t *pxMember = (htQUEUE_t *)xQueueOrSemaphore;
	htQUEUE_t *pxSet = (htQUEUE_t *)xQueueSet;
	BaseType_t xReturn = htFAIL;

	if ((pxMember == NULL) || (pxSet == NULL)) {
		return htFAIL;
	}

	htEnterCritical();
	if (pxMember->pxQueueSetContainer == pxSet) {
		pxMember->pxQueueSetContainer = NULL;
		if (pxSet->uxQueueSetMembers > 0U) {
			pxSet->uxQueueSetMembers--;
		}
		xReturn = htPASS;
	}
	htExitCritical();

	return xReturn;
}

/**
 * @brief 等待集合中任意一个成员有数据。
 *
 * @param[in] xQueueSet 集合句柄。
 * @param[in] xTicksToWait 没有成员有数据时的最长等待 tick 数；htBLOCKED_INDEFINITELY 永久等待。
 *
 * @return 有数据的成员句柄；超时、参数非法或句柄不是集合时返回 NULL。
 *
 * @note 只回答"谁有数据"，数据仍在成员里，需要再对该成员调用 htQueueReceive()。
 */
QueueSetMemberHandle_t htQueueSelectFromSet(QueueSetHandle_t xQueueSet, TickType_t xTicksToWait)
{
	htQUEUE_t *pxSet = (htQUEUE_t *)xQueueSet;
	QueueSetMemberHandle_t xMember = NULL;

	if ((pxSet == NULL) || (pxSet->ucIsQueueSet == 0U)) {
		return NULL;
	}

	if (htQueueReceive(pxSet, (void *)&xMember, xTicksToWait) != htPASS) {
		return NULL;
	}

	return xMember;
}

/**
 * @brief 在中断上下文里取一个"有数据"的成员，不阻塞。
 *
 * @param[in] xQueueSet 集合句柄。
 *
 * @return 有数据的成员句柄；集合为空、参数非法或句柄不是集合时返回 NULL。
 *
 * @note 等不到成员就返回 NULL，因此中断里应把它当作"这次有没有事件"的一次轮询。
 */
QueueSetMemberHandle_t htQueueSelectFromSetFromISR(QueueSetHandle_t xQueueSet)
{
	htQUEUE_t *pxSet = (htQUEUE_t *)xQueueSet;
	QueueSetMemberHandle_t xMember = NULL;

	if ((pxSet == NULL) || (pxSet->ucIsQueueSet == 0U)) {
		return NULL;
	}

	if (htQueueReceiveFromISR(pxSet, (void *)&xMember, NULL) != htPASS) {
		return NULL;
	}

	return xMember;
}
#endif /* configUSE_QUEUE_SETS */
