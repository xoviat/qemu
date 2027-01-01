// SPDX-License-Identifier: GPL-2.0-or-later
//! Rust wrapper for QEMU chip and board extension dynamic libraries.
//!
//! This crate is intended to be linked **only into extension `cdylib`s**.
//! It does not link to QEMU and does not use QEMU's internal Rust bindings.
//! The canonical interface is `include/qemu/chip-extension-abi.h`.
//!
//! All handles are main-thread-only.  Calls into QEMU must occur from an
//! extension callback while QEMU holds the BQL.  Save/restore migration is not
//! part of ABI version 2.

#![deny(unsafe_op_in_unsafe_fn)]

pub mod cache;
pub mod ffi;

pub use cache::{CacheController, FunctionalCache};
pub use ffi::{CacheOp, MemoryAccess};

use core::ffi::{c_char, c_void};
use std::ffi::{CStr, CString};
use std::fmt;
use std::marker::PhantomData;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr::{self, NonNull};
use std::rc::Rc;

/// Error reported by the wrapper or returned by a QEMU host function.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct ExtensionError {
    message: String,
}

impl ExtensionError {
    pub fn new(message: impl Into<String>) -> Self {
        Self {
            message: message.into(),
        }
    }

    pub fn message(&self) -> &str {
        &self.message
    }
}

impl fmt::Display for ExtensionError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for ExtensionError {}

pub type Result<T> = std::result::Result<T, ExtensionError>;
pub type DmaResult = std::result::Result<(), i32>;

fn cstring(value: &str) -> Result<CString> {
    CString::new(value).map_err(|_| ExtensionError::new("string contains an interior NUL"))
}

unsafe extern "C" fn rust_error_set(opaque: *mut c_void, message: *const c_char) {
    if opaque.is_null() || message.is_null() {
        return;
    }
    let error = unsafe { &mut *(opaque as *mut ExtensionError) };
    error.message = unsafe { CStr::from_ptr(message) }
        .to_string_lossy()
        .into_owned();
}

fn call_with_error(f: impl FnOnce(&mut ffi::Error) -> i32) -> Result<()> {
    let mut message = ExtensionError::new("QEMU operation failed");
    let mut error = ffi::Error {
        opaque: &mut message as *mut ExtensionError as *mut c_void,
        set: Some(rust_error_set),
    };
    if f(&mut error) == 0 {
        Ok(())
    } else {
        Err(message)
    }
}

fn pointer_with_error<T>(f: impl FnOnce(&mut ffi::Error) -> *mut T) -> Result<NonNull<T>> {
    let mut message = ExtensionError::new("QEMU operation failed");
    let mut error = ffi::Error {
        opaque: &mut message as *mut ExtensionError as *mut c_void,
        set: Some(rust_error_set),
    };
    NonNull::new(f(&mut error)).ok_or(message)
}

fn set_foreign_error(error: *mut ffi::Error, message: &str) {
    let Some(error) = (unsafe { error.as_mut() }) else {
        return;
    };
    let Some(set) = error.set else {
        return;
    };
    let sanitized = message.replace('\0', "\\0");
    if let Ok(message) = CString::new(sanitized) {
        unsafe { set(error.opaque, message.as_ptr()) };
    }
}

fn panic_error() -> ExtensionError {
    ExtensionError::new("Rust extension callback panicked")
}

/// Static machine metadata supplied during registration.
pub struct MachineInfo<'a> {
    pub name: &'a str,
    pub description: &'a str,
    pub default_cpu_type: &'a str,
    pub default_ram_id: Option<&'a str>,
    pub default_ram_size: u64,
    pub min_cpus: u32,
    pub default_cpus: u32,
    pub max_cpus: u32,
    pub no_serial: bool,
    pub no_parallel: bool,
    pub no_floppy: bool,
    pub no_cdrom: bool,
}

impl<'a> MachineInfo<'a> {
    pub fn new(name: &'a str, description: &'a str, default_cpu_type: &'a str) -> Self {
        Self {
            name,
            description,
            default_cpu_type,
            default_ram_id: None,
            default_ram_size: 0,
            min_cpus: 1,
            default_cpus: 1,
            max_cpus: 1,
            no_serial: false,
            no_parallel: true,
            no_floppy: true,
            no_cdrom: true,
        }
    }
}

/// Guest-visible MMIO region layout and access constraints.
#[derive(Clone, Copy, Debug)]
pub struct MmioRegion {
    pub size: u64,
    pub min_access_size: u32,
    pub max_access_size: u32,
    pub unaligned: bool,
}

