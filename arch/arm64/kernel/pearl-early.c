// SPDX-License-Identifier: GPL-2.0-only
/* Redmi Note 12T Pro bootloader handoff. */

#include <linux/export.h>
#include <linux/io.h>
#include <linux/libfdt.h>
#include <linux/limits.h>
#include <linux/memblock.h>
#include <linux/of_fdt.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include "pearl-early.h"

/* CCCI needs the LK tag descriptor after the fixmap FDT goes away. */
u8 pearl_ccci_lk_prop[64] __aligned(8);
int pearl_ccci_lk_prop_len;
char pearl_ccci_lk_prop_name[32];
EXPORT_SYMBOL_GPL(pearl_ccci_lk_prop);
EXPORT_SYMBOL_GPL(pearl_ccci_lk_prop_len);
EXPORT_SYMBOL_GPL(pearl_ccci_lk_prop_name);

static void __init pearl_capture_lk_modem(const void *fdt)
{
	const char *name = "ccci,modem_info_v2";
	const void *prop;
	int node, len;

	node = fdt_path_offset(fdt, "/soc/mddriver");
	if (node < 0)
		node = fdt_path_offset(fdt, "/mddriver");
	if (node < 0)
		node = fdt_node_offset_by_compatible(fdt, -1, "mediatek,mddriver");
	if (node < 0)
		return;

	prop = fdt_getprop(fdt, node, name, &len);
	if (!prop) {
		name = "ccci,modem_info";
		prop = fdt_getprop(fdt, node, name, &len);
	}
	if (!prop || len <= 0 || len > (int)sizeof(pearl_ccci_lk_prop)) {
		pr_warn("PEARL: missing or invalid LK modem descriptor (%d)\n", len);
		return;
	}

	memcpy(pearl_ccci_lk_prop, prop, len);
	strscpy(pearl_ccci_lk_prop_name, name);
	pearl_ccci_lk_prop_len = len;
}

/* Publish the SCP and MD views of the shared buffer before SCP startup. */
static void __init pearl_early_ccif2_publish(void)
{
	void __iomem *ccif;
	int i;

	/* AP and MD CCIF2 blocks are adjacent, with SRAM at offset 0x100. */
	ccif = early_ioremap(0x1023c000, SZ_8K);
	if (!ccif) {
		pr_err("PEARL: cannot map CCIF2 SRAM\n");
		return;
	}
	for (i = 0; i < 2; i++) {
		void __iomem *sram = ccif + i * SZ_4K + 0x100;

		writel(0xde020000, sram + 0x08); /* SCP address */
		writel(0x40020000, sram + 0x0c); /* MD address */
		writel(SZ_32K, sram + 0x10);
		writel(0x534d454d, sram);        /* SCP_SMEM key, low word */
		writel(0x5343505f, sram + 0x04); /* high word */
	}
	early_iounmap(ccif, SZ_8K);
}

static void __init pearl_reserve_lk_range(phys_addr_t base, phys_addr_t size,
					 bool nomap)
{
	int ret;

	if (!size || base > PHYS_ADDR_MAX - size ||
	    !memblock_overlaps_region(&memblock.memory, base, size))
		return;

	/* Keep the mappings for already reserved kernel, initrd and board data. */
	if (nomap && !memblock_is_region_reserved(base, size))
		ret = memblock_mark_nomap(base, size);
	else
		ret = memblock_reserve(base, size);
	if (ret)
		pr_err("PEARL: failed to reserve LK range %pa+%pa (%d)\n",
		       &base, &size, ret);
}

/* LK places some firmware buffers dynamically, outside the static board map. */
static void __init pearl_reserve_lk_memory(const void *fdt)
{
	int parent, child, na, ns;
	u64 base, size;

	parent = fdt_path_offset(fdt, "/reserved-memory");
	if (parent < 0)
		return;
	na = fdt_address_cells(fdt, parent);
	ns = fdt_size_cells(fdt, parent);
	if (na < 1 || na > 2 || ns < 1 || ns > 2)
		return;

	fdt_for_each_subnode(child, fdt, parent) {
		const char *status;
		const __be32 *reg;
		bool nomap;
		int len;

		status = fdt_stringlist_get(fdt, child, "status", 0, NULL);
		if (status && strcmp(status, "ok") && strcmp(status, "okay"))
			continue;
		if (fdt_getprop(fdt, child, "reusable", NULL))
			continue;

		reg = fdt_getprop(fdt, child, "reg", &len);
		if (!reg || len % ((na + ns) * sizeof(*reg)))
			continue;
		nomap = fdt_getprop(fdt, child, "no-map", NULL) != NULL;
		while (len > 0) {
			base = dt_mem_next_cell(na, &reg);
			size = dt_mem_next_cell(ns, &reg);
			pearl_reserve_lk_range(base, size, nomap);
			len -= (na + ns) * sizeof(*reg);
		}
	}
}

void __init pearl_early_init(const void *lk_fdt)
{
	u64 base, size;
	int i;

	pearl_capture_lk_modem(lk_fdt);
	pearl_reserve_lk_memory(lk_fdt);
	/* Honour no-map nodes before any overlapping /memreserve/ entries. */
	for (i = 0; !fdt_get_mem_rsv(lk_fdt, i, &base, &size) && size; i++)
		pearl_reserve_lk_range(base, size, false);

	pearl_early_ccif2_publish();
}
