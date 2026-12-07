/**
 * @file htstreambuf.h
 * @brief 单生产者-单消费者（SPSC）流缓冲区与消息缓冲区接口（受 configUSE_STREAM_BUFFERS 控制）。
 *
 * - StreamBuffer 面向连续变长字节流（串口 RX/TX 流水线、音频/DMA 分块），支持触发水位
 *   `xTriggerLevelBytes`，减少高频小包的无效上下文切换。
 * - MessageBuffer 在 StreamBuffer 之上增加定长 `size_t` 帧头，保证每条变长消息边界完整：
 *   接收端缓冲区小于下一条消息长度时不消费该帧并返回 0。
 * - 专为单生产者-单消费者优化：相比通用 Queue 的双向优先级等待链表更紧凑。
 */
#ifndef HT_STREAM_BUF_H
#define HT_STREAM_BUF_H

#include <stddef.h>

#include "htconfig.h"
#include "httask.h"
#include "httypes.h"

/**
 * @brief 流缓冲区控制块，公开布局供静态创建（htStreamBufferCreateStatic）使用。
 */
typedef struct htStreamBufferDefinition {
	size_t uxHead; /**< 写偏移（字节） */
	size_t uxTail; /**< 读偏移（字节） */
	size_t uxLength; /**< 缓冲区总容量（字节） */
	size_t uxBytesAvailable; /**< 当前可读字节数 */
	size_t uxTriggerLevelBytes; /**< 唤醒接收任务的最小字节阈值 */
	htTCB_t *volatile pxTaskWaitingToReceive; /**< 阻塞等待读取的唯一消费者任务 */
	htTCB_t *volatile pxTaskWaitingToSend; /**< 阻塞等待空间的唯一生产者任务 */
	uint8_t *pucBuffer; /**< 底层字节环形存储区 */
	uint8_t ucFlags; /**< 内部标志位（静态存储标记 / 消息缓冲区模式标记） */
} htStreamBuffer_t;

/** @brief 流缓冲区句柄。 */
typedef htStreamBuffer_t *StreamBufferHandle_t;

/** @brief 消息缓冲区句柄（与 StreamBuffer 共用底层控制块结构）。 */
typedef htStreamBuffer_t *MessageBufferHandle_t;

#if (configUSE_STREAM_BUFFERS == 1)

/**
 * @brief 动态创建流缓冲区。
 *
 * @param[in] xBufferSizeBytes 缓冲区总字节容量，必须大于 0。
 * @param[in] xTriggerLevelBytes 接收唤醒阈值（0 自动按 1 处理，不得超过总容量）。
 * @return 成功返回句柄，参数非法或内存不足返回 NULL。
 */
StreamBufferHandle_t htStreamBufferCreate(size_t xBufferSizeBytes, size_t xTriggerLevelBytes);

/**
 * @brief 静态创建流缓冲区（使用调用者提供的存储区与控制块）。
 */
StreamBufferHandle_t htStreamBufferCreateStatic(size_t xBufferSizeBytes, size_t xTriggerLevelBytes,
		uint8_t *pucStreamBufferStorageArea, htStreamBuffer_t *pxStaticStreamBuffer);

/** @brief 删除流缓冲区；静态创建实例仅复位字段不释放外部内存。 */
void htStreamBufferDelete(StreamBufferHandle_t xStreamBuffer);

/**
 * @brief 复位流缓冲区状态并清空已缓冲数据。
 *
 * @return 无任务阻塞在其上时复位并返回 htPASS；有任务正在阻塞等待时返回 htFAIL。
 */
BaseType_t htStreamBufferReset(StreamBufferHandle_t xStreamBuffer);

/** @brief 动态调整接收触发阈值（须在 1 .. uxLength 之间）。 */
BaseType_t htStreamBufferSetTriggerLevel(StreamBufferHandle_t xStreamBuffer, size_t xTriggerLevel);

/**
 * @brief 向流缓冲区写入数据，空间不足时可按 `xTicksToWait` 阻塞等待。
 *
 * @return 实际写入的字节数（0 表示无空间、超时或已有另一任务在等待发送）。
 */
size_t htStreamBufferSend(
		StreamBufferHandle_t xStreamBuffer, const void *pvTxData, size_t xDataLengthBytes, TickType_t xTicksToWait);

