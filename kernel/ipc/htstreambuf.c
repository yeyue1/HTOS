/**
 * @file htstreambuf.c
 * @brief 单生产者-单消费者（SPSC）流缓冲区与变长消息缓冲区实现。
 */
#include <stdint.h>
#include <string.h>

#include "htkernel_internal.h"
#include "htlist.h"
#include "htmem.h"
#include "htschedpolicy.h"
#include "htscheduler.h"
#include "htstreambuf.h"

#if (configUSE_STREAM_BUFFERS == 1)

#define HT_STREAM_FLAG_STATIC ((uint8_t)0x01U)
#define HT_STREAM_FLAG_MESSAGE ((uint8_t)0x02U)
#define HT_MESSAGE_LENGTH_BYTES (sizeof(size_t))

static void prvInitialiseStreamBuffer(htStreamBuffer_t *pxSB, size_t xBufferSizeBytes, size_t xTriggerLevelBytes,
		uint8_t *pucStorage, uint8_t ucFlags)
{
	pxSB->uxHead = 0U;
	pxSB->uxTail = 0U;
	pxSB->uxLength = xBufferSizeBytes;
	pxSB->uxBytesAvailable = 0U;
	pxSB->uxTriggerLevelBytes = (xTriggerLevelBytes == 0U) ? 1U : xTriggerLevelBytes;
	pxSB->pxTaskWaitingToReceive = NULL;
	pxSB->pxTaskWaitingToSend = NULL;
	pxSB->pucBuffer = pucStorage;
	pxSB->ucFlags = ucFlags;
}

static StreamBufferHandle_t prvCreateInternal(size_t xBufferSizeBytes, size_t xTriggerLevelBytes, uint8_t ucFlags)
{
	if (xBufferSizeBytes == 0U || xTriggerLevelBytes > xBufferSizeBytes) {
		return NULL;
	}
	if ((ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U && xBufferSizeBytes <= HT_MESSAGE_LENGTH_BYTES) {
		return NULL;
	}

	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)htPortMalloc(sizeof(htStreamBuffer_t));
	if (pxSB == NULL) {
		return NULL;
	}

	uint8_t *pucStorage = (uint8_t *)htPortMalloc(xBufferSizeBytes);
	if (pucStorage == NULL) {
		htPortFree(pxSB);
		return NULL;
	}

	prvInitialiseStreamBuffer(pxSB, xBufferSizeBytes, xTriggerLevelBytes, pucStorage, ucFlags);
	return pxSB;
}

