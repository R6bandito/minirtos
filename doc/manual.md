# minirtos 第一版技术规格与 API 契约手册（Manual v0.1）

本手册是 `minirtos` 第一版（Phase 1）的**编码宪法与调用契约标准**。所有内核实现、移植层封装与单元测试断言均以本手册定义的字节尺寸、全局数学不变式、上下文许可矩阵与返回值集合为准。

---

## 1. 静态内存模型与 RAM 预算账本

### 1.1 所有权宪法（Zero-Allocator Ownership Rule）

1. **内核零动态分配**：`minirtos` 不持有堆、不调用 `malloc/free`，首版不内置通用 `mempool`。
2. **借用与归还闭环**：
   - 调用方负责为 `mr_task_t`、任务栈数组、`mr_sem_t`、`mr_mutex_t`、`mr_mq_t` 及消息环形槽位数组提供存储（来源可为静态 `.bss`/`.ccmram`、外部堆或片外 SDRAM）。
   - 调用 `mr_*_init()` 成功后，存储处于**内核借用态**，存活期内调用方严禁释放、移动或直接改写结构体字段。
   - **任务内存归还时刻**：`mr_task_delete(other)` 返回 `MR_OK` 瞬间即归还；任务自删 `mr_task_exit()` 或入口函数 `return` 在下一次 `PendSV` 切走硬件 `PSP` 并清零 `magic`（状态变为 `MR_TASK_STATE_TERMINATED`）后归还。
   - **IPC 对象内存归还时刻**：`mr_sem_deinit` / `mr_mutex_deinit` / `mr_mq_deinit` 返回 `MR_OK` 瞬间归还（若有等待任务或锁未释放则拒绝销毁并返回 `MR_ERR_BUSY`）。

### 1.2 控制块精确字节尺寸（Cortex-M4 32 位 EABI，零填充空洞）

![IPC 三大控制块零空洞字节布局、内核 652B 静态 RAM 账本与不变式审计分级](images/arch_ipc_layout_ram.png)

| 内核对象 / 结构 | C 类型名 | Cortex-M4 大小 | 关键对齐与布局硬契约 |
|---|---|---|---|
| 侵入式双向链表节点 | `mr_list_node_t` | **8 B** | `prev` + `next`；游离态必为自环（`next == self`） |
| 统一阻塞等待队列头 | `mr_waitq_t` | **8 B** | 按 `eff_prio` 严格升序排队，同优先级保持 FIFO |
| 32 级全局就绪队列 | `mr_ready_queue_t` | **260 B** | `4B` 位图 + `32 × 8B` 循环双链表头 |
| 任务控制块 (TCB) | `mr_task_t` | **92 B** | `[0x00] void *sp` 锁死偏移 0；`[0x04] exc_return` 预留 FPU 锚点 |
| 信号量控制块 | `mr_sem_t` | **20 B** | `magic(4) + count(4) + max_count(4) + waitq(8)` |
| 互斥量控制块 | `mr_mutex_t` | **24 B** | `magic(4) + owner*(4) + waitq(8) + held_node(8)` |
| 消息队列控制块 | `mr_mq_t` | **36 B** | `magic(4) + buf*(4) + msg_size(4) + 4×uint16(8) + 2×waitq(16)` |

### 1.3 内核固定 `.bss` 底噪与全工程 RAM 精确预算公式

在默认配置（`MR_CFG_IDLE_STACK_BYTES = 256`）下，`minirtos` 内核自身的全局固定 `.bss` 开销恒为 **652 Bytes（约 0.64 KB）**：

| 内核内部静态实例 | 用途 | 静态字节数 |
|---|---|---|
| `g_mr_readyq` | 32 级位图 + 32 条双向循环就绪表头 | `260 B` |
| `s_idle_stack` | 内置独占 `31` 级 Idle 任务的 8B 对齐栈（可通过宏配置大小与段属性） | `256 B` |
| `s_idle_tcb` | 内置 Idle 任务控制块 | `92 B` |
| `g_mr_tick_list` + `g_mr_all_tasks` | 全局绝对时刻延时链表头 (`8B`) + 全局存活任务注册链表头 (`8B`) | `16 B` |
| 内核标量控制字 | `curr_tcb`(4) + `next_tcb`(4) + `tick`(4) + `sched_lock_nest`(4) + `panic_hook`(4) + `idle_hook`(4) + `state/flags`(4) | `28 B` |
| **内核固定底噪合计** | **不随业务任务与同步对象数量增长的常数开销** | **`652 B`** |

