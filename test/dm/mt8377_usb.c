// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for the MT8377 USB PHY and the MT6329 BC1.1 charger detector
 *
 * The PHY, detector, PMIC and regulator drivers are the real ones. The MT6329
 * is emulated on I2C and the PHY registers are plain sandbox memory.
 */
#include <cyclic.h>
#include <dm.h>
#include <generic-phy.h>
#include <i2c.h>
#include <mapmem.h>
#include <time.h>
#include <asm/clk.h>
#include <asm/io.h>
#include <asm/test.h>
#include <dm/device-internal.h>
#include <dm/test.h>
#include <power/charger.h>
#include <power/mt6329-bc11.h>
#include <test/test.h>
#include <test/ut.h>

#define PHY_NAME	"mt8377-usb-phy@2000000"
#define PHY_BASE	0x2000000
#define PHY_PLAIN_NAME	"mt8377-usb-phy@2001000"
#define PHY_PLAIN_BASE	0x2001000
#define PHY_SIZE	0x800

#define VUSB		0x9b
#define NEVER_READY	4000	/* ms, more than the calibration timeout */

enum write_fault { FAULT_NONE, FAULT_ERROR, FAULT_DROP, FAULT_STUCK };
enum calibration { CAL_OK, CAL_STALE, CAL_TIMEOUT };

/* State of the emulated hardware, reset for each scenario */
static struct {
	u8 pmic[256];
	bool primary, secondary;	/* comparator result in each phase */
	enum write_fault fault;
	uint fault_at;			/* detector write to fail, from 1 */
	uint writes;			/* detector writes so far */
	bool fault_hit;
	int fail_reg;			/* register which fails, or -1 */
	void (*event)(void);		/* called once during detection */
	enum calibration cal;
	u8 *phy;
} hw;

static struct udevice *phy_dev, *charger;
static struct sandbox_clk_priv *clks;
static struct cyclic_info hw_cyclic;
static int event_ret, event_nested_ret;

static u8 mt6329_emul_read(uint reg)
{
	u8 ctrl = hw.pmic[0x33] & 0xf, mode = hw.pmic[0x34];
	bool high = false;

	if (reg != 0x33)
		return hw.pmic[reg];
	if (ctrl == 0xb && mode == 0x8a)
		high = hw.primary;
	else if (ctrl == 3 && (mode & 0x60))
		high = hw.secondary;
	return hw.pmic[reg] | (high ? BIT(7) : 0);
}

static int mt6329_emul_write(uint reg, u8 val)
{
	bool fail = false;

	if (reg == 0x33 || reg == 0x34) {
		hw.writes++;
		fail = hw.fault == FAULT_STUCK ? hw.writes >= hw.fault_at :
			hw.fault && hw.writes == hw.fault_at;
	}
	if (reg == 0x33)
		val = (val & 0xf) | (hw.pmic[reg] & 0x70);
	if (fail) {
		hw.fault_hit = hw.fault != FAULT_DROP || hw.pmic[reg] != val;
		return hw.fault == FAULT_DROP ? 0 : -EREMOTEIO;
	}
	hw.pmic[reg] = val;
	if (reg == 0x34 && val == 0x8a && hw.event) {
		void (*event)(void) = hw.event;

		hw.event = NULL;
		event();
	}
	return 0;
}

static int mt6329_emul_xfer(struct udevice *emul, struct i2c_msg *msg,
			    int nmsgs)
{
	uint reg;

	if (!msg->len)
		return 0;
	reg = msg->buf[0];
	if ((int)reg == hw.fail_reg)
		return -EREMOTEIO;
	if (nmsgs == 2) {
		msg[1].buf[0] = mt6329_emul_read(reg);
		return 0;
	}
	return msg->len == 2 ? mt6329_emul_write(reg, msg->buf[1]) : -EINVAL;
}

static const struct dm_i2c_ops mt6329_emul_ops = {
	.xfer = mt6329_emul_xfer,
};

static const struct udevice_id mt6329_emul_ids[] = {
	{ .compatible = "sandbox,mt6329" },
	{ }
};

