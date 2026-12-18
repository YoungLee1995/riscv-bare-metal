#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run ABI-3 firmware against the actual Numen kernel execution backend."""
from collections import Counter
from dataclasses import dataclass
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
OUT = Path(sys.argv[1]).resolve()
NUMEN = Path(os.getenv("NUMEN_BUILD", ROOT / "build-numen")).resolve() / "numen"
PREFIX = os.getenv("RISCV_PREFIX", "riscv64-linux-gnu-")
sys.path.insert(0, str(ROOT / "integration"))
from numen_client import NumenClient

DDR = 0x11000000
GRID = 0x600000
CLUSTER = 0x800000
BLOCK = 0xa00000
STRIDE = 0x1000000


@dataclass(frozen=True)
class Task:
    id: int
    grid: tuple
    dim: int = 1
    gran: int = 0
    start: tuple = (0, 0, 0)
    count: tuple = (1, 1, 1)
    kind: int = 0
    read_mask: int = 0
    write_mask: int = 0
    strategy: int = 0
    target: int = 0

    def packet(self):
        words = [0] * 32
        words[0] = self.kind
        words[1] = self.id
        words[2] = 0x20000 + self.id * 0x1000
        words[6] = self.grid[0] - 1
        words[7] = (self.grid[1] - 1) | ((self.grid[2] - 1) << 16)
        words[8] = (self.dim - 1) | (31 << 23)  # (1,1,32) threads
        words[11] = self.gran | (self.strategy << 2) | (self.target << 9)
        words[12] = self.start[0]
        words[13] = self.start[1] | (self.start[2] << 16)
        words[14] = sum((n - 1) << (10 * i) for i, n in enumerate(self.count))
        words[15] = self.write_mask | (self.read_mask << 16)
        for i in range(16, 32):
            words[i] = 0x5ace0000 | self.id if i == 16 else 0xabc00000 | i
        return struct.pack("<32I", *words)

    def blocks(self):
        start = self.start
        count = self.count
        if self.gran == 0:
            start, count = (0, 0, 0), self.grid
        elif self.gran == 1:
            start = (start[0] * self.dim, start[1], start[2])
            count = (count[0] * self.dim, count[1], count[2])
        return [(x, y, z) for z in range(start[2], start[2] + count[2])
                for y in range(start[1], start[1] + count[1])
                for x in range(start[0], start[0] + count[0])]

    def clusters(self):
        return sorted({(x // self.dim, y, z) for x, y, z in self.blocks()},
                      key=lambda c: (c[2], c[1], c[0]))


def firmware(bits, hart, role, role_id, jobs, directory, pressure=False, wrap=False):
    asm = directory / f"hart-{hart}.s"
    obj, elf = asm.with_suffix(".o"), asm.with_suffix(".elf")
    flags = ["-DTEST_SLOT_PRESSURE"] if pressure else []
    if wrap:
        flags.append("-DTEST_HWQ_WRAP")
    subprocess.run([os.getenv("CPP", "cpp"), "-P", "-D__ASSEMBLER__", *flags,
                    f"-DEXPECT_HART={hart}", f"-DEXPECT_ROLE={role}",
                    f"-DEXPECT_ID={role_id}", f"-DEXPECT_TASKS={jobs}",
                    f"-I{ROOT / 'integration'}", str(ROOT / "integration/tests/schedule_firmware.S"),
                    str(asm)], check=True)
    subprocess.run([PREFIX + "as", f"-march=rv{bits}imac", "-o", obj, asm], check=True)
    subprocess.run([PREFIX + "ld", "-m", f"elf{bits}lriscv", "-T",
                    ROOT / "bare-tests/link.ld", "-o", elf, obj], check=True)
    return elf


def ddr_image(tasks, directory):
    image = bytearray(0x40000)
    for job in {task.id: task for task in tasks}.values():
        base = 0x80000 + job.id * 0x4000
        # The kernel stores actual Numen CSRs at a coordinate-specific
        # address. A per-block relaunch with gridDim=1 or CTA id=0 fails.
        asm = f"""
    csrrs x5, 0xfc6, x0
    csrrs x6, 0xfc7, x0
    csrrs x7, 0xfc8, x0
    slli x8, x5, 6
    slli x9, x6, 9
    add x8, x8, x9
    slli x9, x7, 12
    add x8, x8, x9
    lui x10, {base}
    add x10, x10, x8
    sst.b32 x5, 0(x10)
    sst.b32 x6, 4(x10)
    sst.b32 x7, 8(x10)
    csrrs x5, 0xf14, x0
    sst.b32 x5, 12(x10)
    csrrs x5, 0xfc9, x0
    sst.b32 x5, 16(x10)
    csrrs x5, 0xfca, x0
    sst.b32 x5, 20(x10)
    csrrs x5, 0xfcb, x0
    sst.b32 x5, 24(x10)
    csrrs x5, 0xfcc, x0
    sst.b32 x5, 28(x10)
    csrrs x5, 0xfe1, x0
    sst.b32 x5, 32(x10)
    csrrs x5, 0xfe0, x0
    sst.b32 x5, 36(x10)
    ebreak
"""
        source = directory / f"kernel-{job.id}.cu"
        binary = source.with_suffix(".bin")
        source.write_text(asm)
        subprocess.run([NUMEN, "asm", source, "-o", binary],
                       cwd=ROOT / "third_party/numen", check=True, stdout=subprocess.DEVNULL)
        data = binary.read_bytes()
        assert len(data) <= 256
        offset = 0x20000 + job.id * 0x1000
        image[offset:offset + len(data)] = data
    path = directory / "ddr.bin"
    path.write_bytes(image)
    return path


def phys_cluster(partition, task, coord, firmware_grid):
    if task.strategy == 2:
        return 4
    if task.strategy == 5:
        return task.target // 4
    if task.strategy == 6:
        return task.target
    index = task.clusters().index(coord)
    return partition if partition != 3 or not firmware_grid or index % 2 == 0 else 4


def check_result(data, assignments, firmware_grid, firmware_cluster, nes_only=False):
    for task, partition, physical in assignments:
        actual = set(task.blocks())
        for z in range(task.grid[2]):
            for y in range(task.grid[1]):
                for x in range(task.grid[0]):
                    base = 0x80000 + task.id * 0x4000 + (z << 12) + (y << 9) + (x << 6)
                    got = struct.unpack_from("<10I", data, base)
                    coord = (x, y, z)
                    if coord not in actual:
                        assert got == (0,) * 10, (task.id, coord, got)
                        continue
                    assert got[:3] == coord and got[4:7] == task.grid, (task.id, coord, got)
                    assert got[7:] == (task.id, x // task.dim, 17), (task.id, coord, got)
                    c = (x // task.dim, y, z)
                    cluster = physical if physical is not None else phys_cluster(partition, task, c, firmware_grid)
                    if task.strategy == 5:
                        assert got[3] == task.target
                    elif nes_only and partition == 3 and task.strategy == 0:
                        assert got[3] // 4 in (3, 4)
                    else:
                        assert got[3] // 4 == cluster, (task.id, coord, got)
                    if firmware_cluster:
                        local = task.target % 4 if task.strategy == 5 else (
                            0 if cluster == 4 else (c[0] + x % task.dim) % 4)
                        assert got[3] == cluster * 4 + local, (task.id, coord, got)


def expect_error(action):
    try:
        action()
    except RuntimeError:
        return
    raise AssertionError("invalid scheduling request accepted")


def run(bits, scenario, roles, inputs, assignments, tiny=None, live=False,
        pressure=False, expected_completion=None, wrap=False):
    name = scenario + ("-tiny-pressure" if pressure else "") + ("-live" if live else "")
    if expected_completion is not None:
        name += "-dependency-order"
    if wrap:
        name += "-hwq-wrap"
    with tempfile.TemporaryDirectory(prefix=f"rv{bits}-{name}-", dir=OUT) as tmp:
        directory = Path(tmp)
        image = ddr_image([task for jobs in inputs.values() for task in jobs], directory)
        output = directory / "result.bin"
        command = [str(ROOT / "integration/cpu-core-sim"), "--abi", "3",
                   "--bits", str(bits), "--scenario", scenario, "--image", str(image),
                   "--output", str(output), "--timeout", "45"]
        if tiny is not None:
            command += ["--cluster-id", str(tiny)]
        for hart, (role, role_id, count) in enumerate(roles):
            command += ["--firmware", str(firmware(bits, hart, role, role_id,
                                                  count, directory, pressure, wrap))]
        if live:
            endpoint = directory / "session.sock"
            command += ["--qmp", str(endpoint), "--paused"]
            process = subprocess.Popen(command)
            try:
                deadline = time.monotonic() + 10
                while not endpoint.exists():
                    if process.poll() is not None or time.monotonic() > deadline:
                        raise RuntimeError("ABI-3 QMP session did not start")
                    time.sleep(.02)
                with NumenClient(endpoint) as client:
                    assert client.read(0x10010000, 4) == struct.pack("<I", 3)
                    expect_error(lambda: client.inject(0, bytes(64)))
                    for hart, tasks in inputs.items():
                        client.inject(hart, b"".join(t.packet() for t in tasks))
                    # Four Grid entries are NEW, including a preserved full
                    # 128-byte payload. Host observation does not consume it.
                    assert client.read(GRID + 4, 4) == struct.pack("<I", 0x55)
                    packet = client.read(GRID + 0x80, 128)
                    assert packet[64:] == inputs[0][0].packet()[64:]
                    expect_error(lambda: client.write(GRID + 4, struct.pack("<I", 3)))
                    assert client.read(GRID + 4, 4) == struct.pack("<I", 0x55)
                    client.command("cont")
                if process.wait(timeout=45) != 0:
                    raise RuntimeError("live schedule firmware failed")
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)
        else:
            for hart, tasks in inputs.items():
                file = directory / f"hart-{hart}-packets.bin"
                file.write_bytes(b"".join(task.packet() for task in tasks))
                command += ["--input", str(hart), str(file)]
            subprocess.run(command, check=True)
        data = output.read_bytes()
        for hart in range(len(roles)):
            assert struct.unpack_from("<I", data, 0x60000 + 4 * hart)[0] == 1
        if pressure:
            assert struct.unpack_from("<I", data, 0x60080)[0] == 1
        check_result(data, assignments, scenario in ("grid", "full"),
                     scenario in ("cluster", "full"), scenario == "nes")
        if scenario in ("nes", "full"):
            first = max(0, len(inputs[0]) - 64)
            records = [struct.unpack_from("<II", data, 0xf04000 + 8 * (i % 64))
                       for i in range(first, len(inputs[0]))]
            assert sorted(records) == sorted((t.id, 0) for t in inputs[0][first:]), records
            if expected_completion is not None:
                assert [record[0] for record in records] == expected_completion, records
            cursor = Counter()
            for task in inputs[0]:
                hwq = (task.id - 1) % 32
                address = 0xf10000 + hwq * 0x2000 + (cursor[hwq] % 64) * 128
                assert data[address:address + 128] == task.packet()
                cursor[hwq] += 1
        print(f"RV{bits} ABI-3 {name}: PASS ({len(roles)} cores)", flush=True)


full_tasks = [
    Task(1, (4, 1, 1), 2),
    Task(2, (4, 2, 1), 2, 2, (1, 1, 0), (3, 1, 1)),
    Task(3, (2, 2, 2), 1, 1, (0, 1, 0), (2, 1, 2)),
    Task(4, (8, 1, 1), 2),
    Task(5, (2, 1, 1)),
    Task(9, (2, 1, 1)),
    Task(13, (2, 1, 1)),
    Task(17, (2, 1, 1), strategy=5, target=2),
    Task(8, (2, 1, 1), strategy=2),
]
cluster_tasks = [Task(20 + i, (4, 1, 1), 2, 1, (1, 0, 0), (1, 1, 1), 1)
                 for i in range(5)]
tiny_task = Task(25, (4, 1, 1), 4, 1, (0, 0, 0), (1, 1, 1), 1)

for bits in (32, 64):
    assignments = [(task, (task.id - 1) % 4, None) for task in full_tasks]
    gm_counts = Counter(partition for _, partition, _ in assignments)
    cm_counts = Counter(phys_cluster(partition, task, coord, True)
                        for task, partition, _ in assignments for coord in task.clusters())
    run(bits, "nes", [(1, 0, len(full_tasks))], {0: full_tasks}, assignments)
    repeated = Task(1, (1, 1, 1))
    run(bits, "nes", [(1, 0, 70)], {0: [repeated] * 70},
        [(repeated, 0, None)], wrap=True)
    dependent_tasks = [Task(1, (2, 1, 1), read_mask=1),
                       Task(2, (1, 1, 1), write_mask=1)]
    run(bits, "nes", [(1, 0, 2)], {0: dependent_tasks},
        [(task, task.id - 1, None) for task in dependent_tasks],
        expected_completion=[2, 1])
    grid_inputs = {p: [task for task, partition, _ in assignments if partition == p]
                   for p in range(4)}
    run(bits, "grid", [(2, p, gm_counts[p]) for p in range(4)],
        grid_inputs, assignments, live=True)
    run(bits, "cluster", [(3, i, 1) for i in range(5)],
        {i: [task] for i, task in enumerate(cluster_tasks)},
        [(task, min(i, 3), i) for i, task in enumerate(cluster_tasks)])
    run(bits, "cluster", [(3, 4, 1)], {0: [tiny_task]}, [(tiny_task, 3, 4)],
        tiny=4, pressure=True)
    run(bits, "full", [(1, 0, len(full_tasks))] + [(2, p, gm_counts[p]) for p in range(4)]
        + [(3, i, cm_counts[i]) for i in range(5)], {0: full_tasks}, assignments)


def run_model_fault(bits):
    with tempfile.TemporaryDirectory(prefix=f"rv{bits}-model-fault-", dir=OUT) as tmp:
        directory = Path(tmp)
        task = Task(1, (1, 1, 1))
        image = ddr_image([task], directory)
        data = bytearray(image.read_bytes())
        data[0x21000:0x21008] = bytes([0xff]) * 8
        image.write_bytes(data)
        packet = directory / "bad-kernel-packet.bin"
        packet.write_bytes(task.packet())
        result = directory / "result.bin"
        elf = firmware(bits, 0, 1, 0, 1, directory)
        completed = subprocess.run([str(ROOT / "integration/cpu-core-sim"),
                                    "--abi", "3", "--bits", str(bits),
                                    "--scenario", "nes", "--firmware", str(elf),
                                    "--image", str(image), "--input", "0", str(packet),
                                    "--output", str(result), "--timeout", "15"])
        assert completed.returncode == 1, completed.returncode
        assert struct.unpack_from("<II", result.read_bytes(), 0xf04000) == (1, 1)
        print(f"RV{bits} ABI-3 model-fault: PASS", flush=True)


for bits in (32, 64):
    run_model_fault(bits)
