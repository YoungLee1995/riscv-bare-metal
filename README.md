# riscv-bare-metal

从 QEMU 抽取的 RISC-V 裸机执行引擎，以及可选的 Numen 联合功能仿真连接层。

- 支持 RV32、RV64，以及固定上游版本已有的 CPU 型号、ISA 扩展、特权架构、CSR、PMP、MMU、向量和浮点实现。
- 保留 QEMU TCG 动态翻译、翻译块缓存、SoftMMU、MTTCG、icount、GDB stub 和 RISC-V KVM 后端。
- `bare` 板型直接加载 RISC-V ELF 或 BIN。保留 RAM、复位 ROM、UART、CLINT/ACLINT、PLIC 或 APLIC/IMSIC、HTIF 和退出寄存器。
- Numen 联合模式在一个宿主进程中运行多个独立 RISC-V 固件核和一个 Numen 模型工作线程，通过统一 DDR、指令队列、MMIO 和定向中断交互。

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
| `0x11000000` | 可选 16 MiB Numen DDR 共享窗口 |
| `0x24000000` / `0x28000000` | M/S IMSIC（AIA MSI 配置） |
| `0x80000000` | 默认系统 RAM，`-M bare,ram-base=...` 可更改 |

## 2. RISC-V 与 Numen 固件联合仿真

Numen 作为 Git 子仓库位于 `third_party/numen`，固定到版本
`6db98b0829732af6a813d892bc4290c72d7ea8f6`。

### 构建

在具备团队 Numen 仓库访问权限的环境中执行：

```sh
git submodule update --init --recursive
# 在第 1 节的依赖基础上安装 Numen 构建工具
sudo apt install cmake clang-format binutils-riscv64-linux-gnu python3-pip
python3 -m pip install openpyxl jinja2
make numen
```

`make numen` 构建 RV32、RV64、Numen 核心和
`build/libnumen_bridge.so`。通过 `BUILD_DIR`、`NUMEN_BUILD` 和 `JOBS`
可选择构建目录与并行度。

### 工具链启动

统一入口 [integration/cpu-core-sim](integration/cpu-core-sim)：

| 场景 | RISC-V 核数 | hart 分配 |
|---|---:|---|
| NES | 1 | NES0 |
| Grid | 4 | GM0～GM3 |
| Cluster | 5 或 1 | CM0～CM4，或者指定物理 Cluster |
| Full | 10 | NES0、GM0～GM3、CM0～CM4 |

```sh
# 启动 NES 固件，通过在线接口注入任务
integration/cpu-core-sim --scenario nes --bits 64 \
    --firmware nes.elf --qmp /tmp/nes-sim.sock --paused

# Grid 四个独立固件实例，启动时注入 GM1 的 packet
integration/cpu-core-sim --scenario grid --bits 32 \
    --firmware gm.elf --image ddr.bin --input 1 grid-packets.bin

# 指定 Tiny Cluster 的单核 CM 会话
integration/cpu-core-sim --scenario cluster --cluster-id 4 --bits 32 \
    --firmware cm.elf --image ddr.bin --input 0 cluster-packet.bin

# Full 场景可传入 10 个 --firmware（按照 hart 顺序）
integration/cpu-core-sim --scenario full --bits 64 \
    --firmware nes.elf \
    --firmware gm0.elf --firmware gm1.elf --firmware gm2.elf --firmware gm3.elf \
    --firmware cm0.elf --firmware cm1.elf --firmware cm2.elf \
    --firmware cm3.elf --firmware cm4.elf \
    --image ddr.bin --input 0 nes-packets.bin --output result-ddr.bin
```

上述 ELF 应使用本节的固件集成 ABI 和相应角色入口。每个 hart
可装载独立 ELF/BIN，私有 RAM 的默认地址为 `0x80000000`，容量默认为 4 MiB。
多个 hart 可使用相同链接地址，并各自拥有 PC、GPR、CSR、代码、栈及 BSS。
`--single-thread` 选择单线程 TCG，默认 MTTCG 为每个 RV 核提供执行线程。
`--output` 保存会话结束时的实际 Numen DDR 内容。

### 线程和模型架构

```mermaid
flowchart LR
    T[工具链 QMP/CLI] --> N[NES hart]
    T --> G[GM0～GM3 harts]
    T --> C[CM0～CM4 harts]
    N <--> B[设备总线 MMIO]
    G <--> B
    C <--> B
    B <--> M[Numen 单独工作线程]
    M <--> D[Numen global DDR]
    M --> P[Numen CP ring]
    P --> E[17 CC 实际执行]
    E --> M
    M --> I[定向 PLIC IRQ]
    I --> N
    I --> G
    I --> C
```

所有内存和寄存器访问经总线回调提交给一个模型线程，模型线程直接访问
Numen 原有内存后端并按 `run_once()` 推进硬件模型。普通 DDR 与 RX/TX/CQ
队列都位于同一个 Numen global memory。Numen 执行单元直接访问这份内存。
RV32/RV64 固件通过 `0x11000000 + Numen地址` 查看对应字节，
指令完成通过队列记录和目标 hart 的 PLIC 中断反馈。

详细寄存器、队列协议、在线工具链接口及真实硬件 ABI 待对齐事项见
[固件集成接口说明](integration/README.md)。

### 128 字节多级调度接口（ABI 3）

`--abi 3` 启用 NES / DBC / HWQ → Grid → Cluster → Block 多级任务表及
实际 Numen CC 执行。Grid/Cluster 各支持四个 entry，Block 每 CC 支持两个 entry；
固件通过各级 MMIO 下发控制、槽位状态和 PLIC IRQ 完成逐级调度与回收。

```sh
integration/cpu-core-sim --abi 3 --scenario full --bits 64 \
    --firmware full-scenario.elf --image ddr.bin --input 0 packets128.bin
```

固件需按 hart 角色实现相应调度，可复用同一 ELF 或逐 hart 指定镜像。
实际表基址、已确认位域、暂定寄存器偏移、128 字节 packet 转换方式以及
待补充的 R1/R2/R3/R4/R5/R6 硬件资料清单见
[ABI 3 多级调度接口说明](integration/SCHEDULE_ABI.md)。

## 3. 验证

```sh
make test
make numen-test
```

裸机测试覆盖 RV32/RV64、整数、原子、浮点、向量、ELF/BIN、定时器、中断、
SMP、Sv32/Sv39、APLIC/IMSIC 和 HTIF。联合测试使用 Numen 自身汇编器生成真实
向量内核、原生 CP packet 和独立 RISC-V 测试固件，覆盖 NES、四 GM、五 CM、
独立 Tiny Cluster、10 核全链路、队列回绕/回压、定向中断，及 QMP 在线数据写入、
任务注入、读回结果和非法请求处理。测试内核还通过 Numen CSR 读回执行 CC ID
与总 CC 数量，核对固件选择的实际计算位置。ABI 3 回归进一步验证 128 字节 HWQ
及任务表、跨层拆分、原始几何、四槽回压、CC 两槽与乱序退休、故障反馈。

## 4. 源码与许可证

QEMU 上游 [qemu/qemu](https://github.com/qemu/qemu) 固定提交见 [UPSTREAM.md](UPSTREAM.md)。本项目遵循 QEMU 各文件的原始许可及版权声明，整体依照 GPL-2.0-or-later 分发新增连接和板型代码。完整许可文本见 `COPYING`、`COPYING.LIB` 和 `LICENSE`。Numen 子仓库遵循自身许可及使用约定。