**全工程 RTOS 相关静态总 RAM 预算公式**：

```text
Total_RTOS_RAM (Bytes) = 652
                       + 92 × N_task  + Σ(ALIGN8(Task_Stack_Bytes_i))
                       + 20 × N_sem
                       + 24 × N_mutex
                       + 36 × N_mq    + Σ(MQ_MsgSize_j × MQ_Capacity_j)
```

---

## 2. 十大全局数学不变式与诊断检查分级

### 2.1 三级检查编译开关（`MR_CFG_CHECK_LEVEL`）

- **`0`（极速发布态）**：保留全部公开 API 的参数、对齐、上下文及错误码返回检查；关闭切栈栈底哨兵比对与不变式图扫描。
- **`1`（默认生产态）**：开启上下文切换时 `O(1)` 栈底 8B 哨兵（`0xDEADBEEFCAFEBABE`）校验及持锁自删拦截，违约即刻转入 `mr_panic_hook`。
- **`2`（测试审计态）**：编译并启用 `mr_debug_verify_invariants()`，供宿主机与板级单元测试在每次状态变迁后对下列 10 条全局不变式做全图扫描。

### 2.2 内核十大全局不变式（`I1 ~ I10`）

| 编号 | 不变式名称 | 严格判定条件（任何时刻在硬临界区外必须成立） |
|---|---|---|
| **I1** | **位图与就绪链双向等价** | 对任意优先级 `p ∈ [0, 31]`，`(readyq.bitmap & (1u << p)) != 0` 当且仅当 `readyq.lists[p]` 非空；且该链上所有任务均满足 `eff_prio == p` 且 `state ∈ {READY, RUNNING}`。 |
| **I2** | **Idle 永久兜底非空** | 内核完成 `mr_kernel_init()` 后，`s_idle_tcb` 独占 `p = 31`、状态恒为 `READY` 或 `RUNNING`、`timer_node` 恒不挂载，`readyq.bitmap` Bit 31 恒为 `1`（故 `bitmap != 0` 恒成立）。 |
| **I3** | **单点运行唯一性** | 内核处于 `RUNNING` 态时，`g_mr_curr_tcb != NULL`；除 `DYING` 切栈过渡窗口外，`g_mr_curr_tcb->state == RUNNING`，且 `g_mr_all_tasks` 中无任何其他任务处于 `RUNNING`。 |
| **I4** | **任务状态与节点正交** | `READY/RUNNING` 任务的 `sched_node` 必在就绪表、`timer_node` 必自环游离、`wait_obj == NULL`；`BLOCKED` 任务的 `sched_node` 必不在就绪表，且至少挂载于某 `mr_waitq` 或 `g_mr_tick_list`；`TERMINATED` 任务 `magic == 0` 且 4 颗节点全自环。 |
| **I5** | **存活注册链与哨兵完备** | 凡在 `g_mr_all_tasks` 链上的任务必满足 `magic == MR_TASK_MAGIC_ALIVE`、`state ∈ {READY, RUNNING, BLOCKED}` 且 `stack_base[0] == MR_STACK_CANARY_MAGIC`。 |
| **I6** | **等待队列优先级单调性** | 任一已初始化同步对象的 `mr_waitq_t` 从头至尾，相邻等待任务恒满足 `prev->eff_prio <= next->eff_prio`。 |
| **I7** | **延时队列半空间单调性** | `g_mr_tick_list` 从头至尾，相邻睡眠任务恒满足 `!mr_tick_before(next->wake_tick, prev->wake_tick)`。 |
| **I8** | **优先级继承精确等式** | 任一存活任务 `T` 恒满足 `T->eff_prio <= T->base_prio`，且 `T->eff_prio` 精确等于 `T->base_prio` 与其 `held_mutex_list` 中所有互斥量 `waitq` 队首最高等待优先级的最小值（未持锁时必有 `eff_prio == base_prio`）。 |
| **I9** | **互斥量所有权双向闭环** | 对任一已初始化 `mr_mutex_t M`，`M->owner == T (T != NULL)` 当且仅当 `M->held_node` 挂载于 `T->held_mutex_list`；锁等待有向图无环且链深不超过 `MR_CFG_PI_MAX_CHAIN_DEPTH`。 |
| **I10** | **消息队列环形计数守恒** | 对任一已初始化 `mr_mq_t`（含发生过 `send_urgent` 队首逆退），恒有 `0 <= count <= capacity` 且 `(head + count) % capacity == tail`；当 `count > 0` 时 `recv_waitq` 必空，当 `count < capacity` 时 `send_waitq` 必空。 |

