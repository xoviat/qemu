.. SPDX-License-Identifier: GPL-2.0-or-later

.. _chip-extension-cache-spec:

Chip extension D-cache/DMA coherence specification
==================================================

Status
------

This is the implementation specification for the second, downstream-only
revision of the chip extension ABI.  Compatibility with ABI version 1 and with
commit ``5953537567`` is explicitly not required.  The implementation must use
``QEMU_CHIP_EXTENSION_ABI_VERSION == 2`` throughout the C header, C runtime and
Rust wrapper.

Purpose
-------

Allow an extension to model the software-visible interaction between a
Cortex-M data cache and extension-provided DMA peripherals.  The model is
functional, not cycle-accurate.  It must reproduce at least:

* a dirty CPU write which is not yet visible to a DMA read;
* a DMA write which is not yet visible to a CPU read through a valid cache
  line; and
* cache clean and invalidate operations which resolve those conditions.

The initial target is STM32F7/H7-style Cortex-M7 systems.  Cortex-M4 boards,
other architectures and machines without a registered coherence controller
retain their existing behavior.

Non-goals
---------

* Cache timing, prefetching, speculative accesses, LRU replacement and exact
  set-associative behavior.
* Instruction-cache or branch-predictor modeling.
* TrustZone-independent cache contents.  The security attribute is forwarded
  to the extension, but the supplied functional model may use one shared cache.
* Coherent behavior for DMA engines which bypass the extension DMA API.
  Built-in QOM devices which call ``address_space_rw()`` directly cannot be
  distinguished from CPU accesses by this revision.
* Migration/snapshot support.  The extension ABI already excludes it.
* Cacheable aliases in this revision.  ``memory_new_alias`` must reject an
  alias whose original is cacheable rather than silently bypassing coherence.

Functional model supplied by the Rust wrapper
---------------------------------------------

The wrapper must provide a reusable write-back, write-allocate cache
implementation with these properties:

* Configurable power-of-two line size and configurable nonzero line count.
* One direct-mapped entry per line number.  Each entry has a tag, valid bit,
  dirty bit and line data.
* Region-relative line indexing: ``(offset / line_size) % line_count``.
* A miss evicts the previous tag at that index, writing it back first when it
  is valid and dirty, and then fills the requested line from backing memory.
* Enabled CPU reads hit valid lines and allocate/fill lines on a miss.
* Enabled CPU writes use write-allocate and mark the line dirty.
* While D-cache is disabled, CPU accesses go directly to backing memory and do
  not allocate or change line state.  Disabling does not implicitly clean or
  invalidate lines.
* DMA reads access backing memory directly and do not clean cached data.
* DMA writes update backing memory directly and do not invalidate cached data.
* Clean writes a valid dirty line to backing memory but leaves it valid.
* Invalidate discards a line, including dirty data.
* Clean-and-invalidate performs clean followed by invalidate.
* Partial accesses and accesses crossing a line boundary preserve little-endian
  byte order and update every affected line.
* Reset/backing initialization produces zeroed backing memory and invalid lines.
  The functional cache starts disabled.

The supplied implementation may evict direct-mapped entries on a tag mismatch.
It must not claim exact STM32 cache geometry unless the board configures the
corresponding line size and count.

External ABI
------------

New opaque handle
~~~~~~~~~~~~~~~~~

Add ``QemuChipExtensionCache``.  A machine may register at most one coherence
controller.  The controller is created during board initialization and remains
alive for the machine lifetime.

Access and maintenance types
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Define at least::

   typedef enum QemuChipExtensionMemoryAccess {
       QEMU_CHIP_EXTENSION_MEMORY_ACCESS_CPU = 0,
       QEMU_CHIP_EXTENSION_MEMORY_ACCESS_DMA = 1,
   } QemuChipExtensionMemoryAccess;

   typedef enum QemuChipExtensionCacheOp {
       QEMU_CHIP_EXTENSION_CACHE_CLEAN = 0,
       QEMU_CHIP_EXTENSION_CACHE_INVALIDATE = 1,
       QEMU_CHIP_EXTENSION_CACHE_CLEAN_INVALIDATE = 2,
       QEMU_CHIP_EXTENSION_CACHE_CLEAN_SET_WAY = 3,
       QEMU_CHIP_EXTENSION_CACHE_INVALIDATE_SET_WAY = 4,
       QEMU_CHIP_EXTENSION_CACHE_CLEAN_INVALIDATE_SET_WAY = 5,
   } QemuChipExtensionCacheOp;

Controller operations
~~~~~~~~~~~~~~~~~~~~~

Define a versioned controller descriptor and operations equivalent to::

   uint64_t (*read)(void *state, uint32_t region, uint64_t offset,
                    uint32_t size, QemuChipExtensionMemoryAccess access);
   void (*write)(void *state, uint32_t region, uint64_t offset,
                 uint64_t value, uint32_t size,
                 QemuChipExtensionMemoryAccess access);
   void (*set_enabled)(void *state, bool enabled, bool secure);
   int32_t (*maintenance)(void *state, QemuChipExtensionCacheOp op,
                          uint64_t address, bool secure);

``read`` and ``write`` use region-relative offsets and little-endian values of
1, 2, 4 or 8 bytes.  ``maintenance`` returns zero when handled and -1 when the
operation is unsupported.  By-address operations use a guest physical address;
set/way operations pass the raw register value.  Unsupported set/way operations
are permitted in this revision and should result in one QEMU unimplemented
log message rather than a crash.

New host functions
~~~~~~~~~~~~~~~~~~

