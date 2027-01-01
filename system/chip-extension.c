/*
 * Chip/board extension runtime
 *
 * Host side of the C ABI declared in qemu/chip-extension-abi.h.  An extension
 * is a shared library which exports QEMU_CHIP_EXTENSION_ENTRY_SYMBOL and is
 * handed a versioned table of opaque-handle entry points.  Everything the
 * extension registers is deep copied here so that the descriptor memory the
 * library owns may go away while QEMU keeps using it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/option.h"
#include "qemu/chip-extension.h"
#include "qemu/chip-extension-abi.h"
#include "qemu/chip-extension-cache.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "exec/memop.h"
#include "exec/memattrs.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "chardev/char-fe.h"
#include "qemu/timer.h"

#ifdef CONFIG_CHIP_EXTENSIONS

#include <gmodule.h>

/*
 * Chip extensions are loaded with g_module_open(), so this build needs GLib's
 * module support (the same dependency as --enable-modules).
 */

/* Upper bounds for the per descriptor counts, to keep the arrays bounded. */
#define CHIP_EXT_MAX_IRQS        256
#define CHIP_EXT_MAX_GPIO_LINES  256
#define CHIP_EXT_MAX_CLOCKS      128
#define CHIP_EXT_MAX_UARTS       16
#define CHIP_EXT_MAX_TIMERS      64

/*
 * Extensions see borrowed error strings; QEMU errors are converted into them
 * with these two helpers.  Both are no-ops when the extension passed no
 * usable error channel.
 */
static void chip_ext_error_set(void *opaque, const char *message)
{
    Error **errp = opaque;

    if (*errp == NULL) {
        error_setg(errp, "%s", message ? message : "chip extension error");
    }
}

static void chip_ext_error_report(QemuChipExtensionError *error,
                                  Error *local_err, const char *fallback)
{
    if (error && error->set) {
        error->set(error->opaque, local_err ? error_get_pretty(local_err) :
                    (fallback ? fallback : "operation failed"));
    }
}

static void chip_ext_error_setf(QemuChipExtensionError *error,
                                const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);

static void chip_ext_error_setf(QemuChipExtensionError *error,
                                const char *fmt, ...)
{
    va_list ap;
    char *message;

    if (!error || !error->set) {
        return;
    }

    va_start(ap, fmt);
    message = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    error->set(error->opaque, message);
    g_free(message);
}

/*
 * Descriptors kept by QEMU.  All strings and arrays are owned by these
 * copies and are deliberately never freed: registered types stay alive for
 * the lifetime of the process.
 */
typedef struct ChipExtMachineDesc {
    char *name;                     /* machine name without the suffix */
    char *description;
    char *default_cpu_type;
    char *default_ram_id;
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
} ChipExtMachineDesc;

typedef struct ChipExtPeripheralDesc {
    char *name;
    char *description;
    QemuChipExtensionMmioRegion *mmio_regions;
    uint32_t num_mmio_regions;
    uint32_t num_irqs;
    uint32_t num_gpio_inputs;
    uint32_t num_gpio_outputs;
    char **input_clock_names;
    uint32_t num_input_clocks;
    char **output_clock_names;
    uint32_t num_output_clocks;
    uint32_t num_uarts;
    void *opaque;
    QemuChipExtensionPeripheralOps ops;
} ChipExtPeripheralDesc;

/* One MMIO window: the region, its own access constraints and its index. */
typedef struct ChipExtMmioRegion {
    MemoryRegion mr;
    MemoryRegionOps ops;
    struct ChipExtDevice *dev;
    uint32_t index;
} ChipExtMmioRegion;

/* Adapter state for qdev_init_clock_in_named_with_opaque() style callbacks. */
typedef struct ChipExtClockCb {
    struct ChipExtDevice *dev;
    uint32_t index;
} ChipExtClockCb;

typedef struct ChipExtUart {
    CharFrontend fe;
    struct ChipExtDevice *dev;
    uint32_t port;
    bool attached;
} ChipExtUart;

typedef struct ChipExtTimer {
    QEMUTimer *timer;
    struct ChipExtDevice *dev;
    uint32_t timer_id;
} ChipExtTimer;

typedef struct ChipExtCacheRegion ChipExtCacheRegion;

typedef struct ChipExtCache {
    char *name;
    MachineState *machine;
    void *state;
    QemuChipExtensionCacheOps ops;
    GPtrArray *regions;
    GPtrArray *mapped;
} ChipExtCache;

struct ChipExtCacheRegion {
    MemoryRegion mr;
    MemoryRegionOps ops;
    ChipExtCache *cache;
    uint32_t region;
    uint64_t size;
    bool mapped;
    uint64_t base;
};

typedef struct ChipExtDevice {
    SysBusDevice parent_obj;

    const ChipExtPeripheralDesc *desc;
    void *state;                    /* Rust state, set by the realize op */

    ChipExtMmioRegion *mmio;
    qemu_irq *irqs;                 /* sysbus IRQ outputs, desc->num_irqs */
    qemu_irq *gpio_out;             /* anonymous GPIO outputs */

    Clock **clock_in;
    Clock **clock_out;
    ChipExtClockCb *clock_cbs;

    ChipExtUart *uarts;
    ChipExtTimer *timers[CHIP_EXT_MAX_TIMERS];
} ChipExtDevice;

typedef struct ChipExtDeviceClass {
    SysBusDeviceClass parent_class;
    const ChipExtPeripheralDesc *desc;
    ResettablePhases parent_phases;
} ChipExtDeviceClass;

typedef struct ChipExtMachineClass {
    MachineClass parent_class;
    const ChipExtMachineDesc *desc;
} ChipExtMachineClass;

typedef struct ChipExtLoaded {
    GModule *module;                /* opened once, never closed */
    int32_t status;                 /* 0 when the entry succeeded */
} ChipExtLoaded;

/*
 * The opaque ABI handles are plain QEMU objects; only ChipExtDevice and
 * ChipExtTimer carry extra state of our own.
 */
#define CHIP_EXT_DEVICE(obj)         ((ChipExtDevice *)(obj))
#define CHIP_EXT_DEVICE_CLASS(klass) ((ChipExtDeviceClass *)(klass))
#define CHIP_EXT_MACHINE_CLASS(klass) ((ChipExtMachineClass *)(klass))

/* ObjectClass of every peripheral type registered through the ABI. */
static GHashTable *chip_ext_device_classes;
/* Canonical file name -> ChipExtLoaded, so a library is opened at most once. */
static GHashTable *chip_ext_loaded;
/* MemoryRegion already given to memory_region_add_subregion(). */
static GHashTable *chip_ext_mapped;
/* Registered coherence controller and cacheable MemoryRegion lookup. */
static ChipExtCache *chip_ext_cache;
static GHashTable *chip_ext_cache_mrs;

static ChipExtCacheRegion *chip_ext_cache_region_for_mr(MemoryRegion *mr);

static QemuOptsList qemu_chip_extension_opts;

static bool chip_ext_type_name_valid(const char *name)
{
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyz"
                                  "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                  "0123456789-_.";
    size_t slen;

    if (!name || !name[0] || !g_ascii_isalnum(name[0]) || name[0] == '0') {
        return false;
    }

    slen = strlen(name);
    return slen > 1 && strspn(name, allowed) == slen;
}

static bool chip_ext_id_wellformed(const char *id)
{
    const char *p;

    if (!id || !id[0]) {
        return false;
    }
    for (p = id; *p; p++) {
        if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-' && *p != '.') {
            return false;
        }
    }
    return true;
}

static MachineState *chip_ext_machine(QemuChipExtensionMachine *machine)
{
    Object *obj = machine ? OBJECT(machine) : NULL;

    if (!obj || !object_dynamic_cast(obj, TYPE_MACHINE)) {
        return NULL;
    }
    return (MachineState *)obj;
}

/*
 * As chip_ext_machine(), but also require the handle to be the live machine,
 * because that is where containers such as "peripheral" live.
 */
static MachineState *chip_ext_current_machine(QemuChipExtensionMachine *machine,
                                              QemuChipExtensionError *error)
{
    MachineState *ms = chip_ext_machine(machine);

    if (!ms) {
        chip_ext_error_setf(error, "invalid machine handle");
        return NULL;
    }
    if (OBJECT(ms) != qdev_get_machine()) {
        chip_ext_error_setf(error, "machine handle is not the running machine");
        return NULL;
    }
    return ms;
}

static DeviceState *chip_ext_device(QemuChipExtensionDevice *device)
{
    Object *obj = device ? OBJECT(device) : NULL;

    if (!obj || !object_dynamic_cast(obj, TYPE_DEVICE)) {
        return NULL;
    }
    return DEVICE(obj);
}

static SysBusDevice *chip_ext_sysbus(QemuChipExtensionDevice *device)
{
    Object *obj = device ? OBJECT(device) : NULL;

    if (!obj) {
        return NULL;
    }
    return (SysBusDevice *)object_dynamic_cast(obj, TYPE_SYS_BUS_DEVICE);
}

