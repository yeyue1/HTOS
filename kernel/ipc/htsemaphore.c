/**
 * @file htsemaphore.c
 * @brief 二值信号量、计数信号量、互斥量与递归互斥量的实现。
 *
 * 全部实现都复用队列内核，没有独立的数据结构：
 * - 队列项大小（uxItemSize）为 0 时，队列只维护 uxMessagesWaiting 计数、不拷贝数据，
 *   于是“长度为 1 的空队列”就是二值信号量，“长度为 uxMaxCount 的空队列”就是计数信号量。
 * - 普通互斥量与递归互斥量都在队列控制块内嵌 htMutexHolder_t 持有者记录（含
 *   持有者 TCB、递归计数、侵入式持锁单链表节点），支持“谁持有谁释放”校验、
 *   多锁嵌套优先级回退以及沿 pxWaitingMutex 链路的有限跳传递式优先级继承。
 */
#include "htsemaphore.h"
#include "htmem.h"
#include "htqueue.h"
#include "htscheduler.h"
#include "htschedpolicy.h"
#include "httask.h"
#include "htkernel_internal.h"
#include "htmutex_internal.h"

#if (configUSE_MUTEXES == 1) || (configUSE_RECURSIVE_MUTEXES == 1)

#if (configUSE_MUTEX_DEADLOCK_DETECT == 1)
#if (configUSE_DEADLOCK_HOOK == 1)
__attribute__((weak)) void htDeadlockHook(TaskHandle_t xTask, SemaphoreHandle_t xMutex)
{
	(void)xTask;
	(void)xMutex;
}
#endif

/**
 * @brief 在线等待图成环检测：判断 pxWaiter 阻塞等待 pxHolderTask 持有的互斥量是否会闭合成环（须在临界区内调用）。
 */
static BaseType_t prvWouldCauseMutexDeadlock(const htTCB_t *pxWaiter, const htTCB_t *pxHolderTask)
{
	const htTCB_t *pxCur = pxHolderTask;

	for (UBaseType_t uxDepth = 0U; uxDepth < HT_MUTEX_MAX_INHERIT_DEPTH && pxCur != NULL; uxDepth++) {
		if (pxCur == pxWaiter) {
			return htTRUE;
		}
		const htQUEUE_t *pxNextMutex = pxCur->pxWaitingMutex;
		if (pxNextMutex == NULL) {
			return htFALSE;
		}
		const htTCB_t *pxNextOwner = pxNextMutex->u.xMutex.xTaskHandle;
		if (pxNextOwner == NULL || pxNextOwner == pxCur || pxNextOwner == pxHolderTask) {
			break;
		}
		pxCur = pxNextOwner;
	}
	return htFALSE;
}
#endif /* configUSE_MUTEX_DEADLOCK_DETECT == 1 */

/**
 * @brief 将新取得的互斥量挂入持有者的 pxHeldMutexList（须在临界区内调用）。
 */
static void prvPushHeldMutex(htTCB_t *pxOwner, htQUEUE_t *pxMutex)
{
	if (pxOwner == NULL || pxMutex == NULL) {
		return;
	}
	pxMutex->u.xMutex.pxNextHeldMutex = pxOwner->pxHeldMutexList;
	pxOwner->pxHeldMutexList = pxMutex;
}

/**
 * @brief 从持有者的 pxHeldMutexList 摘除指定互斥量（须在临界区内调用）。
 */
static void prvRemoveHeldMutex(htTCB_t *pxOwner, htQUEUE_t *pxMutex)
{
	if (pxOwner == NULL || pxMutex == NULL) {
		return;
	}
	htQUEUE_t **ppxCur = &(pxOwner->pxHeldMutexList);
	while (*ppxCur != NULL) {
		if (*ppxCur == pxMutex) {
			*ppxCur = pxMutex->u.xMutex.pxNextHeldMutex;
			pxMutex->u.xMutex.pxNextHeldMutex = NULL;
			return;
		}
		ppxCur = &((*ppxCur)->u.xMutex.pxNextHeldMutex);
	}
}

/**
 * @brief 按传递式优先级继承规则沿等待链提升互斥量持有者优先级（须在临界区内调用）。
 */