static StreamBufferHandle_t prvCreateStaticInternal(size_t xBufferSizeBytes, size_t xTriggerLevelBytes,
		uint8_t *pucStorage, htStreamBuffer_t *pxStaticBuffer, uint8_t ucFlags)
{
#if (configSUPPORT_STATIC_ALLOCATION == 1)
	if (xBufferSizeBytes == 0U || xTriggerLevelBytes > xBufferSizeBytes || pucStorage == NULL ||
			pxStaticBuffer == NULL) {
		return NULL;
	}
	if ((ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U && xBufferSizeBytes <= HT_MESSAGE_LENGTH_BYTES) {
		return NULL;
	}

	prvInitialiseStreamBuffer(pxStaticBuffer, xBufferSizeBytes, xTriggerLevelBytes, pucStorage,
			(uint8_t)(ucFlags | HT_STREAM_FLAG_STATIC));
	return pxStaticBuffer;
#else
	(void)xBufferSizeBytes;
	(void)xTriggerLevelBytes;
	(void)pucStorage;
	(void)pxStaticBuffer;
	(void)ucFlags;
	return NULL;
#endif
}

static size_t prvSpacesAvailableLocked(const htStreamBuffer_t *pxSB)
{
	return pxSB->uxLength - pxSB->uxBytesAvailable;
}

static void prvWriteBytesLocked(htStreamBuffer_t *pxSB, const uint8_t *pucData, size_t xCount)
{
	if (xCount == 0U) {
		return;
	}

	const size_t xFirstChunk = pxSB->uxLength - pxSB->uxHead;
	if (xCount <= xFirstChunk) {
		memcpy(&(pxSB->pucBuffer[pxSB->uxHead]), pucData, xCount);
		pxSB->uxHead += xCount;
		if (pxSB->uxHead >= pxSB->uxLength) {
			pxSB->uxHead = 0U;
		}
	} else {
		memcpy(&(pxSB->pucBuffer[pxSB->uxHead]), pucData, xFirstChunk);
		const size_t xRemaining = xCount - xFirstChunk;
		memcpy(pxSB->pucBuffer, &(pucData[xFirstChunk]), xRemaining);
		pxSB->uxHead = xRemaining;
	}

	pxSB->uxBytesAvailable += xCount;
}

static void prvPeekBytesAtTailLocked(const htStreamBuffer_t *pxSB, void *pvDest, size_t xCount)
{
	uint8_t *pucOut = (uint8_t *)pvDest;
	const size_t xFirstChunk = pxSB->uxLength - pxSB->uxTail;

	if (xCount <= xFirstChunk) {
		memcpy(pucOut, &(pxSB->pucBuffer[pxSB->uxTail]), xCount);
	} else {
		memcpy(pucOut, &(pxSB->pucBuffer[pxSB->uxTail]), xFirstChunk);
		memcpy(&(pucOut[xFirstChunk]), pxSB->pucBuffer, xCount - xFirstChunk);
	}
}

static void prvAdvanceTailLocked(htStreamBuffer_t *pxSB, size_t xCount)
{
	if (xCount == 0U) {
		return;
	}

	pxSB->uxTail += xCount;
	if (pxSB->uxTail >= pxSB->uxLength) {
		pxSB->uxTail -= pxSB->uxLength;
	}
	pxSB->uxBytesAvailable -= xCount;
}

static void prvReadBytesLocked(htStreamBuffer_t *pxSB, void *pvDest, size_t xCount)
{
	if (xCount == 0U) {
		return;
	}
	prvPeekBytesAtTailLocked(pxSB, pvDest, xCount);
	prvAdvanceTailLocked(pxSB, xCount);
}

static BaseType_t prvBlockWaitingTask(htTCB_t *volatile *ppxWaitSlot, TickType_t xTicksToWait)
{
	if (pxCurrentTCB == NULL || *ppxWaitSlot != NULL) {
		return htFAIL;
	}
	if (xTicksToWait != htBLOCKED_INDEFINITELY && (pxDelayedTaskList == NULL || pxOverflowDelayedTaskList == NULL)) {
		return htFAIL;
	}

	htListRemove(&(pxCurrentTCB->xStateListItem));
	htSchedClearReadyPriorityIfEmpty(pxCurrentTCB->uxPriority);
	htListRemove(&(pxCurrentTCB->xEventListItem));

	*ppxWaitSlot = pxCurrentTCB;
	pxCurrentTCB->ppxStreamWaitSlot = ppxWaitSlot;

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

	pxCurrentTCB->ucWaitAborted = 0U;
	pxCurrentTCB->uxTaskState = HT_TASK_BLOCKED;
	return htPASS;
}

static htTCB_t *prvUnblockWaitingTask(htTCB_t *volatile *ppxWaitSlot)
{
	htTCB_t *pxTCB = *ppxWaitSlot;
	if (pxTCB == NULL) {
		return NULL;
	}

	*ppxWaitSlot = NULL;
	if (pxTCB->ppxStreamWaitSlot == ppxWaitSlot) {
		pxTCB->ppxStreamWaitSlot = NULL;
	}
	if (pxTCB->uxPriority >= configMAX_PRIORITIES) {
		return NULL;
	}

	htListRemove(&(pxTCB->xStateListItem));
	htListSetItemValue(&(pxTCB->xStateListItem), configMAX_PRIORITIES - pxTCB->uxPriority);
	pxTCB->uxTaskState = HT_TASK_READY;
	htListInsertEnd(&(pxReadyTasksLists[pxTCB->uxPriority]), &(pxTCB->xStateListItem));
	htSchedRecordReadyPriority(pxTCB->uxPriority);
	htSchedNotifyTaskEnqueued(pxTCB);
	return pxTCB;
}

static BaseType_t prvShouldYieldForWoken(const htTCB_t *pxWoken)
{
#if (configUSE_PREEMPTION == 1)
	if (pxWoken != NULL && (pxCurrentTCB == NULL || pxWoken->uxPriority > pxCurrentTCB->uxPriority)) {
		return htTRUE;
	}
#else
	(void)pxWoken;
#endif
	return htFALSE;
}

static size_t prvWriteStreamBytesLocked(
		htStreamBuffer_t *pxSB, const uint8_t *pucData, size_t xDataLengthBytes, htTCB_t **ppxWoken)
{
	const size_t xSpace = prvSpacesAvailableLocked(pxSB);
	size_t xWritten = 0U;

	if ((pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U) {
		if (xDataLengthBytes <= SIZE_MAX - HT_MESSAGE_LENGTH_BYTES) {
			const size_t xRequired = HT_MESSAGE_LENGTH_BYTES + xDataLengthBytes;
			if (xSpace >= xRequired) {
				const size_t xHeader = xDataLengthBytes;
				prvWriteBytesLocked(pxSB, (const uint8_t *)&xHeader, HT_MESSAGE_LENGTH_BYTES);
				prvWriteBytesLocked(pxSB, pucData, xDataLengthBytes);
				xWritten = xDataLengthBytes;
			}
		}
	} else {
		const size_t xToWrite = (xDataLengthBytes < xSpace) ? xDataLengthBytes : xSpace;
		if (xToWrite > 0U) {
			prvWriteBytesLocked(pxSB, pucData, xToWrite);
			xWritten = xToWrite;
		}
	}

	if (xWritten > 0U && pxSB->uxBytesAvailable >= pxSB->uxTriggerLevelBytes) {
		*ppxWoken = prvUnblockWaitingTask(&(pxSB->pxTaskWaitingToReceive));
	} else {
		*ppxWoken = NULL;
	}

	return xWritten;
}

static size_t prvReadStreamBytesLocked(
		htStreamBuffer_t *pxSB, void *pvRxData, size_t xBufferLengthBytes, htTCB_t **ppxWoken)
{
	size_t xRead = 0U;
	*ppxWoken = NULL;

	if ((pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U) {
		if (pxSB->uxBytesAvailable >= HT_MESSAGE_LENGTH_BYTES) {
			size_t xMsgLength = 0U;
			prvPeekBytesAtTailLocked(pxSB, &xMsgLength, HT_MESSAGE_LENGTH_BYTES);
			if (xMsgLength > 0U && xMsgLength <= xBufferLengthBytes &&
					pxSB->uxBytesAvailable >= (HT_MESSAGE_LENGTH_BYTES + xMsgLength)) {
				prvAdvanceTailLocked(pxSB, HT_MESSAGE_LENGTH_BYTES);
				prvReadBytesLocked(pxSB, pvRxData, xMsgLength);
				xRead = xMsgLength;
				*ppxWoken = prvUnblockWaitingTask(&(pxSB->pxTaskWaitingToSend));
			}
		}
		return xRead;
	}

	const size_t xAvail = pxSB->uxBytesAvailable;
	if (xAvail > 0U) {
		const size_t xToRead = (xBufferLengthBytes < xAvail) ? xBufferLengthBytes : xAvail;
		prvReadBytesLocked(pxSB, pvRxData, xToRead);
		xRead = xToRead;
		*ppxWoken = prvUnblockWaitingTask(&(pxSB->pxTaskWaitingToSend));
	}

	return xRead;
}

StreamBufferHandle_t htStreamBufferCreate(size_t xBufferSizeBytes, size_t xTriggerLevelBytes)
{
	return prvCreateInternal(xBufferSizeBytes, xTriggerLevelBytes, 0U);
}

StreamBufferHandle_t htStreamBufferCreateStatic(size_t xBufferSizeBytes, size_t xTriggerLevelBytes,
		uint8_t *pucStreamBufferStorageArea, htStreamBuffer_t *pxStaticStreamBuffer)
{
	return prvCreateStaticInternal(
			xBufferSizeBytes, xTriggerLevelBytes, pucStreamBufferStorageArea, pxStaticStreamBuffer, 0U);
}

void htStreamBufferDelete(StreamBufferHandle_t xStreamBuffer)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;
	if (pxSB == NULL) {
		return;
	}

	htEnterCritical();
	if (pxSB->pxTaskWaitingToReceive != NULL) {
		pxSB->pxTaskWaitingToReceive->ucWaitAborted = 1U;
	}
	htTCB_t *pxWokenRx = prvUnblockWaitingTask(&(pxSB->pxTaskWaitingToReceive));
	if (pxSB->pxTaskWaitingToSend != NULL) {
		pxSB->pxTaskWaitingToSend->ucWaitAborted = 1U;
	}
	htTCB_t *pxWokenTx = prvUnblockWaitingTask(&(pxSB->pxTaskWaitingToSend));
	const BaseType_t xYield =
			(prvShouldYieldForWoken(pxWokenRx) == htTRUE || prvShouldYieldForWoken(pxWokenTx) == htTRUE) ? htTRUE
																										 : htFALSE;
	const uint8_t ucFlags = pxSB->ucFlags;
	uint8_t *pucStorage = pxSB->pucBuffer;
	pxSB->pucBuffer = NULL;
	pxSB->uxLength = 0U;
	pxSB->uxBytesAvailable = 0U;
	pxSB->uxHead = 0U;
	pxSB->uxTail = 0U;
	htExitCritical();

	if ((ucFlags & HT_STREAM_FLAG_STATIC) == 0U) {
		if (pucStorage != NULL) {
			htPortFree(pucStorage);
		}
		htPortFree(pxSB);
	}

	if (xYield == htTRUE) {
		htTaskYield();
	}
}

BaseType_t htStreamBufferReset(StreamBufferHandle_t xStreamBuffer)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;
	BaseType_t xStatus = htFAIL;

	if (pxSB == NULL) {
		return htFAIL;
	}

	htEnterCritical();
	if (pxSB->pxTaskWaitingToReceive == NULL && pxSB->pxTaskWaitingToSend == NULL) {
		pxSB->uxHead = 0U;
		pxSB->uxTail = 0U;
		pxSB->uxBytesAvailable = 0U;
		xStatus = htPASS;
	}
	htExitCritical();

	return xStatus;
}

BaseType_t htStreamBufferSetTriggerLevel(StreamBufferHandle_t xStreamBuffer, size_t xTriggerLevel)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;
	BaseType_t xStatus = htFAIL;

	if (pxSB == NULL || xTriggerLevel == 0U || (pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U) {
		return htFAIL;
	}

	htEnterCritical();
	if (xTriggerLevel <= pxSB->uxLength) {
		pxSB->uxTriggerLevelBytes = xTriggerLevel;
		xStatus = htPASS;
	}
	htExitCritical();

	return xStatus;
}

size_t htStreamBufferSend(
		StreamBufferHandle_t xStreamBuffer, const void *pvTxData, size_t xDataLengthBytes, TickType_t xTicksToWait)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;
	const uint8_t *pucData = (const uint8_t *)pvTxData;
	const TickType_t xStartTime = xTickCount;
	TickType_t xRemainingTicks = xTicksToWait;

	if (pxSB == NULL || pucData == NULL || xDataLengthBytes == 0U) {
		return 0U;
	}
	if ((pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U &&
			(xDataLengthBytes > SIZE_MAX - HT_MESSAGE_LENGTH_BYTES ||
					(HT_MESSAGE_LENGTH_BYTES + xDataLengthBytes) > pxSB->uxLength)) {
		return 0U;
	}

	for (;;) {
		htEnterCritical();
		const size_t xSpace = prvSpacesAvailableLocked(pxSB);
		const BaseType_t xCanWrite = ((pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U)
											 ? (xSpace >= (HT_MESSAGE_LENGTH_BYTES + xDataLengthBytes))
											 : (xSpace > 0U);

		if (xCanWrite) {
			htTCB_t *pxWoken = NULL;
			const size_t xWritten = prvWriteStreamBytesLocked(pxSB, pucData, xDataLengthBytes, &pxWoken);
			const BaseType_t xYield = prvShouldYieldForWoken(pxWoken);
			htExitCritical();
			if (xYield == htTRUE) {
				htTaskYield();
			}
			return xWritten;
		}

		if (xRemainingTicks == 0U || prvBlockWaitingTask(&(pxSB->pxTaskWaitingToSend), xRemainingTicks) != htPASS) {
			htExitCritical();
			return 0U;
		}
		htExitCritical();
		htTaskYield();

		if (pxCurrentTCB != NULL && pxCurrentTCB->ucWaitAborted != 0U) {
			pxCurrentTCB->ucWaitAborted = 0U;
			return 0U;
		}

		htEnterCritical();
		if (pxSB->pxTaskWaitingToSend == pxCurrentTCB) {
			pxSB->pxTaskWaitingToSend = NULL;
		}
		if (pxCurrentTCB != NULL && pxCurrentTCB->ppxStreamWaitSlot == &(pxSB->pxTaskWaitingToSend)) {
			pxCurrentTCB->ppxStreamWaitSlot = NULL;
		}
		htExitCritical();

		if (xTicksToWait != htBLOCKED_INDEFINITELY) {
			const TickType_t xElapsed = xTickCount - xStartTime;
			if (xElapsed >= xTicksToWait) {
				htEnterCritical();
				htTCB_t *pxWoken = NULL;
				const size_t xWritten = prvWriteStreamBytesLocked(pxSB, pucData, xDataLengthBytes, &pxWoken);
				const BaseType_t xYield = prvShouldYieldForWoken(pxWoken);
				htExitCritical();
				if (xYield == htTRUE) {
					htTaskYield();
				}
				return xWritten;
			}
			xRemainingTicks = xTicksToWait - xElapsed;
		}
	}
}

size_t htStreamBufferSendFromISR(StreamBufferHandle_t xStreamBuffer, const void *pvTxData, size_t xDataLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;
	const uint8_t *pucData = (const uint8_t *)pvTxData;

	if (pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htFALSE;
	}
	if (pxSB == NULL || pucData == NULL || xDataLengthBytes == 0U) {
		return 0U;
	}

	const UBaseType_t uxSavedStatus = htEnterCriticalFromISR();
	htTCB_t *pxWoken = NULL;
	const size_t xWritten = prvWriteStreamBytesLocked(pxSB, pucData, xDataLengthBytes, &pxWoken);
	if (pxWoken != NULL && (pxCurrentTCB == NULL || pxWoken->uxPriority > pxCurrentTCB->uxPriority) &&
			pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htTRUE;
	}
	htExitCriticalFromISR(uxSavedStatus);

	return xWritten;
}

size_t htStreamBufferReceive(
		StreamBufferHandle_t xStreamBuffer, void *pvRxData, size_t xBufferLengthBytes, TickType_t xTicksToWait)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;
	const TickType_t xStartTime = xTickCount;
	TickType_t xRemainingTicks = xTicksToWait;

	if (pxSB == NULL || pvRxData == NULL || xBufferLengthBytes == 0U) {
		return 0U;
	}

	for (;;) {
		htEnterCritical();
		const size_t xRequiredToRead =
				((pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U) ? HT_MESSAGE_LENGTH_BYTES : pxSB->uxTriggerLevelBytes;
		const BaseType_t xReadyToRead =
				(xRemainingTicks == 0U) ? (pxSB->uxBytesAvailable > 0U) : (pxSB->uxBytesAvailable >= xRequiredToRead);

		if (xReadyToRead) {
			htTCB_t *pxWoken = NULL;
			const size_t xRead = prvReadStreamBytesLocked(pxSB, pvRxData, xBufferLengthBytes, &pxWoken);
			const BaseType_t xYield = prvShouldYieldForWoken(pxWoken);
			htExitCritical();
			if (xYield == htTRUE) {
				htTaskYield();
			}
			return xRead;
		}

		if (xRemainingTicks == 0U || prvBlockWaitingTask(&(pxSB->pxTaskWaitingToReceive), xRemainingTicks) != htPASS) {
			htExitCritical();
			return 0U;
		}
		htExitCritical();
		htTaskYield();

		if (pxCurrentTCB != NULL && pxCurrentTCB->ucWaitAborted != 0U) {
			pxCurrentTCB->ucWaitAborted = 0U;
			return 0U;
		}

		htEnterCritical();
		if (pxSB->pxTaskWaitingToReceive == pxCurrentTCB) {
			pxSB->pxTaskWaitingToReceive = NULL;
		}
		if (pxCurrentTCB != NULL && pxCurrentTCB->ppxStreamWaitSlot == &(pxSB->pxTaskWaitingToReceive)) {
			pxCurrentTCB->ppxStreamWaitSlot = NULL;
		}
		htExitCritical();

		if (xTicksToWait != htBLOCKED_INDEFINITELY) {
			const TickType_t xElapsed = xTickCount - xStartTime;
			if (xElapsed >= xTicksToWait) {
				htEnterCritical();
				htTCB_t *pxWoken = NULL;
				const size_t xRead = prvReadStreamBytesLocked(pxSB, pvRxData, xBufferLengthBytes, &pxWoken);
				const BaseType_t xYield = prvShouldYieldForWoken(pxWoken);
				htExitCritical();
				if (xYield == htTRUE) {
					htTaskYield();
				}
				return xRead;
			}
			xRemainingTicks = xTicksToWait - xElapsed;
		}
	}
}

size_t htStreamBufferReceiveFromISR(StreamBufferHandle_t xStreamBuffer, void *pvRxData, size_t xBufferLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken)
{
	htStreamBuffer_t *pxSB = (htStreamBuffer_t *)xStreamBuffer;

	if (pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htFALSE;
	}
	if (pxSB == NULL || pvRxData == NULL || xBufferLengthBytes == 0U) {
		return 0U;
	}

	const UBaseType_t uxSavedStatus = htEnterCriticalFromISR();
	htTCB_t *pxWoken = NULL;
	const size_t xRead = prvReadStreamBytesLocked(pxSB, pvRxData, xBufferLengthBytes, &pxWoken);
	if (pxWoken != NULL && (pxCurrentTCB == NULL || pxWoken->uxPriority > pxCurrentTCB->uxPriority) &&
			pxHigherPriorityTaskWoken != NULL) {
		*pxHigherPriorityTaskWoken = htTRUE;
	}
	htExitCriticalFromISR(uxSavedStatus);

	return xRead;
}

size_t htStreamBufferBytesAvailable(StreamBufferHandle_t xStreamBuffer)
{
	const htStreamBuffer_t *pxSB = (const htStreamBuffer_t *)xStreamBuffer;
	if (pxSB == NULL) {
		return 0U;
	}

	htEnterCritical();
	const size_t xBytes = pxSB->uxBytesAvailable;
	htExitCritical();
	return xBytes;
}

size_t htStreamBufferSpacesAvailable(StreamBufferHandle_t xStreamBuffer)
{
	const htStreamBuffer_t *pxSB = (const htStreamBuffer_t *)xStreamBuffer;
	if (pxSB == NULL) {
		return 0U;
	}

	htEnterCritical();
	const size_t xSpace = prvSpacesAvailableLocked(pxSB);
	htExitCritical();
	return xSpace;
}

BaseType_t htStreamBufferIsEmpty(StreamBufferHandle_t xStreamBuffer)
{
	const htStreamBuffer_t *pxSB = (const htStreamBuffer_t *)xStreamBuffer;
	if (pxSB == NULL) {
		return htTRUE;
	}

	htEnterCritical();
	const BaseType_t xEmpty = (pxSB->uxBytesAvailable == 0U) ? htTRUE : htFALSE;
	htExitCritical();
	return xEmpty;
}

BaseType_t htStreamBufferIsFull(StreamBufferHandle_t xStreamBuffer)
{
	const htStreamBuffer_t *pxSB = (const htStreamBuffer_t *)xStreamBuffer;
	if (pxSB == NULL) {
		return htFALSE;
	}

	htEnterCritical();
	const size_t xSpace = prvSpacesAvailableLocked(pxSB);
	const BaseType_t xFull = ((pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) != 0U)
									 ? ((xSpace <= HT_MESSAGE_LENGTH_BYTES) ? htTRUE : htFALSE)
									 : ((xSpace == 0U) ? htTRUE : htFALSE);
	htExitCritical();
	return xFull;
}

MessageBufferHandle_t htMessageBufferCreate(size_t xBufferSizeBytes)
{
	return prvCreateInternal(xBufferSizeBytes, 1U, HT_STREAM_FLAG_MESSAGE);
}

MessageBufferHandle_t htMessageBufferCreateStatic(
		size_t xBufferSizeBytes, uint8_t *pucMessageBufferStorageArea, htStreamBuffer_t *pxStaticMessageBuffer)
{
	return prvCreateStaticInternal(
			xBufferSizeBytes, 1U, pucMessageBufferStorageArea, pxStaticMessageBuffer, HT_STREAM_FLAG_MESSAGE);
}

void htMessageBufferDelete(MessageBufferHandle_t xMessageBuffer)
{
	htStreamBufferDelete(xMessageBuffer);
}

BaseType_t htMessageBufferReset(MessageBufferHandle_t xMessageBuffer)
{
	return htStreamBufferReset(xMessageBuffer);
}

size_t htMessageBufferSend(
		MessageBufferHandle_t xMessageBuffer, const void *pvTxData, size_t xDataLengthBytes, TickType_t xTicksToWait)
{
	return htStreamBufferSend(xMessageBuffer, pvTxData, xDataLengthBytes, xTicksToWait);
}

size_t htMessageBufferSendFromISR(MessageBufferHandle_t xMessageBuffer, const void *pvTxData, size_t xDataLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken)
{
	return htStreamBufferSendFromISR(xMessageBuffer, pvTxData, xDataLengthBytes, pxHigherPriorityTaskWoken);
}

size_t htMessageBufferReceive(
		MessageBufferHandle_t xMessageBuffer, void *pvRxData, size_t xBufferLengthBytes, TickType_t xTicksToWait)
{
	return htStreamBufferReceive(xMessageBuffer, pvRxData, xBufferLengthBytes, xTicksToWait);
}

size_t htMessageBufferReceiveFromISR(MessageBufferHandle_t xMessageBuffer, void *pvRxData, size_t xBufferLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken)
{
	return htStreamBufferReceiveFromISR(xMessageBuffer, pvRxData, xBufferLengthBytes, pxHigherPriorityTaskWoken);
}

size_t htMessageBufferSpaceAvailable(MessageBufferHandle_t xMessageBuffer)
{
	const size_t xRawSpace = htStreamBufferSpacesAvailable(xMessageBuffer);
	return (xRawSpace > HT_MESSAGE_LENGTH_BYTES) ? (xRawSpace - HT_MESSAGE_LENGTH_BYTES) : 0U;
}

size_t htMessageBufferNextLengthBytes(MessageBufferHandle_t xMessageBuffer)
{
	const htStreamBuffer_t *pxSB = (const htStreamBuffer_t *)xMessageBuffer;
	size_t xLength = 0U;

	if (pxSB == NULL || (pxSB->ucFlags & HT_STREAM_FLAG_MESSAGE) == 0U) {
		return 0U;
	}

	htEnterCritical();
	if (pxSB->uxBytesAvailable >= HT_MESSAGE_LENGTH_BYTES) {
		prvPeekBytesAtTailLocked(pxSB, &xLength, HT_MESSAGE_LENGTH_BYTES);
	}
	htExitCritical();

	return xLength;
}

BaseType_t htMessageBufferIsEmpty(MessageBufferHandle_t xMessageBuffer)
{
	return htStreamBufferIsEmpty(xMessageBuffer);
}

BaseType_t htMessageBufferIsFull(MessageBufferHandle_t xMessageBuffer)
{
	return htStreamBufferIsFull(xMessageBuffer);
}

#else

typedef int htStreamBufferDummy_t;

#endif /* configUSE_STREAM_BUFFERS */