/*
 * Return the instance only when its class was registered through the ABI;
 * the class table is what tells our peripheral layout apart from any other
 * system bus device.
 */
static ChipExtDevice *chip_ext_peripheral(QemuChipExtensionDevice *device)
{
    Object *obj = device ? OBJECT(device) : NULL;

    if (!obj || !chip_ext_device_classes) {
        return NULL;
    }
    if (!g_hash_table_contains(chip_ext_device_classes,
                               object_get_class(obj))) {
        return NULL;
    }
    return CHIP_EXT_DEVICE(obj);
}

/* Matches qdev_get_named_gpio_list(dev, NULL): the anonymous GPIO list. */
static bool chip_ext_gpio_in_exists(DeviceState *dev, uint32_t line)
{
    NamedGPIOList *ngl;

    if (line > INT_MAX) {
        return false;
    }
    QLIST_FOREACH(ngl, &dev->gpios, node) {
        if (ngl->name == NULL) {
            return line < (uint32_t)ngl->num_in;
        }
    }
    return false;
}

/* The property qdev_connect_gpio_out_named() looks up for line @line. */
static bool chip_ext_gpio_out_exists(DeviceState *dev, uint32_t line)
{
    g_autofree char *propname = NULL;

    if (line > INT_MAX) {
        return false;
    }
    propname = g_strdup_printf("unnamed-gpio-out[%d]", (int)line);
    return object_property_find(OBJECT(dev), propname) != NULL;
}

static NamedClockList *chip_ext_clocklist(DeviceState *dev, const char *name)
{
    NamedClockList *ncl;

    if (!dev || !name) {
        return NULL;
    }
    QLIST_FOREACH(ncl, &dev->clocks, node) {
        if (!g_strcmp0(ncl->name, name)) {
            return ncl;
        }
    }
    return NULL;
}

static Clock *chip_ext_clock(DeviceState *dev, const char *name)
{
    NamedClockList *ncl = chip_ext_clocklist(dev, name);

    return ncl ? ncl->clock : NULL;
}

/*
 * Child property name a MemoryRegion gets under its owner.  This mirrors
 * memory_region_escape_name() in system/memory.c so that a duplicate region
 * name is reported here instead of tripping object_property_add_child()'s
 * error_abort.
 */
static bool chip_ext_need_escape(char c)
{
    return c == '/' || c == '[' || c == '\\' || c == ']';
}

static char *chip_ext_region_propname(const char *name)
{
    static const char hex[] = "0123456789abcdef";
    const char *p;
    char *propname, *q;
    size_t bytes = 0;

    for (p = name; *p; p++) {
        bytes += chip_ext_need_escape(*p) ? 4 : 1;
    }

    /* escaped name plus the "[*]" array suffix and a terminator */
    propname = g_malloc(bytes + 4);
    for (p = name, q = propname; *p; p++) {
        unsigned char c = *p;

        if (chip_ext_need_escape(*p)) {
            *q++ = '\\';
            *q++ = 'x';
            *q++ = hex[c >> 4];
            *q++ = hex[c & 0xf];
        } else {
            *q++ = *p;
        }
    }
    memcpy(q, "[*]", 4);
    return propname;
}

/*
 * MMIO callbacks.  @opaque is the ChipExtMmioRegion that created the region,
 * so the cast is safe by construction.
 */
static uint64_t chip_ext_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    ChipExtMmioRegion *region = opaque;
    ChipExtDevice *cd = region->dev;

    if (!cd->desc->ops.mmio_read) {
        return 0;
    }
    return cd->desc->ops.mmio_read(cd->state, region->index, addr, size);
}

static void chip_ext_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size)
{
    ChipExtMmioRegion *region = opaque;
    ChipExtDevice *cd = region->dev;

    if (!cd->desc->ops.mmio_write) {
        return;
    }
    cd->desc->ops.mmio_write(cd->state, region->index, addr, value, size);
}

static void chip_ext_gpio_input(void *opaque, int n, int level)
{
    ChipExtDevice *cd = opaque;

    if (cd->desc->ops.gpio_input) {
        cd->desc->ops.gpio_input(cd->state, n, level);
    }
}

static void chip_ext_clock_callback(void *opaque, ClockEvent event)
{
    ChipExtClockCb *cb = opaque;
    ChipExtDevice *cd = cb->dev;

    if (event != ClockUpdate) {
        return;
    }
    if (cd->desc->ops.clock_input) {
        cd->desc->ops.clock_input(cd->state, cb->index);
    }
}

static int chip_ext_uart_can_read(void *opaque)
{
    ChipExtUart *uart = opaque;
    ChipExtDevice *cd = uart->dev;

    if (!cd->desc->ops.uart_can_read) {
        return 0;
    }
    return cd->desc->ops.uart_can_read(cd->state, uart->port);
}

static void chip_ext_uart_read(void *opaque, const uint8_t *buf, int size)
{
    ChipExtUart *uart = opaque;
    ChipExtDevice *cd = uart->dev;

    if (cd->desc->ops.uart_read) {
        cd->desc->ops.uart_read(cd->state, uart->port, (uint8_t *)buf, size);
    }
}

static void chip_ext_uart_event(void *opaque, QEMUChrEvent event)
{
    ChipExtUart *uart = opaque;
    ChipExtDevice *cd = uart->dev;

    if (cd->desc->ops.uart_event) {
        cd->desc->ops.uart_event(cd->state, uart->port, (int32_t)event);
    }
}

static void chip_ext_timer_fire(void *opaque)
{
    ChipExtTimer *timer = opaque;
    ChipExtDevice *cd = timer->dev;

    if (cd->desc->ops.timer_fire) {
        cd->desc->ops.timer_fire(cd->state, timer->timer_id);
    }
}

static void chip_ext_peripheral_init_resources(ChipExtDevice *cd);
static void chip_ext_peripheral_unrealize(DeviceState *dev);

static void chip_ext_peripheral_instance_init(Object *obj)
{
    ChipExtDevice *cd = CHIP_EXT_DEVICE(obj);

    cd->desc = CHIP_EXT_DEVICE_CLASS(object_get_class(obj))->desc;
    chip_ext_peripheral_init_resources(cd);
}

static void chip_ext_peripheral_reset_hold(Object *obj, ResetType type)
{
    ChipExtDevice *cd = CHIP_EXT_DEVICE(obj);
    ChipExtDeviceClass *cdc = CHIP_EXT_DEVICE_CLASS(object_get_class(obj));

    if (cdc->parent_phases.hold) {
        cdc->parent_phases.hold(obj, type);
    }
    if (cd->state && cd->desc->ops.reset) {
        cd->desc->ops.reset(cd->state);
    }
}

static void chip_ext_peripheral_init_resources(ChipExtDevice *cd)
{
    const ChipExtPeripheralDesc *desc = cd->desc;
    uint32_t i;

    /* QOM resources must exist before the board connects and realizes us. */
    if (desc->num_mmio_regions && !cd->mmio) {
        cd->mmio = g_new0(ChipExtMmioRegion, desc->num_mmio_regions);
        for (i = 0; i < desc->num_mmio_regions; i++) {
            const QemuChipExtensionMmioRegion *src = &desc->mmio_regions[i];
            ChipExtMmioRegion *region = &cd->mmio[i];
            g_autofree char *name = NULL;

            region->ops.read = chip_ext_mmio_read;
            region->ops.write = chip_ext_mmio_write;
            region->ops.endianness = DEVICE_LITTLE_ENDIAN;
            region->ops.valid.min_access_size = src->min_access_size;
            region->ops.valid.max_access_size = src->max_access_size;
            region->ops.valid.unaligned = src->unaligned;
            region->ops.impl.min_access_size = src->min_access_size;
            region->ops.impl.max_access_size = src->max_access_size;
            region->ops.impl.unaligned = src->unaligned;
            region->dev = cd;
            region->index = i;

            name = g_strdup_printf("%s-mmio%u", desc->name, i);
            memory_region_init_io(&region->mr, OBJECT(cd), &region->ops,
                                  region, name, src->size);
            sysbus_init_mmio(SYS_BUS_DEVICE(cd), &region->mr);
        }
    }

    if (desc->num_gpio_inputs) {
        qdev_init_gpio_in_named_with_opaque(DEVICE(cd), chip_ext_gpio_input,
                                            cd, NULL, desc->num_gpio_inputs);
    }
    if (desc->num_gpio_outputs && !cd->gpio_out) {
        cd->gpio_out = g_new0(qemu_irq, desc->num_gpio_outputs);
        qdev_init_gpio_out(DEVICE(cd), cd->gpio_out,
                           desc->num_gpio_outputs);
    }
    if (desc->num_irqs && !cd->irqs) {
        cd->irqs = g_new0(qemu_irq, desc->num_irqs);
        for (i = 0; i < desc->num_irqs; i++) {
            sysbus_init_irq(SYS_BUS_DEVICE(cd), &cd->irqs[i]);
        }
    }
    if (desc->num_input_clocks && !cd->clock_in) {
        cd->clock_in = g_new0(Clock *, desc->num_input_clocks);
        cd->clock_cbs = g_new0(ChipExtClockCb, desc->num_input_clocks);
        for (i = 0; i < desc->num_input_clocks; i++) {
            cd->clock_cbs[i].dev = cd;
            cd->clock_cbs[i].index = i;
            cd->clock_in[i] = qdev_init_clock_in(DEVICE(cd),
                                                 desc->input_clock_names[i],
                                                 chip_ext_clock_callback,
                                                 &cd->clock_cbs[i],
                                                 ClockUpdate);
        }
    }
    if (desc->num_output_clocks && !cd->clock_out) {
        cd->clock_out = g_new0(Clock *, desc->num_output_clocks);
        for (i = 0; i < desc->num_output_clocks; i++) {
            cd->clock_out[i] = qdev_init_clock_out(
                DEVICE(cd), desc->output_clock_names[i]);
        }
    }
    if (desc->num_uarts && !cd->uarts) {
        cd->uarts = g_new0(ChipExtUart, desc->num_uarts);
        for (i = 0; i < desc->num_uarts; i++) {
            cd->uarts[i].dev = cd;
            cd->uarts[i].port = i;
        }
    }

}

