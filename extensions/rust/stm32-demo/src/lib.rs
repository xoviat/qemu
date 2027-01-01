// SPDX-License-Identifier: GPL-2.0-or-later
//! Minimal STM32-style board demonstrating the chip extension ABI.
//!
//! This is an API example, not a complete model of a particular STM32 chip.
//! CPU, NVIC, memory, clocks, chardev, DMA, and timers are provided by QEMU.

use qemu_chip_extension::{
    Device, FunctionalCache, MachineInfo, MmioRegion, Peripheral, PeripheralInfo, Timer,
};

const ARMV7M_TYPE: &str = "armv7m";
const CORTEX_M4_CPU_TYPE: &str = "cortex-m4-arm-cpu";
const CORTEX_M7_CPU_TYPE: &str = "cortex-m7-arm-cpu";
const DEMO_PERIPHERAL_TYPE: &str = "rust-stm32-demo-peripheral";

const FLASH_BASE: u64 = 0x0800_0000;
const FLASH_SIZE: u64 = 256 * 1024;
const SRAM_BASE: u64 = 0x2000_0000;
const SRAM_SIZE: u64 = 128 * 1024;
const DEMO_BASE: u64 = 0x4000_0000;
const SYSCLK_HZ: u32 = 16_000_000;

const CACHE_DEMO_NC_RAM_BASE: u64 = 0x3000_0000;
const CACHE_DEMO_NC_RAM_SIZE: u64 = 64 * 1024;
const CACHE_DEMO_SRAM_BASE: u64 = 0x2000_0000;
const CACHE_DEMO_SRAM_SIZE: u64 = 128 * 1024;
const CACHE_DEMO_REGION_ID: u32 = 0;
/* Demonstration geometry only: 32-byte lines, 256 direct-mapped entries. */
const CACHE_DEMO_LINE_SIZE: usize = 32;
const CACHE_DEMO_LINE_COUNT: usize = 256;

struct DemoPeripheral {
    device: Device,
    timer: Option<Timer>,
    control: u32,
    status: u32,
    dma_address: u32,
    dma_value: u32,
    clock_hz: u32,
}

impl DemoPeripheral {
    fn update_irq(&self) {
        self.device
            .set_irq(0, i32::from((self.control & 1) != 0 || self.status != 0));
    }
}

impl Peripheral for DemoPeripheral {
    fn reset(&mut self) {
        if let Some(timer) = self.timer {
            timer.cancel();
        }
        self.control = 0;
        self.status = 0;
        self.dma_address = 0;
        self.dma_value = 0;
        self.update_irq();
    }

    fn mmio_read(&mut self, region: u32, offset: u64, _size: u32) -> u64 {
        if region != 0 {
            return 0;
        }
        match offset {
            0x00 => 0x5354_4d32, // "STM2"
            0x04 => self.control as u64,
            0x08 => self.status as u64,
            0x0c => self.clock_hz as u64,
            0x20 => self.dma_address as u64,
            0x24 => self.dma_value as u64,
            _ => 0,
        }
    }

    fn mmio_write(&mut self, region: u32, offset: u64, value: u64, _size: u32) {
        if region != 0 {
            return;
        }
        match offset {
            0x04 => {
                self.control = value as u32;
                if self.control & 2 != 0 {
                    self.device.uart_write(0, b"STM32 Rust extension\r\n");
                }
                self.device.set_gpio(0, i32::from((self.control & 4) != 0));
                self.update_irq();
            }
            0x08 => {
                self.status &= !(value as u32);
                self.update_irq();
            }
            0x10 => {
                if let Some(timer) = self.timer {
                    timer.schedule_after_ns(value);
                }
            }
            0x20 => self.dma_address = value as u32,
            0x24 => self.dma_value = value as u32,
            0x28 => {
                if value & 1 != 0 {
                    let bytes = self.dma_value.to_le_bytes();
                    let _ = self.device.dma_write(self.dma_address as u64, &bytes);
                } else {
                    let mut bytes = [0u8; 4];
                    if self
                        .device
                        .dma_read(self.dma_address as u64, &mut bytes)
                        .is_ok()
                    {
                        self.dma_value = u32::from_le_bytes(bytes);
                    }
                }
            }
            _ => {}
        }
    }

    fn gpio_input(&mut self, line: u32, level: i32) {
        if line == 0 {
            self.status = (self.status & !2) | ((level != 0) as u32) << 1;
            self.update_irq();
        }
    }

    fn clock_input(&mut self, clock: u32) {
        if clock == 0 {
            self.clock_hz = self.device.clock_hz("sysclk").unwrap_or(0);
        }
    }

    fn timer_fire(&mut self, _timer_id: u32) {
        self.status |= 1;
        self.update_irq();
    }
}

