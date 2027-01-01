/*
 * QEMU chip/board extension C ABI
 *
 * This header deliberately has no QEMU or GLib dependencies.  Extensions may
 * be written in any language which supports C calling conventions.  All QEMU
 * objects are represented by opaque handles and all entry points use the C
 * ABI of the host platform.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QEMU_CHIP_EXTENSION_ABI_H
#define QEMU_CHIP_EXTENSION_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QEMU_CHIP_EXTENSION_ABI_VERSION 2u
#define QEMU_CHIP_EXTENSION_ENTRY_SYMBOL "qemu_chip_extension_entry"

typedef struct QemuChipExtensionMachine QemuChipExtensionMachine;
typedef struct QemuChipExtensionDevice QemuChipExtensionDevice;
typedef struct QemuChipExtensionMemory QemuChipExtensionMemory;
typedef struct QemuChipExtensionClock QemuChipExtensionClock;
typedef struct QemuChipExtensionTimer QemuChipExtensionTimer;
typedef struct QemuChipExtensionCache QemuChipExtensionCache;

/*
 * Errors cross the ABI as borrowed, NUL-terminated UTF-8 strings.  The set
 * callback must copy the string if it needs to retain it.  A function which
 * fails must call error->set() when error and error->set are non-NULL.
 */
typedef void QemuChipExtensionErrorSet(void *opaque, const char *message);

typedef struct QemuChipExtensionError {
    void *opaque;
    QemuChipExtensionErrorSet *set;
} QemuChipExtensionError;

typedef struct QemuChipExtensionMmioRegion {
    uint64_t size;
    uint32_t min_access_size;
    uint32_t max_access_size;
    bool unaligned;
} QemuChipExtensionMmioRegion;

typedef int32_t QemuChipExtensionMachineInit(
    QemuChipExtensionMachine *machine, void *opaque,
    QemuChipExtensionError *error);

typedef struct QemuChipExtensionMachineDesc {
    uint32_t struct_size;
    const char *name;
    const char *description;
    const char *default_cpu_type;
    const char *default_ram_id;
    uint64_t default_ram_size;
    uint32_t min_cpus;
    uint32_t default_cpus;
    uint32_t max_cpus;
    bool no_serial;
    bool no_parallel;
    bool no_floppy;
    bool no_cdrom;
    void *opaque;
    QemuChipExtensionMachineInit *init;
} QemuChipExtensionMachineDesc;

typedef int32_t QemuChipExtensionPeripheralRealize(
    QemuChipExtensionDevice *device, void *class_opaque, void **state,
    QemuChipExtensionError *error);
typedef void QemuChipExtensionPeripheralUnrealize(
    QemuChipExtensionDevice *device, void *state);
typedef void QemuChipExtensionPeripheralReset(void *state);
typedef uint64_t QemuChipExtensionMmioRead(
    void *state, uint32_t region, uint64_t offset, uint32_t size);
typedef void QemuChipExtensionMmioWrite(
    void *state, uint32_t region, uint64_t offset, uint64_t value,
    uint32_t size);
typedef void QemuChipExtensionGpioInput(
    void *state, uint32_t line, int32_t level);
typedef void QemuChipExtensionClockInput(
    void *state, uint32_t clock);
typedef int32_t QemuChipExtensionUartCanRead(void *state, uint32_t port);
typedef int32_t QemuChipExtensionUartRead(
    void *state, uint32_t port, uint8_t *buffer, int32_t size);
typedef void QemuChipExtensionUartEvent(
    void *state, uint32_t port, int32_t event);
typedef void QemuChipExtensionTimerFire(void *state, uint32_t timer_id);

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

typedef uint64_t QemuChipExtensionCacheRead(
    void *state, uint32_t region, uint64_t offset, uint32_t size,
    QemuChipExtensionMemoryAccess access);
typedef void QemuChipExtensionCacheWrite(
    void *state, uint32_t region, uint64_t offset, uint64_t value,
    uint32_t size, QemuChipExtensionMemoryAccess access);
