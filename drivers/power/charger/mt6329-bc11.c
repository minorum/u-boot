// SPDX-License-Identifier: GPL-2.0-only
/* USB charger detection with the MT6329 comparator and the SoC USB PHY */
#include <dm.h>
#include <dm/device-internal.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <power/charger.h>
#include <power/mt6329-bc11.h>
#include <power/pmic.h>
#include <power/regulator.h>

struct mt6329_bc11 {
	struct udevice *dev;
	struct udevice *pmic;
	const struct mt6329_bc11_phy_ops *phy;
	enum charger_usb_type usb_type;
	unsigned int generation;
	int grant_ua;
	int (*event_poll)(void *data);
	void *event_data;
	bool failed, powered, detecting, detected, data_seen, source_busy;
	bool wait_detach;
};

static int mt6329_bc11_update(struct mt6329_bc11 *bc11, unsigned int reg,
			      unsigned int mask, unsigned int value)
{
	int old = pmic_reg_read(bc11->pmic, reg);
	int ret;

	if (old < 0)
		return old;
	value = (old & ~mask) | (value & mask);
	ret = pmic_reg_write(bc11->pmic, reg, value);
	if (ret)
		return ret;
	ret = pmic_reg_read(bc11->pmic, reg);
	if (ret < 0)
		return ret;
	return (ret & mask) == (value & mask) ? 0 : -EIO;
}

static int mt6329_bc11_cleanup(struct mt6329_bc11 *bc11)
{
	int ret, cleanup;

	ret = mt6329_bc11_update(bc11, 0x34, 0xff, 0);
	cleanup = mt6329_bc11_update(bc11, 0x33, 0x0f, 0);
	if (!ret)
		ret = cleanup;
	cleanup = bc11->phy->route(bc11->dev->parent, false);
	return ret ? ret : cleanup;
}

static void mt6329_bc11_invalidate(struct mt6329_bc11 *bc11)
{
	bc11->generation++;
	bc11->detected = false;
	bc11->data_seen = false;
	bc11->wait_detach = false;
	bc11->usb_type = CHARGER_USB_UNKNOWN;
}

static int mt6329_bc11_detect(struct mt6329_bc11 *bc11)
{
	enum charger_usb_type type = CHARGER_USB_UNKNOWN;
	unsigned int generation = bc11->generation;
	int ret, cleanup;

	bc11->detecting = true;
	ret = bc11->phy->route(bc11->dev->parent, true);
	if (ret)
		goto done;
	ret = mt6329_bc11_update(bc11, 0x33, 0x0f, 3);
	if (ret)
		goto done;
	ret = mt6329_bc11_update(bc11, 0x34, 0xff, BIT(7));
	if (ret)
		goto done;
	ret = mt6329_bc11_update(bc11, 0x33, 0x0c, 2 << 2);
	if (ret)
		goto done;
	ret = mt6329_bc11_update(bc11, 0x34, 0x1e, (1 << 3) | (1 << 1));
	if (ret)
		goto done;
	mdelay(100);
	ret = pmic_reg_read(bc11->pmic, 0x33);
	if (ret < 0)
		goto done;
	if (ret & BIT(7))
		type = CHARGER_USB_DCP;
	ret = mt6329_bc11_update(bc11, 0x33, 0x0c, 0);
	if (ret)
		goto done;
	ret = mt6329_bc11_update(bc11, 0x34, 0x1e, 0);
	if (ret)
		goto done;
	mdelay(50);
	ret = mt6329_bc11_update(bc11, 0x34, 0x66,
				 type == CHARGER_USB_DCP ? 2 << 5 :
				 (1 << 5) | (1 << 1));
	if (ret)
		goto done;
	mdelay(80);
	if (type == CHARGER_USB_DCP) {
		if (!bc11->phy->line_high(bc11->dev->parent))
			type = CHARGER_USB_CDP;
	} else {
		ret = pmic_reg_read(bc11->pmic, 0x33);
		if (ret < 0)
			goto done;
		if (!(ret & BIT(7)))
			type = CHARGER_USB_SDP;
		else {
			ret = mt6329_bc11_update(bc11, 0x34, 0x60, 2 << 5);
			if (ret)
				goto done;
			mdelay(80);
		}
	}
	ret = 0;
done:
	cleanup = mt6329_bc11_cleanup(bc11);
	if (cleanup)
		ret = cleanup;
	if (!ret) {
		ret = pmic_reg_read(bc11->pmic, 0x21);
		if (ret >= 0)
			ret = ret & BIT(5) ? 0 : -ENODEV;
	}
	if (!ret && bc11->event_poll)
		ret = bc11->event_poll(bc11->event_data);
	if (!ret && (generation != bc11->generation || !bc11->powered))
		ret = -EAGAIN;
	if (!ret) {
		bc11->usb_type = type;
		bc11->detected = true;
	} else {
		bc11->detected = false;
	}
	bc11->detecting = false;
	return ret;
}

static int mt6329_bc11_refresh(struct mt6329_bc11 *bc11,
			       struct charger_usb_source *source)
{
	int ret;

