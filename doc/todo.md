# minirtos 开发任务拆解与进度追踪（TODO）

本文档按“小步快跑、测试先行、每步沉淀原理笔记”的节奏拆解开发任务。每完成一步同步勾选对应条目，并在 [notes.md](notes.md) 中补充对应架构图与机制解析。

---

## 一、 第一版（Phase 1）里程碑总览

| 步骤 | 模块主题 | 核心产出 | 当前状态 |
|---|---|---|---|
| **Step 1** | 工程底座、TCB 内存契约与队列原语 | CMake 双目标构建、92B TCB 布局、侵入式双链表、32 级位图、有序等待/防回绕延时原语 | **已完成** |
| **Step 2** | 调度决策大脑、两级并发锁与任务生灭 | `mr_api.h`、双指针延迟切换协议、硬临界区/调度锁、`init/delete/exit/yield`、`I1~I5` 体检器、`host_test` 仿真桩 | **已完成（6/6 测试 585/585）** |
| **Step 3** | Cortex-M4 硬件移植层与汇编上下文切换 | 64B 初始伪栈帧、`BASEPRI` 屏蔽、`SVC_Handler`、`PendSV_Handler`（含 `DYING` 切栈后清标） | **已完成（148B 汇编 + 双目标 0 警告 + 笔记配图齐全）** |
| **Step 4** | `SysTick` 时基推进、时间片与延时闭环 | `mr_tick.c`、`mr_task_delay`、时间片递减轮转、32 位回绕延时单测、`I7` 审计 | **已完成（7/7 测试 741/741）** |
| **Step 5** | 统一等待底座、信号量与定长环形消息队列 | `mr_waitq.c`、`mr_sem.c`、`mr_mq.c` 及显式拆分的 `*_from_isr` 接口与边界单测 | **已完成（10/10 测试 1,070/1,070）** |
| **Step 6** | 非递归互斥量与优先级继承状态机 | `mr_mutex.c`（有界链式提权、单任务持多锁逐级回退、等锁超时/被删动态降权）及反转对抗单测 | **待展开（下一步）** |
| **Step 7** | Cortex-M4 综合压测 Demo 与一期手册收口 | 高频中断发帧 + 流水线 + 锁对抗 + 全寄存器自检压测（百万次切换零差错）、`manual.md` / `porting.md` | 待开始 |

---

## 二、 已完成清单（Step 1）

- [x] 部署 `CMakeLists.txt`、`cmake/arm-none-eabi-gcc.cmake` 与一键构建脚本 `build.ps1`（同时支持 Host MinGW 单测与 Cortex-M4 ARMGCC 交叉编译）
- [x] 定义编译期配置 `include/mr_config.h` 与完备错误码 `include/mr_err.h`（含 `mr_err_str()`）
- [x] 锁定 `mr_task_t` 92 字节零空洞布局（`sp` 钉死偏移 `0`、`exc_return` 偏移 `4` 预留 FPU 锚点、`uint64_t` 8B 栈对齐类型与声明宏）
- [x] 实现侵入式循环双链表、32 级位图就绪队列（`CTZ` 硬件加速 + De Bruijn 纯 C99 兜底）、优先级有序 `mr_waitq` 与模 `2^32` 半空间防回绕 `tick_list` 原语
- [x] 跑通 `test_s1_layout_list`（196 项断言全绿）并通过 Cortex-M4 `-Wall -Wextra -Werror -Wpedantic -Wconversion` 静态断言校验
- [x] 绘制 13 张高清 PNG 架构/原理图落盘 `doc/images/`，完成根目录 [../README.md](../README.md)、[framework.md](framework.md)、编码宪法 [manual.md](manual.md)（含 `20B/24B/36B` IPC 零空洞布局、`652B` 内核 RAM 账本、十大全局不变式 `I1~I10` 与全套 API 契约矩阵）及 [notes.md](notes.md) 体系搭建

---

## 三、 当前聚焦拆解：Step 2｜调度决策大脑、两级并发锁与任务生灭

> **本步目标**：不混入硬件汇编，先把 100% 纯 C99 的内核调度决策、两级锁与借用内存生灭状态机写完，通过 `port/host_test` 仿真层在 PC 上把所有正常路径与异常错误码测到零瑕疵。

### 2.1 移植层窄接口补全（`port/mr_port.h`）
- [x] 定义参数化最小栈容量常量 `MR_PORT_MIN_STACK_BYTES`（涵盖 64B 上下文帧 + 8B 栈底哨兵 + 安全余量，预留二期 FPU 扩展位）
- [x] 声明中断屏蔽保存与恢复接口：`mr_port_irq_save(void)` / `mr_port_irq_restore(mr_irq_state_t state)`
- [x] 声明执行上下文判别接口：`mr_port_is_in_isr(void)`
- [x] 声明初始伪栈帧构造与切换触发接口：`mr_port_stack_init(...)`、`mr_port_start_first_task(void)`、`mr_port_yield(void)`

