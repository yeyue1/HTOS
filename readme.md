# HTOS

[![HTOS quality gates](https://github.com/yeyue1/HTOS/actions/workflows/main.yaml/badge.svg)](https://github.com/yeyue1/HTOS/actions/workflows/main.yaml)

HTOS 是一个面向 ARM Cortex-M3 的轻量级学习型 RTOS 内核。它提供优先级抢占调度、同优先级时间片、任务延时、任务通知、队列、信号量、静态对象创建和 TLSF 堆分配器，并带有可在 Windows/Linux 上运行的内核回归测试。

> 定位：用于学习、实验和二次开发，不是经过功能安全认证的商业 RTOS。上产品前必须完成目标 MCU 编译、实机压力测试和最坏时序测量。

## 已实现能力

### 任务与调度

- 支持动态创建任务，也可用 `htTaskCreateStatic()` 由调用方提供 TCB 与任务栈，避免运行期堆分配。
- 优先级抢占和同优先级轮转。
- 调度策略可插拔（`kernel/include/htschedpolicy.h`）：默认固定优先级，另有按权重分配同优先级 CPU 的公平分享策略与最早死期优先策略，见下文“可插拔调度策略”一节。
- `htTaskDelay()` 相对延时，支持 32 位 tick 回绕。
- `htTaskDelayUntil()` 绝对周期延时，避免周期任务逐次漂移；错过本周期截止点时返回 `htFAIL`。
- 任务优先级查询/修改、挂起/恢复（挂起延时任务时同步刷新 `xNextTaskUnblockTime`，保持 Tickless 预算精确）、ISR 恢复、状态/名称/当前句柄查询。
- 调度器支持可嵌套的 `htSuspendScheduler()` / `htResumeScheduler()`：挂起期间 `htTaskTickInc()` 仅 O(1) 累加 `uxPendedTicks`、零修改任务链表，最外层恢复时按序回放推迟节拍并补发抢占切换。
- 每个任务带一个 32 位直接通知槽：支持置位、递增、覆盖写、禁止覆盖写、等待和计数式获取，并提供 ISR 发送接口。
- 当前任务自删除时由空闲任务延后回收 TCB 和栈，避免在正在使用的栈上释放自身；任务删除时自动释放其持有的孤儿互斥量并唤醒最高优先级等待者。

### 队列与同步

- FIFO / 优先插队队列：发送、`htQueueSendToFront()`、`htQueueReceive()`、查看（含 `htQueuePeekFromISR()`）、重置和**阻塞安全删除**（`htQueueDelete()` / `htSemaphoreDelete()` / `htEventGroupDelete()` / `htStreamBufferDelete()` / `htMessageBufferDelete()` 销毁前自动排空并唤醒所有阻塞等待任务，通过 `htTCB_t.ucWaitAborted` 令被唤醒任务立即返回失败而不解引用已释放控制块；删除被持有的互斥量时同步解链 `pxHeldMutexList` 并回退持有者继承优先级）。
- 任务上下文支持 0 tick、有限超时和永久等待；有限等待接入调度器延时链表。
- ISR 发送/接收/插队/覆盖写接口可返回是否唤醒更高优先级任务（`htQueueSendFromISR()`、`htQueueSendToFrontFromISR()`、`htQueueOverwriteFromISR()`、`htQueueReceiveFromISR()`）。
- 软件定时器服务（`configUSE_TIMERS` / `kernel/include/httimer.h`）除单次与周期自动重载定时器外，还提供通用中断下半部延迟调用 `htTimerPendFunctionCall()` / `htTimerPendFunctionCallFromISR()`；开启定时器服务并初始化就绪后，`htEventGroupSetBitsFromISR()` 自动走 `O(1)` 命令入队将 `O(N)` 广播唤醒推迟至 `TmrSvc` 守护任务执行（未开启定时器时平滑回退为 ISR 内直接唤醒）。
- `htQueueSpacesAvailable()` 查询剩余容量。
- `htQueueOverwrite()` 与 `htQueueOverwriteFromISR()` 用于长度为 1 的数据队列，保留最新值，适合传感器快照和状态发布。
- `htQueueCreateStatic()` 支持调用方提供队列控制块与数据区；二值/计数信号量和普通/递归互斥量也可静态创建。
- 队列集（`configUSE_QUEUE_SETS`）：把多个队列/信号量聚成一个集合，一次等待其中任意一个有数据，见下文“队列集”一节（互斥量禁止加入队列集，避免破坏优先级继承链）。
- 二值信号量、计数信号量；普通互斥量与递归互斥量均跟踪持有者、拒绝非持有者释放，支持**多把互斥量嵌套持有与乱序释放、沿 `pxWaitingMutex` 链路的有限跳传递式优先级继承/超时传递回退**（含继承期降基优先级保护与删任务孤儿锁自动释放），并默认开启**在线等待图（WFG）死锁环路检测**（`configUSE_MUTEX_DEADLOCK_DETECT = 1`：阻塞入队前沿 `Owner -> pxWaitingMutex -> Owner` 做 `<= 16` 跳有界判环，主动拦截非递归自锁、双任务 AB-BA 及多跳环路死锁并返回 `htERR_DEADLOCK = -2`，可选在临界区外触发弱钩子 `htDeadlockHook(xTask, xMutex)`）。
- 单生产者-单消费者（SPSC）流缓冲区与变长消息缓冲区（`configUSE_STREAM_BUFFERS` / `kernel/include/htstreambuf.h`）：支持触发水位批量唤醒、`size_t` 帧头边界保护、静态分配与 `FromISR` 接口。

### 内存与诊断

- 12 KiB 默认 TLSF 堆，按 8 字节 AAPCS 边界对齐，并将空闲链表指针叠加于空闲载荷区；利用硬件 `CLZ` / `RBIT` 实现 O(1) 尺寸类定位。
- 分配大小溢出检查、非法指针防护、重复释放防护和相邻空闲块合并。
- 释放前校验块的**物理前驱一致性**：`prev_phys_block` 必须满足 `prev + size(prev) == block`（或该块本身就是池内首块）。落在堆内的野指针（任务栈、数据缓冲区里的随机字节）几乎不可能满足该不变式，因此在进入空闲链表之前就被拒绝，不会把仍在使用的内存当作空闲块发出去。
- `htGetFreeHeapSize()`、`htGetMinimumEverFreeHeapSize()`、`htGetTotalHeapSize()` 以及按需零常驻开销的 TLSF 堆碎片诊断接口 `htGetHeapStats()`（最大连续可分配块、已用/空闲块数、外部碎片率）与**位图加速**的 `htHeapCheckIntegrity()`（利用 `fl_bitmap` / `sl_bitmap[fl]` + `tlsf_ffs` 跳过空桶，校核物理链与非空空闲桶双向链及空闲块总数一致性；4 KB 堆实板巡检的最长关中断临界区由全桶扫描的 `54 µs` 降至 `14 µs` 以内）；同时提供定长内存块池（`configUSE_BLOCK_POOL` / `kernel/include/htpool.h`），O(1) 零碎片确定性分配。
- 固定容量任务心跳监督见 `kernel/include/htwatchdog.h`：注册任务后，各任务在有意义的进度点调用 `htWatchdogHeartbeat()`；监控任务仅在 `htWatchdogCheck()` 返回健康时刷新板级 IWDG。首轮检查只建立基线，空注册或任一任务漏报都不健康；删除被监控任务前必须先注销。该机制检查协作式进度，不保证任务结果正确。
- 新建任务栈（PSP）与主中断栈（MSP，`configISR_STACK_SIZE_WORDS` 默认 `256` word，自动避让 `_ebss` 静态区边界）均使用 `0xA5A5A5A5` 涂色，`htGetTaskStackHighWaterMark()` 与 `htGetISRStackHighWaterMark()` 分别返回任务栈与中断栈的历史最小剩余字数（Shell `sysinfo` 中实时输出 `msp_free=<N>w`）。
- 控制台设备采用 C-OOD 虚函数表依赖倒置抽象（`kernel/include/htconsole.h`：`htConsoleOps_t` / `htConsoleDevice_t`）：BSP 通过 `board_get_console_device()` 暴露统一字符设备（含常规读写、恐慌路径 `writePanic` 与防日志穿插锁），应用层在 `main()` 中通过 `shellPortSetConsole()` / `mcd_htos_set_console()` 注入上层组件（未注入时平滑兼容原有弱符号钩子）。
- 已修复并可选接入 **MCoreDump**（上游源码在 `third_party/mcoredump/`，OSAL 适配层在 `components/coredump/`，通过 `-DHTOS_USE_COREDUMP=ON` 开启，支持 HardFault 现场 `R0-R12/SP/LR/PC/xPSR` 与多任务栈 ELF CoreDump 输出）与 **LetterShell**（上游源码在 `third_party/lettershell/`，移植适配与命令表在 `components/shell/`，通过 `-DHTOS_USE_SHELL=ON` 开启，静态命令表零堆零 `printf`，事件驱动唤醒并内置 `sysinfo` / `ps` / `mem` / `lat` / `sched` / `led` / `coredump` 命令）。
- 内核与移植层自身**不调用 `printf`**：诊断文字走 `htTrace()`、诊断数值走 `htTraceValue()`
  （`kernel/include/httrace.h`），硬 fault 现场走 `htFaultReport()`（`arch/arm/cortex-m3/htPort.h`）。
  三者都是弱符号且自带空默认实现，应用层给出同名强符号即可接管输出；本工程的 `app/main.c`
  就是这么做的，统一写 RS485 控制台。因此固件不再链接 newlib 的格式化输出机制。
- 硬 fault 钩子拿到的是一份现场快照（8 个硬件压栈寄存器 + `SCB` 的 `CFSR`/`HFSR`/`DFSR`/`AFSR`/`BFAR`/`MMFAR`
  + 解码出的原因标志），开启 mCoreDump 时还会通过 `push {r4-r11}` 补齐全部核心寄存器生成完整 ELF CoreDump。

### 临界区与中断

- 默认启用 Cortex-M **BASEPRI 分级中断屏蔽**（`configUSE_BASEPRI_CRITICAL = 1`，阈值 `configMAX_SYSCALL_INTERRUPT_PRIORITY = 5`）：仅屏蔽逻辑优先级 `>= 5` 的受管中断（含 `PendSV`、`SysTick`、`USART3` 等），高于阈值（数值 `0..4`）的硬实时外设中断在内核临界区内依然保持零延迟响应；`PendSV_Handler` 中的 `BASEPRI` 临界窗口仅包裹 `htTaskSwitchContext()` 与新任务指针读取，将 `R4-R11` 私有任务栈保存/恢复移出关中断区以进一步降低中断抖动；置 `0` 时可退回 `PRIMASK` 全局关中断。
- `uxCriticalNesting` 记录嵌套深度，归零时才恢复 `BASEPRI` / `PRIMASK`。
- `htEnterCritical()` **先屏蔽中断、再递增嵌套计数**。反序会留下一个可抢占窗口：计数已加、屏蔽尚未生效时若被 SysTick 抢占，换出的上下文会多带一层嵌套，返回后 `htExitCritical()` 只能把计数减到 1，永远走不到恢复中断的分支，系统**静默死锁**（不触发任何 fault）。
- 因此临界区必须短小，且不得在临界区内调用可能阻塞的 API，优先级高于阈值的非受管中断不得调用 `*FromISR` 接口。

### 低功耗（Tickless Idle）

- 支持 `configUSE_TICKLESS_IDLE`（CMake 选项 `-DHTOS_USE_TICKLESS_IDLE=ON`）：当空闲任务就绪且预计空闲时间达到 `configEXPECTED_IDLE_TIME_BEFORE_SLEEP`（默认 2 tick）时，在关中断临界窗口内动态拉长 SysTick 重装值并执行 `__WFI()` 睡眠；SysTick 每滴答周期数与最大抑制滴答上限均为编译期常量并配 `_Static_assert` 校验；醒来后区分 `COUNTFLAG` 睡满唤醒与外设中断（如串口接收）提前唤醒，精确补偿 `xTickCount`、HAL `uwTick`、运行时间统计与 32 位回绕延时链表。
- 非 Tickless 模式下也支持通过 `configUSE_IDLE_WFI = 1` 在空闲任务中执行轻量化 `__WFI()` 降功耗。

### 实时性仪表

`configUSE_LATENCY_STATS` 为 1 时，内核顺手记录两类实时性指标，不需要额外的测量任务或探针：

- **最长关中断临界区**：峰值周期数、峰值发生时的返回地址、调用次数、累计周期数，以及一张 8 桶直方图（边界 1/2/4/8/16/32/64 µs 和一个溢出桶）。
- **SysTick 处理时长**：峰值、次数、累计。这个窗口包含 tick 内部关中断的那一段时间，但并不包含中断响应延迟本身。

计量点嵌在既有路径上，而不是另开采样：

- `htEnterCritical()` 在 `uxCriticalNesting` 由 0 变 1 时读一次 `DWT->CYCCNT` 和调用点；`htExitCritical()` 在嵌套回落到 0 **之前**结算，所以嵌套临界区只统计最外层，且结算发生在 `cpsie i` 之前，不会把随后到来的中断算进这段临界区。`htStartScheduler()` 在切入首个任务前自动调用 `htLatencyReset()` 清零启动初始化阶段的临界区统计，确保运行期读数纯粹反映稳态抖动。
- `htTaskTickInc()` 在关中断之后取起始周期，在 `__enable_irq()` 之前结算。
- 快照与复位用 `__get_PRIMASK()` / `__set_PRIMASK()` 直接关中断，**刻意不走 `htEnterCritical()`**，否则仪表会统计自己。

```c
htLatencySnapshot_t snapshot;

htLatencyGetSnapshot(&snapshot);
uint32_t ulMaxUs = htLatencyCyclesToUs(snapshot.ulCriticalMaxCycles);
uint32_t ulTickUs = htLatencyCyclesToUs(snapshot.ulTickMaxCycles);
/* snapshot.ulCriticalCaller 可交给 addr2line 反解 */
```

实板实测（STM32F103C8T6，72 MHz，Debug `-O0` 构建，25 s 抓包）：

| 指标 | 读数 |
|------|------|
| 临界区峰值 | 3 µs（`0x08000e22` → `htWatchdogCheck()`，8 条表项扫描） |
| 临界区均值 | 2 µs，25 s 内约 423 万次调用，溢出桶为 0 |
| SysTick 峰值 | 23 µs |
| SysTick 均值 | 18 µs（`-O0` 下偏大；Release 构建会明显下降） |

精度校验做过一次反向验证：在 `main()` 启动后人为制造恰好 2 ms 的关中断自旋，仪表读出
`crit max=2000us caller=0x0800185d`，`addr2line` 把该地址解回 `main()` 中制造自旋的那一行，
溢出桶同时从 0 变成 1。读数与调用点都对得上，说明周期差换算和峰值/调用点配对没有错位。

启用与代价：

- 构建层 `-DHTOS_LATENCY_STATS=ON`（CMake 选项 `HTOS_LATENCY_STATS`），默认关闭。
- 关闭时四个埋点宏展开成 `((void)0)`，代码与数据**零增量**（text 11632 / data 28 / bss 5808）。
- 打开时 text 12388 / data 28 / bss 5880，即 **+756 字节 Flash、+72 字节 RAM**。
- 桶边界由 `configCPU_CLOCK_HZ`（默认 72000000）换算，改主频时必须同步该宏，否则 µs 读数失真。

限制：只覆盖内核显式临界区和 tick 处理，不测中断响应延迟与 ISR 时长；不测单次抖动的分布
只给桶计数；`DWT->CYCCNT` 在调试器暂停时不会停表，调试读数的绝对值仅作参考。

## 配置开关

`kernel/include/htconfig.h` 中的配置宏均已真正门控对应实现：包含 `configUSE_PREEMPTION`、
`configUSE_TIME_SLICING`、`configUSE_BASEPRI_CRITICAL`、`configMAX_SYSCALL_INTERRUPT_PRIORITY`、
`configUSE_TICKLESS_IDLE`、`configEXPECTED_IDLE_TIME_BEFORE_SLEEP`、`configUSE_IDLE_WFI`、
`configMAX_PRIORITIES`、`configTOTAL_HEAP_SIZE`、`configMINIMAL_STACK_SIZE`、`configISR_STACK_SIZE_WORDS`、
`configUSE_MUTEXES`、`configUSE_RECURSIVE_MUTEXES`、`configUSE_MUTEX_DEADLOCK_DETECT`、`configUSE_DEADLOCK_HOOK`、`configUSE_COUNTING_SEMAPHORES`、
`configUSE_TASK_NOTIFICATIONS`、`configUSE_QUEUE_SETS`、`configUSE_TIMERS`、
`configUSE_EVENT_GROUPS`、`configUSE_BLOCK_POOL`、`configUSE_STREAM_BUFFERS`、`configSUPPORT_STATIC_ALLOCATION`、
`configUSE_TRACE_FACILITY`、`configUSE_IDLE_HOOK`、`configCHECK_FOR_STACK_OVERFLOW`、
`configUSE_TICK_HOOK`、`configUSE_MALLOC_FAILED_HOOK`、`configGENERATE_RUN_TIME_STATS`、
`configUSE_STATS_FORMATTING_FUNCTIONS`、`configUSE_SCHED_POLICY_FAIR_SHARE`、
`configUSE_SCHED_POLICY_EDF`、`configUSE_LATENCY_STATS`。
`configCPU_CLOCK_HZ`（默认 72000000）用于将 DWT 与 SysTick 周期换算为微秒和滴答。

三个常用诊断钩子都是**弱符号**，不提供同名强符号也能编译通过，默认实现什么也不做：

- `htTickHook()`：每毫秒在 SysTick 内部调用一次，此时中断屏蔽，因此必须短小、
  不得调用任何可能阻塞的 API。
- `htMallocFailedHook(size_t)`：`htPortMalloc()` 因空间不足返回 NULL 时调用一次。
  纯静态配置（`configTOTAL_HEAP_SIZE` 为 0）下每次分配都必然失败，钩子同样会触发，
  正好暴露"以为有堆其实没有"的误用。
- `htDeadlockHook(TaskHandle_t, SemaphoreHandle_t)`：当 `configUSE_MUTEX_DEADLOCK_DETECT` 与 `configUSE_DEADLOCK_HOOK` 均为 `1` 且在线等待图检测到互斥量死锁环路时，在退出临界区后调用一次，便于记录环路触发任务与目标互斥量。

头文件末尾包含编译期配置审计：例如 `configUSE_STATS_FORMATTING_FUNCTIONS`、公平分享/EDF 策略及 mCoreDump 均要求 `configUSE_TRACE_FACILITY == 1`，`configUSE_RECURSIVE_MUTEXES == 1` 要求 `configUSE_MUTEXES == 1`，`configEXPECTED_IDLE_TIME_BEFORE_SLEEP` 在开启 Tickless 时必须 `>= 2`，避免错配静默失效。

### 任务表 htTaskList()

`configUSE_STATS_FORMATTING_FUNCTIONS` 为 1 时提供 `size_t htTaskList(char *pcWriteBuffer, size_t uxBufferSize)`，
把全部任务的名称、状态、优先级、栈高水位与 CPU 占比拼成一张文本表：

```c
char line[200];
size_t used = htTaskList(line, sizeof(line));
board_console_write(line, (uint32_t)used);
```

实板抓包（三个任务）输出如下：

```text
name     s prio stk rt%
blink    r 1 110 3%
logger   r 2 175 0%
```

列含义：`s` 是状态字母（`R` 运行、`r` 就绪、`B` 阻塞、`S` 挂起、`?` 无效），`prio` 是
当前优先级，`stk` 是栈高水位的**剩余字**数，`rt%` 是该任务占用的 CPU 百分比（自启动以来
的平均值，需要 `configGENERATE_RUN_TIME_STATS` 为 1，否则恒为 0）。

拼接过程不用 `printf`、不申请堆，缓冲区写满即截断，末尾永远保留 `'\0'`；遍历期间关闭中断，
因此只适合调试输出，不要放在高频路径上。固件侧用 `-DHTOS_STATS_FORMATTING=ON` 打开
（代价约 696 字节 Flash、RAM 零增量——表缓冲放在调用者栈上）；库默认关闭，关闭时整块代码被裁掉。

### 可插拔调度策略

调度器本身不认识任何具体算法：它只调用 `kernel/include/htschedpolicy.h` 里的一张操作表
（`vInitialise` / `vTaskCreated` / `vTick` / `pxSelectNext` / `xShouldPreempt`），一个
`const htSchedPolicy_t` 实例就是一个策略对象。新增算法只需写一个新的 const 实例并登记，
不必改调度核心。内置三种：

- `htSchedPolicyFixedPriority`（默认）：优先级高者先跑，同优先级按时间片轮转，行为与改动前一致。
- `htSchedPolicyFairShare`（`configUSE_SCHED_POLICY_FAIR_SHARE`）：优先级仍是硬边界，同一优先级内
  按权重分配 CPU。记账用 stride 整数加法（`ulVruntime += 1048576 / weight`），没有除法、没有 64 位、
  没有红黑树；tick 回绕用有符号差值比较。
- `htSchedPolicyEdf`（`configUSE_SCHED_POLICY_EDF`）：同样先取最高优先级的就绪档，这一档里死期最近的
  先跑；该档里没有登记死期的任务时退化为固定优先级轮转。

策略既可以在启动前登记，也可以在运行中热切换：`htSchedSetPolicy()` 在两种时机语义一致——
换掉策略对象，再让新策略接管现有任务。

```c
#if (configUSE_SCHED_POLICY_FAIR_SHARE == 1)
	/* 启动前登记：行为最可预测，推荐 */
	if (htSchedSetPolicy(&htSchedPolicyFairShare) != htPASS) {
		/* 策略对象不完整（pxSelectNext / xShouldPreempt 为空） */
	}
	(void)htSchedSetWeight(s_logger_task, 2048U);   /* 标准份额 1024，本行等于 2 倍 */
#endif

#if (configUSE_SCHED_POLICY_EDF == 1)
	/* 运行中热切换：例如收到命令后从固定优先级切到 EDF */
	if (htSchedSetPolicy(&htSchedPolicyEdf) == htPASS) {
		(void)htSchedSetDeadline(s_control_task, xTickCount + 8U);   /* 8 ms 后到期 */
	}
#endif
```

热切换的边界（每一条都有主机测试覆盖）：

- 原子：换指针、初始化、退出都在同一个临界区里，tick 中断看不到“半个策略”。
- 立即生效：调度器已启动时额外补一次 `htTaskYield()`，下一次选择就走新策略，不必等下一个滴答；
  在中断里调用同样生效，实际切换由中断退出时的 PendSV 完成。
- 幂等：重复登记同一个策略对象是空操作，不会清掉已积累的记账。
- 只重置记账，不动任务参数：虚拟时间、漏期标志清零，但 `htSchedSetWeight()` /
  `htSchedSetDeadline()` 设过的权重与死期保留，切回来还在。

公平分享只对**可运行**任务分配 CPU 份额：睡着的任务不攒配额，唤醒时虚拟时间会被抬到
`下界 - 4 个 tick` 附近（对应 Linux 的 `place_entity()`），避免“睡一觉回来独占 CPU”。
EDF 的周期任务每轮都要重新登记死期，否则下一次漏期不会被识别；漏期次数用
`htSchedEdfGetDeadlineMisses()` 读取，`htSchedEdfClearDeadlineMisses()` 清零。

实板 A/B（同一优先级放两个满负荷任务，各自 128 word 栈；20 s 抓包、每 1 s 采样）：

| 策略 | 配置 | 实测一方 CPU 份额 |
| --- | --- | --- |
| 固定优先级 | 时间片轮转 | 499‰ : 501‰（50 : 50） |
| 公平分享 | 权重 1024 : 2048 | 330‰ : 670‰（33 : 67） |
| 最早死期 | 死期 500 : 1500；8 s 后双双取消；16 s 后重新登记 | 1000‰ : 0 → 两档交替（退化为轮转）→ 1000‰ : 0 |

代价（实测于同一份测量固件）：关闭时零成本，整块代码被 `--gc-sections` 裁掉；打开公平分享
约 +580 字节 Flash，打开最早死期约 +150 字节 Flash；TCB 各 +8 字节/任务（三个任务即 +24 字节）。
tick 记账只多一次 32 位加法，抢占判断仍是 O(同档任务数)。

注意：公平分享与 EDF 都只在**同一优先级内**重排，跨优先级仍是高优先级绝对优先；
需要全局公平（把优先级降级为权重）属于另一种语义，本内核不提供，以免破坏硬实时任务的抖动上限。

### 队列集 htQueueSetCreate()

`configUSE_QUEUE_SETS` 为 1（默认）时，可以把多个队列/信号量聚成一个集合，用一次调用等待
“其中任意一个有数据”，不必逐个轮询：

```c
static uint8_t set_storage[4 * sizeof(QueueSetMemberHandle_t)];
static uint8_t queue_storage[2 * sizeof(uint32_t)];
static htQUEUE_t set_buffer;
static htQUEUE_t queue_buffer;

QueueSetHandle_t set = htQueueSetCreateStatic(4U, set_storage, &set_buffer);
QueueHandle_t queue = htQueueCreateStatic(2U, sizeof(uint32_t), queue_storage, &queue_buffer);
(void)htQueueAddToSet(queue, set);

uint32_t value = 0;
QueueSetMemberHandle_t member = htQueueSelectFromSet(set, htTimeToTicks(100U));
if (member == queue) {
	(void)htQueueReceive(queue, &value, 0U);   /* 数据仍在成员里，集合只报告“谁有” */
}
```

语义（完整契约写在 `kernel/include/htqueue.h` 的接口注释里）：

- 集合本身就是一个队列，元素是成员句柄；`htQueueSelectFromSet()` 只取句柄，**不搬数据**。
- 成员每成功入队一项就往集合投一个令牌；从成员取数据不产生令牌。
- 集合容量必须不小于各成员容量之和；满了就丢令牌（ISR 路径不能阻塞），容量不足表现为漏唤醒。
- 成员加入集合前必须为空，否则其中的旧数据不产生令牌；已加入的成员不能再加入第二个集合。
- 成员未从集合摘除前不允许删除，集合还有成员时也不允许删除（两者都静默拒绝，句柄继续有效）。
- 二值/计数信号量也可以作为成员（它们本质上是队列）；`htQueueSelectFromSetFromISR()` 供 ISR 使用。

关闭该开关时，相关 API 与每个队列上的三个集合字段（12 字节）一起消失。固件默认没有队列，
因此默认开启不增加任何 RAM 与 Flash；实测使用时的代价是**约 1320 字节 Flash**，RAM 只取决于
调用方自建的集合与成员对象，内核不额外分配。

## 任务心跳监督与硬件看门狗

任务卡死不会自己报错：优先级最高的任务一旦在某个循环里原地打转，其它任务连 tick 都拿不到。
本工程用一层很薄的协作式心跳监督把这种失速暴露给 STM32F103 的独立看门狗（IWDG）：

- 内核侧（`kernel/include/htwatchdog.h`、`kernel/diag/htwatchdog.c`）只有一张固定容量的注册表，容量由
  `configWATCHDOG_MAX_TASKS`（默认 8）给出，**不申请任何堆**。
- `htWatchdogRegister(task)` 注册需要被监督的任务，`htWatchdogUnregister(task)` 注销
  （删除任务前必须先注销）；重复注册、容量耗尽、注销未注册的任务都返回 `htFAIL`。
- `htWatchdogHeartbeat()` 由任务在**有意义的进度点**调用，只认当前任务；未被注册的任务调用返回 `htFAIL`。
- `htWatchdogCheck()` 由监控任务周期调用：首次调用只建立基线并返回 `htFALSE`，其后要求
  **每个** 已注册任务的计数都前进才返回 `htTRUE`；有任务漏报时不推进快照，因此持续漏报会一直不健康。
  注册表为空也返回 `htFALSE`。
- `htWatchdogReset()` 清空注册表，供内核初始化和主机测试使用。

板级复位源留在 `bsp/stm32f103c8t6/`：`board_watchdog_init()` 用 `IWDG_PRESCALER_256` + `Reload = 0x0FFF`
启动看门狗（LSI 名义 40 kHz 下约 26.2 s，实际窗口随 LSI 偏差伸缩），`board_watchdog_refresh()`
喂一次狗。内核不碰任何寄存器，因此换 MCU 时只需换这两个函数。

应用侧的接法就是让一个高优先级任务当监工，**它自己不注册、也不给自己报心跳**——
否则它可以用自己的执行替自己续命，监督便失去意义：

```c
static void prv_monitor_task(void *param)
{
	(void)param;
	for (;;) {
		if (htWatchdogCheck() == htTRUE) {
			board_watchdog_refresh();   /* 只有全体心跳前进才喂狗 */
		}
		htTaskDelay(APP_MS_TO_TICKS(500U));
	}
}
```

本工程的 `app/main.c` 就是这个结构：`blink`（低优先级）和 `logger`（普通优先级）各在
循环末尾报一次心跳，`watchdog` 任务以高优先级每 500 ms 检查一次。整块监督的代价是
**约 772 字节 Flash、752 字节 RAM**（RAM 是注册表 + 一个 512 字节栈的静态任务）。

验证方式不止“跑起来没复位”：把 `logger` 的心跳停掉后，监控任务连续 30 余次检查都不健康，
不再喂狗，板子在约 26 s 后被 IWDG 复位；读 `RCC_CSR` 的 `IWDGRSTF` 位可以确认复位源就是看门狗。
反过来，正常固件连续运行 90 s 以上（远超一个看门狗周期）`IWDGRSTF` 保持为 0。

> 注意：这只检查“任务还在推进”，不检查推进的结果对不对；也不覆盖中断服务程序卡死
> （SysTick 停摆时心跳同样会停，因而仍会被复位）。

## 快速上手

```c
#include "htos.h"
#include "htutils.h"

static void SensorTask(void *argument)
{
	(void)argument;
	TickType_t last_wake = xTickCount;

	for (;;) {
		/* 读取传感器、发送数据等 */
		(void)htTaskDelayUntil(&last_wake, htTimeToTicks(10U));
	}
}

int main(void)
{
	htOSInit();

	TaskHandle_t sensor = NULL;
	if (htTaskCreate(SensorTask, "sensor", 256U, NULL, HT_NORMAL_TASK, &sensor) != htPASS) {
		/* 堆空间不足或参数无效 */
		for (;;) {}
	}

	htOSStart();
	for (;;) {}
}
```

任务栈深度的单位是 `StackType_t` word；Cortex-M3 上 256 word 通常是 1024 字节。

### 只保留最新数据

```c
QueueHandle_t latest_sample = htQueueCreate(1U, sizeof(uint32_t));
uint32_t sample = 123U;

if (latest_sample != NULL) {
	(void)htQueueOverwrite(latest_sample, &sample);
}
```

### 查看栈余量

```c
UBaseType_t remaining_words = htGetTaskStackHighWaterMark(sensor);
if (remaining_words < 32U) {
	/* 记录风险，并根据最坏路径增加栈预算 */
}
```

### 栈溢出检测

打开 `configCHECK_FOR_STACK_OVERFLOW` 后，内核在每次任务切换时同时检查被换下任务栈（PSP）以及主中断栈（MSP）栈底 4 个字是否仍为填充值 `0xA5A5A5A5`（MSP 哨兵被踩穿时以 `xTask = NULL, pcTaskName = "ISR_MSP"` 触发钩子）：

```c
void htStackOverflowHook(TaskHandle_t xTask, const char *pcTaskName)
{
	/* 记录任务名并停机；继续运行只会写坏相邻内存 */
	(void)xTask;
	board_console_write(pcTaskName);
	for (;;) {
	}
}
```

该钩子默认是弱符号的死循环，不覆盖也能安全停机。代价是每次切换多 4 次比较（本工程 text +76 B、bss 不变）。只查栈底 4 个字意味着它能发现“写穿栈边界”，但发现不了恰好落在栈内的越界写——后者仍需调试器或静态分析。

实测三个任务的栈余量都很充裕（blink 22/128、logger 69/192、idle 23/128 字）。故障注入（128 字栈里放 512 B 局部数组）时，该钩子在实板上准确报出 `task=hog` 并停机。

### 用任务通知代替单元素队列

任务通知直接存放在目标任务的 TCB 中，适合事件位、轻量计数器和“一对一”唤醒：

```c
/* 生产者：合并多个事件位。 */
(void)htTaskNotify(worker, 0x05U, HT_NOTIFY_SET_BITS);

/* worker 任务：等待通知，并在读取后清除所有事件位。 */
uint32_t events = 0U;
if (htTaskNotifyWait(0U, UINT32_MAX, &events, htBLOCKED_INDEFINITELY) == htPASS) {
	/* 处理 events */
}
```

`htTaskNotifyGive()` / `htTaskNotifyTake()` 提供计数信号量式语义；ISR 中使用 `htTaskNotifyFromISR()` 或 `htTaskNotifyGiveFromISR()`，并检查 `pxHigherPriorityTaskWoken`。

### 静态创建任务与队列

静态对象不会调用 `htPortMalloc()`，其控制块和存储区必须在对象整个生命周期内保持有效：

```c
static htTCB_t worker_tcb;
static StackType_t worker_stack[configMINIMAL_STACK_SIZE];
static htQUEUE_t sample_queue_buffer;
static uint8_t sample_queue_storage[4U * sizeof(uint32_t)];

TaskHandle_t worker = htTaskCreateStatic(WorkerTask, "worker", configMINIMAL_STACK_SIZE, NULL,
		HT_NORMAL_TASK, worker_stack, &worker_tcb);
QueueHandle_t samples = htQueueCreateStatic(
		4U, sizeof(uint32_t), sample_queue_storage, &sample_queue_buffer);
```

本工程的 `app/main.c` 即用这套接口创建 `blink` 与 `logger` 两个任务：栈和 `htTCB_t` 都是文件级静态对象，运行期不再向堆申请任何任务存储。仅把创建方式换成静态后，实板 30 s 日志里的堆余量就从动态版本的 10036 B 升到 11612 B，差值 1576 B 正好是两个 TCB 加栈；再按下一节把堆整块去掉，SRAM 才算真正收回来。

### 完全去掉堆（纯静态分配）

把 `configTOTAL_HEAP_SIZE` 设为 `0`，整个 TLSF 池连同 12 KB 的 `g_tlsf_heap` 一起被裁掉；`htPortMalloc()` 恒返回 NULL，动态创建接口全部失败，只能用上面的静态接口。内核自己的空闲任务在该配置下改用编译期静态栈，因此系统仍可调度。

本仓库的固件构建**默认就是这套纯静态配置**，由 `CMakeLists.txt` 的缓存变量 `HTOS_HEAP_BYTES`（默认 `0`）通过 `-DconfigTOTAL_HEAP_SIZE=` 注入；`kernel/include/htconfig.h` 只给这一个宏加了 `#ifndef` 包裹，所以库默认仍是 12 KB，只有构建层显式覆盖时才变。想恢复带堆固件执行 `cmake -DHTOS_HEAP_BYTES=12288 ...` 即可。

相对上一版全部动态创建的固件（text 11116 / bss 15736），纯静态构型的实测尺寸为 text 9424 / bss 5024，即 **Flash −1692 B、SRAM −10712 B**；把 `HTOS_HEAP_BYTES` 改回 12288 重建，尺寸回到 text 11132 / bss 17248，可见差异确实只来自那个池。实板验证：0 堆固件连续运行 30 s，71 行完整上报、`heap_free=0` 恒定、`tasks=3` 含空闲任务、无 fault。

## 主机测试

需要 Python 3 和 GCC 或 Clang。

```bash
python tests/run_tests.py --build --cc gcc
python tests/run_tests.py --build --cc clang
python tests/run_tests.py --clean
```

也可在 `tests/` 目录使用 `make test`。主机回归包含 17 个测试套件，覆盖链表、TLSF 堆与位图加速碎片/完整性诊断、定长块池、队列/信号量/队列集、流/消息缓冲区、软件定时器与 `TmrSvc` 下半部延迟调用、事件标志组（含 `FromISR` O(1) 延迟广播）、任务通知、静态对象、传递式与多互斥量嵌套优先级继承、在线等待图（WFG）互斥量死锁检测、IPC 对象阻塞安全删除唤醒、删任务孤儿锁释放、调度器挂起期推迟节拍回放、挂起延时任务唤醒缓存刷新、有限超时、tick 回绕、任务状态转换、可插拔调度策略（固定优先级/公平分享/EDF）、实时性延迟统计、MSP 中断栈高水位与哨兵检测、控制台设备依赖注入、MCoreDump ELF 生成、LetterShell CLI（含 `mem` / `msp_free`）以及 Tickless Idle。

统一构建入口在 `codex_build.toml`：

```bash
python <embedded-build-check>/scripts/build_router.py validate --config codex_build.toml
python <embedded-build-check>/scripts/build_router.py build --config codex_build.toml --profile host_tests_ai_guard
```

## CI/CD

`.github/workflows/main.yaml` 在每次推送到 `main`/`master` 和 Pull Request 时执行：

- Linux GCC：`-Wall -Wextra -Wpedantic -Werror`。
- Linux Clang：AddressSanitizer + UndefinedBehaviorSanitizer。
- Windows Clang：验证测试入口的跨平台性。
- clang-format、clang-tidy 和 cppcheck：静态质量门禁。格式门禁覆盖 `kernel/`（含公开头、私有头与各子域源码）、`arch/`、`components/`、`app/`、`bsp/` 和 `tests/`，第一方代码全部受管。
- Cortex-M 边界语法编译：覆盖系统封装、任务、调度器和工具代码。

`tests/stubs/` 中的 CMSIS 头文件只用于编译门禁，不模拟中断、寄存器或上下文切换。

`clangd` 的索引缓存生成在 `.cache/` 下（每个头文件和源文件一个 `.idx`），属于本机编辑器产物，已在 `.gitignore` 中忽略，不入库。

## 代码注释约定

全仓库统一使用 Doxygen 风格注释，正文为简体中文，文件编码 UTF-8（无 BOM）：

- 每个 `.c`/`.h` 文件开头是 `@file` + `@brief` 文件头；函数写明 `@brief`、`@param[in/out]` 与 `@return`，需要注意的语义用 `@note`，会崩溃或会阻塞的坑用 `@warning`。
- 结构体成员和枚举值用行尾 `/**< ... */`，宏用上方的 `/** ... */`。
- 不使用 `//` 行注释。
- 文件末尾必须有一个换行，clang 的 `-Wnewline-eof` 会把它当错误。
- 类型名、函数名、寄存器名保留英文，只把说明文字写成中文。
- `.clang-format` 中设置了 `ReflowComments: false`：中文按字符数折行会算错宽度，注释版式由作者控制，代码缩进仍交给 clang-format。

提交前可以自检：脚本会把每个文件的注释剥离后与 `HEAD` 比较，要求代码逐字节不变，并检查编码、`//` 残留和 `@file`/`@brief` 是否存在。

```bash
python scripts/check_comments.py kernel/include/httask.h kernel/core/httask.c
```

## 目录结构

```text
HTOS/
├── kernel/                  # 100% HAL-free 内核领域层（CMake 独立子目标 htos_kernel）
│   ├── include/             #   Public API 与配置（应用层/BSP 仅可见此目录）
│   ├── private/             #   Private 内部头（htkernel_internal.h, htmutex_internal.h，编译期对外隔离）
│   ├── core/                #   核心运行时：htos, htscheduler, httask, htlist, htutils
│   ├── sched/               #   可插拔调度策略族：htschedpolicy, htschedfair, htschededf
│   ├── ipc/                 #   同步通信对象：htqueue, htsemaphore, hteventgroup, htstreambuf, httimer
│   ├── mm/                  #   内存管理对象：htmem (TLSF), htpool (定长块池)
│   └── diag/                #   诊断观测对象：htlatency, htwatchdog
├── arch/                    # CPU 移植层（arm/cortex-m3, host）
├── components/              # 第一方中间件适配层（shell, coredump）
├── third_party/             # 第三方只读上游组件（lettershell, mcoredump）
├── bsp/stm32f103c8t6/       # 板级支持包与 OpenOCD 配置（feat 分支）
├── vendor/                  # ST CMSIS / HAL 与链接脚本只读库（feat 分支）
├── app/                     # 板级示例应用入口（feat 分支）
├── tests/                   # 跨平台主机回归测试与 stubs
├── scripts/                 # 仓库自检与体积报告脚本
├── codex_build.toml         # 统一构建 profile
└── .github/workflows/       # GitHub Actions 质量门禁
```

## 已知限制与后续方向

- `main` 分支保留纯净 HAL-free 内核、`arch/`、`components/`、`third_party/` 与主机测试；`feat/f103-onboard-bringup` 分支额外包含 `bsp/stm32f103c8t6/`、`app/`、`vendor/` 与 CMake/Ninja 固件工程。
- `arch/arm/cortex-m3/htPortContext.c` 已改为 GCC/Thumb 内联汇编，可直接由 `arm-none-eabi-gcc` 构建；CMSIS 核心头文件通过 `HT_PORT_CORE_HEADER` 覆盖，SRAM 栈地址检查默认关闭，启用时用 `HT_PORT_VALIDATE_STACK`、`HT_PORT_SRAM_START` 和 `HT_PORT_SRAM_END` 按链接脚本配置。
- 普通互斥量与递归互斥量均已实现完整持有者校验、跨锁嵌套持有及乱序释放、沿 `pxWaitingMutex` 链路的传递式优先级继承/超时回退（上限 16 跳防环）、在线等待图死锁环主动拦截（返回 `htERR_DEADLOCK`）以及删任务/删锁自动解链与优先级回退（`htTCB_t.pxHeldMutexList` / `pxWaitingMutex`）；当需要把“释放权交给另一任务”时，仍请使用二值信号量。
- 静态分配已覆盖任务、通用队列、二值/计数信号量、普通/递归互斥量、流/消息缓冲区、软件定时器、事件标志组与固定块池。
- 软件定时器（`kernel/include/httimer.h`）、24 位事件标志组（`kernel/include/hteventgroup.h`）与 SPSC 流/消息缓冲区（`kernel/include/htstreambuf.h`）均通过对应开关门控，关闭时零开销。
- `configGENERATE_RUN_TIME_STATS` 为 1 时，`htGetCPUUsage()`、`htGetIdleRunTimePercent()` 和
  `htGetRunTimeCounter()` 返回基于 `DWT->CYCCNT` 的实测值（百分比为自启动以来平均值，Tickless 休眠期间由 `htTaskStepTick()` 按等效周期补偿）。
- 栈高水位是涂色扫描的历史估计；`configCHECK_FOR_STACK_OVERFLOW` 检查栈底 4 个字；STM32F103 无 MPU/PSPLIM，硬件级隔离需在具备 MPU 的 Cortex-M3/M4/M33 目标上扩展。
- MCoreDump 默认写入当前 SRAM `.bss` 缓冲或串口输出（受只读链接脚本约束未使用 `.noinit` 持久段，需要跨复位持久化可在链接脚本放开后定义 `MCD_USE_NOINIT_SECTION=1`）。
- 板级控制台支持轮询与中断异步 TX（`-DHTOS_ASYNC_CONSOLE=ON`）以及 RXNE 中断接收（`HTOS_USE_SHELL=ON` 自动开启）；大吞吐日志可进一步升级为 DMA 传输或 SEGGER RTT。

## License

见 [LICENSE](LICENSE)。
