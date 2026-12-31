# minirtos 核心原理与开发学习笔记

本笔记作为 `minirtos` 从零构建过程的配套原理手册，系统记录内核整体架构决策、Cortex-M4 硬件底层机制、核心数据结构布局与各阶段防坑推演。后续每完成一个开发里程碑，持续在此追加对应章节。

---

## 第一篇｜`minirtos` 整体架构与底层机制总纲

在写具体调度代码与汇编之前，先把一个生产级小型 RTOS 最核心的五个架构命题想透：**系统分层与生态解耦、内存所有权与生灭边界、中断屏蔽与延迟抢占协议、硬件双栈与 FPU 演进预留、同步原语与优先级继承架构**。

---

### 1. 系统分层与 `minibuf` 物理独立架构

#### 1.1 五层解耦拓扑与生态边界

![minirtos 系统分层与生态协同架构](images/arch_layers.png)

#### 1.2 为什么 `minibuf` 绝不内嵌进 `minirtos`？

很多一体化嵌入式系统喜欢把网络缓冲池直接揉进内核，这会带来两个严重的工程副作用：要么裸机/其他 RTOS 没法单独复用缓冲库，要么不需要跑协议栈的纯控制工程被迫背上数据包管理开销。

两者的**内存生命周期本质完全不同**：
- **`minibuf` 管理的是“运行期高频生灭、跨层共享的数据包”**：一秒钟可能成千上万次从外设 DMA 产生、切片（Slice）、克隆（Clone）、拼链（Chain）并释放，因此必须构建**固定块池 + 带外 4B 引用计数控制表**。
- **`minirtos` 管理的是“控制块与执行上下文存储”**：TCB、任务栈（从 256B 到数 KB 跨度极大）、信号量、互斥量与消息环形槽位。若强行用固定块池分配任务栈，会导致严重的内部内存碎片；若内置通用堆分配器（`malloc`），又会产生外部碎片、不确定耗时并丧失 `.map` 文件编译期内存全透明的优势。

因此架构上确立铁律：
1. **双向零依赖**：`minirtos` 核心库不包含任何 `minibuf` 头文件，也不造通用 `mr_mempool` 与 `minibuf` 重叠；`minibuf` 亦可独立运行于裸机、FreeRTOS 或 `minirtos`。
2. **薄适配层按需桥接**：仅在编译协议栈联动工程时，加入几十行的 `glue/minibuf/mb_port_minirtos.c`，将 `minibuf` 的 `MB_CRIT_ENTER/EXIT` 宏映射至 `minirtos` 的**硬临界区（`mr_irq_save / mr_irq_restore`）**，即可同时保护线程态与 DMA/UART ISR 态下的零拷贝收发包。

#### 1.3 “策略与机制分离”支撑宿主机测试先行

- **内核层（`src/`，纯标准 C99）**：只负责状态机推进与**“下一个谁最该跑”**的策略仲裁，严禁出现任何内联汇编、NVIC/SCB 寄存器地址或芯片头文件。
- **移植层（`port/`，窄接口契约）**：只负责**“怎么伪造栈帧、怎么开关中断、怎么切栈”**的平台机制。
- **直接工程收益**：同一套 `src/` 内核源码既能接 `port/cortex_m4` 上板运行，也能接 `port/host_test` 在 Windows/Linux PC 上秒级跑通 32 位 Tick 溢出回绕、多锁优先级继承等极端时序单元测试，告别“带着状态机 Bug 上板盲调 HardFault”。

---

### 2. 零分配器“内存借用模型”与无 Idle 回收生灭架构

`minirtos` 既坚持**内核零动态分配器**，又完整支持**运行期动态创建与销毁任务**。核心思想是**“存储归调用方所有，内核只校验、借用与挂载；任务销毁后将所有权干净归还调用方”**。

![零分配器「内存借用模型」与任务生灭安全边界架构](images/arch_mem_ownership.png)

#### 2.1 脏内存防覆盖双层安检（`32-bit Magic` + `g_all_tasks`）

调用方在运行期传入 `mr_task_init()` 的内存可能来自静态 `.bss`（默认全 `0`），也可能来自外部 `malloc` 或片外扩展 SDRAM（**充满未初始化的随机脏字节**）。为了防止用户误对一个**已经在运行/阻塞的活任务 TCB** 再次调用 `mr_task_init()` 把内核链表打断，同时又不能被脏内存误伤：

1. **快路径（`O(1)` 耗时）**：检查 `tcb->magic == 0x4D52544B ("MRTK")`。对于 `.bss` 或 99.99999998% 的随机脏内存，一次 32 位整数比较直接不相等，无需调用方事先 `memset` 清零即可立刻放行初始化。
2. **慢路径（100% 消除巧合误判）**：万一随机脏数据恰好撞上 `0x4D52544B`（42 亿分之一概率），或是用户真的传了一个活任务进来，内核遍历一次全局存活注册链 `g_all_tasks` 核对指针：
   - 指针确在存活链中 → 确认为企图覆盖活任务，精确拦截并返回 `MR_ERR_BUSY`；
   - 指针不在存活链中 → 确认为脏数据巧合，安全覆写初始化。

#### 2.2 任务五态生命周期与绕开 FreeRTOS Idle 回收的底层原理

在 FreeRTOS 中，任务自删（`vTaskDelete(NULL)`）必须把 TCB 和栈丢进待回收链表，留给最低优先级的 **Idle 任务** 去释放——如果系统业务繁忙导致 Idle 任务长期得不到调度，死掉任务的内存就一直无法复用（经典内存饥饿坑）。

`minirtos` 通过精确区分 **“他删”** 与 **“自删”** 的硬件栈占用时机，彻底绕开了 Idle 回收：

![minirtos 任务生命周期与借用内存归还状态机](images/task_lifecycle.png)

- **他删（`mr_task_delete(other)`）为什么能同步立即归还？**
  - 在单核 Cortex-M4 上，既然调用者 `Task A` 正在执行，CPU 的硬件线程栈指针 `PSP` 必然指在 `Stack_A` 上，被删目标 `Task B` **绝不可能占用当前 CPU 寄存器与 `PSP`**。
  - 因此在硬临界区内把 `Task B` 从就绪表/等待链/延时链/存活链全部摘除，并清零 `B->magic = 0`、置 `TERMINATED` 后，**`mr_task_delete()` 返回 `MR_OK` 的那一瞬间，`Task B` 的内存就已经 100% 脱离内核**，下一行代码立刻 `free` 或原地重新 `mr_task_init` 绝对安全。
  - *防坑红线*：若调用方误将**当前运行任务自身**传给 `mr_task_delete(self)`，内核直接拒绝并返回 `MR_ERR_BUSY`——从 API 层面物理阻止用户写出 `mr_task_delete(self); free(my_stack);` 这种“站在已释放栈上继续跑函数”的自杀代码。
- **自删（`mr_task_exit()` 或入口函数 `return`）为什么必须设 `DYING` 过渡态？**
  - **Cortex-M4 硬件异常压栈陷阱**：自删任务调用 `mr_task_exit()` 时，CPU 的 `PSP` **还踩在它自己的栈上**！当退出硬临界区以响应 `PendSV` 切栈的瞬间，**Cortex-M4 硬件在进入异常的第一拍会自动往当前 `PSP` 压入 8 个寄存器（32 字节硬件异常帧）**！如果在开中断前就过早把该任务标为 `TERMINATED`（已归还），一旦切栈前插进一个外设 ISR 或旁观状态被判定为可复用，硬件自动压栈就会踩坏已归还的内存。
  - **破局机制**：`mr_task_exit()` 将任务摘出调度队列后先置为 `DYING`（**暂不清零 `magic`**，阻止在彻底切离栈前被重初始化），随后挂起 `PendSV`；等到 `PendSV_Handler` 执行时，发现旧任务为 `DYING`，**跳过保存 `R4~R11` 的无用功**，直接把硬件 `PSP` 切往新任务的 `next_tcb->sp`；**在硬件 `PSP` 彻底离开旧栈之后**，`PendSV` 顺手将旧 TCB 的 `magic` 清零并置 `TERMINATED`。哪怕系统 100% 满载、Idle 永远没机会运行，自删内存也在同一次 `PendSV` 完成的几十纳秒内干净归还。
