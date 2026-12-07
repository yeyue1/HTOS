/*
 * Copyright (c) 2025, HTOS Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2025-08-29     yeyue        HTOS OS abstraction layer for mCoreDump
 */

#include "htosAdaptation.h"
#ifndef PKG_USING_MCOREDUMP_ARCH_ARMV7M
#define PKG_USING_MCOREDUMP_ARCH_ARMV7M 1
#endif
#include "coredump.h"
#include "mcd_arch_interface.h"
#include "htconfig.h"
#include "htkernel_internal.h"
#include "htlist.h"
#include "httask.h"
#include "httrace.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if (configUSE_TRACE_FACILITY != 1)
#error "mCoreDump HTOS adaptation requires configUSE_TRACE_FACILITY == 1"
#endif

#ifndef MCD_SRAM_START
#define MCD_SRAM_START ((uintptr_t)0x20000000UL)
#endif

#ifndef MCD_SRAM_END
#define MCD_SRAM_END ((uintptr_t)0x20005000UL)
#endif

#ifndef MCD_MAIN_MEM_DUMP_SIZE
#define MCD_MAIN_MEM_DUMP_SIZE 512U
#endif

#if defined(__CC_ARM)
__asm static void prv_disable_irq_keil(void){cpsid i bx lr}
#define MCD_DISABLE_IRQ_RAW() prv_disable_irq_keil()
#else
#define MCD_DISABLE_IRQ_RAW() ((void)htPortEnterAtomicRaw())
#endif

/* -------------------------------------------------------------------------- */
/* 零 printf 轻量格式化输出                                                   */
/* -------------------------------------------------------------------------- */

static const htConsoleDevice_t *s_mcd_console = NULL;

void mcd_htos_set_console(const htConsoleDevice_t *pxConsole)
{
	s_mcd_console = pxConsole;
}

MCD_WEAK void mcd_htos_write(const char *buf, size_t len)
{
	(void)len;
	if (buf != NULL) {
		htTrace(buf);
	}
}

typedef struct {
	char buf[128];
	size_t len;
} mcd_fmt_buf_t;

static void prv_fmt_flush(mcd_fmt_buf_t *fb)
{
	if (fb->len > 0U) {
		fb->buf[fb->len] = '\0';
		if (s_mcd_console != NULL) {
			htConsoleWritePanic(s_mcd_console, fb->buf, fb->len);
		} else {
			mcd_htos_write(fb->buf, fb->len);
		}
		fb->len = 0U;
	}
}

static void prv_fmt_putc(mcd_fmt_buf_t *fb, char c)
{
	if (fb->len >= (sizeof(fb->buf) - 1U)) {
		prv_fmt_flush(fb);
	}
	fb->buf[fb->len] = c;
	fb->len++;
}

static void prv_fmt_puts(mcd_fmt_buf_t *fb, const char *s)
{
	const char *p = (s != NULL) ? s : "(null)";
	while (*p != '\0') {
		prv_fmt_putc(fb, *p);
		p++;
	}
}

static void prv_fmt_uint(mcd_fmt_buf_t *fb, uint32_t val, uint32_t base, uint8_t width, char pad, int uppercase)
{
	char digits[16];
	size_t count = 0U;
	const char *hex = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";

	do {
		digits[count] = hex[val % base];
		count++;
		val /= base;
	} while (val != 0U && count < sizeof(digits));

	while (count < (size_t)width) {
		prv_fmt_putc(fb, pad);
		width--;
	}
	while (count > 0U) {
		count--;
		prv_fmt_putc(fb, digits[count]);
	}
}

static void prv_fmt_int(mcd_fmt_buf_t *fb, int32_t val, uint8_t width, char pad)
{
	if (val < 0) {
		uint32_t mag = (uint32_t)(-(val + 1)) + 1U;
		prv_fmt_putc(fb, '-');
		if (width > 0U) {
			width--;
		}
		prv_fmt_uint(fb, mag, 10U, width, pad, 0);
	} else {
		prv_fmt_uint(fb, (uint32_t)val, 10U, width, pad, 0);
	}
}

