# riscv-bare-metal

从 QEMU 11.2.50 抽取的独立 RISC-V 裸机执行核。可以直接加载并执行 RV32/RV64 裸机 ELF 或二进制程序。

## 源码结构

| 路径 | 内容 |
| --- | --- |
| `src/target/riscv/` | RISC-V CPU 型号、ISA 解码、CSR、特权级、异常、MMU、PMP、浮点和向量指令实现 |
| `src/tcg/`、`src/accel/` | TCG 动态翻译、翻译块缓存、SoftMMU、MTTCG、icount 和 KVM 公共后端 |
| `src/hw/riscv/` | 最小裸机板型、复位入口、内存图和设备树 |
| `src/system/` | 独立启动入口、物理内存、CPU 线程、定时器和执行状态 |
| `src/include/`、`src/util/`、`src/qom/` 等 | 保留下来的 QEMU 核心依赖和宿主平台支持 |
| `tests/` | RV32 和 RV64 裸机回归程序 |

启动环境仅包含 RAM、复位 ROM、UART、CLINT/ACLINT、PLIC 或 APLIC/IMSIC、可选 HTIF 与退出寄存器。QEMU 的存储设备、网络设备、图形和音频、整机迁移实现、监控服务及其它 guest 架构已裁剪。保留的公共数据类型、设备对象和 CPU/设备状态描述用于复用原来的执行核实现。

## 构建与运行

支持 Linux 宿主。需要 C 编译器、Python 3、Ninja、GLib、libfdt 和 zlib 开发库；Meson wheel 随源码提供。

```sh
# Debian / Ubuntu
sudo apt install build-essential python3 pkg-config ninja-build \
    libglib2.0-dev libfdt-dev zlib1g-dev

make
```

生成 `build/qemu-system-riscv32` 与 `build/qemu-system-riscv64`。

```sh
# 从 ELF 入口启动
./build/qemu-system-riscv64 -cpu rv64 -m 128M -kernel program.elf

# RV32 原始 BIN，从 RAM 基址启动
./build/qemu-system-riscv32 -kernel program.bin

# 配置四个 hart 和多线程 TCG
./build/qemu-system-riscv64 -cpu max -smp 4 -accel tcg,thread=multi \
    -M bare,aia=aplic-imsic -kernel program.elf

# 查询上游 CPU 型号和当前宿主加速后端
./build/qemu-system-riscv64 -cpu help
./build/qemu-system-riscv64 -accel help
```

ELF 的入口来自 `e_entry`，`PT_LOAD` 段加载至物理内存。默认 UART 输出到标准输出。通过 `-serial null` 禁用终端输出。调试使用 `-S -gdb tcp::1234`，指令计数模式使用 `-icount shift=0`。`BUILD_DIR` 和 `JOBS` 可指定构建目录和并行数。

CPU 型号及 ISA 扩展组合遵守原 QEMU 版本的配置。TCG 支持 M/S/U 特权级及上游已有的各类扩展。RISC-V KVM 后端保留，在原生 RV64 Linux 宿主编译启用，使用 `-accel kvm -cpu host`，其 guest 入口为 S-mode。当前测试环境为 AArch64 Linux，KVM 功能需在 RISC-V KVM 宿主上验证。

## 最小硬件地址图

| 地址 | 功能 |
| --- | --- |
| `0x00001000` | 复位 ROM，跳转至程序入口，`a0=hartid`、`a1=DTB` |
| `0x00100000` | 退出寄存器，写入 `0x5555` 退出成功，写入 `0x00013333` 退出失败 |
| `0x01000000` | 可选 HTIF（`-M bare,htif=on`） |
| `0x02000000` | CLINT 或 ACLINT |
| `0x02f00000` | ACLINT SSWI（相应配置） |
| `0x0c000000` / `0x0d000000` | PLIC 或 M/S APLIC |
| `0x10000000` | 16550 UART，外部中断源 10 |
| `0x24000000` / `0x28000000` | M/S IMSIC（AIA MSI 配置） |
| `0x80000000` | 默认 RAM 基址，可通过 `-M bare,ram-base=ADDRESS` 指定 |

## 测试

```sh
sudo apt install binutils-riscv64-linux-gnu
make test
```

测试覆盖 RV32/RV64 ELF 和 BIN 加载、整数、乘法、原子、压缩、浮点和向量指令，M-mode 异常和定时器中断，S-mode Sv32/Sv39 地址翻译，双 hart MTTCG、icount、三种 PLIC/APLIC/IMSIC 板型配置的启动及 HTIF。它们是裸机回归测试，完整 ISA 架构一致性验证还需要专用套件。

上游版本及许可证信息见 [UPSTREAM.md](UPSTREAM.md)。
