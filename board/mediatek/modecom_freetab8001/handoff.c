// SPDX-License-Identifier: GPL-2.0-only
/* Reconcile the 3G+ LK memory tags with the owners still running at entry. */
#include <fdtdec.h>
#include <asm/arch/mt8377.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/sizes.h>

#include "atags.h"

#define LK_AP_BASE		0x01600000
#define LK_DSP_BASE		0x01300000
#define LK_FB_LEN		(SZ_1G - LK_FB_BASE)

#define PL_ARGS			((void __iomem *)0x000a0000)
#define TOP			((void __iomem *)0xc0001000)
#define EMI			((void __iomem *)0xc0003000)
#define SC			((void __iomem *)0xc0006000)
#define MMSYS			((void __iomem *)0xc2080000)
#define LARB1			((void __iomem *)0xc2082000)
#define DPI			((void __iomem *)0xc208c000)
#define LCD			((void __iomem *)0xc20a1000)
#define MDIF			((void __iomem *)0xd0080000)
#define MD_RGU			((void __iomem *)0xd10c0000)
#define MD_INFRA		((void __iomem *)0xd10d0000)

#define AXI_PROTECT		(TOP + 0x220)
#define AXI_STATUS		(TOP + 0x224)
#define MD_PORTS		GENMASK(8, 5)
#define MD_ACK			(MD_PORTS | (MD_PORTS << 16))
#define MM_IDLE			BIT(4)
#define DPI_FIFO_SIZE		(DPI + 0xb4)

static bool modecom_stock_layout(const struct modecom_ram *ram)
{
	return ram->count == 1 && ram->start[0] == LK_AP_BASE &&
	       ram->size[0] == LK_FB_BASE - LK_AP_BASE &&
	       ram->fb_start == LK_FB_BASE && ram->fb_size == LK_FB_LEN;
}

static bool modecom_dram_unprotected(void)
{
	unsigned int off;

	/* Check the domain controls before reading any protected registers. */
	for (off = 0x1c0; off <= 0x1d0; off += 8)
		if (readl(EMI + off))
			return false;
	for (off = 0x160; off <= 0x1b8; off += 8)
		if (readl(EMI + off))
			return false;

	/* LK has already copied the preloader's rank description into its tags. */
	return readl(PL_ARGS) == 0x504c504c && readl(PL_ARGS + 0x18) == 1 &&
	       readl(PL_ARGS + 0x1c) == SZ_1G && readl(EMI) == 0x312e;
}

static bool modecom_modem_parked(void)
{
	/* Check the bridge before accessing the modem register windows. */
	if (readl(AXI_PROTECT) || (readl(AXI_STATUS) & MD_ACK) != MD_PORTS ||
	    readl(SC + 0x300) != 0x20090 || readl(SC + 0x304) != 0x10 ||
	    readl(SC + 0x308) || readl(SC + 0x30c) != 3)
		return false;

	/* Neither CCCI image has started. The cores still select ROM and SRAM. */
	return !readw((void __iomem *)0xc0000018) &&
	       !readl(MD_RGU) && !readl(MD_RGU + 0x20) &&
	       readl(MD_RGU + 0x04) == 0xffe0 && readl(MD_RGU + 0x24) == 0xffe0 &&
	       !readl(MD_RGU + 0x40) && !readl(MD_RGU + 0x44) &&
	       readl(MD_INFRA + 0x980) == 0xffff0000 &&
	       readw(MDIF + 0x1c) == 2 && readw(MDIF + 0x14) == 0xf000 &&
	       !readw(MDIF + 0x10) && readl(SC + 0x30c) == 3;
}

int modecom_check_ram(const struct modecom_ram *ram)
{
	if (!ram->start[0] && ((readl(AXI_PROTECT) & MD_PORTS) != MD_PORTS ||
			       (readl(AXI_STATUS) & MD_ACK) != MD_ACK))
		return -EIO;
	return 0;
}

static bool modecom_isolate_modem(void)
{
	u32 status;

	if (!modecom_modem_parked())
		return false;

	/*
	 * Keep the modem crossbar and three direct EMI ports isolated.
	 * Their IDLE and READY handshakes must precede any AP allocation.
	 * Do not change clocks, resets, SI4 or the AP master ports.
	 */
	setbits_le32(AXI_PROTECT, MD_PORTS);
	if (readl(AXI_PROTECT) == MD_PORTS &&
	    !readl_poll_timeout(AXI_STATUS, status, (status & MD_ACK) == MD_ACK, 1000))
		return true;

	clrbits_le32(AXI_PROTECT, MD_PORTS);
	readl(AXI_PROTECT);
	return false;
}

static bool modecom_display_accessible(void)
{
	/* MM1, TOP_MM, TOP_DPI, SMI, LCD, DPI and both sides of LARB1. */
	return (readl(SC + 0x520) & BIT(4)) &&
	       (readl(SC + 0x210) & 0x9f) == 0x85 &&
	       !(readl(TOP + 0x20) & (BIT(5) | BIT(9))) &&
	       !(readl(TOP + 0x40) & BIT(1)) && !(readl(MMSYS) & BIT(7)) &&
	       !(readl(MMSYS + 4) & BIT(5)) &&
	       !(readl(MMSYS + 8) & (BIT(4) | BIT(7))) &&
	       !readl(LARB1 + 0x200) && !readl(LARB1 + 0x204) &&
	       !readl(LARB1 + 0x800);
}

