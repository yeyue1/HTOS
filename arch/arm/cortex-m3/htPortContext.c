/**
 * @file htPortContext.c
 * @brief Cortex-M3 端口层：naked 上下文切换与硬件异常入口（GCC + Thumb）。
 *
 * 四段汇编分别负责：启动第一个任务（vPortStartFirstTask + SVC_Handler）、
 * 任务间切换（PendSV_Handler）、以及硬 fault 现场取证（HardFault_Handler）。
 * 所有函数都用 naked 属性，保证编译器只发出下面写明的指令，不加序言也不加尾声。
 *
 * 异常进入/返回的约定（Cortex-M3）：
 *   - 异常进入时硬件把 R0-R3、R12、LR、PC、xPSR 共 8 个字压到当时的栈上；
 *   - 剩下的 R4-R11 是编译器约定的被调用者保存寄存器，必须由软件在这里压栈，
 *     这就是本文件里 stmdb/ldmia 那 8 个字的唯一含义；
 *   - EXC_RETURN（LR 的值）第 2 位决定返回后进 Thread 还是 Handler 模式，
 *     第 3 位决定返回后使用 MSP 还是 PSP。
 */

#include "htPort.h"
#include "httask.h"

#include <stdint.h>

#if !defined(__GNUC__)
#error "arch/arm/cortex-m3/htPortContext.c requires GCC-compatible inline assembly"
#endif

#define HT_PORT_STRINGIFY_IMPL(value) #value
#define HT_PORT_STRINGIFY(value) HT_PORT_STRINGIFY_IMPL(value)

#if (configUSE_BASEPRI_CRITICAL == 1)
#if (__NVIC_PRIO_BITS != 4U)
#error "PendSV inline assembly BASEPRI immediate assumes __NVIC_PRIO_BITS == 4"
#endif
#define HT_PORT_PENDSV_MASK_IRQS                                                                                       \
	"movs r0, #" HT_PORT_STRINGIFY(configMAX_SYSCALL_INTERRUPT_PRIORITY) "\n"                                          \
																		 "lsls r0, r0, #4\n"                           \
																		 "msr basepri, r0\n"                           \
																		 "dsb\n"                                       \
																		 "isb\n"
#define HT_PORT_PENDSV_UNMASK_IRQS                                                                                     \
	"movs r0, #0\n"                                                                                                    \
	"msr basepri, r0\n"
#else
#define HT_PORT_PENDSV_MASK_IRQS "cpsid i\n"
#define HT_PORT_PENDSV_UNMASK_IRQS "cpsie i\n"
#endif

/**
 * @brief 构造 Cortex-M3 任务初始异常帧与软件保存寄存器帧（R4-R11）。
 *
 * @note 初始 LR 刻意置为 0x00000000U（ARM AAPCS 帧终止哨兵）：
 *       1) 离线解码 CoreDump / SWD 在线回溯时 GDB 在任务入口处干净终止，不再出现邻近 Flash
 *          函数的伪造帧或 `corrupt stack?` 告警；
 *       2) 若任务函数违约返回，bx lr 将尝试跳转到 Thumb bit=0 的 0x00000000 立即触发
 *          INVSTATE HardFault（交由 htFaultReport / mCoreDump 现场捕获），避免静默死循环吞掉 bug。
 */