void mcd_htos_printf(const char *fmt, ...)
{
	mcd_fmt_buf_t fb;
	va_list ap;

	if (fmt == NULL) {
		return;
	}

	fb.len = 0U;
	va_start(ap, fmt);
	while (*fmt != '\0') {
		if (*fmt != '%') {
			prv_fmt_putc(&fb, *fmt);
			fmt++;
			continue;
		}
		fmt++;
		if (*fmt == '\0') {
			break;
		}

		char pad = ' ';
		uint8_t width = 0U;
		if (*fmt == '0') {
			pad = '0';
			fmt++;
		}
		while ((*fmt >= '0') && (*fmt <= '9')) {
			width = (uint8_t)((width * 10U) + (uint8_t)(*fmt - '0'));
			fmt++;
		}
		while ((*fmt == 'l') || (*fmt == 'z')) {
			fmt++;
		}

		switch (*fmt) {
			case '%':
				prv_fmt_putc(&fb, '%');
				break;
			case 'c': {
				int ch = va_arg(ap, int);
				prv_fmt_putc(&fb, (char)ch);
				break;
			}
			case 's': {
				const char *s = va_arg(ap, const char *);
				prv_fmt_puts(&fb, s);
				break;
			}
			case 'd':
			case 'i': {
				int32_t v = (int32_t)va_arg(ap, int);
				prv_fmt_int(&fb, v, width, pad);
				break;
			}
			case 'u': {
				uint32_t v = va_arg(ap, unsigned int);
				prv_fmt_uint(&fb, v, 10U, width, pad, 0);
				break;
			}
			case 'x': {
				uint32_t v = va_arg(ap, unsigned int);
				prv_fmt_uint(&fb, v, 16U, width, pad, 0);
				break;
			}
			case 'X': {
				uint32_t v = va_arg(ap, unsigned int);
				prv_fmt_uint(&fb, v, 16U, width, pad, 1);
				break;
			}
			default:
				prv_fmt_putc(&fb, '%');
				prv_fmt_putc(&fb, *fmt);
				break;
		}
		fmt++;
	}
	va_end(ap);
	prv_fmt_flush(&fb);
}

#if defined(__CC_ARM)
void __aeabi_assert(const char *expr, const char *file, int line)
{
	mcd_htos_printf("ASSERT failed: %s, file: %s, line: %d\r\n", expr ? expr : "(null)", file ? file : "(null)", line);
	MCD_DISABLE_IRQ_RAW();
	mcd_faultdump(MCD_OUTPUT_SERIAL);
	for (;;) {
	}
}
#endif

/* -------------------------------------------------------------------------- */
/* HTOS 线程与内存区域适配                                                    */
/* -------------------------------------------------------------------------- */

static int prv_addr_in_valid_sram(uintptr_t addr, size_t size)
{
#if defined(MCD_SKIP_ADDR_RANGE_CHECK) && (MCD_SKIP_ADDR_RANGE_CHECK == 1)
	(void)size;
	return (addr != 0U) ? 1 : 0;
#else
	if ((addr < MCD_SRAM_START) || (addr >= MCD_SRAM_END)) {
		return 0;
	}
	if (size > (size_t)(MCD_SRAM_END - addr)) {
		return 0;
	}
	return 1;
#endif
}

typedef struct {
	int32_t thr_cnts;
	int32_t cur_idx;
} htos_ti_priv_t;

extern htTCB_t *pxCurrentTCB;

static int32_t htos_thr_cnts(struct thread_info_ops *ops)
{
	htos_ti_priv_t *priv = (htos_ti_priv_t *)ops->priv;
	UBaseType_t list_len = htListGetLength(&pxAllocatedTasksList);

	if (priv->thr_cnts == -1) {
		if (list_len > 0U) {
			priv->thr_cnts = (int32_t)list_len;
		} else if (uxCurrentNumberOfTasks > 0U) {
			priv->thr_cnts = (int32_t)uxCurrentNumberOfTasks;
		} else {
			priv->thr_cnts = 1;
		}
	}

	return priv->thr_cnts;
}

static int32_t htos_cur_idx(struct thread_info_ops *ops)
{
	htos_ti_priv_t *priv = (htos_ti_priv_t *)ops->priv;

	if (priv->cur_idx == -1) {
		htos_thr_cnts(ops);
		priv->cur_idx = 0;

		if (pxCurrentTCB != NULL) {
			htList_t *taskList = &pxAllocatedTasksList;
			UBaseType_t n = htListGetLength(taskList);
			htListItem_t *item = htListGetHead(taskList);

			for (UBaseType_t i = 0U; i < n && item != NULL; ++i) {
				if ((htTCB_t *)htListGetItemOwner(item) == pxCurrentTCB) {
					priv->cur_idx = (int32_t)i;
					break;
				}
				item = htListGetNext(item);
			}
		}
	}

	return priv->cur_idx;
}