typedef void QemuChipExtensionCacheSetEnabled(
    void *state, bool enabled, bool secure);
typedef int32_t QemuChipExtensionCacheMaintenance(
    void *state, QemuChipExtensionCacheOp op, uint64_t address,
    bool secure);

typedef struct QemuChipExtensionCacheOps {
    uint32_t struct_size;
    QemuChipExtensionCacheRead *read;
    QemuChipExtensionCacheWrite *write;
    QemuChipExtensionCacheSetEnabled *set_enabled;
    QemuChipExtensionCacheMaintenance *maintenance;
} QemuChipExtensionCacheOps;

typedef struct QemuChipExtensionPeripheralOps {
    QemuChipExtensionPeripheralRealize *realize;
    QemuChipExtensionPeripheralUnrealize *unrealize;
    QemuChipExtensionPeripheralReset *reset;
    QemuChipExtensionMmioRead *mmio_read;
    QemuChipExtensionMmioWrite *mmio_write;
    QemuChipExtensionGpioInput *gpio_input;
    QemuChipExtensionClockInput *clock_input;
    QemuChipExtensionUartCanRead *uart_can_read;
    QemuChipExtensionUartRead *uart_read;
    QemuChipExtensionUartEvent *uart_event;
    QemuChipExtensionTimerFire *timer_fire;
} QemuChipExtensionPeripheralOps;

typedef struct QemuChipExtensionPeripheralDesc {
    uint32_t struct_size;
    const char *name;
    const char *description;
    const QemuChipExtensionMmioRegion *mmio_regions;
    uint32_t num_mmio_regions;
    uint32_t num_irqs;
    uint32_t num_gpio_inputs;
    uint32_t num_gpio_outputs;
    const char *const *input_clock_names;
    uint32_t num_input_clocks;
    const char *const *output_clock_names;
    uint32_t num_output_clocks;
    uint32_t num_uarts;
    void *opaque;
    QemuChipExtensionPeripheralOps ops;
} QemuChipExtensionPeripheralDesc;

/*
 * Host functions return zero on success and -1 on failure unless documented
 * otherwise.  Pointer-returning functions return NULL on failure.  All calls
 * and callbacks must be made from QEMU's main loop thread while holding the
 * BQL.  QEMU keeps every registered descriptor and loaded library alive until
 * process exit.
 */
