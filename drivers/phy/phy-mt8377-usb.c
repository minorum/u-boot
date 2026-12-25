// SPDX-License-Identifier: GPL-2.0-only
#include <clk.h>
#include <dm.h>
#include <dm/device-internal.h>
#include <dm/lists.h>
#include <dm/read.h>
#include <generic-phy.h>
#include <asm/io.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <power/regulator.h>
#include <power/charger.h>
#include <power/mt6329-bc11.h>

struct mt8377_usb_phy {
	void __iomem *base;
	struct clk *upll;
	struct clk *bus;
	struct udevice *vusb;
	struct udevice *detector;
	bool failed, powered;
};

enum { MT8377_QUALIFIED_SLEW_MAX = 7 };

static void mt8377_usb_update(struct mt8377_usb_phy *usb, unsigned int reg,
			      u8 mask, u8 value)
{
	writeb((readb(usb->base + reg) & ~mask) | value, usb->base + reg);
}

static int mt8377_usb_bc11_route(struct udevice *dev, bool enable)
{
	struct mt8377_usb_phy *usb = dev_get_priv(dev);

	mt8377_usb_update(usb, 0x1c, BIT(7), enable ? BIT(7) : 0);
	return !!(readb(usb->base + 0x1c) & BIT(7)) == enable ? 0 : -EIO;
}

static bool mt8377_usb_line_high(struct udevice *dev)
{
	struct mt8377_usb_phy *usb = dev_get_priv(dev);

	return readb(usb->base + 0x76) & BIT(7);
}

static const struct mt6329_bc11_phy_ops mt8377_usb_bc11_ops = {
	.route = mt8377_usb_bc11_route,
	.line_high = mt8377_usb_line_high,
};

static int mt8377_usb_calibrate(struct mt8377_usb_phy *usb)
{
	u8 saved = readb(usb->base + 0x12);
	u8 control = readb(usb->base + 0x703);
	u8 cycles = readb(usb->base + 0x701);
	u8 free_run = readb(usb->base + 0x711);
	u8 ready;
	u32 result, value;
	int ret;

	if ((saved & BIT(7)) || (control & 1) || (free_run & 1))
		return -EBUSY;
	writeb(0x81, usb->base + 0x12);
	writeb(1, usb->base + 0x711);
	writeb(4, usb->base + 0x701);
	writeb(control | 1, usb->base + 0x703);
	if (readb(usb->base + 0x710) & 1) {
		ret = -EBUSY;
		goto restore;
	}
	ret = read_poll_timeout(readb, ready, ready & 1, 10, 3000000, usb->base + 0x710);
	if (ret)
		goto restore;
	result = readl(usb->base + 0x70c);
	if (!result) {
		ret = -ERANGE;
		goto restore;
	}
	value = (1024 * 48 * 28) / result;
	value = value / 1000 + (value % 1000 >= 500);
	if (!value || value > MT8377_QUALIFIED_SLEW_MAX) {
		ret = -ERANGE;
		goto restore;
	}
restore:
	writeb(control, usb->base + 0x703);
	writeb(cycles, usb->base + 0x701);
	writeb(free_run, usb->base + 0x711);
	writeb(ret ? saved : value, usb->base + 0x12);
	return ret;
}

static void mt8377_usb_save_current(struct mt8377_usb_phy *usb)
{
	mt8377_usb_update(usb, 0x6b, 0x04, 0);
	mt8377_usb_update(usb, 0x6e, 0x01, 0);
	mt8377_usb_update(usb, 0x6a, 0x04, 0);
	mt8377_usb_update(usb, 0x68, 0xc0, 0xc0);
	mt8377_usb_update(usb, 0x68, 0x30, 0x10);
	mt8377_usb_update(usb, 0x68, 0x04, 0x04);
	mt8377_usb_update(usb, 0x69, 0x3c, 0);
	mt8377_usb_update(usb, 0x6a, 0x3a, 0x3a);
	mt8377_usb_update(usb, 0x1c, 0x80, 0);
	mt8377_usb_update(usb, 0x1b, 0x08, 0);
	udelay(800);
	mt8377_usb_update(usb, 0x63, 0x02, 0x02);
	udelay(1);
	mt8377_usb_update(usb, 0x6a, 0x04, 0x04);
	udelay(1);
}

static int mt8377_usb_disable_clocks(struct mt8377_usb_phy *usb, bool bus_on)
{
	int ret = bus_on ? clk_disable(usb->bus) : 0;

	if (!ret)
		ret = clk_disable(usb->upll);
	if (ret)
		usb->failed = true;
	return ret;
}

static bool mt8377_usb_has_detector(struct udevice *dev)
{
	return IS_ENABLED(CONFIG_CHARGER_MT6329_BC11) &&
	       dev_read_bool(dev, "mediatek,bc11");
}

static int mt8377_usb_get_detector(struct udevice *dev)
{
	struct mt8377_usb_phy *usb = dev_get_priv(dev);
	int ret;

	if (!mt8377_usb_has_detector(dev))
		return 0;
	ret = device_find_first_child(dev, &usb->detector);
	if (ret)
		return ret;
	return usb->detector ? device_probe(usb->detector) : -ENODEV;
}

static int mt8377_usb_stop_detector(struct mt8377_usb_phy *usb)
{
	/* A removed detector has already released the data lines. */
	if (!IS_ENABLED(CONFIG_CHARGER_MT6329_BC11) || !usb->detector ||
	    !device_active(usb->detector))
		return 0;
	return mt6329_bc11_stop(usb->detector);
}

