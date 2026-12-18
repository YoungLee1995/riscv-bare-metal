# NES、Grid、Cluster 多级任务调度接口（ABI 3）

此版本实现《NPU GM&CM 任务调度固件详细设计说明书》中可确认的三级任务表状态、
指定目标派发和逐级完成反馈。现有 `--abi 2` 原生 64 字节 CP FIFO 入口继续可用。
使用 `--abi 3` 选择 128 字节任务调度接口。

## 1. 架构和调用

```mermaid
flowchart LR
    H[工具链/外部任务] --> N[NES RV Core]
    N -->|128 B命令 + DBC doorbell| P[Numen设备线程中的 CP/HWQ]
    P -->|Grid table · 4槽| G[GM0–GM3 RV Cores]
    G -->|cluster坐标及目标slot| C[CM0–CM4 RV Cores]
    C -->|block id及目标CC/slot| B[Block table · 每CC两槽]
    B --> E[Numen CP及17个CC]
    E -->|实际Block退休/IRQ| C
    C -->|Cluster DONE/释放| G
    G -->|Grid DONE/释放| P
    P -->|完成队列/IRQ| N
```

| 场景 | 实际执行固件 | 其余层级 |
|---|---|---|
| nes | 1 NES | CP获取命令，GM/CM 由模型参考调度服务驱动 |
| grid | 4 GM | 工具链注入 Grid，模型参考服务提供下游 CM 行为 |
| cluster | 5 CM 或指定 1 CM | 工具链注入逻辑 Cluster，实际 Numen CC 执行 |
| full | 1 NES + 4 GM + 5 CM | NES门铃、GM拆分、CM下发和逐级回收均由对应 RV 固件控制 |

在当前项目中构建和运行：

```sh
make numen
integration/cpu-core-sim --abi 3 --scenario nes --bits 64 \\
    --firmware nes.elf --qmp /tmp/numen-sched.sock --paused

integration/cpu-core-sim --abi 3 --scenario grid --bits 32 \\
    --firmware gm.elf --image ddr.bin --input 0 packets128.bin

integration/cpu-core-sim --abi 3 --scenario cluster --cluster-id 4 --bits 32 \\
    --firmware cm.elf --image ddr.bin --input 0 cluster128.bin
```

固件需按照本接口或后续确认的硬件 HAL 编译。QMP `x-numen-inject` 的包大小随
ABI 切换，ABI 3 为 128 字节。调用和数据上传、读取方法参见
[ABI 2 工具链接口](README.md) 中的 QMP 示例。

## 2. 128 字节 packet 与 Numen codec 转换

外部输入、NES RX/TX、32 个 HWQ 及 Grid/Cluster/Block 各任务描述符均采用
128 字节。在任务表里，每条 packet 占用一个 0x80 字节槽位。
低 64 字节依据详设 §7.6 进行逐字段解码；高 64 字节完整接收、存储和传递，
具体字段解释待 R1 确认。暂定小端 32 位 word 序。

| Word（从 0 起） | 字段 | 已实现的映射与待确认点 |
|---:|---|---|
| 0 | Pkt_header0 | 当前使用 type 0/1/2，分别为 Grid/Cluster/Block；其余控制位待 R1 |
| 1 | Unique Kernel ID | 32 位 ID，逐级保留 |
| 2–5 | Addr0～3 | 64 位 kernel/parameter 地址，低字在前 |
| 6–7 | GridX/GridYZ | X/Y/Z 原始 Grid 维度，使用 minus-one 数值约定 |
| 8 | BlkClst | 采用 GM&CM 详设给出的 [2:0]、[15:8]、[22:16]、[30:23]；维度编码暂按 minus-one |
| 9 | Arg_Size | 256 字节单位；目前以 Numen codec 的 minus-one 数值约定转换 |
| 10 | Resource_Info | 暂复用 Numen 现有 resource 位域解码，正式定义待 R1 §4.2 |
| 11 | Dispatch_Control0 | [1:0] 粒度、[4:2] 策略、[6:5] 依赖、[13:9] 目标；与 Numen 语义转换 |
| 12–14 | Dispatch_Control1～3 | 起始坐标与 XYZ 数量；暂用 Numen codec 的 DC1/DC2/DC3 具体位域 |
| 15 | Sync_Ctrl / status | 入口 Grid 命令保留同步掩码，任务表记录 entry 状态，语义依照层级转换 |
| 16–31 | 未知扩展字段 | 原样保留，在任务表及 HWQ 中可读取 |