U_BOOT_DRIVER(sandbox_mt6329_emul) = {
	.name = "sandbox_mt6329_emul",
	.id = UCLASS_I2C_EMUL,
	.of_match = mt6329_emul_ids,
	.ops = &mt6329_emul_ops,
};

/* The slew meter finishes while the driver waits for it */
static void meter_run(struct cyclic_info *c)
{
	bool running = hw.phy[0x703] & 1;

	if (hw.cal == CAL_TIMEOUT && running)
		timer_test_add_offset(NEVER_READY);
	else
		hw.phy[0x710] = hw.cal == CAL_STALE || running;
}

static void hw_reset(bool primary, bool secondary)
{
	const u32 cycles = 341;
	u8 *phy = hw.phy;

	memset(&hw, '\0', sizeof(hw));
	hw.phy = phy;
	hw.primary = primary;
	hw.secondary = secondary;
	hw.fail_reg = -1;
	hw.pmic[0x00] = 0x29;
	hw.pmic[0x01] = 0x10;
	hw.pmic[0x21] = BIT(5);
	hw.pmic[0x33] = 0x70;

	memset(phy, '\0', PHY_SIZE);
	phy[0x12] = 1;
	phy[0x1c] = 0x35;
	phy[0x76] = secondary ? BIT(7) : 0;
	phy[0x701] = 0x33;
	phy[0x703] = 0x20;
	phy[0x711] = 0x40;
	memcpy(phy + 0x70c, &cycles, sizeof(cycles));
}

static const struct phy_ops *phy_ops(void)
{
	return device_get_ops(phy_dev);
}

static int power_on(void)
{
	struct phy phy = { .dev = phy_dev };

	return phy_ops()->power_on(&phy);
}

static int power_off(void)
{
	struct phy phy = { .dev = phy_dev };

	return phy_ops()->power_off(&phy);
}

static int set_mode(enum phy_mode mode)
{
	struct phy phy = { .dev = phy_dev };

	return phy_ops()->set_mode(&phy, mode, 0);
}

/*
 * After a latched failure the drivers refuse to be removed, since the hardware
 * may still be live. Make them forget it, so that the next scenario, or the
 * driver model teardown, starts afresh.
 */
static int abandon(struct unit_test_state *uts)
{
	if (!phy_dev)
		return 0;
	if (charger && device_active(charger))
		memset(dev_get_priv(charger), '\0', charger->driver->priv_auto);
	if (device_active(phy_dev))
		memset(dev_get_priv(phy_dev), '\0', phy_dev->driver->priv_auto);
	ut_assertok(device_remove(phy_dev, DM_REMOVE_NORMAL));

	return 0;
}

static int start(struct unit_test_state *uts, const char *name,
		 bool primary, bool secondary)
{
	struct udevice *clk;

	ut_assertok(abandon(uts));
	hw_reset(primary, secondary);
	ut_assertok(uclass_get_device_by_name(UCLASS_CLK, "clk-sbox", &clk));
	clks = dev_get_priv(clk);
	clks->probed = true;
	clks->rate[SANDBOX_CLK_ID_BUS] = 61000000;
	clks->enabled[SANDBOX_CLK_ID_BUS] = false;
	clks->enabled[SANDBOX_CLK_ID_UART1] = false;
	ut_assertok(uclass_get_device_by_name(UCLASS_PHY, name, &phy_dev));
	device_find_first_child(phy_dev, &charger);

	return 0;
}

static int check_power(struct unit_test_state *uts, bool on)
{
	ut_asserteq(on, clks->enabled[SANDBOX_CLK_ID_UART1]);
	ut_asserteq(on, clks->enabled[SANDBOX_CLK_ID_BUS]);
	ut_asserteq(on, hw.pmic[VUSB]);

	return 0;
}

/* The detector is off and the data lines are back with the PHY */
static int check_idle(struct unit_test_state *uts)
{
	ut_asserteq(0x70, hw.pmic[0x33]);
	ut_asserteq(0, hw.pmic[0x34]);
	ut_asserteq(0, hw.phy[0x1c] & BIT(7));

	return 0;
}