	if (bc11->failed)
		return -EIO;
	if (!bc11->powered)
		return -ENODATA;
	if (bc11->detecting)
		return -EBUSY;
	ret = pmic_reg_read(bc11->pmic, 0x21);
	if (ret < 0) {
		bc11->detected = false;
		return ret;
	}
	if (!(ret & BIT(5))) {
		mt6329_bc11_invalidate(bc11);
		bc11->grant_ua = 0;
		return 0;
	}
	if (bc11->wait_detach) {
		source->online = true;
		return 0;
	}
	if (!bc11->detected && bc11->data_seen) {
		bc11->usb_type = CHARGER_USB_SDP;
		bc11->detected = true;
	}
	if (!bc11->detected) {
		ret = mt6329_bc11_detect(bc11);
		if (ret)
			return ret;
	}
	if (bc11->event_poll) {
		ret = bc11->event_poll(bc11->event_data);
		if (ret)
			return ret;
		if (!bc11->detected)
			return -EAGAIN;
	}
	source->online = true;
	source->type = bc11->usb_type;
	source->current_max_ua = bc11->grant_ua;
	if ((bc11->usb_type == CHARGER_USB_DCP ||
	     bc11->usb_type == CHARGER_USB_CDP) &&
	    (!bc11->grant_ua || bc11->grant_ua >= 100000))
		source->current_max_ua = 1500000;
	return 0;
}

static int mt6329_bc11_get_source(struct udevice *dev,
				  struct charger_usb_source *source)
{
	struct mt6329_bc11 *bc11 = dev_get_priv(dev);
	int ret;

	if (bc11->source_busy)
		return -EBUSY;
	bc11->source_busy = true;
	ret = bc11->event_poll ? bc11->event_poll(bc11->event_data) : 0;
	if (!ret)
		ret = mt6329_bc11_refresh(bc11, source);
	bc11->source_busy = false;
	return ret;
}

static int mt6329_bc11_set_current(struct udevice *dev, int ua)
{
	struct mt6329_bc11 *bc11 = dev_get_priv(dev);

	if (ua < 0)
		return -EINVAL;
	bc11->generation++;
	bc11->grant_ua = ua;
	if (!ua) {
		mt6329_bc11_invalidate(bc11);
		bc11->wait_detach = bc11->powered;
	}
	if (ua >= 100000) {
		bc11->wait_detach = false;
		bc11->data_seen = true;
		if (bc11->usb_type == CHARGER_USB_DCP)
			bc11->usb_type = CHARGER_USB_SDP;
	}
	return 0;
}

static int mt6329_bc11_set_event_poll(struct udevice *dev,
				      int (*poll)(void *), void *data)
{
	struct mt6329_bc11 *bc11 = dev_get_priv(dev);

	bc11->generation++;
	bc11->event_poll = poll;
	bc11->event_data = data;
	return 0;
}

void mt6329_bc11_start(struct udevice *dev,
		       const struct mt6329_bc11_phy_ops *ops)
{
	struct mt6329_bc11 *bc11 = dev_get_priv(dev);

	bc11->phy = ops;
	bc11->powered = true;
}

int mt6329_bc11_stop(struct udevice *dev)
{
	struct mt6329_bc11 *bc11 = dev_get_priv(dev);
	int ret;

	mt6329_bc11_invalidate(bc11);
	bc11->grant_ua = 0;
	if (bc11->source_busy)
		return -EBUSY;
	if (bc11->failed)
		return -EIO;
	if (!bc11->powered)
		return 0;
	bc11->powered = false;
	ret = mt6329_bc11_cleanup(bc11);
	if (ret)
		bc11->failed = true;
	/* Only an active detection may tell the PHY to try again. */
	return ret == -EBUSY ? -EIO : ret;
}

static int mt6329_bc11_probe(struct udevice *dev)
{
	struct mt6329_bc11 *bc11 = dev_get_priv(dev);
	struct udevice *vusb;
	int ret, low, high;

	bc11->dev = dev;
	/* The detector shares the PHY node, whose supply is on the same PMIC. */
	ret = device_get_supply_regulator(dev, "vusb33-supply", &vusb);
	if (ret)
		return ret;
	bc11->pmic = vusb->parent;
	if (device_get_uclass_id(bc11->pmic) != UCLASS_PMIC)
		return -EINVAL;
	low = pmic_reg_read(bc11->pmic, 0);
	if (low < 0)
		return low;
	high = pmic_reg_read(bc11->pmic, 1);
	if (high < 0)
		return high;
	return (high << 8 | low) == 0x1029 ? 0 : -ENODEV;
}

static const struct charger_ops mt6329_bc11_ops = {
	.get_usb_source = mt6329_bc11_get_source,
	.set_usb_current = mt6329_bc11_set_current,
	.set_usb_event_poll = mt6329_bc11_set_event_poll,
};

U_BOOT_DRIVER(mt6329_bc11) = {
	.name = "mt6329_bc11",
	.id = UCLASS_CHARGER,
	.probe = mt6329_bc11_probe,
	.remove = mt6329_bc11_stop,
	.ops = &mt6329_bc11_ops,
	.priv_auto = sizeof(struct mt6329_bc11),
};