static void htos_thr_rset(
		struct thread_info_ops *ops, int32_t idx, core_regset_type *core_regset, fp_regset_type *fp_regset)
{
	if (!core_regset) {
		return;
	}
	mcd_memset(core_regset, 0, sizeof(core_regset_type));
	if (fp_regset) {
		mcd_memset(fp_regset, 0, sizeof(fp_regset_type));
	}

	/* 1) 若故障/异常层已为当前运行线程填充现场，优先直接使用 */
	core_regset_type *arch = get_cur_core_regset_address();
	if ((idx == htos_cur_idx(ops)) && arch && (arch->pc != 0U || arch->xpsr != 0U)) {
		*core_regset = *arch;
		return;
	}

	/* 2) 否则从已就绪/阻塞任务栈帧提取 R4-R11 + 硬件异常帧 R0-xPSR */
	htList_t *taskList = &pxAllocatedTasksList;
	UBaseType_t n = htListGetLength(taskList);
	htListItem_t *item = htListGetHead(taskList);

	for (UBaseType_t current_task_index = 0U; current_task_index < n && item != NULL; ++current_task_index) {
		if ((int32_t)current_task_index == idx) {
			htTCB_t *pxTCB = (htTCB_t *)htListGetItemOwner(item);
			if (pxTCB != NULL) {
				uint32_t *stk = (uint32_t *)(pxTCB->pxTopOfStack);
				if ((stk == NULL) || !prv_addr_in_valid_sram((uintptr_t)stk, 16U * sizeof(uint32_t))) {
					return;
				}
				/* 软件保存的寄存器 R4-R11 */
				core_regset->r4 = stk[0];
				core_regset->r5 = stk[1];
				core_regset->r6 = stk[2];
				core_regset->r7 = stk[3];
				core_regset->r8 = stk[4];
				core_regset->r9 = stk[5];
				core_regset->r10 = stk[6];
				core_regset->r11 = stk[7];
				/* 硬件自动保存的寄存器 */
				core_regset->r0 = stk[8];
				core_regset->r1 = stk[9];
				core_regset->r2 = stk[10];
				core_regset->r3 = stk[11];
				core_regset->r12 = stk[12];
				core_regset->lr = stk[13];
				core_regset->pc = stk[14];
				core_regset->xpsr = stk[15];
				core_regset->sp = (uint32_t)(uintptr_t)(stk + 16);
				return;
			}
		}
		item = htListGetNext(item);
	}
}

static int32_t htos_get_mem_cnts(struct thread_info_ops *ops)
{
	htos_ti_priv_t *priv = (htos_ti_priv_t *)ops->priv;
	if (priv->thr_cnts == -1) {
		htos_thr_cnts(ops);
	}

	if (priv->thr_cnts > 0) {
		return priv->thr_cnts + 1;
	}
	return 1;
}