static void prvInheritMutexOwnerPriority(htTCB_t *pxOwner, UBaseType_t uxWaiterPriority)
{
	if (pxOwner == NULL || uxWaiterPriority >= configMAX_PRIORITIES) {
		return;
	}

	htTCB_t *pxStart = pxOwner;
	htTCB_t *pxCur = pxOwner;
	for (UBaseType_t uxDepth = 0U; uxDepth < HT_MUTEX_MAX_INHERIT_DEPTH && pxCur != NULL; uxDepth++) {
		if (uxWaiterPriority <= pxCur->uxPriority) {
			break;
		}
		htTaskMoveToPriorityLocked(pxCur, uxWaiterPriority);

		htQUEUE_t *pxNextMutex = pxCur->pxWaitingMutex;
		if (pxNextMutex == NULL) {
			break;
		}
		htTCB_t *pxNextOwner = pxNextMutex->u.xMutex.xTaskHandle;
		if (pxNextOwner == NULL || pxNextOwner == pxCur || pxNextOwner == pxStart) {
			break;
		}
		pxCur = pxNextOwner;
	}
}

/**
 * @brief 从互斥量等待链表唤醒优先级最高的等待者（调用方需持有临界区）。
 */
static htTCB_t *prvUnblockMutexWaiter(htList_t *pxEventList)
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

	pxTCB->pxWaitingMutex = NULL;
	htListRemove(&(pxTCB->xStateListItem));
	htListSetItemValue(&(pxTCB->xStateListItem), configMAX_PRIORITIES - pxTCB->uxPriority);
	pxTCB->uxTaskState = HT_TASK_READY;
	htListInsertEnd(&(pxReadyTasksLists[pxTCB->uxPriority]), &(pxTCB->xStateListItem));
	htSchedRecordReadyPriority(pxTCB->uxPriority);
	htSchedNotifyTaskEnqueued(pxTCB);
	return pxTCB;
}

/**
 * @brief 初始化普通或递归互斥量控制块的内嵌锁字段。
 */
static void prvInitMutexFields(htQUEUE_t *pxQueue, uint8_t ucQueueType)
{
	pxQueue->ucQueueType = ucQueueType;
	pxQueue->uxMessagesWaiting = 1U;
	pxQueue->u.xMutex.xTaskHandle = NULL;
	pxQueue->u.xMutex.uxRecursiveCallCount = 0U;
	pxQueue->u.xMutex.pxNextHeldMutex = NULL;
}
#endif /* configUSE_MUTEXES || configUSE_RECURSIVE_MUTEXES */

#if (configUSE_COUNTING_SEMAPHORES == 1) || (configUSE_MUTEXES == 1)
static SemaphoreHandle_t prvCreateSemaphoreWithInitialCount(
		UBaseType_t uxMaxCount, UBaseType_t uxInitialCount, uint8_t ucQueueType)
{
	QueueHandle_t xSemaphore;

	if (uxMaxCount == 0U || uxInitialCount > uxMaxCount) {
		return NULL;
	}

	xSemaphore = htQueueCreate(uxMaxCount, 0U);
	if (xSemaphore != NULL) {
		htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
		pxQueue->uxMessagesWaiting = uxInitialCount;
		pxQueue->ucQueueType = ucQueueType;
	}
	return xSemaphore;
}

static SemaphoreHandle_t prvCreateSemaphoreWithInitialCountStatic(
		UBaseType_t uxMaxCount, UBaseType_t uxInitialCount, uint8_t ucQueueType, htQUEUE_t *pxQueueBuffer)
{
	QueueHandle_t xSemaphore;

	if (pxQueueBuffer == NULL || uxMaxCount == 0U || uxInitialCount > uxMaxCount) {
		return NULL;
	}

	xSemaphore = htQueueCreateStatic(uxMaxCount, 0U, NULL, pxQueueBuffer);
	if (xSemaphore != NULL) {
		pxQueueBuffer->uxMessagesWaiting = uxInitialCount;
		pxQueueBuffer->ucQueueType = ucQueueType;
	}
	return xSemaphore;
}
#endif /* configUSE_COUNTING_SEMAPHORES || configUSE_MUTEXES */

/**
 * @brief 创建二值信号量。
 */
SemaphoreHandle_t htSemaphoreCreateBinary(void)
{
	QueueHandle_t xSemaphore = htQueueCreate(1U, 0U);
	if (xSemaphore != NULL) {
		((htQUEUE_t *)xSemaphore)->ucQueueType = htQUEUE_TYPE_BINARY_SEMAPHORE;
	}
	return xSemaphore;
}

