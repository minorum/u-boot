/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __POWER_MT6329_BC11_H
#define __POWER_MT6329_BC11_H

#include <linux/types.h>

struct udevice;

/**
 * struct mt6329_bc11_phy_ops - USB PHY services used by the detector
 *
 * @route: connect or disconnect the data lines and the PMIC detector.
 *	   Return 0 only if the switch reads back as requested.
 * @line_high: report the data line state used to separate CDP from DCP
 *
 * The detector calls these only between mt6329_bc11_start() and the end of
 * mt6329_bc11_stop(), while the PHY registers are accessible.
 */
struct mt6329_bc11_phy_ops {
	int (*route)(struct udevice *phy, bool enable);
	bool (*line_high)(struct udevice *phy);
};

/**
 * mt6329_bc11_start() - allow detection after the PHY has been powered
 *
 * @dev: detector, a child of the USB PHY
 * @ops: PHY services, which must outlive the detector
 */
void mt6329_bc11_start(struct udevice *dev,
		       const struct mt6329_bc11_phy_ops *ops);

/**
 * mt6329_bc11_stop() - forget the source and release the data lines
 *
 * Call this before removing PHY power. The USB grant is dropped even on error.
 *
 * @dev: detector, a child of the USB PHY
 * Return: 0 if OK, -EBUSY if detection is running and the PHY must stay
 *	   powered, or another error if the data lines may still be routed
 */
int mt6329_bc11_stop(struct udevice *dev);

#endif