- **删除与互斥量的交互契约**：
  - **正持有互斥量的任务禁止被他删（返 `MR_ERR_BUSY`）**：互斥量保护的是业务共享数据的不变量，若任务改了一半数据被强杀并由内核强行替它解锁，会把残缺脏数据暴露给下一个拿锁者；拒绝删除能迫使业务走干净的停机握手。
  - **正阻塞等待互斥量的任务被他删**：摘除其等待节点后，立即触发该互斥量持有者的**继承优先级回退重算**，防止持锁任务因高优等待者消失而永久虚高。

---

### 3. 两级并发保护与双指针异步尾链切换架构

Cortex-M4 拥有极其精妙的硬件中断控制器（NVIC），`minirtos` 的并发与抢占设计完全顺应硬件特性展开，不做冗余软件模拟：

![两级并发保护（BASEPRI / 调度锁）与双指针异步尾链切换架构](images/arch_deferred_preempt.png)

#### 3.1 为什么用 `BASEPRI` 而不是一刀切的 `PRIMASK`（`CPSID I`）？

- `CPSID I` 会把除 NMI/HardFault 以外的**所有中断一刀切关死**。在电机控制、数字电源或高速采样场景下，几微秒的内核链表操作抖动都可能影响超硬实时保护环路。
- Cortex-M3/M4 提供 **`BASEPRI` 阈值屏蔽寄存器**：`mr_irq_save()` 仅写入 `MR_CFG_MAX_SYSCALL_IRQ_PRIO` 阈值，只屏蔽数值大于等于该阈值的受管中断，而**更高优先级的硬实时中断完全不受 RTOS 影响，保持零抖动直通**（唯一契约是这类超特权 ISR 不可调用 RTOS API）。

#### 3.2 硬临界区 vs 调度器锁：两级保护怎么选？

| 保护原语 | 底层动作 | 是否屏蔽受管外设中断 | 允许调用的上下文 | 典型用途 |
|---|---|---|---|---|
| **硬临界区**<br/>`mr_irq_save / restore` | 保存并抬升 `BASEPRI`（支持嵌套） | **是**（耗时必须极短且有常数上界） | **线程态 + ISR 态**<br/>（含 `mb_port` 桥接） | 保护内核位图、双向链表指针、环形队列头尾索引不被 ISR 打断撕裂 |
| **调度器锁**<br/>`mr_sched_lock / unlock` | 仅递增 `lock_nest` 计数器 | **否**（外设中断全程正常响应！） | **仅限线程态**<br/>（ISR 误调返 `MR_ERR_ISR_CTX`） | 线程间多步关联状态更新但耗时较长、不希望阻塞串口/DMA 实时收包中断；最外层 `unlock` 归零时自动补发期间欠下的抢占 |

#### 3.3 `g_mr_curr_tcb` 与 `g_mr_next_tcb` 双指针延迟切换协议

初学者写 RTOS 最容易犯的致命错误是：在 C 调度函数里算出新任务后直接写 `curr_tcb = new_tcb; trigger_pendsv();`。

- **为什么绝对不能在 C 代码里提前改 `g_mr_curr_tcb`？**
  - 因为置位 `PENDSVSET` 只是向硬件提交了一个**最低优先级（`0xFF`）的异步切换请求**，此时若正处于外设 ISR 中或硬临界区尚未退出，CPU 并不会立刻切栈！
  - 如上图下部 `T1 -> T4` 所示：在真正进入 `PendSV_Handler` 前，完全可能嵌套进来第二个更高优先级的外设中断（如 DMA ISR），唤醒了比刚才 `Task_Mid (10)` 更高优的 `Task_High (2)`。
  - 采用**双指针协议**后：`g_mr_curr_tcb` 严格代表**“当前物理占据 CPU 线程栈 `PSP` 的那个任务”**（永远只允许 `PendSV_Handler` 在真正搬移完寄存器切栈时修改）；而 C 调度器每次只负责刷新目标指针 **`g_mr_next_tcb`**。嵌套中断期间无论刷新多少次 `g_mr_next_tcb`，所有外设 ISR 全部退出后，硬件**尾链（Tail-Chaining）**只会进一次 `PendSV_Handler`，一步到位从 `Task_Low` 切到最终赢家 `Task_High`！
- **顺理成章砍掉 FreeRTOS 的 `pxHigherPriorityTaskWoken` 尾巴参数**：
  - FreeRTOS 之所以让用户在每个 `xQueueSendFromISR(..., &woken)` 末尾手动调 `portYIELD_FROM_ISR(woken)`，是为了兼容没有 `PendSV` 异步尾链的上古 8/16 位单片机。
  - 在 `minirtos` 中，所有 `*_from_isr()` 接口一旦唤醒了更高优任务，**内核内部直接写 `PENDSVSET`** 即可——硬件自动推迟并合并到最外层 ISR 退出时切换，公开 API 清爽直接，零漏写风险。