static void chip_ext_peripheral_realize(DeviceState *dev, Error **errp)
{
    ChipExtDevice *cd = CHIP_EXT_DEVICE(dev);
    const ChipExtPeripheralDesc *desc = cd->desc;
    Error *local_err = NULL;
    QemuChipExtensionError ext_err = {
        .opaque = &local_err,
        .set = chip_ext_error_set,
    };

    if (desc->ops.realize((QemuChipExtensionDevice *)dev, desc->opaque,
                          &cd->state, &ext_err) == 0) {
        return;
    }
    if (!local_err) {
        error_setg(&local_err, "chip extension device '%s' realize failed",
                   desc->name);
    }
    error_propagate(errp, local_err);
    chip_ext_peripheral_unrealize(dev);
}

static void chip_ext_peripheral_unrealize(DeviceState *dev)
{
    ChipExtDevice *cd = CHIP_EXT_DEVICE(dev);
    const ChipExtPeripheralDesc *desc = cd->desc;
    uint32_t i;

    for (i = 0; i < CHIP_EXT_MAX_TIMERS; i++) {
        if (cd->timers[i]) {
            timer_free(cd->timers[i]->timer);
            g_free(cd->timers[i]);
            cd->timers[i] = NULL;
        }
    }
    if (cd->uarts) {
        for (i = 0; i < desc->num_uarts; i++) {
            if (cd->uarts[i].attached) {
                qemu_chr_fe_deinit(&cd->uarts[i].fe, false);
                cd->uarts[i].attached = false;
            }
        }
    }
    if (cd->state && desc->ops.unrealize) {
        desc->ops.unrealize((QemuChipExtensionDevice *)dev, cd->state);
        cd->state = NULL;
    }
    for (i = 0; i < desc->num_mmio_regions; i++) {
        if (memory_region_is_mapped(&cd->mmio[i].mr)) {
            memory_region_del_subregion(get_system_memory(), &cd->mmio[i].mr);
        }
    }
}

static void chip_ext_peripheral_instance_finalize(Object *obj)
{
    ChipExtDevice *cd = CHIP_EXT_DEVICE(obj);
    uint32_t i;

    chip_ext_peripheral_unrealize(DEVICE(obj));
    for (i = 0; i < cd->desc->num_mmio_regions; i++) {
        object_unparent(OBJECT(&cd->mmio[i].mr));
        object_unref(OBJECT(&cd->mmio[i].mr));
    }
    g_free(cd->mmio);
    g_free(cd->irqs);
    g_free(cd->gpio_out);
    g_free(cd->clock_in);
    g_free(cd->clock_out);
    g_free(cd->clock_cbs);
    g_free(cd->uarts);
}

static void chip_ext_peripheral_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ChipExtDeviceClass *cdc = CHIP_EXT_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    const ChipExtPeripheralDesc *desc = data;

    cdc->desc = desc;

    if (!chip_ext_device_classes) {
        chip_ext_device_classes = g_hash_table_new(NULL, NULL);
    }
    g_hash_table_insert(chip_ext_device_classes, klass, cdc);

    dc->desc = desc->description;
    dc->user_creatable = true;
    dc->realize = chip_ext_peripheral_realize;
    dc->unrealize = chip_ext_peripheral_unrealize;

    resettable_class_set_parent_phases(rc, NULL,
                                       chip_ext_peripheral_reset_hold, NULL,
                                       &cdc->parent_phases);
}

static void chip_ext_machine_init(MachineState *machine)
{
    ChipExtMachineClass *mcc =
        CHIP_EXT_MACHINE_CLASS(object_get_class(OBJECT(machine)));
    const ChipExtMachineDesc *desc = mcc->desc;
    QemuChipExtensionError ext_err;
    Error *local_err = NULL;
    int32_t ret = 0;

    ext_err.opaque = &local_err;
    ext_err.set = chip_ext_error_set;

    if (desc->init) {
        ret = desc->init((QemuChipExtensionMachine *)machine, desc->opaque,
                         &ext_err);
    }
    if (ret == 0) {
        return;
    }

    if (!local_err) {
        error_setg(&local_err, "chip extension machine '%s' init failed",
                   desc->name);
    }
    /* MachineClass::init() has no Error ** to report through. */
    error_propagate(&error_fatal, local_err);
}

static void chip_ext_machine_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    ChipExtMachineClass *mcc = CHIP_EXT_MACHINE_CLASS(klass);
    const ChipExtMachineDesc *desc = data;

    mcc->desc = desc;

    mc->desc = desc->description ? desc->description : desc->name;
    mc->init = chip_ext_machine_init;

    if (desc->default_cpu_type) {
        mc->default_cpu_type = desc->default_cpu_type;
    }
    if (desc->default_ram_id) {
        mc->default_ram_id = desc->default_ram_id;
    }
    if (desc->default_ram_size) {
        mc->default_ram_size = desc->default_ram_size;
    }
    mc->min_cpus = desc->min_cpus;
    mc->default_cpus = desc->default_cpus;
    mc->max_cpus = desc->max_cpus;
    mc->no_serial = desc->no_serial;
    mc->no_parallel = desc->no_parallel;
    mc->no_floppy = desc->no_floppy;
    mc->no_cdrom = desc->no_cdrom;
}

static int32_t
chip_ext_register_machine(const QemuChipExtensionMachineDesc *desc,
                          QemuChipExtensionError *error)
{
    ChipExtMachineDesc *copy;
    TypeInfo info;
    char *type_name;
    uint32_t min, def, max;

    if (!desc || desc->struct_size < sizeof(*desc)) {
        chip_ext_error_setf(error, "machine descriptor is too small");
        return -1;
    }
    if (!desc->name || !desc->name[0]) {
        chip_ext_error_setf(error, "machine name is missing");
        return -1;
    }

    if (g_str_has_suffix(desc->name, TYPE_MACHINE_SUFFIX)) {
        type_name = g_strdup(desc->name);
    } else {
        type_name = g_strdup_printf("%s%s", desc->name, TYPE_MACHINE_SUFFIX);
    }
    if (!chip_ext_type_name_valid(type_name)) {
        chip_ext_error_setf(error, "invalid machine name '%s'", desc->name);
        g_free(type_name);
        return -1;
    }
    if (module_object_class_by_name(type_name)) {
        chip_ext_error_setf(error, "machine type '%s' already exists",
                            type_name);
        g_free(type_name);
        return -1;
    }

    /* Resolve the CPU counts the same way machine_class_base_init() does. */
    max = desc->max_cpus ? desc->max_cpus :
           (desc->default_cpus ? desc->default_cpus : 1);
    def = desc->default_cpus ? desc->default_cpus : max;
    min = desc->min_cpus ? desc->min_cpus : 1;
    if (min > def || def > max) {
        chip_ext_error_setf(error,
                            "machine '%s' has invalid cpu counts "
                            "(min %u, default %u, max %u)",
                            desc->name, min, def, max);
        g_free(type_name);
        return -1;
    }

    copy = g_new0(ChipExtMachineDesc, 1);
    if (g_str_has_suffix(desc->name, TYPE_MACHINE_SUFFIX)) {
        copy->name = g_strndup(desc->name, strlen(desc->name) -
                               strlen(TYPE_MACHINE_SUFFIX));
    } else {
        copy->name = g_strdup(desc->name);
    }
    copy->description = g_strdup(desc->description);
    copy->default_cpu_type = g_strdup(desc->default_cpu_type);
    copy->default_ram_id = g_strdup(desc->default_ram_id);
    copy->default_ram_size = desc->default_ram_size;
    copy->min_cpus = min;
    copy->default_cpus = def;
    copy->max_cpus = max;
    copy->no_serial = desc->no_serial;
    copy->no_parallel = desc->no_parallel;
    copy->no_floppy = desc->no_floppy;
    copy->no_cdrom = desc->no_cdrom;
    copy->opaque = desc->opaque;
    copy->init = desc->init;

    memset(&info, 0, sizeof(info));
    info.name = type_name;
    info.parent = TYPE_MACHINE;
    info.instance_size = sizeof(MachineState);
    info.class_size = sizeof(ChipExtMachineClass);
    info.class_init = chip_ext_machine_class_init;
    info.class_data = copy;
    /* type_register_static() copies the TypeInfo, type name included. */
    type_register_static(&info);

    g_free(type_name);
    return 0;
}