impl MmioRegion {
    pub fn new(size: u64) -> Self {
        Self {
            size,
            min_access_size: 1,
            max_access_size: 4,
            unaligned: false,
        }
    }

    fn as_ffi(&self) -> ffi::MmioRegion {
        ffi::MmioRegion {
            size: self.size,
            min_access_size: self.min_access_size,
            max_access_size: self.max_access_size,
            unaligned: self.unaligned,
        }
    }
}

/// Static peripheral metadata supplied during registration.
pub struct PeripheralInfo<'a> {
    pub name: &'a str,
    pub description: &'a str,
    pub mmio_regions: Vec<MmioRegion>,
    pub num_irqs: u32,
    pub num_gpio_inputs: u32,
    pub num_gpio_outputs: u32,
    pub input_clock_names: Vec<&'a str>,
    pub output_clock_names: Vec<&'a str>,
    pub num_uarts: u32,
}

impl<'a> PeripheralInfo<'a> {
    pub fn new(name: &'a str, description: &'a str) -> Self {
        Self {
            name,
            description,
            mmio_regions: Vec::new(),
            num_irqs: 0,
            num_gpio_inputs: 0,
            num_gpio_outputs: 0,
            input_clock_names: Vec::new(),
            output_clock_names: Vec::new(),
            num_uarts: 0,
        }
    }
}

/// Extension-provided peripheral behavior.
///
/// The factory passed to [`Registry::peripheral`] creates one value per device
/// instance.  QEMU drops the value through the unrealize callback.
pub trait Peripheral: 'static {
    fn reset(&mut self) {}

    fn mmio_read(&mut self, _region: u32, _offset: u64, _size: u32) -> u64 {
        0
    }

    fn mmio_write(&mut self, _region: u32, _offset: u64, _value: u64, _size: u32) {}

    fn gpio_input(&mut self, _line: u32, _level: i32) {}

    fn clock_input(&mut self, _clock: u32) {}

    fn uart_can_read(&mut self, _port: u32) -> i32 {
        0
    }

    fn uart_read(&mut self, _port: u32, _buffer: &mut [u8]) -> i32 {
        0
    }

    fn uart_event(&mut self, _port: u32, _event: i32) {}

    fn timer_fire(&mut self, _timer_id: u32) {}
}

/// Registry passed to the dynamic library entry point.
#[derive(Clone, Copy)]
pub struct Registry {
    host: &'static ffi::Host,
    _not_send: PhantomData<Rc<()>>,
}

impl Registry {
    /// # Safety
    ///
    /// `host` must point to a QEMU-provided host table which remains alive for
    /// the duration of this process.
    unsafe fn from_ptr(host: *const ffi::Host) -> Result<Self> {
        let host = unsafe { host.as_ref() }
            .ok_or_else(|| ExtensionError::new("QEMU passed a null host table"))?;
        if host.abi_version != ffi::ABI_VERSION {
            return Err(ExtensionError::new(format!(
                "unsupported ABI version {} (expected {})",
                host.abi_version,
                ffi::ABI_VERSION
            )));
        }
        if (host.struct_size as usize) < std::mem::size_of::<ffi::Host>() {
            return Err(ExtensionError::new(
                "QEMU host table is smaller than ABI v2",
            ));
        }
        Ok(Self {
            host,
            _not_send: PhantomData,
        })
    }