### 2.2 第一批公开 API 契约头（`include/mr_api.h` 并聚合至 `include/minirtos.h`）
- [x] **内核控制与钩子**：`mr_kernel_init(void)`、`mr_kernel_start(void)`、`mr_kernel_get_state(void)`；注册致命故障回调 `mr_panic_hook_set(fn)`（涵盖栈溢出、持锁自删）与低功耗 `mr_idle_hook_set(fn)`（禁阻塞铁律）
- [x] **两级并发保护**：
  - 硬临界区：`mr_irq_save(void)` / `mr_irq_restore(mr_irq_state_t state)`（局部变量保存恢复，与 `minibuf` `MB_CRIT_ENTER` 同构，线程与 ISR 通用）
  - 调度器锁：`mr_sched_lock(void)` / `mr_sched_unlock(void)`（不关中断、仅推迟切换；锁定期间调任何阻塞接口一律同步拒绝返 `MR_ERR_STATE`；禁 ISR 调用）
- [x] **任务生命周期与调度**（Step 2 全数收口）：
  - [x] `mr_task_init(tcb, name, entry, arg, prio, stack_buf, stack_bytes, time_slice)`
  - [x] `mr_task_delete(mr_task_t *task)`（**专职他删**：返回 `MR_OK` 瞬间内存即安全归还调用方）
  - [x] `mr_task_exit(void)`（**专职自删**：主动退出当前任务，经 `DYING` 态由切换层安全释放）
  - [x] `mr_task_yield(void)`（主动让出处理器给同优先级伙伴任务）
  - [x] 查询与诊断：`mr_task_self(void)`、`mr_task_get_state(const mr_task_t *task)`（兼容脏内存安全查询）、`mr_task_check_stack_canary(const mr_task_t *task)`

### 2.3 内核全局实例、内置 Idle 与调度器锁（`src/mr_internal.h` + `src/mr_kernel.c`）
- [x] 定义内核生命周期枚举（`MR_KERNEL_UNINIT` / `MR_KERNEL_INITED` / `MR_KERNEL_RUNNING`）
- [x] 定义导出给汇编切换层的双全局指针：`g_mr_curr_tcb`（当前占据硬件栈的任务）与 `g_mr_next_tcb`（仲裁选出的目标任务）
- [x] 定义内核全局队列与锁状态：`g_mr_readyq`、`g_mr_tick_list`、`g_mr_all_tasks`、`g_mr_sched_lock_nest`、`g_mr_need_resched`
- [x] 实现内置静态 `Idle` 任务（独占最低优先级 `31`，栈支持 `MR_CFG_ATTR_IDLE_STACK` 段修饰），在 `mr_kernel_init()` 中自动初始化就绪
- [x] 实现 `mr_sched_lock()` / `mr_sched_unlock()`：拦截 ISR 误调（返 `MR_ERR_ISR_CTX`），最外层解锁归零时若 `g_mr_need_resched` 为真则当场兑现一次抢占切换

### 2.4 双指针调度大脑与任务生灭状态机（`src/mr_sched.c`）
- [x] **双指针仲裁原语 `mr_sched_reschedule()`**：
  - `O(1)` 取出最高优队首赋给 `g_mr_next_tcb`（**绝不在 C 决策侧提前篡改 `g_mr_curr_tcb`**，兼容异步 `PendSV` 真正触发前被高优 ISR 多次刷新 `g_mr_next_tcb`）
  - 若调度器处于锁定态则置 `g_mr_need_resched = (top != g_mr_curr_tcb)`（高优离开时自动撤账）；否则当 `top != curr` 时调用 `mr_port_yield()`
- [x] **上下文切换完成交接函数 `mr_sched_switch_context()`**（供 `PendSV` 或 Host 仿真桩在切栈点调用）：
  - 可选校验切出任务的栈底 `0xDEADBEEFCAFEBABE` 哨兵
  - 处理旧任务状态：若为 `DYING`（自删），在栈已切离的时间点清零 `old->magic = 0` 并置 `TERMINATED`；若仍为 `RUNNING` 则回退为 `READY`（保留剩余 `slice_rem` 防饥饿）
  - 完成交接 `g_mr_curr_tcb = g_mr_next_tcb` 并将新任务状态置为 `RUNNING`