Add host operations equivalent to::

   QemuChipExtensionCache *(*cache_create)(
       QemuChipExtensionMachine *machine, const char *name, void *state,
       const QemuChipExtensionCacheOps *ops,
       QemuChipExtensionError *error);

   QemuChipExtensionMemory *(*cache_region_new)(
       QemuChipExtensionCache *cache, const char *name, uint32_t region,
       uint64_t size, QemuChipExtensionError *error);

Rules:

* ``cache_create`` validates the current machine, unique controller, name and
  required operations, and deep-copies the operation table.
* ``region`` is selected by the extension, must be unique within the
  controller, and is passed unchanged to read/write callbacks.
* Each cacheable region has an extension-owned backing model.  QEMU creates a
  little-endian I/O MemoryRegion with 1/2/4/8-byte unaligned accesses and routes
  its CPU reads/writes through the controller with ``ACCESS_CPU``.
* ``memory_map`` records the base address of each cacheable region and rejects
  duplicate mappings and overlapping cacheable ranges.
* ``memory_new_alias`` rejects cacheable originals with an error.
* The extension owns its controller state.  QEMU owns the MemoryRegions and
  mapping metadata.  Their lifetimes follow the machine/process lifetime.

DMA routing
-----------

Change ``device_dma_read`` and ``device_dma_write`` so that:

* accesses wholly or partially within mapped cacheable regions are split at
  region boundaries and at 8-byte callback boundaries;
* each cacheable chunk calls the controller with ``ACCESS_DMA`` and the
  region-relative offset;
* non-cacheable chunks continue through ``address_space_rw``;
* crossing into another cacheable region is handled independently;
* overflow, unmapped transactions and callback-size errors return failure
  instead of wrapping or accessing an unrelated region; and
* zero-length accesses return success without calling extension code.

CPU accesses made by qtest to a cacheable MemoryRegion count as CPU accesses.
Only calls through ``device_dma_read/write`` are guaranteed to be marked DMA.

Cortex-M system-control integration
-----------------------------------

Add an internal, stub-capable header for the coherence hook and use it from
``hw/intc/armv7m_nvic.c``.  When no controller is registered, behavior must be
identical to the previous NOP/RAZ-WI behavior.

CCR.DC
~~~~~~

When a controller exists:

* permit ``R_V7M_CCR_DC_MASK`` in the CCR write mask;
* preserve the other existing CCR masking/banking rules; and
* after updating the selected CCR bank, call ``set_enabled`` with the new DC
  state and ``attrs.secure``.

Reset must leave the controller disabled.  When no controller exists, DC stays
RAZ/WI as before.

By-address cache maintenance
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Forward these existing SCB writes when a controller exists:

===========  ================================
Offset       Operation
===========  ================================
``0xf5c``    invalidate by MVA
``0xf64``    clean by MVA to PoU
``0xf68``    clean by MVA to PoC
``0xf70``    clean-and-invalidate by MVA
===========  ================================

Forward ``0xf60``, ``0xf6c`` and ``0xf74`` as their respective set/way
operations; the supplied functional model may return unsupported.  ICIALLU,
ICIMVAU and BPIALL remain NOPs.  Writes when no controller exists remain NOPs.

Rust wrapper
------------

Extend the standalone wrapper only; do not link it into QEMU.  Provide:

* raw FFI declarations matching ABI version 2;
* safe controller and cacheable-region construction wrappers;
* access and cache-op enums;
* a reusable functional cache implementing the model above; and
* panic containment and opaque-pointer lifetime handling consistent with the
  existing wrapper.

The wrapper must make it possible for a board to create a controller, create
one or more cacheable regions, map them and then use existing extension DMA
functions without writing custom C.

Example board
-------------

Add a ``rust-stm32m7-cache-demo`` machine to the example dylib.  It must:

* select ``cortex-m7-arm-cpu`` and instantiate QEMU's existing ``armv7m``;
* use normal ROM/flash and ordinary non-cacheable memory where appropriate;
* create a cacheable SRAM region at ``0x20000000``;
* register the existing demo peripheral at ``0x40000000`` and use its DMA
  registers for coherence tests; and
* use a functional cache with an explicitly documented line size/count.

The example is a coherence demonstration, not a complete STM32F7/H7 model.

Acceptance tests
----------------

Rust unit tests must cover disabled bypass, write-back on clean, discard on
invalidate, direct-mapped eviction write-back, and partial/cross-line accesses.

The ARM qtest must demonstrate this sequence against the real dylib:

1. Enable D-cache through CCR.DC at ``0xe000ed14``.
2. CPU-write a new value to cacheable SRAM.
3. Trigger an extension-DMA read and observe the older backing value.
4. Clean the SRAM address with DCCMVAC at ``0xe000ef68``.
5. Repeat the DMA read and observe the new value.
6. DMA-write a second value into SRAM.
7. CPU-read SRAM and observe the older value from the valid cache line.
8. Invalidate with DCIMVAC at ``0xe000ef70``.
9. CPU-read SRAM and observe the DMA-written value.

Also verify that an ordinary machine without a controller still builds and
passes the existing extension tests, and that CCR.DC remains RAZ/WI there.
Update C/Rust ABI layout tests for version 2 and run all previous Rust tests,
the C ABI test, the ARM build and both runtime scripts.

Implementation boundaries
-------------------------

Keep the implementation focused on the ABI, runtime routing, NVIC hook, Rust
wrapper, functional cache, example and tests.  Do not attempt a cycle-accurate
cache, generic QEMU cache framework, SSI/I2C work, migration, or upstream
submission.  Preserve all unrelated behavior and do not modify generated build
artifacts or commit build outputs.