qemu_chip_extension::qemu_chip_extension_entry!(|registry| {
    let mut peripheral = PeripheralInfo::new(
        DEMO_PERIPHERAL_TYPE,
        "STM32-style MMIO, IRQ, DMA, timer, clock, and UART demo",
    );
    peripheral.mmio_regions = vec![MmioRegion::new(0x100)];
    peripheral.num_irqs = 1;
    peripheral.num_gpio_inputs = 1;
    peripheral.num_gpio_outputs = 1;
    peripheral.input_clock_names = vec!["sysclk"];
    peripheral.num_uarts = 1;
    registry.peripheral(peripheral, |device| {
        let timer = device.timer(0);
        let clock_hz = device.clock_hz("sysclk")?;
        Ok(DemoPeripheral {
            device,
            timer,
            control: 0,
            status: 0,
            dma_address: 0,
            dma_value: 0,
            clock_hz,
        })
    })?;

    let mut machine = MachineInfo::new(
        "rust-stm32-demo",
        "STM32-style Rust extension demonstration board",
        CORTEX_M4_CPU_TYPE,
    );
    machine.default_ram_id = Some("rust-stm32-demo.ram");
    machine.default_ram_size = SRAM_SIZE;
    registry.machine(machine, |machine| {
        let ram = machine
            .ram()
            .ok_or_else(|| qemu_chip_extension::ExtensionError::new("default RAM is missing"))?;
        ram.map(SRAM_BASE)?;

        let flash = machine.new_rom("rust-stm32-demo.flash", FLASH_SIZE)?;
        flash.map(FLASH_BASE)?;
        machine
            .new_alias("rust-stm32-demo.flash.alias", flash, 0, FLASH_SIZE)?
            .map(0)?;

        let sysclk = machine.new_clock("SYSCLK", SYSCLK_HZ)?;
        let armv7m = machine.new_device(ARMV7M_TYPE, "armv7m")?;
        armv7m.set_uint("num-irq", 32)?;
        armv7m.set_uint("num-prio-bits", 4)?;
        armv7m.set_string(
            "cpu-type",
            &machine
                .cpu_type()
                .unwrap_or_else(|| CORTEX_M4_CPU_TYPE.to_owned()),
        )?;
        armv7m.set_bool("enable-bitband", true)?;
        armv7m.set_memory(
            "memory",
            machine.system_memory().ok_or_else(|| {
                qemu_chip_extension::ExtensionError::new("system memory is missing")
            })?,
        )?;
        armv7m.connect_clock("cpuclk", sysclk)?;
        armv7m.connect_clock("refclk", sysclk)?;
        armv7m.realize()?;

        let peripheral = machine.new_device(DEMO_PERIPHERAL_TYPE, "demo")?;
        peripheral.connect_clock("sysclk", sysclk)?;
        peripheral.realize()?;
        peripheral.mmio_map(0, DEMO_BASE)?;
        peripheral.connect_irq(0, armv7m, 0)?;
        peripheral.connect_gpio(0, peripheral, 0)?;
        peripheral.attach_uart(0, 0)?;
        Ok(())
    })?;

    let mut cache_machine = MachineInfo::new(
        "rust-stm32m7-cache-demo",
        "Cortex-M7 D-cache and extension DMA coherence demonstration board",
        CORTEX_M7_CPU_TYPE,
    );
    cache_machine.default_ram_id = Some("rust-stm32m7-cache-demo.ram");
    cache_machine.default_ram_size = CACHE_DEMO_NC_RAM_SIZE;
    registry.machine(cache_machine, |machine| {
        let noncacheable_ram = machine
            .ram()
            .ok_or_else(|| qemu_chip_extension::ExtensionError::new("default RAM is missing"))?;
        noncacheable_ram.map(CACHE_DEMO_NC_RAM_BASE)?;

        let flash = machine.new_rom("rust-stm32m7-cache-demo.flash", FLASH_SIZE)?;
        flash.map(FLASH_BASE)?;
        machine
            .new_alias("rust-stm32m7-cache-demo.flash.alias", flash, 0, FLASH_SIZE)?
            .map(0)?;

        /*
         * The functional cache uses explicit demonstration geometry
         * (32-byte lines, 256 direct-mapped entries, 8 KiB total) rather
         * than claiming STM32F7/H7 cache geometry.
         */
        let controller = FunctionalCache::with_region(
            CACHE_DEMO_REGION_ID,
            CACHE_DEMO_SRAM_BASE,
            CACHE_DEMO_SRAM_SIZE,
            CACHE_DEMO_LINE_SIZE,
            CACHE_DEMO_LINE_COUNT,
        )?;
        let cache = machine.create_cache("rust-stm32m7-cache-demo.cache", controller)?;
        let sram = cache.new_region(
            "rust-stm32m7-cache-demo.sram",
            CACHE_DEMO_REGION_ID,
            CACHE_DEMO_SRAM_SIZE,
        )?;
        sram.map(CACHE_DEMO_SRAM_BASE)?;

        let sysclk = machine.new_clock("SYSCLK", SYSCLK_HZ)?;
        let armv7m = machine.new_device(ARMV7M_TYPE, "armv7m")?;
        armv7m.set_uint("num-irq", 32)?;
        armv7m.set_uint("num-prio-bits", 4)?;
        armv7m.set_string(
            "cpu-type",
            &machine
                .cpu_type()
                .unwrap_or_else(|| CORTEX_M7_CPU_TYPE.to_owned()),
        )?;
        armv7m.set_bool("enable-bitband", true)?;
        armv7m.set_memory(
            "memory",
            machine.system_memory().ok_or_else(|| {
                qemu_chip_extension::ExtensionError::new("system memory is missing")
            })?,
        )?;
        armv7m.connect_clock("cpuclk", sysclk)?;
        armv7m.connect_clock("refclk", sysclk)?;
        armv7m.realize()?;

        let peripheral = machine.new_device(DEMO_PERIPHERAL_TYPE, "demo")?;
        peripheral.connect_clock("sysclk", sysclk)?;
        peripheral.realize()?;
        peripheral.mmio_map(0, DEMO_BASE)?;
        peripheral.connect_irq(0, armv7m, 0)?;
        peripheral.connect_gpio(0, peripheral, 0)?;
        peripheral.attach_uart(0, 0)?;
        Ok(())
    })?;
    Ok(())
});
