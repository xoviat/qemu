// SPDX-License-Identifier: GPL-2.0-or-later

use core::ffi::{c_char, c_void};
use qemu_chip_extension::{ffi, MachineInfo, Peripheral, PeripheralInfo};
use std::ffi::CStr;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};

static MACHINE_INIT_CALLED: AtomicBool = AtomicBool::new(false);
static LAST_MMIO_VALUE: AtomicU64 = AtomicU64::new(0);

unsafe fn string(value: *const c_char) -> &'static str {
    unsafe { CStr::from_ptr(value) }.to_str().unwrap()
}

unsafe extern "C" fn register_machine(
    desc: *const ffi::MachineDesc,
    error: *mut ffi::Error,
) -> i32 {
    let desc = unsafe { &*desc };
    assert_eq!(desc.struct_size as usize, size_of::<ffi::MachineDesc>());
    assert_eq!(unsafe { string(desc.name) }, "test-machine");
    let machine = ptr::NonNull::<c_void>::dangling().as_ptr() as *mut ffi::Machine;
    unsafe { desc.init.unwrap()(machine, desc.opaque, error) }
}

struct TestPeripheral;

impl Peripheral for TestPeripheral {
    fn mmio_read(&mut self, _region: u32, _offset: u64, _size: u32) -> u64 {
        0x1234_5678
    }

    fn mmio_write(&mut self, _region: u32, _offset: u64, value: u64, _size: u32) {
        LAST_MMIO_VALUE.store(value, Ordering::SeqCst);
    }
}

unsafe extern "C" fn register_peripheral(
    desc: *const ffi::PeripheralDesc,
    error: *mut ffi::Error,
) -> i32 {
    let desc = unsafe { &*desc };
    assert_eq!(desc.struct_size as usize, size_of::<ffi::PeripheralDesc>());
    assert_eq!(unsafe { string(desc.name) }, "test-peripheral");
    assert_eq!(desc.num_mmio_regions, 1);

    let device = ptr::NonNull::<c_void>::dangling().as_ptr() as *mut ffi::Device;
    let mut state = ptr::null_mut();
    let result = unsafe { desc.ops.realize.unwrap()(device, desc.opaque, &mut state, error) };
    assert_eq!(result, 0);
    assert!(!state.is_null());
    unsafe { desc.ops.reset.unwrap()(state) };
    assert_eq!(
        unsafe { desc.ops.mmio_read.unwrap()(state, 0, 0, 4) },
        0x1234_5678
    );
    unsafe { desc.ops.mmio_write.unwrap()(state, 0, 0, 0xfeed, 4) };
    unsafe { desc.ops.timer_fire.unwrap()(state, 0) };
    unsafe { desc.ops.unrealize.unwrap()(device, state) };
    0
}

fn host(version: u32) -> Box<ffi::Host> {
    // An all-zero Host is valid: every function pointer is an Option and None
    // has a zero representation.  Tests install only the functions they use.
    let mut host: Box<ffi::Host> = Box::new(unsafe { std::mem::zeroed() });
    host.abi_version = version;
    host.struct_size = size_of::<ffi::Host>() as u32;
    host.register_machine = Some(register_machine);
    host.register_peripheral = Some(register_peripheral);
    host
}

#[test]
fn registration_and_callbacks_round_trip() {
    let host = Box::leak(host(ffi::ABI_VERSION));
    let result = unsafe {
        qemu_chip_extension::entry(host, |registry| {
            registry.machine(MachineInfo::new("test-machine", "test", "test-cpu"), |_| {
                MACHINE_INIT_CALLED.store(true, Ordering::SeqCst);
                Ok(())
            })?;
            let mut info = PeripheralInfo::new("test-peripheral", "test");
            info.mmio_regions
                .push(qemu_chip_extension::MmioRegion::new(0x100));
            registry.peripheral(info, |_| Ok(TestPeripheral))?;
            Ok(())
        })
    };
    assert_eq!(result, 0);
    assert!(MACHINE_INIT_CALLED.load(Ordering::SeqCst));
    assert_eq!(LAST_MMIO_VALUE.load(Ordering::SeqCst), 0xfeed);
}

#[test]
fn incompatible_host_is_rejected() {
    let host = host(ffi::ABI_VERSION + 1);
    let result = unsafe { qemu_chip_extension::entry(&*host, |_| Ok(())) };
    assert_eq!(result, -1);
}