- [x] **`mr_task_init()` 五道防线实现**：
  1. 拦截 ISR 上下文调用（返 `MR_ERR_ISR_CTX`）与内核未初始化状态（返 `MR_ERR_STATE`）
  2. 校验基础参数（空指针、用户优先级必须 `<= 30`，越界返 `MR_ERR_INVAL`；`time_slice == 0` 时回退默认时间片宏）
  3. 活任务/DYING 防覆盖：`magic == MR_TASK_MAGIC_ALIVE` 时核对 `curr_tcb` 或 `g_mr_all_tasks`，真活任务/DYING 返 `MR_ERR_BUSY`，脏内存随机撞车安全放行
  4. 严格对齐与容量校验：`stack_buf` 首地址或 `stack_bytes` 非 8 字节对齐返 `MR_ERR_ALIGN`；小于 `MR_PORT_MIN_STACK_BYTES` 返 `MR_ERR_SIZE`
  5. 写栈底魔数哨兵、调用 `mr_port_stack_init()`、挂入 `g_mr_all_tasks` 与 `g_mr_readyq`，若内核已运行且优先级更高则立即触发抢占
- [x] **`mr_task_delete()`（专职他删）实现**：
  - 拦截 ISR 调用（`MR_ERR_ISR_CTX`）、空指针或禁删 `&s_idle_tcb`（`MR_ERR_INVAL`）、目标未存活或处于 `DYING`（`MR_ERR_STATE`）
  - 拦截传入 `curr` 自身或正持有互斥量的任务（返 `MR_ERR_BUSY`，物理杜绝调用方在自身运行栈上误调 `free`）
  - 摘除 `sched_node` / `timer_node` / `all_node`，清零 `magic = 0`、置 `TERMINATED`
- [x] **`mr_task_exit()` 与退出跳板实现（专职自删）**：
  - 拦截 ISR / 未运行 / `Idle` / `sched_lock > 0` / 重复自删（`MR_PANIC_INTERNAL`），拦截持锁自删（`MR_PANIC_EXIT_WITH_MUTEX`）
  - 摘除就绪表与 `g_mr_all_tasks` 节点，状态置为 `DYING`（保留 `magic` 直至切栈完成），触发 `mr_sched_reschedule()` 并接通 `mr_task_exit_trampoline()`
- [x] **`mr_task_yield()` 实现**：
  - 拦截 ISR 调用（`MR_ERR_ISR_CTX`）与未运行/调度锁锁定态（`MR_ERR_STATE`）；重置 `slice_rem`、同级就绪链左旋 `mr_readyq_rotate` 并重调度

### 2.5 宿主机仿真移植层与双目标编译适配（`port/host_test/` & `port/cortex_m4/`）
- [x] 编写 `port/host_test/mr_port_host.c`（及测试辅助控制头 `mr_port_host.h`）：支持模拟中断掩码保存恢复、模拟进出 ISR 上下文、支持**即时切换**与**延迟 PendSV（模拟多次抢占合并）**两种测试驱动模式
- [x] 编写 `port/cortex_m4/mr_port_cm4_stub.c` 最小编译占位桩（Step 3 替换为真实 `BASEPRI` 与汇编），确保 Step 2 阶段 `.\build.ps1 -Target all` 双目标继续 100% 零警告构建通过

### 2.6 Step 2 单元测试与原理笔记沉淀
- [x] 在 `MR_CFG_CHECK_LEVEL >= 2` 下实现初版 `mr_debug_verify_invariants()`（覆盖调度与生命周期不变式 `I1 ~ I5`，并建独立 `minirtos_audit` 静态库靶点验证，不影响默认 `Level 1`）
- [x] 编写并跑通分步单测套件 `test_s2a_core_locks`（72）、`test_s2b_sched_idle`（75）、`test_s2c_task_init_del`（89）、`test_s2c_task_exit`（70）、`test_s2c_lifecycle_full`（76），覆盖全部 8 类剧本及 `I1/I3/I4/I5` 故障注入
- [x] 绘制 Step 2 系列高清 PNG 原理图（`s2a_*`、`s2b_*`、`s2c_*`）存入 `doc/images/` 并同步更新 [notes.md](notes.md)（第三~六篇）

---

## 四、 第一版后续待办概要（Step 3 ~ Step 7，进入对应阶段前再展开细项）