---

## 3. 错误码字典与致命故障分流契约

### 3.1 同步返回错误码（`mr_err_t`）

| 枚举值 | 数值 | 精确语义与触发场景 |
|---|---|---|
| `MR_OK` | `0` | 操作成功完成 |
| `MR_ERR_INVAL` | `1` | 空指针、优先级越界（如用户任务传 `>= 31`）、`max_count == 0`、超时值超过 `MR_TICK_MAX_DELAY (0x7FFFFFFF)` 且非 `MR_WAIT_FOREVER`、或企图删除 `Idle` 任务 |
| `MR_ERR_ALIGN` | `2` | 任务栈首地址或字节数未满足 8 字节对齐要求 |
| `MR_ERR_SIZE` | `3` | 任务栈小于 `MR_PORT_MIN_STACK_BYTES`、或队列 `msg_size == 0` / `capacity == 0` |
| `MR_ERR_BUSY` | `4` | 企图 `init` 覆盖存活任务/已初始化 IPC 对象、企图 `delete` 当前运行自身或持锁任务、或企图 `deinit` 仍有等待者/未解锁的 IPC 对象 |
| `MR_ERR_STATE` | `5` | 内核未初始化、操作未初始化/已销毁对象、**或在 `mr_sched_lock` 锁定期间调用任何可能阻塞的 API** |
| `MR_ERR_TIMEOUT` | `6` | 有限超时阻塞等待在资源就绪前到期 |
| `MR_ERR_WOULD_BLOCK` | `7` | 传入 `MR_NO_WAIT (0)` 非阻塞获取互斥量时锁已被其他任务持有 |
| `MR_ERR_FULL` | `8` | 信号量计数值已达 `max_count` 上限，或非阻塞/ISR 发送消息时队列已满 |
| `MR_ERR_EMPTY` | `9` | 传入 `MR_NO_WAIT` 非阻塞获取信号量或接收消息时无可用资源 |
| `MR_ERR_DEADLOCK` | `10` | 互斥量当前持有者企图对同一把非递归互斥量再次加锁 |
| `MR_ERR_NOT_OWNER` | `11` | 非当前持有者任务企图调用 `mr_mutex_unlock()` |
| `MR_ERR_ISR_CTX` | `12` | 在 ISR 中调用线程专用 API，或在线程态中调用 `*_from_isr()` 专用 API |

### 3.2 异步/无返回值致命故障码（`mr_panic_reason_t` -> `mr_panic_hook_t`）

| 故障枚举 | 触发位置 | 默认行为（未注册用户钩子时） |
|---|---|---|
| `MR_PANIC_STACK_OVERFLOW` | 上下文切换检出 `stack_base[0] != 0xDEADBEEFCAFEBABE` | 屏蔽受管中断，死循环原地停机保留故障调用栈供调试器检视 |
| `MR_PANIC_EXIT_WITH_MUTEX` | 任务调 `mr_task_exit()` 或函数 `return` 时 `held_mutex_list` 非空 | 同上 |
| `MR_PANIC_INVARIANT` | `MR_CFG_CHECK_LEVEL >= 2` 下不变式审计失败 | 同上（宿主机测试下断言报错退出） |
| `MR_PANIC_INTERNAL` | 不可恢复的内核内部状态异常 | 同上 |

---

## 4. 执行上下文许可矩阵

系统中存在 5 类运行上下文，各 API 的调用合法性严格遵循下表（违规调用绝不静默放行）：

