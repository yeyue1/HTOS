/**
 * @file htosAdaptation.h
 * @brief HTOS 适配 mCoreDump 的公开接口与输出钩子。
 */
#ifndef HTOS_COREDUMP_ADAPTATION_H
#define HTOS_COREDUMP_ADAPTATION_H

#include "htconsole.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 注入控制台设备抽象对象（依赖倒置）。
 *
 * 传非 NULL 后，CoreDump 恐慌输出优先走 pxConsole->writePanic（缺省回退 write）；
 * 传 NULL 时回退到弱符号 mcd_htos_write()。
 */
void mcd_htos_set_console(const htConsoleDevice_t *pxConsole);

/** @brief 弱符号串口/恐慌输出钩子，应用层提供同名强符号即可接管输出。 */
void mcd_htos_write(const char *buf, size_t len);

/** @brief 零 printf 的轻量格式化输出实现，供 mcd_print / mcd_println 使用。 */
void mcd_htos_printf(const char *fmt, ...);

/** @brief 初始化 HTOS mCoreDump 子系统。 */
int mcd_htos_init(void);

/** @brief 生成全任务 ELF CoreDump 并通过串口输出。 */
int mcd_dump_serial(void);

/** @brief 生成全任务 ELF CoreDump 并存入静态内存缓冲区。 */
int mcd_dump_memory(void);

/** @brief 触发一次内存访问故障测试（用于调试 HardFault 链路）。 */
void mcd_test_fault(void);

/** @brief 触发一次断言失败测试。 */
void mcd_test_assert(void);

/** @brief 执行测试命令："SERIAL" / "MEMORY" / "ASSERT" / "FAULT"。 */
int mcd_test_htos(const char *command);

#ifdef __cplusplus
}
#endif

#endif /* HTOS_COREDUMP_ADAPTATION_H */
