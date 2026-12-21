// SPDX-License-Identifier: GPL-2.0-only
#include <config.h>
#include <bootm.h>
#include <console.h>
#include <cpu_func.h>
#include <dm.h>
#include <dm/device-internal.h>
#include <dm/uclass-internal.h>
#include <errno.h>
#include <efi_loader.h>
#include <fdt_support.h>
#include <init.h>
#include <stdio_dev.h>
#include <vsprintf.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/sections.h>
#include <linux/sizes.h>
#include <linux/build_bug.h>

#include "atags.h"

DECLARE_GLOBAL_DATA_PTR;

static struct modecom_ram ram __section(".data");

static_assert(CONFIG_NR_DRAM_BANKS == MODECOM_RAM_BANKS);

int board_early_init_f(void)
{
	void __iomem *mode = (void *)0xc0000000;

	writew((readw(mode) & 0xfe) | 0x2200, mode);
	return 0;
}

int dram_init(void)
{
	u32 initial_size = CONFIG_STACK_SIZE + CONFIG_SYS_MALLOC_F_LEN + sizeof(*gd);
	unsigned int i;
	int ret;

	if (modecom_boot_atags) {
		if (modecom_boot_atags != 0x01600100)
			return -EINVAL;
		ret = modecom_parse_atags((const u32 *)(ulong)modecom_boot_atags,
					  1024, &ram);
		if (ret)
			return ret;
	} else {
		ram = (struct modecom_ram){
			.start = {0x10000000},
			.size = {SZ_64M},
			.count = 1,
		};
	}
	if (!modecom_ram_contains(&ram, (ulong)_start, gd->mon_len) ||
	    !modecom_ram_contains(&ram, (ulong)gd->fdt_blob, fdt_totalsize(gd->fdt_blob)) ||
	    !modecom_ram_contains(&ram, CONFIG_CUSTOM_SYS_INIT_SP_ADDR - initial_size,
				 initial_size))
		return -EINVAL;
	/* Only expand the map after validating the loader in the original window. */
	if (modecom_boot_atags)
		modecom_reclaim_ram(&ram);
	gd->ram_size = 0;
	for (i = 0; i < ram.count; i++)
		gd->ram_size += ram.size[i];
	return 0;
}

int dram_init_banksize(void)
{
	unsigned int i;

	gd->ram_base = ram.start[0];
	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		gd->dram[i].start = ram.start[i];
		gd->dram[i].size = ram.size[i];
	}
	return 0;
}

int board_init(void)
{
	gd->bd->bi_boot_params = gd->ram_base + 0x100;
	return 0;
}

void board_quiesce_devices(void)
{
	struct stdio_dev *acm = stdio_get_by_name("usbacm");
	struct udevice *udc;
	int file, ret;

	if (modecom_check_ram(&ram))
		panic("Modem isolation lost");

	if (acm) {
		for (file = 0; file < MAX_FILES; file++) {
			if (stdio_devices[file] == acm && console_assign(file, "nulldev"))
				panic("USB console redirection failed");
		}
		if (acm->priv && (!acm->stop || acm->stop(acm)))
			panic("USB console shutdown failed");
	}
	ret = uclass_find_first_device(UCLASS_USB_GADGET_GENERIC, &udc);
	if (ret)
		panic("USB controller lookup failed: %d", ret);
	if (udc && device_active(udc)) {
		ret = device_remove(udc, DM_REMOVE_NORMAL);
		if (ret)
			panic("USB resource shutdown failed: %d", ret);
	}
}

int board_fix_fdt(void *blob)
{
	static const u32 rates[] = {197000001, 197000000, 192000000};
	u32 source;
	int node, ret;

	/*
	 * Keep the boot display driver off an unverified inherited DMA path.
	 * The control tree has no spare space for a status property.
	 */
	if (blob == gd->fdt_blob && modecom_lk_video_reserved(&ram)) {
		node = fdt_path_offset(blob, "/dpi@c208c000");
		if (node < 0 && node != -FDT_ERR_NOTFOUND)
			return node;
		if (node >= 0) {
			ret = fdt_nop_node(blob, node);
			if (ret)
				return ret;
		}
	}

	node = fdt_path_offset(blob, "/clock-msdc");
	if (node == -FDT_ERR_NOTFOUND)
		return 0;
	if (node < 0)
		return node;
	source = readl((void *)0xc100000c) & 3;
	if (source >= ARRAY_SIZE(rates))
		return -EINVAL;
	return fdt_setprop_u32(blob, node, "clock-frequency", rates[source]);
}

int ft_board_setup(void *blob, struct bd_info *bd)
{
	char name[32];
	int ret, node;

	ret = board_fix_fdt(blob);
	if (ret)
		return ret;
	node = fdt_path_offset(blob, "/memory");
	if (node < 0)
		return node;
	snprintf(name, sizeof(name), "memory@%llx", (unsigned long long)gd->ram_base);
	ret = fdt_set_name(blob, node, name);
	if (ret)
		return ret;
	return modecom_fixup_reservations(blob, &ram);
}

static void __efi_runtime modecom_reset(void __iomem *wdt, void __iomem *gpt)
{
	u32 start;

	writew(0x1971, wdt + 0x08);
	writew((readw(wdt) & 0xffe6) | 0x2214, wdt);
	start = readl(gpt + 0x48);
	while ((u32)(readl(gpt + 0x48) - start) < 1300)
		;
	writew(0x1209, wdt + 0x14);
}

void reset_cpu(void)
{
	modecom_reset((void *)0xc0000000, (void *)0xc1002000);
	for (;;)
		;
}

#ifdef CONFIG_EFI_LOADER
static void __iomem *efi_wdt_base __efi_runtime_data;
static void __iomem *efi_gpt_base __efi_runtime_data;

void __efi_runtime EFIAPI efi_reset_system(enum efi_reset_type reset_type,
					   efi_status_t reset_status,
					   unsigned long data_size, void *reset_data)
{
	if (reset_type == EFI_RESET_COLD || reset_type == EFI_RESET_WARM ||
	    reset_type == EFI_RESET_PLATFORM_SPECIFIC)
		modecom_reset(efi_wdt_base, efi_gpt_base);
	for (;;)
		;
}

efi_status_t efi_reset_system_init(void)
{
	efi_status_t ret;

	efi_wdt_base = (void *)0xc0000000;
	ret = efi_add_runtime_mmio(&efi_wdt_base, SZ_4K);
	if (ret != EFI_SUCCESS)
		return ret;
	efi_gpt_base = (void *)0xc1002000;
	return efi_add_runtime_mmio(&efi_gpt_base, SZ_4K);
}
#endif