| API 类别 | 启动前 (`INITED`) | 正常线程态 (`RUNNING`) | 锁调度态 (`sched_lock > 0`) | 受管 ISR (`prio >= MAX_SYSCALL`) | 超特权非受管 ISR (`prio < MAX_SYSCALL`) |
|---|---|---|---|---|---|
| `mr_irq_save / restore` | 允许 | 允许 | 允许 | 允许 | **严禁调用** |
| `mr_*_init`（任务 / IPC 创建） | **允许** | **允许** | 允许（不触发切换，延后补发） | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| `mr_task_delete` / `mr_*_deinit` | 允许 | 允许 | 允许（延后补发切换） | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| `mr_sched_lock / unlock` | 拒绝 (`MR_ERR_STATE`) | **允许** | **允许（嵌套）** | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| `mr_task_yield` | 拒绝 (`MR_ERR_STATE`) | **允许** | 拒绝 (`MR_ERR_STATE`) | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| `mr_task_delay(ticks > 0)` | 拒绝 (`MR_ERR_STATE`) | **允许** | **拒绝 (`MR_ERR_STATE`)** | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| IPC 线程接口 (`timeout == 0`) | 拒绝 (`MR_ERR_STATE`) | **允许** | **允许（非阻塞快路径）** | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| IPC 线程接口 (`timeout > 0`) | 拒绝 (`MR_ERR_STATE`) | **允许** | **拒绝 (`MR_ERR_STATE`)** | 拒绝 (`MR_ERR_ISR_CTX`) | **严禁调用** |
| `mr_*_from_isr` / `mr_tick_isr` | `tick_isr` 安全早退 | 拒绝 (`MR_ERR_ISR_CTX`) | 拒绝 (`MR_ERR_ISR_CTX`) | **允许（唯一合法入口）** | **严禁调用** |

> **Idle Hook 补充铁律**：运行在 `Idle` 任务（优先级 `31`）内的 `mr_idle_hook_t` 虽属线程态，但**严禁调用任何会导致 `Idle` 阻塞的接口**，否则 `ready_bitmap` 将归零。

---

## 5. 公开 API 原型与契约详表（`include/mr_api.h`）

### 5.1 内核生命周期与系统钩子

```c
mr_err_t          mr_kernel_init(void);
mr_err_t          mr_kernel_start(void);
mr_kernel_state_t mr_kernel_get_state(void);

void              mr_panic_hook_set(mr_panic_hook_t hook);
void              mr_idle_hook_set(mr_idle_hook_t hook);
```

- `mr_kernel_init`：重置全局队列并自动初始化内置 `31` 级 `Idle` 任务。若内核已处于 `RUNNING` 态返回 `MR_ERR_STATE`；若在 ISR 中调用返回 `MR_ERR_ISR_CTX`。
- `mr_kernel_start`：选出当前最高优先级就绪任务并通过移植层启动调度；正常情况下永不返回。未先调 `mr_kernel_init` 返回 `MR_ERR_STATE`；ISR 调用返回 `MR_ERR_ISR_CTX`。

### 5.2 两级并发保护

```c
mr_irq_state_t    mr_irq_save(void);
void              mr_irq_restore(mr_irq_state_t state);
bool              mr_in_isr(void);

mr_err_t          mr_sched_lock(void);
mr_err_t          mr_sched_unlock(void);
```

- `mr_irq_save / restore`：局部变量保存/恢复受管中断屏蔽状态（Cortex-M4 读写 `BASEPRI`），线程与受管 ISR 通用，支持任意层嵌套。
- `mr_sched_lock / unlock`：仅冻结任务抢占切换，不屏蔽中断。可能返回：`MR_OK`、`MR_ERR_ISR_CTX`、`MR_ERR_STATE`（内核未运行或 `unlock` 多于 `lock` 下溢）。最外层 `unlock` 归零时自动补发期间挂起的最高优切换。

### 5.3 任务管理与栈安全诊断

```c
mr_err_t          mr_task_init(mr_task_t       *task,
                               const char      *name,
                               mr_task_fn_t     entry,
                               void            *arg,
                               uint8_t          prio,
                               mr_stack_elem_t *stack_buf,
                               size_t           stack_bytes,
                               uint32_t         time_slice);

mr_err_t          mr_task_delete(mr_task_t *task);
void              mr_task_exit(void);
mr_err_t          mr_task_yield(void);

mr_task_t        *mr_task_self(void);
mr_task_state_t   mr_task_get_state(const mr_task_t *task);
mr_err_t          mr_task_check_stack_canary(const mr_task_t *task);
```