/**
 * @brief 静态创建二值信号量，控制块由调用者提供。
 */
SemaphoreHandle_t htSemaphoreCreateBinaryStatic(htQUEUE_t *pxQueueBuffer)
{
	QueueHandle_t xSemaphore = htQueueCreateStatic(1U, 0U, NULL, pxQueueBuffer);
	if (xSemaphore != NULL) {
		pxQueueBuffer->ucQueueType = htQUEUE_TYPE_BINARY_SEMAPHORE;
	}
	return xSemaphore;
}

/**
 * @brief 创建计数信号量。
 */
SemaphoreHandle_t htSemaphoreCreateCounting(UBaseType_t uxMaxCount, UBaseType_t uxInitialCount)
{
#if (configUSE_COUNTING_SEMAPHORES == 1)
	return prvCreateSemaphoreWithInitialCount(uxMaxCount, uxInitialCount, htQUEUE_TYPE_COUNTING_SEMAPHORE);
#else
	(void)uxMaxCount;
	(void)uxInitialCount;
	return NULL;
#endif
}

/**
 * @brief 静态创建计数信号量，控制块由调用者提供。
 */
SemaphoreHandle_t htSemaphoreCreateCountingStatic(
		UBaseType_t uxMaxCount, UBaseType_t uxInitialCount, htQUEUE_t *pxQueueBuffer)
{
#if (configUSE_COUNTING_SEMAPHORES == 1)
	return prvCreateSemaphoreWithInitialCountStatic(
			uxMaxCount, uxInitialCount, htQUEUE_TYPE_COUNTING_SEMAPHORE, pxQueueBuffer);
#else
	(void)uxMaxCount;
	(void)uxInitialCount;
	(void)pxQueueBuffer;
	return NULL;
#endif
}

/**
 * @brief 创建互斥量。
 */
SemaphoreHandle_t htSemaphoreCreateMutex(void)
{
#if (configUSE_MUTEXES == 1)
	QueueHandle_t xSemaphore = htQueueCreate(1U, 0U);
	if (xSemaphore != NULL) {
		prvInitMutexFields((htQUEUE_t *)xSemaphore, htQUEUE_TYPE_MUTEX);
	}
	return xSemaphore;
#else
	return NULL;
#endif
}

/**
 * @brief 静态创建互斥量，控制块由调用者提供。
 */
SemaphoreHandle_t htSemaphoreCreateMutexStatic(htQUEUE_t *pxQueueBuffer)
{
#if (configUSE_MUTEXES == 1) && (configSUPPORT_STATIC_ALLOCATION == 1)
	QueueHandle_t xSemaphore = htQueueCreateStatic(1U, 0U, NULL, pxQueueBuffer);
	if (xSemaphore != NULL) {
		prvInitMutexFields((htQUEUE_t *)xSemaphore, htQUEUE_TYPE_MUTEX);
	}
	return xSemaphore;
#else
	(void)pxQueueBuffer;
	return NULL;
#endif
}

/**
 * @brief 创建递归互斥量。
 */
SemaphoreHandle_t htSemaphoreCreateRecursiveMutex(void)
{
#if configUSE_RECURSIVE_MUTEXES == 1
	QueueHandle_t xSemaphore = htQueueCreate(1U, 0U);
	if (xSemaphore != NULL) {
		prvInitMutexFields((htQUEUE_t *)xSemaphore, htQUEUE_TYPE_RECURSIVE_MUTEX);
	}
	return xSemaphore;
#else
	return NULL;
#endif
}

SemaphoreHandle_t htSemaphoreCreateRecursiveMutexStatic(htQUEUE_t *pxQueueBuffer)
{
#if (configUSE_RECURSIVE_MUTEXES == 1) && (configSUPPORT_STATIC_ALLOCATION == 1)
	QueueHandle_t xSemaphore = htQueueCreateStatic(1U, 0U, NULL, pxQueueBuffer);
	if (xSemaphore != NULL) {
		prvInitMutexFields((htQUEUE_t *)xSemaphore, htQUEUE_TYPE_RECURSIVE_MUTEX);
	}
	return xSemaphore;
#else
	(void)pxQueueBuffer;
	return NULL;
#endif
}

