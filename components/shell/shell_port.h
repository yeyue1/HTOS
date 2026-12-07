/**
 * @file shell_port.h
 * @brief Letter Shell 移植层头文件 for HTOS（HAL-free、零堆、零 printf）。
 */

#ifndef SHELL_PORT_H
#define SHELL_PORT_H

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#endif
#include "shell.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "htconsole.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 注入控制台设备抽象对象（依赖倒置）。
 *
 * 传非 NULL 后，Shell 的读写与加锁优先走 pxConsole 虚函数表；传 NULL 恢复为弱符号钩子回退。
 */
void shellPortSetConsole(const htConsoleDevice_t *pxConsole);

/** @brief 弱符号输出钩子：向终端发送 len 字节。 */
uint16_t htShellPortWrite(const char *data, uint16_t len);

/** @brief 弱符号输入钩子：非阻塞读取最多 len 字节到 data，返回实际字节数。 */
uint16_t htShellPortRead(char *data, uint16_t len);

/** @brief 弱符号 LED 控制钩子（state != 0 点亮，0 熄灭）。 */
void htShellPortLedSet(int state);

/** @brief 弱符号输出加锁/解锁钩子，防止命令行多段输出被周期日志穿插。 */
void htShellPortLock(void);
void htShellPortUnlock(void);

/** @brief 初始化 LetterShell 实例，返回 0 表示成功。 */
int shellPortInit(void);

/** @brief 静态创建事件驱动 Shell 任务（依赖 htTaskCreateStatic），返回 0 表示成功。 */
int shellPortCreateTask(void);

/** @brief 在串口 RX 中断里调用，立即唤醒 Shell 任务处理新输入字符。 */
void shellPortNotifyRxFromISR(void);

/** @brief 单步排空可读字符并交给 shellHandler（供测试或无任务循环复用）。 */
uint32_t shellPortPollOnce(void);

/** @brief 暴露全局 Shell 实例指针供测试或诊断使用。 */
Shell *shellPortGetInstance(void);

/* 内置 HTOS 诊断命令 */
int shellSysInfoCmd(int argc, char *argv[]);
int shellPsCmd(int argc, char *argv[]);
int shellMemCmd(int argc, char *argv[]);
int shellLatCmd(int argc, char *argv[]);
int shellSchedCmd(int argc, char *argv[]);
int shellLedCmd(int argc, char *argv[]);
#if defined(MCD_OS_HTOS) && (MCD_OS_HTOS == 1)
int shellCoredumpCmd(int argc, char *argv[]);
#endif

#ifdef __cplusplus
}
#endif

#endif /* SHELL_PORT_H */
