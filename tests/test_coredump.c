/**
 * @file test_coredump.c
 * @brief mCoreDump ELF 生成、HTOS 任务适配与 HardFault 寄存器保真的主机侧单元测试。
 */

#include "unity.h"

#include <stdint.h>
#include <string.h>

#ifndef PKG_USING_MCOREDUMP_ARCH_ARMV7M
#define PKG_USING_MCOREDUMP_ARCH_ARMV7M 1
#endif

#include "coredump.h"
#include "htkernel_internal.h"
#include "htlist.h"
#include "htmem.h"
#include "htos.h"
#include "htosAdaptation.h"
#include "htschedpolicy.h"
#include "htscheduler.h"
#include "httask.h"
#include "mcd_arch_interface.h"

void htHostTestYieldHook(void) {}
void vPortStartFirstTask(void) {}
void htTrace(const char *pcMessage)
{
	(void)pcMessage;
}
void htTraceValue(const char *pcTag, uint32_t ulValue)
{
	(void)pcTag;
	(void)ulValue;
}
#if (configCHECK_FOR_STACK_OVERFLOW > 0)
void htStackOverflowHook(TaskHandle_t xTask, const char *pcTaskName)
{
	(void)xTask;
	(void)pcTaskName;
}
#endif

/* ------------------------------------------------------------------ */
/* 捕获缓冲区：校验 ELF 二进制流与零 printf 串口文本输出              */
/* ------------------------------------------------------------------ */

static uint8_t s_raw_elf[16384];
static size_t s_raw_elf_len;

static char s_serial_log[32768];
static size_t s_serial_log_len;

static void prv_capture_raw(uint8_t *data, int len)
{
	if ((data == NULL) || (len <= 0)) {
		return;
	}
	if ((s_raw_elf_len + (size_t)len) <= sizeof(s_raw_elf)) {
		memcpy(&s_raw_elf[s_raw_elf_len], data, (size_t)len);
	}
	s_raw_elf_len += (size_t)len;
}

void mcd_htos_write(const char *buf, size_t len)
{
	if ((buf == NULL) || (len == 0U)) {
		return;
	}
	size_t copy_len = len;
	if ((s_serial_log_len + copy_len + 1U) > sizeof(s_serial_log)) {
		copy_len = sizeof(s_serial_log) - 1U - s_serial_log_len;
	}
	if (copy_len > 0U) {
		memcpy(&s_serial_log[s_serial_log_len], buf, copy_len);
		s_serial_log_len += copy_len;
		s_serial_log[s_serial_log_len] = '\0';
	}
}

static uint16_t prv_read_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8U);
}

static uint32_t prv_read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8U) | ((uint32_t)p[2] << 16U) | ((uint32_t)p[3] << 24U);
}

static int prv_hex_nibble(char c)
{
	if ((c >= '0') && (c <= '9')) {
		return c - '0';
	}
	if ((c >= 'a') && (c <= 'f')) {
		return 10 + (c - 'a');
	}
	if ((c >= 'A') && (c <= 'F')) {
		return 10 + (c - 'A');
	}
	return -1;
}

/* 静态任务存储：64 字节对齐，防止 ASan 在 addr_align 向下对齐时报告前越界。 */
static _Alignas(64) StackType_t s_stack_a[128];
static htTCB_t s_tcb_a;
static _Alignas(64) StackType_t s_stack_b[128];
static htTCB_t s_tcb_b;

static void prv_dummy_task(void *arg)
{
	(void)arg;
	for (;;) {
	}
}

static void prv_reset_env(void)
{
	memset(s_raw_elf, 0, sizeof(s_raw_elf));
	s_raw_elf_len = 0U;
	memset(s_serial_log, 0, sizeof(s_serial_log));
	s_serial_log_len = 0U;

	memset(get_cur_core_regset_address(), 0, sizeof(core_regset_type));
	memset(get_cur_fp_regset_address(), 0, sizeof(fp_regset_type));
	armv7m_hard_fault_set_callee_regs(NULL);

	pxCurrentTCB = NULL;
	uxCurrentNumberOfTasks = 0U;
	xTickCount = 0U;
	{
		extern int gOSInitialized;
		extern int gOSRunning;
		gOSInitialized = 0;
		gOSRunning = 0;
	}
	(void)htOSInit();
}