static int32_t htos_get_memarea(struct thread_info_ops *ops, int32_t idx, uintptr_t *addr, uint32_t *memlen)
{
	htos_ti_priv_t *priv = (htos_ti_priv_t *)ops->priv;

	if (priv->thr_cnts == -1) {
		htos_thr_cnts(ops);
	}

	/* idx == 0：主 SRAM 头部区域（受 MCD_MAIN_MEM_DUMP_SIZE 限制；主机跳过时给最小占位） */
	if (idx == 0) {
#if defined(MCD_SKIP_ADDR_RANGE_CHECK) && (MCD_SKIP_ADDR_RANGE_CHECK == 1)
		static _Alignas(64) uint8_t s_host_main_dummy[64];
		*addr = (uintptr_t)s_host_main_dummy;
		*memlen = (uint32_t)sizeof(s_host_main_dummy);
#else
		uint32_t main_len = (uint32_t)MCD_MAIN_MEM_DUMP_SIZE;
		uint32_t max_len = (uint32_t)(MCD_SRAM_END - MCD_SRAM_START);
		if (main_len > max_len) {
			main_len = max_len;
		}
		*addr = MCD_SRAM_START;
		*memlen = main_len;
#endif
		return 0;
	}

	/* idx >= 1：各任务真实栈空间 */
	int32_t task_idx = idx - 1;
	if (task_idx >= 0 && task_idx < priv->thr_cnts) {
		htList_t *taskList = &pxAllocatedTasksList;
		UBaseType_t n = htListGetLength(taskList);
		htListItem_t *item = htListGetHead(taskList);

		for (UBaseType_t current_task_index = 0U; current_task_index < n && item != NULL; ++current_task_index) {
			if ((int32_t)current_task_index == task_idx) {
				htTCB_t *pxTCB = (htTCB_t *)htListGetItemOwner(item);
				if (pxTCB != NULL && pxTCB->pxStack != NULL && pxTCB->uxStackDepth > 0U) {
					uintptr_t stack_addr = (uintptr_t)pxTCB->pxStack;
					uint32_t stack_bytes = (uint32_t)(pxTCB->uxStackDepth * sizeof(StackType_t));
					if (prv_addr_in_valid_sram(stack_addr, (size_t)stack_bytes)) {
						*addr = stack_addr;
						*memlen = stack_bytes;
						return 0;
					}
				}
				break;
			}
			item = htListGetNext(item);
		}
	}

	*addr = 0U;
	*memlen = 0U;
	return -1;
}

void mcd_htos_thread_ops(struct thread_info_ops *ops)
{
	static htos_ti_priv_t priv;
	ops->get_threads_count = htos_thr_cnts;
	ops->get_current_thread_idx = htos_cur_idx;
	ops->get_thread_regset = htos_thr_rset;
	ops->get_memarea_count = htos_get_mem_cnts;
	ops->get_memarea = htos_get_memarea;
	ops->priv = &priv;
	priv.cur_idx = -1;
	priv.thr_cnts = -1;
}

MCD_WEAK int htos_hard_fault_exception_hook(void *context)
{
	return armv7m_hard_fault_exception_hook(context);
}

MCD_WEAK void htos_assert_hook(const char *file, int line, const char *expr)
{
	MCD_DISABLE_IRQ_RAW();

	mcd_htos_printf("ASSERT failed at %s:%d: %s\r\n", file ? file : "(null)", line, expr ? expr : "(null)");
	mcd_faultdump(MCD_OUTPUT_SERIAL);

	for (;;) {
	}
}

static int mcd_coredump_init(void)
{
	static mcd_bool_t is_init = MCD_FALSE;

	if (is_init) {
		return 0;
	}

	mcd_print("HTOS CoreDump initialized\r\n");
	mcd_print_memoryinfo();

	is_init = MCD_TRUE;
	return 0;
}

int mcd_htos_init(void)
{
	return mcd_coredump_init();
}

int mcd_dump_serial(void)
{
	mcd_print("Starting CoreDump via Serial...\r\n");
	return mcd_faultdump(MCD_OUTPUT_SERIAL);
}

int mcd_dump_memory(void)
{
	mcd_print("Starting CoreDump to Memory...\r\n");
	return mcd_faultdump(MCD_OUTPUT_MEMORY);
}

void mcd_test_assert(void)
{
	int x = 42;
	int y = 24;
	mcd_assert(x == y);
}

void mcd_test_fault(void)
{
	volatile uint32_t *bad_ptr = (volatile uint32_t *)0xFFFFFFFFUL;
	*bad_ptr = 0x12345678UL;
}

int mcd_test_htos(const char *command)
{
	if (command == NULL) {
		mcd_print("Usage: mcd_test_htos <SERIAL|MEMORY|ASSERT|FAULT>\r\n");
		return -1;
	}

	if (strcmp(command, "SERIAL") == 0) {
		return mcd_dump_serial();
	} else if (strcmp(command, "MEMORY") == 0) {
		return mcd_dump_memory();
	} else if (strcmp(command, "ASSERT") == 0) {
		mcd_test_assert();
		return 0;
	} else if (strcmp(command, "FAULT") == 0) {
		mcd_test_fault();
		return 0;
	} else {
		mcd_print("Unknown command: %s\r\n", command);
		return -1;
	}
}

void mcd_rtos_thread_ops(struct thread_info_ops *ops)
{
	mcd_htos_thread_ops(ops);
}

MCD_WEAK int arch_hard_fault_exception_hook(void *context)
{
	(void)context;
	return -1;
}
