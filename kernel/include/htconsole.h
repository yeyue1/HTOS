/**
 * @file htconsole.h
 * @brief HTOS 控制台字符设备虚函数表抽象（依赖倒置 / C-OOD 接口）。
 *
 * 为上层组件（LetterShell、mCoreDump 等）提供与具体板级串口/RS485/RTT/主机测试桩
 * 完全解耦的统一字符设备契约，遵循“高层组件依赖抽象、BSP 提供实现并由应用层注入”
 * 的面向对象设计原则。本头文件零 HAL 依赖、零动态内存开销。
 */
#ifndef HT_CONSOLE_H
#define HT_CONSOLE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 控制台设备操作虚函数表（VTable）。
 *
 * 任何可选回调均可置为 NULL，对应的辅助内联函数会做安全空判退化。
 */
typedef struct htConsoleOps {
	/** @brief 常规上下文写入 uxLen 字节，返回实际接收/发送的字节数。 */
	size_t (*write)(void *pvCtx, const char *pcData, size_t uxLen);
	/** @brief 非阻塞读取最多 uxLen 字节到 pcBuf，返回实际读取字节数。 */
	size_t (*read)(void *pvCtx, char *pcBuf, size_t uxLen);
	/** @brief HardFault/停机/关中断恐慌路径直写（绕过锁与异步队列），可为 NULL。 */
	void (*writePanic)(void *pvCtx, const char *pcData, size_t uxLen);
	/** @brief 获取多段输出互斥锁（防周期日志穿插），可为 NULL。 */
	void (*lock)(void *pvCtx);
	/** @brief 释放多段输出互斥锁，可为 NULL。 */
	void (*unlock)(void *pvCtx);
} htConsoleOps_t;

/**
 * @brief 控制台设备对象句柄（VTable 指针 + 设备实例私有上下文）。
 */
typedef struct htConsoleDevice {
	const htConsoleOps_t *pxOps; /**< 操作虚函数表指针 */
	void *pvContext; /**< 底层驱动私有实例指针，无状态单例可为 NULL */
} htConsoleDevice_t;

/** @brief 向控制台设备常规写入数据。 */
static inline size_t htConsoleWrite(const htConsoleDevice_t *pxDev, const char *pcData, size_t uxLen)
{
	if ((pxDev == NULL) || (pxDev->pxOps == NULL) || (pxDev->pxOps->write == NULL) || (pcData == NULL) ||
			(uxLen == 0U)) {
		return 0U;
	}
	return pxDev->pxOps->write(pxDev->pvContext, pcData, uxLen);
}

/** @brief 从控制台设备非阻塞读取数据。 */
static inline size_t htConsoleRead(const htConsoleDevice_t *pxDev, char *pcBuf, size_t uxLen)
{
	if ((pxDev == NULL) || (pxDev->pxOps == NULL) || (pxDev->pxOps->read == NULL) || (pcBuf == NULL) || (uxLen == 0U)) {
		return 0U;
	}
	return pxDev->pxOps->read(pxDev->pvContext, pcBuf, uxLen);
}

/**
 * @brief 恐慌路径直写数据；若驱动未单独实现 writePanic，则自动回退到常规 write。
 */
static inline void htConsoleWritePanic(const htConsoleDevice_t *pxDev, const char *pcData, size_t uxLen)
{
	if ((pxDev == NULL) || (pxDev->pxOps == NULL) || (pcData == NULL) || (uxLen == 0U)) {
		return;
	}
	if (pxDev->pxOps->writePanic != NULL) {
		pxDev->pxOps->writePanic(pxDev->pvContext, pcData, uxLen);
	} else if (pxDev->pxOps->write != NULL) {
		(void)pxDev->pxOps->write(pxDev->pvContext, pcData, uxLen);
	}
}

/** @brief 获取控制台输出锁（若底层未提供则安全空操作）。 */
static inline void htConsoleLock(const htConsoleDevice_t *pxDev)
{
	if ((pxDev != NULL) && (pxDev->pxOps != NULL) && (pxDev->pxOps->lock != NULL)) {
		pxDev->pxOps->lock(pxDev->pvContext);
	}
}

/** @brief 释放控制台输出锁（若底层未提供则安全空操作）。 */
static inline void htConsoleUnlock(const htConsoleDevice_t *pxDev)
{
	if ((pxDev != NULL) && (pxDev->pxOps != NULL) && (pxDev->pxOps->unlock != NULL)) {
		pxDev->pxOps->unlock(pxDev->pvContext);
	}
}

#ifdef __cplusplus
}
#endif

#endif /* HT_CONSOLE_H */