static void test_coredump_elf_header_note_padding_and_task_memarea(void)
{
	prv_reset_env();

	TaskHandle_t hA = htTaskCreateStatic(prv_dummy_task, "taskA", 128U, NULL, HT_LOW_TASK, s_stack_a, &s_tcb_a);
	TaskHandle_t hB = htTaskCreateStatic(prv_dummy_task, "taskB", 128U, NULL, HT_NORMAL_TASK, s_stack_b, &s_tcb_b);
	TEST_ASSERT_NOT_NULL(hA);
	TEST_ASSERT_NOT_NULL(hB);

	/* 明确把当前运行指针设到第二个任务，检验 htos_cur_idx() 不再硬编码为 -1。 */
	pxCurrentTCB = (htTCB_t *)hB;

	struct thread_info_ops ops;
	mcd_rtos_thread_ops(&ops);

	TEST_ASSERT_EQUAL(2, ops.get_threads_count(&ops));
	TEST_ASSERT_EQUAL(1, ops.get_current_thread_idx(&ops));
	TEST_ASSERT_EQUAL(3, ops.get_memarea_count(&ops));

	uintptr_t addr = 0U;
	uint32_t memlen = 0U;
	TEST_ASSERT_EQUAL(0, ops.get_memarea(&ops, 1, &addr, &memlen));
	TEST_ASSERT(addr == (uintptr_t)s_stack_a);
	TEST_ASSERT((uint32_t)(128U * sizeof(StackType_t)) == memlen);

	mcd_init(prv_capture_raw);
	mcd_gen_coredump(&ops);

	TEST_ASSERT(s_raw_elf_len > 52U);
	TEST_ASSERT(s_raw_elf[0] == 0x7FU);
	TEST_ASSERT(s_raw_elf[1] == 'E');
	TEST_ASSERT(s_raw_elf[2] == 'L');
	TEST_ASSERT(s_raw_elf[3] == 'F');
	TEST_ASSERT(s_raw_elf[4] == 1U); /* ELFCLASS32 */
	TEST_ASSERT(prv_read_le16(&s_raw_elf[16]) == 4U); /* ET_CORE */
	TEST_ASSERT(prv_read_le16(&s_raw_elf[18]) == 40U); /* EM_ARM */
	TEST_ASSERT(prv_read_le16(&s_raw_elf[44]) == 4U); /* 1 PT_NOTE + 3 PT_LOAD */

	/* 检查第一条 NOTE 头："CORE\0" 后 3 字节必须全为 0（修复原来的 namesz & 3 补零漏洞）。 */
	const uint32_t note_off = prv_read_le32(&s_raw_elf[52 + 4]); /* 第一个 phdr p_offset */
	TEST_ASSERT(prv_read_le32(&s_raw_elf[note_off]) == 5U); /* namesz */
	TEST_ASSERT(strcmp("CORE", (const char *)&s_raw_elf[note_off + 12U]) == 0);
	TEST_ASSERT(s_raw_elf[note_off + 17U] == 0U);
	TEST_ASSERT(s_raw_elf[note_off + 18U] == 0U);
	TEST_ASSERT(s_raw_elf[note_off + 19U] == 0U);
}

