#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the Cortex-M7 cache demo extension through QEMU's qtest protocol."""

import argparse
from pathlib import Path

from test_qemu import Qtest


DEMO_BASE = 0x40000000
SRAM_BASE = 0x20000000
CCR_ADDR = 0xE000ED14
CCR_DC = 1 << 16
DCCMVAC = 0xE000EF68
DCCIMVAC = 0xE000EF70
DCISW = 0xE000EF60

OLD_VALUE = 0xDEADBEEF
CPU_VALUE = 0x12345678
DMA_VALUE = 0xCAFEBABE


def dma_read(qtest: Qtest, address: int) -> int:
    qtest.write32(DEMO_BASE + 0x20, address)
    qtest.write32(DEMO_BASE + 0x24, 0)
    qtest.write32(DEMO_BASE + 0x28, 0)
    return qtest.read32(DEMO_BASE + 0x24)


def dma_write(qtest: Qtest, address: int, value: int) -> None:
    qtest.write32(DEMO_BASE + 0x20, address)
    qtest.write32(DEMO_BASE + 0x24, value)
    qtest.write32(DEMO_BASE + 0x28, 1)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    qemu = args.qemu.resolve()
    library = args.library.resolve()
    workdir = args.workdir.resolve()

    qtest = Qtest(qemu, library, workdir, machine="rust-stm32m7-cache-demo")
    try:
        assert qtest.read32(DEMO_BASE) == 0x53544D32, "MMIO identification"

        # Seed backing SRAM with an older value while D-cache is still off.
        dma_write(qtest, SRAM_BASE, OLD_VALUE)
        assert qtest.read32(SRAM_BASE) == OLD_VALUE, "initial SRAM backing"

        # 1. Enable D-cache through CCR.DC.
        ccr = qtest.read32(CCR_ADDR)
        qtest.write32(CCR_ADDR, ccr | CCR_DC)
        assert qtest.read32(CCR_ADDR) & CCR_DC, "CCR.DC enable"

        # 2. CPU-write a new value to cacheable SRAM.
        qtest.write32(SRAM_BASE, CPU_VALUE)

        # 3. Extension DMA still observes the older backing value.
        assert dma_read(qtest, SRAM_BASE) == OLD_VALUE, "dirty cache hides CPU write"

        # 4. Clean the SRAM line by MVA.
        qtest.write32(DCCMVAC, SRAM_BASE)

        # 5. DMA now observes the cleaned CPU value.
        assert dma_read(qtest, SRAM_BASE) == CPU_VALUE, "clean makes CPU write visible"

        # 6. DMA-write a second value directly into SRAM backing.
        dma_write(qtest, SRAM_BASE, DMA_VALUE)

        # 7. CPU read still hits the valid cache line with the older CPU value.
        assert qtest.read32(SRAM_BASE) == CPU_VALUE, "valid cache line hides DMA write"

        # 8. Clean-and-invalidate the SRAM line by MVA.
        qtest.write32(DCCIMVAC, SRAM_BASE)

        # 9. CPU read now refills from backing and observes the DMA value.
        assert qtest.read32(SRAM_BASE) == DMA_VALUE, "invalidation exposes DMA write"

        # Unsupported set/way maintenance must not crash QEMU.
        qtest.write32(DCISW, 0)
        assert qtest.read32(DEMO_BASE) == 0x53544D32, "alive after set/way op"
    finally:
        qtest.close()

    print("All chip extension cache coherence checks passed.")


if __name__ == "__main__":
    main()
