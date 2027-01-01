#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the Rust demo extension through QEMU's qtest protocol."""

import argparse
from pathlib import Path
import select
import signal
import subprocess
import time


DEMO_BASE = 0x40000000
SRAM_BASE = 0x20000000
CCR_ADDR = 0xE000ED14
CCR_DC = 1 << 16


class Qtest:
    def __init__(
        self,
        qemu: Path,
        library: Path,
        workdir: Path,
        machine: str = "rust-stm32-demo",
    ):
        workdir.mkdir(parents=True, exist_ok=True)
        self.uart_log = workdir / "uart.log"
        self.proc = subprocess.Popen(
            [
                str(qemu),
                "-display", "none",
                "-monitor", "none",
                "-serial", f"file:{self.uart_log}",
                "-accel", "qtest",
                "-chip-extension", f"file={library}",
                "-machine", machine,
                "-qtest", "stdio",
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        assert self.proc.stdin is not None
        assert self.proc.stdout is not None
        self.irq_levels = {}

    def command(self, command: str, timeout: float = 10.0) -> str:
        print(f"qtest> {command}")
        self.proc.stdin.write(command.encode() + b"\n")
        self.proc.stdin.flush()
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"qtest command timed out: {command}")
            ready, _, _ = select.select([self.proc.stdout], [], [], remaining)
            if not ready:
                continue
            line = self.proc.stdout.readline()
            if not line:
                stderr = self.proc.stderr.read().decode(errors="replace")
                raise RuntimeError(f"QEMU exited during {command!r}:\n{stderr}")
            response = line.decode(errors="replace").strip()
            print(f"qemu> {response}")
            if response.startswith("IRQ "):
                _, action, number = response.split()
                self.irq_levels[int(number)] = int(action == "raise")
                continue
            if response.startswith("OK"):
                return response
            if response.startswith("FAIL"):
                raise RuntimeError(f"{command}: {response}")

    def read32(self, address: int) -> int:
        response = self.command(f"readl 0x{address:x}")
        return int(response.split()[-1], 0)

    def write32(self, address: int, value: int) -> None:
        self.command(f"writel 0x{address:x} 0x{value:x}")

    def irq(self, number: int) -> int:
        # Match libqtest: complete a dummy operation to drain pending events.
        self.command("inb 0")
        return self.irq_levels.get(number, 0)

    def close(self) -> None:
        if self.proc.poll() is None:
            # libqtest also terminates QEMU with SIGTERM; there is no quit
            # command in the qtest wire protocol.
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired as error:
                self.proc.kill()
                _, stderr = self.proc.communicate(timeout=10)
                message = stderr.decode(errors="replace")
                raise RuntimeError(
                    "QEMU shutdown timed out:\n" + message
                ) from error
        stderr = self.proc.stderr.read().decode(errors="replace")
        if self.proc.returncode not in (0, -signal.SIGTERM):
            raise RuntimeError(
                f"QEMU exited with {self.proc.returncode}:\n{stderr}"
            )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    qemu = args.qemu.resolve()
    library = args.library.resolve()
    workdir = args.workdir.resolve()

    qtest = Qtest(qemu, library, workdir)
    try:
        qtest.command("irq_intercept_in /machine/peripheral/armv7m")
        assert qtest.read32(DEMO_BASE) == 0x53544D32, "MMIO identification"
        assert qtest.read32(DEMO_BASE + 0x0C) == 16_000_000, "clock input"

        ccr = qtest.read32(CCR_ADDR)
        qtest.write32(CCR_ADDR, ccr | CCR_DC)
        assert qtest.read32(CCR_ADDR) & CCR_DC == 0, "CCR.DC is RAZ/WI without controller"

        qtest.write32(DEMO_BASE + 0x04, 1)
        assert qtest.irq(0) == 1, "sysbus IRQ assertion"
        qtest.write32(DEMO_BASE + 0x04, 0)
        assert qtest.irq(0) == 0, "sysbus IRQ deassertion"

        qtest.write32(DEMO_BASE + 0x04, 4)
        assert qtest.read32(DEMO_BASE + 0x08) & 2, "GPIO loopback"
        assert qtest.irq(0) == 1, "GPIO-driven IRQ"
        qtest.write32(DEMO_BASE + 0x04, 0)
        assert qtest.read32(DEMO_BASE + 0x08) & 2 == 0, "GPIO input clear"

        qtest.write32(DEMO_BASE + 0x20, SRAM_BASE)
        qtest.write32(DEMO_BASE + 0x24, 0xDEADBEEF)
        qtest.write32(DEMO_BASE + 0x28, 1)
        assert qtest.read32(SRAM_BASE) == 0xDEADBEEF, "DMA write"
        qtest.write32(DEMO_BASE + 0x24, 0)
        qtest.write32(DEMO_BASE + 0x28, 0)
        assert qtest.read32(DEMO_BASE + 0x24) == 0xDEADBEEF, "DMA read"

        qtest.write32(DEMO_BASE + 0x10, 1000)
        qtest.command("clock_step 1001")
        assert qtest.read32(DEMO_BASE + 0x08) & 1, "virtual timer"
        assert qtest.irq(0) == 1, "timer-driven IRQ"
        qtest.write32(DEMO_BASE + 0x08, 1)
        assert qtest.irq(0) == 0, "interrupt acknowledgement"

        qtest.write32(DEMO_BASE + 0x04, 2)
        uart_output = qtest.uart_log.read_bytes()
        assert b"STM32 Rust extension\r\n" in uart_output, "UART write"
    finally:
        qtest.close()

    print("All chip extension runtime checks passed.")


if __name__ == "__main__":
    main()