GM 的派发坐标为逻辑 Cluster XYZ；CM 指定 Cluster 内局部 Block ID。
支持整 Grid、按 Cluster 数量选取子 Grid、按 Block 数量选取子 Grid，
包括部分选中的逻辑 Cluster；子 Cluster packet 也携带其实际选定的 Block 范围。
重复坐标、越界目标、过早完成、占用槽位和
不支持的依赖配置可获得明确拒绝或回压状态。

Numen 子仓库固定版本的 CP codec 采用另一套 64 字节 BlkClst 复合编码，
且现有 dispatcher 只接受整 Grid。终级派发通过显式转换创建单 WG 的原生 packet，
并由注册的 `firmware_block_dispatch` 连接到 Numen 自身资源分配和 warp 执行。
原始 Grid 维度、CTA XYZ、外部 Kernel ID 和逻辑 Cluster ID 传给真实执行核，
每条 Block 的 CP 内部 ID 单独分配用于退休跟踪。

当前支持逻辑 Cluster 内多个独立 Block，暂以一个 Block 对应一个原生 Numen WG
执行。需要多 CC 共同参与的 Cluster 级 barrier/TMA/DSMEM 和 Warp 粒度派发，
待物理 Cluster/CC 组合、同步与资源规则冻结后实现。Numen 的固定版本仍以 17 个
单 CC 模型 Cluster 表示物理 CC 后端。

## 3. 寄存器地址空间

下列物理表基址来源于 GM&CM 详设 §7.3～7.5，Packet 偏移、槽位步长和
已知派发控制字段也采用文档数值。**各寄存器的实际偏移与 Cluster/CC 子表步长仍
以 R1 为准**。ABI 3 将这些尚未冻结的偏移集中定义在
[`schedule_abi.h`](schedule_abi.h)，后续改动时替换对应地址表。

| 地址 | 作用 |
|---|---|
| `0x00600000 + p × 0x01000000` | Partition p Grid table |
| `0x00800000 + p × 0x01000000 + c × 0x1000` | Partition p、物理 Cluster c table（子表步长暂定） |
| `0x00a00000 + p × 0x01000000 + cc × 0x1000` | Partition p、flat CC table（子表步长暂定） |
| `0x10010000` | 集成控制/DBC/HWQ 接口 |
| `0x11000000` | Numen global DDR 的 RV 总线映射 |
| DDR 偏移 `0xf00000` | NES RX、TX、完成队列 |
| DDR 偏移 `0xf10000 + hwq × 0x2000` | 32 个独立 HWQ（各 64 个 128 B packet） |

Grid/Cluster 各有 4 个 entry，Block 按 17 个 CC 每 CC 2 entry。
普通 Partition 配置：Partition0～2 对应 Cluster0～2，Partition3 对应
Cluster3 和 Tiny Cluster4（仅一个 CC）。每 Partition 的三个表暂分别映射
512 KiB；详设同时出现 2 MiB 与 512 KiB 两种窗口大小，需 R1 冻结。

### 3.1 NES/DBC/HWQ

NES 寄存器 bank 沿用 `0x10010100` 集成地址，所有寄存器为 32 位小端。
这是用于联调的 DBC/CP 访问外观，实际 DBC 地址、doorbell 数据格式与缓存/中断
语义将在拿到 R2/R3 后对齐。外部注入进入 NES RX，NES 固件将 128 字节数据写入 TX，
选定目标 Partition、HWQ 或 DBC ID，编程 doorbell。

| bank 偏移 | 寄存器 |
|---|---|
| 0x10 / 0x14 | RX head / tail（包计数） |
| 0x18 / 0x1c | 已接受 TX head / 下发状态 |
| 0x20 / 0x24 | 目标 Partition / 直接 TX doorbell |
| 0x28 / 0x2c | 完成队列 head / tail |
| 0x30 / 0x34 / 0x38 | RX/TX/CQ DDR 地址偏移 |
| 0x48 | 选中的 HWQ（0～31） |
| 0x4c / 0x50 / 0x78 | 当前 HWQ 在途 / 成功退休 / 失败数 |
| 0x54 / 0x58 | 当前 HWQ wptr / rptr（单调递增字节计数，128 B 对齐） |
| 0x5c | HWQ ring 的 DDR 地址偏移 |
| 0x60 / 0x64 | DBC map 索引（0～2047） / HWQ 映射（0～31，禁用值 0xffffffff） |
| 0x68 / 0x6c | 所选 DBC ID / 最新 HWQ wptr 门铃 |
| 0x70 / 0x74 | HWQ 所属 Pool / Pool 优先级（0～3） |
| 0x7c | DBC 逻辑 map 条目数 2048 |