TaskHandle_t htSemaphoreGetMutexHolder(SemaphoreHandle_t xMutex)
{
#if (configUSE_MUTEXES == 1) || (configUSE_RECURSIVE_MUTEXES == 1)
	htQUEUE_t *pxQueue = (htQUEUE_t *)xMutex;
	TaskHandle_t xHolder = NULL;

	if (pxQueue != NULL &&
			(pxQueue->ucQueueType == htQUEUE_TYPE_MUTEX || pxQueue->ucQueueType == htQUEUE_TYPE_RECURSIVE_MUTEX)) {
		htEnterCritical();
		xHolder = (TaskHandle_t)pxQueue->u.xMutex.xTaskHandle;
		htExitCritical();
	}
	return xHolder;
#else
	(void)xMutex;
	return NULL;
#endif
}

/**
 * @brief 删除信号量/互斥量，安全唤醒残余等待者并释放其占用的内存。
 *
 * @param[in] xSemaphore 要删除的句柄，可为 NULL（此时直接返回）。
 * @note 静态创建的信号量不会释放内存，只会把控制块里的长度、项大小和计数清零。
 * @note 若删除时仍有任务阻塞在该信号量/互斥量上，所有等待者会被立即唤醒并返回 htFAIL；
 *       若互斥量当前正被某任务持有，也会同步从持有者持锁链摘除并重算优先级。
 * @warning 删除后原句柄立即失效，其他任务再使用属未定义行为。
 */
void htSemaphoreDelete(SemaphoreHandle_t xSemaphore)
{
	htQueueDelete(xSemaphore);
}

/**
 * @brief 读取信号量的当前计数值。
 *
 * @param[in] xSemaphore 信号量句柄。
 * @return 当前可用计数；句柄为 NULL 时返回 0。
 * @note 在临界区内读取 uxMessagesWaiting，保证拿到的是自洽快照；但返回后计数可能
 *       立刻被其他任务或中断改变，不应用它做同步判断。
 */
UBaseType_t htSemaphoreGetCount(SemaphoreHandle_t xSemaphore)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	UBaseType_t uxReturn = 0U;

	if (pxQueue != NULL) {
		htEnterCritical();
		uxReturn = pxQueue->uxMessagesWaiting;
		htExitCritical();
	}
	return uxReturn;
}

/**
 * @brief 获取信号量（阻塞式）。
 *
 * @param[in] xSemaphore 信号量句柄。
 * @param[in] xTicksToWait 等待超时，单位滴答；htBLOCKED_INDEFINITELY 表示永久等待。
 * @return htPASS 获取成功；htFAIL 参数非法或等待超时。
 * @note 信号量的 uxItemSize 为 0，内核不会向 ucBuffer 写任何数据，这个缓冲区只是
 *       为了满足队列接收接口的形参，信号量完全靠计数增减完成 take/give。
 * @warning 会阻塞当前任务，不能在中断服务程序里调用；ISR 请用 htSemaphoreTakeFromISR()。
 */
BaseType_t htSemaphoreTake(SemaphoreHandle_t xSemaphore, TickType_t xTicksToWait)
{
#if (configUSE_MUTEXES == 1)
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	if (pxQueue != NULL && pxQueue->ucQueueType == htQUEUE_TYPE_MUTEX) {
		return htSemaphoreTakeMutex(xSemaphore, xTicksToWait);
	}
#endif
	BaseType_t xReturn;
	uint8_t ucBuffer[4];

	xReturn = htQueueReceive(xSemaphore, ucBuffer, xTicksToWait);
	return xReturn;
}

/**
 * @brief 释放信号量（非阻塞）。
 */
BaseType_t htSemaphoreGive(SemaphoreHandle_t xSemaphore)
{
#if (configUSE_MUTEXES == 1)
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	if (pxQueue != NULL && pxQueue->ucQueueType == htQUEUE_TYPE_MUTEX) {
		return htSemaphoreGiveMutex(xSemaphore);
	}
#endif
	BaseType_t xReturn;
	uint8_t ucDummy = 0U;

	xReturn = htQueueSend(xSemaphore, &ucDummy, 0U);
	return xReturn;
}