StackType_t *htPortInitialiseStack(StackType_t *pxTopOfStack, htPortTaskCode_t pxCode, void *pvParameters)
{
	/* Cortex-M 异常入口要求栈顶 8 字节对齐。 */
	pxTopOfStack = (StackType_t *)((uintptr_t)pxTopOfStack & ~(uintptr_t)0x7U);

	/* 硬件异常返回帧：xPSR(T=1)、PC(bit0=0)、LR=0(回溯终止/非法返回触发Fault)、R12、R3-R0。 */
	*(--pxTopOfStack) = 0x01000000U;
	*(--pxTopOfStack) = ((uint32_t)(uintptr_t)pxCode) & ~(uint32_t)0x1U;
	*(--pxTopOfStack) = 0x00000000U; /* LR */
	*(--pxTopOfStack) = 0U; /* R12 */
	*(--pxTopOfStack) = 0U; /* R3 */
	*(--pxTopOfStack) = 0U; /* R2 */
	*(--pxTopOfStack) = 0U; /* R1 */
	*(--pxTopOfStack) = (uint32_t)(uintptr_t)pvParameters; /* R0 */

	/* 软件保存帧：R11-R4，与 PendSV_Handler 的 stmdb/ldmia 对应。 */
	*(--pxTopOfStack) = 0U; /* R11 */
	*(--pxTopOfStack) = 0U; /* R10 */
	*(--pxTopOfStack) = 0U; /* R9 */
	*(--pxTopOfStack) = 0U; /* R8 */
	*(--pxTopOfStack) = 0U; /* R7 */
	*(--pxTopOfStack) = 0U; /* R6 */
	*(--pxTopOfStack) = 0U; /* R5 */
	*(--pxTopOfStack) = 0U; /* R4 */

	return pxTopOfStack;
}

#if HT_PORT_VALIDATE_STACK
#define HT_PORT_STACK_CHECK_R0                                                                                         \
	"ldr r12, =" HT_PORT_STRINGIFY(HT_PORT_SRAM_START) "\n"                                                            \
													   "cmp r0, r12\n"                                                 \
													   "blo PendSV_StackError\n"                                       \
													   "ldr r12, =" HT_PORT_STRINGIFY(                                 \
															   HT_PORT_SRAM_END) "\n"                                  \
																				 "cmp r0, r12\n"                       \
																				 "bhs PendSV_StackError\n"
#endif

/* TCB 的第一个字段是 pxTopOfStack，下面的汇编直接按这个布局取栈顶。 */
extern htTCB_t *pxCurrentTCB;

#define HT_PORT_ISR_STACK_FILL_VALUE ((StackType_t)0xA5A5A5A5UL)
#define HT_PORT_VTOR_REG_ADDR ((uintptr_t)0xE000ED08UL)

/* 链接脚本导出的 .bss 末尾符号（弱引用兼容自定义链接脚本），防止 MSP 涂色越过静态数据区。 */
extern uint32_t _ebss __attribute__((weak));

static StackType_t *s_pxIsrStackBottom __attribute__((used)) = NULL;
static UBaseType_t s_uxIsrStackWords = 0U;