    /// Register a machine and its board-construction callback.
    pub fn machine<F>(&self, info: MachineInfo<'_>, init: F) -> Result<()>
    where
        F: FnMut(MachineContext) -> Result<()> + 'static,
    {
        let register = self
            .host
            .register_machine
            .ok_or_else(|| ExtensionError::new("host lacks register_machine"))?;
        let name = cstring(info.name)?;
        let description = cstring(info.description)?;
        let cpu_type = cstring(info.default_cpu_type)?;
        let ram_id = info.default_ram_id.map(cstring).transpose()?;
        let registration = Box::new(MachineRegistration {
            host: self.host,
            init: Box::new(init),
        });
        let opaque = Box::into_raw(registration);
        let desc = ffi::MachineDesc {
            struct_size: std::mem::size_of::<ffi::MachineDesc>() as u32,
            name: name.as_ptr(),
            description: description.as_ptr(),
            default_cpu_type: cpu_type.as_ptr(),
            default_ram_id: ram_id.as_ref().map_or(ptr::null(), |s| s.as_ptr()),
            default_ram_size: info.default_ram_size,
            min_cpus: info.min_cpus,
            default_cpus: info.default_cpus,
            max_cpus: info.max_cpus,
            no_serial: info.no_serial,
            no_parallel: info.no_parallel,
            no_floppy: info.no_floppy,
            no_cdrom: info.no_cdrom,
            opaque: opaque as *mut c_void,
            init: Some(machine_init_trampoline),
        };
        let result = call_with_error(|error| unsafe { register(&desc, error) });
        if result.is_err() {
            unsafe { drop(Box::from_raw(opaque)) };
        }
        result
    }

    /// Register a peripheral type and a factory for its instances.
    pub fn peripheral<P, F>(&self, info: PeripheralInfo<'_>, factory: F) -> Result<()>
    where
        P: Peripheral,
        F: FnMut(Device) -> Result<P> + 'static,
    {
        let register = self
            .host
            .register_peripheral
            .ok_or_else(|| ExtensionError::new("host lacks register_peripheral"))?;
        let name = cstring(info.name)?;
        let description = cstring(info.description)?;
        let regions: Vec<_> = info.mmio_regions.iter().map(MmioRegion::as_ffi).collect();
        let input_clocks: Vec<_> = info
            .input_clock_names
            .iter()
            .map(|name| cstring(name))
            .collect::<Result<_>>()?;
        let output_clocks: Vec<_> = info
            .output_clock_names
            .iter()
            .map(|name| cstring(name))
            .collect::<Result<_>>()?;
        let input_clock_ptrs: Vec<_> = input_clocks.iter().map(|s| s.as_ptr()).collect();
        let output_clock_ptrs: Vec<_> = output_clocks.iter().map(|s| s.as_ptr()).collect();
        let registration = Box::new(PeripheralRegistration::<P, F> {
            host: self.host,
            factory,
            _peripheral: PhantomData,
        });
        let opaque = Box::into_raw(registration);
        let desc = ffi::PeripheralDesc {
            struct_size: std::mem::size_of::<ffi::PeripheralDesc>() as u32,
            name: name.as_ptr(),
            description: description.as_ptr(),
            mmio_regions: if regions.is_empty() {
                ptr::null()
            } else {
                regions.as_ptr()
            },
            num_mmio_regions: regions.len() as u32,
            num_irqs: info.num_irqs,
            num_gpio_inputs: info.num_gpio_inputs,
            num_gpio_outputs: info.num_gpio_outputs,
            input_clock_names: if input_clock_ptrs.is_empty() {
                ptr::null()
            } else {
                input_clock_ptrs.as_ptr()
            },
            num_input_clocks: input_clock_ptrs.len() as u32,
            output_clock_names: if output_clock_ptrs.is_empty() {
                ptr::null()
            } else {
                output_clock_ptrs.as_ptr()
            },
            num_output_clocks: output_clock_ptrs.len() as u32,
            num_uarts: info.num_uarts,
            opaque: opaque as *mut c_void,
            ops: ffi::PeripheralOps {
                realize: Some(peripheral_realize_trampoline::<P, F>),
                unrealize: Some(peripheral_unrealize_trampoline::<P>),
                reset: Some(peripheral_reset_trampoline::<P>),
                mmio_read: Some(peripheral_mmio_read_trampoline::<P>),
                mmio_write: Some(peripheral_mmio_write_trampoline::<P>),
                gpio_input: Some(peripheral_gpio_input_trampoline::<P>),
                clock_input: Some(peripheral_clock_input_trampoline::<P>),
                uart_can_read: Some(peripheral_uart_can_read_trampoline::<P>),
                uart_read: Some(peripheral_uart_read_trampoline::<P>),
                uart_event: Some(peripheral_uart_event_trampoline::<P>),
                timer_fire: Some(peripheral_timer_fire_trampoline::<P>),
            },
        };
        let result = call_with_error(|error| unsafe { register(&desc, error) });
        if result.is_err() {
            unsafe { drop(Box::from_raw(opaque)) };
        }
        result
    }

    pub fn virtual_time_ns(&self) -> i64 {
        self.host
            .clock_get_virtual_ns
            .map(|clock| unsafe { clock() })
            .unwrap_or(0)
    }
}

struct MachineRegistration {
    host: &'static ffi::Host,
    init: Box<dyn FnMut(MachineContext) -> Result<()>>,
}

unsafe extern "C" fn machine_init_trampoline(
    machine: *mut ffi::Machine,
    opaque: *mut c_void,
    error: *mut ffi::Error,
) -> i32 {
    let outcome = catch_unwind(AssertUnwindSafe(|| {
        let registration = unsafe { &mut *(opaque as *mut MachineRegistration) };
        let context = MachineContext {
            raw: NonNull::new(machine).expect("QEMU passed a null machine"),
            host: registration.host,
            _not_send: PhantomData,
        };
        (registration.init)(context)
    }));
    match outcome {
        Ok(Ok(())) => 0,
        Ok(Err(callback_error)) => {
            set_foreign_error(error, callback_error.message());
            -1
        }
        Err(_) => {
            set_foreign_error(error, panic_error().message());
            -1
        }
    }
}

struct PeripheralRegistration<P, F> {
    host: &'static ffi::Host,
    factory: F,
    _peripheral: PhantomData<fn() -> P>,
}

unsafe extern "C" fn peripheral_realize_trampoline<P, F>(
    device: *mut ffi::Device,
    opaque: *mut c_void,
    state: *mut *mut c_void,
    error: *mut ffi::Error,
) -> i32
where
    P: Peripheral,
    F: FnMut(Device) -> Result<P> + 'static,
{
    let outcome = catch_unwind(AssertUnwindSafe(|| {
        let registration = unsafe { &mut *(opaque as *mut PeripheralRegistration<P, F>) };
        let device = Device::new(registration.host, device)
            .ok_or_else(|| ExtensionError::new("QEMU passed a null peripheral"))?;
        let peripheral = (registration.factory)(device)?;
        let state_ptr = Box::into_raw(Box::new(peripheral));
        unsafe { *state = state_ptr as *mut c_void };
        Ok::<(), ExtensionError>(())
    }));
    match outcome {
        Ok(Ok(())) => 0,
        Ok(Err(callback_error)) => {
            set_foreign_error(error, callback_error.message());
            -1
        }
        Err(_) => {
            set_foreign_error(error, panic_error().message());
            -1
        }
    }
}

unsafe extern "C" fn peripheral_unrealize_trampoline<P: Peripheral>(
    _device: *mut ffi::Device,
    state: *mut c_void,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !state.is_null() {
            unsafe { drop(Box::from_raw(state as *mut P)) };
        }
    }));
}