/**
 * @brief 在中断中获取信号量（不阻塞）。
 *
 * @param[in] xSemaphore 信号量句柄。
 * @param[out] pxHigherPriorityTaskWoken 回填“是否有更高优先级任务被唤醒”，可为 NULL。
 * @return htPASS 获取成功；htFAIL 参数非法或当前没有可用计数。
 *
 * 函数入口先把 *pxHigherPriorityTaskWoken 置为 htFALSE；若本次接收腾出了空间、
 * 唤醒了阻塞在“发送”上的任务，且该任务优先级高于当前任务，则回填 htTRUE。
 * ISR 退出前据此决定是否触发一次 PendSV 任务切换。
 *
 * @note 只做计数增减，不会阻塞，因此可以在任意中断优先级下调用。
 * @warning 不要在 ISR 里对递归互斥量调用本函数，递归互斥量必须在任务上下文中使用。
 */
BaseType_t htSemaphoreTakeFromISR(SemaphoreHandle_t xSemaphore, BaseType_t *pxHigherPriorityTaskWoken)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	BaseType_t xReturn;
	uint8_t ucBuffer[4];

	if (pxQueue != NULL &&
			(pxQueue->ucQueueType == htQUEUE_TYPE_MUTEX || pxQueue->ucQueueType == htQUEUE_TYPE_RECURSIVE_MUTEX)) {
		if (pxHigherPriorityTaskWoken != NULL) {
			*pxHigherPriorityTaskWoken = htFALSE;
		}
		return htFAIL;
	}

	xReturn = htQueueReceiveFromISR(xSemaphore, ucBuffer, pxHigherPriorityTaskWoken);
	return xReturn;
}

/**
 * @brief 在中断中释放信号量（不阻塞）。
 *
 * @param[in] xSemaphore 信号量句柄。
 * @param[out] pxHigherPriorityTaskWoken 回填“是否有更高优先级任务被唤醒”，可为 NULL。
 * @return htPASS 释放成功；htFAIL 参数非法、传入互斥量句柄或计数已满。
 *
 * 若本次入队唤醒了等待接收的任务且其优先级高于当前任务，则把
 * *pxHigherPriorityTaskWoken 置为 htTRUE，供 ISR 退出时触发任务切换。
 *
 * @note 常见的“中断置位、任务清零”二值信号量用法就是本函数 + 任务里的 take。
 * @warning 互斥量（含普通与递归）具有任务所有权与优先级继承语义，禁止在 ISR 中调用，
 *          本函数会在入口直接拦截并返回 htFAIL。
 */
BaseType_t htSemaphoreGiveFromISR(SemaphoreHandle_t xSemaphore, BaseType_t *pxHigherPriorityTaskWoken)
{
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	BaseType_t xReturn;
	uint8_t ucDummy = 0U;

	if (pxQueue != NULL &&
			(pxQueue->ucQueueType == htQUEUE_TYPE_MUTEX || pxQueue->ucQueueType == htQUEUE_TYPE_RECURSIVE_MUTEX)) {
		if (pxHigherPriorityTaskWoken != NULL) {
			*pxHigherPriorityTaskWoken = htFALSE;
		}
		return htFAIL;
	}

	xReturn = htQueueSendFromISR(xSemaphore, &ucDummy, pxHigherPriorityTaskWoken);
	return xReturn;
}

/**
 * @brief 获取普通或递归互斥量的内部统一实现。
 *
 * @param[in] xSemaphore 互斥量句柄。
 * @param[in] xTicksToWait 等待超时，单位滴答；htBLOCKED_INDEFINITELY 表示永久等待。
 * @param[in] xIsRecursive htTRUE 表示递归互斥量，htFALSE 表示普通互斥量。
 * @return htPASS 获取成功；htFAIL 参数非法、类型不匹配或等待超时。
 */