void htPortInitISRStack(void)
{
	uint32_t ulMspTop32 = 0U;
	uintptr_t ulCurrentSp = 0U;

	/*
	 * 用内联汇编做两次字加载读取向量表首项初始 MSP：STM32F103 复位后 SCB->VTOR 默认为 0x00000000
	 * （硬件别名映射到 0x08000000 Flash 首地址），C 层直接解引用 0 地址会触发编译器空指针优化陷阱。
	 */
	__asm volatile("ldr %0, [%1]\n"
				   "ldr %0, [%0]\n"
			: "=&r"(ulMspTop32)
			: "r"((uint32_t)HT_PORT_VTOR_REG_ADDR));
	__asm volatile("mov %0, sp" : "=r"(ulCurrentSp));

	const uintptr_t ulMspTopAddr = (uintptr_t)ulMspTop32;
	const uintptr_t ulWantedBytes = (uintptr_t)configISR_STACK_SIZE_WORDS * sizeof(StackType_t);
	if ((ulMspTopAddr == 0U) || (ulMspTopAddr <= ulWantedBytes)) {
		return;
	}

	uintptr_t ulBottomAddr = (ulMspTopAddr - ulWantedBytes) & ~(uintptr_t)(sizeof(StackType_t) - 1U);
	const uintptr_t ulEbssAddr = (uintptr_t)(&_ebss);
	if ((ulEbssAddr != 0U) && (ulEbssAddr < ulMspTopAddr) && (ulBottomAddr < ulEbssAddr)) {
		ulBottomAddr = (ulEbssAddr + (sizeof(StackType_t) - 1U)) & ~(uintptr_t)(sizeof(StackType_t) - 1U);
	}

	/* 预留当前活动 SP 以下 16 字节安全裕量，且至少能完整涂写栈底 4 字哨兵后才激活监控。 */
	uintptr_t ulSafePaintEnd =
			(ulCurrentSp > 16U) ? ((ulCurrentSp - 16U) & ~(uintptr_t)(sizeof(StackType_t) - 1U)) : 0U;
	if (ulSafePaintEnd > ulMspTopAddr) {
		ulSafePaintEnd = ulMspTopAddr;
	}
	if ((ulSafePaintEnd < (ulBottomAddr + (4U * sizeof(StackType_t)))) || (ulMspTopAddr <= ulBottomAddr)) {
		return;
	}

	StackType_t *pxBottom = (StackType_t *)ulBottomAddr;
	const UBaseType_t uxTotalWords = (UBaseType_t)((ulMspTopAddr - ulBottomAddr) / sizeof(StackType_t));
	const UBaseType_t uxPaintWords = (UBaseType_t)((ulSafePaintEnd - ulBottomAddr) / sizeof(StackType_t));

	for (UBaseType_t uxIdx = 0U; uxIdx < uxPaintWords; uxIdx++) {
		pxBottom[uxIdx] = HT_PORT_ISR_STACK_FILL_VALUE;
	}

	s_pxIsrStackBottom = pxBottom;
	s_uxIsrStackWords = uxTotalWords;
}

UBaseType_t htPortGetISRStackHighWaterMark(void)
{
	if ((s_pxIsrStackBottom == NULL) || (s_uxIsrStackWords == 0U)) {
		return 0U;
	}
	UBaseType_t uxUntouched = 0U;
	while ((uxUntouched < s_uxIsrStackWords) && (s_pxIsrStackBottom[uxUntouched] == HT_PORT_ISR_STACK_FILL_VALUE)) {
		uxUntouched++;
	}
	return uxUntouched;
}

BaseType_t htPortCheckISRStackSentinel(void)
{
	if ((s_pxIsrStackBottom == NULL) || (s_uxIsrStackWords < 4U)) {
		return htPASS;
	}
	for (UBaseType_t uxIdx = 0U; uxIdx < 4U; uxIdx++) {
		if (s_pxIsrStackBottom[uxIdx] != HT_PORT_ISR_STACK_FILL_VALUE) {
			return htFAIL;
		}
	}
	return htPASS;
}

/**
 * @brief 装载复位时的 MSP，并通过 SVC 进入第一个任务。
 *
 * 第一步 ldr r0,=0xE000ED08 取的是 VTOR（向量表偏移寄存器），
 * 连续两次解引用后得到的就是向量表第 0 项，即上电时写入的初始栈顶 MSP。
 * 把 MSP 复位成它，等于把主栈指针退回到调度器启动前的干净状态；
 * 随后清 BASEPRI、开中断，再执行 svc 0 进入 SVC_Handler。
 *
 * @note 本函数用 naked 属性，GCC 只发出下面这些指令，不添编译器序言与尾声。
 * @warning svc 指令返回后会跳到下方标签 1，即原地死循环：正常路径应当
 *          在 SVC_Handler 里改成任务上下文，永远不回到这里。
 */
