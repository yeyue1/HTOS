/**
 * @file test_shell.c
 * @brief LetterShell 命令分派、零 printf 统计输出与调度策略热切换的主机侧单元测试。
 */

#include "unity.h"

#include <stdint.h>
#include <string.h>

#include "htlatency.h"
#include "htmem.h"
#include "htos.h"
#include "htschedpolicy.h"
#include "htscheduler.h"
#include "httask.h"
#include "shell_port.h"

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
/* 模拟串口 RX/TX 与 LED 桩                                           */
/* ------------------------------------------------------------------ */

static char s_tx_buf[4096];
static size_t s_tx_len;

static char s_rx_buf[256];
static size_t s_rx_pos;
static size_t s_rx_len;

static int s_led_state;

uint16_t htShellPortWrite(const char *data, uint16_t len)
{
	if ((data == NULL) || (len == 0U)) {
		return 0U;
	}
	size_t copy_len = (size_t)len;
	if ((s_tx_len + copy_len + 1U) > sizeof(s_tx_buf)) {
		copy_len = sizeof(s_tx_buf) - 1U - s_tx_len;
	}
	if (copy_len > 0U) {
		memcpy(&s_tx_buf[s_tx_len], data, copy_len);
		s_tx_len += copy_len;
		s_tx_buf[s_tx_len] = '\0';
	}
	return len;
}

uint16_t htShellPortRead(char *data, uint16_t len)
{
	uint16_t read = 0U;
	if ((data == NULL) || (len == 0U)) {
		return 0U;
	}
	while ((read < len) && (s_rx_pos < s_rx_len)) {
		data[read] = s_rx_buf[s_rx_pos];
		read++;
		s_rx_pos++;
	}
	return read;
}

void htShellPortLedSet(int state)
{
	s_led_state = state;
}

static void prv_run_line(const char *line)
{
	memset(s_tx_buf, 0, sizeof(s_tx_buf));
	s_tx_len = 0U;

	const size_t len = strlen(line);
	TEST_ASSERT(len < sizeof(s_rx_buf));
	memcpy(s_rx_buf, line, len);
	s_rx_pos = 0U;
	s_rx_len = len;

	(void)shellPortPollOnce();
}

static StackType_t s_worker_stack[128];
static htTCB_t s_worker_tcb;

static void prv_worker_task(void *arg)
{
	(void)arg;
	for (;;) {
	}
}

static void prv_reset_env(void)
{
	memset(s_tx_buf, 0, sizeof(s_tx_buf));
	s_tx_len = 0U;
	s_rx_pos = 0U;
	s_rx_len = 0U;
	s_led_state = -1;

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
	(void)htSchedSetPolicy(&htSchedPolicyFixedPriority);

	TaskHandle_t h =
			htTaskCreateStatic(prv_worker_task, "worker", 128U, NULL, HT_NORMAL_TASK, s_worker_stack, &s_worker_tcb);
	TEST_ASSERT_NOT_NULL(h);
	pxCurrentTCB = (htTCB_t *)h;

	htLatencyReset();
	TEST_ASSERT_EQUAL(0, shellPortInit());
}