#if (configUSE_MUTEXES == 1) || (configUSE_RECURSIVE_MUTEXES == 1)
static BaseType_t prvMutexTakeCommon(SemaphoreHandle_t xSemaphore, TickType_t xTicksToWait, BaseType_t xIsRecursive)
{
	const TickType_t xStartTime = xTickCount;
	TickType_t xRemainingTicks = xTicksToWait;
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	const uint8_t ucExpectedType = (xIsRecursive == htTRUE) ? htQUEUE_TYPE_RECURSIVE_MUTEX : htQUEUE_TYPE_MUTEX;

	if (pxQueue == NULL || pxQueue->ucQueueType != ucExpectedType) {
		return htFAIL;
	}

	if (pxCurrentTCB == NULL) {
		if (xIsRecursive == htTRUE) {
			return htFAIL;
		}
		htEnterCritical();
		BaseType_t xTokenRet = htFAIL;
		if (pxQueue->u.xMutex.xTaskHandle == NULL && pxQueue->uxMessagesWaiting > 0U) {
			pxQueue->uxMessagesWaiting = 0U;
			pxQueue->u.xMutex.uxRecursiveCallCount = 1U;
			xTokenRet = htPASS;
		}
		htExitCritical();
		return xTokenRet;
	}

	for (;;) {
		htEnterCritical();
		htMutexHolder_t *pxHolder = &(pxQueue->u.xMutex);

		if (pxHolder->xTaskHandle == NULL && pxQueue->uxMessagesWaiting > 0U) {
			pxHolder->xTaskHandle = pxCurrentTCB;
			pxHolder->uxRecursiveCallCount = 1U;
			pxQueue->uxMessagesWaiting = 0U;
			pxCurrentTCB->pxWaitingMutex = NULL;
			prvPushHeldMutex(pxCurrentTCB, pxQueue);
			htExitCritical();
			return htPASS;
		}

		if (xIsRecursive == htTRUE && pxHolder->xTaskHandle == pxCurrentTCB) {
			if (pxHolder->uxRecursiveCallCount == UINT32_MAX) {
				htExitCritical();
				return htFAIL;
			}
			pxHolder->uxRecursiveCallCount++;
			htExitCritical();
			return htPASS;
		}

		/* 锁在别人手里（或非递归互斥量自身已持有）且无剩余等待时间：不继承、不唤醒，立即失败。 */
		if (xRemainingTicks == 0U) {
			htExitCritical();
			return htFAIL;
		}
		if (xRemainingTicks != htBLOCKED_INDEFINITELY &&
				(pxDelayedTaskList == NULL || pxOverflowDelayedTaskList == NULL)) {
			htExitCritical();
			return htFAIL;
		}

#if (configUSE_MUTEX_DEADLOCK_DETECT == 1)
		/* 在修改任何链表与提升优先级前执行在线等待图成环检测，拦截 1 跳自锁与 AB-BA/多跳死锁。 */
		if (prvWouldCauseMutexDeadlock(pxCurrentTCB, pxHolder->xTaskHandle) == htTRUE) {
			htExitCritical();
#if (configUSE_DEADLOCK_HOOK == 1)
			htDeadlockHook((TaskHandle_t)pxCurrentTCB, xSemaphore);
#endif
			return htERR_DEADLOCK;
		}
#endif

		/* 锁被其他任务持有：沿等待链传递提升持有者优先级，并将当前任务挂入等待链表阻塞。 */
		if (pxHolder->xTaskHandle != pxCurrentTCB) {
			prvInheritMutexOwnerPriority(pxHolder->xTaskHandle, (UBaseType_t)pxCurrentTCB->uxPriority);
		}

		htListRemove(&(pxCurrentTCB->xStateListItem));
		htSchedClearReadyPriorityIfEmpty(pxCurrentTCB->uxPriority);
		htListRemove(&(pxCurrentTCB->xEventListItem));
		htListSetItemValue(&(pxCurrentTCB->xEventListItem), configMAX_PRIORITIES - pxCurrentTCB->uxPriority);
		htListInsert(&(pxQueue->xTasksWaitingToReceive), &(pxCurrentTCB->xEventListItem));
		pxCurrentTCB->pxWaitingMutex = pxQueue;
		pxCurrentTCB->ucWaitAborted = 0U;

		if (xRemainingTicks != htBLOCKED_INDEFINITELY) {
			const TickType_t xTimeToWake = xTickCount + xRemainingTicks;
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

		pxCurrentTCB->uxTaskState = HT_TASK_BLOCKED;
		htExitCritical();
		htTaskYield();

		if (pxCurrentTCB != NULL && pxCurrentTCB->ucWaitAborted != 0U) {
			pxCurrentTCB->ucWaitAborted = 0U;
			return htFAIL;
		}

		if (xTicksToWait != htBLOCKED_INDEFINITELY) {
			const TickType_t xElapsed = xTickCount - xStartTime;
			if (xElapsed >= xTicksToWait) {
				htEnterCritical();
				htListRemove(&(pxCurrentTCB->xEventListItem));
				pxCurrentTCB->pxWaitingMutex = NULL;
				if (pxQueue->u.xMutex.xTaskHandle != NULL) {
					htMutexRecalculateChainLocked(pxQueue->u.xMutex.xTaskHandle);
				}
				htExitCritical();
				return htFAIL;
			}
			xRemainingTicks = xTicksToWait - xElapsed;
		}
	}
}

static BaseType_t prvMutexGiveCommon(SemaphoreHandle_t xSemaphore, BaseType_t xIsRecursive)
{
	BaseType_t xReturn = htFAIL;
	BaseType_t xYieldRequired = htFALSE;
	htQUEUE_t *pxQueue = (htQUEUE_t *)xSemaphore;
	const uint8_t ucExpectedType = (xIsRecursive == htTRUE) ? htQUEUE_TYPE_RECURSIVE_MUTEX : htQUEUE_TYPE_MUTEX;

	if (pxQueue == NULL || pxQueue->ucQueueType != ucExpectedType) {
		return htFAIL;
	}

	htEnterCritical();
	htMutexHolder_t *pxHolder = &(pxQueue->u.xMutex);
	if (xIsRecursive == htFALSE && pxCurrentTCB == NULL && pxHolder->xTaskHandle == NULL) {
		if (pxQueue->uxMessagesWaiting == 0U) {
			pxQueue->uxMessagesWaiting = 1U;
			pxHolder->uxRecursiveCallCount = 0U;
			(void)prvUnblockMutexWaiter(&(pxQueue->xTasksWaitingToReceive));
			xReturn = htPASS;
		}
		htExitCritical();
		return xReturn;
	}

	if (pxCurrentTCB != NULL && pxHolder->xTaskHandle == pxCurrentTCB && pxHolder->uxRecursiveCallCount > 0U) {
		pxHolder->uxRecursiveCallCount--;
		if (pxHolder->uxRecursiveCallCount == 0U) {
			const UBaseType_t uxPriorityBeforeRestore = pxCurrentTCB->uxPriority;
			/* 最外层释放：从持锁链摘除、清空持有者，再按剩余持锁的等待者重算优先级。 */
			prvRemoveHeldMutex(pxCurrentTCB, pxQueue);
			pxHolder->xTaskHandle = NULL;
			pxQueue->uxMessagesWaiting = 1U;
			htMutexRecalculateChainLocked(pxCurrentTCB);

			htTCB_t *pxUnblocked = prvUnblockMutexWaiter(&(pxQueue->xTasksWaitingToReceive));
#if (configUSE_PREEMPTION == 1)
			if ((pxUnblocked != NULL && pxUnblocked->uxPriority > pxCurrentTCB->uxPriority) ||
					pxCurrentTCB->uxPriority < uxPriorityBeforeRestore) {
				xYieldRequired = htTRUE;
			}
#else
			(void)pxUnblocked;
			(void)uxPriorityBeforeRestore;
#endif
		}
		xReturn = htPASS;
	}
	htExitCritical();

	if (xYieldRequired == htTRUE) {
		htTaskYield();
	}
	return xReturn;
}
#endif /* configUSE_MUTEXES || configUSE_RECURSIVE_MUTEXES */

BaseType_t htSemaphoreTakeMutex(SemaphoreHandle_t xSemaphore, TickType_t xTicksToWait)
{
#if (configUSE_MUTEXES == 1)
	return prvMutexTakeCommon(xSemaphore, xTicksToWait, htFALSE);
#else
	(void)xSemaphore;
	(void)xTicksToWait;
	return htFAIL;
#endif
}

BaseType_t htSemaphoreTakeRecursive(SemaphoreHandle_t xSemaphore, TickType_t xTicksToWait)
{
#if configUSE_RECURSIVE_MUTEXES == 1
	return prvMutexTakeCommon(xSemaphore, xTicksToWait, htTRUE);
#else
	(void)xSemaphore;
	(void)xTicksToWait;
	return htFAIL;
#endif
}

BaseType_t htSemaphoreGiveMutex(SemaphoreHandle_t xSemaphore)
{
#if (configUSE_MUTEXES == 1)
	return prvMutexGiveCommon(xSemaphore, htFALSE);
#else
	(void)xSemaphore;
	return htFAIL;
#endif
}

BaseType_t htSemaphoreGiveRecursive(SemaphoreHandle_t xSemaphore)
{
#if configUSE_RECURSIVE_MUTEXES == 1
	return prvMutexGiveCommon(xSemaphore, htTRUE);
#else
	(void)xSemaphore;
	return htFAIL;
#endif
}
