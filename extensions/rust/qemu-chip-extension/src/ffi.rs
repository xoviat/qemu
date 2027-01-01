// SPDX-License-Identifier: GPL-2.0-or-later
//! Raw declarations matching `include/qemu/chip-extension-abi.h`.
//!
//! Prefer the safe wrapper at the crate root.  These declarations are public
//! so extension authors can audit the boundary and add ABI compatibility
//! checks without depending on QEMU's internal Rust bindings.

use core::ffi::{c_char, c_void};

pub const ABI_VERSION: u32 = 2;
pub const ENTRY_SYMBOL: &str = "qemu_chip_extension_entry";

macro_rules! opaque_handle {
    ($name:ident) => {
        #[repr(C)]
        pub struct $name {
            _private: [u8; 0],
        }
    };
}

opaque_handle!(Machine);
opaque_handle!(Device);
opaque_handle!(Memory);
opaque_handle!(Clock);
opaque_handle!(Timer);
opaque_handle!(Cache);

pub type ErrorSet = unsafe extern "C" fn(opaque: *mut c_void, message: *const c_char);

#[repr(C)]
pub struct Error {
    pub opaque: *mut c_void,
    pub set: Option<ErrorSet>,
}

#[derive(Clone, Copy)]
#[repr(C)]
pub struct MmioRegion {
    pub size: u64,
    pub min_access_size: u32,
    pub max_access_size: u32,
    pub unaligned: bool,
}

pub type MachineInit =
    unsafe extern "C" fn(machine: *mut Machine, opaque: *mut c_void, error: *mut Error) -> i32;

#[repr(C)]
pub struct MachineDesc {
    pub struct_size: u32,
    pub name: *const c_char,
    pub description: *const c_char,
    pub default_cpu_type: *const c_char,
    pub default_ram_id: *const c_char,
    pub default_ram_size: u64,
    pub min_cpus: u32,
    pub default_cpus: u32,
    pub max_cpus: u32,
    pub no_serial: bool,
    pub no_parallel: bool,
    pub no_floppy: bool,
    pub no_cdrom: bool,
    pub opaque: *mut c_void,
    pub init: Option<MachineInit>,
}

pub type PeripheralRealize = unsafe extern "C" fn(
    device: *mut Device,
    class_opaque: *mut c_void,
    state: *mut *mut c_void,
    error: *mut Error,
) -> i32;
pub type PeripheralUnrealize = unsafe extern "C" fn(device: *mut Device, state: *mut c_void);
pub type PeripheralReset = unsafe extern "C" fn(state: *mut c_void);
pub type MmioRead =
    unsafe extern "C" fn(state: *mut c_void, region: u32, offset: u64, size: u32) -> u64;
pub type MmioWrite =
    unsafe extern "C" fn(state: *mut c_void, region: u32, offset: u64, value: u64, size: u32);
pub type GpioInput = unsafe extern "C" fn(state: *mut c_void, line: u32, level: i32);
pub type ClockInput = unsafe extern "C" fn(state: *mut c_void, clock: u32);
pub type UartCanRead = unsafe extern "C" fn(state: *mut c_void, port: u32) -> i32;
pub type UartRead =
    unsafe extern "C" fn(state: *mut c_void, port: u32, buffer: *mut u8, size: i32) -> i32;
pub type UartEvent = unsafe extern "C" fn(state: *mut c_void, port: u32, event: i32);
pub type TimerFire = unsafe extern "C" fn(state: *mut c_void, timer_id: u32);

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(C)]
pub enum MemoryAccess {
    Cpu = 0,
    Dma = 1,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(C)]
pub enum CacheOp {
    Clean = 0,
    Invalidate = 1,
    CleanInvalidate = 2,
    CleanSetWay = 3,
    InvalidateSetWay = 4,
    CleanInvalidateSetWay = 5,
}

pub type CacheRead = unsafe extern "C" fn(
    state: *mut c_void,
    region: u32,
    offset: u64,
    size: u32,
    access: MemoryAccess,
) -> u64;
pub type CacheWrite = unsafe extern "C" fn(
    state: *mut c_void,
    region: u32,
    offset: u64,
    value: u64,
    size: u32,
    access: MemoryAccess,
);
pub type CacheSetEnabled = unsafe extern "C" fn(state: *mut c_void, enabled: bool, secure: bool);
pub type CacheMaintenance =
    unsafe extern "C" fn(state: *mut c_void, op: CacheOp, address: u64, secure: bool) -> i32;

#[derive(Clone, Copy)]
#[repr(C)]
pub struct CacheOps {
    pub struct_size: u32,
    pub read: Option<CacheRead>,
    pub write: Option<CacheWrite>,
    pub set_enabled: Option<CacheSetEnabled>,
    pub maintenance: Option<CacheMaintenance>,
}

#[derive(Clone, Copy)]
#[repr(C)]
pub struct PeripheralOps {
    pub realize: Option<PeripheralRealize>,
    pub unrealize: Option<PeripheralUnrealize>,
    pub reset: Option<PeripheralReset>,
    pub mmio_read: Option<MmioRead>,
    pub mmio_write: Option<MmioWrite>,
    pub gpio_input: Option<GpioInput>,
    pub clock_input: Option<ClockInput>,
    pub uart_can_read: Option<UartCanRead>,
    pub uart_read: Option<UartRead>,
    pub uart_event: Option<UartEvent>,
    pub timer_fire: Option<TimerFire>,
}