static int mt8377_usb_power_on(struct phy *phy)
{
	struct mt8377_usb_phy *usb = dev_get_priv(phy->dev);
	struct charger_usb_source source = {};
	bool bus_on = false;
	int ret, cleanup;

	if (usb->failed)
		return -EIO;
	if (usb->powered)
		return 0;
	if (clk_get_rate(usb->bus) != 61000000)
		return -EINVAL;
	ret = mt8377_usb_get_detector(phy->dev);
	if (ret)
		return ret;
	ret = clk_enable(usb->upll);
	if (ret)
		return ret;
	ret = regulator_set_enable(usb->vusb, true);
	if (ret)
		goto disable_upll;
	mdelay(10);
	ret = clk_enable(usb->bus);
	if (ret)
		goto disable_supply;
	bus_on = true;
	udelay(50);
	mt8377_usb_update(usb, 0x6b, 0x04, 0);
	mt8377_usb_update(usb, 0x6e, 0x01, 0);
	mt8377_usb_update(usb, 0x1c, 0x80, 0);
	mt8377_usb_update(usb, 0x02, 0x7f, 0x09);
	mt8377_usb_update(usb, 0x22, 0x03, 0);
	mt8377_usb_update(usb, 0x6a, 0x04, 0);
	mt8377_usb_update(usb, 0x1b, 0x08, 0x08);
	udelay(800);
	mt8377_usb_update(usb, 0x68, 0xf4, 0);
	mt8377_usb_update(usb, 0x69, 0x3c, 0);
	mt8377_usb_update(usb, 0x6a, 0xbe, 0);
	udelay(800);
	ret = mt8377_usb_calibrate(usb);
	usb->powered = !ret;
	if (IS_ENABLED(CONFIG_CHARGER_MT6329_BC11) && usb->detector) {
		mt6329_bc11_start(usb->detector, &mt8377_usb_bc11_ops);
		if (!ret)
			ret = charger_get_usb_source(usb->detector, &source);
	}
	if (!ret)
		return 0;
	usb->powered = false;
	cleanup = mt8377_usb_stop_detector(usb);
	if (cleanup) {
		usb->failed = true;
		return cleanup;
	}
	mt8377_usb_save_current(usb);
disable_supply:
	cleanup = regulator_set_enable(usb->vusb, false);
	if (cleanup) {
		usb->failed = true;
		return cleanup;
	}
disable_upll:
	cleanup = mt8377_usb_disable_clocks(usb, bus_on);
	return cleanup ? cleanup : ret;
}

static int mt8377_usb_power_off(struct phy *phy)
{
	struct mt8377_usb_phy *usb = dev_get_priv(phy->dev);
	int ret;

	ret = mt8377_usb_stop_detector(usb);
	if (ret == -EBUSY)
		return ret;
	if (usb->failed)
		return -EIO;
	if (!usb->powered)
		return 0;
	usb->powered = false;
	if (ret) {
		usb->failed = true;
		return ret;
	}
	mt8377_usb_save_current(usb);
	ret = regulator_set_enable(usb->vusb, false);
	if (ret) {
		usb->failed = true;
		return ret;
	}
	return mt8377_usb_disable_clocks(usb, true);
}

static int mt8377_usb_set_mode(struct phy *phy, enum phy_mode mode, int submode)
{
	struct mt8377_usb_phy *usb = dev_get_priv(phy->dev);

	if (usb->failed)
		return -EIO;
	return mode == PHY_MODE_USB_DEVICE && !submode ? 0 : -EINVAL;
}

static const struct phy_ops mt8377_usb_ops = {
	.power_on = mt8377_usb_power_on,
	.power_off = mt8377_usb_power_off,
	.set_mode = mt8377_usb_set_mode,
};

static int mt8377_usb_phy_probe(struct udevice *dev)
{
	struct mt8377_usb_phy *usb = dev_get_priv(dev);
	fdt_size_t size;

	usb->base = dev_read_addr_size_index_ptr(dev, 0, &size);
	if (!usb->base || size < 0x800)
		return -EINVAL;
	usb->upll = devm_clk_get(dev, "upll");
	if (IS_ERR(usb->upll))
		return PTR_ERR(usb->upll);
	usb->bus = devm_clk_get(dev, "bus");
	if (IS_ERR(usb->bus))
		return PTR_ERR(usb->bus);
	return device_get_supply_regulator(dev, "vusb33-supply", &usb->vusb);
}

static int mt8377_usb_phy_bind(struct udevice *dev)
{
	if (!mt8377_usb_has_detector(dev))
		return 0;
	return device_bind_driver_to_node(dev, "mt6329_bc11", "usb-source",
					  dev_ofnode(dev), NULL);
}

static int mt8377_usb_phy_remove(struct udevice *dev)
{
	struct phy phy = { .dev = dev };

	return mt8377_usb_power_off(&phy);
}

static const struct udevice_id mt8377_usb_phy_ids[] = {
	{ .compatible = "mediatek,mt8377-usb-phy" },
	{ .compatible = "mediatek,mt6577-usb-phy" },
	{ }
};

U_BOOT_DRIVER(mt8377_usb_phy) = {
	.name = "mt8377_usb_phy",
	.id = UCLASS_PHY,
	.of_match = mt8377_usb_phy_ids,
	.probe = mt8377_usb_phy_probe,
	.bind = mt8377_usb_phy_bind,
	.remove = mt8377_usb_phy_remove,
	.ops = &mt8377_usb_ops,
	.priv_auto = sizeof(struct mt8377_usb_phy),
};