- `mr_task_init`：
  - `prio` 合法范围为 `0 .. 30`（`31` 由 `Idle` 独占）；`time_slice == 0` 时自动采用 `MR_CFG_DEFAULT_TIME_SLICE`；`name == NULL` 时默认赋 `"noname"`。
  - 返回码集合：`MR_OK`、`MR_ERR_ISR_CTX`、`MR_ERR_STATE`（内核未 `init`）、`MR_ERR_INVAL`、`MR_ERR_ALIGN`（`stack_buf` 首地址或 `stack_bytes` 非 8 字节倍数）、`MR_ERR_SIZE`（小于 `MR_PORT_MIN_STACK_BYTES`）、`MR_ERR_BUSY`（`task` 已是存活任务或正处于 `DYING` 过渡态）。
- `mr_task_delete`（专职他删）：
  - 同步摘链并清零 `magic`，返回 `MR_OK` 瞬间内存归还调用方；若目标正阻塞等待互斥量则联动回退锁持有者优先级。
  - 返回码集合：`MR_OK`、`MR_ERR_ISR_CTX`、`MR_ERR_INVAL`（空指针或禁删 `Idle`）、`MR_ERR_STATE`（目标未存活或正处于 `DYING`）、`MR_ERR_BUSY`（企图删当前运行自身 `curr` 或目标正持有互斥量）。
- `mr_task_exit`（专职自删）：将当前任务置为 `DYING` 并触发切换（入口函数直接 `return` 亦自动跳入此路径）；若持有未释放互斥量则触发 `MR_PANIC_EXIT_WITH_MUTEX`。
- `mr_task_check_stack_canary`：检查目标任务栈底哨兵是否完好，完好返回 `MR_OK`，被踩返回 `MR_ERR_STATE`，空指针/未存活返回 `MR_ERR_INVAL`。

### 5.4 系统时基与延时

```c
void              mr_tick_isr(void);
mr_tick_t         mr_tick_get(void);
mr_err_t          mr_task_delay(mr_tick_t ticks);
```

- `mr_tick_isr`：供板级 `SysTick_Handler` 调用（支持与 `HAL_IncTick()` 共存）；内核进入 `RUNNING` 前调用将安全无操作早退。
- `mr_task_delay`：`ticks == 0` 等价于 `mr_task_yield()`；有限延时要求 `1 <= ticks <= MR_TICK_MAX_DELAY (0x7FFFFFFF)`（传 `MR_WAIT_FOREVER` 或超限值返回 `MR_ERR_INVAL`）。锁调度器期间调用返回 `MR_ERR_STATE`；ISR 调用返回 `MR_ERR_ISR_CTX`。硬件保底延时推荐配合 `MR_MS_TO_TICKS_AT_LEAST(ms)` 使用。

### 5.5 计数 / 二值信号量（`mr_sem_t`）

```c
mr_err_t          mr_sem_init(mr_sem_t *sem, uint32_t init_count, uint32_t max_count);
mr_err_t          mr_sem_deinit(mr_sem_t *sem);
mr_err_t          mr_sem_take(mr_sem_t *sem, mr_tick_t timeout);
mr_err_t          mr_sem_give(mr_sem_t *sem);
mr_err_t          mr_sem_give_from_isr(mr_sem_t *sem);
mr_err_t          mr_sem_get_count(const mr_sem_t *sem, uint32_t *out_count);
```

- `mr_sem_init`：`max_count >= 1` 且 `init_count <= max_count`（二值信号量传 `max_count = 1`）。已初始化未 `deinit` 的对象重复 `init` 返回 `MR_ERR_BUSY`。
- `mr_sem_deinit`：`waitq` 非空时拒绝销毁并返回 `MR_ERR_BUSY`。
- `mr_sem_take`：返回码集合 `MR_OK`、`MR_ERR_EMPTY`（`timeout == MR_NO_WAIT` 且计数为 0）、`MR_ERR_TIMEOUT`、`MR_ERR_INVAL`、`MR_ERR_STATE`（对象未初始化，或 `timeout > 0` 时处于 `sched_lock` 锁定态）、`MR_ERR_ISR_CTX`。
- `mr_sem_give / give_from_isr`：若有等待任务则唤醒 `waitq` 队首最高优任务；否则递增计数，若已达 `max_count` 返回 `MR_ERR_FULL`。

### 5.6 非递归优先级继承互斥量（`mr_mutex_t`）

