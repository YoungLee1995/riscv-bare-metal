# riscv-bare-metal

从 QEMU 抽取的 RISC-V 裸机执行引擎，以及可选的 Numen 联合功能仿真连接层。

- 支持 RV32、RV64，以及固定上游版本已有的 CPU 型号、ISA 扩展、特权架构、CSR、PMP、MMU、向量和浮点实现。
- 保留 QEMU TCG 动态翻译、翻译块缓存、SoftMMU、MTTCG、icount、GDB stub 和 RISC-V KVM 后端。
- `bare` 板型直接加载 RISC-V ELF 或 BIN。保留 RAM、复位 ROM、UART、CLINT/ACLINT、PLIC 或 APLIC/IMSIC、HTIF 和退出寄存器。
- 可选 Numen 连接层与 RISC-V 在同一个宿主进程中运行。Numen 模型的所有调用由独立工作线程处理，双方通过共享 FIFO 和 MMIO doorbell 协作。

源码基线为 QEMU `8465b64f4f8c626e28d9a89373e4c9243ccc4be4`（上游版本 11.2.50），RISC-V CPU 和指令实现沿用该版本。项目删除了其它 guest CPU 架构及板型、绝大多数设备、固件镜像和原整机测试构建目标。QEMU 通用运行时中仍保留 CPU、内存、事件循环、监控接口等所依赖的公共实现。

## 1. 构建裸机模拟器

Linux 宿主，建议 64 位 x86_64、AArch64 或 RISC-V。当前实际验证宿主为 AArch64 Linux。

```sh
# Ubuntu / Debian 依赖
sudo apt install build-essential python3 pkg-config ninja-build \
    libglib2.0-dev libfdt-dev zlib1g-dev

./build.sh
```

构建结果为 `build/qemu-system-riscv32` 和 `build/qemu-system-riscv64`。Meson wheel 已随源码提供，构建过程中不需要联网下载 Python 软件包。`BUILD_DIR` 可以指定构建目录，`JOBS` 可以指定编译并行数。修改构建选项后可运行 `./build.sh --reconfigure`。

```sh
# 运行 ELF（入口地址来自 ELF e_entry，PT_LOAD 段加载到物理地址）
./build/qemu-system-riscv64 -M bare -cpu rv64 -m 128M \
    -nographic -monitor none -kernel firmware.elf

# 运行从 RAM 基址开始链接的原始二进制
./build/qemu-system-riscv32 -M bare -nographic -monitor none -kernel firmware.bin

# 列出 CPU 及可用加速后端
./build/qemu-system-riscv64 -cpu help
./build/qemu-system-riscv64 -accel help

# 多 hart、TCG 多线程以及 AIA
./build/qemu-system-riscv64 -M bare,aia=aplic-imsic -cpu max \
    -smp 4 -accel tcg,thread=multi -nographic -monitor none -kernel firmware.elf
```

CPU 型号及扩展组合遵守上游 QEMU 的约束，`-cpu max` 也会遵守其互斥项及默认配置。KVM 仅在具备 RISC-V KVM 的原生 Linux 宿主构建支持，使用 `-accel kvm -cpu host -kernel ...`；入口处于 S-mode，M-mode 裸机程序使用 TCG。AArch64 上已完成 TCG 实测，KVM 未在 RISC-V 物理宿主上实测。

### `bare` 地址图

| 地址 | 功能 |
|---|---|
| `0x00001000` | 复位 ROM，向 ELF 入口跳转，`a0=hartid`、`a1=DTB` |
| `0x00100000` | 退出寄存器。写入 `0x5555` 退出成功，`0x00013333` 退出失败 |
| `0x01000000` | 可选 HTIF（`-M bare,htif=on`，原始 BIN 的 fromhost/tohost） |
| `0x02000000` | CLINT；`aclint=on` 可启用分离的 ACLINT 设备 |
| `0x02f00000` | ACLINT SSWI（相应配置） |
| `0x0c000000` / `0x0d000000` | PLIC 或 M/S APLIC |
| `0x10000000` | 16550 UART，外部中断源 10 |
| `0x10010000` | 可选 Numen MMIO 寄存器 |
| `0x11000000` | 可选 2 MiB Numen 共享 RAM |
| `0x24000000` / `0x28000000` | M/S IMSIC（AIA MSI 配置） |
| `0x80000000` | 默认系统 RAM，`-M bare,ram-base=...` 可更改 |

## 2. Numen 联合仿真

```mermaid
flowchart LR
    A[Runtime 输入] --> B[RISC-V 裸机 firmware]
    B -->|构造并写入 descriptor| C[共享 RAM FIFO]
    B -->|MMIO doorbell| D[Numen 工作线程]
    C --> D
    D --> E[Numen API / 原生 CP ring]
    E --> F[Numen 计算核]
    F --> E
    D -->|结果写回 / head 更新| C
    C --> B
```

QEMU CPU 执行 guest firmware；Numen 通过可选的共享库在同一进程中创建独立工作线程。连接层复用 Numen 的 `NumenApi`，将原生 CP packet 写到 Numen 配置定义的队列尾部，通过 `load_cmdbuf()` 通知 CP，并用 `run_once()` 推进模型。Numen 线程是模型状态的唯一所有者。RISC-V 和 Numen 之间的共享 RAM 是同一宿主内存，Numen 自身的全局内存由其既有模型管理，使用明确的读写命令实现数据交换。

Numen 源码及二进制由使用者已有的 Numen checkout 提供。连接层兼容提供 `load_cmdbuf`、`run_once`、`cp_queue_state`、`load_program` 和 `resolve_queues` 接口的版本。无需修改 Numen 源码。