配置 8 个 Pool，每 Pool 4 个 HWQ。按架构方案 3.9 的 32 进程、每进程 64
软件队列组织 2048 个逻辑 DBC map 条目。前 32 条默认一一映射，其余初始禁用，
可由 NES 改写。未映射队列的 wptr 缓存和新增队列中断协议待 R3。NES 提交时把原始 128 B packet 发布到 HWQ ring，增加 wptr。
CP 仅在目标 Partition 有空闲 Grid 槽且依赖满足时获取，从 HWQ 读包并更新
rptr；较高优先级可获取 Pool 优先，同级轮询。因 Grid 槽位或同步依赖阻塞的
队列保持待获取，其他符合条件的 HWQ 可以继续。每个 HWQ 的 Grid 级依赖
（dep_level=0）暂使用顺序退休门控，dep_level=2 支持并发；细粒度 block 级依赖
（dep_level=1）及生产者/消费者使能字段需等待 R1/R2。

### 3.2 Grid/Cluster/Block table

同一套逻辑表布局（子表内偏移暂定）：

| 通用偏移 | 语义 |
|---|---|
| 0x00 | irq_type，bit0 fault、bit1 new、bit2 child done；读后清 |
| 0x04 | entry_sts，每 entry 2 bit：0 empty、1 new、2 consume、3 done |
| 0x08 | Partition ID，Cluster/Block 表附带物理 Cluster ID |
| 0x0c / 0x10 | 可用及 busy 位图（Grid 的目标 Cluster、CM 的 CC） |
| 0x18 | Cluster 内各 CC 的 Block entry 状态（每 CC 两槽） |
| 0x1c | 该表空闲槽数 |
| 0x20 / 0x24 | 实际退休数量 / Grid 级同步事件位图 |
| 0x28 | Block buffer busy（Block table） |
| 0x80 + 0x80 × n | 128 字节 packet，读取 NEW packet 转 CONSUME |
| 0x400 + 0x40 × n | 每 entry 的派发、坐标、进度与完成控制 bank |

IRQ 的 device/pool/queue/kernel 信息采用详设给出的 bit[22:12] 位置；
bit7 暂用于资源可重试通知。CM 的 IRQ 反馈包括实际 Block 退休，
GM 的 IRQ 反馈包括 Cluster 完成释放。IRQ 由专用 PLIC source 路由至对应 hart。

每 entry 控制 bank 偏移暂定如下：

| 偏移 | 语义 |
|---|---|
| 0x00 | grid2clst_disp_ctrl / clst2block_disp_ctrl |
| 0x04 | grid2clst_disp_idx（x）或 clst2block_disp_id（局部 Block ID） |
| 0x08 | grid2clst_disp_idyz（[31:16] z / [15:0] y） |
| 0x0c / 0x10 / 0x14 | 期望下发数 / 已下发数 / 已完成数 |
| 0x18 | 最近控制操作结果（OK/BUSY/INVALID/FAILED） |
| 0x1c / 0x20 | 逻辑 Cluster/Block 原始坐标 X / YZ |
| 0x24 | Block DONE 回收确认（暂定 CSU 接口，写 1） |
| 0x28 | 原始 HWQ |
| 0x2c / 0x30 | Cluster 首个局部 Block ID / 未回收 Block 槽数 |

真实详设中可确认的派发控制位采用原文位置：

- bit31 = 发送，bit30 = 已完成 entry 释放
- bit[15:8] = 目标物理 Cluster 或本地 CC ID
- bit[7:0] = 目标 entry 位置（Cluster 0～3，Block 0～1）

发送成功 bit31 清零；槽位忙返回 BUSY、保留发送位与任务进度，固件可以
等待资源更新并重试；无效目标/重复坐标触发 fault 及 INVALID。
Grid/Cluster 状态写入目标字段的 DONE 值请求完成，硬件拥有 NEW/CONSUME，
只有全部子任务已下发、退休且 Block 槽已回收时允许完成。固件再写 bit30
回收当前 entry 并通知上游。Block DONE 由真实 Numen 执行退休产生，CM
通过暂定回收确认释放该 entry。错误终止会设置模型 fault，并为已接受的 NES
任务发布失败完成记录。未证实的硬件 reset/abort/暂停恢复语义等待 R2。

## 4. 已有补充资料及必需硬件接口清单

本工作区 `esl_autorun_item/docs/reference/sirius-kb` 中另外找到以下架构资料：