static int32_t
chip_ext_register_peripheral(const QemuChipExtensionPeripheralDesc *desc,
                             QemuChipExtensionError *error)
{
    ChipExtPeripheralDesc *copy;
    TypeInfo info;
    uint32_t i, n;

    if (!desc || desc->struct_size < sizeof(*desc)) {
        chip_ext_error_setf(error, "peripheral descriptor is too small");
        return -1;
    }
    if (!desc->name || !desc->name[0]) {
        chip_ext_error_setf(error, "peripheral name is missing");
        return -1;
    }
    if (!chip_ext_type_name_valid(desc->name)) {
        chip_ext_error_setf(error, "invalid peripheral name '%s'", desc->name);
        return -1;
    }
    if (module_object_class_by_name(desc->name)) {
        chip_ext_error_setf(error, "peripheral type '%s' already exists",
                            desc->name);
        return -1;
    }
    if (!desc->ops.realize || !desc->ops.unrealize) {
        chip_ext_error_setf(error,
                            "peripheral '%s' must provide realize and unrealize",
                            desc->name);
        return -1;
    }

    n = desc->num_mmio_regions;
    if (n > QDEV_MAX_MMIO) {
        chip_ext_error_setf(error, "peripheral '%s' has %u MMIO regions "
                            "(limit %u)", desc->name, n, QDEV_MAX_MMIO);
        return -1;
    }
    if (n && !desc->mmio_regions) {
        chip_ext_error_setf(error, "peripheral '%s' has no MMIO region array",
                            desc->name);
        return -1;
    }
    if (n && (!desc->ops.mmio_read || !desc->ops.mmio_write)) {
        chip_ext_error_setf(error, "peripheral '%s' has MMIO regions but no "
                            "mmio read/write ops", desc->name);
        return -1;
    }
    for (i = 0; i < n; i++) {
        const QemuChipExtensionMmioRegion *r = &desc->mmio_regions[i];

        if (!r->size) {
            chip_ext_error_setf(error, "peripheral '%s' MMIO region %u has "
                                "zero size", desc->name, i);
            return -1;
        }
        if ((r->min_access_size > 8 || r->max_access_size > 8) ||
            (r->min_access_size & (r->min_access_size - 1)) ||
            (r->max_access_size & (r->max_access_size - 1)) ||
            (r->min_access_size && !r->max_access_size) ||
            (r->min_access_size > r->max_access_size &&
             r->max_access_size)) {
            chip_ext_error_setf(error, "peripheral '%s' MMIO region %u has "
                                "invalid access sizes %u/%u", desc->name, i,
                                r->min_access_size, r->max_access_size);
            return -1;
        }
    }

    if (desc->num_irqs > CHIP_EXT_MAX_IRQS) {
        chip_ext_error_setf(error, "peripheral '%s' has too many IRQ lines",
                            desc->name);
        return -1;
    }
    if (desc->num_gpio_inputs > CHIP_EXT_MAX_GPIO_LINES ||
        desc->num_gpio_outputs > CHIP_EXT_MAX_GPIO_LINES) {
        chip_ext_error_setf(error, "peripheral '%s' has too many GPIO lines",
                            desc->name);
        return -1;
    }
    if (desc->num_input_clocks > CHIP_EXT_MAX_CLOCKS ||
        desc->num_output_clocks > CHIP_EXT_MAX_CLOCKS) {
        chip_ext_error_setf(error, "peripheral '%s' has too many clocks",
                            desc->name);
        return -1;
    }
    if (desc->num_uarts > CHIP_EXT_MAX_UARTS) {
        chip_ext_error_setf(error, "peripheral '%s' has too many UART ports",
                            desc->name);
        return -1;
    }

    if ((desc->num_input_clocks && !desc->input_clock_names) ||
        (desc->num_output_clocks && !desc->output_clock_names)) {
        chip_ext_error_setf(error, "peripheral '%s' has no clock name array",
                            desc->name);
        return -1;
    }
    for (i = 0; i < desc->num_input_clocks; i++) {
        if (!desc->input_clock_names[i] || !desc->input_clock_names[i][0]) {
            chip_ext_error_setf(error, "peripheral '%s' input clock %u has no "
                                "name", desc->name, i);
            return -1;
        }
    }
    for (i = 0; i < desc->num_output_clocks; i++) {
        if (!desc->output_clock_names[i] || !desc->output_clock_names[i][0]) {
            chip_ext_error_setf(error, "peripheral '%s' output clock %u has no "
                                "name", desc->name, i);
            return -1;
        }
    }

    copy = g_new0(ChipExtPeripheralDesc, 1);
    copy->name = g_strdup(desc->name);
    copy->description = g_strdup(desc->description);
    copy->num_mmio_regions = n;
    if (n) {
        copy->mmio_regions = g_new0(QemuChipExtensionMmioRegion, n);
        memcpy(copy->mmio_regions, desc->mmio_regions,
               n * sizeof(*copy->mmio_regions));
    }
    copy->num_irqs = desc->num_irqs;
    copy->num_gpio_inputs = desc->num_gpio_inputs;
    copy->num_gpio_outputs = desc->num_gpio_outputs;
    copy->num_input_clocks = desc->num_input_clocks;
    if (desc->num_input_clocks) {
        copy->input_clock_names = g_new0(char *, desc->num_input_clocks);
        for (i = 0; i < desc->num_input_clocks; i++) {
            copy->input_clock_names[i] = g_strdup(desc->input_clock_names[i]);
        }
    }
    copy->num_output_clocks = desc->num_output_clocks;
    if (desc->num_output_clocks) {
        copy->output_clock_names = g_new0(char *, desc->num_output_clocks);
        for (i = 0; i < desc->num_output_clocks; i++) {
            copy->output_clock_names[i] =
                g_strdup(desc->output_clock_names[i]);
        }
    }
    copy->num_uarts = desc->num_uarts;
    copy->opaque = desc->opaque;
    copy->ops = desc->ops;

    memset(&info, 0, sizeof(info));
    info.name = copy->name;
    info.parent = TYPE_SYS_BUS_DEVICE;
    info.instance_size = sizeof(ChipExtDevice);
    info.class_size = sizeof(ChipExtDeviceClass);
    info.class_init = chip_ext_peripheral_class_init;
    info.instance_init = chip_ext_peripheral_instance_init;
    info.instance_finalize = chip_ext_peripheral_instance_finalize;
    info.class_data = copy;
    type_register_static(&info);

    return 0;
}

/* --- host entry points -------------------------------------------------- */

static const char *
chip_ext_machine_get_cpu_type(QemuChipExtensionMachine *machine)
{
    MachineState *ms = chip_ext_machine(machine);

    return ms ? ms->cpu_type : NULL;
}

static const char *
chip_ext_machine_get_kernel_filename(QemuChipExtensionMachine *machine)
{
    MachineState *ms = chip_ext_machine(machine);

    return ms ? ms->kernel_filename : NULL;
}

static QemuChipExtensionMemory *
chip_ext_machine_get_ram(QemuChipExtensionMachine *machine)
{
    MachineState *ms = chip_ext_machine(machine);

    return ms && ms->ram ? (QemuChipExtensionMemory *)ms->ram : NULL;
}

static QemuChipExtensionMemory *
chip_ext_machine_get_system_memory(QemuChipExtensionMachine *machine)
{
    if (!chip_ext_machine(machine)) {
        return NULL;
    }
    return (QemuChipExtensionMemory *)get_system_memory();
}

static bool chip_ext_cache_size_valid(uint32_t size)
{
    return size == 1 || size == 2 || size == 4 || size == 8;
}

static ChipExtCacheRegion *chip_ext_cache_region_for_mr(MemoryRegion *mr)
{
    if (!mr || !chip_ext_cache_mrs) {
        return NULL;
    }
    return g_hash_table_lookup(chip_ext_cache_mrs, mr);
}

static uint64_t chip_ext_cache_mr_read(void *opaque, hwaddr addr,
                                       unsigned size)
{
    ChipExtCacheRegion *region = opaque;

    if (!chip_ext_cache_size_valid(size)) {
        return 0;
    }
    return region->cache->ops.read(region->cache->state, region->region,
                                   addr, size,
                                   QEMU_CHIP_EXTENSION_MEMORY_ACCESS_CPU);
}