#[repr(C)]
pub struct PeripheralDesc {
    pub struct_size: u32,
    pub name: *const c_char,
    pub description: *const c_char,
    pub mmio_regions: *const MmioRegion,
    pub num_mmio_regions: u32,
    pub num_irqs: u32,
    pub num_gpio_inputs: u32,
    pub num_gpio_outputs: u32,
    pub input_clock_names: *const *const c_char,
    pub num_input_clocks: u32,
    pub output_clock_names: *const *const c_char,
    pub num_output_clocks: u32,
    pub num_uarts: u32,
    pub opaque: *mut c_void,
    pub ops: PeripheralOps,
}

#[repr(C)]
pub struct Host {
    pub abi_version: u32,
    pub struct_size: u32,

    pub register_machine:
        Option<unsafe extern "C" fn(desc: *const MachineDesc, error: *mut Error) -> i32>,
    pub register_peripheral:
        Option<unsafe extern "C" fn(desc: *const PeripheralDesc, error: *mut Error) -> i32>,

    pub machine_get_cpu_type: Option<unsafe extern "C" fn(machine: *mut Machine) -> *const c_char>,
    pub machine_get_kernel_filename:
        Option<unsafe extern "C" fn(machine: *mut Machine) -> *const c_char>,
    pub machine_get_ram: Option<unsafe extern "C" fn(machine: *mut Machine) -> *mut Memory>,
    pub machine_get_system_memory:
        Option<unsafe extern "C" fn(machine: *mut Machine) -> *mut Memory>,

    pub memory_new_ram: Option<
        unsafe extern "C" fn(
            machine: *mut Machine,
            name: *const c_char,
            size: u64,
            error: *mut Error,
        ) -> *mut Memory,
    >,
    pub memory_new_rom: Option<
        unsafe extern "C" fn(
            machine: *mut Machine,
            name: *const c_char,
            size: u64,
            error: *mut Error,
        ) -> *mut Memory,
    >,
    pub memory_new_alias: Option<
        unsafe extern "C" fn(
            machine: *mut Machine,
            name: *const c_char,
            original: *mut Memory,
            offset: u64,
            size: u64,
            error: *mut Error,
        ) -> *mut Memory,
    >,
    pub memory_map: Option<unsafe extern "C" fn(memory: *mut Memory, address: u64) -> i32>,

    pub clock_new: Option<
        unsafe extern "C" fn(machine: *mut Machine, name: *const c_char, hz: u32) -> *mut Clock,
    >,

    pub device_new: Option<
        unsafe extern "C" fn(
            machine: *mut Machine,
            type_: *const c_char,
            name: *const c_char,
            error: *mut Error,
        ) -> *mut Device,
    >,
    pub device_set_int: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            property: *const c_char,
            value: i64,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_set_uint: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            property: *const c_char,
            value: u64,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_set_bool: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            property: *const c_char,
            value: bool,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_set_string: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            property: *const c_char,
            value: *const c_char,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_set_memory: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            property: *const c_char,
            memory: *mut Memory,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_realize: Option<unsafe extern "C" fn(device: *mut Device, error: *mut Error) -> i32>,
    pub device_mmio_map: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            region: u32,
            address: u64,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_connect_irq: Option<
        unsafe extern "C" fn(
            source: *mut Device,
            source_line: u32,
            target: *mut Device,
            target_line: u32,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_connect_gpio: Option<
        unsafe extern "C" fn(
            source: *mut Device,
            source_line: u32,
            target: *mut Device,
            target_line: u32,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_connect_clock: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            input_name: *const c_char,
            source: *mut Clock,
            error: *mut Error,
        ) -> i32,
    >,

    pub device_attach_uart: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            port: u32,
            serial_index: u32,
            error: *mut Error,
        ) -> i32,
    >,
    pub device_uart_write: Option<
        unsafe extern "C" fn(device: *mut Device, port: u32, buffer: *const u8, size: i32) -> i32,
    >,

    pub device_set_irq: Option<unsafe extern "C" fn(device: *mut Device, line: u32, level: i32)>,
    pub device_set_gpio: Option<unsafe extern "C" fn(device: *mut Device, line: u32, level: i32)>,
    pub device_clock_get_hz:
        Option<unsafe extern "C" fn(device: *mut Device, name: *const c_char) -> u32>,
    pub device_clock_set_hz:
        Option<unsafe extern "C" fn(device: *mut Device, name: *const c_char, hz: u32)>,

    pub device_dma_read: Option<
        unsafe extern "C" fn(device: *mut Device, address: u64, buffer: *mut u8, size: u32) -> i32,
    >,
    pub device_dma_write: Option<
        unsafe extern "C" fn(
            device: *mut Device,
            address: u64,
            buffer: *const u8,
            size: u32,
        ) -> i32,
    >,

    pub timer_new: Option<unsafe extern "C" fn(device: *mut Device, timer_id: u32) -> *mut Timer>,
    pub timer_mod_after_ns: Option<unsafe extern "C" fn(timer: *mut Timer, delay_ns: u64)>,
    pub timer_cancel: Option<unsafe extern "C" fn(timer: *mut Timer)>,
    pub clock_get_virtual_ns: Option<unsafe extern "C" fn() -> i64>,

    pub cache_create: Option<
        unsafe extern "C" fn(
            machine: *mut Machine,
            name: *const c_char,
            state: *mut c_void,
            ops: *const CacheOps,
            error: *mut Error,
        ) -> *mut Cache,
    >,
    pub cache_region_new: Option<
        unsafe extern "C" fn(
            cache: *mut Cache,
            name: *const c_char,
            region: u32,
            size: u64,
            error: *mut Error,
        ) -> *mut Memory,
    >,
}

pub type Entry = unsafe extern "C" fn(host: *const Host) -> i32;
