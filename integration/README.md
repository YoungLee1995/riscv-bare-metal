# 固件联合仿真接口（ABI v2）

ABI 3 的 128 字节三级任务表、DBC/HWQ、逐级派发及真实寄存器位域对齐进度，
请参阅 [多级调度接口及待补硬件资料](SCHEDULE_ABI.md)。本文描述兼容保留的 ABI 2。

## 实现范围

一个设备会话对应一个 QEMU system 进程、一个 Numen world 和若干独立 CPU Core。
模型线程拥有 CP、计算核、DDR、队列和寄存器状态。QEMU 线程提交同步总线请求，
Numen 完成一个有界执行片段后处理后续请求。IRQ 通过 QEMU 主事件循环投递，
模型线程不持有 QEMU 全局锁。

当前集成接口使用 Numen 原生 64 字节 kernel CP packet。NES 固件可提交到
32 个 HWQ 中的指定队列。Grid 固件提供 Cluster 选择，独立 Grid 场景的后级服务
由模型选择目标 Cluster 内可用 CC；Cluster 固件提供所属 Cluster 的本地 CC ID，
模型在对应 CC 上实际执行。Full 场景中的 packet 经 NES→GM→CM 逐级转发，
Numen CP 收到 CM 的下发并执行，模型退休后向参与该任务的各级固件分别发出完成记录。

逻辑拓扑按照 4 个 Partition 和 5 个 Cluster 组织，Cluster0～3 各 4 CC，
Tiny Cluster4 具有 1 CC，暂归属 Partition3。Numen 当前采用矩形拓扑，
集成配置使用 17 个单 CC 模型 Cluster 作为一一对应的物理 CC 后端，
逻辑 Cluster/Partition 的分组由连接层维护。模型已有计算语义和 ISA 执行路径直接复用。

## 地址空间

| 地址/范围 | 含义 |
|---|---|
| `0x10010000–0x10010fff` | 32 位小端设备寄存器 |
| `0x11000000–0x11ffffff` | Numen global DDR，转换公式 Numen地址 = RV地址 - 0x11000000 |
| DDR 偏移 `0x100000–0x11ffff` | Numen 内部 32 个 HWQ，默认每队列 4 KiB |
| DDR 偏移 `0xf00000 + 0x4000 × hart` | 每 hart 独立 RX、TX、CQ 队列 |
| `0x80000000` | 每 hart 私有 RAM，可用 `--private-ram` 指定容量 |
| PLIC source `32 + hart` | 仅路由至对应 hart M-mode context 的电平中断 |

共享窗口由 Numen memory backend 提供权威字节，QEMU 通过受控总线访问该后端。
普通 load/store 可以直接访问，不同 hart 对普通 DDR 采用生产者、消费者所有权协议。
本期共享窗口采用 MMIO 实现，内存访问性能优化及跨处理器原子操作仍待专项实现。
固件在写入 packet 和数据后执行 `fence iorw, iorw` 再写入 doorbell。

固件只能访问本 hart 的寄存器 bank 和队列区域，且固件队列区域的写权限限定为自身
TX；RX 和 CQ 由模型生产。工具链 QMP 支持读取 DDR 及寄存器、写入普通 DDR
及可写 MMIO 寄存器，队列生产通过注入接口完成。

## 寄存器

完整定义以 [numen_queue.h](numen_queue.h) 为准。

设备级寄存器（基址 `0x10010000`）：

| 偏移 | 含义 |
|---|---|
| 0x00 | ABI 版本，2 |
| 0x04 | scenario，NES=1、Grid=2、Cluster=3、Full=4 |
| 0x08 | 当前 hart 数 |
| 0x0c | DDR 字节数 |
| 0x10 | 模型执行致命错误 |
| 0x14 | 17 位 CC 占用位图 |
| 0x18/0x1c/0x20 | HWQ 数/逻辑 Cluster 数/CC 数 |

每 hart bank 基址 = `0x10010100 + 0x80 × hart`。

| 偏移 | R/W | 含义 |
|---|---|---|
| 0x00 | R | 角色，NES=1、GM=2、CM=3 |
| 0x04 | R | 逻辑 Partition 或 Cluster ID |
| 0x08 | R | 允许的 dispatch target 位图 |
| 0x0c | R | IRQ 状态，RX=1、CQ=2、资源更新=4、模型错误=8 |
| 0x10/0x14 | R | RX head/tail |
| 0x18 | R | 已接受的 TX head |
| 0x1c | R | 最近 TX 状态，OK=0、BUSY=1、INVALID=2、FAILED=3 |
| 0x20 | R/W | 下发目标 |
| 0x24 | W | doorbell，写入 TX head + 1 |
| 0x28 | R/W | CQ head，固件写入已消费记录的游标 |
| 0x2c | R | CQ tail |
| 0x30/0x34/0x38 | R | RX/TX/CQ DDR 相对地址 |
| 0x3c | R | 队列容量，64 |
| 0x40 | R | 当前忙碌目标位图 |
| 0x44 | R | 本 hart 已接受且待完成的任务数 |

