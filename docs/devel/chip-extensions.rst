.. SPDX-License-Identifier: GPL-2.0-or-later

.. _chip-extensions:

Out-of-tree chip and board extensions
=====================================

QEMU can load machine and peripheral models from explicitly named dynamic
libraries.  The extension supplies board topology and peripheral behavior;
CPU instruction sets and architecture containers remain QEMU QOM types.  For
example, an ARM extension can instantiate ``armv7m`` and select
``cortex-m4-arm-cpu`` without implementing Thumb or Cortex-M emulation.

.. warning::

   An extension is native code loaded into the QEMU process.  It has the same
   privileges as QEMU and is not sandboxed.  Only load trusted libraries.

Building and loading
--------------------

Chip extensions are enabled automatically when GLib module support is
available.  Use ``--enable-chip-extensions`` to require the feature or
``--disable-chip-extensions`` to omit it.  This feature is independent of
QEMU's in-tree ``--enable-modules`` infrastructure and supports Windows hosts.

Load one or more libraries before machine selection::

   qemu-system-arm -chip-extension file=/path/to/extension.so \
       -machine rust-stm32-demo

The shorter ``-chip-extension /path/to/extension.so`` form is equivalent.
Libraries load during the first command-line pass, so their types are visible
to ``-machine help`` and ``-device help``.  Loading the same path more than
once has no effect.

C ABI
-----

The canonical, dependency-free interface is
``include/qemu/chip-extension-abi.h``.  A library exports this symbol::

   int32_t qemu_chip_extension_entry(const QemuChipExtensionHost *host);

The entry point checks ``host->abi_version`` and ``host->struct_size`` and uses
``register_machine`` and ``register_peripheral`` to register types.  Descriptors
use explicit sizes and fixed-width types.  QEMU deep-copies registration data.
Objects, memory regions, clocks, and timers cross the boundary only as opaque
handles.  Errors use a callback which borrows a NUL-terminated UTF-8 message
for the duration of the call.

Machines receive a construction callback.  Host functions allocate and map
RAM, ROM and aliases; create fixed-frequency clocks; instantiate existing QOM
devices or extension peripherals; set properties; realize devices; map sysbus
MMIO; and connect clocks, GPIOs and IRQs.  The board selects an existing CPU by
its QOM type string.

Peripheral descriptors declare MMIO regions, sysbus IRQs, GPIO inputs/outputs,
named clocks and UART ports.  Callbacks implement MMIO accesses, reset, input
changes and timer expiration.  Additional host functions provide:

* level changes for IRQ and GPIO outputs;
* guest physical memory reads and writes for DMA;
* virtual-clock timers;
* named clock rates and updates; and
* serial frontend attachment and UART writes.

QEMU owns QOM objects, sysbus resources, character frontends and timer
wrappers.  The extension owns only the state pointer returned by its realize
callback.  QEMU drops that state during unrealize.

Rust wrapper
------------

``extensions/rust/qemu-chip-extension`` is a standalone wrapper intended only
to be compiled into extension dylibs.  It is not part of QEMU's internal Rust
workspace and has no QEMU link dependency.  The ``Peripheral`` trait,
registration builders, opaque handle wrappers and entry-point macro hide the
C FFI declarations.  Panics are caught before they can unwind into QEMU.

The example ``extensions/rust/stm32-demo`` builds an STM32-style demonstration
``cdylib``.  It is not a complete model of a physical STM32 part.  Build it
with::

   cargo build --manifest-path extensions/rust/Cargo.toml

The resulting library is under ``extensions/rust/target/debug/`` with the
host's normal dynamic-library prefix and suffix.  Run formatting, tests and
lints with::

   cargo fmt --manifest-path extensions/rust/Cargo.toml -- --check
   cargo test --manifest-path extensions/rust/Cargo.toml
   cargo clippy --manifest-path extensions/rust/Cargo.toml \
       --all-targets -- -D warnings

On a POSIX host, ``extensions/rust/test_qemu.py`` runs the example against an
ARM system emulator and checks MMIO, IRQ, GPIO, DMA, timers, clocks and UART
output through qtest::

   python3 extensions/rust/test_qemu.py \
       --qemu build/qemu-system-arm \
       --library extensions/rust/target/debug/libqemu_stm32_demo_extension.so \
       --workdir build/chip-extension-test

ABI version 1 constraints
-------------------------

* All host calls and extension callbacks execute on QEMU's main loop thread
  with the BQL held.  Do not call the host API from extension-created threads.
* Rust callbacks must not unwind across the C ABI.  The supplied wrapper
  enforces this boundary.
* Libraries and registered metadata remain alive until process exit; there is
  no hot unload operation.
* Extension peripheral state has no migration/snapshot representation in ABI
  version 1.  Machines containing stateful extension peripherals must not be
  used with save/restore migration.
* The ABI does not yet model SSI/I2C bus controller interfaces, custom QOM
  properties, firmware loaders, device trees, or arbitrary address spaces.
  Extensions can still instantiate and wire suitable existing QOM devices.
* MMIO is little-endian.  Access size and alignment constraints are declared
  per region.