- **防同优先级饥饿的时间片保留铁律**：
  - 新建或从阻塞唤醒的任务统一挂入同优先级队列**队尾（`insert_tail`）**，不无故打断正在运行的同级伙伴；
  - 当正在运行的任务 `A`（例如配额 `10` 拍，刚运行 `3` 拍还剩 `slice_rem = 7`）被高优先级任务短暂抢占、随后高优任务阻塞又切回 `A` 时，**`A` 保留在原级队首且严格保留 `slice_rem = 7` 继续倒扣（严禁重置回 `10`）**——否则一旦系统中存在高频短周期高优任务，同优队首任务的时间片将被无限续杯，导致排在队尾的同级伙伴永久饥饿（完整 7 类调度事件行为表见 [manual.md](manual.md#32-同优先级入队位置与防饥饿时间片slice_rem状态机)）。

---

### 4. Cortex-M4 双栈隔离（`MSP` / `PSP`）与二期 FPU 零返工架构

![Cortex-M4 双栈物理隔离（MSP / PSP）与二期 FPU 零返工演进架构](images/arch_cm4_stacks_fpu.png)

#### 4.1 双栈物理隔离如何帮 MCU 省下大量静态 RAM？

- 如果不切双栈（所有任务和中断混用同一个栈指针）：假设系统创建了 10 个任务，而最坏情况下会发生 3 层中断嵌套消耗 `384B` 栈空间，那么**每一个任务的静态栈都必须额外多留出这 `384B` 余量**（白白浪费 `10 × 384B = 3840B` RAM！）。
- 采用 **`MSP + PSP` 物理隔离**后：
  - 任务在 Thread Mode 下各自使用借用的 `PSP` 栈（遇到异常时，任务自己的 `PSP` 只需承受硬件自动压入的 32B 入口帧）；
  - 一旦进入任何 ISR 或 `PendSV`/`SysTick`（Handler Mode），CPU 硬件自动切换为使用全局唯一的 **`MSP` 主栈**。3 层中断嵌套的栈开销只记在 `MSP` 一处；且启动调度器执行 `SVC 0` 时，顺手把 `MSP` 重置回链接脚本定义的 `_estack` 栈顶，把 `main()` 初始化阶段用过的临时局部变量栈 100% 回收给中断专用。

#### 4.2 把 `exc_return` 放进 TCB 偏移 `4` 的前瞻巧思

第一版我们在 CMake 中显式锁定 `-mfloat-abi=soft`（`MR_CFG_ENABLE_FPU = 0`），但提前在 TCB 偏移 `4` 处钉死了 `uint32_t exc_return`（初始值 `0xFFFFFFFD`）：
- **守住 8 字节天然对齐**：很多开源移植把进入 `PendSV` 时的 `LR`（即 `EXC_RETURN`）跟 `R4~R11` 一起压进任务栈——8 个通用寄存器加 1 个 `LR` 变成 **9 个 32 位字（36 字节）**，直接破坏了 AAPCS 要求的 **8 字节栈对齐**，不得不填充废字或做运行时对齐修正。
- **二期零改动开启 Lazy Stacking**：将 `exc_return` 存入 `TCB [0x04]` 后，一期软件压栈固定 8 个字（32B）+ 硬件帧 8 个字（32B）= **64B（严格 8B 对齐）**；二期开启 Cortex-M4F 硬件惰性压栈时，`PendSV` 只需增加 `#if MR_CFG_ENABLE_FPU` 包裹的 **6 条条件指令**，外部 API 与 TCB 布局零破坏。

#### 4.3 FPU（`FPv4-SP-D16`）软硬件惰性压栈接力原理与两大防坑规矩

![Cortex-M4 初始 64B 伪栈帧、SVC/PendSV 原子汇编流与 FPU 惰性接力图纸](images/arch_asm_and_fpu_flow.png)

1. **32 个浮点寄存器的软硬件对半分工与接力真相**：
   - **`S0~S15 + FPSCR`（加 1 个对齐保留字共 18 字 = 72B）归硬件惰性管理**：任务首次执行浮点指令时硬件自动置 `CONTROL.FPCA = 1`。此后发生异常时，硬件仅在 `PSP` 上**空出 72B 座位**（地址记入 `FPCAR` 寄存器，暂不写 RAM，确保不碰浮点的普通 ISR 零额外延迟），并将进入异常时的 `LR` Bit 4 清为 `0`（`0xFFFFFFED`）。
   - **`S16~S31`（16 字 = 64B）归 `PendSV` 按需管理**：`PendSV` 执行 `TST lr, #0x10` 发现 Bit 4 为 `0` 时，执行 `VSTMDBEQ r1!, {s16-s31}`——**由于 `VSTMDB` 本身是浮点指令，CPU 硬件在执行它的瞬间会先自动冻结流水线，把悬在寄存器里的旧任务 `S0~S15` 刷入刚才 `FPCAR` 指向的 72B 空位，随后再压入 `S16~S31`**！完全没碰过浮点的任务 `LR` 保持 `0xFFFFFFFD`，跳过 `VSTMDBEQ`，维持 64B 最小栈耗。
2. **首任务启动的 `FPCA` 污染防护（防 `HardFault`）**：
   - 若用户在 `main()` 启动内核前做过一次 `float` 运算，`CONTROL.FPCA` 会被置 `1`，导致进入 `SVC_Handler` 时的硬件 `LR` 变为扩展帧返回码 `0xFFFFFFE9`。
   - **硬规矩**：`SVC_Handler` 写 `CONTROL` 时必须显式赋 `0x02`（切 `PSP` 的同时**强制清零 `FPCA = 0`**），且退出异常时**严禁直接 `BX lr`**，必须显式加载首个任务 `first_tcb->exc_return`（`0xFFFFFFFD`）执行 `BX`；同时开启 FPU 时通过配置宏自动抬高 `MR_PORT_MIN_STACK_BYTES` 下限（覆盖 200B 完整浮点帧）。

#### 4.4 Cortex-M4 汇编移植层的五条硅片级铁律

1. **C 内联与独立 `.S` 物理隔离**：`mr_port_irq_save / restore / is_in_isr` 仅 2~4 条指令，用 `static inline` 消除函数跳转开销；直接读写栈指针的 `SVC_Handler` 与 `PendSV_Handler` 必须放入独立的 `mr_port_asm.S`，杜绝编译器在不同优化等级下插入函数序言污染 `SP`。
2. **64B 初始伪栈帧硬契约**：由高地址栈顶向下依次铺设硬件 8 字（`xPSR = 0x01000000` 必置 Thumb 位、`PC = entry`、`LR = mr_task_exit_trampoline`、`R12`、`R3..R1`、`R0 = arg`）与软件 8 字（`R11..R4`，初始 `tcb->sp` 指向 `R4`）。
3. **`PendSV_Handler` 内部短暂锁 `BASEPRI` 保证原子交接**：`PendSV` 处于最低优 `0xFF`，可被受管外设 ISR 抢占。进入 `PendSV` 第一步即抬升 `BASEPRI`（仅包裹约 18 条指令、`< 0.15us` @ 168MHz，超硬实时中断仍零抖动穿透），将“存旧 `sp` / 判 `DYING` 切 `PSP` 清 `magic` / 交接 `curr = next` / 弹新 `sp`”锁为不可分割的原子事务，在 `BX` 返回前一行恢复 `BASEPRI = 0`。
4. **两个硬件初始化保命红线**：
   - **`BASEPRI` 高位左移**：Cortex-M4 仅实现高 4 位优先级（`MR_CFG_NVIC_PRIO_BITS = 4`），逻辑阈值 `5` 必须左移 4 位写成 `0x50`（`MR_CFG_BASEPRI_MASK`），否则直接写 `0x05` 会被硬件截断为 `0x00` 导致临界区彻底失效；
   - **强制初始化 `PendSV` 为 `0xFF` 最低优**：复位后 `PendSV` 默认优先级为 `0x00`（最高优），启动首任务前必须由内核写 `SCB->SHPR3` 将其锁到 `0xFF`，防止外设 ISR 置位 `PENDSVSET` 时被 `PendSV` 反向抢占触发 `INVPC UsageFault`。
5. **三处精准内存与指令屏障（依循 ARM AN321 指南）**：
   - `mr_port_irq_save()` 执行 `MSR basepri, r0` 后紧跟 **`ISB`**（堵住 3 级流水线解码期 1 周期中断溜入窗口；恢复开中断时无需屏障）；
   - `SVC_Handler` 修改 `CONTROL` 切换 `PSP` 后紧跟 **`ISB`**；
   - 线程态写 `SCB->ICSR = PENDSVSET` 请求同步阻塞切换后紧跟 **`DSB + ISB`**（确保写缓冲刷达 NVIC，阻塞函数不会多往下溜达执行后续指令）。

---

### 5. 同步通信（IPC）、紧急插队与深水区防御架构

第一版三大同步通信原语全部建立在统一内核私有等待底座 **`mr_waitq_t`** 之上，并在架构层面一次性封死了消息背压、紧急插队、链式提权动态重排、故障分流与外设 HAL 时基共存六大深水区边界：

![架构深水区闭环：消息紧急插队、链式提权动态重排与双轨错误防线](images/arch_ipc_and_guards.png)

#### 5.1 消息队列 `mr_mq_t`：双向阻塞背压与 `send_urgent` 紧急插队

1. **双向阻塞背压（`recv_waitq` + `send_waitq`）**：
   - 调用方提供 `msg_size × capacity` 连续静态数组（任意字节粒度 `memcpy` 值拷贝，既可传传感器采样结构体，也可传 4 字节 `mb_buf_t *` 指针实现零拷贝传包）。
   - 控制块内置两个 8B 等待队列：队列为空时消费者阻塞于 `recv_waitq`（新消息到达时通过 `tcb->wait_msg` 零中转直拷唤醒，防止被半路高优任务截胡）；**队列已满时线程态生产者支持带超时阻塞于 `send_waitq` 等待空槽**（ISR 版 `*_from_isr` 永不阻塞，满则立返 `MR_ERR_FULL`）。
2. **`mr_mq_send_urgent` / `mr_mq_send_urgent_from_isr` `O(1)` 紧急插队机制**：
   - **情况 A（队列为空且 `recv_waitq` 有等待者）**：直接把紧急消息 `memcpy` 进队首最高优消费者 `wait_msg` 并当场唤醒，零延迟送达。
   - **情况 B（环形缓冲有空闲槽位）**：普通 `send` 写 `tail` 并后移；**`send_urgent` 将 `head` 索引逆退一格（`head = (head == 0) ? cap - 1 : head - 1`）并写入新 `head`**，耗时严格 `O(1)`，下一个 `mr_mq_recv()` 第一个读出的就是这条紧急指令。
   - **情况 C（队列已满且线程态 `send_urgent` 阻塞在 `send_waitq` 等空槽）**：利用 TCB 现有的 `sched_flags` 置位 `MR_TF_MQ_URGENT`（零额外内存开销）；一旦消费者读走 1 条消息腾出空槽，唤醒该紧急发送者时自动识别标志并将消息压入 **`head - 1` 队首**而非 `tail` 队尾，确保背压场景下紧急插队语义依然 100% 不退化。

#### 5.2 非递归互斥量与优先级继承的三大严密边界

- **克制边界**：首版不开放外部动态改优先级 `mr_task_prio_set()`，所有运行期优先级变动 100% 收敛在互斥量继承内部；不支持递归加锁（持有者重入直接返回 `MR_ERR_DEADLOCK`，非持有者解锁返回 `MR_ERR_NOT_OWNER`）。
- **完备优先级继承状态机**：
  1. **阻塞队列动态摘链重排（防隐性反转关键步）**：统一由内部原语 `mr_task_update_eff_prio(task, new_prio)` 修改有效优先级——若目标任务此时正阻塞在另一把锁的 `mr_waitq` 上，**自动将其从该 `waitq` 摘出并按新 `eff_prio` 重新有序插入**，确保锁释放时按提权后的新优先级优先获锁（主动提权或释放锁降权回就绪表时统一插新优先级队尾并重置时间片；普通被抢占则留驻原级队首保留剩余时间片）。
  2. **有界链式传递**：顺着 `tcb->wait_obj -> owner` 向上传递提权，最大深度受 `MR_CFG_PI_MAX_CHAIN_DEPTH (8)` 约束，保证硬临界区关中断耗时严格有界。
  3. **持多锁逐级回退与超时/他删动态降权**：借助 `tcb->held_mutex_list` 扫描剩余持有锁的最高等待者计算精确回退值；当高优等待者因超时放弃或被 `mr_task_delete()` 删除时，联动重算锁持有者优先级。

#### 5.3 双轨错误防御、IPC 克制 `deinit` 与时基/Idle 协同契约

1. **双轨错误分流（`mr_err_t` vs `mr_panic_hook_t`）**：
   - **同步调用违约一律返回 `mr_err_t`**：包括在 **`mr_sched_lock()` 锁定期间（`lock_nest > 0`）调用任何可能阻塞的接口**（立即同步拒绝并返回 `MR_ERR_STATE`，杜绝锁死调度器后自挂起死机）、线程与 ISR 混调 API（`MR_ERR_ISR_CTX`）、参数与对齐错误。
   - **异步/无返回值致命损坏触发 `mr_panic_hook_t`**：当 `PendSV` 切栈检出栈底魔数哨兵被踩（`MR_PANIC_STACK_OVERFLOW`）或任务调 `mr_task_exit()` 自删时仍持有互斥量（`MR_PANIC_EXIT_WITH_MUTEX`），调用用户可注册的 `mr_panic_hook(code, tcb)`（未注册时默认关中断停机保现场）。
2. **IPC 对象魔数与克制销毁 `mr_*_deinit()`**：
   - `mr_sem_t` / `mr_mutex_t` / `mr_mq_t` 头部统一设 `32-bit magic`（未 `init` 野对象调用读写直接返 `MR_ERR_STATE`）。
   - 提供 `mr_sem_deinit` / `mr_mutex_deinit` / `mr_mq_deinit`：凡 `waitq` 非空或互斥量未解锁，**一律拒绝销毁并返回 `MR_ERR_BUSY`**，迫使业务先按序停机解锁。
3. **防 `0.01ms` 早醒与 `SysTick` / `Idle` 硬件协同**：
   - 提供毫秒保底转换宏 **`MR_MS_TO_TICKS_AT_LEAST(ms)`（向上取整并 `+ 1` 拍）**，消除在滴答末尾发起 `delay(1)` 导致实际仅睡几微秒的量化早醒风险。
   - 公开 `void mr_tick_isr(void)` 供板级 `SysTick_Handler` 与芯片厂商库（如 `HAL_IncTick()`）并排调用；内核进入 `RUNNING` 前 `mr_tick_isr()` 安全早退。
   - 硬临界区采用局部变量保存恢复 `mr_irq_state_t state = mr_irq_save()`（与 `minibuf` 的 `MB_CRIT_ENTER(state)` 原型完全同构）；内置 `Idle` 循环支持低功耗 `mr_idle_hook()`（如 `__WFI()`），铁律严禁在钩子内调用阻塞 API。

---

### 6. IPC 控制块零空洞布局、652B 静态 RAM 账本与十大全局不变式

将信号量（`20B`）、互斥量（`24B`）、消息队列（`36B`）的字节级布局与内核固定底噪一次性锁定后，整个 RTOS 的每一字节静态内存都可在编译前精确推算，并配套三级诊断开关 `MR_CFG_CHECK_LEVEL (0/1/2)` 对内核十大数学不变式（完整条目与 API 矩阵见 [manual.md](manual.md)）进行自动化审计：

![IPC 三大控制块零空洞字节布局、内核 652B 静态 RAM 账本与不变式审计分级](images/arch_ipc_layout_ram.png)

---

## 第二篇｜Step 1 实录：内核核心数据结构与内存布局精解

对应源码：[mr_types.h](../include/mr_types.h)、[mr_port.h](../port/mr_port.h)、[mr_internal.h](../src/mr_internal.h)、[mr_kernel.c](../src/mr_kernel.c)、[test_s1_layout_list.c](../tests/host/test_s1_layout_list.c)

本篇落实第一篇总纲所需的最底层静态数据积木：在零动态分配前提下，让任务依靠 TCB 内部的 **4 颗正交侵入式节点** 同时穿梭于内核四套队列结构。

---

### 1. TCB 四节点与内核队列全景挂载拓扑

![Step 1：TCB 四节点布局与内核队列全景挂载拓扑](images/s1_data_topology.png)

---

### 2. 侵入式双向循环链表（`mr_list_node_t`）

`mr_list_node_t` 仅含 `prev` 和 `next` 两个指针（32 位下占 **8 字节**），既充当队列的**哨兵表头（Sentinel Head）**，也充当嵌入控制块内部的**挂载节点（Member Node）**：

![侵入式双向循环链表原理：内存对比与三态不变量](images/s1_intrusive_list.png)

- **零额外内存与零间接寻址**：节点直接嵌在 `mr_task_t` 内部，拿到节点指针后减去编译期常数偏移 `offsetof(mr_task_t, sched_node)`（即 `MR_CONTAINER_OF`），`0` 运行时开销直接反推 TCB 首地址。
- **哨兵头消灭所有条件分支**：空表也有哨兵头自环兜底（`head->next == head`），往空表插首节点、往表尾追加、删掉唯一节点全都是完全相同的 **4 次指针赋值**，无任何 `if (head == NULL)` 分支，保证关中断临界区指令数恒定。
- **摘链自环保证 `O(1)` 判链与幂等安全**：初始化或 `mr_list_remove()` 摘除后立即将节点重置为 `prev = self, next = self`：
  1. `mr_list_is_linked(node)` 只需看 `node->next != node` 即可 `O(1)` 立判是否在链；
  2. 对已摘除节点重复调用 `mr_list_remove()` 只是自赋值，绝不会解引用空指针触发 HardFault。
- **`O(1)` 同优先级轮转（`mr_list_rotate_left`）**：队首任务时间片耗尽时，仅把 `head->next` 摘下再插回 `head` 之前（变为队尾 `head->prev`），同级下一个任务自然顶上队首。

---

### 3. TCB（`mr_task_t`）92 字节零空洞布局

#### 3.1 Cortex-M4（32 位 ABI）字节级偏移表

结构体字段顺序经过严格对齐编排，**0 字节隐式编译器填充（Zero Padding）**，并由 `MR_STATIC_ASSERT` 在 `arm-none-eabi-gcc` 编译期锁死尺寸与关键偏移：

| 字节偏移 | 字段定义 | 大小 | 分区与设计硬契约 |
|---|---|---|---|
| `0x00 (0)` | `void *sp` | 4B | **汇编硬契约区**：锁死在偏移 `0`，`PendSV` 汇编一条 `ldr r1, [r0]` 直接读写 `PSP` |
| `0x04 (4)` | `uint32_t exc_return` | 4B | **汇编硬契约区**：初值 `0xFFFFFFFD`，二期开启 FPU 惰性压栈时的判断锚点 |
| `0x08 (8)` | `mr_stack_elem_t *stack_base` | 4B | **栈边界区**：指向 8B 对齐栈空间的最低地址（栈底魔数哨兵槽） |
| `0x0C (12)` | `size_t stack_bytes` | 4B | **栈边界区**：对齐后可用栈总字节数（供容量校验与二期栈水位扫描） |
| `0x10 (16)` | `uint32_t magic` | 4B | **身份与状态区**：存活期置 `0x4D52544B` (`"MRTK"`)，内存归还用户前清 `0` |
| `0x14 (20)` | `const char *name` | 4B | **身份与状态区**：ASCII 诊断名称指针，方便 GDB 直观查看 |
| `0x18 (24)` | `uint8_t state` | 1B | **身份与状态区**：`TERMINATED(0)` / `READY(1)` / `RUNNING(2)` / `BLOCKED(3)` / `DYING(4)` |
| `0x19 (25)` | `uint8_t base_prio` | 1B | **身份与状态区**：静态固有优先级（用户 `0..30`，Idle 独占 `31`） |
| `0x1A (26)` | `uint8_t eff_prio` | 1B | **身份与状态区**：当前有效优先级（优先级继承提权时 `eff_prio < base_prio`） |
| `0x1B (27)` | `uint8_t sched_flags` | 1B | **身份与状态区**：内部标志位（与前 3 个 `uint8_t` 紧凑拼满 4B，零填充浪费） |
| `0x1C (28)` | `mr_task_fn_t entry` | 4B | **时间片与握手区**：任务入口函数指针 |
| `0x20 (32)` | `void *arg` | 4B | **时间片与握手区**：传入任务入口的用户参数 |
| `0x24 (36)` | `uint32_t time_slice` | 4B | **时间片与握手区**：同优先级轮转时间片配额（ticks） |
| `0x28 (40)` | `uint32_t slice_rem` | 4B | **时间片与握手区**：当前剩余时间片（递减至 `0` 触发同级左旋轮转） |
| `0x2C (44)` | `mr_tick_t wake_tick` | 4B | **时间片与握手区**：挂入 `tick_list` 时的绝对唤醒时刻（`now + timeout`） |
| `0x30 (48)` | `mr_err_t wait_err` | 4B | **时间片与握手区**：唤醒原因回传槽（`MR_OK` / `MR_ERR_TIMEOUT` 等） |
| `0x34 (52)` | `void *wait_obj` | 4B | **时间片与握手区**：当前阻塞等待的 IPC 对象指针（用于删任务/链式提权反查） |
| `0x38 (56)` | `void *wait_msg` | 4B | **时间片与握手区**：消息队列阻塞等待时的接收/发送直拷暂存指针 |
| `0x3C (60)` | `mr_list_node_t sched_node` | 8B | **侵入式节点区**：挂入 `ready_list[eff_prio]` 或 IPC 的 `mr_waitq_t` |
| `0x44 (68)` | `mr_list_node_t timer_node` | 8B | **侵入式节点区**：挂入全局延时链 `g_tick_list` |
| `0x4C (76)` | `mr_list_node_t all_node` | 8B | **侵入式节点区**：挂入全局存活注册链 `g_all_tasks` |
| `0x54 (84)` | `mr_list_node_t held_mutex_list` | 8B | **侵入式节点区**：作为双向链表头，统领本任务当前持有的所有互斥量 |
| **`0x5C (92)`** | **总计大小** | **92B** | **由 `MR_STATIC_ASSERT` 在 `arm-none-eabi-gcc` 下强制校验** |

#### 3.2 四颗侵入式节点的生命周期正交矩阵

| 节点名 | 角色 | 挂载去向 | 能否与其他节点合并复用？ |
|---|---|---|---|
| `sched_node` | 成员节点 | `ready_list[eff_prio]` **或** `mr_waitq_t` | **内部二选一复用**：任务不可能既就绪又阻塞，故就绪链与 IPC 等待链共用此节点。 |
| `timer_node` | 成员节点 | 全局 `g_tick_list` | **不可合并**：带超时等信号量 `sem_take(100)` 时，`sched_node` 在信号量等待链上，同时 `timer_node` 必须在延时链上。 |
| `all_node` | 成员节点 | 全局 `g_all_tasks` | **不可合并**：任务无论就绪还是阻塞，存活期间必须始终挂在注册链上（防脏内存误判活任务 + 全局巡检）。 |
| `held_mutex_list` | **链表头** | 统领多把 `mr_mutex_t.held_node` | **不可合并**：任务持有一把锁后仍会继续运行、就绪、甚至阻塞等第二把锁；且一对多关系必须由 TCB 充当表头。 |

---

### 4. 满递减栈空间契约与 32 级 `O(1)` 就绪队列架构

Cortex-M4 采用 **满递减栈（Full-Descending Stack，向低地址压栈）** 并要求异常进出时 **`SP` 8 字节对齐**；就绪队列采用固定 **260 字节** 的 `uint32_t bitmap + lists[32]` 结构：

![Cortex-M4 满递减栈空间布局 与 32 级位图 O(1) 就绪队列](images/s1_stack_and_readyq.png)

- **栈对齐与栈底哨兵**：底层采用 `typedef uint64_t mr_stack_elem_t;` 天然对齐 8 字节边界；栈空间最低地址 `stack_base[0]` 写入 `0xDEADBEEFCAFEBABE`，一旦任务压栈越界最先破坏该字，上下文切换时仅需一次内存读取比对即可捕获。
- **单周期位图寻优与 GDB 友好映射**：令 `bit p` 直接对应优先级 `p`（`0` 最高，`31` 最低），在 GDB 中检视 `bitmap = 0x80000401` 一眼即可读出就绪级；调用 `mr_port_ctz32(bitmap)` 在 Cortex-M4 上编译为两条单周期指令 `RBIT + CLZ`（并附带纯 C99 De Bruijn `O(1)` 查表兜底互验）。
- **`RUNNING` 任务留驻队首技巧**：任务被选中进入 `RUNNING` 时不从 `lists[eff_prio]` 摘除，保持位图位为 `1`。这样任意时刻全局最高优仲裁永远只是一句无分支的 `mr_readyq_peek_highest(&rq)`，且时间片未耗尽时 `SysTick` 对就绪队列 **0 写操作**。

---

### 5. 两条有序等待链：`mr_waitq_t` 与防回绕 `tick_list`

#### 5.1 优先级等待队列（`mr_waitq_t`）—— 8 字节实现“高优插队 + 同优 FIFO”

单把信号量/互斥量上的等待任务极少（通常 1~4 个），若每对象都配 260B 位图会导致静态 RAM 暴涨。`mr_waitq_insert()` 仅用 8B 表头配合一行**严格小于（`<`）**判断：

```c
if (task->eff_prio < cur->eff_prio) {
    break; /* 插在第一个优先级比自己低的任务前面 */
}
```

因为只有严格小于才停下，同优先级的后来任务会自动滑到同级队列末尾插入——**同时满足“高优先级抢先唤醒”与“同优先级严格先来后到（FIFO）”**。

#### 5.2 绝对唤醒时刻延时链（`tick_list`）—— 模 `2^32` 半空间防溢出回绕

32 位系统 Tick 在回绕边界上的二补数环形半空间判定原理如下：

![32 位系统 Tick 溢出回绕与模 2^32 二补数半空间比较原理](images/s1_tick_wrap_ring.png)

#### 5.3 带超时 IPC 等待的双链并发挂载与互摘时序

当任务执行带超时的同步等待（如 `sem_take(&sem, 100)`）时，`sched_node` 与 `timer_node` 双线协同及两路唤醒（提前到达 vs 超时到期）的对称摘链流程如下：

![Step 1：带超时 IPC 等待的双链协同与唤醒竞态收敛](images/s1_dual_list_timeout.png)

---

## 第三篇｜Step 2-A 实录：内核心脏、系统钩子、两级并发锁与宿主机仿真桩

对应源码：[mr_port.h](../port/mr_port.h)、[mr_api.h](../include/mr_api.h)、[mr_kernel.c](../src/mr_kernel.c)、[mr_port_host.c](../port/host_test/mr_port_host.c)、[mr_port_cm4_stub.c](../port/cortex_m4/mr_port_cm4_stub.c)、[test_s2a_core_locks.c](../tests/host/test_s2a_core_locks.c)

本刀在不引入汇编切栈的前提下，先立起内核的“心跳底座”——包括全局控制变量、运行时系统钩子、两级并发保护机制以及 1:1 模拟 Cortex-M4 `BASEPRI` 与尾链行为的纯 C99 宿主机仿真桩（**72/72 断言全绿**）。

![Step 2-A：两级并发锁嵌套机制、系统钩子与宿主机延迟 PendSV 仿真模型](images/s2a_locks_hooks_flow.png)

---

### 1. 系统钩子注册 API 与 `mr_panic()` 冻现场三步铁律

| API | 触发时机 | 典型应用层职责 |
|---|---|---|
| `mr_panic_hook_set(hook)` | 发生无法靠返回 `mr_err_t` 挽救的致命故障（栈底哨兵被踩烂、持锁自删/函数 `return`、不变式审计失败） | 写备份寄存器/Flash 故障日志、关断功率管保护、调用 `NVIC_SystemReset()`；传 `NULL` 还原默认停机 |
| `mr_idle_hook_set(hook)` | 所有用户任务（`0..30`）均阻塞，CPU 落入独占 `31` 级的内置 Idle 任务空转时 | 执行 `__WFI()` 低功耗休眠、喂看门狗、空闲统计；**铁律严禁在回调内调任何阻塞 API** |

#### 三个关键实现细节

1. **为什么用“运行时函数指针”而不用固定强符号 / `__weak`？**
   - 强符号迫使用户一旦开宏就必须定义，且运行期无法动态切换或卸载；
   - 运行时函数指针在宿主机单元测试中尤为干净：每条测试用例可独立挂载 `spy_panic_hook` 断言故障码，测完传 `NULL` 还原，零耦合干扰。
2. **为什么指针赋值就 1 行也要包 `mr_irq_save / restore`？**
   - 防止赋值瞬间与异步中断/上下文切换发生读写竞态，并充当编译器内存屏障；本身只有 1 条存储指令，开销仅几纳秒。
3. **`mr_panic()` 严格执行「① 关中断冻现场 → ② 调用户钩子 → ③ 兜底 `mr_port_halt()`」**：
   - 第一行调 `(void)mr_port_irq_save()` 且**刻意不 `restore`**——此时栈或链表可能已损坏，绝不能让 `SysTick` / `PendSV` 再进来二次破坏现场；
   - 若用户钩子未复位芯片而意外返回（或未注册钩子），最后强制落入 `mr_port_halt()`（Cortex-M4 死循环保现场；`host_test` 计数返回以便测试断言）。

---

### 2. 两级并发保护：`mr_irq_save/restore` vs `mr_sched_lock/unlock`

#### 2.1 Level 1 硬临界区（局部变量保存恢复，无全局计数器）

- 函数签名：`mr_irq_state_t mr_irq_save(void)` / `void mr_irq_restore(mr_irq_state_t state)`（与 `minibuf` 的 `MB_CRIT_ENTER(state)` 原型 100% 同构）。
- 嵌套过程完全靠**调用方栈上的局部变量**自然保存上一层屏蔽状态：
  - 外层 `s1 = save()` 读出 `0x00` 并把 `BASEPRI` 抬到 `0x50`；
  - 内层 `s2 = save()` 读出 `0x50` 并维持 `0x50`；
  - 内层 `restore(s2)` 写回 `0x50`（**保持关中断**）；
  - 最外层 `restore(s1)` 写回 `0x00`（真正放开中断并触发期间挂起的 `PendSV`）。

#### 2.2 Level 2 调度器锁（冻结切换但保持开中断 + 嵌套计数 + 欠账补发）

- 等价于 FreeRTOS 的 `vTaskSuspendAll() / xTaskResumeAll()` 或 RT-Thread 的 `rt_enter_critical() / rt_exit_critical()`。
- 靠一对全局状态协作：
  1. **`g_mr_sched_lock_nest`**：每次 `lock` 加 `1`（满 `UINT32_MAX` 防溢出报错），每次 `unlock` 减 `1`（为 `0` 还调 `unlock` 返 `MR_ERR_STATE` 防下溢），嵌套路径为 **`0 -> 1 -> 2 -> 1 -> 0`**；
  2. **`g_mr_need_resched`**：冻结期间外设中断与 `SysTick` 全速运行，若唤醒了更高优任务仅刷新 `g_mr_next_tcb` 并置 `true` 记账，**只有最外层 `unlock` 归 `0` 那一刻才清账并调 `mr_port_yield()` 补发切换**。
- **高频疑问解答：为什么调度锁号称“不关中断”，源码里却调用了 `mr_port_irq_save()`？**
  - 硬临界区**仅包裹 `nest++` / `nest--` 及检查 `need_resched` 这 3~4 条指令（< 50ns）**，防止进出瞬间被 ISR 撕裂状态；紧接着就 `restore` 开中断——因此夹在 `mr_sched_lock()` 与 `mr_sched_unlock()` 之间的长耗时业务代码期间，**硬件中断始终 100% 开启**。
- **上下文防线**：启动前（`UNINIT`/`INITED`）调返回 `MR_ERR_STATE`，中断内误调返回 `MR_ERR_ISR_CTX`。

---

### 3. `port/host_test` 纯 C99 单步仿真桩的 1:1 硬件映射

`port/host_test/mr_port_host.c` 不依赖 Win32 线程或 Fiber，只用 4 个静态模拟寄存器就精确还原了 Cortex-M4 的异步 `PendSV` 尾链语义：

- **放行门四条件（`host_maybe_flush_pendsv`）**：`mr_port_yield()` 只置 `s_sim_pendsv_pend = true`，仅当 `pend == true && in_isr == false && irq_mask == 0 && defer_pendsv == false` 时才调用 `mr_sched_switch_context()`；
- **三大自然触发点**：`mr_port_irq_restore(0)` 解除屏蔽时、最外层 `mr_host_set_in_isr(false)` 退出中断时、以及测试代码显式调用 `mr_host_flush_pendsv()` 时；
- **白盒验证收益**：在 Step 2-A 单测中已经直接验证了**“外层 UART ISR 刷 `next = t_mid` + 嵌套 DMA ISR 刷 `next = t_high` → `switch_count` 全程为 `0` → 退出 ISR 后仅执行 1 次切换直达 `t_high`”**。

> **进度衔接**：Step 2-A 中 `mr_sched_switch_context()` 暂为 `g_mr_curr_tcb = g_mr_next_tcb` 占位实现；下一刀（Step 2-B）将其正式迁入 `src/mr_sched.c`，补齐栈底哨兵校验、`DYING` 清标归还、内置 `31` 级 `Idle` 任务以及 `mr_kernel_init / start`。

---

## 第四篇｜Step 2-B 实录：双指针调度大脑、RAM 实测与两个经典内核 C 惯用法

对应源码：[mr_sched.c](../src/mr_sched.c)、[mr_internal.h](../src/mr_internal.h)、[mr_kernel.c](../src/mr_kernel.c)、[test_s2b_sched_idle.c](../tests/host/test_s2b_sched_idle.c)

![Step 2-B 调度核心实测与两个经典内核 C 惯用法精解](images/s2b_sched_and_container_of.png)

---

### 1. Step 2-B 核心机制与 Cortex-M4 实测足迹

- **决策与执行彻底分离**：
  - `mr_sched_reschedule()`（决策侧）：`INITED` 态早退；`RUNNING` 态从就绪位图 `O(1)` 算出最高优队首并刷新 `g_mr_next_tcb`。锁调度期间用 **`g_mr_need_resched = (top != g_mr_curr_tcb)`** 记账——若高优任务在解锁前又阻塞/删除导致最高优退回 `curr`，**陈旧欠账自动清零**，解锁零无效切换。
  - `mr_sched_switch_context()`（执行侧）：检查旧任务栈底 8B 魔数哨兵；若为 `DYING`（此时硬件 `PSP` 已切离旧栈）则清 `magic = 0` 并置 `TERMINATED`；若为 `RUNNING` 则回退 `READY` 且**保留剩余 `slice_rem` 防同级饥饿**；最后完成唯一合法的 `g_mr_curr_tcb = new_tcb`。
- **内置 `31` 级 Idle 任务与 `arm-none-eabi-size` 实测**：
  - `mr_kernel.c.obj`：`.bss = 302 B`（就绪表 `260B` + 双链头 `16B` + 标量 `26B`）；
  - `mr_sched.c.obj`：`.bss = 348 B`（Idle TCB `92B` + 默认 Idle 栈 `256B`）；
  - **内核全局固定总 `.bss` 实测 `650 Bytes`（`.data = 0 B`，`.text ≈ 2.2 KB`）**，与手册 `652B` 预算高度吻合。
- **验证结果**：CTest 3/3 全部通过（新增 `test_s2b_sched_idle` **75/75 断言全绿**）。

---

### 2. C 内核惯用法 1：为什么 `.h` 里直接写 `static inline` 实现？

如果把**普通函数体**直接写进 `.h`，当两个 `.c` 文件同时 `#include` 时，两个 `.o` 都会导出同名全局符号，链接器会直接报 `multiple definition` 错误。

而在 [mr_internal.h](../src/mr_internal.h) 和 [mr_port.h](../port/mr_port.h) 里写的是 **`static inline`**：
- **`static`**：将函数作用域限制在**当前这一个 `.c` 文件内部**，多文件各自拥有私有副本，链接绝不冲突；
- **`inline`**：建议编译器把函数体**直接展开贴进调用处**，省掉 `bl` 跳转、压栈与返回指令开销；
- **全面优于宏**：保留完整的 C99 形参类型检查，不会出现宏参数多次求值的隐藏 Bug。

**放置分工口诀**：
- **3~15 行的热路径小原语**（链表增删、位图 `CTZ`、防回绕时间比较）→ 放 **内部 `.h`** 做 `static inline`；
- **状态机、长函数、对外 API 或供汇编跳转的函数**（`mr_kernel_init`、`mr_sched_reschedule`）→ 放 **`.c`**。

---

### 3. C 内核惯用法 2：`MR_CONTAINER_OF(ptr, type, member)` 倒推宏

```c
#define MR_CONTAINER_OF(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))
```

- **用途**：Linux 内核经典的 `container_of` 宏——**已知结构体里某个成员的地址 `ptr`，0 运行时开销倒推出外层完整结构体的首地址**。
- **真实算例**：从就绪表 `lists[10]` 取出的 `ptr` 指向 `mr_task_t` 内部的 `sched_node`（Cortex-M4 偏移 `0x3C = 60B`）。若某任务 TCB 首地址为 `0x2000_1000`，则 `ptr = 0x2000_103C`，减去 `60` 即回到 `0x2000_1000`。
- **逐段拆解**：
  1. `offsetof(type, member)`（`<stddef.h>`）：**编译期常数**，零运行时计算；
  2. **`(char *)(ptr)`（关键强转！）**：C 指针减法按“所指类型字节大小”为步长。若不先强转成步长 1 字节的 `char *`，对 8 字节的 `mr_list_node_t *` 减 `60` 会实际往前跳 `60 × 8 = 480` 字节，当场飞出内存！
  3. `(type *)(...)`：转回外层结构体指针（如 `mr_task_t *`）。
- **唯一前提**：调用方必须确保 `ptr` 的确是嵌在 `type` 结构体内的 `member` 成员地址。

---

## 第五篇｜Step 2 源码精读 Q&A：交接金丝雀、左旋轮转、头尾插与有序等待链

对应源码：[mr_sched.c](../src/mr_sched.c)、[mr_internal.h](../src/mr_internal.h)、[mr_config.h](../include/mr_config.h)

![Step 2 源码精读图解：栈底金丝雀、左旋轮转、头尾插策略与有序等待链](images/s2b_primitives_qa.png)

---

### 1. `mr_sched_switch_context()` 与 `MR_CFG_CHECK_STACK_CANARY`（金丝雀）

`mr_sched_switch_context()` 是新旧任务真正交接工位的执行函数（`mr_sched_reschedule()` 只负责算出“下一个让谁上”）。

- **金丝雀（Canary）典故与原理**：借用矿井下放金丝雀检测毒气的比喻，作为极简 **`O(1)` 栈溢出报警器**（等价 FreeRTOS `configCHECK_FOR_STACK_OVERFLOW == 1`）：
  1. **埋哨兵**：任务初始化时在满递减栈的**最低地址 `stack_base[0]`** 写入 8B 暗号 `0xDEADBEEFCAFEBABE`；
  2. **查哨兵**：每次任务切走时读一眼 `stack_base[0]`，若被冲破底线的压栈踩改，立即调用 `mr_panic(MR_PANIC_STACK_OVERFLOW, old_tcb)` 精准报出肇事任务，防止悄无声息踩坏相邻 RAM 几天后才莫名 `HardFault`；
  3. **编译期零成本开关**：`#if (MR_CFG_CHECK_STACK_CANARY != 0)` 随 `MR_CFG_CHECK_LEVEL` 自动控制——默认 `Level 1/2` 开启，`Level 0` 发布态在预处理阶段**整段移除**，0 字节 Flash、0 时钟周期损耗；
  4. **诚实边界**：可抓住逐步压满或连续写入导致的栈底越界；但若某函数声明超大局部数组（如 `char huge[4096]`）且只读写跳过 `stack_base[0]` 的远端位置，软件哨兵无法拦截，二期需配合 Cortex-M4 **MPU** 硬件保护兜底。
- **交接函数的其余 3 步**：
  - `old == DYING`：此时硬件 `PSP` 已切离旧栈，安全清零 `old->magic = 0`、置 `TERMINATED` 即刻归还内存；
  - `old == RUNNING`：回退 `READY`，**刻意保留 `slice_rem` 防同优饥饿**（若 `old` 已置 `BLOCKED` 则绝不误改）；
  - 最后置 `new->state = RUNNING` 并更新唯一全局运行指针 `g_mr_curr_tcb = new`。

---

### 2. `mr_list_rotate_left()`：循环左旋一格（不是链表反转！）

- **作用**：同优先级时间片轮转（Round-Robin）与 `mr_task_yield()` 的 `O(1)` 核心动作。
- **直观对比**：哨兵 `head` 永远不动，左旋是把 `[A, B, C]` 队首 `A` 摘下插到队尾变成 **`[B, C, A]`** → 再旋 **`[C, A, B]`** → 公平轮流坐庄（若做成反转 Reverse 会变成 `[C, B, A]`，破坏公平顺序）。
- **双条件空转守卫**：`if (head->next != head && head->next->next != head)`——前者排除空表（0 任务），后者排除单元素表（`[A]` 自己旋自己无意义），仅当同级至少 2 个任务时才执行固定 8 次指针赋值。

---

### 3. `mr_readyq_insert_head()` vs `mr_readyq_insert_tail()`

| 原语 | 队列效果 | 典型 RTOS 场景 | `minirtos` 现状 |
|---|---|---|---|
| `mr_readyq_insert_tail()` | 排在同级队尾（FIFO） | 新建任务、阻塞唤醒、轮转/`yield`、优先级继承跨级迁移 | **全部常规路径统一采用** |
| `mr_readyq_insert_head()` | 插在同级队首（立即抢跑） | 摘出再放回时保住残余时间片、高紧迫度同级插队唤醒 | **预留对称原语**：因 `RUNNING` 任务留驻队首不摘出，被抢占时本来就在首位，免去头插；未调用的 `static inline` 编译后占 **0 字节 Flash** |

---

### 4. `mr_waitq_insert()`（IPC 等待队列，与延时队列严格区分！）

| 函数 | 挂载节点 | 目标队列 | 排序依据 |
|---|---|---|---|
| `mr_waitq_insert()` | `task->sched_node` | 信号量/互斥量/消息队列 **`wq`** | **`eff_prio` 升序**（数字越小越靠前） |
| `mr_tick_list_insert()` | `task->timer_node` | 全局延时/超时链 **`g_tick_list`** | **`wake_tick` 先后**（`mr_tick_before` 防回绕） |

*(带超时的 `sem_take(100)` 会同时调用这两个函数，双链并发挂载。)*

- **插入算法 walkthrough**（设原链 `[head] ⇄ [T1:P5] ⇄ [T2:P10] ⇄ [T3:P20]`）：
  - **关键是严格小于 `<`（而非 `<=`）**：
    - 插 `T4 (P7)`：`7 < 10` 命中，停在 `T2` 前执行 `insert_before` → `[5, 7, 10, 20]`；
    - 插 `T5 (P10)`：`10 < 10` 为假跳过 `T2`，直到 `10 < 20` 停在 `T3` 前 → `[5, 7, 10, 10, 20]`（**同级严格保持 FIFO**）；
    - 空队或最低优 `T6 (P25)`：循环退出时 `pos == &wq->list`（哨兵头），`insert_before(head, T6)` **天然等价尾插**，无需任何额外 `if (empty)` 分支。

---

## 第六篇｜Step 2-C (Part 1) 实录：`init/delete` 五道防线、临界区内抢占与 Review 收获

对应源码：[mr_api.h](../include/mr_api.h)、[mr_sched.c](../src/mr_sched.c)、[test_s2c_task_init_del.c](../tests/host/test_s2c_task_init_del.c)

![Step 2-C (Part 1)：任务创建/他删五道防线、临界区内抢占时序与 Code Review 收获](images/s2c_init_del_and_preempt.png)

---

### 1. 关键时序答疑：`mr_sched_reschedule()` 在 `mr_port_irq_restore(state)` 之前会不会丢掉开中断？

**不会！** 反而是把 `reschedule()` 包在关中断区内、紧贴 `irq_restore(state)` 结束，才能同时保住原子性与实时性：

1. `state = mr_port_irq_save()` 将 `BASEPRI` 抬到 `0x50`；
2. `mr_sched_reschedule()` 调 `mr_port_yield()` 置位 `PENDSVSET`——因 `PendSV` 硬件优先级最低（`0xFF`），**被 `0x50` 阈值屏蔽，绝不会在关中断内强行切走**，函数正常返回；
3. 紧接着 `mr_port_irq_restore(state)` 将 `BASEPRI` 降回 `0x00`——**就在降回 `0x00` 的那一纳秒**，挂号的 `PendSV` 解禁并立刻切栈（保存旧任务现场时 `BASEPRI` 早已是 `0x00`）；
4. 未来切回原任务时，从 `return MR_OK;` 恢复，中断完好处于开启状态；若调用者外层已关中断（`state == 0x50`），`PendSV` 则自然延后到外层 `restore(0)` 再触发。

> **反例警示**：若先 `irq_restore()` 再 `reschedule()`，中间露出的 1~2 条指令窗口会被外设 ISR 抢占并改写就绪表，导致仲裁状态竞态撕裂。

---

### 2. `mr_task_init()` 与 `mr_task_delete()` 的三个黄金防坑细节

1. **`task_is_live()` 额外判一句 `task == g_mr_curr_tcb`**：
   - `DYING` 自删过渡态的任务已从 `g_mr_all_tasks` 摘除，但硬件 `PSP` 尚未切离（仍等于 `g_mr_curr_tcb` 且 `magic` 未清零）；加上这半句后，切栈完成前企图重 `init` 该 `DYING` 任务会被精确拦下返 `MR_ERR_BUSY`（同时仍 100% 兼容 `0xA5` 脏内存与撞车魔数脏内存）。
2. **禁删 `Idle` 比对静态地址 `task == &s_idle_tcb`，绝不读脏 `sched_flags`**：
   - 若调用方传入未初始化脏内存 TCB，读脏 `sched_flags` 恰好命中 `MR_TF_IDLE` 位会把 `MR_ERR_STATE` 误判成 `MR_ERR_INVAL`。
3. **Code Review 抓获：摘链绝不静默容忍“非自身 `RUNNING` 态”**：
   - `mr_task_delete()` 前面已拦截 `task == g_mr_curr_tcb`；按单核不变量 **I3**，此时目标绝不可能是 `RUNNING`。初版误写的 `state == READY || state == RUNNING` 会静默掩盖内核状态损坏，已收紧为：仅允许 `READY`（`mr_readyq_remove`）与 `BLOCKED`（`mr_list_remove`），其余任何状态（含意外 `RUNNING`）当场拉响 `mr_panic(MR_PANIC_INTERNAL, task)`。

---

### 3. 今日收口状态

- **测试结果**：CTest **4/4 全绿**（`test_s1_layout_list` 203、`test_s2a_core_locks` 72、`test_s2b_sched_idle` 75、`test_s2c_task_init_del` 89，累计 **439 项断言 0 失败**），Cortex-M4 交叉编译零警告（内核全局固定 `.bss = 650 B`）。
- **下次继续**：填完 Step 2-C 剩余 5 个函数（`mr_task_exit`、`mr_task_yield`、`mr_task_get_state`、`mr_task_check_stack_canary` 与 `I1~I5` 不变式自检器），收口 Step 2 后进入 Step 3（Cortex-M4 `BASEPRI` + `SVC/PendSV` 独立 `.S` 汇编）。

---

## 第七篇｜Step 2 收口实录：三大全局表分工、`sched_node` 共用真值表与审计闭环

对应源码：[mr_sched.c](../src/mr_sched.c)、[test_s2c_task_exit.c](../tests/host/test_s2c_task_exit.c)、[test_s2c_lifecycle_full.c](../tests/host/test_s2c_lifecycle_full.c)、[CMakeLists.txt](../CMakeLists.txt)

![Step 2 收口总图：三大全局表与专属 waitq 分工、节点去向真值表与 I1~I5 审计](images/s2c_final_nodes_and_exit.png)

---

### 1. 内核三大全局结构 vs 分散在 IPC 内部的 `mr_waitq_t`

| 全局变量 | 大小 | 挂载节点 | 职责 |
|---|---|---|---|
| **`g_mr_readyq`** | `260 B` | `tcb->sched_node` | **就绪队列**：32 级位图 + 32 条双向循环链表，只装 `READY` / `RUNNING` 任务，用于 `O(1)` 寻优 |
| **`g_mr_tick_list`** | `8 B` | `tcb->timer_node` | **延时/超时队列**：按 `wake_tick` 排序，只装正在 `delay` 或带超时等待的任务 |
| **`g_mr_all_tasks`** | `8 B` | `tcb->all_node` | **全局存活任务“花名册”**：从 `init` 创建到彻底销毁，无论就绪、运行还是睡眠，全程常驻在册 |

- **为什么不设全局“总阻塞队列”？** 因为每个同步对象各自持有专属的 8B `mr_waitq_t`（`mr_sem_t` 1 个、`mr_mutex_t` 1 个、`mr_mq_t` 收/发 2 个），释放信号量时只需 `O(1)` 唤醒 `sem->waitq` 队首，绝不扫描全系统其他睡眠任务。
- **为什么需要 `g_mr_all_tasks` 花名册（仅 8B 表头）？**
  1. `magic` 偶然撞车时，100% 区分“真活任务”与“SDRAM 随机脏数据”；
  2. `mr_debug_verify_invariants()` 沿花名册逐个审计金丝雀与状态/节点正交性；
  3. 为二期栈高水位巡检、CPU 占用率统计、`ps` 任务列表打印提供天然底座。

### 2. `sched_node` 是就绪与阻塞共用的互斥插头

| 任务此刻场景 | `sched_node` 去向 | `timer_node` 去向 | `all_node` 去向 |
|---|---|---|---|
| 就绪 / 运行（`READY` / `RUNNING`） | `g_mr_readyq.lists[eff_prio]` | 游离自环 | `g_mr_all_tasks` |
| 纯睡觉（`mr_task_delay(50)`） | 游离自环 | `g_mr_tick_list` | `g_mr_all_tasks` |
| 死等资源（`sem_take(MR_WAIT_FOREVER)`） | `sem->waitq.list` | 游离自环 | `g_mr_all_tasks` |
| 带超时等资源（`sem_take(100)`） | `sem->waitq.list` | `g_mr_tick_list`（双链并挂） | `g_mr_all_tasks` |
| 自删过渡（`DYING` 等 `PendSV`） | 游离自环 | 游离自环 | 已摘除（靠 `magic + curr` 护航） |

---

### 3. Step 2 收口 5 项实现与验证结果

1. **`mr_task_exit()` + `mr_task_exit_trampoline()`**：拦截 ISR / 未运行 / `Idle` / `sched_lock > 0` / 重复自删（`MR_PANIC_INTERNAL`）与持锁自删（`MR_PANIC_EXIT_WITH_MUTEX`）；保留 `magic` 置 `DYING`，待 `PendSV` 切离 `PSP` 后清零归还；`return` 跳板直连 `mr_task_exit()`。
2. **`mr_task_yield()`**：拦截 ISR / 未运行 / `sched_lock > 0`，重置 `slice_rem = time_slice`，左旋同级链表并触发重调度（同级单任务免切栈）。
3. **`mr_task_self()` & `mr_task_get_state()`**：`get_state()` 在硬临界区内经 `task_is_live()` 核验，对脏内存/撞车魔数安全返回 `TERMINATED`，对 `DYING` 窗口准确返回 `MR_TASK_STATE_DYING`。
4. **`mr_task_check_stack_canary()`**：主动体检存活任务 `stack_base[0]` 金丝雀完整性。
5. **`mr_debug_verify_invariants()`（`I1 ~ I5`）**：在 `CMakeLists.txt` 中建立独立 `minirtos_audit` 静态库（`-DMR_CFG_CHECK_LEVEL=2`），保持默认生产库为 `Level 1`；故障注入单测已证实可精确抓获 **I1（位图失步）、I3（双 `RUNNING`）、I4（悬空 `wait_obj`）、I5（金丝雀损坏）**。

> **Step 2 里程碑验收**：CTest **6/6 全部通过**（`test_s1_layout_list` 203、`test_s2a_core_locks` 72、`test_s2b_sched_idle` 75、`test_s2c_task_init_del` 89、`test_s2c_task_exit` 70、`test_s2c_lifecycle_full` 76，累计 **585 项断言 0 失败**），Cortex-M4 交叉编译零警告。下一步进入 **Step 3：Cortex-M4 硬件移植层与独立 `.S` 汇编上下文切换**。
