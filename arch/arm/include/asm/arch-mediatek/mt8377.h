/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MT8377_H
#define __MT8377_H

#include <linux/types.h>

/* Stop the scanout reader before releasing its buffers or clocks. */
int mt8377_dpi_disable(void __iomem *regs);

#endif
