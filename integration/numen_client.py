# SPDX-License-Identifier: GPL-2.0-or-later
"""Toolchain client for an integrated cpu-core-sim QMP session."""
import json
import socket


class NumenClient:
    def __init__(self, socket_path, timeout=10):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.settimeout(timeout)
        try:
            self.socket.connect(str(socket_path))
            self.stream = self.socket.makefile("rwb")
            self.stream.readline()  # QMP greeting
            self.command("qmp_capabilities")
        except Exception:
            self.close()
            raise

    def close(self):
        if hasattr(self, "stream"):
            self.stream.close()
        self.socket.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def command(self, name, **arguments):
        message = {"execute": name, "arguments": arguments}
        self.stream.write(json.dumps(message).encode() + b"\n")
        self.stream.flush()
        while True:
            line = self.stream.readline()
            if not line:
                raise EOFError("Numen QMP session closed")
            response = json.loads(line)
            if "error" in response:
                raise RuntimeError(response["error"]["desc"])
            if "return" in response:
                return response["return"]

    def read(self, address, length):
        return bytes.fromhex(self.command("x-numen-read", address=address,
                                          length=length)["data"])

    def write(self, address, data):
        self.command("x-numen-write", address=address, data=bytes(data).hex())

    def inject(self, hart, packets):
        self.command("x-numen-inject", hart=hart, packets=bytes(packets).hex())