__attribute__((naked, used, noinline)) void vPortStartFirstTask(void)
{
	__asm volatile(".syntax unified\n"
				   ".thumb\n"
				   "ldr r0, =0xE000ED08\n"
				   "ldr r0, [r0]\n"
				   "ldr r0, [r0]\n"
				   "msr msp, r0\n"
				   "ldr r1, =s_pxIsrStackBottom\n"
				   "ldr r1, [r1]\n"
				   "cbz r1, 2f\n"
				   "ldr r2, =0xA5A5A5A5\n"
				   "3:\n"
				   "cmp r1, r0\n"
				   "bhs 2f\n"
				   "str r2, [r1], #4\n"
				   "b 3b\n"
				   "2:\n"
				   "movs r0, #0\n"
				   "msr basepri, r0\n"
				   "cpsie i\n"
				   "cpsie f\n"
				   "dsb\n"
				   "isb\n"
				   "svc 0\n"
				   "1:\n"
				   "b 1b\n");
}

/**
 * @brief 恢复第一个任务的软件保存寄存器，改用 PSP 返回 Thread 模式。
 *
 * 寄存器分工：r3 指向 &pxCurrentTCB，r1 是取出的 TCB 指针，
 * r0 先取 TCB 第一个字段 pxTopOfStack，再由 ldmia r0!,{r4-r11} 弹出
 * 8 个被调用者保存寄存器并把 r0 顺移 32 字节，随后 msr psp 把它写成任务栈顶。
 *
 * movs r0,#2 加 msr control 是把 CONTROL.SPSEL 置 1，让 Thread 模式使用 PSP；
 * isb 保证 PSP 切换对后续指令立即生效。
 * 最后把 lr 装成 0xFFFFFFFD（返回 Thread 模式、使用 PSP），bx lr 完成异常返回。
 *
 * @note 第一个任务的初始栈帧由 htTaskCreate() 按同样布局准备好，
 *       所以这里弹出来的 R4-R11 与硬件弹出的 8 个字正好拼成完整现场。
 * @note r1 为 0 时跳到标签 1 直接 bx lr，不做任何切换，避免空指针解引用。
 */
__attribute__((naked, used, noinline)) void SVC_Handler(void)
{
	__asm volatile(".syntax unified\n"
				   ".thumb\n"
				   "ldr r3, =pxCurrentTCB\n"
				   "ldr r1, [r3]\n"
				   "cbz r1, 1f\n"
				   "ldr r0, [r1]\n"
				   "ldmia r0!, {r4-r11}\n"
				   "msr psp, r0\n"
				   "movs r0, #2\n"
				   "msr control, r0\n"
				   "isb\n"
				   "ldr lr, =0xFFFFFFFD\n"
				   "bx lr\n"
				   "1:\n"
				   "bx lr\n");
}

/**
 * @brief 保存被打断的任务，用 C 选出下一个任务，再恢复它的软件保存寄存器。
 *
 * 现场保存分工（这是整个移植层最需要对齐的部分）：
 *   - 硬件在异常进入时已经把 R0-R3、R12、LR、PC、xPSR 压到任务栈（PSP）上；
 *   - mrs r0, psp 取到当前任务栈顶，stmdb r0!,{r4-r11} 再把 8 个被调用者
 *     保存寄存器压到同一栈上，r0 随之减 32 字节；
 *   - str r0,[r2] 把新的栈顶写回 TCB 的第一个字段 pxTopOfStack，
 *     下次切回来时 ldr r0,[r1] 就能原样恢复。
 *
 * 调用 C 之前 push {r3,lr}、返回后 pop {r3,lr}：r3 里是 &pxCurrentTCB，
 * lr 里是 EXC_RETURN，两者都必须跨过 htTaskSwitchContext() 调用存活。
 * Handler 模式一律用 MSP，所以这两个字压在 MSP 上，不会污染任务栈。
 *
 * 恢复阶段：r1 是选出的新 TCB，ldmia r0!,{r4-r11} 弹出 8 个字，
 * msr psp 换栈，msr control 置 SPSEL=1，isb 生效。
 *
 * 保存前有两道 cbz 护栏，缺一不可：
 *   - cbz r2,1f 当前没有任务，既没东西可存也没东西可恢复；
 *   - cbz r0,9f PSP 为 0，说明还没有任何任务上下文（第一个任务尚未经
 *     SVC_Handler 进入）；没有这道检查时 stmdb r0! 会写到 0xFFFFFFE0，
 *     内核直接进 HardFault。
 *
 * @warning 标签 9 必须原样返回最初的 EXC_RETURN，绝不能走到下面
 *          orr lr,lr,#0x0D 那段尾巴：那里会强制 Thread 模式改用 PSP，
 *          而 PSP 为 0 恰恰就是标签 9 存在的场景。
 */
