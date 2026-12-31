/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef QEMU_CHIP_EXTENSION_H
#define QEMU_CHIP_EXTENSION_H

#include "qapi/error.h"
#include "qemu/config-file.h"

#ifdef CONFIG_CHIP_EXTENSIONS
void qemu_chip_extension_add_opts(void);
int qemu_chip_extension_load(const char *options, Error **errp);
#else
static inline void qemu_chip_extension_add_opts(void)
{
}

static inline int qemu_chip_extension_load(const char *options, Error **errp)
{
    error_setg(errp, "chip extension support is not enabled in this build");
    return -1;
}
#endif

#endif /* QEMU_CHIP_EXTENSION_H */