unsafe extern "C" fn peripheral_reset_trampoline<P: Peripheral>(state: *mut c_void) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if let Some(peripheral) = unsafe { (state as *mut P).as_mut() } {
            peripheral.reset();
        }
    }));
}

unsafe extern "C" fn peripheral_mmio_read_trampoline<P: Peripheral>(
    state: *mut c_void,
    region: u32,
    offset: u64,
    size: u32,
) -> u64 {
    catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.mmio_read(region, offset, size)
    }))
    .unwrap_or(0)
}

unsafe extern "C" fn peripheral_mmio_write_trampoline<P: Peripheral>(
    state: *mut c_void,
    region: u32,
    offset: u64,
    value: u64,
    size: u32,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.mmio_write(region, offset, value, size);
    }));
}

unsafe extern "C" fn peripheral_gpio_input_trampoline<P: Peripheral>(
    state: *mut c_void,
    line: u32,
    level: i32,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.gpio_input(line, level);
    }));
}

unsafe extern "C" fn peripheral_clock_input_trampoline<P: Peripheral>(
    state: *mut c_void,
    clock: u32,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.clock_input(clock);
    }));
}

unsafe extern "C" fn peripheral_uart_can_read_trampoline<P: Peripheral>(
    state: *mut c_void,
    port: u32,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.uart_can_read(port)
    }))
    .unwrap_or(0)
}

unsafe extern "C" fn peripheral_uart_read_trampoline<P: Peripheral>(
    state: *mut c_void,
    port: u32,
    buffer: *mut u8,
    size: i32,
) -> i32 {
    if size < 0 || (size > 0 && buffer.is_null()) {
        return 0;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let buffer = if size == 0 {
            &mut []
        } else {
            unsafe { std::slice::from_raw_parts_mut(buffer, size as usize) }
        };
        unsafe { &mut *(state as *mut P) }.uart_read(port, buffer)
    }))
    .unwrap_or(0)
}

unsafe extern "C" fn peripheral_uart_event_trampoline<P: Peripheral>(
    state: *mut c_void,
    port: u32,
    event: i32,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.uart_event(port, event);
    }));
}