- 《Sirius Product Spec（交付）》的 Packet Definition 采用 16 个 32 位 word
  的 64 字节 CP packet，与当前 Numen codec 一致。其 Ring buffer & Doorbell、
  Dispatch Mode、Hardware Queue Management 给出队列指针和依赖的已有定义。
- 《3.9 任务调度系统详细方案》给出 2048 个软件队列条目、未映射队列转固件/
  已映射队列转 CP 的流程，但派发层级仍标为 TBD。
- 《1.1 NPU_config_address_mapping》Sheet1.csv 提供 SoC CP top 区间
  `0x12800000–0x1280ffff`、Device0～4 各 64 KiB 区间、DBC Doorbell memory
  `0x13100000–0x134fffff`，同时注明门铃实际需要 2 MiB。

这些资料可确认既有 CP/DBC 框架与系统窗口；新版 GM&CM 128 字节任务表
与上述地址映射/64 字节 CP 格式的正式版本关系，以及 DBC 窗口内部字段
仍需 R1/R2/R3 确认。当前 ABI 3 使用已知逻辑表基址和独立联调控制 bank，
等待正式 SoC 与 RV Core 视角的地址转换合同。

| 优先级 | 资料 | 需要的具体内容 |
|---|---|---|
| P0 | R1《调度系统硬件数据流及接口》§3.3～3.5、§4.1/4.2 | Grid/Cluster/Block 实际寄存器地址、偏移、子表 stride、位宽、复位值、R/W/RO/W1C/读清、entry 状态转换及 Block 回收协议 |
| P0 | R1 128 B DDR/Grid/Cluster/Block packet 完整位域表及样例 | word16～31、header flags、BlkClst 维度编码、Addr 语义、size 单位/是否减一、Resource_Info、DC1～3、Sync_Ctrl 与 status 的转换规则；至少各层一份 golden 128 B dump |
| P0 | R2《Command Processor UDS》 | 8 Pool/32 HWQ寄存器表、rptr/wptr/backpressure、优先级仲裁、Grid slot 分配和回收、依赖事件、fault/abort/pause/reload 的状态机 |
| P0 | R3《Doorbell Control（DBC）》 | DBC 寄存器基址、doorbell ID 位宽、map table 编码/配置、wptr 缓存及 wrap 规则、快慢路径、中断 irq_data/irq_number 位域和清除条件 |
| P0 | R6《Sirrus NPU NES Firmware模块详细设计说明书》及 NES HAL | NES 启动、外部命令/邮箱输入、SWQ→HWQ 调度、DBC 操作序列、地址及 IRQ 归属 |
| P0 | NES、GM、CM 可运行 ELF、链接脚本及 HAL 头文件 | RV32/64、ISA/特权模式、hart ID、SRAM/TCM 地址/尺寸、启动参数、实际 MMIO 访问宽度和中断路由，供真实固件回归 |
| P1 | R4《Grid manager(rv core)》、R5《Cluster manager(rv core)》及 CSU/CC 资源接口 | 2/4 CC 组合派发/Cluster barrier/DSMEM/TMA 的约束、实际 CC Resource 和 SMEM/VRF 资源编码、Block Buffer busy/回收时序、Warp 粒度派发 |
| P1 | 权威设备地址图及 Partition 拓扑 | 统一 512 KiB 与 2 MiB 表窗口差异、Cluster/CC 子表步长、Tiny Cluster 归属（含独立第 5 Partition 的 ID 编码）、跨 Partition 访问权限 |
| P1 | 固件/工具链联调参考输入与结果 | NES 到 Grid/Cluster/Block 完整 golden trace，含多槽乱序、子 Grid、资源等待、故障与 IRQ 处理案例 |

## 5. 测试

`make numen-test` 同时运行 ABI 2 与 ABI 3 回归。ABI 3 测试以 RV32/RV64
裸机固件使用 MMIO 和 PLIC 驱动各级派发，并用 Numen 内核读取原始 CTA、Grid、
Cluster 和执行 CC CSR，将它们写回共享 DDR 后核对。

覆盖 NES 128 B/HWQ 门铃和指针回绕、不同 HWQ 的依赖导致的乱序退休、4 GM 的真实控制寄存器、
5 CM 和单 Tiny CM、Cluster 两级拆分、子 Grid 部分 Cluster、4 槽满后重用、
CC 两槽满/第三条 BUSY/重试、重复 Block 拒绝、IRQ 读后清、过早 DONE 拒绝、
上半 packet 数据保留、实际 Numen 执行故障的失败完成反馈及 10 核完整链路。真实 HAL/生产固件与硬件 golden trace
的验收等待上表资料。
