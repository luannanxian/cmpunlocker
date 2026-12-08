// SPDX-License-Identifier: GPL-2.0-only
/*
 * Safe, reversible HBM2e PLL clock controller (1512 <-> 1728 MHz) for
 * fuse-converted CMP 170HX -> A100 80GB PCIe (10de:20b5) GPUs.
 *
 * Only targets GA100 0x20B5 GPUs whose silicon still carries the CMP 170HX
 * P2P_SECURE fuse (0x00821030 != 0); genuine factory A100 cards are skipped.
 * Requires TRAP31_PLM (0x0012277c == 0xffffffff, opened by cmpunlocker
 * p2p-unlock.patch) or an already host-writable HBM PLL_PLM (0x00903c7c).
 *
 * Module parameters:
 *   target_mhz=0    : read-only status probe (default)
 *   target_mhz=1728 : step smoothly (+54 MHz/step) to 1728 MHz (ndiv=64)
 *   target_mhz=1512 : step smoothly (-54 MHz/step) back to stock 1512 MHz (ndiv=56)
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/delay.h>

static unsigned int target_mhz;
module_param(target_mhz, uint, 0444);
MODULE_PARM_DESC(target_mhz, "Target HBM2e clock in MHz: 0=status only, 1512=stock A100, 1728=CMP 170HX rate");

#define GA100_VENDOR_ID      0x10de
#define GA100_A100_80G_PCIE  0x20b5

#define PMC_BOOT_0           0x00000000u
#define P2P_SECURE_FUSE      0x00821030u

#define TRAP31_MATCH         0x0012247cu
#define TRAP31_MASK          0x001224fcu
#define TRAP31_DATA1         0x0012257cu
#define TRAP31_DATA2         0x001225fcu
#define TRAP31_ACTION        0x0012267cu
#define TRAP31_CFG           0x001226fcu
#define TRAP31_PLM           0x0012277cu

#define FBPA_BASE            0x00900000u
#define FBPA_STRIDE          0x00004000u
#define FBPA_CFG1            0x0204u
#define PLL_PLM              0x3c7cu
#define PLL_CFG              0x3c90u
#define PLL_COEFF            0x3c98u
#define PLL_LOCK             0x20u
#define PLL_BYPASS           0x400u
#define BCAST_PLL_PLM        0x009a3c7cu
#define PLL_COEFF_MC2        0x0098bc98u
#define PRI_FENCE            0x001211fcu
#define FB_STOP_OUT          0x0010a7c0u
#define FB_STOP_IN           0x0010a7c4u
#define FB_STOP_BIT          (1u << 2)
#define PLM_HOST_WRITE       0x10u

static bool readable(u32 v)
{
	return v != ~0u && (v & 0xfff00000u) != 0xbad00000u;
}

static int wait_all_fbpas(void __iomem *b, u32 mask, u32 first_off, u32 target_coeff)
{
	int i, poll;
	u32 exp_cfg = PLL_LOCK | 1u;

	for (i = 0; i < 500; i++)
		readl(b + first_off + PLL_CFG);

	for (i = 0; i < 24; i++) {
		u32 off;

		if (!(mask & (1u << i)))
			continue;
		off = FBPA_BASE + i * FBPA_STRIDE;
		for (poll = 0; poll < 200000; poll++) {
			u32 cfg = readl(b + off + PLL_CFG);
			u32 c   = readl(b + off + PLL_COEFF);

			if (readable(cfg) &&
			    (cfg & (PLL_LOCK | 1u | PLL_BYPASS | (1u << 7))) == exp_cfg &&
			    c == target_coeff)
				break;
		}
		if (poll == 200000) {
			pr_err("a100_hbm_ctl: lock timeout on FBPA %d target=0x%08x cfg=0x%08x coeff=0x%08x\n",
			       i, target_coeff, readl(b + off + PLL_CFG), readl(b + off + PLL_COEFF));
			return -ETIMEDOUT;
		}
	}
	return 0;
}

static int unlock_pll_plm_via_trap31(void __iomem *b, u32 first_off)
{
	u32 plm = readl(b + TRAP31_PLM);
	u32 s_match, s_mask, s_d1, s_d2, s_act, s_cfg;
	u32 after;

	if (plm != 0xffffffffu) {
		pr_err("a100_hbm_ctl: TRAP31_PLM=0x%08x not open (need cmpunlocker p2p-unlock)\n", plm);
		return -EACCES;
	}

	s_match = readl(b + TRAP31_MATCH);
	s_mask  = readl(b + TRAP31_MASK);
	s_d1    = readl(b + TRAP31_DATA1);
	s_d2    = readl(b + TRAP31_DATA2);
	s_act   = readl(b + TRAP31_ACTION);
	s_cfg   = readl(b + TRAP31_CFG);

	writel(0, b + TRAP31_ACTION);
	writel(0xc0000000u, b + TRAP31_DATA1);
	writel(0, b + TRAP31_DATA2);
	writel(0x0001c010u, b + TRAP31_CFG);
	writel(BCAST_PLL_PLM, b + TRAP31_MATCH);
	writel(0xfc000000u, b + TRAP31_MASK);
	writel(0x00100000u, b + TRAP31_ACTION);

	writel(0xffffffffu, b + BCAST_PLL_PLM);
	wmb();

	writel(0, b + TRAP31_ACTION);
	writel(s_cfg, b + TRAP31_CFG);
	writel(s_d2, b + TRAP31_DATA2);
	writel(s_d1, b + TRAP31_DATA1);
	writel(s_mask, b + TRAP31_MASK);
	writel(s_match, b + TRAP31_MATCH);
	writel(s_act, b + TRAP31_ACTION);

	after = readl(b + first_off + PLL_PLM);
	if (!readable(after) || !(after & PLM_HOST_WRITE)) {
		pr_err("a100_hbm_ctl: failed to unlock HBM PLL_PLM (readback=0x%08x)\n", after);
		return -EIO;
	}
	return 0;
}

static int handle_gpu(struct pci_dev *pdev, unsigned int want_ndiv)
{
	resource_size_t bar0_phys = pci_resource_start(pdev, 0);
	resource_size_t bar0_len  = pci_resource_len(pdev, 0);
	void __iomem *b;
	u32 boot0, p2p_sec, mask = 0, first_off = 0;
	u32 coeff, cfg, plm, req, ack, cur_ndiv, orig_coeff;
	int i, active_cnt = 0, ret = 0;

	if (!bar0_phys || bar0_len < 0x1000000) {
		pci_warn(pdev, "a100_hbm_ctl: BAR0 unavailable, skipping\n");
		return 0;
	}

	b = ioremap(bar0_phys, 0x1000000);
	if (!b)
		return -ENOMEM;

	boot0 = readl(b + PMC_BOOT_0);
	if (!readable(boot0) || ((boot0 >> 20) & 0x1ffu) != 0x170u) {
		pci_info(pdev, "a100_hbm_ctl: non-GA100 boot0=0x%08x, skipping\n", boot0);
		goto out;
	}

	p2p_sec = readl(b + P2P_SECURE_FUSE);
	if (!readable(p2p_sec) || p2p_sec == 0) {
		pci_info(pdev, "a100_hbm_ctl: genuine factory A100 (0x821030=0x%08x), skipping\n", p2p_sec);
		goto out;
	}

	for (i = 0; i < 24; i++) {
		u32 off  = FBPA_BASE + i * FBPA_STRIDE;
		u32 cfg1 = readl(b + off + FBPA_CFG1);

		if (readable(cfg1) && cfg1 != 0) {
			if (!mask)
				first_off = off;
			mask |= 1u << i;
			active_cnt++;
		}
	}
	if (!mask) {
		pci_err(pdev, "a100_hbm_ctl: no active FBPA partitions\n");
		ret = -EIO;
		goto out;
	}

	coeff = readl(b + first_off + PLL_COEFF);
	cfg   = readl(b + first_off + PLL_CFG);
	plm   = readl(b + first_off + PLL_PLM);
	cur_ndiv = (coeff >> 8) & 0xffu;

	if (want_ndiv == 0) {
		pci_info(pdev, "a100_hbm_ctl: status fbpas=%d coeff=0x%08x (%u MHz) cfg=0x%08x pll_plm=0x%08x trap31_plm=0x%08x\n",
			 active_cnt, coeff, cur_ndiv * 27u, cfg, plm, readl(b + TRAP31_PLM));
		goto out;
	}

	if (!readable(coeff) || (coeff & 0x3f00ffu) != 0x00010001u) {
		pci_err(pdev, "a100_hbm_ctl: unexpected divider coeff=0x%08x (require mdiv=1,pldiv=1)\n", coeff);
		ret = -EINVAL;
		goto out;
	}
	if (!readable(cfg) || (cfg & (PLL_LOCK | 1u | PLL_BYPASS | (1u << 7))) != (PLL_LOCK | 1u)) {
		pci_err(pdev, "a100_hbm_ctl: PLL not ready cfg=0x%08x\n", cfg);
		ret = -EBUSY;
		goto out;
	}

	if (cur_ndiv == want_ndiv) {
		pci_info(pdev, "a100_hbm_ctl: already at %u MHz (coeff=0x%08x, %d FBPAs)\n",
			 cur_ndiv * 27u, coeff, active_cnt);
		goto out;
	}

	req = readl(b + FB_STOP_OUT);
	ack = readl(b + FB_STOP_IN);
	if (!readable(req) || !readable(ack) || ((req | ack) & FB_STOP_BIT)) {
		pci_err(pdev, "a100_hbm_ctl: FB_STOP busy (out=0x%08x in=0x%08x)\n", req, ack);
		ret = -EBUSY;
		goto out;
	}

	if (!(plm & PLM_HOST_WRITE)) {
		ret = unlock_pll_plm_via_trap31(b, first_off);
		if (ret)
			goto out;
	}

	orig_coeff = coeff;
	while (cur_ndiv != want_ndiv) {
		u32 next_ndiv, next_coeff;

		if (want_ndiv > cur_ndiv)
			next_ndiv = (cur_ndiv + 2 <= want_ndiv) ? (cur_ndiv + 2) : want_ndiv;
		else
			next_ndiv = (cur_ndiv >= want_ndiv + 2) ? (cur_ndiv - 2) : want_ndiv;

		next_coeff = (orig_coeff & ~0xff00u) | (next_ndiv << 8);
		writel(next_coeff, b + PLL_COEFF_MC2);
		writel(0, b + PRI_FENCE);
		ndelay(20);

		ret = wait_all_fbpas(b, mask, first_off, next_coeff);
		if (ret) {
			pci_err(pdev, "a100_hbm_ctl: step to %u MHz failed, rolling back to 0x%08x\n",
				next_ndiv * 27u, orig_coeff);
			writel(orig_coeff, b + PLL_COEFF_MC2);
			writel(0, b + PRI_FENCE);
			ndelay(20);
			wait_all_fbpas(b, mask, first_off, orig_coeff);
			goto out;
		}
		cur_ndiv = next_ndiv;
		msleep(20);
	}

	pci_info(pdev, "a100_hbm_ctl: locked %d/%d FBPAs at %u MHz (coeff=0x%08x)\n",
		 active_cnt, active_cnt, cur_ndiv * 27u, readl(b + first_off + PLL_COEFF));

out:
	iounmap(b);
	return ret;
}

static int __init a100_hbm_ctl_init(void)
{
	struct pci_dev *pdev = NULL;
	unsigned int want_ndiv = 0;
	int found = 0, ret = 0;

	if (target_mhz == 0) {
		want_ndiv = 0;
	} else if (target_mhz == 1512) {
		want_ndiv = 56;
	} else if (target_mhz == 1728) {
		want_ndiv = 64;
	} else {
		pr_err("a100_hbm_ctl: unsupported target_mhz=%u (allowed: 0, 1512, 1728)\n", target_mhz);
		return -EINVAL;
	}

	while ((pdev = pci_get_device(GA100_VENDOR_ID, GA100_A100_80G_PCIE, pdev)) != NULL) {
		int r;

		found++;
		r = handle_gpu(pdev, want_ndiv);
		if (r && !ret)
			ret = r;
	}

	if (!found)
		pr_info("a100_hbm_ctl: no 10de:20b5 GPU present\n");

	return ret;
}

static void __exit a100_hbm_ctl_exit(void)
{
}

module_init(a100_hbm_ctl_init);
module_exit(a100_hbm_ctl_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Safe 1512 <-> 1728 MHz HBM2e PLL controller for converted CMP 170HX -> A100 (0x20B5)");
