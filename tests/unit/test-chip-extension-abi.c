// SPDX-License-Identifier: GPL-2.0-or-later

#include "qemu/osdep.h"
#include "qemu/chip-extension-abi.h"

#define ASSERT_FIELD_OFFSET(type, field, expected) \
    QEMU_BUILD_BUG_ON(offsetof(type, field) != (expected))

QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionMmioRegion) != 24);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionPeripheralOps) !=
                  11 * sizeof(void *));

#if INTPTR_MAX == INT64_MAX
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionMachineDesc) != 80);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionPeripheralDesc) != 176);
QEMU_BUILD_BUG_ON(sizeof(QemuChipExtensionHost) != 280);
ASSERT_FIELD_OFFSET(QemuChipExtensionMachineDesc, default_ram_size, 40);
ASSERT_FIELD_OFFSET(QemuChipExtensionMachineDesc, opaque, 64);
ASSERT_FIELD_OFFSET(QemuChipExtensionPeripheralDesc, input_clock_names, 48);
ASSERT_FIELD_OFFSET(QemuChipExtensionPeripheralDesc, output_clock_names, 64);
ASSERT_FIELD_OFFSET(QemuChipExtensionPeripheralDesc, ops, 88);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, machine_get_system_memory, 48);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, device_connect_irq, 160);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, device_connect_gpio, 168);
ASSERT_FIELD_OFFSET(QemuChipExtensionHost, clock_get_virtual_ns, 272);
#endif

int main(void)
{
    return 0;
}
