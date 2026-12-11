/**
 * @file shell_port.c
 * @brief Letter Shell 移植层实现 for HTOS（HAL-free、零堆、零 printf、事件驱动阻塞）。
 */

#include "shell_port.h"
#include "htconfig.h"
#include "htlatency.h"
#include "htmem.h"
#include "htPort.h"
#include "htschedpolicy.h"
#include "httask.h"
#include "htutils.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(MCD_OS_HTOS) && (MCD_OS_HTOS == 1)
#include "htosAdaptation.h"
#endif

#ifndef SHELL_PORT_LINE_BUF_BYTES
#define SHELL_PORT_LINE_BUF_BYTES 256U
#endif

#ifndef SHELL_PORT_TASK_STACK_WORDS
#define SHELL_PORT_TASK_STACK_WORDS 256U
#endif

#ifndef SHELL_PORT_TASK_PRIORITY
#define SHELL_PORT_TASK_PRIORITY HT_LOW_TASK
#endif

static Shell s_shell;
static char s_shell_buffer[SHELL_PORT_LINE_BUF_BYTES];
static const htConsoleDevice_t *s_console = NULL;

static TaskHandle_t s_shell_task = NULL;
static htTCB_t s_shell_tcb;
static StackType_t s_shell_stack[SHELL_PORT_TASK_STACK_WORDS];

void shellPortSetConsole(const htConsoleDevice_t *pxConsole)
{
	s_console = pxConsole;
}

/* -------------------------------------------------------------------------- */
/* 弱符号板级/宿主 I/O 桥接钩子                                               */
/* -------------------------------------------------------------------------- */

__attribute__((weak)) uint16_t htShellPortWrite(const char *data, uint16_t len)
{
	(void)data;
	return len;
}

__attribute__((weak)) uint16_t htShellPortRead(char *data, uint16_t len)
{
	(void)data;
	(void)len;
	return 0U;
}

__attribute__((weak)) void htShellPortLedSet(int state)
{
	(void)state;
}

__attribute__((weak)) void htShellPortLock(void) {}

__attribute__((weak)) void htShellPortUnlock(void) {}

/* -------------------------------------------------------------------------- */
/* LetterShell 读写适配器（优先走注入的 htConsoleDevice_t，未注入时回退弱钩子） */
/* -------------------------------------------------------------------------- */

static uint16_t prv_port_write(const char *data, uint16_t len)
{
	if ((data == NULL) || (len == 0U)) {
		return 0U;
	}
	if (s_console != NULL) {
		return (uint16_t)htConsoleWrite(s_console, data, (size_t)len);
	}
	return htShellPortWrite(data, len);
}

static uint16_t prv_port_read(char *data, uint16_t len)
{
	if ((data == NULL) || (len == 0U)) {
		return 0U;
	}
	if (s_console != NULL) {
		return (uint16_t)htConsoleRead(s_console, data, (size_t)len);
	}
	return htShellPortRead(data, len);
}

static void prv_port_lock(void)
{
	if (s_console != NULL) {
		htConsoleLock(s_console);
	} else {
		htShellPortLock();
	}
}

static void prv_port_unlock(void)
{
	if (s_console != NULL) {
		htConsoleUnlock(s_console);
	} else {
		htShellPortUnlock();
	}
}

static signed short prv_shell_read_adapter(char *data, unsigned short len)
{
	return (signed short)prv_port_read(data, (uint16_t)len);
}

static signed short prv_shell_write_adapter(char *data, unsigned short len)
{
	return (signed short)prv_port_write(data, (uint16_t)len);
}

static int prv_shell_lock_adapter(Shell *shell)
{
	(void)shell;
	prv_port_lock();
	return 0;
}

static int prv_shell_unlock_adapter(Shell *shell)
{
	(void)shell;
	prv_port_unlock();
	return 0;
}

/* -------------------------------------------------------------------------- */
/* 零 printf 定点格式化辅助                                                   */
/* -------------------------------------------------------------------------- */

static void prv_out_buf(const char *text, size_t len)
{
	if ((text != NULL) && (len > 0U)) {
		(void)prv_port_write(text, (uint16_t)len);
	}
}

static void prv_out_str(const char *text)
{
	if (text != NULL) {
		prv_out_buf(text, strlen(text));
	}
}

static void prv_out_u32(uint32_t value)
{
	char digits[10];
	size_t count = 0U;

	do {
		digits[count] = (char)('0' + (char)(value % 10U));
		count++;
		value /= 10U;
	} while (value != 0U);

	while (count > 0U) {
		count--;
		prv_out_buf(&digits[count], 1U);
	}
}