static void chip_ext_cache_mr_write(void *opaque, hwaddr addr,
                                    uint64_t value, unsigned size)
{
    ChipExtCacheRegion *region = opaque;

    if (!chip_ext_cache_size_valid(size)) {
        return;
    }
    region->cache->ops.write(region->cache->state, region->region, addr,
                             value, size,
                             QEMU_CHIP_EXTENSION_MEMORY_ACCESS_CPU);
}

static QemuChipExtensionCache *
chip_ext_cache_create(QemuChipExtensionMachine *machine, const char *name,
                      void *state, const QemuChipExtensionCacheOps *ops,
                      QemuChipExtensionError *error)
{
    MachineState *ms = chip_ext_current_machine(machine, error);
    ChipExtCache *cache;

    if (!ms) {
        return NULL;
    }
    if (chip_ext_cache) {
        chip_ext_error_setf(error,
                            "machine already has a coherence controller");
        return NULL;
    }
    if (!name || !name[0]) {
        chip_ext_error_setf(error, "cache controller name is missing");
        return NULL;
    }
    if (!ops || ops->struct_size < sizeof(*ops)) {
        chip_ext_error_setf(error, "cache operations table is too small");
        return NULL;
    }
    if (!ops->read || !ops->write || !ops->set_enabled ||
        !ops->maintenance) {
        chip_ext_error_setf(error,
                            "cache controller must provide read, write, "
                            "set_enabled and maintenance operations");
        return NULL;
    }

    cache = g_new0(ChipExtCache, 1);
    cache->name = g_strdup(name);
    cache->machine = ms;
    cache->state = state;
    cache->ops = *ops;
    cache->regions = g_ptr_array_new();
    cache->mapped = g_ptr_array_new();
    if (!chip_ext_cache_mrs) {
        chip_ext_cache_mrs = g_hash_table_new(NULL, NULL);
    }
    chip_ext_cache = cache;
    return (QemuChipExtensionCache *)cache;
}

static QemuChipExtensionMemory *
chip_ext_cache_region_new(QemuChipExtensionCache *cache, const char *name,
                          uint32_t region, uint64_t size,
                          QemuChipExtensionError *error)
{
    ChipExtCache *c = (ChipExtCache *)cache;
    g_autofree char *propname = NULL;
    ChipExtCacheRegion *creg;
    guint i;

    if (!c || c != chip_ext_cache) {
        chip_ext_error_setf(error, "invalid cache controller handle");
        return NULL;
    }
    if (!c->machine || OBJECT(c->machine) != qdev_get_machine()) {
        chip_ext_error_setf(error,
                            "cache controller is not for the running machine");
        return NULL;
    }
    if (!name || !name[0]) {
        chip_ext_error_setf(error, "cache region name is missing");
        return NULL;
    }
    if (!size) {
        chip_ext_error_setf(error, "cache region '%s' has zero size", name);
        return NULL;
    }
    for (i = 0; i < c->regions->len; i++) {
        ChipExtCacheRegion *existing = g_ptr_array_index(c->regions, i);

        if (existing->region == region) {
            chip_ext_error_setf(error,
                                "cache region %u is already defined", region);
            return NULL;
        }
    }

    propname = chip_ext_region_propname(name);
    if (object_property_find(machine_get_container("unattached"), propname)) {
        chip_ext_error_setf(error, "cache region name '%s' is already used",
                            name);
        return NULL;
    }

    creg = g_new0(ChipExtCacheRegion, 1);
    creg->cache = c;
    creg->region = region;
    creg->size = size;
    creg->ops.read = chip_ext_cache_mr_read;
    creg->ops.write = chip_ext_cache_mr_write;
    creg->ops.endianness = DEVICE_LITTLE_ENDIAN;
    creg->ops.valid.min_access_size = 1;
    creg->ops.valid.max_access_size = 8;
    creg->ops.valid.unaligned = true;
    creg->ops.impl.min_access_size = 1;
    creg->ops.impl.max_access_size = 8;
    creg->ops.impl.unaligned = true;
    memory_region_init_io(&creg->mr, NULL, &creg->ops, creg, name, size);

    g_ptr_array_add(c->regions, creg);
    g_hash_table_insert(chip_ext_cache_mrs, &creg->mr, creg);
    return (QemuChipExtensionMemory *)&creg->mr;
}