unsafe extern "C" fn peripheral_timer_fire_trampoline<P: Peripheral>(
    state: *mut c_void,
    timer_id: u32,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *(state as *mut P) }.timer_fire(timer_id);
    }));
}

unsafe extern "C" fn cache_read_trampoline<C: CacheController>(
    state: *mut c_void,
    region: u32,
    offset: u64,
    size: u32,
    access: ffi::MemoryAccess,
) -> u64 {
    catch_unwind(AssertUnwindSafe(|| {
        match unsafe { (state as *mut C).as_mut() } {
            Some(controller) => controller.read(region, offset, size, access),
            None => 0,
        }
    }))
    .unwrap_or(0)
}

unsafe extern "C" fn cache_write_trampoline<C: CacheController>(
    state: *mut c_void,
    region: u32,
    offset: u64,
    value: u64,
    size: u32,
    access: ffi::MemoryAccess,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if let Some(controller) = unsafe { (state as *mut C).as_mut() } {
            controller.write(region, offset, value, size, access);
        }
    }));
}

unsafe extern "C" fn cache_set_enabled_trampoline<C: CacheController>(
    state: *mut c_void,
    enabled: bool,
    secure: bool,
) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if let Some(controller) = unsafe { (state as *mut C).as_mut() } {
            controller.set_enabled(enabled, secure);
        }
    }));
}

unsafe extern "C" fn cache_maintenance_trampoline<C: CacheController>(
    state: *mut c_void,
    op: ffi::CacheOp,
    address: u64,
    secure: bool,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        match unsafe { (state as *mut C).as_mut() } {
            Some(controller) => controller.maintenance(op, address, secure),
            None => -1,
        }
    }))
    .unwrap_or(-1)
}

/// Board construction context.  Handles are valid only on QEMU's main thread.
pub struct MachineContext {
    raw: NonNull<ffi::Machine>,
    host: &'static ffi::Host,
    _not_send: PhantomData<Rc<()>>,
}

impl MachineContext {
    pub fn cpu_type(&self) -> Option<String> {
        let get = self.host.machine_get_cpu_type?;
        let value = unsafe { get(self.raw.as_ptr()) };
        unsafe { borrowed_string(value) }
    }

    pub fn kernel_filename(&self) -> Option<String> {
        let get = self.host.machine_get_kernel_filename?;
        let value = unsafe { get(self.raw.as_ptr()) };
        unsafe { borrowed_string(value) }
    }

    pub fn ram(&self) -> Option<Memory> {
        let get = self.host.machine_get_ram?;
        Memory::new(self.host, unsafe { get(self.raw.as_ptr()) })
    }

    pub fn system_memory(&self) -> Option<Memory> {
        let get = self.host.machine_get_system_memory?;
        Memory::new(self.host, unsafe { get(self.raw.as_ptr()) })
    }

    pub fn new_ram(&self, name: &str, size: u64) -> Result<Memory> {
        self.new_memory(name, size, false)
    }

    pub fn new_rom(&self, name: &str, size: u64) -> Result<Memory> {
        self.new_memory(name, size, true)
    }

    fn new_memory(&self, name: &str, size: u64, rom: bool) -> Result<Memory> {
        let name = cstring(name)?;
        let function = if rom {
            self.host.memory_new_rom
        } else {
            self.host.memory_new_ram
        }
        .ok_or_else(|| ExtensionError::new("host lacks memory allocation"))?;
        let raw = pointer_with_error(|error| unsafe {
            function(self.raw.as_ptr(), name.as_ptr(), size, error)
        })?;
        Ok(Memory {
            raw,
            host: self.host,
            _not_send: PhantomData,
        })
    }

    pub fn new_alias(
        &self,
        name: &str,
        original: Memory,
        offset: u64,
        size: u64,
    ) -> Result<Memory> {
        let function = self
            .host
            .memory_new_alias
            .ok_or_else(|| ExtensionError::new("host lacks memory_new_alias"))?;
        let name = cstring(name)?;
        let raw = pointer_with_error(|error| unsafe {
            function(
                self.raw.as_ptr(),
                name.as_ptr(),
                original.raw.as_ptr(),
                offset,
                size,
                error,
            )
        })?;
        Ok(Memory {
            raw,
            host: self.host,
            _not_send: PhantomData,
        })
    }

    pub fn new_clock(&self, name: &str, hz: u32) -> Result<Clock> {
        let function = self
            .host
            .clock_new
            .ok_or_else(|| ExtensionError::new("host lacks clock_new"))?;
        let name = cstring(name)?;
        Clock::new(self.host, unsafe {
            function(self.raw.as_ptr(), name.as_ptr(), hz)
        })
        .ok_or_else(|| ExtensionError::new("failed to create clock"))
    }

