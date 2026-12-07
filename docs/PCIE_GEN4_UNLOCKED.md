# CMP 170HX Native PCIe Gen4 x16 & Trap-31 Mailbox P2P (615.71.09)

This branch adds verified **cold-boot native PCIe Gen4 x16** and **12-pair hardware P2P** support for FF-fuse-unlocked 80 GiB CMP 170HX (`10de:20c2`) cards on `open-gpu-kernel-modules 615.71.09` with **ECC Enabled**.

## 1. Driver Patches

- `driver/patches/pcie-gen4-unlocked.patch`
  - Sets `RMPcieLinkSpeed=0x15` (`GEN2|GEN3|GEN4` enable) in `osinit.c` if not overridden.
  - Skips the Gen2 clamp in `kernel_gsp.c` when PCIe speed fuses (`OPT_GEN23` / `OPT_GEN3`) are already unlocked.
  - Calls `NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED` in `kernel_bif.c` (`kbifStaticInfoInit_IMPL`) so GSP-RM natively trains PCIe Gen4 x16 (`bPcieGen4Capable=1`).
- `driver/patches/p2p-unlock.patch` (adapted from `Morrowmake/cmpunlocker` `p2p-ecc` / `amoghmunikote/cmpunlocker`)
  - Opens `TRAP31_PLM` (`0x0012277c = 0xffffffff`) via SEC2 Booter **only** when `ForceP2P` enables READ or WRITE.
  - Also supports fuse-converted CMP 170HX → A100 80GB PCIe (`0x20B5`) cards whose silicon still carries `P2P_SECURE=1` (`0x00821030 != 0`) and locked `NV_P2P_PLM` (`0x0013affc != 0xffffffff`), using a minimal 3-PLM (`WPR_CFG`, `WPR`, `TRAP31_PLM`) unlock + WPR2 teardown while leaving genuine factory A100s (`0x00821030 == 0`) untouched.
  - Forces `pcieP2PReadCaps` / `pcieP2PWriteCaps` to `0` (OK) for `0x20C2`/`0x2082` **only** when `TRAP31_PLM == 0xffffffff`.
  - Arms PRI decode trap 31 around `kbusSetupMailboxes_GM200` setup RPCs and immediately restores it.
  - Zero UVM modifications; fully compatible with 80 GiB HBM2e, ECC Enabled, and cold-boot Gen4 promotion.

## 2. Cold-Boot Native Gen4 x16 Service

On cold boot, `PL_LINK_RATE` (`0x0008c1c0`) starts with hardware status bit 20 set (`0x00140036`), causing GSP-RM's first initialization to report `bPcieGen4Capable=0` (Gen3). After a single clean per-GPU PCI unbind/rebind from Gen3, bit 20 clears and GSP-RM natively reports `bPcieGen4Capable=1` and trains Gen4 x16 (`nvidia-smi` reports `4, 4, 16`).

Install the one-shot systemd unit so promotion runs automatically before Docker/monitoring services. The script inspects each GPU individually and promotes **only** eligible non-Gen4 CMP 170HX (`0x20c2`) GPUs on Gen4-enabled root ports via `/sys/bus/pci/drivers/nvidia/{unbind,bind}` — without unloading `nvidia.ko` and without touching any GPU already at Gen4 or any non-`0x20c2` GPU (e.g., an A100 `0x20b5` in a mixed rig):

```bash
sudo install -m 755 tools/cmp170hx-gen4-boot.sh /usr/local/sbin/cmp170hx-gen4-boot.sh
sudo install -m 644 systemd/cmp170hx-gen4-boot.service /etc/systemd/system/cmp170hx-gen4-boot.service
sudo systemctl daemon-reload
sudo systemctl enable cmp170hx-gen4-boot.service
```

## 3. Enabling Trap-31 Mailbox P2P

```bash
cat << 'CONF' | sudo tee /etc/modprobe.d/cmp170hx-p2p.conf
options nvidia NVreg_RegistryDwords="ForceP2P=0x11"
CONF
sudo depmod -a
sudo update-initramfs -u
sudo systemctl reboot
```

Verify all 12 directed pairs with alias-proof destination seeding, bandwidth, and latency:

```bash
python3 tools/p2p_full_bench.py
```

## 4. Verified 4-Card Acceptance Results (Cold Reboot, Zero Manual Intervention)

Platform: AMD EPYC (4× direct CPU Root Ports), Debian 13 (`6.12.101+deb13-amd64`), 4× FF-unlocked 80 GiB CMP 170HX (`10de:20c2`, ECC Enabled, 320 GiB total HBM2e):

- **Cold-boot link state**: 4× `16GT/s x16` (`nvidia-smi`: `4, 4, 4, 16`), `EqualizationComplete+`, 0 AER UE/CE, 0 Xids
- **Pinned Host↔Device (256 MiB)**: H2D **26.74 GB/s** on all 4 GPUs; D2H **24.03–26.33 GB/s**
- **P2P Topology (`nvidia-smi topo -p2p rw`)**: 4×4 full matrix `OK`
- **P2P Integrity**:
  - `cudaMemcpyPeer` (4 KiB / 32 MiB / 64 MiB×4, seeded destination): **12/12 PASS (0 errors)**
  - Direct CUDA SM remote load & store (`nvcc -arch=sm_80`): **12/12 remote_write PASS, 12/12 remote_read PASS**
- **P2P Performance (256 MiB × 8)**:
  - Unidirectional (12 pairs): **20.20–26.04 GB/s**
  - Bidirectional (6 pairs): **48.27–49.69 GB/s aggregate (24.14–24.85 GB/s/dir)**
  - 4-GPU concurrent ring (`0→1→2→3→0`): **96.63 GB/s aggregate (24.16 GB/s/link)**
  - 4B P2P latency: **3.25–3.40 µs**
- **Health**: 0 Xids, 0 AER errors, 0 ECC uncorrectable errors