- **Step 3（Cortex-M4 硬件移植与独立 `.S` 汇编）**：
  - [x] 实现 64B 初始伪栈帧 `mr_port_stack_init`（高 32B：`xPSR=0x01000000`、`PC=entry`、`LR=exit_trampoline`、`R0=arg`；低 32B：`R4~R11`）
  - [x] 实现硬临界区 `BASEPRI` 屏蔽（`basepri_max` + `MR_CFG_BASEPRI_MASK` + `isb`）与 `IPSR` 上下文检测；线程态 `PENDSVSET` 触发配 `dsb + isb`
  - [x] 启动前强制写 `SHPR2/SHPR3` 将 `SVCall=0`、`PendSV`/`SysTick` 设为 `0xFF` 最低优；在独立 `mr_port_asm.S` 实现 `SVC_Handler`（`VTOR` 复位 `MSP`、`CONTROL=0x02` 切 `PSP` 并清 `FPCA=0` + `isb`、显式加载 `first_tcb->exc_return` 返回）
  - [x] 在 `mr_port_asm.S` 实现 `PendSV_Handler`（入口锁 `BASEPRI` 原子事务、`DYING` 自删跳过压栈并在切离 `PSP` 后由 `mr_sched_switch_context` 清 `magic`、预埋并验证 `#if MR_CFG_ENABLE_FPU` 的 6 条 `S16~S31` 惰性接力指令槽位）
- **Step 4（解耦时基与延时闭环）**：
  - [x] 公开 `mr_tick_isr(void)`（解耦 `SysTick_Handler` 方便与 `HAL_IncTick` / `TIMx` / `LPTIM` 共存，未 `RUNNING` 前安全早退）、`mr_tick_get(void)` 及 `MR_MS_TO_TICKS_AT_LEAST(ms)` 保底换算宏
  - [x] 实现内部可复用 `tick_wake_expired(now)`（兼容未来 `mr_tick_advance(delta)` / Tickless Idle）、时间片防饥饿递减轮转与 `mr_task_delay()`（拦 ISR / `sched_lock > 0` / `Idle` / 超半空间）
  - [x] 增强 `mr_debug_verify_invariants()` 支持 `I7`，完成 `test_s4_tick_delay`（156 断言含 `0xFFFFFFF0 -> 0x00000010` 跨零回绕、高优抢占保 `slice_rem` 与故障注入）
- **Step 5（等待队列、信号量与双向阻塞/紧急插队消息队列，合并 Mailbox 进 `mr_mq`）**：
  - [x] **Step 5-A**：实现统一等待底座 `src/mr_waitq.c`（`prepare_block` / `block_current` / `wake_one`）、补齐 `mr_api.h` 声明与 `mr_sem.c`/`mr_mq.c` 骨架，跑通 `test_s5a_waitq`（68 断言）
  - [x] **Step 5-B**：实现计数/二值信号量 `src/mr_sem.c`（魔数防重 `init`、保守 `deinit`、令牌直交防偷票、线程/`*_from_isr` 拆分），跑通 `test_s5b_sem`（97 断言）并绘制四类队列全景图
  - [x] **Step 5-C**：实现定长环形缓冲消息队列 `src/mr_mq.c`（兼任 `msg_size = sizeof(void *)` 零拷贝 Mailbox；配 `recv_waitq` + `send_waitq` 双向阻塞直拷、`head-1` `O(1)` `send_urgent` + `MR_TF_MQ_URGENT` 保序、`mr_debug_verify_mq` `I10` 环形队列审计）与 `test_s5c_mq`（159 断言）
- **Step 6（非递归互斥量与优先级继承）**：
  - [ ] 实现统一优先级更新原语 `mr_task_update_eff_prio()`（含阻塞在 `mr_waitq` 中任务的动态摘链重排；一期不开放外部 `mr_task_prio_set`）
  - [ ] 实现 `mr_mutex` 优先级继承（上限 8 层链式传递、持多锁逐级回退、等待者超时/被他删动态降权）与反转对抗单测
- **Step 7（综合压测与手册定稿）**：
  - [ ] 完成 Cortex-M4 高频中断流水线 + 锁对抗 + 全寄存器自检压测 Demo（百万次切换零失误）并编写 `manual.md` / `porting.md`

---

## 五、 远期演进池（Phase 2 & Phase 3 Backlog）

- [ ] **Phase 2 原语扩展**：事件标志组（`mr_event`）、软件定时器（`mr_timer`）、轻量任务通知
- [ ] **Phase 2 硬件与可观测性**：Cortex-M4F FPU 惰性压栈（激活 TCB `exc_return` 锚点）、全任务栈高水位扫描、CPU 占用率统计、Trace 钩子
- [ ] **Phase 3 生态联动**：编写 `glue/minibuf/mb_port_minirtos.c`，跑通 `minirtos + minibuf` 零拷贝收发包协议栈 Demo