    pub fn new_device(&self, type_: &str, name: &str) -> Result<Device> {
        let function = self
            .host
            .device_new
            .ok_or_else(|| ExtensionError::new("host lacks device_new"))?;
        let type_ = cstring(type_)?;
        let name = cstring(name)?;
        let raw = pointer_with_error(|error| unsafe {
            function(self.raw.as_ptr(), type_.as_ptr(), name.as_ptr(), error)
        })?;
        Ok(Device {
            raw,
            host: self.host,
            _not_send: PhantomData,
        })
    }

    /// Create the machine's single coherence controller and return its handle.
    ///
    /// QEMU keeps the controller state alive for the machine lifetime; there is
    /// no destroy callback in the ABI, so the boxed Rust controller is not
    /// reclaimed.
    pub fn create_cache<C>(&self, name: &str, controller: C) -> Result<Cache>
    where
        C: CacheController,
    {
        let function = self
            .host
            .cache_create
            .ok_or_else(|| ExtensionError::new("host lacks cache_create"))?;
        let name = cstring(name)?;
        let state = Box::into_raw(Box::new(controller));
        let ops = ffi::CacheOps {
            struct_size: std::mem::size_of::<ffi::CacheOps>() as u32,
            read: Some(cache_read_trampoline::<C>),
            write: Some(cache_write_trampoline::<C>),
            set_enabled: Some(cache_set_enabled_trampoline::<C>),
            maintenance: Some(cache_maintenance_trampoline::<C>),
        };
        let raw = match pointer_with_error(|error| unsafe {
            function(
                self.raw.as_ptr(),
                name.as_ptr(),
                state as *mut c_void,
                &ops,
                error,
            )
        }) {
            Ok(raw) => raw,
            Err(error) => {
                unsafe { drop(Box::from_raw(state)) };
                return Err(error);
            }
        };
        Ok(Cache {
            raw,
            host: self.host,
            _not_send: PhantomData,
        })
    }
}

unsafe fn borrowed_string(value: *const c_char) -> Option<String> {
    if value.is_null() {
        None
    } else {
        Some(
            unsafe { CStr::from_ptr(value) }
                .to_string_lossy()
                .into_owned(),
        )
    }
}

#[derive(Clone, Copy)]
pub struct Memory {
    raw: NonNull<ffi::Memory>,
    host: &'static ffi::Host,
    _not_send: PhantomData<Rc<()>>,
}

impl Memory {
    fn new(host: &'static ffi::Host, raw: *mut ffi::Memory) -> Option<Self> {
        Some(Self {
            raw: NonNull::new(raw)?,
            host,
            _not_send: PhantomData,
        })
    }

    pub fn map(&self, address: u64) -> Result<()> {
        let function = self
            .host
            .memory_map
            .ok_or_else(|| ExtensionError::new("host lacks memory_map"))?;
        call_with_error(|_error| unsafe { function(self.raw.as_ptr(), address) })
    }
}

#[derive(Clone, Copy)]
pub struct Cache {
    raw: NonNull<ffi::Cache>,
    host: &'static ffi::Host,
    _not_send: PhantomData<Rc<()>>,
}

impl Cache {
    /// Create a cacheable region backed by the registered controller.
    pub fn new_region(&self, name: &str, region: u32, size: u64) -> Result<Memory> {
        let function = self
            .host
            .cache_region_new
            .ok_or_else(|| ExtensionError::new("host lacks cache_region_new"))?;
        let name = cstring(name)?;
        let raw = pointer_with_error(|error| unsafe {
            function(self.raw.as_ptr(), name.as_ptr(), region, size, error)
        })?;
        Ok(Memory {
            raw,
            host: self.host,
            _not_send: PhantomData,
        })
    }
}

#[derive(Clone, Copy)]
pub struct Clock {
    raw: NonNull<ffi::Clock>,
    _not_send: PhantomData<Rc<()>>,
}

impl Clock {
    fn new(_host: &'static ffi::Host, raw: *mut ffi::Clock) -> Option<Self> {
        Some(Self {
            raw: NonNull::new(raw)?,
            _not_send: PhantomData,
        })
    }
}

#[derive(Clone, Copy)]
pub struct Device {
    raw: NonNull<ffi::Device>,
    host: &'static ffi::Host,
    _not_send: PhantomData<Rc<()>>,
}