```sh
# Numen 构建还需要它自己的生成器依赖（按其 README 配置）
sudo apt install cmake clang-format binutils-riscv64-linux-gnu python3-pip
python3 -m pip install openpyxl jinja2

export NUMEN_ROOT=/path/to/numen
make numen
```

`integration/build-bridge.sh` 构建 Numen 的 `numen_core` / `numen_softfloat` 静态库，再生成 `build/libnumen_bridge.so`。已有兼容的 Numen 构建结果可以通过 `NUMEN_BUILD` 指定。联合模式可按需开启，单独运行 RISC-V 不需要 Numen。

运行联合仿真时，Numen 的现有配置通过 `numen-config` 指定。由于 Numen 当前从 CWD 加载 `config/address_map.json`，推荐从 Numen 源码根目录执行，并使用绝对路径：

```sh
cd "$NUMEN_ROOT"
/path/to/riscv-bare-metal/build/qemu-system-riscv64 \
    -M bare,numen-bridge=/path/to/riscv-bare-metal/build/libnumen_bridge.so,numen-config="$NUMEN_ROOT/config/default.json",numen-input=/path/to/input.bin \
    -nographic -monitor none -no-reboot -kernel /path/to/runtime.elf
```

### 共享内存协议

协议定义见 [`integration/numen_queue.h`](integration/numen_queue.h)，guest 示例见 [`integration/guest_gateway.S`](integration/guest_gateway.S)。所有字段为小端序，启动输入可由 Runtime 生成，也可由 guest firmware 自行构造命令。

共享 RAM 布局（相对于 `0x11000000`）如下。

| 偏移 | 内容 |
|---|---|
| `0x0` | 外部输入头：`uint32_t magic`、`uint32_t count` |
| `0x100` | 外部 128 B runtime descriptor 数组 |
| `0x4000` | 64 槽 × 128 B 单生产者、单消费者 FIFO |
| `0x10000` ～ `0x1fffff` | 数据交换区 |

每个 descriptor 包含操作码、Numen queue ID、Numen 地址、共享数据偏移与长度、原生 64 B CP packet 和保留字段。

| 操作码 | 行为 |
|---|---|
| 1 `WRITE` | 从共享数据区写入 Numen global memory |
| 2 `READ` | 从 Numen global memory 读回共享数据区 |
| 3 `SUBMIT` | 向指定的 Numen CP 队列提交一条原生 packet |
| 4 `SYNC` | 推进模型并等待已提交队列和 kernel 退休 |
| 5 `LOAD_PROGRAM` | 上传 Numen 8 字节指令字，按 Numen API 清理代码缓存 |

MMIO 寄存器为 32 位，基址 `0x10010000`。

| 偏移 | R/W | 含义 |
|---|---|---|
| `0x00` | R | ABI 版本 |
| `0x04` | R | 状态位 `READY=1`、`BUSY=2`、`ERROR=4` |
| `0x08` | R | 单调递增消费指针 head（单位为 descriptor，uint32_t 回绕） |
| `0x0c` | R | 已发布生产指针 tail |
| `0x10` | W | doorbell，写入新的 tail |
| `0x14` | R | FIFO 槽位数量 |

Guest 必须保证 `tail-head < 64` 后写空闲槽位，再执行 `fence w,o` 并写 doorbell。Numen 线程消费命令后增加 head；guest 在重用槽位或读取结果之前等待对应 head，并执行 `fence i,r`。`SUBMIT` 的消费完成表示已向 Numen CP 投递，`SYNC` 的完成表示模型已完成相应工作。共享 FIFO 允许多条命令积压，当前是单 guest 生产者、单 Numen 消费者协议。

第一阶段使用启动时加载的 runtime 输入文件打通外部输入链路。`guest_gateway.S` 验证输入类型、将 descriptor 发布到共享 FIFO，并等待/检查结果；CP packet 的实际编码由 Numen 的工具链负责。现有 `npu_runtime_umd_sim` 的全部 C++/CUDA 兼容 API 尚未移植到 RISC-V 裸机运行环境，后续 runtime 可以基于这个 ABI 对接。联合模式当前采用轮询完成状态，支持正常启动与退出，未验证模型快照、联合复位和迁移。

## 3. 验证

```sh
sudo apt install binutils-riscv64-linux-gnu
make test

# 用 Numen 自身汇编器生成 vector_add 内核、编码 CP packet，
# 在真实 Numen 模型中执行；RV32 和 RV64 从共享 RAM 回读结果。
export NUMEN_ROOT=/path/to/numen
make numen-test
```

Standalone 测试覆盖 ELF 非首地址入口、BIN、RV32/RV64、整数/乘法、原子、压缩、浮点、向量、M-mode 异常/定时器中断、S-mode Sv32/Sv39 页表访问、MTTCG 两 hart、APLIC、APLIC/IMSIC 和 HTIF 退出。联合示例运行 70 个 runtime descriptor，包括一次原生 CP kernel launch、同步、Numen 内存读写和 FIFO 回绕，并验证 vector-add 输出为 `110`、`112`、`114`。另验证非法共享数据偏移会触发错误并使 guest 正常退出失败。这是一组实际执行的回归测试，未运行完整 RISC-V 架构一致性测试套件。

## 4. 源码与许可证

QEMU 上游 [qemu/qemu](https://github.com/qemu/qemu) 固定提交见 [UPSTREAM.md](UPSTREAM.md)。本项目遵循 QEMU 各文件的原始许可及版权声明，整体依照 GPL-2.0-or-later 分发新增连接和板型代码。完整许可文本见 `COPYING`、`COPYING.LIB` 和 `LICENSE`。Numen 作为外部依赖，按其自身许可及使用约定使用。
