/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef QEMU_CHIP_EXTENSION_CACHE_H
#define QEMU_CHIP_EXTENSION_CACHE_H

#include "qemu/chip-extension-abi.h"

/*
 * Internal hooks used by ARM system-control code to forward D-cache control
 * and maintenance operations to a registered chip extension coherence
 * controller.  Without CONFIG_CHIP_EXTENSIONS, or before a controller has
 * been registered, every hook is a no-op and CCR.DC remains RAZ/WI.
 */
#ifdef CONFIG_CHIP_EXTENSIONS
bool qemu_chip_extension_cache_available(void);
void qemu_chip_extension_cache_reset(void);
void qemu_chip_extension_cache_set_enabled(bool enabled, bool secure);
int32_t qemu_chip_extension_cache_maintenance(QemuChipExtensionCacheOp op,
                                              uint64_t address, bool secure);
#else
static inline bool qemu_chip_extension_cache_available(void)
{
    return false;
}

static inline void qemu_chip_extension_cache_reset(void)
{
}

static inline void qemu_chip_extension_cache_set_enabled(bool enabled,
                                                         bool secure)
{
}

static inline int32_t
qemu_chip_extension_cache_maintenance(QemuChipExtensionCacheOp op,
                                      uint64_t address, bool secure)
{
    return -1;
}
#endif

#endif /* QEMU_CHIP_EXTENSION_CACHE_H */