impl Device {
    fn new(host: &'static ffi::Host, raw: *mut ffi::Device) -> Option<Self> {
        Some(Self {
            raw: NonNull::new(raw)?,
            host,
            _not_send: PhantomData,
        })
    }

    pub fn set_int(&self, property: &str, value: i64) -> Result<()> {
        let function = self.required(self.host.device_set_int, "device_set_int")?;
        let property = cstring(property)?;
        call_with_error(|error| unsafe {
            function(self.raw.as_ptr(), property.as_ptr(), value, error)
        })
    }

    pub fn set_uint(&self, property: &str, value: u64) -> Result<()> {
        let function = self.required(self.host.device_set_uint, "device_set_uint")?;
        let property = cstring(property)?;
        call_with_error(|error| unsafe {
            function(self.raw.as_ptr(), property.as_ptr(), value, error)
        })
    }

    pub fn set_bool(&self, property: &str, value: bool) -> Result<()> {
        let function = self.required(self.host.device_set_bool, "device_set_bool")?;
        let property = cstring(property)?;
        call_with_error(|error| unsafe {
            function(self.raw.as_ptr(), property.as_ptr(), value, error)
        })
    }

    pub fn set_string(&self, property: &str, value: &str) -> Result<()> {
        let function = self.required(self.host.device_set_string, "device_set_string")?;
        let property = cstring(property)?;
        let value = cstring(value)?;
        call_with_error(|error| unsafe {
            function(self.raw.as_ptr(), property.as_ptr(), value.as_ptr(), error)
        })
    }

    pub fn set_memory(&self, property: &str, memory: Memory) -> Result<()> {
        let function = self.required(self.host.device_set_memory, "device_set_memory")?;
        let property = cstring(property)?;
        call_with_error(|error| unsafe {
            function(
                self.raw.as_ptr(),
                property.as_ptr(),
                memory.raw.as_ptr(),
                error,
            )
        })
    }

    pub fn realize(&self) -> Result<()> {
        let function = self.required(self.host.device_realize, "device_realize")?;
        call_with_error(|error| unsafe { function(self.raw.as_ptr(), error) })
    }

    pub fn mmio_map(&self, region: u32, address: u64) -> Result<()> {
        let function = self.required(self.host.device_mmio_map, "device_mmio_map")?;
        call_with_error(|error| unsafe { function(self.raw.as_ptr(), region, address, error) })
    }

    pub fn connect_irq(&self, source_line: u32, target: Device, target_line: u32) -> Result<()> {
        let function = self.required(self.host.device_connect_irq, "device_connect_irq")?;
        call_with_error(|error| unsafe {
            function(
                self.raw.as_ptr(),
                source_line,
                target.raw.as_ptr(),
                target_line,
                error,
            )
        })
    }

    pub fn connect_gpio(&self, source_line: u32, target: Device, target_line: u32) -> Result<()> {
        let function = self.required(self.host.device_connect_gpio, "device_connect_gpio")?;
        call_with_error(|error| unsafe {
            function(
                self.raw.as_ptr(),
                source_line,
                target.raw.as_ptr(),
                target_line,
                error,
            )
        })
    }

    pub fn connect_clock(&self, input_name: &str, source: Clock) -> Result<()> {
        let function = self.required(self.host.device_connect_clock, "device_connect_clock")?;
        let input_name = cstring(input_name)?;
        call_with_error(|error| unsafe {
            function(
                self.raw.as_ptr(),
                input_name.as_ptr(),
                source.raw.as_ptr(),
                error,
            )
        })
    }

    pub fn attach_uart(&self, port: u32, serial_index: u32) -> Result<()> {
        let function = self.required(self.host.device_attach_uart, "device_attach_uart")?;
        call_with_error(|error| unsafe { function(self.raw.as_ptr(), port, serial_index, error) })
    }

    pub fn uart_write(&self, port: u32, buffer: &[u8]) -> i32 {
        let Ok(size) = i32::try_from(buffer.len()) else {
            return -1;
        };
        self.host.device_uart_write.map_or(-1, |function| unsafe {
            function(self.raw.as_ptr(), port, buffer.as_ptr(), size)
        })
    }

    pub fn set_irq(&self, line: u32, level: i32) {
        if let Some(function) = self.host.device_set_irq {
            unsafe { function(self.raw.as_ptr(), line, level) };
        }
    }