static int check_source(struct unit_test_state *uts, bool online,
			enum charger_usb_type type, int ua)
{
	struct charger_usb_source source;

	ut_assertok(charger_get_usb_source(charger, &source));
	ut_asserteq(online, source.online);
	ut_asserteq(type, source.type);
	ut_asserteq(ua, source.current_max_ua);

	return 0;
}

/* Unplug and plug in again, so that the next query runs detection */
static int replug(struct unit_test_state *uts)
{
	hw.pmic[0x21] = 0;
	ut_assertok(check_source(uts, false, CHARGER_USB_UNKNOWN, 0));
	hw.pmic[0x21] = BIT(5);

	return 0;
}

static int run(struct unit_test_state *uts, const char *name, ulong base,
	       int (*body)(struct unit_test_state *uts))
{
	int ret, cleanup;

	phy_dev = NULL;
	charger = NULL;
	hw.phy = map_sysmem(base, PHY_SIZE);
	sandbox_set_enable_memio(true);
	cyclic_register(&hw_cyclic, meter_run, 1, "mt8377-usb-meter");
	ret = start(uts, name, true, true);
	if (!ret)
		ret = body(uts);
	cleanup = abandon(uts);
	cyclic_unregister(&hw_cyclic);
	sandbox_set_enable_memio(false);
	unmap_sysmem(hw.phy);

	return ret ? ret : cleanup;
}