static void test_shell_builtin_help_sysinfo_ps_and_lat(void)
{
	prv_reset_env();
	const size_t heap_before = htGetFreeHeapSize();

	prv_run_line("help\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "sysinfo"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "ps"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "mem"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "lat"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "sched"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "led"));

	prv_run_line("sysinfo\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "=== HTOS System Info ==="));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "policy=fixed-priority"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "msp_free="));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "tickless sleeps="));

	prv_run_line("ps\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "name     s prio stk rt%"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "worker"));

	prv_run_line("mem\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "[mem] total="));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "frag=0%"));
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "integrity=OK"));

	prv_run_line("lat\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "[lat] crit_max="));

	/* 确认全流程零堆分配。 */
	TEST_ASSERT(htGetFreeHeapSize() == heap_before);
}

static void test_shell_sched_hotswitch_led_and_unknown_cmd(void)
{
	prv_reset_env();

	prv_run_line("sched\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "policy=fixed-priority"));

	prv_run_line("sched fs\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "sched -> fair-share"));
	TEST_ASSERT(htSchedGetPolicy() == &htSchedPolicyFairShare);

	prv_run_line("sched edf\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "sched -> edf"));
	TEST_ASSERT(htSchedGetPolicy() == &htSchedPolicyEdf);

	prv_run_line("sched fp\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "sched -> fixed-priority"));
	TEST_ASSERT(htSchedGetPolicy() == &htSchedPolicyFixedPriority);

	prv_run_line("sched bogus\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "Usage: sched"));

	prv_run_line("led 1\r");
	TEST_ASSERT_EQUAL(1, s_led_state);
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "LED ON"));

	prv_run_line("led 0\r");
	TEST_ASSERT_EQUAL(0, s_led_state);
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "LED OFF"));

	prv_run_line("nosuchcmd\r");
	TEST_ASSERT_NOT_NULL(strstr(s_tx_buf, "Command not Found"));
}

typedef struct {
	char tx[1024];
	size_t tx_len;
	const char *rx;
	size_t rx_pos;
	size_t rx_len;
	uint32_t lock_calls;
	uint32_t unlock_calls;
} mock_console_ctx_t;

static size_t prv_mock_console_write(void *pvCtx, const char *pcData, size_t uxLen)
{
	mock_console_ctx_t *ctx = (mock_console_ctx_t *)pvCtx;
	size_t copy_len = uxLen;
	if ((ctx->tx_len + copy_len + 1U) > sizeof(ctx->tx)) {
		copy_len = sizeof(ctx->tx) - 1U - ctx->tx_len;
	}
	if (copy_len > 0U) {
		memcpy(&ctx->tx[ctx->tx_len], pcData, copy_len);
		ctx->tx_len += copy_len;
		ctx->tx[ctx->tx_len] = '\0';
	}
	return uxLen;
}

static size_t prv_mock_console_read(void *pvCtx, char *pcBuf, size_t uxLen)
{
	mock_console_ctx_t *ctx = (mock_console_ctx_t *)pvCtx;
	size_t count = 0U;
	while ((count < uxLen) && (ctx->rx_pos < ctx->rx_len)) {
		pcBuf[count++] = ctx->rx[ctx->rx_pos++];
	}
	return count;
}

static void prv_mock_console_lock(void *pvCtx)
{
	((mock_console_ctx_t *)pvCtx)->lock_calls++;
}

static void prv_mock_console_unlock(void *pvCtx)
{
	((mock_console_ctx_t *)pvCtx)->unlock_calls++;
}

/**
 * @brief A1：验证 shellPortSetConsole() 依赖注入把读写与锁完全路由到 htConsoleDevice_t，不触碰弱钩子。
 */
static void test_shell_uses_injected_console_device(void)
{
	static const htConsoleOps_t ops = {
			.write = prv_mock_console_write,
			.read = prv_mock_console_read,
			.writePanic = NULL,
			.lock = prv_mock_console_lock,
			.unlock = prv_mock_console_unlock,
	};
	mock_console_ctx_t ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.rx = "mem\r";
	ctx.rx_len = strlen(ctx.rx);

	const htConsoleDevice_t dev = {.pxOps = &ops, .pvContext = &ctx};

	prv_reset_env();
	s_tx_len = 0U;
	s_tx_buf[0] = '\0';

	shellPortSetConsole(&dev);
	const uint32_t processed = shellPortPollOnce();
	shellPortSetConsole(NULL);

	TEST_ASSERT_EQUAL((int)ctx.rx_len, (int)processed);
	TEST_ASSERT_EQUAL(0U, s_tx_len);
	TEST_ASSERT_NOT_NULL(strstr(ctx.tx, "[mem] total="));
	TEST_ASSERT_NOT_NULL(strstr(ctx.tx, "integrity=OK"));
	TEST_ASSERT(ctx.lock_calls > 0U);
	TEST_ASSERT_EQUAL(ctx.lock_calls, ctx.unlock_calls);
}

int main(void)
{
	UnityBegin(__FILE__);
	RUN_TEST(test_shell_builtin_help_sysinfo_ps_and_lat);
	RUN_TEST(test_shell_sched_hotswitch_led_and_unknown_cmd);
	RUN_TEST(test_shell_uses_injected_console_device);
	return UnityEnd();
}