static void test_hardfault_hook_preserves_fault_and_callee_registers(void)
{
	prv_reset_env();

	TaskHandle_t hA = htTaskCreateStatic(prv_dummy_task, "faultT", 128U, NULL, HT_HIGH_TASK, s_stack_a, &s_tcb_a);
	TEST_ASSERT_NOT_NULL(hA);
	pxCurrentTCB = (htTCB_t *)hA;

	uint32_t exc_frame[8] = {
			0x11111111UL, /* r0 */
			0x22222222UL, /* r1 */
			0x33333333UL, /* r2 */
			0x44444444UL, /* r3 */
			0x12121212UL, /* r12 */
			0x08001235UL, /* lr */
			0x08004568UL, /* pc */
			0x21000000UL, /* xpsr */
	};
	uint32_t callee_regs[8] = {
			0x04040404UL, /* r4 */
			0x05050505UL, /* r5 */
			0x06060606UL, /* r6 */
			0x07070707UL, /* r7 */
			0x08080808UL, /* r8 */
			0x09090909UL, /* r9 */
			0x0A0A0A0AUL, /* r10 */
			0x0B0B0B0BUL, /* r11 */
	};

	armv7m_hard_fault_set_callee_regs(callee_regs);
	TEST_ASSERT_EQUAL(0, armv7m_hard_fault_exception_hook(exc_frame));

	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "coredump start : {\n"));
	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "\n} coredump end\n"));
	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "crc32 : "));
	/* 确认串口模式结束时不误打印内存模式完成标志。 */
	TEST_ASSERT_NULL(strstr(s_serial_log, "Memory Storage Completed"));

	/* 解析串口输出的十六进制 ELF，确认 fault-time 的 R4/PC 没有被 mcd_multi_dump() 覆盖成 0。 */
	const char *hex_start = strstr(s_serial_log, "coredump start : {\n");
	TEST_ASSERT_NOT_NULL(hex_start);
	hex_start += strlen("coredump start : {\n");
	const char *hex_end = strstr(hex_start, "\n} coredump end");
	TEST_ASSERT_NOT_NULL(hex_end);

	uint8_t parsed[4096];
	size_t parsed_len = 0U;
	for (const char *p = hex_start; (p + 1 < hex_end) && (parsed_len < sizeof(parsed)); p += 2) {
		int hi = prv_hex_nibble(p[0]);
		int lo = prv_hex_nibble(p[1]);
		TEST_ASSERT(hi >= 0 && lo >= 0);
		parsed[parsed_len++] = (uint8_t)((hi << 4) | lo);
	}

	const uint32_t note_off = prv_read_le32(&parsed[52 + 4]);
	const size_t regs_off = (size_t)note_off + 20U + 72U; /* note header(20) + prstatus offset(72) */
	TEST_ASSERT(prv_read_le32(&parsed[regs_off + 0U]) == 0x11111111UL); /* r0 */
	TEST_ASSERT(prv_read_le32(&parsed[regs_off + 16U]) == 0x04040404UL); /* r4 */
	TEST_ASSERT(prv_read_le32(&parsed[regs_off + 44U]) == 0x0B0B0B0BUL); /* r11 */
	TEST_ASSERT(prv_read_le32(&parsed[regs_off + 56U]) == 0x08001235UL); /* lr */
	TEST_ASSERT(prv_read_le32(&parsed[regs_off + 60U]) == 0x08004568UL); /* pc */
}

static void test_memory_coredump_store_and_replay_to_serial(void)
{
	prv_reset_env();

	TaskHandle_t hA = htTaskCreateStatic(prv_dummy_task, "memT", 128U, NULL, HT_NORMAL_TASK, s_stack_a, &s_tcb_a);
	TEST_ASSERT_NOT_NULL(hA);
	pxCurrentTCB = (htTCB_t *)hA;

	TEST_ASSERT_EQUAL(MCD_OK, mcd_dump_memory());
	TEST_ASSERT(mcd_check_memory_coredump());
	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "MCoreDump Memory Storage Completed"));

	memset(s_serial_log, 0, sizeof(s_serial_log));
	s_serial_log_len = 0U;

	TEST_ASSERT_EQUAL(MCD_OK, mcd_dump_memory_to_serial());
	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "coredump start : {\n"));
	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "bytes : "));
}

typedef struct {
	char buf[8192];
	size_t len;
	uint32_t panic_calls;
} mock_mcd_console_t;

static void prv_mock_mcd_write_panic(void *pvCtx, const char *pcData, size_t uxLen)
{
	mock_mcd_console_t *ctx = (mock_mcd_console_t *)pvCtx;
	ctx->panic_calls++;
	size_t copy_len = uxLen;
	if ((ctx->len + copy_len + 1U) > sizeof(ctx->buf)) {
		copy_len = sizeof(ctx->buf) - 1U - ctx->len;
	}
	if (copy_len > 0U) {
		memcpy(&ctx->buf[ctx->len], pcData, copy_len);
		ctx->len += copy_len;
		ctx->buf[ctx->len] = '\0';
	}
}

