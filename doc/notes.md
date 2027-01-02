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

---

## 第八篇｜Step 3-A 实录：编译期断言契约、64B 伪栈帧与 GCC 扩展内联汇编精解

对应源码：[mr_port_cm4.c](../port/cortex_m4/mr_port_cm4.c)、[mr_config.h](../include/mr_config.h)、[CMakeLists.txt](../CMakeLists.txt)

![Step 3-A 原理图：C99 编译期断言契约、64B 伪栈帧与 GCC 扩展内联汇编](images/s3a_static_assert_and_inline_asm.png)

---

### 1. `MR_STATIC_ASSERT`：零开销的 C99 编译期护身符

定义在 [mr_config.h](../include/mr_config.h#L85-L86)：

```c
#define MR_STATIC_ASSERT(cond, name) \
    typedef char mr_static_assert_##name[(cond) ? 1 : -1]
```

- **底层原理**：C99 没有 C11 的 `_Static_assert` 关键字，因此借用“**数组长度不能为负数**”的编译器铁律：
  - `cond` 为真 → 展开为 `typedef char mr_static_assert_xxx[1];`（仅定义类型别名，**占 0B RAM、0B Flash、0 运行时间**）；
  - `cond` 为假 → 展开为 `[-1]` 数组 → **编译期当场报错罢工**，报错名自带 `name`，一眼定位哪条契约破了。
- **对比运行期 `assert()`**：普通断言要等芯片跑起来、走到那一行才发现；`MR_STATIC_ASSERT` 在敲下编译命令的那一秒就拦截隐患。

#### 三组静态断言分别在守什么

| 分组 | 断言内容 | 防止的灾难 |
|---|---|---|
| **1. 平台与尺寸基线** | `sizeof(void *) == 4u`、`sizeof(mr_irq_state_t) == 4u`、`sizeof(mr_task_t) == 92u` | 误拿 64 位编译器交叉编译、破坏 `BASEPRI` 寄存宽、误改肿 TCB 零空洞预算 |
| **2. C ↔ ASM 硬偏移契约** | `sp @ 0`、`exc_return @ 4`、`state @ 24`、`MR_TASK_STATE_DYING == 4u` | 汇编 `.S` 看不懂字段名，只能硬写 `#0`/`#4`/`#24`；改结构体顺序或枚举值时当场拦住，避免运行期玄学 HardFault |
| **3. `BASEPRI` 配置防呆** | `PRIO_BITS ∈ [1..8]`、`0 < MAX_SYSCALL_IRQ_PRIO < (1 << bits)`、`0 < BASEPRI_MASK <= 0xFF` | Cortex-M4 硬件语义里 **写 `0` = 不屏蔽任何中断**；防误配 `0` 或越界移位截断成 `0` 导致临界区彻底失效 |

> **排疑：为什么编辑器里 `MR_STATIC_ASSERT` 底下有红波浪线？**
> 不是代码错了！VS Code 的代码提示插件默认按 PC **64 位环境**解析 `mr_port_cm4.c`，算出 `sizeof(void *) == 8`、`mr_task_t` 也大于 `92`，所以误以为断言失败；实际使用 `arm-none-eabi-gcc`（32 位 Cortex-M4）交叉编译为 **0 警告 0 错误**。后续配置编辑器读取 `build/cm4` 的工具链即可消除红线。

---

### 2. 64B 初始伪栈帧（`mr_port_stack_init()`）

在 Cortex-M4 上，“启动一个新任务”本质上是**伪造一份“好像刚被中断打断”的现场栈帧**，然后执行 `BX EXC_RETURN`（`0xFFFFFFFD`）骗 CPU 自动弹栈进入任务入口：

- **高 32B（硬件异常帧，由 CPU 在异常返回时自动弹栈）**：
  - `xPSR = 0x01000000`（Thumb 状态位 `EPSR.T = 1`，忘了置 1 会直接 UsageFault）；
  - `PC = ((uint32_t)(uintptr_t)entry) & 0xFFFFFFFEu`（按 ARMv7-M 规范清掉第 0 位，Thumb 位由 `xPSR.T` 决定）；
  - `LR = mr_task_exit_trampoline`（任务函数意外 `return` 时安全跌入自删流程）；
  - `R12 = 0x12121212`、`R3~R1 = 0x03030303~0x01010101`（规律魔数，看内存 dump 一眼识别）、`R0 = arg`（任务首参）。
- **低 32B（软件保存帧，由 `SVC_Handler` / `PendSV_Handler` 的 `ldmia` 弹出）**：
  - `R11~R4` 依次填入 `0x11111111` ~ `0x04040404`。
- 返回的低地址栈顶 `sp` 依然保持 **8 字节 AAPCS 对齐**。

---

### 3. GCC 扩展内联汇编（Extended Inline Assembly）精解

以 [mr_port_cm4.c](../port/cortex_m4/mr_port_cm4.c) 里的 `mr_port_irq_save()` 为例：

```c
__asm__ __volatile__(
    "mrs %0, basepri     \n\t"
    "msr basepri_max, %1 \n\t"
    "isb                 \n\t"
    : "=&r" (prev)
    : "r" (mask)
    : "memory"
);
```

#### 四段式语法合同（3 个冒号隔开）

1. **`__asm__ __volatile__`**：双下划线写法在严格 `-std=c99 -Wpedantic -Werror` 下合法通过；`__volatile__` 禁止编译器当无用代码删掉或随意挪动位置。
2. **第 1 段（汇编指令模板）**：
   - 必须写 `\n\t`：C 语言会把相邻字符串拼成一行传给汇编器，缺 `\n` 会直接语法报错；`\t` 让中间 `.s` 文件排版对齐。
   - `mrs %0, basepri`：读取当前屏蔽阈值存进 `%0`（`prev`）。
   - `msr basepri_max, %1`：写入新阈值 `0x50`（**用 `basepri_max` 而不是普通 `basepri`**，硬件自动保证“只严不松”，防止嵌套时误把外层更严的屏蔽冲淡）。
   - `isb`：指令同步屏障，冲刷流水线，保证下一条进入临界区的 C 语句执行时屏蔽已经真正生效。
3. **第 2 段（输出操作数）`: "=&r" (prev)`**：
   - `=`：只写，覆盖 `prev` 旧值；
   - `r`：由 GCC 任选一个通用寄存器；
   - **`&`（Early-clobber，最关键细节！）**：声明 `%0` 会在读完所有输入 `%1` **之前**就被改写。**若漏掉 `&`**，GCC 可能把 `prev` 和 `mask` 分到同一个寄存器，第一句 `mrs` 就会把准备写入的 `0x50` 覆盖成 `0`，临界区当场报废！
4. **第 3 段（输入操作数）`: "r" (mask)`**：只读，将 C 变量 `mask`（`0x50`）提前装入寄存器绑给 `%1`。
5. **第 4 段（破坏列表 Clobber）`: "memory"`**：**编译器内存屏障**——禁止 `-O2` 优化时把临界区内部的共享变量读写指令重排到关中断外面。

#### `%0` / `%1` 的编号顺序怎么定？

- **死规矩**：把**输出区**和**输入区**按出现先后顺序排成一条队，从 `0` 开始一条龙编号——先数输出（`prev` → `%0`），再紧接输入（`mask` → `%1`）。
- **命名写法（防数错技巧）**：GCC 也支持给操作数起名字，生成机器码完全一致，但多操作数时可读性更高：

```c
__asm__ __volatile__(
    "mrs %[prev], basepri     \n\t"
    "msr basepri_max, %[mask] \n\t"
    "isb                      \n\t"
    : [prev] "=&r" (prev)
    : [mask] "r" (mask)
    : "memory"
);
```

---

### 4. 反汇编验证：为什么 `movs r3, #80` 排在 `mrs` 前面？

执行 `arm-none-eabi-objdump -d` 看到 `mr_port_irq_save()` 的真实机器指令呈现清晰的**三段式**：

```asm
; 【1. GCC 准备阶段】执行内联汇编前，先把输入 %1 (mask = 0x50) 备进 r2
movs r3, #80          ; uint32_t mask = MR_CFG_BASEPRI_MASK (0x50)
str  r3, [r7, #4]
ldr  r2, [r7, #4]     ; %1 -> r2

; 【2. 内联汇编本体】原封不动落地，第一句确实就是 mrs！
mrs  r3, BASEPRI      ; %0 -> r3（因 & 约束，与 r2 错开未撞车！）
msr  BASEPRI_MAX, r2  ; 写入新屏蔽阈值
isb  sy               ; 指令同步屏障

; 【3. GCC 收尾阶段】把输出 %0 (r3) 存回 C 变量 prev，再经 r0 返回
str  r3, [r7, #0]
```

- **原因**：在执行 `msr basepri_max, %1` 之前，`%1` 寄存器里必须先有 `0x50`，所以 GCC 把输入加载生成在汇编块之前，把输出写回生成在汇编块之后。
- **`-O0` vs `-O2`**：上面 `str`/`ldr` 来回倒腾只是因为当前默认构建未开优化（`-O0`）；开启 `-O2` 后，GCC 会直接缩成 4 条零栈指令：`movs r1, #0x50` → `mrs r0, BASEPRI` → `msr BASEPRI_MAX, r1` → `isb sy`。

---

### 5. 一句话边界：什么时候用内联汇编，什么时候必须用独立 `.S`？

- **内联汇编**（如 [mr_port_cm4.c](../port/cortex_m4/mr_port_cm4.c)）：适合 1~5 条短小操作（读写 `BASEPRI`/`IPSR`、屏障、`svc 0`），直接衔接 C 变量并支持未来 `-O2` 零开销内联。
- **独立 `.S` 文件**（下一步 Step 3-B / 3-C 的 `SVC_Handler` 与 `PendSV_Handler`）：适合**完整异常入口**——必须 100% 自己掌控栈指针和 `R4~R11`，绝不允许 C 编译器在函数头偷偷插入 `push {r7}` 破坏栈帧。

---

### 6. 深挖 `: "memory"`：为什么 `-O2` 会把临界区读写挪到关中断外面？

![Step 3-A 补充图：编译器内存屏障 : "memory" 与 Cortex-M4 汇编速查卡](images/s3a_mem_barrier_and_asm_cheatsheet.png)

假设写了这样一段保护共享变量 `g_count` 的临界区代码：

```c
mr_irq_state_t s = mr_port_irq_save();   /* 关中断 */
g_count++;                               /* 本该受保护的读写 */
mr_port_irq_restore(s);                  /* 开中断 */
```

- **漏写 `: "memory"` 时**：在 GCC 眼里，那 3 条汇编只读写了 `prev` 与 `mask`，和 `g_count` 毫无关系。在 `-O2` 优化下，GCC 为了流水线效率，可能把 `g_count++` **挪到关中断之前**（或把新值缓存进寄存器、拖到开中断后才写回内存），导致临界区形同虚设、中断打断后数据直接撕裂。
- **加上 `: "memory"` 后**：相当于给编译器立了一块铁牌——“**这段汇编可能偷偷读写了任意内存**”。GCC 绝不敢跨越它重排任何内存访问，也绝不敢复用过期寄存器副本，`g_count++` 被牢牢夹在关中断与开中断正中间。
- **分清两道屏障**：
  - `: "memory"` = **编译器屏障**（管住 **GCC 优化器** 不乱重排代码）；
  - `dsb` / `isb` = **CPU 硬件屏障**（管住 **芯片流水线与写缓冲** 不乱序）。

---

### 7. ARM Cortex-M4（Thumb-2）RTOS 汇编核心语法速查

读懂 `mr_port_asm.S`（`SVC_Handler` 与 `PendSV_Handler`）只需掌握下面十几条：

#### 1) 寄存器家族（4 组）
- **`r0 ~ r3`**：函数第 1~4 个参数、`r0` 放返回值（子函数调用允许改写，硬件异常自动保存）；
- **`r4 ~ r11`**：通用干活寄存器（AAPCS 规定函数用完必须原样还回，**这就是 `PendSV` 要手动保存/恢复它们的根本原因**）；
- **`SP`（`r13`，分 `MSP` 主栈 / `PSP` 任务栈）、`LR`（`r14`，返回地址 / `EXC_RETURN`）、`PC`（`r15`）**；
- **特殊寄存器**：`BASEPRI`、`CONTROL`、`IPSR`、`xPSR`（不能直接加减，只能靠 `mrs` / `msr` 搬运）。

#### 2) 核心指令对照表

| 指令 | 等价 C 含义 / 实战用途 |
|---|---|
| `mov r0, r1` | `r0 = r1;`（普通寄存器复制） |
| `ldr r0, =g_mr_curr_tcb` | `r0 = (uint32_t)&g_mr_curr_tcb;`（带 `=` 表示取符号地址） |
| `mrs r0, psp` / `msr psp, r0` | 特殊寄存器 ↔ 普通寄存器专用搬运 |
| `ldr r1, [r0, #4]` | `r1 = *(uint32_t *)(r0 + 4);`（取 `tcb->exc_return`） |
| `ldrb r2, [r0, #24]` | `r2 = *(uint8_t *)(r0 + 24);`（`b` = byte，取 1B `tcb->state`） |
| `str r1, [r0, #0]` | `*(uint32_t *)(r0 + 0) = r1;`（**唯一例外口诀：`ldr` 右→左，`str` 左→右**） |
| **`stmdb r0!, {r4-r11}`** | 压栈：先减地址再存（DB = Decrement Before）；`!` 顺手更新 `r0 -= 32` |
| **`ldmia r0!, {r4-r11}`** | 弹栈：先读数据再加地址（IA = Increment After）；`!` 顺手更新 `r0 += 32` |
| `cmp r2, #4` + `beq label` | `if (r2 == 4) goto label;`（`bne` 为不等就跳） |
| `bl mr_sched_switch_context` | 调用 C 函数，硬件自动把返回地址塞进 `LR`（**会覆盖原 `LR`！**） |
| `bx r2` | 跳到 `r2`；若为 `0xFFFFFFFD`，触发硬件异常返回并自动弹高 32B 栈帧 |
| `dsb` / `isb` | 等待内存读写落盘屏障 / 清空流水线重新取指屏障 |
| `cpsid i` / `cpsie i` | 关 / 开 `PRIMASK` 全局可屏蔽中断 |

#### 3) 4 个必背伪指令（给汇编器看）
- `.syntax unified`：启用现代统一的 ARM / Thumb-2 汇编语法；
- `.thumb_func`：**漏写必 HardFault！** 告诉链接器把函数地址第 0 位置 `1`；
- `.global PendSV_Handler`：导出全局符号，让启动文件中断向量表能找到它；
- `.align 2`：按 `2^2 = 4` 字节对齐。

---

### 8. `mr_port_stack_init()` 深度答疑：执行栈、调用频次与三角配合

![Step 3-A 答疑图：mr_port_stack_init 生命周期配合与 ISR 禁建任务铁律](images/s3a_stack_init_lifecycle_and_isr.png)

#### 1) 一句话纠偏：只执行一次的是 `SVC_Handler`，不是 `mr_port_stack_init()`！
- **`SVC_Handler`**：全系统生命周期**仅执行 1 次**（仅在 `mr_kernel_start()` 点火启动第 1 颗任务时走一次，之后再也不用）。
- **`mr_port_stack_init()`**：**每新建 1 个任务就执行 1 次**（Idle 1 次 + 启动前初始任务各 1 次 + 运行期动态 `mr_task_init()` 各 1 次；任务删后复用内存重建也要再调 1 次）。

#### 2) 执行上下文是 `MSP` 还是 `PSP`？（严格区分“谁在跑”和“往哪写”）

| 函数 / 异常 | 执行上下文栈 | 目标写入栈 | 调用频次 |
|---|---|---|---|
| `mr_port_stack_init`（启动前） | Thread + **`MSP`** | 新任务私有栈 | 每建 1 个 = 1 次 |
| `mr_port_stack_init`（运行期） | Thread + **调用者 `PSP`** | 新任务私有栈 | 每建 1 个 = 1 次 |
| `SVC_Handler` | Handler + `MSP` | 切至首任务 `PSP` | **全系统仅 1 次** |
| `PendSV_Handler` | Handler + `MSP` | 旧 `PSP` → 新 `PSP` | 每次切换各 1 次 |

*(因 `mr_task_init()` 入口拦截 ISR 调用，`mr_port_stack_init()` 绝不会在中断 Handler 态执行。)*

#### 3) 伪栈帧如何配合 `SVC` 与 `PendSV` 完成“首次起飞”？
- 第 1 颗任务首次上台：由 `SVC_Handler` 弹它低 32B `R4~R11`、切 `PSP`、`BX 0xFFFFFFFD` 让 CPU 硬件自动弹高 32B 跳进 `entry(arg)`；
- 第 2、3、N 颗任务（含运行期新建任务）首次上台：等 **`PendSV_Handler`** 第一次选中它时，同样弹出它当初捏好的 64B 伪栈帧并 `BX 0xFFFFFFFD`；
- 伪栈帧就此“**一次性消费完毕**”——从任务跑过第一条指令起，后续每次被抢占压/弹的都是**真实运行时寄存器断点**。

---

### 9. 为什么 ISR 里面严禁调用 `mr_task_init()` 创建任务？

1. **不够快、耗时不确定（违背 ISR 快进快出铁律）**：`mr_task_init()` 不仅要校验对齐/容量、写金丝雀、造 64B 伪栈帧，还要调用 **`task_is_live()` 遍历 `g_mr_all_tasks` 花名册（`O(N)` 线性扫描）**；任务越多，进一次中断拖慢响应越久。
2. **职责错位（Top/Bottom-Half 模型）**：应提前建好高优工作任务等在信号量/消息队列上；ISR 只需 `O(1)` 调用 `give_from_isr` / `send_from_isr` 敲门唤醒即可撤退，避免高频中断下借用内存失控或重入覆盖。
3. **显式 API 拆分契约**：`minirtos` 规定仅带 `*_from_isr()` 后缀的极少数 `O(1)` 接口允许进入 ISR；`mr_task_init` / `mr_task_delete` 等控制面重操作统一在入口同步返回 `MR_ERR_ISR_CTX` 硬拦截。

---

### 10. Step 3-A 收官：栈帧方向核验、点火启动、`yield` 冲刷与 Fatal Halt

![Step 3-A 收官图：栈帧方向验证、点火启动、yield 冲刷与 Fatal Halt](images/s3a_cm4_boot_yield_halt.png)

#### 1) 为什么栈帧布局“和网上常见的不一样”？（对照 ARMv7-M B1.5.6 核验）
咱们 [mr_port_cm4.c](../port/cortex_m4/mr_port_cm4.c) 里的布局就是 **Cortex-M4 硬件铁打的真实内存布局**（`PSP+0x00 = R4` … `PSP+0x1C = R11`、`PSP+0x20 = R0` … `PSP+0x3C = xPSR`）。常见差异来自 3 点：
1. **画图方向上下翻面（最常见）**：咱们按“**高地址在上、低地址在下**”（和 `*(--sp)` 压栈顺序一致）；很多教材/博客按“低地址在上、高地址在下”画，整张表上下翻转，但每个地址上的寄存器分毫不差。
2. **与 FreeRTOS `ARM_CM4F`（开 FPU）的差异**：FreeRTOS CM4F 在栈里额外存了 1 个 `EXC_RETURN` 槽位（17 字 = 68B）；`minirtos` 一期锁 soft-float（16 字 = 64B），并把 `exc_return` 统一放进 **TCB 偏移 `4`** 处，不占用每个任务的栈空间。
3. **两条硬件铁律唯一锁定布局**：异常压栈 `xPSR` 在高地址、`R0` 在低地址；`stmdb/ldmia {r4-r11}` 强制大号 `R11` 在高地址、小号 `R4` 在低地址。从初始 `PSP`（`R4`）执行 `ldmia r0!, {r4-r11}` 后，`r0` 自动 `+32` 刚好严丝合缝指到 `R0`。

#### 2) `mr_port_start_first_task()`：五步点火发射（一去不返）
1. **`SHPR2[31:24] = 0x00`**：把 `SVCall`（`PRI_11`）钉死最高优先级 `0`，确保即便 `mr_kernel_start()` 正持有 `BASEPRI = 0x50`，`svc 0` 也能稳稳压过阈值响起来（防 Bootloader/HAL 改低）。
2. **`SHPR3[31:16] = 0xFFFF`**：把 `PendSV`（`PRI_14`）与 `SysTick`（`PRI_15`）双双钉死最低优先级 `0xFF`（写全 `1` 通吃 3/4/8 位优先级实现，硬件自动忽略低位），绝不打断任何外设 ISR。
3. **`cpsie i` + `cpsie f`**：清零 `PRIMASK`/`FAULTMASK`——若遗留 `PRIMASK == 1` 时执行 `svc 0`，硬件会强制升级成 **`HardFault`**！（此时 RTOS 中断仍被 `BASEPRI = 0x50` 挡住。）
4. **`dsb` + `isb`**：确保优先级配置真落盘进 NVIC，并清空流水线使新状态在下一条指令前彻底生效。
5. **`svc 0`**：进入 Handler Mode（`MSP`）跳入 **`SVC_Handler`**（下一步 Step 3-B），复位 `MSP`、切 `PSP`、清 `BASEPRI = 0`、`BX 0xFFFFFFFD` 进第 1 颗任务，永不再返回。*(源码保留函数末尾返回路径仅用于 PC 端 `host_test` 仿真驱动。)*

#### 3) `mr_port_yield()`：为什么仅在任务态冲刷 `dsb + isb`？
- **线程态（必须加 `dsb + isb`，ARM AN321 建议）**：写 `*SCB->ICSR = PENDSVSET` 只是扔进写缓冲，CPU 会继续往下偷跑好几条指令；`dsb` 强迫等写入落盘 NVIC、`isb` 清空流水线立刻重查挂起——未关 `BASEPRI` 时**当场切栈绝不拖拍**，关中断内也保证信号稳稳锁存待 `restore(0)` 瞬间零延迟起跳。
- **中断态（刻意不加）**：`PendSV` 优先级最低（`0xFF`），在 ISR 内加十遍屏障也绝不可能抢占当前中断；ISR 结尾 `BX EXC_RETURN` 本身就是架构级同步点，自动走 **Tail-Chaining（尾链）** 无缝切换。

#### 4) `mr_port_halt()`：Fatal Error 终极急停防线
- **用 `cpsid i`（关 `PRIMASK`）而非 `BASEPRI`**：致命故障（栈溢出/持锁自删/不变式损坏）必须连不归 RTOS 管的更高优先级外设中断（PWM/电机/DMA）一并停死（仅 NMI / HardFault 除外）。
- **`dsb + isb + for (;;) { nop; }`**：开发期接 ST-Link / J-Link 可当场冻住调用栈与肇事 TCB；量产期不再喂狗，静等独立硬件看门狗（IWDG/WWDG）超时复位重启。

---

## 第九篇｜Step 3-B 实录：`mr_port_asm.S` 逐指令慢动作全解析（RTOS 心脏瓣膜）

对应源码：[mr_port_asm.S](../port/cortex_m4/mr_port_asm.S)、[mr_port_cm4.c](../port/cortex_m4/mr_port_cm4.c)、[CMakeLists.txt](../CMakeLists.txt)

![Step 3-B 图解（上）：SVC_Handler 五步点火启动全景慢动作](images/s3b_svc_handler_flow.png)

> **本篇定位**：`mr_port_asm.S` 只有 **148 B**（`SVC_Handler` 54B + `PendSV_Handler` 76B + 常量池），却掌管着整个 RTOS 的“**点火起飞**”与“**亿万次原子切换**”。以下逐指令、逐寄存器慢动作拆解，确保随时能徒手画出来。

---

### 1. 文件头部：给汇编器搭舞台的关键伪指令

```asm
.syntax unified
.cpu cortex-m4
.thumb

#include "mr_config.h"

.equ MR_TCB_OFF_SP,          0
.equ MR_TCB_OFF_EXC_RETURN,  4
.equ MR_TCB_OFF_STATE,       24
.equ MR_TASK_STATE_DYING,    4
.equ MR_SCB_VTOR,            0xE000ED08
.equ MR_CONTROL_THREAD_PSP,  0x02

.extern g_mr_curr_tcb
.extern g_mr_cm4_basepri_mask
.extern mr_sched_switch_context
```

| 伪指令 | 作用 | 踩坑提醒 |
|---|---|---|
| `.syntax unified` | 启用现代统一 Thumb-2 汇编语法 | 缺了它，`it eq`、`ldmia.w` 等双字指令会报错 |
| `.equ NAME, VAL` | 定义纯数字常量（占 **0B** 内存） | 与 `mr_port_cm4.c` 中 `MR_STATIC_ASSERT` 严格双向锁死 |
| `g_mr_cm4_basepri_mask` | 由 `mr_port_cm4.c` 导出的 **4B `.rodata` 常量** | 因 `mr_config.h` 宏含 `(uint32_t)` 与 `u` 后缀不能直接给 GAS 用；改用导出常量确保 `-DMR_CFG_*` 覆盖后 C 与汇编始终**同源零漂移** |
| `.section .text.XXX, "ax", %progbits` | `"ax"` = allocatable（进 Flash）+ executable（可执行） | 每个 Handler 独立成节，配合 `-ffunction-sections` 支持链接器裁剪 |
| `.global` | 导出为全局**强符号** | 链接时自动覆盖启动文件 `startup_*.s` 里的 `.weak` 默认桩 |
| **`.thumb_func`** | **命根子！** 自动把函数地址第 0 位置 `1` | **漏写必进 HardFault！** |
| `.align 2` / `.size` | `2² = 4B` 对齐 / 标注函数字节大小 | 方便 `nm` / `.map` 文件体积统计 |

---

### 2. `SVC_Handler` 五步慢动作（全系统只执行 1 次！）

> **进入第 1 行时的硬件状态**：CPU 位于 **Handler Mode（`MSP`）**，`BASEPRI = 0x50`（由 `mr_kernel_start()` 持有），`g_mr_curr_tcb` 已指向优先级最高的第 1 颗任务（`first_tcb`）。

| 步骤 | 指令 | 逐拍发生什么 |
|---|---|---|
| **1. 复位 `MSP`** | `ldr r0, =0xE000ED08`<br>`ldr r0, [r0]`<br>`ldr r0, [r0]`<br>`msr msp, r0` | **三级套娃解引用**：`VTOR` 寄存器地址 → 向量表基址（如 `0x08000000` 或 Bootloader 重定位后的 `0x08010000` / SRAM）→ 向量表第 0 项（初始主栈顶 `_estack`）→ 写回 `MSP`，**彻底回收 `main()` 启动栈供中断专用** |
| **2. 设 `CONTROL`** | `movs r0, #0x02`<br>`msr control, r0`<br>`isb` | `0x02 = 0b010`：`nPRIV=0`（特权级）+ `SPSEL=1`（线程态用 `PSP`）+ **`FPCA=0`**（强清浮点活跃标志，防二期开 FPU 首切误压 136B 扩展帧）；`isb` 让配置立刻生效 |
| **3. 读首任务 TCB** | `ldr r3, =g_mr_curr_tcb`<br>`ldr r3, [r3]`<br>`ldr r0, [r3, #0]`<br>`ldr lr, [r3, #4]` | **二级解引用**：先拿指针变量地址 `&g_mr_curr_tcb`，再解引用拿 `first_tcb` 首址；`r0 = first_tcb->sp`（指着 `R4`）、`lr = first_tcb->exc_return`（`0xFFFFFFFD`） |
| **4. 弹软件帧** | `ldmia r0!, {r4-r11}` | 从低地址 `R4` 往高地址弹出 8 个寄存器，**`r0` 自动 `+32` 严丝合缝指到硬件帧底部 `R0` 槽位** |
| **5. 切栈起飞** | `msr psp, r0` + `isb`<br>`movs r0, #0`<br>`msr basepri, r0` + `isb`<br>`bx lr` | 把 `R0` 槽地址交给 `PSP` → 解开 `BASEPRI = 0` → 执行 **`bx lr`（`lr = 0xFFFFFFFD`）**：CPU 识别出 `EXC_RETURN` 魔数，**1 条指令同时完成切回 Thread Mode + 切到 `PSP` + 自动弹高 32B（`R0~R3, R12, LR, PC, xPSR`）+ 着陆第 1 颗任务 `entry(arg)`！** |

---

### 3. `PendSV_Handler` 八步原子切换（全系统跑几亿次！）

![Step 3-B 图解（下）：PendSV_Handler 原子双向切换与三大灵魂拷问](images/s3b_pendsv_atomic_switch.png)

> **进入第 1 行时的硬件状态**：CPU 硬件已默默把**旧任务**的 8 个寄存器（`R0~R3, R12, LR, PC, xPSR`）压进了**旧任务 `PSP`**，并把 `LR` 改写成了当前的 **`EXC_RETURN`**（soft-float 为 `0xFFFFFFFD`，FPU 活跃为 `0xFFFFFFED`）。

| 步骤 | 指令 | 核心要点 |
|---|---|---|
| **1. 入口锁事务** | `ldr r2, =g_mr_cm4_basepri_mask`<br>`ldr r2, [r2]`<br>`msr basepri_max, r2`<br>`isb` | 把整段上下文切换包成原子事务，防止半路上高频 RTOS 中断调 `give_from_isr` 篡改 `g_mr_next_tcb` 或 `readyq` |
| **2. 取 `old_tcb`** | `ldr r3, =g_mr_curr_tcb`<br>`ldr r1, [r3]` | 拿到即将切出的旧任务指针 `old_tcb` |
| **3. `DYING` 旁路** | `cbz r1, .L_pendsv_do_switch`<br>`ldrb r2, [r1, #24]`<br>`cmp r2, #4`<br>`beq .L_pendsv_do_switch` | 防御 `NULL`；若旧任务正处于 **`MR_TASK_STATE_DYING`（`4`）**，**直接跳过压栈**——自删任务不再往即将归还用户的旧栈写入哪怕 1 字节！ |
| **4. 压旧现场** | `mrs r0, psp`<br>`[FPU=1: tst/it/vstmdbeq]`<br>`stmdb r0!, {r4-r11}`<br>`str r0, [r1, #0]`<br>`str lr, [r1, #4]` | 取旧 `PSP`（正指着硬件帧 `R0`）→ 可选压 `S16~S31` → 压 `R4~R11`（`r0 -= 32`）→ 保存 `old->sp` 与 `old->exc_return`（**必须在 `bl` 之前存 `lr`！**） |
| **5. C 交接大脑** | `bl mr_sched_switch_context` | 在 **Handler Mode + 8B 对齐的 `MSP`** 上运行（100% 符合 AAPCS）：校验栈底金丝雀、把 `DYING` 清 `magic=0` 置 `TERMINATED`、把被抢占 `RUNNING` 退回 `READY`（保留 `slice_rem`）、完成 `g_mr_curr_tcb = g_mr_next_tcb` |
| **6. 重载新 TCB** | `ldr r3, =g_mr_curr_tcb`<br>`ldr r1, [r3]`<br>`ldr r0, [r1, #0]`<br>`ldr lr, [r1, #4]` | 重新读取 `g_mr_curr_tcb`（此时已指向新任务！）、`new->sp` 与 `new->exc_return` |
| **7. 弹新现场** | `ldmia r0!, {r4-r11}`<br>`[FPU=1: tst/it/vldmiaeq]` | 弹新任务 `R4~R11`（`r0 += 32` 落到新硬件帧 `R0` 槽）→ 可选按新 `EXC_RETURN` bit4 弹 `S16~S31` |
| **8. 切栈解锁** | `msr psp, r0` + `isb`<br>`movs r0, #0`<br>`msr basepri, r0` + `isb`<br>`bx lr` | 把 `PSP` 正式切到新任务栈 → 释放 `BASEPRI = 0` → `bx lr` 触发硬件从**新 `PSP`** 自动弹高 32B，无缝回到新任务断点（首次上台则直奔 `entry(arg)`） |

---

### 4. 三个最容易让人拍案叫绝的“灵魂拷问”

1. **为什么 `PendSV_Handler` 退出可以直接把 `BASEPRI` 写 `0`，不怕破坏外层关中断嵌套？**
   - 因为 `PendSV` 被钉死在**最低逻辑优先级 `0xFF`**——只要外层 `BASEPRI` 非零，`PendSV` 硬件上压根不可能进来！所以能踏进 `PendSV_Handler` 的那一刻，`BASEPRI` **100% 必然是 `0`**，退出写 `0` 刚好精确还原。

2. **预埋的 6 条 FPU 惰性接力指令是怎么做到“不用 FPU 的任务零开销”的？**
   ```asm
   tst      lr, #0x10          ; 测试 EXC_RETURN 第 4 位
   it       eq                 ; bit 4 == 0（该任务真用过 FPU，为 200B 扩展帧）
   vstmdbeq r0!, {s16-s31}     ; 才执行压/弹 S16~S31！（恢复时用 vldmiaeq）
   ```
   - 没碰过 FPU 的任务：`EXC_RETURN = 0xFFFFFFFD`（bit 4 = `1`），条件不成立，**1 条浮点寄存器搬运都不做**；
   - 用过 FPU 的任务：`EXC_RETURN = 0xFFFFFFED`（bit 4 = `0`），硬件已压 `S0~S15/FPSCR`，软件顺势接力压/弹 `S16~S31`。
   - **已干跑验证**：使用 `-mfloat-abi=hard -mfpu=fpv4-sp-d16 -DMR_CFG_ENABLE_FPU=1` 汇编成功吐出 `tst.w lr, #16` + `it eq` + `vstmdbeq` / `vldmiaeq` 6 条指令。

3. **为什么 `bl mr_sched_switch_context` 返回后，必须重新 `ldr r3, =g_mr_curr_tcb` 且重载 `lr`？**
   - **ARM AAPCS 调用约定铁律**：`r0~r3`、`r12`、`lr` 属于“调用者保存”寄存器——被调用的 C 函数有权随意改写它们（且 `bl` 本身就会覆盖 `lr`！）。因此第 4 步必须在 `bl` 前把旧 `lr` 存进 TCB，第 6 步必须重新加载 `r3` 与新 `lr`。

---

### 5. Step 3 实测验证账本

- **双目标构建**：`.\build.ps1 -Target all` 退出码 `0`（Host CTest **6/6 · 585 项断言全绿**，Cortex-M4 ARMGCC **0 警告**）。
- **体积（`arm-none-eabi-size`）**：
  - `mr_port_asm.S.obj`：**`text = 148 B` / `data = 0 B` / `bss = 0 B`**
  - `mr_port_cm4.c.obj`：**`text = 502 B` / `data = 0 B` / `bss = 0 B`**
- **符号（`arm-none-eabi-nm`）**：`SVC_Handler` 与 `PendSV_Handler` 均为全局强符号 **`T`**。
- **下一步**：进入 **Step 4（`SysTick` 时基推进、时间片轮转、`mr_task_delay()` 与 32 位回绕延时闭环）**。

---

## 第十篇｜Step 4 实录：解耦时基、防饥饿轮转、Tickless 追平补 tick 与计时器选型

对应源码：[mr_tick.c](../src/mr_tick.c)、[mr_api.h](../include/mr_api.h)、[mr_sched.c](../src/mr_sched.c)、[test_s4_tick_delay.c](../tests/host/test_s4_tick_delay.c)

![Step 4 原理图：解耦时基、防饥饿轮转与 Tickless 追平补 tick 思想](images/s4_tick_and_tickless.png)

---

### 1. 解耦心跳入口：`mr_tick_isr(void)` 不绑定 `SysTick`

- `mr_port_asm.S` 只接管 `SVC_Handler` 与 `PendSV_Handler`，**刻意不占用 `SysTick_Handler`**。
- 内核只暴露纯 C 心跳入口 **`mr_tick_isr()`**，可自由挂载至：
  - `SysTick_Handler`（与 STM32 `HAL_IncTick()` 共存，未 `RUNNING` 前安全早退）；
  - 通用硬件定时器 `TIM6` / `TIM7`；
  - 低功耗 `LPTIM` / `RTC` 唤醒中断；
  - PC 端 `host_test` 的 `for` 循环（零成本测试 32 位回绕）。
- **板级铁律**：调用 `mr_tick_isr()` 的定时器 **NVIC 逻辑优先级必须 ≥ `MR_CFG_MAX_SYSCALL_IRQ_PRIO`（默认 `5`，推荐最低 `0xFF`）**——因此在 **硬临界区（`BASEPRI = 0x50`）内** `tick++` 会被暂时挂起（Pending），而在 **调度器锁（`mr_sched_lock()`）内** `tick++` 与到期唤醒都在照常推进，仅推迟 `PendSV` 切换至最外层解锁。

---

### 2. `mr_tick_isr()` 四个容易踩坑的关键细节

1. **必须用 `while` 持续弹出到期表头**（而非只取 1 个）：同一拍可能同时有多颗任务到期；若某任务正挂在 IPC `waitq` 上带超时等待（`wait_obj != NULL`），需一并摘除 `sched_node`、清 `MR_TF_MQ_URGENT` 并写入 `wait_err = MR_ERR_TIMEOUT`。
2. **被唤醒任务进就绪表重置满血时间片，但被高优抢占的 `curr` 绝不重置 `slice_rem`！**
   - 仅当 `curr`（非 `Idle` 且处于 `RUNNING`）**自己的时间片递减归零**时，才复位 `curr->slice_rem = curr->time_slice`；
   - 若同级链表里至少还有 1 个伙伴任务，才执行 `mr_readyq_rotate()` 并重调度；单任务免掉无意义的 `PendSV` 空切栈。
3. **先唤醒到期者，再核算 `curr` 时间片**：若同级伙伴恰好在 `curr->slice_rem` 归零的同一拍醒来，它已入链，当拍即刻完成公平轮转。
4. **`mr_task_delay(0)` 等价 `mr_task_yield()`**：`ticks > MR_TICK_MAX_DELAY (0x7FFFFFFF)` 返 `MR_ERR_INVAL`，`ISR` 返 `MR_ERR_ISR_CTX`，`sched_lock > 0` 或 `Idle` 调阻塞返 `MR_ERR_STATE`。

---

### 3. 隐藏神技：追平补 tick / Tickless Idle（对标 FreeRTOS `vTaskStepTick`）

#### 问题背景：NVIC 单个中断源只有 1 个 `Pending` 位
若某高优中断或长临界区阻塞了 **2.5ms**，期间 1ms 周期的 `SysTick` 触发了 2 次，硬件 `Pending` 位不会数成 2，退出后 `mr_tick_isr()` 只跑 1 次，确实会丢掉 1 拍。

#### 三招工程解法
1. **治本（99% 场景铁律）**：绝不允许 ISR 跑 > 1ms（168MHz 下 = 168,000 周期）；重活交给 DMA + 底半部任务，ISR 控制在几十 µs 内；亚毫秒硬周期走独立高优定时器（NVIC `0..4`，绕开 `BASEPRI`）。
2. **保底（追平补 tick / Tickless Idle）**：
   - 假设 `g_mr_tick = 100`，`g_mr_tick_list` 排着 `T1(103)`、`T2(105)`、`T3(120)`；
   - 若停摆/深睡了 `7ms` 醒来读硬件计数器得到 `delta = 7`，只需执行 **`g_mr_tick += 7;`（变为 `107`）**，然后**原样复用** `tick_wake_expired(107)`：
     - `T1(103 <= 107)` 到期唤醒；
     - `T2(105 <= 107)` 到期唤醒；
     - `T3(120 > 107)` 继续安稳睡觉，**精准还剩 `13ms`**！
   - **为何当初选“绝对时刻链”在这里赢麻了？** 差分链表快进 `delta=7` 必须边减边改写节点值（如 `T3` 改写为 `13`）；绝对时刻链每个任务的起床时刻早已刻死在 TCB，只需改 1 个全局整数 `g_mr_tick += delta`，`tick_wake_expired(now)` **一行逻辑不用改**！
3. **两条使用边界**：
   - 单次 `delta <= MR_TICK_MAX_DELAY (0x7FFFFFFF)`（1kHz 下约 24.8 天），严守模 `2^32` 半空间；
   - Tickless 深睡时停在 `Idle` 无需扣业务时间片；业务态掉拍补偿需扣减 `min(delta, slice_rem)`。

---

### 4. 硬件计时器怎么选？`DWT->CYCCNT` 可以用来做追平补 tick 吗？

| 硬件计数器 | 时钟域与精度 | 适用场景 | 核心限制 |
|---|---|---|---|
| **`DWT->CYCCNT`**（32 位核周期计数器） | 内核主频（如 168MHz ≈ 5.95ns/拍） | **清醒期神兵**：精准测量 Flash 擦写、长临界区、函数耗时与短掉拍补偿 | **CPU 进 `STOP` 深睡后主时钟停摆，DWT 直接冻结不走！**（且 168MHz 下约 25.5 秒溢出回绕一次） |
| **`LPTIM` / `RTC`**（低功耗定时器） | 独立低速域（LSE 32.768kHz / LSI） | **Tickless 深睡主力**：进 `STOP` 后主时钟和 DWT 全停它照常滴答，醒来算出睡了几 ms 喂给 `mr_tick_advance(delta)` | 分辨率较低（约 30.5µs ~ 1ms），但跨深睡极省电 |
| **`SysTick` / 通用 `TIMx`** | HCLK / APB | 常规清醒期 1ms 时基节拍源 | 单 `Pending` 位不计数，不能靠它自己数漏拍 |

---

### 5. Step 4 实测验证账本

- **CTest 7/7 全部通过**（新增 `test_s4_tick_delay` **156 passed, 0 failed**，累计 **741 项断言 0 失败**），覆盖早退、`MR_MS_TO_TICKS_AT_LEAST(ms)`、错拍/同拍 FIFO、`0xFFFFFFF0 -> 0x00000010` 32 位跨零回绕、单任务免切栈、高优抢占保 `slice_rem`、同拍唤醒+到期轮转、`sched_lock` 内推进与延迟切栈、带超时等待模拟及 **`I7` 不变式故障注入**。
- **体积（Cortex-M4 ARMGCC 0 警告）**：`mr_tick.c.obj` = **`text 1232 B` / `data 0 B` / `bss 0 B`**（零新增静态 RAM）。
- **下一步**：进入 **Step 5（`mr_waitq.c`、`mr_sem.c`、`mr_mq.c` 双向阻塞与 `send_urgent` 紧急插队）**。

---

## 第十一篇｜Step 5-A/5-B 实录：四类队列全景接线、`mr_waitq` 双链管家与信号量令牌直交

对应源码：[mr_waitq.c](../src/mr_waitq.c)、[mr_sem.c](../src/mr_sem.c)、[mr_mq.c](../src/mr_mq.c)（骨架）、[test_s5a_waitq.c](../tests/host/test_s5a_waitq.c)、[test_s5b_sem.c](../tests/host/test_s5b_sem.c)

![全景理清：一颗 TCB 的三颗插头节点 vs 内核四类链表队列](images/s5b_all_queues_and_waitq_map.png)

---

### 1. 两个重要架构决策

1. **为什么把 `mailbox` 合并进 `mr_mq`，不另起炉灶？**
   - `mailbox`（RT-Thread 风格）本质就是 **`msg_size = sizeof(void *)`（32 位下 4B）的特化版 `mr_mq`**；
   - 合并后 **0 行重复代码、0 字节额外 RAM/Flash**，将来传 `minibuf` 描述符指针直接用 `mr_mq_init(&mb, buf, sizeof(void *), cap)` 即可（若未来需要“1 格覆盖式邮箱”，也只需补一个极薄 `overwrite` 接口）。
2. **为什么 Phase 1 暂不实现 `mr_tick_advance(delta)`？**
   - 当前无 `STOP` 深睡需求，避免提前暴露易误用的补 tick 接口；因 `tick_wake_expired(now)` 已独立抽离且底层是绝对 `wake_tick` 链，未来 Phase 2 做 Tickless Idle 时只需在 `mr_idle_hook_set()` 回调里读取 `LPTIM` 实睡时间并补 ~20 行 `mr_tick_advance(delta)` 即可。

---

### 2. 彻底理清：TCB 三颗插头节点 vs 内核四类链表插座

| TCB 内嵌插头（各 8B） | 能插进的链表插座 | 物理规矩 |
|---|---|---|
| **`sched_node`** | **`g_mr_readyq`**（全局，260B）<br>**或** IPC 专属 **`waitq`**（`sem`/`mutex`/`mq`，各 8B） | **二选一互斥！** 要么排队等 CPU，要么在某个 IPC 门口等资源（**没有全局“总阻塞队列”**） |
| **`timer_node`** | **`g_mr_tick_list`**（全局，8B，按 `wake_tick` 排序） | **可选并挂！** 仅 `delay(n)` 或**带超时**等 IPC 时才插上 |
| **`all_node`** | **`g_mr_all_tasks`**（全局，8B 花名册） | **全程常驻不拔！** 防脏内存撞车 + 不变式全量体检 |

#### `Task_A` 调用 `mr_sem_take(&g_sem, 50)` 的三帧慢动作
1. **运行中（`RUNNING`）**：`sched_node` 在 `g_mr_readyq`，`timer_node` 空着，`all_node` 在花名册。
2. **无令牌睡眠（`BLOCKED`）**：`sched_node` 从 `readyq` 拔下插进 `g_sem.waitq`；`timer_node` 插进 `g_mr_tick_list`（**双链并挂**）；`wait_obj = &g_sem`；`all_node` 不动。
3. **二选一醒来（`READY`）**：
   - `mr_sem_give()` 先到 → `mr_waitq_wake_one()` 把 `sched_node` 拔回 `readyq`，**顺手拔掉 `timer_node`**，`wait_err = MR_OK`；
   - 50 拍先到 → `mr_tick_isr()` 把 `timer_node` 拔掉，**顺手把 `sched_node` 从 `waitq` 拔回 `readyq`**，`wait_err = MR_ERR_TIMEOUT`。

#### 分清代码里 3 个 `waitq` 名字
- **`mr_waitq_t`**（类型，8B）：嵌在 IPC 结构体里的普通双向循环链表头（`sem` 1 个、`mutex` 1 个、`mq` 收/发 2 个）。
- **`mr_waitq_insert()`**（`mr_internal.h` 小工具）：只管按 `eff_prio` 升序把 `sched_node` 塞进某条 `mr_waitq_t`。
- **`src/mr_waitq.c`**（**双链协同管家**）：统一封装 `prepare_block` / `block_current` / `wake_one`，协调 `readyq`、`waitq` 与可选 `tick_list`，供 `sem`/`mutex`/`mq` 零重复复用。

---

### 3. 两个容易忽略的硬核细节

1. **`MR_TF_MQ_URGENT` 是“一次性寄件标签”**：
   - 仅在 `mr_mq_send_urgent()` 撞上满队列被迫阻塞等待时置位；
   - **谁挂起谁贴标，谁唤醒谁撕标**：除了正常唤醒路径要读取并清标，**超时唤醒（`mr_tick.c`）也必须顺手清掉 `MR_TF_MQ_URGENT`**，否则下次该任务调普通 `mr_mq_send()` 遇满队列阻塞时会发生“幽灵插队”。
   - 这也是为何 `mr_waitq_wake_one()` 刻意**不碰** `MR_TF_MQ_URGENT`，留给 `mr_mq.c` 在唤醒后先读取再清除（保持 `mr_waitq.c` 对所有 IPC 通用）。
2. **`mr_sem` 的令牌直交（Direct Handoff，防偷票竞态）**：
   - `sem_give_core()` 发现 `sem->waitq` 非空时，**绝不先 `count++` 再让被唤醒任务自己去抢减**，而是保持 `count == 0` 直接把令牌交给队首最高优等待者，杜绝第三个高优任务半路偷票。
   - 配合 32 位魔数 `MR_SEM_MAGIC_INIT`（`"MRSM"`）防重复 `init`（`MR_ERR_BUSY`）与保守 `deinit`（有等待者返 `MR_ERR_BUSY`）。

---

### 4. Step 5-A / 5-B 实测验证账本

- **CTest 9/9 全部通过**（`0.13s`，累计 **906 项断言 0 失败**）：
  - `test_s5a_waitq`：**68 passed, 0 failed**
  - `test_s5b_sem`：**97 passed, 0 failed**
- **Cortex-M4 体积（0 警告）**：
  - `mr_waitq.c.obj`：**`text 936 B / data 0 B / bss 0 B`**
  - `mr_sem.c.obj`：**`text 856 B / data 0 B / bss 0 B`**
- **下一步**：**Step 5-C（实装 `src/mr_mq.c`：双向阻塞背压 + `wait_msg` 直拷 + `head-1` 紧急插队 + 兼任 Mailbox + `I10` 环形队列审计）**。

---

### 5. Code Review 收获：`mr_waitq_block_current()` 的 `wait_obj != NULL` 内部护栏

- **踩坑推演**：若未来新写 IPC 模块误传 `wait_obj == NULL` 且传了有限超时：
  1. `mr_tick_isr()` 超时唤醒时会误以为是纯 `mr_task_delay()`，**跳过从 `waitq` 摘除 `sched_node`**，却紧接着又把同一个 `sched_node` 硬插进 `g_mr_readyq`，**直接把 `waitq` 与 `readyq` 焊穿成一团麻花**，且返回码错为 `MR_OK`；
  2. 无限等待时会被 `I4` 判为结构损坏（无 `timer_node` 且 `wait_obj == NULL`）；
  3. 未来 Step 6 互斥量优先级继承链也会断链。
- **修复**：在 [mr_waitq.c](../src/mr_waitq.c) 的 `mr_waitq_block_current()` 入口显式拦截 `(wq == NULL) || (wait_obj == NULL)`，当场触发 `mr_panic(MR_PANIC_INTERNAL, curr)`，宁可立刻急停也绝不埋下静默链表损坏（已在 `test_s5a_waitq.c` 补入单测覆盖）。

---

## 第十二篇｜Step 5-C 实录：`mr_mq` 纯值拷贝环形队列、`send_urgent` 逆退插队与用户态 SBO

对应源码：[mr_mq.c](../src/mr_mq.c)、[mr_tick.c](../src/mr_tick.c)、[mr_api.h](../include/mr_api.h)、[test_s5c_mq.c](../tests/host/test_s5c_mq.c)

![Step 5-C 原理图：mr_mq 定长值拷贝环形队列、紧急插队与 SBO 双模解耦](images/s5c_mq_ring_urgent_sbo.png)

---

### 1. 为什么不把“变长内部缓冲池”塞进 `mr_mq`？

- 现有 `mr_mq` 本身就是 **纯值拷贝定长环形缓冲**（发完返回瞬间，发送方原缓冲区即可覆盖复用，绝无读写撕裂）。
- 若把变长拷贝缓冲池 + 指针/值双模式塞进 `mr_mq`，必然撞上 **回绕碎片、紧急插队无处塞、消费后如何归还**三大坑，等价于在 `minirtos` 里重写一遍 `minibuf`！
- **三档干净分工**：
  1. **小数据高频防覆盖**（CAN / 命令 / 传感器）：直接用 `mr_mq` 值拷贝（`36B` 控制块，`O(1)` 零碎片）；
  2. **大包 / 变长数据**：`mr_mq`（`msg_size = sizeof(void *)` 零拷贝 Mailbox）+ **`minibuf`**；
  3. **同队列混合小值与大指针**：用户层包一层定长 **`tag + union` 结构体（SBO 小缓冲优化）**，内核一行不用改！

---

### 2. 四大核心机制

1. **`head - 1` `O(1)` 紧急插队**：
   - `head == 0` 时逆退回 `capacity - 1`；
   - 数学证明严守不变式 **`I10`**：`((head - 1) + (count + 1)) % cap == (head + count) % cap == tail`。
2. **满队列阻塞紧急保序（与 `mr_tick.c` 闭环）**：
   - 队列满时，`mr_mq_send_urgent()` 贴上一次性标签 `MR_TF_MQ_URGENT` 挂进 `send_waitq`；
   - `mr_mq_recv()` 弹出队头后唤醒高优生产者，读取并撕掉该标签，仍用 `head - 1` 抢占队头（`[10,20,30]` → pop `10` + 唤醒 `99` → **`[99,20,30]`**）；
   - 若超时退出，`mr_tick_isr()` 同样撕掉 `MR_TF_MQ_URGENT` 并清 `wait_msg = NULL`，彻底杜绝“幽灵插队”。
3. **`wait_msg` 零中转直拷**：`count == 0` 且 `recv_waitq` 非空时，`send` / `send_urgent`（含 ISR 版本）直接 `memcpy(rx->wait_msg, msg, msg_size)` 唤醒消费者，跳过 ringbuf 写入与再读，`count` 始终保持 `0`。
4. **独立 `Level 2` 审计 `mr_debug_verify_mq()`（`I10`）**：校验魔数、指针、容量、`(head + count) % capacity == tail` 以及 `count > 0 => recv_waitq 空` / `count < capacity => send_waitq 空` 正交性。

---

### 3. Step 5 完结验证账本

- **CTest 10/10 全部通过**（`0.14s`，累计 **1,070 项断言 0 失败**）：
  - `test_s5a_waitq`：**73 passed, 0 failed**
  - `test_s5b_sem`：**97 passed, 0 failed**
  - `test_s5c_mq`：**159 passed, 0 failed**（含 64 位主机测试修掉 `0xFFFFFFFFu * 2` 溢出条件编译、`I10` 故障注入与幽灵标签回归）
- **Cortex-M4 体积（0 警告）**：`mr_mq.c.obj` = **`text 1752 B / data 0 B / bss 0 B`**，内核全局固定静态 RAM 仍稳守 **`650 B .bss / 0 B .data`**！
- **下一步**：进入 Phase 1 最后一个硬核内核原语 —— **Step 6（非递归优先级继承互斥量 `src/mr_mutex.c` + 链式提权 + 动态降权 + `I8/I9` 审计）**！

---

### 4. Step 5-C 源码精读 Q&A：四个最值钱的细节

![Step 5-C 精读图解：阻塞“时空穿越”三行代码与三大源码细节](images/s5c_mq_qa_timeline.png)

1. **`mq_push_head()` 的三元表达式在干嘛？**
   ```c
   mq->head = (mq->head == 0u)
            ? (uint16_t)(mq->capacity - 1u)
            : (uint16_t)(mq->head - 1u);
   ```
   - 等价于 `if (head == 0) head = cap - 1; else head = head - 1;`；
   - **防无符号下溢**：`uint16_t` 在 `0` 上直接 `- 1` 会变成 `65535` 越界炸飞；环形数组从 `0` 逆时针退一格应绕回最后一格 `capacity - 1`；
   - 省掉取模除法 `%`，在 Cortex-M4 上仅 1 条极快条件选择指令；显式强转 `(uint16_t)` 守住 `-Wconversion -Werror`。

2. **`recv_waitq` 与 `send_waitq` 双向对称怎么区分？**
   - **`recv_waitq`**：队列**空**时挂着等消息的消费者 TCB，身上 `rx->wait_msg` 寄放着 **`out_msg`**；此时来 `send` 直接 `memcpy(rx->wait_msg, msg, msg_size)` 一次直拷塞进口袋（绕过 `mq->buf`，`count` 始终为 `0`）。
   - **`send_waitq`**：队列**满**时挂着等空位的生产者 TCB，身上 `tx->wait_msg` 寄放着 **`msg`**（紧急发送额外贴 `MR_TF_MQ_URGENT` 标签）。
   - 两条链**永远互斥**：不可能同时非空。

3. **`void *wait_msg` 没带长度，万一调用方传小了怎么办？**
   - 在 C 语言里，光靠一个 `void *` 物理上不可能自知缓冲区字节数（即使绕道 `mq->buf` 也一样，FreeRTOS `xQueueReceive` / Zephyr `k_msgq_get` / RT-Thread `rt_mq_recv` 均如此），只能靠 **单队列定长契约**（收发双方共用同一结构体 + `MR_MQ_BUF_DEFINE`）保证。
   - **生命周期 100% 安全**：消费者阻塞卡在 `mr_mq_recv()` 内未返回，栈上 `rx_msg` 存活；直拷完立即清 `rx->wait_msg = NULL`，超时与他删亦会先清标/摘链，绝不摸到悬空指针。

4. **阻塞 API 末尾的“时空穿越”三行代码**：
   ```c
   mr_waitq_block_current(&mq->send_waitq, mq, timeout); /* 1. 摘就绪/挂阻塞/悬 PendSV */
   mr_port_irq_restore(state);                           /* 2. BASEPRI->0 瞬间切走！ */
   return curr->wait_err;                                /* 3. 醒来 PC 恰好落在这里！ */
   ```
   - 在第 2 行 `isb` 执行完毕那一纳秒，`PendSV` 把停在第 3 行的 `PC` 连同寄存器压进旧任务 `PSP` 并切走；
   - 未来消费者腾位（写 `MR_OK`）或定时器超时（写 `MR_ERR_TIMEOUT`）重新唤醒该任务时，CPU 精准从第 3 行醒来直接返回唤醒原因；
   - 这也解释了为何 **严禁在硬临界区 `mr_irq_save()` 内调用任何阻塞 API**（外层 `state == 0x50` 不会解禁 `PendSV`）。

---

### 5. Step 5-C 收尾速记：原子槽位交接、零拷贝指针传法与 `deinit` 价值

1. **为什么 `mr_mq_recv()` 里“收完又顺手发”？（原子槽位交接 / 食堂窗口模型）**
   - 正在跑的是**消费者（我）**，被唤醒的 `tx` 是之前队列满时睡在 `send_waitq` 的**生产者（厨师）**，`tx->wait_msg` 是**厨师端着的那条消息**。
   - 消费者端走 `head` 空出 1 个槽位后，不在释放临界区让 `tx` 重新抢位（防第三方任务偷槽位），而是**当场把 `tx->wait_msg` 原子补进队列**（按 `MR_TF_MQ_URGENT` 决定 `head - 1` 或 `tail`）并撕标、清 `NULL`、重调度。
2. **防传错结构体类型（零开销强类型壳）**：通用 `mr_mq` 用 `void *` 擦除类型，业务层可为每条具体队列包 2 行 `static inline` 强类型函数（如 `cmd_mq_send(mq, const cmd_msg_t *, to)`），编译期抓错、0B 额外开销。
3. **传 128B / 1500B 大包不拷贝 payload（把“4B 指针变量的值”当负载！）**：
   - `mr_mq_init(&mq, slots, sizeof(void *), cap);`
   - 发指针变量的**地址 `&p`**（不是 `p`！）：`mr_mq_send(&mq, &p, to);` → 只拷 4B 地址；
   - 收进 **`&rx_p`**：`mr_mq_recv(&mq, &rx_p, to);` → 接收方解引用原地读取（大包生命周期交给 `minibuf` 等包池管理）；
   - 若同队列需混传小值与大指针，可采用可选用户态 `tag + union` 信封（无需污染 `mr_mq` 36B 内核）。
4. **为何保留 `mr_mq_deinit()`？**：常驻全局队列确实不用调它；但动态会话复用借用内存、防已销毁误发（清 `magic = 0` 后返 `MR_ERR_STATE`）与单测收尾都需要它，且不调用时由 `--gc-sections` 自动裁剪（0B RAM）。
