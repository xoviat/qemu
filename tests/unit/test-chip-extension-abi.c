// SPDX-License-Identifier: GPL-2.0-or-later

#include "qemu/osdep.h"
#include "qemu/chip-extension-abi.h"

#define ASSERT_FIELD_OFFSET(type, field, expected) \
    QEMU_BUILD_BUG_ON(offsetof(type, field) != (expected))

QEMU_BUILD_BUG_ON(QEMU_CHIP_EXTENSION_ABI_VERSION != 2);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionMmioRegion) != 24);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionPeripheralOps) !=
                  11 * sizeof(void *));
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionMemoryAccess) != 4);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionCacheOp) != 4);

#if INTPTR_MAX == INT64_MAX
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionMachineDesc) != 80);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionPeripheralDesc) != 176);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionCacheOps) != 40);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionHost) != 296);
ASSERT_FIELD_OFFSET(QemuChipExtensionMachineDesc, default_ram_size, 40);
ASSERT_FIELD_OFFSET(QemuChipExtensionMachineDesc, opaque, 64);
ASSERT_FIELD_OFFSET(QemuChipExtensionPeripheralDesc, input_clock_names, 48);
ASSERT_FIELD_OFFSET(QemuChipExtensionPeripheralDesc, output_clock_names, 64);
ASSERT_FIELD_OFFSET(QemuChipExtensionPeripheralDesc, ops, 88);
ASSERT_FIELD_OFFSET(QemuChipExtensionCacheOps, struct_size, 0);
ASSERT_FIELD_OFFSET(QemuChipExtensionCacheOps, read, 8);
ASSERT_FIELD_OFFSET(QemuChipExtensionCacheOps, write, 16);
ASSERT_FIELD_OFFSET(QemuChipExtensionCacheOps, set_enabled, 24);
ASSERT_FIELD_OFFSET(QemuChipExtensionCacheOps, maintenance, 32);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, machine_get_system_memory, 48);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, device_connect_irq, 160);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, device_connect_gpio, 168);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, clock_get_virtual_ns, 272);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, cache_create, 280);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, cache_region_new, 288);
#endif

int main(void)
{
    return 0;
}