__attribute__((naked, used, noinline)) void PendSV_Handler(void)
{
	/*
	 * BASEPRI 临界窗仅包裹 htTaskSwitchContext() 与读取新 pxCurrentTCB：
	 * 旧任务 stmdb 保存与新任务 ldmia 恢复都在任务私有 PSP 栈上完成，
	 * 中断抢占走 MSP 且不改动当前/目标 PSP 与 pxCurrentTCB，缩窄关中断窗以降低 ISR 抖动。
	 */
	__asm volatile(".syntax unified\n"
				   ".thumb\n"
				   "mrs r0, psp\n"
				   "ldr r3, =pxCurrentTCB\n"
				   "ldr r2, [r3]\n"
				   "cbz r2, 1f\n"
				   "cbz r0, 9f\n"
#if HT_PORT_VALIDATE_STACK
			HT_PORT_STACK_CHECK_R0
#endif
				   "stmdb r0!, {r4-r11}\n"
				   "str r0, [r2]\n"
				   "1:\n" HT_PORT_PENDSV_MASK_IRQS "push {r3, lr}\n"
				   "bl htTaskSwitchContext\n"
				   "pop {r3, lr}\n"
				   "ldr r1, [r3]\n" HT_PORT_PENDSV_UNMASK_IRQS "cbz r1, 9f\n"
				   "ldr r0, [r1]\n"
#if HT_PORT_VALIDATE_STACK
			HT_PORT_STACK_CHECK_R0
#endif
				   "ldmia r0!, {r4-r11}\n"
				   "msr psp, r0\n"
				   "movs r0, #0x0D\n"
				   "orr lr, lr, r0\n"
				   "bx lr\n"
				   "9:\n"
				   "bx lr\n"
#if HT_PORT_VALIDATE_STACK
				   "PendSV_StackError:\n"
				   "udf #0\n"
				   "b .\n"
#endif
	);
}

/* 可选的架构钩子，由 third_party/mcoredump 集成方提供实现，这里是弱声明。 */
extern void armv7m_hard_fault_set_callee_regs(const uint32_t regs[8]) __attribute__((weak));
extern int armv7m_hard_fault_exception_hook(void *context) __attribute__((weak));

#ifndef SCB_CFSR_NOCP_Msk
#define SCB_CFSR_NOCP_Msk 0U
#endif
#ifndef SCB_CFSR_INVPC_Msk
#define SCB_CFSR_INVPC_Msk 0U
#endif
#ifndef SCB_CFSR_INVSTATE_Msk
#define SCB_CFSR_INVSTATE_Msk 0U
#endif
#ifndef SCB_CFSR_UNDEFINSTR_Msk
#define SCB_CFSR_UNDEFINSTR_Msk 0U
#endif

/**
 * @brief 硬 fault 现场输出钩子的空默认实现。
 *
 * @param[in] pxFrame 现场快照，此处不使用。
 *
 * @note 应用层给出同名强符号即可接管输出，见 htPort.h 的说明。
 */
__attribute__((weak)) void htFaultReport(const htFaultFrame_t *pxFrame)
{
	(void)pxFrame;
}