/**
 * @brief A1：验证 mcd_htos_set_console() 依赖注入将 CoreDump 恐慌输出定向到 htConsoleDevice_t::writePanic。
 */
static void test_coredump_routes_output_to_injected_console(void)
{
	static const htConsoleOps_t ops = {
			.write = NULL,
			.read = NULL,
			.writePanic = prv_mock_mcd_write_panic,
			.lock = NULL,
			.unlock = NULL,
	};
	static mock_mcd_console_t ctx;
	memset(&ctx, 0, sizeof(ctx));
	const htConsoleDevice_t dev = {.pxOps = &ops, .pvContext = &ctx};

	prv_reset_env();
	TaskHandle_t hA = htTaskCreateStatic(prv_dummy_task, "diT", 128U, NULL, HT_NORMAL_TASK, s_stack_a, &s_tcb_a);
	TEST_ASSERT_NOT_NULL(hA);
	pxCurrentTCB = (htTCB_t *)hA;

	mcd_htos_set_console(&dev);
	const int rc = mcd_dump_serial();
	mcd_htos_set_console(NULL);

	TEST_ASSERT_EQUAL(MCD_OK, rc);
	TEST_ASSERT_EQUAL(0U, s_serial_log_len);
	TEST_ASSERT(ctx.panic_calls > 0U);
	TEST_ASSERT_NOT_NULL(strstr(ctx.buf, "coredump start : {\n"));
	TEST_ASSERT_NOT_NULL(strstr(ctx.buf, "\n} coredump end\n"));
}

static size_t prv_mock_mcd_write_fallback(void *pvCtx, const char *pcData, size_t uxLen)
{
	prv_mock_mcd_write_panic(pvCtx, pcData, uxLen);
	return uxLen;
}

/**
 * @brief A1：验证 writePanic == NULL 时自动回退到 write，且 mcd_htos_set_console(NULL) 后恢复弱钩子输出。
 */
static void test_coredump_fallback_to_write_and_restore_weak_hook(void)
{
	static const htConsoleOps_t ops_no_panic = {
			.write = prv_mock_mcd_write_fallback,
			.read = NULL,
			.writePanic = NULL,
			.lock = NULL,
			.unlock = NULL,
	};
	static mock_mcd_console_t ctx;
	memset(&ctx, 0, sizeof(ctx));
	const htConsoleDevice_t dev = {.pxOps = &ops_no_panic, .pvContext = &ctx};

	prv_reset_env();
	TaskHandle_t hA = htTaskCreateStatic(prv_dummy_task, "fbT", 128U, NULL, HT_NORMAL_TASK, s_stack_a, &s_tcb_a);
	TEST_ASSERT_NOT_NULL(hA);
	pxCurrentTCB = (htTCB_t *)hA;

	/* 1. writePanic 为 NULL 时回退到常规 write */
	mcd_htos_set_console(&dev);
	TEST_ASSERT_EQUAL(MCD_OK, mcd_dump_serial());
	TEST_ASSERT_EQUAL(0U, s_serial_log_len);
	TEST_ASSERT(ctx.panic_calls > 0U);
	TEST_ASSERT_NOT_NULL(strstr(ctx.buf, "coredump start : {\n"));

	/* 2. 解除注入后自动恢复弱钩子 mcd_htos_write() */
	mcd_htos_set_console(NULL);
	TEST_ASSERT_EQUAL(MCD_OK, mcd_dump_serial());
	TEST_ASSERT(s_serial_log_len > 0U);
	TEST_ASSERT_NOT_NULL(strstr(s_serial_log, "coredump start : {\n"));
}

int main(void)
{
	UnityBegin(__FILE__);
	RUN_TEST(test_coredump_elf_header_note_padding_and_task_memarea);
	RUN_TEST(test_hardfault_hook_preserves_fault_and_callee_registers);
	RUN_TEST(test_memory_coredump_store_and_replay_to_serial);
	RUN_TEST(test_coredump_routes_output_to_injected_console);
	RUN_TEST(test_coredump_fallback_to_write_and_restore_weak_hook);
	return UnityEnd();
}