typedef struct QemuChipExtensionHost {
    uint32_t abi_version;
    uint32_t struct_size;

    int32_t (*register_machine)(
        const QemuChipExtensionMachineDesc *desc,
        QemuChipExtensionError *error);
    int32_t (*register_peripheral)(
        const QemuChipExtensionPeripheralDesc *desc,
        QemuChipExtensionError *error);

    const char *(*machine_get_cpu_type)(QemuChipExtensionMachine *machine);
    const char *(*machine_get_kernel_filename)(
        QemuChipExtensionMachine *machine);
    QemuChipExtensionMemory *(*machine_get_ram)(
        QemuChipExtensionMachine *machine);
    QemuChipExtensionMemory *(*machine_get_system_memory)(
        QemuChipExtensionMachine *machine);

    QemuChipExtensionMemory *(*memory_new_ram)(
        QemuChipExtensionMachine *machine, const char *name, uint64_t size,
        QemuChipExtensionError *error);
    QemuChipExtensionMemory *(*memory_new_rom)(
        QemuChipExtensionMachine *machine, const char *name, uint64_t size,
        QemuChipExtensionError *error);
    QemuChipExtensionMemory *(*memory_new_alias)(
        QemuChipExtensionMachine *machine, const char *name,
        QemuChipExtensionMemory *original, uint64_t offset, uint64_t size,
        QemuChipExtensionError *error);
    int32_t (*memory_map)(QemuChipExtensionMemory *memory, uint64_t address);

    QemuChipExtensionClock *(*clock_new)(
        QemuChipExtensionMachine *machine, const char *name, uint32_t hz);

    QemuChipExtensionDevice *(*device_new)(
        QemuChipExtensionMachine *machine, const char *type, const char *name,
        QemuChipExtensionError *error);
    int32_t (*device_set_int)(QemuChipExtensionDevice *device,
        const char *property, int64_t value, QemuChipExtensionError *error);
    int32_t (*device_set_uint)(QemuChipExtensionDevice *device,
        const char *property, uint64_t value, QemuChipExtensionError *error);
    int32_t (*device_set_bool)(QemuChipExtensionDevice *device,
        const char *property, bool value, QemuChipExtensionError *error);
    int32_t (*device_set_string)(QemuChipExtensionDevice *device,
        const char *property, const char *value,
        QemuChipExtensionError *error);
    int32_t (*device_set_memory)(QemuChipExtensionDevice *device,
        const char *property, QemuChipExtensionMemory *memory,
        QemuChipExtensionError *error);
    int32_t (*device_realize)(QemuChipExtensionDevice *device,
        QemuChipExtensionError *error);
    int32_t (*device_mmio_map)(QemuChipExtensionDevice *device,
        uint32_t region, uint64_t address, QemuChipExtensionError *error);
    int32_t (*device_connect_irq)(QemuChipExtensionDevice *source,
        uint32_t source_line, QemuChipExtensionDevice *target,
        uint32_t target_line, QemuChipExtensionError *error);
    int32_t (*device_connect_gpio)(QemuChipExtensionDevice *source,
        uint32_t source_line, QemuChipExtensionDevice *target,
        uint32_t target_line, QemuChipExtensionError *error);
    int32_t (*device_connect_clock)(QemuChipExtensionDevice *device,
        const char *input_name, QemuChipExtensionClock *source,
        QemuChipExtensionError *error);

    int32_t (*device_attach_uart)(QemuChipExtensionDevice *device,
        uint32_t port, uint32_t serial_index, QemuChipExtensionError *error);
    int32_t (*device_uart_write)(QemuChipExtensionDevice *device,
        uint32_t port, const uint8_t *buffer, int32_t size);

    void (*device_set_irq)(QemuChipExtensionDevice *device, uint32_t line,
        int32_t level);
    void (*device_set_gpio)(QemuChipExtensionDevice *device, uint32_t line,
        int32_t level);
    uint32_t (*device_clock_get_hz)(QemuChipExtensionDevice *device,
        const char *name);
    void (*device_clock_set_hz)(QemuChipExtensionDevice *device,
        const char *name, uint32_t hz);

    int32_t (*device_dma_read)(QemuChipExtensionDevice *device,
        uint64_t address, uint8_t *buffer, uint32_t size);
    int32_t (*device_dma_write)(QemuChipExtensionDevice *device,
        uint64_t address, const uint8_t *buffer, uint32_t size);

    QemuChipExtensionTimer *(*timer_new)(QemuChipExtensionDevice *device,
        uint32_t timer_id);
    void (*timer_mod_after_ns)(QemuChipExtensionTimer *timer,
        uint64_t delay_ns);
    void (*timer_cancel)(QemuChipExtensionTimer *timer);
    int64_t (*clock_get_virtual_ns)(void);

    QemuChipExtensionCache *(*cache_create)(
        QemuChipExtensionMachine *machine, const char *name, void *state,
        const QemuChipExtensionCacheOps *ops,
        QemuChipExtensionError *error);
    QemuChipExtensionMemory *(*cache_region_new)(
        QemuChipExtensionCache *cache, const char *name, uint32_t region,
        uint64_t size, QemuChipExtensionError *error);
} QemuChipExtensionHost;

typedef int32_t QemuChipExtensionEntry(const QemuChipExtensionHost *host);

#ifdef __cplusplus
}
#endif

#endif /* QEMU_CHIP_EXTENSION_ABI_H */