/**
 * @brief 硬 fault 处理器的 C 部分：收集现场并交给 htFaultReport()。
 *
 * @param[in] fault_args 指向异常栈帧的指针，由 HardFault_Handler 按
 *                       EXC_RETURN 选择 MSP 或 PSP 后传入。
 *
 * fault_args[0..7] 依次是硬件压栈的 R0、R1、R2、R3、R12、LR、PC、xPSR，
 * 随后再读 SCB 的 CFSR/HFSR/DFSR/AFSR/BFAR/MMFAR 补齐状态寄存器。
 *
 * @note 这里故意不依赖板级 HAL/GPIO，同一份移植层配任意 CMSIS 设备头文件都能编译；
 *       需要落盘 coredump 时由工程实现上面那个弱钩子即可。
 * @warning 本函数在异常上下文里运行且不会返回：进函数先 __disable_irq()，
 *          结尾是死循环，因此现场只能原样交给 htFaultReport() 输出，
 *          不能在这里做延时、调度或任何内存申请。
 */
void HardFault_Handler_C(uint32_t *fault_args, const uint32_t *callee_regs)
{
	__disable_irq();
	if (fault_args == NULL) {
		for (;;) {
		}
	}

	htFaultFrame_t xFrame;
	uint32_t uxIndex;

	xFrame.ulStackPointer = (uint32_t)(uintptr_t)fault_args;
	for (uxIndex = 0U; uxIndex < 8U; uxIndex++) {
		xFrame.ulCore[uxIndex] = fault_args[uxIndex];
	}

	xFrame.ulCfsr = SCB->CFSR;
	xFrame.ulHfsr = SCB->HFSR;
	xFrame.ulDfsr = SCB->DFSR;
	xFrame.ulAfsr = SCB->AFSR;
	xFrame.ulBfar = SCB->BFAR;
	xFrame.ulMmfar = SCB->MMFAR;
	xFrame.ulFaultFlags = 0U;

	if ((xFrame.ulCfsr & SCB_CFSR_NOCP_Msk) != 0U) {
		xFrame.ulFaultFlags |= HT_FAULT_FLAG_NOCP;
	}
	if ((xFrame.ulCfsr & SCB_CFSR_INVPC_Msk) != 0U) {
		xFrame.ulFaultFlags |= HT_FAULT_FLAG_INVPC;
	}
	if ((xFrame.ulCfsr & SCB_CFSR_INVSTATE_Msk) != 0U) {
		xFrame.ulFaultFlags |= HT_FAULT_FLAG_INVSTATE;
	}
	if ((xFrame.ulCfsr & SCB_CFSR_UNDEFINSTR_Msk) != 0U) {
		xFrame.ulFaultFlags |= HT_FAULT_FLAG_UNDEFINSTR;
	}

	htFaultReport(&xFrame);

	if ((armv7m_hard_fault_set_callee_regs != NULL) && (callee_regs != NULL)) {
		armv7m_hard_fault_set_callee_regs(callee_regs);
	}
	if (armv7m_hard_fault_exception_hook != NULL) {
		(void)armv7m_hard_fault_exception_hook(fault_args);
	}

	for (;;) {
	}
}

/**
 * @brief 依据 EXC_RETURN 选择 MSP 或 PSP，压入被调用者保存寄存器后再跳入 C 报告函数。
 *
 * tst lr,#4 检测 EXC_RETURN 第 2 位：为 1 表示异常发生在 Thread 模式，
 * 现场在 PSP 上，取 psp；为 0 表示发生在 Handler 模式，现场在 MSP 上，取 msp。
 * 随后 push {r4-r11} 把进入异常时刻的 R4-R11 压到 MSP 上并把栈顶指针放进 r1，
 * 使 HardFault_Handler_C(fault_args, callee_regs) 能同时拿到完整 R0-R11 现场。
 *
 * @note 用 naked 属性，避免编译器在本函数里压栈而破坏 r0/r1 的传参。
 */
__attribute__((naked, used, noinline)) void HardFault_Handler(void)
{
	__asm volatile(".syntax unified\n"
				   ".thumb\n"
				   "tst lr, #4\n"
				   "ite eq\n"
				   "mrseq r0, msp\n"
				   "mrsne r0, psp\n"
				   "push {r4-r11}\n"
				   "mov r1, sp\n"
				   "ldr r2, =HardFault_Handler_C\n"
				   "bx r2\n");
}

