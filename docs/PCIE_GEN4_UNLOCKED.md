# CMP 170HX PCIe Gen4 x16 Support (Fuse-Unlocked Cards)

This branch adds native PCIe Gen4 x16 (`16.0 GT/s`) support for CMP 170HX cards whose PCIe speed fuses (`OPT_DISABLE_GEN3_SPEED`, `OPT_PCIE_BOOT_GEN23_DISABLE`, `OPT_PCIE_BOOT_GEN3_DISABLE`, and `OPT_PCIE_MAGIC_BITS_D[25]`) have been permanently cleared, while preserving full backward compatibility with factory-fused CMP 170HX cards (which continue to use the Gen2 unlock path).

## Summary of Changes

1. **`driver/patches/pcie-gen4-unlocked.patch`**
   - `osinit.c`: Defaults `RMPcieLinkSpeed` to `ALLOW_GEN2 | ALLOW_GEN3 | ALLOW_GEN4` (`0x15`) when not explicitly overridden by user registry dwords, so GSP-RM advertises `bPcieGen4Capable=1` and keeps `LnkCap=16GT/s`.
   - `kernel_bif.c`: For fuse-unlocked `0x20C2`/`0x2082` GPUs (`OPT_GEN23 == 0 && OPT_GEN3 == 0`), invokes GSP-RM's native `NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED` in descending order (`16000MBPS -> 8000MBPS -> 5000MBPS`), allowing PMU/BIF to run full Gen4 equalization and lock the link cleanly (~58 ms per GPU).
2. **`driver/patches/pcie-gen2.patch`**
   - Skips the SEC2 booter `XP3G` / Gen2 clamp path when `OPT_GEN23 (0x82057c) == 0 && OPT_GEN3 (0x820580) == 0`.
3. **`driver/patches/pcie-gen2-probe-retrain.patch`**
   - Leaves fuse-unlocked cards untouched when already trained at `>= Gen2` (e.g., Gen4 x16 via GSP-RM), falling back to Gen2 only if a card somehow remained at Gen1.
4. **`driver/patches/linux-6.12-debian-conftest.patch` & `driver/build.sh`**
   - Supports Debian 6.12 split kernel headers (`SYSSRC=.../source` + `SYSOUT=.../build`) and includes `kconfig.h` in `conftest.sh` header presence checks.

## Hardware Verification (4× CMP 170HX, `615.71.09`, Linux `6.12.101+deb13-amd64`)

Tested across 4 fuse-unlocked CMP 170HX GPUs (`10de:20c2`, VBIOS `92.00.6D.00.0A`, 81920 MiB HBM2e, sideband ECC enabled) in direct PCIe Gen4 x16 motherboard slots with plain `modprobe nvidia` (no extra module parameters):

| GPU | SMs | VRAM / ECC | Link (`lspci` / `nvidia-smi`) | H2D Bandwidth | D2H Bandwidth | Replays / AER / Uncorr ECC |
|---|---|---|---|---|---|---|
| GPU 0 | 126 | 81920 MiB / Enabled | Gen4 x16 (`16GT/s`, `EqComplete+`) | 26.78 GB/s | 26.35 GB/s | 0 / 0 / 0 |
| GPU 1 | 112 | 81920 MiB / Enabled | Gen4 x16 (`16GT/s`, `EqComplete+`) | 26.79 GB/s | 26.31 GB/s | 0 / 0 / 0 |
| GPU 2 | 108 | 81920 MiB / Enabled | Gen4 x16 (`16GT/s`, `EqComplete+`) | 26.78 GB/s | 26.35 GB/s | 0 / 0 / 0 |
| GPU 3 | 108 | 81920 MiB / Enabled | Gen4 x16 (`16GT/s`, `EqComplete+`) | 26.77 GB/s | 26.23 GB/s | 0 / 0 / 0 |