static QemuChipExtensionMemory *
chip_ext_memory_new_ram(QemuChipExtensionMachine *machine, const char *name,
                        uint64_t size, QemuChipExtensionError *error)
{
    MachineState *ms = chip_ext_current_machine(machine, error);
    g_autofree char *propname = NULL;
    MemoryRegion *mr;
    Error *local_err = NULL;

    if (!ms) {
        return NULL;
    }
    if (!name || !name[0]) {
        chip_ext_error_setf(error, "memory region name is missing");
        return NULL;
    }
    if (!size) {
        chip_ext_error_setf(error, "memory region '%s' has zero size", name);
        return NULL;
    }

    /* RAM has no owner, so it lands in the machine's "unattached" container. */
    propname = chip_ext_region_propname(name);
    if (object_property_find(machine_get_container("unattached"), propname)) {
        chip_ext_error_setf(error, "memory region name '%s' is already used",
                            name);
        return NULL;
    }

    mr = g_new0(MemoryRegion, 1);
    if (!memory_region_init_ram(mr, NULL, name, size, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot create RAM region");
        error_free(local_err);
        g_free(mr);
        return NULL;
    }
    return (QemuChipExtensionMemory *)mr;
}

static QemuChipExtensionMemory *
chip_ext_memory_new_rom(QemuChipExtensionMachine *machine, const char *name,
                        uint64_t size, QemuChipExtensionError *error)
{
    MachineState *ms = chip_ext_current_machine(machine, error);
    g_autofree char *propname = NULL;
    MemoryRegion *mr;
    Error *local_err = NULL;

    if (!ms) {
        return NULL;
    }
    if (!name || !name[0]) {
        chip_ext_error_setf(error, "memory region name is missing");
        return NULL;
    }
    if (!size) {
        chip_ext_error_setf(error, "memory region '%s' has zero size", name);
        return NULL;
    }

    propname = chip_ext_region_propname(name);
    if (object_property_find(machine_get_container("unattached"), propname)) {
        chip_ext_error_setf(error, "memory region name '%s' is already used",
                            name);
        return NULL;
    }

    mr = g_new0(MemoryRegion, 1);
    if (!memory_region_init_rom(mr, NULL, name, size, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot create ROM region");
        error_free(local_err);
        g_free(mr);
        return NULL;
    }
    return (QemuChipExtensionMemory *)mr;
}

static QemuChipExtensionMemory *
chip_ext_memory_new_alias(QemuChipExtensionMachine *machine, const char *name,
                          QemuChipExtensionMemory *original, uint64_t offset,
                          uint64_t size, QemuChipExtensionError *error)
{
    MachineState *ms = chip_ext_current_machine(machine, error);
    g_autofree char *propname = NULL;
    MemoryRegion *mr = (MemoryRegion *)original;

    if (!ms) {
        return NULL;
    }
    if (!name || !name[0]) {
        chip_ext_error_setf(error, "memory region name is missing");
        return NULL;
    }
    if (!mr) {
        chip_ext_error_setf(error, "alias '%s' has no original region", name);
        return NULL;
    }
    if (chip_ext_cache_region_for_mr(mr)) {
        chip_ext_error_setf(error,
                            "alias '%s' cannot alias a cacheable region", name);
        return NULL;
    }
    if (!size) {
        chip_ext_error_setf(error, "memory region '%s' has zero size", name);
        return NULL;
    }
    if (offset > memory_region_size(mr) ||
        size > memory_region_size(mr) - offset) {
        chip_ext_error_setf(error, "alias '%s' exceeds its original region",
                            name);
        return NULL;
    }

    /* Aliases are owned by the machine object. */
    propname = chip_ext_region_propname(name);
    if (object_property_find(OBJECT(ms), propname)) {
        chip_ext_error_setf(error, "memory region name '%s' is already used",
                            name);
        return NULL;
    }

    mr = g_new0(MemoryRegion, 1);
    memory_region_init_alias(mr, OBJECT(ms), name, (MemoryRegion *)original,
                             offset, size);
    return (QemuChipExtensionMemory *)mr;
}

static int32_t chip_ext_memory_map(QemuChipExtensionMemory *memory,
                                   uint64_t address)
{
    MemoryRegion *mr = (MemoryRegion *)memory;
    ChipExtCacheRegion *creg;

    if (!mr) {
        return -1;
    }
    if (!chip_ext_mapped) {
        chip_ext_mapped = g_hash_table_new(NULL, NULL);
    }
    if (g_hash_table_contains(chip_ext_mapped, mr)) {
        return -1;
    }

    creg = chip_ext_cache_region_for_mr(mr);
    if (creg) {
        uint64_t size = memory_region_size(mr);
        uint64_t end;
        guint i;

        if (address > UINT64_MAX - size) {
            return -1;
        }
        end = address + size;
        for (i = 0; i < creg->cache->mapped->len; i++) {
            ChipExtCacheRegion *other =
                g_ptr_array_index(creg->cache->mapped, i);

            if (address < other->base + other->size &&
                other->base < end) {
                return -1;
            }
        }
    }

    memory_region_add_subregion(get_system_memory(), address, mr);
    if (creg) {
        creg->base = address;
        creg->mapped = true;
        g_ptr_array_add(creg->cache->mapped, creg);
    }
    g_hash_table_insert(chip_ext_mapped, mr, GINT_TO_POINTER(1));
    return 0;
}

static QemuChipExtensionClock *
chip_ext_clock_new(QemuChipExtensionMachine *machine, const char *name,
                   uint32_t hz)
{
    MachineState *ms = chip_ext_current_machine(machine, NULL);
    Clock *clk;

    if (!ms || !name || !name[0]) {
        return NULL;
    }
    if (object_property_find(OBJECT(ms), name)) {
        return NULL;
    }

    clk = clock_new(OBJECT(ms), name);
    clock_set_hz(clk, hz);
    return (QemuChipExtensionClock *)clk;
}

static QemuChipExtensionDevice *
chip_ext_device_new(QemuChipExtensionMachine *machine, const char *type,
                    const char *name, QemuChipExtensionError *error)
{
    MachineState *ms = chip_ext_current_machine(machine, error);
    ObjectClass *oc;
    DeviceClass *dc;
    DeviceState *dev;
    Object *container;
    Error *local_err = NULL;

    if (!ms) {
        return NULL;
    }
    if (!type || !type[0]) {
        chip_ext_error_setf(error, "device type is missing");
        return NULL;
    }
    if (name && !chip_ext_id_wellformed(name)) {
        chip_ext_error_setf(error, "invalid device id '%s'", name);
        return NULL;
    }

    oc = module_object_class_by_name(type);
    if (!oc) {
        chip_ext_error_setf(error, "unknown device type '%s'", type);
        return NULL;
    }
    if (object_class_is_abstract(oc)) {
        chip_ext_error_setf(error, "device type '%s' is abstract", type);
        return NULL;
    }
    if (!object_class_dynamic_cast(oc, TYPE_DEVICE)) {
        chip_ext_error_setf(error, "type '%s' is not a device", type);
        return NULL;
    }

    dev = qdev_new(type);
    dc = DEVICE_GET_CLASS(dev);
    if (dc->bus_type &&
        !object_dynamic_cast(OBJECT(sysbus_get_default()), dc->bus_type)) {
        chip_ext_error_setf(error, "device type '%s' needs a '%s' bus",
                            type, dc->bus_type);
        object_unref(OBJECT(dev));
        return NULL;
    }

    container = machine_get_container(name ? "peripheral" :
                                      "peripheral-anon");
    if (name) {
        ObjectProperty *prop;

        prop = object_property_try_add_child(container, name, OBJECT(dev),
                                             &local_err);
        if (!prop) {
            chip_ext_error_report(error, local_err, "cannot add device");
            error_free(local_err);
            object_unref(OBJECT(dev));
            return NULL;
        }
        dev->id = g_strdup(name);
    } else {
        static int anon_count;
        g_autofree char *anon = g_strdup_printf("device[%d]", anon_count++);

        object_property_add_child(container, anon, OBJECT(dev));
    }

    /* The machine container owns the device from this point onward. */
    object_unref(OBJECT(dev));
    return (QemuChipExtensionDevice *)dev;
}

static int32_t chip_ext_device_set_int(QemuChipExtensionDevice *device,
                                       const char *property, int64_t value,
                                       QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    Error *local_err = NULL;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (!property) {
        chip_ext_error_setf(error, "property name is missing");
        return -1;
    }
    if (!object_property_set_int(OBJECT(dev), property, value, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot set property");
        error_free(local_err);
        return -1;
    }
    return 0;
}

static int32_t chip_ext_device_set_uint(QemuChipExtensionDevice *device,
                                        const char *property, uint64_t value,
                                        QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    Error *local_err = NULL;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (!property) {
        chip_ext_error_setf(error, "property name is missing");
        return -1;
    }
    if (!object_property_set_uint(OBJECT(dev), property, value, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot set property");
        error_free(local_err);
        return -1;
    }
    return 0;
}

static int32_t chip_ext_device_set_bool(QemuChipExtensionDevice *device,
                                        const char *property, bool value,
                                        QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    Error *local_err = NULL;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (!property) {
        chip_ext_error_setf(error, "property name is missing");
        return -1;
    }
    if (!object_property_set_bool(OBJECT(dev), property, value, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot set property");
        error_free(local_err);
        return -1;
    }
    return 0;
}

static int32_t chip_ext_device_set_string(QemuChipExtensionDevice *device,
                                          const char *property,
                                          const char *value,
                                          QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    Error *local_err = NULL;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (!property || !value) {
        chip_ext_error_setf(error, "property name or value is missing");
        return -1;
    }
    if (!object_property_set_str(OBJECT(dev), property, value, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot set property");
        error_free(local_err);
        return -1;
    }
    return 0;
}

static int32_t chip_ext_device_set_memory(QemuChipExtensionDevice *device,
                                          const char *property,
                                          QemuChipExtensionMemory *memory,
                                          QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    MemoryRegion *mr = (MemoryRegion *)memory;
    const char *type;
    Error *local_err = NULL;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (!property || !mr) {
        chip_ext_error_setf(error, "property or memory region is missing");
        return -1;
    }

    type = object_property_get_type(OBJECT(dev), property, NULL);
    if (!type) {
        chip_ext_error_setf(error, "device has no property '%s'", property);
        return -1;
    }
    if (!g_str_has_prefix(type, "link<")) {
        chip_ext_error_setf(error, "property '%s' is not a link", property);
        return -1;
    }

    if (!object_property_set_link(OBJECT(dev), property, OBJECT(mr),
                                  &local_err)) {
        chip_ext_error_report(error, local_err, "cannot set link property");
        error_free(local_err);
        return -1;
    }
    return 0;
}

static int32_t chip_ext_device_realize(QemuChipExtensionDevice *device,
                                       QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    BusState *bus = NULL;
    Error *local_err = NULL;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (dev->realized) {
        chip_ext_error_setf(error, "device is already realized");
        return -1;
    }

    if (DEVICE_GET_CLASS(dev)->bus_type) {
        const char *bus_type = DEVICE_GET_CLASS(dev)->bus_type;

        if (object_dynamic_cast(OBJECT(sysbus_get_default()), bus_type)) {
            bus = sysbus_get_default();
        } else {
            chip_ext_error_setf(error, "device type '%s' needs a '%s' bus",
                                object_get_typename(OBJECT(dev)), bus_type);
            return -1;
        }
    }

    if (!qdev_realize(dev, bus, &local_err)) {
        chip_ext_error_report(error, local_err, "device realize failed");
        error_free(local_err);
        return -1;
    }
    return 0;
}

static int32_t chip_ext_device_mmio_map(QemuChipExtensionDevice *device,
                                        uint32_t region, uint64_t address,
                                        QemuChipExtensionError *error)
{
    SysBusDevice *sbus = chip_ext_sysbus(device);

    if (!sbus) {
        chip_ext_error_setf(error, "device is not a system bus device");
        return -1;
    }
    if (region > INT_MAX || !sysbus_has_mmio(sbus, region)) {
        chip_ext_error_setf(error, "device has no MMIO region %u", region);
        return -1;
    }

    sysbus_mmio_map(sbus, region, address);
    return 0;
}

static int32_t chip_ext_device_connect_irq(QemuChipExtensionDevice *source,
                                           uint32_t source_line,
                                           QemuChipExtensionDevice *target,
                                           uint32_t target_line,
                                           QemuChipExtensionError *error)
{
    SysBusDevice *src = chip_ext_sysbus(source);
    DeviceState *tgt = chip_ext_device(target);

    if (!src) {
        chip_ext_error_setf(error, "IRQ source is not a system bus device");
        return -1;
    }
    if (source_line > INT_MAX || !sysbus_has_irq(src, source_line)) {
        chip_ext_error_setf(error, "IRQ source has no line %u", source_line);
        return -1;
    }
    if (!tgt) {
        chip_ext_error_setf(error, "IRQ target is not a device");
        return -1;
    }
    if (!chip_ext_gpio_in_exists(tgt, target_line)) {
        chip_ext_error_setf(error, "IRQ target has no input line %u",
                            target_line);
        return -1;
    }

    sysbus_connect_irq(src, source_line, qdev_get_gpio_in(tgt, target_line));
    return 0;
}

static int32_t chip_ext_device_connect_gpio(QemuChipExtensionDevice *source,
                                            uint32_t source_line,
                                            QemuChipExtensionDevice *target,
                                            uint32_t target_line,
                                            QemuChipExtensionError *error)
{
    DeviceState *src = chip_ext_device(source);
    DeviceState *tgt = chip_ext_device(target);

    if (!src) {
        chip_ext_error_setf(error, "GPIO source is not a device");
        return -1;
    }
    if (!tgt) {
        chip_ext_error_setf(error, "GPIO target is not a device");
        return -1;
    }
    if (!chip_ext_gpio_out_exists(src, source_line)) {
        chip_ext_error_setf(error, "GPIO source has no output line %u",
                            source_line);
        return -1;
    }
    if (!chip_ext_gpio_in_exists(tgt, target_line)) {
        chip_ext_error_setf(error, "GPIO target has no input line %u",
                            target_line);
        return -1;
    }

    qdev_connect_gpio_out(src, source_line,
                          qdev_get_gpio_in(tgt, target_line));
    return 0;
}

static int32_t
chip_ext_device_connect_clock(QemuChipExtensionDevice *device,
                              const char *input_name,
                              QemuChipExtensionClock *source,
                              QemuChipExtensionError *error)
{
    DeviceState *dev = chip_ext_device(device);
    NamedClockList *ncl;

    if (!dev) {
        chip_ext_error_setf(error, "invalid device");
        return -1;
    }
    if (!source) {
        chip_ext_error_setf(error, "source clock is missing");
        return -1;
    }
    if (!input_name || !input_name[0]) {
        chip_ext_error_setf(error, "input clock name is missing");
        return -1;
    }
    if (dev->realized) {
        chip_ext_error_setf(error,
                            "clocks must be connected before realization");
        return -1;
    }

    ncl = chip_ext_clocklist(dev, input_name);
    if (!ncl || ncl->output) {
        chip_ext_error_setf(error, "device has no input clock '%s'",
                            input_name);
        return -1;
    }

    qdev_connect_clock_in(dev, input_name, (Clock *)source);
    return 0;
}

static int32_t chip_ext_device_attach_uart(QemuChipExtensionDevice *device,
                                           uint32_t port,
                                           uint32_t serial_index,
                                           QemuChipExtensionError *error)
{
    ChipExtDevice *cd = chip_ext_peripheral(device);
    ChipExtUart *uart;
    Chardev *chr;
    Error *local_err = NULL;

    if (!cd) {
        chip_ext_error_setf(error,
                            "device is not a chip extension peripheral");
        return -1;
    }
    if (!cd->uarts) {
        chip_ext_error_setf(error, "device must be realized first");
        return -1;
    }
    if (port >= cd->desc->num_uarts) {
        chip_ext_error_setf(error, "device has no UART port %u", port);
        return -1;
    }
    if (serial_index > INT_MAX) {
        chip_ext_error_setf(error, "serial index %u is out of range",
                            serial_index);
        return -1;
    }

    uart = &cd->uarts[port];
    if (uart->attached) {
        chip_ext_error_setf(error, "UART port %u is already attached", port);
        return -1;
    }
    chr = serial_hd((int)serial_index);
    if (!chr) {
        chip_ext_error_setf(error, "no serial device at index %u",
                            serial_index);
        return -1;
    }
    if (!qemu_chr_fe_init(&uart->fe, chr, &local_err)) {
        chip_ext_error_report(error, local_err, "cannot attach chardev");
        error_free(local_err);
        return -1;
    }

    uart->attached = true;
    qemu_chr_fe_set_handlers(&uart->fe, chip_ext_uart_can_read,
                             chip_ext_uart_read, chip_ext_uart_event, NULL,
                             uart, NULL, true);
    return 0;
}

static int32_t chip_ext_device_uart_write(QemuChipExtensionDevice *device,
                                          uint32_t port,
                                          const uint8_t *buffer, int32_t size)
{
    ChipExtDevice *cd = chip_ext_peripheral(device);
    ChipExtUart *uart;

    if (!cd || !cd->uarts || port >= cd->desc->num_uarts) {
        return -1;
    }
    if (!buffer || size <= 0) {
        return -1;
    }
    uart = &cd->uarts[port];
    if (!uart->attached) {
        return -1;
    }
    return qemu_chr_fe_write(&uart->fe, buffer, size);
}

static void chip_ext_device_set_irq(QemuChipExtensionDevice *device,
                                    uint32_t line, int32_t level)
{
    ChipExtDevice *cd = chip_ext_peripheral(device);

    if (!cd || line >= cd->desc->num_irqs) {
        return;
    }
    qemu_set_irq(cd->irqs[line], level);
}

static void chip_ext_device_set_gpio(QemuChipExtensionDevice *device,
                                     uint32_t line, int32_t level)
{
    ChipExtDevice *cd = chip_ext_peripheral(device);

    if (!cd || line >= cd->desc->num_gpio_outputs) {
        return;
    }
    qemu_set_irq(cd->gpio_out[line], level);
}

static uint32_t chip_ext_device_clock_get_hz(QemuChipExtensionDevice *device,
                                             const char *name)
{
    DeviceState *dev = chip_ext_device(device);
    Clock *clk = chip_ext_clock(dev, name);

    return clk ? clock_get_hz(clk) : 0;
}

static void chip_ext_device_clock_set_hz(QemuChipExtensionDevice *device,
                                         const char *name, uint32_t hz)
{
    DeviceState *dev = chip_ext_device(device);
    Clock *clk = chip_ext_clock(dev, name);

    if (!clk) {
        return;
    }
    if (clock_has_source(clk)) {
        /* Driven by a source clock: only update the local period. */
        clock_set_hz(clk, hz);
    } else {
        clock_update_hz(clk, hz);
    }
}

static bool chip_ext_cache_find_mapped(ChipExtCache *cache, uint64_t address,
                                       ChipExtCacheRegion **out)
{
    guint i;

    for (i = 0; i < cache->mapped->len; i++) {
        ChipExtCacheRegion *region = g_ptr_array_index(cache->mapped, i);

        if (address >= region->base &&
            address - region->base < region->size) {
            *out = region;
            return true;
        }
    }
    return false;
}

static uint64_t chip_ext_cache_next_mapped(ChipExtCache *cache,
                                           uint64_t address)
{
    uint64_t next = UINT64_MAX;
    guint i;

    for (i = 0; i < cache->mapped->len; i++) {
        ChipExtCacheRegion *region = g_ptr_array_index(cache->mapped, i);

        if (region->base > address && region->base < next) {
            next = region->base;
        }
    }
    return next;
}

static uint32_t chip_ext_cache_chunk_len(uint64_t limit)
{
    if (limit >= 8) {
        return 8;
    }
    if (limit >= 4) {
        return 4;
    }
    if (limit >= 2) {
        return 2;
    }
    return 1;
}

static int32_t chip_ext_device_dma_transfer(QemuChipExtensionDevice *device,
                                            uint64_t address, uint8_t *buffer,
                                            uint32_t size, bool is_write)
{
    ChipExtCache *cache = chip_ext_cache;
    uint32_t done = 0;

    if (!device) {
        return -1;
    }
    if (!size) {
        return 0;
    }
    if (!buffer) {
        return -1;
    }
    if (address > UINT64_MAX - (uint64_t)size) {
        return -1;
    }

    while (done < size) {
        uint64_t current = address + done;
        uint32_t remaining = size - done;
        ChipExtCacheRegion *region = NULL;

        if (cache && chip_ext_cache_find_mapped(cache, current, &region)) {
            uint64_t offset = current - region->base;
            uint64_t limit = MIN((uint64_t)remaining,
                                 region->size - offset);
            uint32_t chunk;

            if (offset & 7) {
                uint64_t boundary = 8 - (offset & 7);

                if (boundary < limit) {
                    limit = boundary;
                }
            }
            chunk = chip_ext_cache_chunk_len(limit);
            if (!chip_ext_cache_size_valid(chunk)) {
                return -1;
            }
            if (is_write) {
                uint64_t value = ldn_le_p(buffer + done, chunk);

                if (!region->cache->ops.write) {
                    return -1;
                }
                region->cache->ops.write(
                    region->cache->state, region->region, offset, value,
                    chunk, QEMU_CHIP_EXTENSION_MEMORY_ACCESS_DMA);
            } else {
                uint64_t value;

                if (!region->cache->ops.read) {
                    return -1;
                }
                value = region->cache->ops.read(
                    region->cache->state, region->region, offset, chunk,
                    QEMU_CHIP_EXTENSION_MEMORY_ACCESS_DMA);
                stn_le_p(buffer + done, chunk, value);
            }
            done += chunk;
        } else {
            uint64_t limit = remaining;
            uint32_t chunk;

            if (cache) {
                uint64_t next = chip_ext_cache_next_mapped(cache, current);

                if (next != UINT64_MAX && next - current < limit) {
                    limit = next - current;
                }
            }
            if (!limit) {
                return -1;
            }
            chunk = (uint32_t)limit;
            if (address_space_rw(&address_space_memory, current,
                                 MEMTXATTRS_UNSPECIFIED, buffer + done,
                                 chunk, is_write) != MEMTX_OK) {
                return -1;
            }
            done += chunk;
        }
    }
    return 0;
}

static int32_t chip_ext_device_dma_read(QemuChipExtensionDevice *device,
                                        uint64_t address, uint8_t *buffer,
                                        uint32_t size)
{
    return chip_ext_device_dma_transfer(device, address, buffer, size, false);
}

static int32_t chip_ext_device_dma_write(QemuChipExtensionDevice *device,
                                         uint64_t address,
                                         const uint8_t *buffer, uint32_t size)
{
    return chip_ext_device_dma_transfer(device, address, (uint8_t *)buffer,
                                        size, true);
}

static QemuChipExtensionTimer *
chip_ext_timer_new(QemuChipExtensionDevice *device, uint32_t timer_id)
{
    ChipExtDevice *cd = chip_ext_peripheral(device);
    ChipExtTimer *timer;

    if (!cd || timer_id >= CHIP_EXT_MAX_TIMERS || cd->timers[timer_id]) {
        return NULL;
    }

    timer = g_new0(ChipExtTimer, 1);
    timer->dev = cd;
    timer->timer_id = timer_id;
    timer->timer = timer_new(QEMU_CLOCK_VIRTUAL, SCALE_NS,
                             chip_ext_timer_fire, timer);
    cd->timers[timer_id] = timer;
    return (QemuChipExtensionTimer *)timer;
}

static void chip_ext_timer_mod_after_ns(QemuChipExtensionTimer *handle,
                                        uint64_t delay_ns)
{
    ChipExtTimer *timer = (ChipExtTimer *)handle;
    int64_t now, expire;

    if (!timer) {
        return;
    }

    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (delay_ns >= (uint64_t)INT64_MAX) {
        expire = INT64_MAX;
    } else {
        int64_t delta = (int64_t)delay_ns;

        expire = (now > INT64_MAX - delta) ? INT64_MAX : now + delta;
    }
    timer_mod(timer->timer, expire);
}

static void chip_ext_timer_cancel(QemuChipExtensionTimer *handle)
{
    ChipExtTimer *timer = (ChipExtTimer *)handle;

    if (timer) {
        timer_del(timer->timer);
    }
}

static int64_t chip_ext_clock_get_virtual_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

bool qemu_chip_extension_cache_available(void)
{
    return chip_ext_cache != NULL;
}

void qemu_chip_extension_cache_reset(void)
{
    if (chip_ext_cache) {
        chip_ext_cache->ops.set_enabled(chip_ext_cache->state, false, true);
    }
}

void qemu_chip_extension_cache_set_enabled(bool enabled, bool secure)
{
    if (chip_ext_cache) {
        chip_ext_cache->ops.set_enabled(chip_ext_cache->state, enabled,
                                        secure);
    }
}

int32_t qemu_chip_extension_cache_maintenance(QemuChipExtensionCacheOp op,
                                              uint64_t address, bool secure)
{
    int32_t ret;

    if (!chip_ext_cache) {
        return -1;
    }
    ret = chip_ext_cache->ops.maintenance(chip_ext_cache->state, op, address,
                                          secure);
    if (ret != 0) {
        qemu_log_mask(LOG_UNIMP,
                      "chip extension cache: maintenance operation %d "
                      "is not implemented for address 0x%" PRIx64 "\n",
                      (int)op, address);
    }
    return ret;
}

static const QemuChipExtensionHost chip_ext_host = {
    .abi_version = QEMU_CHIP_EXTENSION_ABI_VERSION,
    .struct_size = sizeof(QemuChipExtensionHost),

    .register_machine = chip_ext_register_machine,
    .register_peripheral = chip_ext_register_peripheral,

    .machine_get_cpu_type = chip_ext_machine_get_cpu_type,
    .machine_get_kernel_filename = chip_ext_machine_get_kernel_filename,
    .machine_get_ram = chip_ext_machine_get_ram,
    .machine_get_system_memory = chip_ext_machine_get_system_memory,

    .memory_new_ram = chip_ext_memory_new_ram,
    .memory_new_rom = chip_ext_memory_new_rom,
    .memory_new_alias = chip_ext_memory_new_alias,
    .memory_map = chip_ext_memory_map,

    .clock_new = chip_ext_clock_new,

    .device_new = chip_ext_device_new,
    .device_set_int = chip_ext_device_set_int,
    .device_set_uint = chip_ext_device_set_uint,
    .device_set_bool = chip_ext_device_set_bool,
    .device_set_string = chip_ext_device_set_string,
    .device_set_memory = chip_ext_device_set_memory,
    .device_realize = chip_ext_device_realize,
    .device_mmio_map = chip_ext_device_mmio_map,
    .device_connect_irq = chip_ext_device_connect_irq,
    .device_connect_gpio = chip_ext_device_connect_gpio,
    .device_connect_clock = chip_ext_device_connect_clock,

    .device_attach_uart = chip_ext_device_attach_uart,
    .device_uart_write = chip_ext_device_uart_write,

    .device_set_irq = chip_ext_device_set_irq,
    .device_set_gpio = chip_ext_device_set_gpio,
    .device_clock_get_hz = chip_ext_device_clock_get_hz,
    .device_clock_set_hz = chip_ext_device_clock_set_hz,

    .device_dma_read = chip_ext_device_dma_read,
    .device_dma_write = chip_ext_device_dma_write,

    .timer_new = chip_ext_timer_new,
    .timer_mod_after_ns = chip_ext_timer_mod_after_ns,
    .timer_cancel = chip_ext_timer_cancel,
    .clock_get_virtual_ns = chip_ext_clock_get_virtual_ns,

    .cache_create = chip_ext_cache_create,
    .cache_region_new = chip_ext_cache_region_new,
};

/* --- option parsing and loading ----------------------------------------- */

static QemuOptsList qemu_chip_extension_opts = {
    .name = "chip-extension",
    .implied_opt_name = "file",
    .head = QTAILQ_HEAD_INITIALIZER(qemu_chip_extension_opts.head),
    .desc = {
        {
            .name = "file",
            .type = QEMU_OPT_STRING,
            .help = "Path of the chip extension shared library",
        },
        { /* end of list */ }
    },
};

void qemu_chip_extension_add_opts(void)
{
    qemu_add_opts(&qemu_chip_extension_opts);
}

QEMU_DISABLE_CFI
int qemu_chip_extension_load(const char *options, Error **errp)
{
    QemuOpts *opts;
    const char *file;
    g_autofree char *filename = NULL;
    g_autofree char *path = NULL;
    ChipExtLoaded *loaded;
    GModule *module;
    QemuChipExtensionEntry *entry;
    int32_t ret;

    if (!options || !options[0]) {
        error_setg(errp, "no chip extension specified");
        return -1;
    }

    /* "file=/path/lib.so" and the implied "/path/lib.so" both work. */
    opts = qemu_opts_parse(&qemu_chip_extension_opts, options, true, errp);
    if (!opts) {
        return -1;
    }
    file = qemu_opt_get(opts, "file");
    if (!file || !file[0]) {
        error_setg(errp, "chip extension option is missing 'file'");
        qemu_opts_del(opts);
        return -1;
    }
    filename = g_strdup(file);
    path = g_canonicalize_filename(filename, NULL);

    if (!chip_ext_loaded) {
        chip_ext_loaded = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free);
    }
    loaded = g_hash_table_lookup(chip_ext_loaded, path);
    if (loaded) {
        qemu_opts_del(opts);
        if (loaded->status == 0) {
            return 0;
        }
        error_setg(errp, "chip extension '%s' was already loaded and failed",
                   filename);
        return -1;
    }

    module = g_module_open(path, G_MODULE_BIND_LOCAL);
    if (!module) {
        error_setg(errp, "cannot open chip extension '%s': %s", filename,
                   g_module_error());
        qemu_opts_del(opts);
        return -1;
    }

    /*
     * The handle is recorded before the entry point runs and is never
     * closed: types registered by the library must stay valid even when the
     * entry point reports a failure halfway through.
     */
    loaded = g_new0(ChipExtLoaded, 1);
    loaded->module = module;
    loaded->status = -1;
    g_hash_table_insert(chip_ext_loaded, g_steal_pointer(&path), loaded);
    qemu_opts_del(opts);

    if (!g_module_symbol(module, QEMU_CHIP_EXTENSION_ENTRY_SYMBOL,
                         (gpointer *)&entry)) {
        error_setg(errp, "chip extension '%s' does not export '%s'", filename,
                   QEMU_CHIP_EXTENSION_ENTRY_SYMBOL);
        return -1;
    }

    ret = entry(&chip_ext_host);
    loaded->status = ret;
    if (ret != 0) {
        error_setg(errp, "chip extension '%s' rejected the host interface "
                   "(error %d)", filename, ret);
        return -1;
    }
    return 0;
}

#else /* CONFIG_CHIP_EXTENSIONS */

/*
 * The build without chip extensions provides the inline stubs declared in
 * qemu/chip-extension.h; keep the translation unit non-empty.
 */
typedef int chip_extension_disabled;

#endif /* CONFIG_CHIP_EXTENSIONS */