/** @brief 中断上下文向流缓冲区写入数据，绝不阻塞。 */
size_t htStreamBufferSendFromISR(StreamBufferHandle_t xStreamBuffer, const void *pvTxData, size_t xDataLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken);

/**
 * @brief 从流缓冲区读取最多 `xBufferLengthBytes` 字节，数据不足触发水位时可阻塞等待。
 *
 * @return 实际读出的字节数；超时后若缓冲区已有零星字节仍会尽量读出并返回其字节数。
 */
size_t htStreamBufferReceive(
		StreamBufferHandle_t xStreamBuffer, void *pvRxData, size_t xBufferLengthBytes, TickType_t xTicksToWait);

/** @brief 中断上下文从流缓冲区读取数据，绝不阻塞。 */
size_t htStreamBufferReceiveFromISR(StreamBufferHandle_t xStreamBuffer, void *pvRxData, size_t xBufferLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken);

/** @brief 查询流缓冲区中当前可读字节数。 */
size_t htStreamBufferBytesAvailable(StreamBufferHandle_t xStreamBuffer);

/** @brief 查询流缓冲区中当前剩余可写字节数。 */
size_t htStreamBufferSpacesAvailable(StreamBufferHandle_t xStreamBuffer);

/** @brief 判断流缓冲区是否为空。 */
BaseType_t htStreamBufferIsEmpty(StreamBufferHandle_t xStreamBuffer);

/** @brief 判断流缓冲区是否已满。 */
BaseType_t htStreamBufferIsFull(StreamBufferHandle_t xStreamBuffer);

/** @brief 动态创建变长消息缓冲区（总容量需容纳 `sizeof(size_t)` 帧头 + 消息负载）。 */
MessageBufferHandle_t htMessageBufferCreate(size_t xBufferSizeBytes);

/** @brief 静态创建变长消息缓冲区。 */
MessageBufferHandle_t htMessageBufferCreateStatic(
		size_t xBufferSizeBytes, uint8_t *pucMessageBufferStorageArea, htStreamBuffer_t *pxStaticMessageBuffer);

/** @brief 删除消息缓冲区。 */
void htMessageBufferDelete(MessageBufferHandle_t xMessageBuffer);

/** @brief 复位消息缓冲区（有阻塞任务时返回 htFAIL）。 */
BaseType_t htMessageBufferReset(MessageBufferHandle_t xMessageBuffer);

/** @brief 发送一条完整的变长消息；要么整条写入，要么等待/失败返回 0。 */
size_t htMessageBufferSend(
		MessageBufferHandle_t xMessageBuffer, const void *pvTxData, size_t xDataLengthBytes, TickType_t xTicksToWait);

/** @brief 中断上下文发送一条完整变长消息。 */
size_t htMessageBufferSendFromISR(MessageBufferHandle_t xMessageBuffer, const void *pvTxData, size_t xDataLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken);

/**
 * @brief 接收下一条完整消息；若接收缓冲区小于该消息长度则保留消息原样并返回 0。
 */
size_t htMessageBufferReceive(
		MessageBufferHandle_t xMessageBuffer, void *pvRxData, size_t xBufferLengthBytes, TickType_t xTicksToWait);

/** @brief 中断上下文接收下一条完整消息。 */
size_t htMessageBufferReceiveFromISR(MessageBufferHandle_t xMessageBuffer, void *pvRxData, size_t xBufferLengthBytes,
		BaseType_t *pxHigherPriorityTaskWoken);

/** @brief 查询当前可写入的最大单条消息负载字节数（已扣除帧头开销）。 */
size_t htMessageBufferSpaceAvailable(MessageBufferHandle_t xMessageBuffer);

/** @brief 查看下一条待读取消息的负载长度（无消息返回 0）。 */
size_t htMessageBufferNextLengthBytes(MessageBufferHandle_t xMessageBuffer);

/** @brief 判断消息缓冲区是否为空。 */
BaseType_t htMessageBufferIsEmpty(MessageBufferHandle_t xMessageBuffer);

/** @brief 判断消息缓冲区是否已无法继续容纳带帧头的最小消息。 */
BaseType_t htMessageBufferIsFull(MessageBufferHandle_t xMessageBuffer);

#endif /* configUSE_STREAM_BUFFERS */

#endif /* HT_STREAM_BUF_H */
