// SPDX-License-Identifier: GPL-2.0-or-later

use qemu_chip_extension::ffi;
use std::mem::{offset_of, size_of};

#[test]
fn scalar_abi_layout_matches_c_header() {
    assert_eq!(ffi::ABI_VERSION, 2);
    assert_eq!(size_of::<ffi::Error>(), 2 * size_of::<usize>());
    assert_eq!(size_of::<ffi::MmioRegion>(), 24);
    assert_eq!(offset_of!(ffi::MmioRegion, size), 0);
    assert_eq!(offset_of!(ffi::MmioRegion, min_access_size), 8);
    assert_eq!(offset_of!(ffi::MmioRegion, max_access_size), 12);
    assert_eq!(offset_of!(ffi::MmioRegion, unaligned), 16);
    assert_eq!(size_of::<ffi::PeripheralOps>(), 11 * size_of::<usize>());
    assert_eq!(size_of::<ffi::MemoryAccess>(), 4);
    assert_eq!(size_of::<ffi::CacheOp>(), 4);
}

#[cfg(target_pointer_width = "64")]
#[test]
fn descriptor_and_host_layout_matches_64_bit_c_abi() {
    assert_eq!(size_of::<ffi::MachineDesc>(), 80);
    assert_eq!(offset_of!(ffi::MachineDesc, name), 8);
    assert_eq!(offset_of!(ffi::MachineDesc, default_ram_size), 40);
    assert_eq!(offset_of!(ffi::MachineDesc, min_cpus), 48);
    assert_eq!(offset_of!(ffi::MachineDesc, no_serial), 60);
    assert_eq!(offset_of!(ffi::MachineDesc, opaque), 64);
    assert_eq!(offset_of!(ffi::MachineDesc, init), 72);

    assert_eq!(size_of::<ffi::PeripheralDesc>(), 176);
    assert_eq!(offset_of!(ffi::PeripheralDesc, name), 8);
    assert_eq!(offset_of!(ffi::PeripheralDesc, mmio_regions), 24);
    assert_eq!(offset_of!(ffi::PeripheralDesc, num_mmio_regions), 32);
    assert_eq!(offset_of!(ffi::PeripheralDesc, input_clock_names), 48);
    assert_eq!(offset_of!(ffi::PeripheralDesc, output_clock_names), 64);
    assert_eq!(offset_of!(ffi::PeripheralDesc, opaque), 80);
    assert_eq!(offset_of!(ffi::PeripheralDesc, ops), 88);

    assert_eq!(size_of::<ffi::CacheOps>(), 40);
    assert_eq!(offset_of!(ffi::CacheOps, struct_size), 0);
    assert_eq!(offset_of!(ffi::CacheOps, read), 8);
    assert_eq!(offset_of!(ffi::CacheOps, write), 16);
    assert_eq!(offset_of!(ffi::CacheOps, set_enabled), 24);
    assert_eq!(offset_of!(ffi::CacheOps, maintenance), 32);

    assert_eq!(size_of::<ffi::Host>(), 296);
    assert_eq!(offset_of!(ffi::Host, register_machine), 8);
    assert_eq!(offset_of!(ffi::Host, machine_get_system_memory), 48);
    assert_eq!(offset_of!(ffi::Host, device_connect_irq), 160);
    assert_eq!(offset_of!(ffi::Host, device_connect_gpio), 168);
    assert_eq!(offset_of!(ffi::Host, clock_get_virtual_ns), 272);
    assert_eq!(offset_of!(ffi::Host, cache_create), 280);
    assert_eq!(offset_of!(ffi::Host, cache_region_new), 288);
}