    pub fn set_gpio(&self, line: u32, level: i32) {
        if let Some(function) = self.host.device_set_gpio {
            unsafe { function(self.raw.as_ptr(), line, level) };
        }
    }

    pub fn clock_hz(&self, name: &str) -> Result<u32> {
        let function = self.required(self.host.device_clock_get_hz, "device_clock_get_hz")?;
        let name = cstring(name)?;
        Ok(unsafe { function(self.raw.as_ptr(), name.as_ptr()) })
    }

    pub fn set_clock_hz(&self, name: &str, hz: u32) -> Result<()> {
        let function = self.required(self.host.device_clock_set_hz, "device_clock_set_hz")?;
        let name = cstring(name)?;
        unsafe { function(self.raw.as_ptr(), name.as_ptr(), hz) };
        Ok(())
    }

    pub fn dma_read(&self, address: u64, buffer: &mut [u8]) -> DmaResult {
        let Ok(size) = u32::try_from(buffer.len()) else {
            return Err(-1);
        };
        let function = self.host.device_dma_read.ok_or(-1)?;
        match unsafe { function(self.raw.as_ptr(), address, buffer.as_mut_ptr(), size) } {
            0 => Ok(()),
            error => Err(error),
        }
    }

    pub fn dma_write(&self, address: u64, buffer: &[u8]) -> DmaResult {
        let Ok(size) = u32::try_from(buffer.len()) else {
            return Err(-1);
        };
        let function = self.host.device_dma_write.ok_or(-1)?;
        match unsafe { function(self.raw.as_ptr(), address, buffer.as_ptr(), size) } {
            0 => Ok(()),
            error => Err(error),
        }
    }

    pub fn timer(&self, timer_id: u32) -> Option<Timer> {
        let function = self.host.timer_new?;
        Timer::new(self.host, unsafe { function(self.raw.as_ptr(), timer_id) })
    }

    pub fn virtual_time_ns(&self) -> i64 {
        self.host
            .clock_get_virtual_ns
            .map(|clock| unsafe { clock() })
            .unwrap_or(0)
    }

    fn required<T>(&self, function: Option<T>, name: &'static str) -> Result<T> {
        function.ok_or_else(|| ExtensionError::new(format!("host lacks {name}")))
    }
}

#[derive(Clone, Copy)]
pub struct Timer {
    raw: NonNull<ffi::Timer>,
    host: &'static ffi::Host,
    _not_send: PhantomData<Rc<()>>,
}

impl Timer {
    fn new(host: &'static ffi::Host, raw: *mut ffi::Timer) -> Option<Self> {
        Some(Self {
            raw: NonNull::new(raw)?,
            host,
            _not_send: PhantomData,
        })
    }

    pub fn schedule_after_ns(&self, delay_ns: u64) {
        if let Some(function) = self.host.timer_mod_after_ns {
            unsafe { function(self.raw.as_ptr(), delay_ns) };
        }
    }

    pub fn cancel(&self) {
        if let Some(function) = self.host.timer_cancel {
            unsafe { function(self.raw.as_ptr()) };
        }
    }
}

/// Implementation behind [`qemu_chip_extension_entry!`].
///
/// # Safety
///
/// `host` must be the host table passed by QEMU to the extension entry point.
#[doc(hidden)]
pub unsafe fn entry<F>(host: *const ffi::Host, register: F) -> i32
where
    F: FnOnce(Registry) -> Result<()>,
{
    catch_unwind(AssertUnwindSafe(|| {
        let registry = unsafe { Registry::from_ptr(host) }?;
        register(registry)
    }))
    .map(|result| match result {
        Ok(()) => 0,
        Err(error) => {
            eprintln!("QEMU chip extension registration failed: {error}");
            -1
        }
    })
    .unwrap_or_else(|_| {
        eprintln!("QEMU chip extension registration panicked");
        -1
    })
}

/// Export the entry point required by `-chip-extension`.
///
/// ```
/// qemu_chip_extension::qemu_chip_extension_entry!(|registry| {
///     // registry.machine(...)?;
///     // registry.peripheral(...)?;
///     Ok(())
/// });
/// ```
#[macro_export]
macro_rules! qemu_chip_extension_entry {
    ($register:expr) => {
        #[no_mangle]
        pub unsafe extern "C" fn qemu_chip_extension_entry(host: *const $crate::ffi::Host) -> i32 {
            // SAFETY: QEMU calls this entry point with its ABI v2 host table.
            unsafe { $crate::entry(host, $register) }
        }
    };
}