#if (configUSE_TICKLESS_IDLE == 1)
#ifndef HT_PORT_TICKLESS_COMPENSATION_CYCLES
#define HT_PORT_TICKLESS_COMPENSATION_CYCLES 45UL
#endif

#define HT_PORT_SYSTICK_COUNTS_PER_TICK ((uint32_t)(configCPU_CLOCK_HZ / configTICK_RATE_HZ))
#define HT_PORT_SYSTICK_RELOAD_PER_TICK                                                                                \
	((HT_PORT_SYSTICK_COUNTS_PER_TICK > 1UL) ? (HT_PORT_SYSTICK_COUNTS_PER_TICK - 1UL) : 1UL)
#define HT_PORT_MAX_SUPPRESSED_TICKS ((uint32_t)(0x00FFFFFFUL / HT_PORT_SYSTICK_COUNTS_PER_TICK))

_Static_assert(HT_PORT_SYSTICK_COUNTS_PER_TICK > 0UL, "SysTick counts per tick must be > 0");
_Static_assert(HT_PORT_MAX_SUPPRESSED_TICKS >= configEXPECTED_IDLE_TIME_BEFORE_SLEEP,
		"SysTick 24-bit counter cannot satisfy configEXPECTED_IDLE_TIME_BEFORE_SLEEP");

/**
 * @brief 抑制 SysTick 并进入 Cortex-M3 WFI 低功耗休眠，醒来后精确补偿系统节拍与相位。
 */