/* -------------------------------------------------------------------------- */
/* 初始化、事件驱动任务与 RX 唤醒                                             */
/* -------------------------------------------------------------------------- */

static void prv_shell_task(void *argument)
{
	(void)argument;

	for (;;) {
		(void)shellPortPollOnce();
		(void)htTaskNotifyTake(htTRUE, htBLOCKED_INDEFINITELY);
	}
}

int shellPortInit(void)
{
	s_shell.write = prv_shell_write_adapter;
	s_shell.read = prv_shell_read_adapter;
#if SHELL_USING_LOCK == 1
	s_shell.lock = prv_shell_lock_adapter;
	s_shell.unlock = prv_shell_unlock_adapter;
#endif
	shellInit(&s_shell, s_shell_buffer, (unsigned short)sizeof(s_shell_buffer));
	return 0;
}

int shellPortCreateTask(void)
{
	if (s_shell_task != NULL) {
		return 0;
	}

	s_shell_task = htTaskCreateStatic(prv_shell_task, "shell", (uint16_t)SHELL_PORT_TASK_STACK_WORDS, NULL,
			(UBaseType_t)SHELL_PORT_TASK_PRIORITY, s_shell_stack, &s_shell_tcb);
	return (s_shell_task != NULL) ? 0 : -1;
}

void shellPortNotifyRxFromISR(void)
{
	BaseType_t xHigherPriorityTaskWoken = htFALSE;

	if (s_shell_task != NULL) {
		(void)htTaskNotifyGiveFromISR(s_shell_task, &xHigherPriorityTaskWoken);
		htPortYieldFromISR(xHigherPriorityTaskWoken);
	}
}

uint32_t shellPortPollOnce(void)
{
	char ch;
	uint32_t processed = 0U;

	while (prv_port_read(&ch, 1U) == 1U) {
		shellHandler(&s_shell, ch);
		processed++;
	}
	return processed;
}

Shell *shellPortGetInstance(void)
{
	return &s_shell;
}

/* -------------------------------------------------------------------------- */
/* 内置 HTOS 诊断命令                                                         */
/* -------------------------------------------------------------------------- */

int shellSysInfoCmd(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

	const htTCB_t *cur = (const htTCB_t *)htTaskGetCurrentTaskHandle();
	const htSchedPolicy_t *policy = htSchedGetPolicy();

	prv_out_str("=== HTOS System Info ===\r\n");
	prv_out_str("tick=");
	prv_out_u32((uint32_t)xTickCount);
	prv_out_str(" tasks=");
	prv_out_u32((uint32_t)uxCurrentNumberOfTasks);
	prv_out_str(" cur=");
	prv_out_str((cur != NULL) ? cur->pcTaskName : "none");
	prv_out_str(" policy=");
	prv_out_str((policy != NULL && policy->pcName != NULL) ? policy->pcName : "unknown");
	prv_out_str("\r\n");

	prv_out_str("cpu=");
	prv_out_u32(htGetCPUUsage());
	prv_out_str("% idle=");
	prv_out_u32(htGetIdleRunTimePercent());
	prv_out_str("% heap_free=");
	prv_out_u32((uint32_t)htGetFreeHeapSize());
	prv_out_str(" heap_min=");
	prv_out_u32((uint32_t)htGetMinimumEverFreeHeapSize());
	prv_out_str(" msp_free=");
	prv_out_u32((uint32_t)htGetISRStackHighWaterMark());
	prv_out_str("w\r\n");

#if (configUSE_TICKLESS_IDLE != 0)
	prv_out_str("tickless sleeps=");
	prv_out_u32(htTicklessGetSleepCount());
	prv_out_str(" suppressed_ticks=");
	prv_out_u32(htTicklessGetSuppressedTicks());
	prv_out_str("\r\n");
#endif

	return 0;
}

int shellPsCmd(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

#if (configUSE_STATS_FORMATTING_FUNCTIONS == 1)
	char buf[224];
	const size_t used = htTaskList(buf, sizeof(buf));
	prv_out_buf(buf, used);
#else
	const htTCB_t *cur = (const htTCB_t *)htTaskGetCurrentTaskHandle();
	prv_out_str("htTaskList disabled (configUSE_STATS_FORMATTING_FUNCTIONS=0); cur=");
	prv_out_str((cur != NULL) ? cur->pcTaskName : "none");
	prv_out_str(" tasks=");
	prv_out_u32((uint32_t)uxCurrentNumberOfTasks);
	prv_out_str("\r\n");
#endif
	return 0;
}

