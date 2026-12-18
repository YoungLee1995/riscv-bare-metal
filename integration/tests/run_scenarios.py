#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
OUT = Path(sys.argv[1]).resolve()
PREFIX = os.getenv("RISCV_PREFIX", "riscv64-linux-gnu-")
sys.path.insert(0, str(ROOT / "integration"))
from numen_client import NumenClient


def firmware(bits, hart, role, role_id, jobs, directory, backpressure=False):
    asm = directory / f"hart-{hart}.s"
    obj = asm.with_suffix(".o")
    elf = asm.with_suffix(".elf")
    flags = ["-DTEST_BACKPRESSURE"] if backpressure else []
    subprocess.run([os.getenv("CPP", "cpp"), "-P", "-D__ASSEMBLER__", *flags,
                    f"-DEXPECT_HART={hart}", f"-DEXPECT_ROLE={role}",
                    f"-DEXPECT_ID={role_id}", f"-DEXPECT_TASKS={jobs}",
                    f"-I{ROOT / 'integration'}", str(ROOT / "integration/tests/firmware.S"),
                    str(asm)], check=True)
    subprocess.run([PREFIX + "as", f"-march=rv{bits}imac", "-o", obj, asm], check=True)
    subprocess.run([PREFIX + "ld", "-m", f"elf{bits}lriscv", "-T",
                    ROOT / "bare-tests/link.ld", "-o", elf, obj], check=True)
    return elf


def run(bits, scenario, roles, inputs, cluster=None, single_thread=False, backpressure=False):
    name = scenario + ("-tiny" if cluster is not None else "") + ("-backpressure" if backpressure else "")
    with tempfile.TemporaryDirectory(prefix=f"rv{bits}-{name}-", dir=OUT) as tmp:
        directory = Path(tmp)
        result = directory / "result.bin"
        cmd = [str(ROOT / "integration/cpu-core-sim"), "--bits", str(bits),
               "--scenario", scenario, "--image", str(OUT / "ddr.bin"),
               "--output", str(result), "--timeout", "45"]
        if cluster is not None:
            cmd += ["--cluster-id", str(cluster)]
        if single_thread:
            cmd += ["--single-thread"]
        for hart, (role, role_id, jobs) in enumerate(roles):
            cmd += ["--firmware", str(firmware(bits, hart, role, role_id,
                                              jobs, directory, backpressure))]
        for hart, ids in inputs.items():
            packet_file = directory / f"input-{hart}.bin"
            packet_file.write_bytes(b"".join((OUT / f"packet-{job}.bin").read_bytes()
                                             for job in ids))
            cmd += ["--input", str(hart), str(packet_file)]
        subprocess.run(cmd, check=True)
        data = result.read_bytes()
        for job in {job for ids in inputs.values() for job in ids}:
            job_base = 0x40000 + job * 0x1000
            assert struct.unpack_from("<I", data, job_base + 0x100)[0] == 300 + 2 * job
            cc, cc_count = struct.unpack_from("<II", data, job_base + 0x180)
            assert cc_count == 17 and cc < cc_count
            if scenario == "grid":
                assert (job - 1) * 4 <= cc < job * 4
            elif scenario in ("cluster", "full"):
                expected_cc = 16 if job == 5 else (job - 1) * 4 + job % 4
                assert cc == expected_cc, (scenario, job, expected_cc, cc)
        for hart, (_, _, jobs) in enumerate(roles):
            assert struct.unpack_from("<I", data, 0x61000 + 4 * hart)[0] == 1
            completions = struct.unpack_from("<II", data, 0xf00000 + hart * 0x4000 + 0x2000
                                             + ((jobs - 1) % 64) * 8)
            assert completions[1] == 0 and completions[0] != 0
        print(f"RV{bits} {name}: PASS ({len(roles)} firmware cores)", flush=True)


for bits in (32, 64):
    run(bits, "nes", [(1, 0, 70)], {0: [1] * 70})
    run(bits, "nes", [(1, 0, 65)], {0: [1] * 65}, backpressure=True)
    run(bits, "grid", [(2, i, 1) for i in range(4)], {i: [i + 1] for i in range(4)})
    run(bits, "cluster", [(3, i, 1) for i in range(5)], {i: [i + 1] for i in range(5)})
    run(bits, "cluster", [(3, 4, 1)], {0: [5]}, cluster=4)
    run(bits, "full", [(1, 0, 5)] + [(2, i, 1 if i < 3 else 2) for i in range(4)]
        + [(3, i, 1) for i in range(5)], {0: [1, 2, 3, 4, 5]},
        single_thread=bits == 32)


def expect_error(action):
    try:
        action()
    except RuntimeError:
        return
    raise AssertionError("invalid toolchain request was accepted")


def run_live(bits):
    with tempfile.TemporaryDirectory(prefix="rbm-live-") as tmp:
        directory = Path(tmp)
        image = firmware(bits, 0, 1, 0, 2, directory)
        endpoint = directory / "sim.sock"
        cmd = [str(ROOT / "integration/cpu-core-sim"), "--bits", str(bits),
               "--scenario", "nes", "--firmware", str(image),
               "--qmp", str(endpoint), "--paused", "--timeout", "30"]
        process = subprocess.Popen(cmd)
        try:
            deadline = time.monotonic() + 10
            while not endpoint.exists():
                if process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("live firmware simulator did not start")
                time.sleep(0.02)
            with NumenClient(endpoint) as client:
                assert client.read(0x10010000, 4) == struct.pack("<I", 2)
                assert client.read(0x10010100, 4) == struct.pack("<I", 1)
                expect_error(lambda: client.read(0x10010001, 4))
                expect_error(lambda: client.write(0x11f00000, b"abcd"))
                expect_error(lambda: client.write(0x10010128, struct.pack("<I", 1)))
                expect_error(lambda: client.inject(1, (OUT / "packet-1.bin").read_bytes()))
                expect_error(lambda: client.inject(0, b"bad"))
                for job in (1, 2):
                    client.write(0x11020000 + job * 0x1000,
                                 (OUT / f"kernel-{job}.bin").read_bytes())
                client.command("cont")
                client.inject(0, (OUT / "packet-1.bin").read_bytes())
                deadline = time.monotonic() + 10
                while client.read(0x11041100, 4) != struct.pack("<I", 302):
                    if time.monotonic() >= deadline:
                        raise RuntimeError("live Numen job did not complete")
                    time.sleep(0.01)
                client.command("stop")
                client.inject(0, (OUT / "packet-2.bin").read_bytes())
                assert client.read(0x10010118, 4) == struct.pack("<I", 1)
                assert client.read(0x11042100, 4) == bytes(4)
                client.command("cont")
            assert process.wait(timeout=10) == 0
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)
    print(f"RV{bits} live toolchain injection and bus access: PASS", flush=True)


for bits in (32, 64):
    run_live(bits)
