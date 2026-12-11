/**
 * @file htmutex_internal.h
 * @brief 内核私有互斥量优先级继承链重算原语（由 httask.c 与 htsemaphore.c 共享）。
 *
 * 将“按基础优先级与全部持锁最高等待者重算并沿 pxWaitingMutex 链有界传递”的算法收敛为
 * 单一事实来源，避免在任务管理与信号量模块中维护两份重复逻辑，同时保持独立单元测试解耦。
 */
#ifndef HT_MUTEX_INTERNAL_H
#define HT_MUTEX_INTERNAL_H

#include "htconfig.h"

#if (configUSE_MUTEXES == 1) || (configUSE_RECURSIVE_MUTEXES == 1)

#include "htkernel_internal.h"
#include "htqueue.h"

/** @brief 传递式优先级继承与回退链路的最大追踪跳数，保证临界区 O(1) 有界时间并免疫环路。 */
#define HT_MUTEX_MAX_INHERIT_DEPTH 16U

/**
 * @brief 按持有者基础优先级与全部剩余持锁的最高等待者重算并回退优先级，并沿等待链有界传递。
 *
 * @param[in] pxOwner 起始互斥量持有者 TCB（须在临界区内调用）。
 */
static inline void htMutexRecalculateChainLocked(htTCB_t *pxOwner)
{
	htTCB_t *pxStart = pxOwner;
	htTCB_t *pxCur = pxOwner;

	for (UBaseType_t uxDepth = 0U; uxDepth < HT_MUTEX_MAX_INHERIT_DEPTH && pxCur != NULL; uxDepth++) {
		UBaseType_t uxTargetPriority = (UBaseType_t)pxCur->uxBasePriority;
		if (uxTargetPriority >= configMAX_PRIORITIES) {
			uxTargetPriority = configMAX_PRIORITIES - 1U;
		}

		for (htQUEUE_t *pxMutex = pxCur->pxHeldMutexList; pxMutex != NULL;
				pxMutex = pxMutex->u.xMutex.pxNextHeldMutex) {
			htListItem_t *pxHead = htListGetHead(&(pxMutex->xTasksWaitingToReceive));
			if (pxHead != NULL) {
				const htTCB_t *pxTopWaiter = (const htTCB_t *)htListGetItemOwner(pxHead);
				if (pxTopWaiter != NULL && pxTopWaiter->uxPriority > uxTargetPriority) {
					uxTargetPriority = pxTopWaiter->uxPriority;
				}
			}
		}

		if (pxCur->uxPriority == uxTargetPriority) {
			break;
		}
		htTaskMoveToPriorityLocked(pxCur, uxTargetPriority);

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

#endif /* configUSE_MUTEXES || configUSE_RECURSIVE_MUTEXES */

#endif /* HT_MUTEX_INTERNAL_H */