#define MT8377_USB_TEST(_name, _phy) \
	static int dm_test_mt8377_usb_ ## _name(struct unit_test_state *uts) \
	{ \
		return run(uts, _phy ## _NAME, _phy ## _BASE, _name); \
	} \
	DM_TEST(dm_test_mt8377_usb_ ## _name, UTF_SCAN_FDT)

/* Each comparator result gives the right port type and current */
static int port_types(struct unit_test_state *uts)
{
	static const struct {
		bool primary, secondary;
		enum charger_usb_type type;
		int ua;
	} ports[] = {
		{ false, false, CHARGER_USB_SDP, 0 },
		{ false, true, CHARGER_USB_UNKNOWN, 0 },
		{ true, false, CHARGER_USB_CDP, 1500000 },
		{ true, true, CHARGER_USB_DCP, 1500000 },
	};
	uint i, writes;

	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		ut_assertok(start(uts, PHY_NAME, ports[i].primary,
				  ports[i].secondary));
		ut_assertok(power_on());
		ut_assertok(check_power(uts, true));
		ut_assertok(check_idle(uts));

		/* The result is kept, without another detection */
		writes = hw.writes;
		ut_assertok(check_source(uts, true, ports[i].type,
					 ports[i].ua));
		ut_asserteq(writes, hw.writes);

		ut_assertok(power_off());
		ut_assertok(check_power(uts, false));
		ut_assertok(check_idle(uts));
	}

	return 0;
}
MT8377_USB_TEST(port_types, PHY);

/* The current granted by enumeration limits what the port may supply */
static int grants(struct unit_test_state *uts)
{
	struct charger_status status;

	ut_asserteq(-EINVAL, charger_get_usb_source(charger, NULL));
	ut_assertok(power_on());
	ut_asserteq(-ENOSYS, charger_get_status(charger, &status));
	ut_asserteq(-EINVAL, charger_set_usb_current(charger, -1));

	/* A port which enumerates is not a dedicated charger */
	ut_assertok(charger_set_usb_current(charger, 500000));
	ut_assertok(check_source(uts, true, CHARGER_USB_SDP, 500000));

	/* No current until the cable has been unplugged */
	ut_assertok(charger_set_usb_current(charger, 0));
	ut_assertok(check_source(uts, true, CHARGER_USB_UNKNOWN, 0));
	ut_assertok(replug(uts));
	ut_assertok(check_source(uts, true, CHARGER_USB_DCP, 1500000));

	/* A charging port supplies full current, except in suspend */
	hw.phy[0x76] = 0;
	ut_assertok(replug(uts));
	ut_assertok(check_source(uts, true, CHARGER_USB_CDP, 1500000));
	ut_assertok(charger_set_usb_current(charger, 500000));
	ut_assertok(check_source(uts, true, CHARGER_USB_CDP, 1500000));
	ut_assertok(charger_set_usb_current(charger, 2000));
	ut_assertok(check_source(uts, true, CHARGER_USB_CDP, 2000));

	return 0;
}
MT8377_USB_TEST(grants, PHY);

static void event_grant(void)
{
	struct charger_usb_source source;

	event_ret = charger_set_usb_current(charger, 500000);
	event_nested_ret = charger_get_usb_source(charger, &source);
}

static void event_revoke(void)
{
	event_ret = charger_set_usb_current(charger, 0);
}

static void event_unplug(void)
{
	hw.pmic[0x21] = 0;
}

static void event_power_off(void)
{
	event_ret = power_off();
}

static int event_poll(void *data)
{
	int *ua = data;
	int grant = *ua;

	*ua = 0;
	if (grant < 0)
		return grant;
	return grant ? charger_set_usb_current(charger, grant) : 0;
}

static int poll_ua;

static void event_usb_reset(void)
{
	poll_ua = 100000;
}

/* Anything which happens during detection makes the result stale */
static int events(struct unit_test_state *uts)
{
	struct charger_usb_source source;

	ut_assertok(power_on());

	ut_assertok(replug(uts));
	hw.event = event_grant;
	ut_asserteq(-EAGAIN, charger_get_usb_source(charger, &source));
	ut_assertok(event_ret);
	ut_asserteq(-EBUSY, event_nested_ret);
	ut_assertok(check_idle(uts));
	ut_assertok(check_source(uts, true, CHARGER_USB_SDP, 500000));

	ut_assertok(replug(uts));
	hw.event = event_revoke;
	ut_asserteq(-EAGAIN, charger_get_usb_source(charger, &source));
	ut_assertok(event_ret);
	ut_assertok(check_source(uts, true, CHARGER_USB_UNKNOWN, 0));

	ut_assertok(replug(uts));
	hw.event = event_unplug;
	ut_asserteq(-ENODEV, charger_get_usb_source(charger, &source));
	ut_assertok(check_source(uts, false, CHARGER_USB_UNKNOWN, 0));

	/* The PHY must stay powered while the detector uses it */
	ut_assertok(replug(uts));
	hw.event = event_power_off;
	ut_asserteq(-EAGAIN, charger_get_usb_source(charger, &source));
	ut_asserteq(-EBUSY, event_ret);
	ut_assertok(check_power(uts, true));

	/* The USB controller reports a bus reset when it is polled */
	poll_ua = 0;
	ut_assertok(charger_set_usb_event_poll(charger, event_poll, &poll_ua));
	ut_assertok(replug(uts));
	hw.event = event_usb_reset;
	ut_asserteq(-EAGAIN, charger_get_usb_source(charger, &source));
	ut_assertok(check_source(uts, true, CHARGER_USB_SDP, 100000));
	poll_ua = -ETIMEDOUT;
	ut_asserteq(-ETIMEDOUT, charger_get_usb_source(charger, &source));
	ut_assertok(charger_set_usb_event_poll(charger, NULL, NULL));

	ut_assertok(power_off());
	ut_assertok(check_power(uts, false));
	ut_asserteq(-ENODATA, charger_get_usb_source(charger, &source));

	return 0;
}
MT8377_USB_TEST(events, PHY);

/* No detector write may fail, or be ignored, without being noticed */
static int pmic_faults(struct unit_test_state *uts)
{
	struct charger_usb_source source;
	uint fault, i, writes;

	/* An unknown port takes the longest path */
	ut_assertok(start(uts, PHY_NAME, false, true));
	ut_assertok(power_on());
	writes = hw.writes;
	ut_assert(writes > 0);

	hw.fail_reg = 0x21;
	ut_asserteq(-EREMOTEIO, charger_get_usb_source(charger, &source));
	ut_assert(!source.online);
	hw.fail_reg = -1;
	ut_assertok(check_source(uts, true, CHARGER_USB_UNKNOWN, 0));

	for (fault = FAULT_ERROR; fault <= FAULT_DROP; fault++) {
		for (i = 1; i <= writes; i++) {
			ut_assertok(start(uts, PHY_NAME, false, true));
			hw.fault = fault;
			hw.fault_at = i;
			if (!power_on()) {
				ut_assert(!hw.fault_hit);
				continue;
			}
			ut_assert(hw.fault_hit);
			ut_asserteq(-ENODATA, charger_get_usb_source(charger,
								     &source));
			ut_assertok(check_power(uts, false));
			ut_assertok(check_idle(uts));
		}
	}

	/* If the detector cannot be turned off, leave everything powered */
	ut_assertok(start(uts, PHY_NAME, true, true));
	hw.fault = FAULT_STUCK;
	hw.fault_at = 3;
	ut_asserteq(-EREMOTEIO, power_on());
	hw.fault = FAULT_NONE;
	ut_assertok(check_power(uts, true));
	ut_asserteq(-EIO, power_on());
	ut_asserteq(-EIO, power_off());
	ut_asserteq(-EIO, charger_get_usb_source(charger, &source));
	ut_asserteq(-EIO, device_remove(phy_dev, DM_REMOVE_NORMAL));
	ut_assertok(check_power(uts, true));

	return 0;
}
MT8377_USB_TEST(pmic_faults, PHY);

static bool route_fail_on;

static int route_stuck(struct udevice *phy, bool enable)
{
	return enable == route_fail_on ? -EIO : 0;
}

static bool route_line_high(struct udevice *phy)
{
	return true;
}

/* The data line switch may be stuck in either position */
static int route_faults(struct unit_test_state *uts)
{
	static const struct mt6329_bc11_phy_ops ops = {
		.route = route_stuck,
		.line_high = route_line_high,
	};
	struct charger_usb_source source;

	ut_assertok(power_on());
	ut_assertok(mt6329_bc11_stop(charger));
	mt6329_bc11_start(charger, &ops);
	route_fail_on = true;
	ut_asserteq(-EIO, charger_get_usb_source(charger, &source));
	ut_assertok(check_idle(uts));

	route_fail_on = false;
	ut_asserteq(-EIO, charger_get_usb_source(charger, &source));
	ut_asserteq(-EIO, power_off());
	ut_assertok(check_power(uts, true));

	return 0;
}
MT8377_USB_TEST(route_faults, PHY);

static int calibration_fails(struct unit_test_state *uts, int expect)
{
	u8 trim = hw.phy[0x12], control = hw.phy[0x703];
	u8 free_run = hw.phy[0x711];

	ut_asserteq(expect, power_on());
	ut_asserteq(trim, hw.phy[0x12]);
	ut_asserteq(0x33, hw.phy[0x701]);
	ut_asserteq(control, hw.phy[0x703]);
	ut_asserteq(free_run, hw.phy[0x711]);
	ut_assertok(check_power(uts, false));
	hw_reset(true, true);

	return 0;
}

static int calibration(struct unit_test_state *uts)
{
	static const u16 busy[][2] = {
		{ 0x12, BIT(7) }, { 0x703, BIT(0) }, { 0x711, BIT(0) },
	};
	u32 cycles;
	uint i;

	/* No result, or a slew rate which is out of range */
	for (cycles = 0; cycles < 2; cycles++) {
		memcpy(hw.phy + 0x70c, &cycles, sizeof(cycles));
		ut_assertok(calibration_fails(uts, -ERANGE));
	}
	hw.cal = CAL_STALE;
	ut_assertok(calibration_fails(uts, -EBUSY));
	hw.cal = CAL_TIMEOUT;
	ut_assertok(calibration_fails(uts, -ETIMEDOUT));
	for (i = 0; i < ARRAY_SIZE(busy); i++) {
		hw.phy[busy[i][0]] |= busy[i][1];
		ut_assertok(calibration_fails(uts, -EBUSY));
	}

	/* None of these is fatal */
	ut_assertok(power_on());
	ut_asserteq(4, hw.phy[0x12]);
	ut_asserteq(0x33, hw.phy[0x701]);
	ut_asserteq(0x20, hw.phy[0x703]);
	ut_asserteq(0x40, hw.phy[0x711]);

	return 0;
}
MT8377_USB_TEST(calibration, PHY);

/* A PHY without the detector only changes the documented bits */
static int plain_phy(struct unit_test_state *uts)
{
	static const u8 fields[][3] = {
		/* register, mask, value */
		{ 0x02, 0x7f, 0x09 }, { 0x1b, 0x08, 0x08 }, { 0x1c, 0x80, 0 },
		{ 0x22, 0x03, 0 }, { 0x68, 0xf4, 0 }, { 0x69, 0x3c, 0 },
		{ 0x6a, 0xbe, 0 }, { 0x6b, 0x04, 0 }, { 0x6e, 0x01, 0 },
	};
	uint i, old;

	ut_assertnull(charger);
	ut_assertok(set_mode(PHY_MODE_USB_DEVICE));
	ut_asserteq(-EINVAL, set_mode(PHY_MODE_USB_HOST));
	for (old = 0; old <= 0xff; old += 0xff) {
		for (i = 0; i < ARRAY_SIZE(fields); i++)
			hw.phy[fields[i][0]] = old;
		ut_assertok(power_on());
		for (i = 0; i < ARRAY_SIZE(fields); i++)
			ut_asserteq((old & ~fields[i][1]) | fields[i][2],
				    hw.phy[fields[i][0]]);
		ut_assertok(check_power(uts, true));
		ut_assertok(power_off());
		ut_asserteq(0xd4, hw.phy[0x68] & 0xf4);
		ut_asserteq(0x3e, hw.phy[0x6a] & 0x3e);
		ut_assertok(check_power(uts, false));
	}
	ut_asserteq(0, hw.writes);

	/* Nothing is enabled with the wrong bus clock or without a supply */
	clks->rate[SANDBOX_CLK_ID_BUS] = 60000000;
	ut_asserteq(-EINVAL, power_on());
	ut_assertok(check_power(uts, false));
	clks->rate[SANDBOX_CLK_ID_BUS] = 61000000;
	hw.fail_reg = VUSB;
	ut_asserteq(-EREMOTEIO, power_on());
	hw.fail_reg = -1;
	ut_assertok(check_power(uts, false));

	/* If the supply cannot be turned off, the clocks stay on for good */
	ut_assertok(power_on());
	hw.fail_reg = VUSB;
	ut_asserteq(-EREMOTEIO, power_off());
	hw.fail_reg = -1;
	ut_assertok(check_power(uts, true));
	ut_asserteq(-EIO, power_on());
	ut_asserteq(-EIO, power_off());
	ut_asserteq(-EIO, set_mode(PHY_MODE_USB_DEVICE));

	/* The same goes for a clock */
	ut_assertok(start(uts, PHY_PLAIN_NAME, true, true));
	ut_assertok(power_on());
	clks->probed = false;
	ut_asserteq(-ENODEV, power_off());
	clks->probed = true;
	ut_asserteq(-EIO, power_on());

	return 0;
}
MT8377_USB_TEST(plain_phy, PHY_PLAIN);

/* The detector is a child of the PHY, but may come and go on its own */
static int lifecycle(struct unit_test_state *uts)
{
	/* The PMIC has already been probed, so only the detector sees this */
	hw.pmic[0] = 0;
	ut_asserteq(-ENODEV, power_on());
	ut_assertok(check_power(uts, false));
	hw.pmic[0] = 0x29;

	ut_assertok(power_on());
	ut_assertok(device_remove(charger, DM_REMOVE_NORMAL));
	ut_assertok(check_idle(uts));
	ut_assertok(check_power(uts, true));
	ut_assertok(power_off());
	ut_assertok(check_power(uts, false));

	ut_assertok(power_on());
	ut_assertok(check_source(uts, true, CHARGER_USB_DCP, 1500000));
	ut_assertok(device_remove(phy_dev, DM_REMOVE_NORMAL));
	ut_assert(!device_active(charger));
	ut_assertok(check_idle(uts));
	ut_assertok(check_power(uts, false));

	return 0;
}
MT8377_USB_TEST(lifecycle, PHY);