int shellLatCmd(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

#if (configUSE_LATENCY_STATS == 1)
	htLatencySnapshot_t snap;
	htLatencyGetSnapshot(&snap);

	const uint32_t crit_avg = htLatencyAverageUs(snap.ullCriticalTotalCycles, snap.ulCriticalCount);
	const uint32_t tick_avg = htLatencyAverageUs(snap.ullTickTotalCycles, snap.ulTickCount);

	prv_out_str("[lat] crit_max=");
	prv_out_u32(htLatencyCyclesToUs(snap.ulCriticalMaxCycles));
	prv_out_str("us avg=");
	prv_out_u32(crit_avg);
	prv_out_str("us n=");
	prv_out_u32(snap.ulCriticalCount);
	prv_out_str(" over64=");
	prv_out_u32(snap.aulCriticalBuckets[HT_LATENCY_BUCKET_COUNT - 1U]);
	prv_out_str(" tick_max=");
	prv_out_u32(htLatencyCyclesToUs(snap.ulTickMaxCycles));
	prv_out_str("us avg=");
	prv_out_u32(tick_avg);
	prv_out_str("us\r\n");
#else
	prv_out_str("Latency stats disabled (configUSE_LATENCY_STATS=0)\r\n");
#endif
	return 0;
}

int shellMemCmd(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

	htHeapStats_t stats;
	htGetHeapStats(&stats);
	const BaseType_t ok = htHeapCheckIntegrity();

	prv_out_str("[mem] total=");
	prv_out_u32((uint32_t)stats.uxTotalBytes);
	prv_out_str(" free=");
	prv_out_u32((uint32_t)stats.uxFreeBytes);
	prv_out_str(" min=");
	prv_out_u32((uint32_t)stats.uxMinEverFreeBytes);
	prv_out_str(" largest=");
	prv_out_u32((uint32_t)stats.uxLargestFreeBlock);
	prv_out_str(" used_blk=");
	prv_out_u32(stats.ulUsedBlockCount);
	prv_out_str(" free_blk=");
	prv_out_u32(stats.ulFreeBlockCount);
	prv_out_str(" frag=");
	prv_out_u32(stats.ulFragmentPct);
	prv_out_str("% integrity=");
	prv_out_str((ok == htPASS) ? "OK\r\n" : "FAIL\r\n");
	return (ok == htPASS) ? 0 : -1;
}

int shellSchedCmd(int argc, char *argv[])
{
	if (argc < 2) {
		const htSchedPolicy_t *policy = htSchedGetPolicy();
		prv_out_str("policy=");
		prv_out_str((policy != NULL && policy->pcName != NULL) ? policy->pcName : "unknown");
		prv_out_str("\r\n");
		return 0;
	}

	const char *arg = argv[1];
	const htSchedPolicy_t *target = NULL;
	if (strcmp(arg, "fp") == 0) {
		target = &htSchedPolicyFixedPriority;
	}
#if (configUSE_SCHED_POLICY_FAIR_SHARE == 1)
	else if (strcmp(arg, "fs") == 0) {
		target = &htSchedPolicyFairShare;
	}
#endif
#if (configUSE_SCHED_POLICY_EDF == 1)
	else if (strcmp(arg, "edf") == 0) {
		target = &htSchedPolicyEdf;
	}
#endif

	if ((target != NULL) && (htSchedSetPolicy(target) == htPASS)) {
		prv_out_str("sched -> ");
		prv_out_str(target->pcName);
		prv_out_str("\r\n");
		return 0;
	}

	prv_out_str("Usage: sched [fp");
#if (configUSE_SCHED_POLICY_FAIR_SHARE == 1)
	prv_out_str("|fs");
#endif
#if (configUSE_SCHED_POLICY_EDF == 1)
	prv_out_str("|edf");
#endif
	prv_out_str("]\r\n");
	return -1;
}

int shellLedCmd(int argc, char *argv[])
{
	if (argc < 2) {
		prv_out_str("Usage: led [0|1]\r\n");
		return -1;
	}

	if (strcmp(argv[1], "1") == 0) {
		htShellPortLedSet(1);
		prv_out_str("LED ON\r\n");
		return 0;
	}
	if (strcmp(argv[1], "0") == 0) {
		htShellPortLedSet(0);
		prv_out_str("LED OFF\r\n");
		return 0;
	}

	prv_out_str("Usage: led [0|1]\r\n");
	return -1;
}

#if defined(MCD_OS_HTOS) && (MCD_OS_HTOS == 1)
int shellCoredumpCmd(int argc, char *argv[])
{
	(void)argc;
	(void)argv;
	return mcd_dump_serial();
}
#endif