目标寄存器解释：

- 独立 NES 模式为 HWQ ID 0～31。Full 的 NES 模式为下发 Partition ID 0～3。
- Grid 模式为允许的物理 Cluster ID（GM0～2 分别为 Cluster0～2，
  GM3 可选择 Cluster3 或 Tiny Cluster4）。
- Cluster 模式为本地 CC ID，Cluster0～3 为 0～3，Tiny Cluster4 为 0。

## 队列交互

RX/TX 均为 64 槽，每槽为 Numen 自身 codec 定义的 64 字节 packet。
CQ 为 64 个 8 字节记录，由小端 `uint32_t packet_id` 和
`uint32_t status` 组成，status 0 表示实际退休，1 表示模型执行失败。
三个队列游标均为单调递增的 uint32_t，地址用游标对 64 取模计算。

1. 工具链在线注入 packet 或提供启动 packet 文件。模型写入目标 hart RX 队列，
   增加 RX tail 并置 RX IRQ。每核额外设有有界 ingress 缓冲，RX 满时继续等待消费。
2. 固件读取 RX head/tail，解析 RX packet 后在 TX head 对应的槽中形成 native packet，
   可修改其调度字段，保留原 RX 的 packet ID。
3. 固件设置 target、执行屏障，将 TX head + 1 写入 doorbell，
   读取 TX status。OK 表示模型接受该输入，TX head 和对应 RX head 同时推进。
   BUSY 或 INVALID 保留游标，固件可待资源可用或修正字段后重试。
4. 模型转发或提交 packet。在终级下发时，连接层根据固件选择的目标，
   调用 Numen CP 原生 ring；内部生成唯一 grid ID，保留固件侧 packet ID。
   固件写入的程序代码按 packet 声明的范围刷新 Numen 指令缓存。
5. Numen 真实 kernel 退休后，模型写 CQ 记录并产生完成 IRQ。
   固件消费 CQ 后写 CQ head 释放相应容量。CQ 达到 64 条未回收或在途任务时，
   后续提交返回 BUSY。RX/CQ 有待处理记录时维持 IRQ 电平，PLIC claim/complete
   后仍有未处理事件则继续通知。

## 在线工具链接口

启动 `cpu-core-sim --qmp /tmp/sim.sock --paused ...` 后，
工具链可连接 QMP UNIX socket。示例使用随项目提供的 Python 客户端：

```python
import sys
from pathlib import Path

sys.path.insert(0, "/path/to/riscv-bare-metal/integration")
from numen_client import NumenClient

with NumenClient("/tmp/sim.sock") as sim:
    sim.write(0x11021000, Path("numen-kernel.bin").read_bytes())
    sim.inject(0, Path("packet.bin").read_bytes())
    sim.command("cont")
    status = sim.read(0x1001010C, 4)
    result = sim.read(0x11041100, 4)
```

其他语言可直接使用标准 QMP JSON 行协议，先执行 `qmp_capabilities`，
然后发送以下命令。地址为 RV 物理地址，数据按地址顺序编码为十六进制。
单请求数据最大为 65536 字节。

| QMP command | arguments | response |
|---|---|---|
| x-numen-read | address, length | {data: hex} |
| x-numen-write | address, data | {} |
| x-numen-inject | hart, packets | {} |
| stop / cont | 无 | 在 Numen service 边界暂停/继续整个会话 |
| quit | 无 | 结束会话，按配置保存 DDR |

模型错误、非法访问、队列满等由寄存器状态或 QMP error 返回。工具链应等待 CQ
状态/IRQ 对应事件后读取最终计算结果。启动和退出由每次设备会话控制。

## 当前边界与后续对齐

本期使用可运行测试固件完成集成接口的验证。产品固件的真实 HAL、NES/DBC/CP
手册、Grid/Cluster/Block table 具体偏移、128 字节任务包样本以及生产 ELF
仍需由固件和硬件团队提供并确认。集成 ABI v2 的 MMIO/队列布局是用于联调的
暂定接口。正式硬件 ABI 接入时将对齐真实地址、位域、中断和任务表槽位状态。

ABI 3 已实现多级任务拆分、槽位状态与 128 B packet 的联调接口。后续待深化
异构物理 Cluster 的原生 Numen 建模、非 kernel CP packet 与正式 DBC/HWQ 硬件语义、
2/4 CC 组合派发、不同 XLEN 的混合固件部署、联合 reset/快照和共享 DDR 快速路径。
当前 TCG 单线程/多线程均可运行，集成模式以 PLIC 与小端固件为验证主路径。
