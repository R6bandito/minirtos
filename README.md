# minirtos

面向 ARM Cortex-M（首版目标 **Cortex-M4**）的生产级小型静态实时操作系统内核。

工程遵循 **严格 C99、零内核分配器（纯借用调用方存储）、全路径 `O(1)` 就绪位图调度、显式错误码契约、宿主机测试先行、文档当手册写** 的设计原则。可完全独立使用，亦可在协议栈场景下通过薄临界区适配层与零拷贝缓冲库 `minibuf` 协同工作。

---

## 核心特性与资源指标

- **零分配器借用内存模型**：不依赖 `malloc`，无隐藏内存池碎片；支持运行期动态创建与销毁任务（`Magic + 存活链` 防脏内存误杀与活任务覆盖；他删同步即还，自删经 `PendSV` 切离 `PSP` 后当场归还，无需 Idle 任务回收）。
- **确定性调度**：固定 32 级优先级（`0` 最高，`31` 内置 Idle 独占），`RBIT + CLZ` 单周期位图寻优 + 同优先级时间片轮转；`BASEPRI` 硬临界区与不关中断的 `sched_lock` 两级并发保护。
- **防回绕时基**：32 位系统 Tick 配合模 `2^32` 二补数半空间有序延时链，`SysTick` 表头 `O(1)` 只读检查，无缝跨越 `0xFFFFFFFF -> 0` 溢出边界。
- **完备 IPC 原语**：计数/二值信号量、带优先级继承的非递归互斥量（支持有界链式提权、阻塞队列动态重排、单任务持多锁逐级回退、超时/他删动态降权）、定长环形消息队列（读写双向阻塞背压 + `send_urgent` `O(1)` 队头紧急插队）。
- **极小静态 RAM 足迹（Cortex-M4 32 位 EABI，编译期静态断言锁死）**：
  - **内核全局固定 `.bss` 底噪**：**`652 Bytes`**（含 260B 就绪表、92B Idle TCB 与默认 256B Idle 栈）
  - **控制块尺寸（零填充空洞）**：`mr_task_t` **92 B** ｜ `mr_sem_t` **20 B** ｜ `mr_mutex_t` **24 B** ｜ `mr_mq_t` **36 B**

---

## 目录结构

| 路径 | 说明 |
|---|---|
| `include/` | 公开头文件契约（`minirtos.h`、`mr_config.h`、`mr_err.h`、`mr_types.h`、`mr_api.h`） |
| `src/` | 100% 标准 C99 内核核心层（零内联汇编、零芯片寄存器头文件） |
| `port/` | 窄接口移植层契约 `mr_port.h`、`cortex_m4/` 硬件汇编移植与 `host_test/` 宿主机仿真桩 |
| `tests/` | `host/` PC 宿主机确定性单元与不变式审计测试套件、`target_cm4/` 板级高压自检 Demo |
| [doc/framework.md](doc/framework.md) | 整体架构分层、设计边界与分阶段演进指导框架 |
| [doc/manual.md](doc/manual.md) | **编码宪法与 API 契约手册**（RAM 预算公式、十大全局不变式、上下文矩阵与全量原型） |
| [doc/notes.md](doc/notes.md) | 核心机制、硬件原理与开发学习图解笔记（全高清 PNG 配图） |
| [doc/todo.md](doc/todo.md) | 细粒度分步开发任务拆解与进度看板 |

---

## 构建与测试

工程基于 **CMake + Ninja**，提供 PowerShell 一键双目标构建与测试脚本 `build.ps1`：

```powershell
# 1. 构建并运行 PC 宿主机单元测试套件（MinGW GCC C99 严格警告模式）
.\build.ps1

# 2. 交叉编译 ARM Cortex-M4 核心静态库 libminirtos.a（arm-none-eabi-gcc 软浮点）
.\build.ps1 -Target cm4

# 3. 一次性执行宿主机单测 + Cortex-M4 交叉编译双重验证
.\build.ps1 -Target all
```