static bool modecom_lcd_done(u32 next)
{
	/* Software one-shot, no HW trigger, auto-loop, pending W2M or GMC work. */
	return !(readw(LCD) & 0x7b) && !(readl(LCD + 0x94) & 0xfc000080) &&
	       !(readl(LCD + 0x98) & 0xfc010000) && readw(LCD + 0x410) == next;
}

static bool modecom_frame_complete(u32 next)
{
	u32 active = (readl(DPI + 0xa0) >> 16) & 3;

	/* The synchronized DPI consumer holds the last completed LCD target. */
	return ((next == BIT(0) && active == 1) || (next == BIT(3) && !active)) &&
	       modecom_lcd_done(next);
}

static bool modecom_display_stopped(void)
{
	u32 first, next, status;
	const u32 fb0 = LK_FB_BASE + 6 * SZ_1M;
	const u32 fb1 = fb0 + 1024 * 768 * 3;

	if (!IS_ENABLED(CONFIG_VIDEO_MT8377) || !modecom_display_accessible())
		return false;

	/* LK blends RGB565 layers 3 and 4 into two synchronized RGB888 buffers. */
	if (readl(LCD + 0x14c) != LK_FB_BASE ||
	    readl(LCD + 0x17c) != LK_FB_BASE + 1024 * 768 * 2 ||
	    readl(LCD + 0x60) != fb0 || readl(LCD + 0x64) != fb1 ||
	    readl(LCD + 0x68) || readl(LCD + 0x78) != 0x110002 ||
	    readl(LCD + 0x80) != 0x18004000 || readl(DPI) != 1 ||
	    readl(DPI + 4) != 0x7510 || readl(DPI + 0x10) != 0x03000400 ||
	    readl(DPI + 0x30) != fb0 || readl(DPI + 0x34) != 3072 ||
	    readl(DPI + 0x38) != fb1 || readl(DPI + 0x3c) != 3072 ||
	    readl(DPI + 0x40) || readl(DPI + 0x44))
		return false;

	next = readw(LCD + 0x410);
	if (!modecom_frame_complete(next))
		return false;

	/* Confirm live consumption with no new producer across two frames. */
	first = readl(DPI_FIFO_SIZE);
	if (readl_poll_timeout(DPI_FIFO_SIZE, status, status && status != first, 50000))
		return false;
	udelay(40000);
	if (!modecom_frame_complete(next) || mt8377_dpi_disable(DPI) ||
	    readl_poll_timeout(AXI_STATUS, status, status & MM_IDLE, 50000))
		return false;

	return modecom_lcd_done(next);
}

void modecom_reclaim_ram(struct modecom_ram *ram)
{
	if (!modecom_stock_layout(ram) || !modecom_dram_unprotected())
		return;

	if (modecom_display_stopped()) {
		ram->size[0] += ram->fb_size;
		ram->fb_size = 0;
	}
	if (modecom_isolate_modem()) {
		ram->size[0] += ram->start[0];
		ram->start[0] = 0;
	}
}

static int modecom_reserve(void *blob, const char *name, u32 start, u32 size)
{
	const struct fdt_memory region = { .start = start, .end = start + size - 1 };
	u32 phandle;
	int ret, node;

	ret = fdtdec_add_reserved_memory(blob, name, &region, NULL, 0, &phandle,
					 FDTDEC_RESERVED_MEMORY_NO_MAP);
	if (ret)
		return ret;

	/* A pre-existing range can match without the requested attributes. */
	node = fdt_node_offset_by_phandle(blob, phandle);
	if (node < 0 || !fdtdec_get_is_enabled(blob, node) ||
	    !fdt_getprop(blob, node, "no-map", NULL) ||
	    fdt_getprop(blob, node, "reusable", NULL))
		return -EINVAL;
	return 0;
}

int modecom_fixup_reservations(void *blob, const struct modecom_ram *ram)
{
	unsigned int last = ram->count - 1;
	int ret;

	ret = modecom_check_ram(ram);
	if (ret)
		return ret;
	if (ram->start[0] == LK_AP_BASE) {
		ret = modecom_reserve(blob, "modem", 0, LK_DSP_BASE);
		if (ret)
			return ret;
		ret = modecom_reserve(blob, "dsp", LK_DSP_BASE, LK_AP_BASE - LK_DSP_BASE);
		if (ret)
			return ret;
	}
	if (ram->start[last] + ram->size[last] == LK_FB_BASE)
		return modecom_reserve(blob, "framebuffer", LK_FB_BASE, LK_FB_LEN);
	if (ram->fb_size)
		return modecom_reserve(blob, "framebuffer", ram->fb_start, ram->fb_size);
	return 0;
}