```c
mr_err_t          mr_mutex_init(mr_mutex_t *mutex);
mr_err_t          mr_mutex_deinit(mr_mutex_t *mutex);
mr_err_t          mr_mutex_lock(mr_mutex_t *mutex, mr_tick_t timeout);
mr_err_t          mr_mutex_unlock(mr_mutex_t *mutex);
```

- 全部接口**严禁在 ISR 中调用**（一律返回 `MR_ERR_ISR_CTX`）。
- `mr_mutex_deinit`：锁仍被持有或 `waitq` 非空时返回 `MR_ERR_BUSY`。
- `mr_mutex_lock`：
  - 若当前调用者已是 `owner`，立即返回 `MR_ERR_DEADLOCK`；
  - 若已被其他任务持有且 `timeout == MR_NO_WAIT`，返回 `MR_ERR_WOULD_BLOCK`；
  - 若阻塞等待，自动触发沿 `wait_obj -> owner` 链（最大深度 `MR_CFG_PI_MAX_CHAIN_DEPTH`）的优先级提权与阻塞队列动态重排；若超时返回 `MR_ERR_TIMEOUT` 并联动回退持有者继承优先级。
- `mr_mutex_unlock`：调用者非 `owner` 返回 `MR_ERR_NOT_OWNER`；解锁后根据剩余 `held_mutex_list` 精确回退自身 `eff_prio`，并将锁直接移交 `waitq` 队首最高优等待者。

### 5.7 定长环形消息队列（`mr_mq_t`，含双向阻塞与紧急插队）

```c
mr_err_t          mr_mq_init(mr_mq_t    *mq,
                             void       *msg_buf,
                             uint32_t    msg_size,
                             uint16_t    capacity);
mr_err_t          mr_mq_deinit(mr_mq_t *mq);

mr_err_t          mr_mq_send(mr_mq_t *mq, const void *msg, mr_tick_t timeout);
mr_err_t          mr_mq_send_urgent(mr_mq_t *mq, const void *msg, mr_tick_t timeout);
mr_err_t          mr_mq_recv(mr_mq_t *mq, void *out_msg, mr_tick_t timeout);

mr_err_t          mr_mq_send_from_isr(mr_mq_t *mq, const void *msg);
mr_err_t          mr_mq_send_urgent_from_isr(mr_mq_t *mq, const void *msg);
mr_err_t          mr_mq_recv_from_isr(mr_mq_t *mq, void *out_msg);
mr_err_t          mr_mq_get_count(const mr_mq_t *mq, uint16_t *out_count);
```

- `mr_mq_init`：`msg_size >= 1` 且 `capacity >= 1`，否则返回 `MR_ERR_SIZE`。
- `mr_mq_deinit`：`recv_waitq` 或 `send_waitq` 非空时返回 `MR_ERR_BUSY`（缓存中尚有未读消息但无阻塞任务时允许 `deinit` 丢弃销毁）。
- `mr_mq_send` vs `mr_mq_send_urgent`：
  - 若 `recv_waitq` 非空，两者均零中转直拷进队首消费者 `wait_msg` 并唤醒之；
  - 若缓冲区未满，`send` 追加至 `tail`（FIFO），**`send_urgent` 将 `head` 逆退一格以 `O(1)` 插入队首**；
  - 若缓冲区已满：`timeout == MR_NO_WAIT`（及 `*_from_isr` 版本）立即返回 `MR_ERR_FULL`；线程态 `timeout > 0` 挂入 `send_waitq` 阻塞等待空槽（其中 `send_urgent` 标记 `MR_TF_MQ_URGENT`，空槽腾出唤醒时仍压入 `head - 1` 队首）。
- `mr_mq_recv / recv_from_isr`：队列为空且非阻塞时返回 `MR_ERR_EMPTY`，超时返回 `MR_ERR_TIMEOUT`；读走 1 条消息后若 `send_waitq` 非空，当场搬入队首等待生产者的数据并唤醒该生产者。

### 5.8 测试与深度诊断审计接口

```c
#if (MR_CFG_CHECK_LEVEL >= 2)
mr_err_t          mr_debug_verify_invariants(void);
#endif
```

- 在硬临界区内完整校验第 2.2 节定义的十大全局不变式 `I1 ~ I10`，全部满足返回 `MR_OK`，任一违约返回 `MR_ERR_STATE`（或触发测试断言定位具体失步节点）。