void htPortSuppressTicksAndSleep(TickType_t xExpectedIdleTime)
{
	uint32_t ulCompensation = (uint32_t)HT_PORT_TICKLESS_COMPENSATION_CYCLES;
	TickType_t xModifiableIdleTime;
	uint32_t ulReloadValue;
	uint32_t ulCtrl;
	uint32_t ulCompletedTicks;
	uint32_t ulNextLoad;

	if (xExpectedIdleTime < (TickType_t)configEXPECTED_IDLE_TIME_BEFORE_SLEEP) {
		return;
	}

	if (xExpectedIdleTime > (TickType_t)HT_PORT_MAX_SUPPRESSED_TICKS) {
		xExpectedIdleTime = (TickType_t)HT_PORT_MAX_SUPPRESSED_TICKS;
	}
	if (ulCompensation >= HT_PORT_SYSTICK_COUNTS_PER_TICK) {
		ulCompensation = HT_PORT_SYSTICK_COUNTS_PER_TICK / 2UL;
	}

	/* 暂停 SysTick（保持 TICKINT 与时钟源，仅清 ENABLE 位）。 */
	SysTick->CTRL &= ~SysTick_CTRL_ENABLE_Msk;

	ulReloadValue = SysTick->VAL + (HT_PORT_SYSTICK_COUNTS_PER_TICK * ((uint32_t)xExpectedIdleTime - 1UL));
	if (ulReloadValue > ulCompensation) {
		ulReloadValue -= ulCompensation;
	}

	/* Cortex-M3 上 PRIMASK=1 时 __WFI() 仍可被使能的 NVIC 中断唤醒，ISR 延迟到 __enable_irq() 后执行。 */
	__disable_irq();
	__DSB();
	__ISB();

	if (htTaskConfirmSleepModeStatus() == HT_SLEEP_ABORT) {
		SysTick->LOAD = HT_PORT_SYSTICK_RELOAD_PER_TICK;
		SysTick->CTRL |= SysTick_CTRL_ENABLE_Msk;
		__enable_irq();
		return;
	}

	xModifiableIdleTime = xExpectedIdleTime;
	htPreSleepProcessing(&xModifiableIdleTime);
	if (xModifiableIdleTime == 0U) {
		SysTick->LOAD = HT_PORT_SYSTICK_RELOAD_PER_TICK;
		SysTick->CTRL |= SysTick_CTRL_ENABLE_Msk;
		__enable_irq();
		return;
	}
	if (xModifiableIdleTime < xExpectedIdleTime) {
		xExpectedIdleTime = xModifiableIdleTime;
		ulReloadValue = SysTick->VAL + (HT_PORT_SYSTICK_COUNTS_PER_TICK * ((uint32_t)xExpectedIdleTime - 1UL));
		if (ulReloadValue > ulCompensation) {
			ulReloadValue -= ulCompensation;
		}
	}

	if (ulReloadValue > 0x00FFFFFFUL) {
		ulReloadValue = 0x00FFFFFFUL;
	}
	SysTick->LOAD = ulReloadValue;
	SysTick->VAL = 0UL;
	SysTick->CTRL |= SysTick_CTRL_ENABLE_Msk;

	__DSB();
	__WFI();
	__ISB();

	/* 仍在 PRIMASK=1 下停表并读取 CTRL，避免退出瞬间跨 tick 造成竞态。 */
	ulCtrl = SysTick->CTRL;
	SysTick->CTRL = ulCtrl & ~SysTick_CTRL_ENABLE_Msk;

	if ((ulCtrl & SysTick_CTRL_COUNTFLAG_Msk) != 0UL) {
		/* 睡满由 SysTick 归零唤醒：清除挂起的 SysTick 中断防止退出临界后重复累加。 */
		SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
		ulCompletedTicks = (uint32_t)xExpectedIdleTime;
		ulNextLoad = HT_PORT_SYSTICK_RELOAD_PER_TICK;
	} else {
		/* 被外设中断提前唤醒：按完整睡眠时间扣除剩余计数值折算整 tick 与当前余量。 */
		const uint32_t ulTotalWindow = (uint32_t)xExpectedIdleTime * HT_PORT_SYSTICK_COUNTS_PER_TICK;
		uint32_t ulCurrentVal = SysTick->VAL;
		uint32_t ulCompletedDecrements;

		if (ulCurrentVal > ulReloadValue) {
			ulCurrentVal = ulReloadValue;
		}
		ulCompletedDecrements = (ulTotalWindow > ulCurrentVal) ? (ulTotalWindow - ulCurrentVal) : 0UL;
		ulCompletedTicks = ulCompletedDecrements / HT_PORT_SYSTICK_COUNTS_PER_TICK;
		if (ulCompletedTicks >= (uint32_t)xExpectedIdleTime) {
			ulCompletedTicks = (uint32_t)xExpectedIdleTime - 1U;
		}
		ulNextLoad = ((ulCompletedTicks + 1UL) * HT_PORT_SYSTICK_COUNTS_PER_TICK) - ulCompletedDecrements;
		if (ulNextLoad == 0UL) {
			ulNextLoad = 1UL;
		} else if (ulNextLoad > HT_PORT_SYSTICK_COUNTS_PER_TICK) {
			ulNextLoad = HT_PORT_SYSTICK_RELOAD_PER_TICK;
		}
	}

	/* 先让 VAL 锁存残留重装值 ulNextLoad，再把 LOAD 恢复成正常 1 tick 周期。 */
	SysTick->LOAD = ulNextLoad;
	SysTick->VAL = 0UL;
	SysTick->CTRL |= SysTick_CTRL_ENABLE_Msk;
	for (uint32_t i = 0U; (i < 8U) && (SysTick->VAL == 0UL); i++) {
	}
	SysTick->LOAD = HT_PORT_SYSTICK_RELOAD_PER_TICK;

	htTaskStepTick((TickType_t)ulCompletedTicks);
	htPostSleepProcessing((TickType_t)ulCompletedTicks);

	__enable_irq();
	__DSB();
	__ISB();
}
#endif /* configUSE_TICKLESS_IDLE == 1 */
