# PD negotiation fix (5 V → 9 V / 12 V) — applied via systemd-boot devicetree override

This document captures the **complete recipe** for unlocking USB-PD on
PM6150-based phones running mainline. The fix is a DT patch applied at
boot time via systemd-boot's `devicetree` directive — no bootloader
rebuild, no fastboot flash, no kernel rebuild. Reversible by editing
one file.

## Diagnosis

The `pm6150_typec` connector child in
`arch/arm64/boot/dts/qcom/sm7125-xiaomi-common.dtsi` is declared as a
**source-only** USB-C connector. With it set that way TCPM advertises
Rp permanently, so any USB-C-PD-only charger (Mac/laptop USB-C, modern
wall chargers, power banks) sees Rp+Rp and refuses to source VBUS.

Verified on a running device before the fix:

```
$ cat /sys/firmware/devicetree/base/.../connector/power-role
source
$ ls /sys/class/typec/port0-partner
(no such directory — TCPM never accepts a partner)
$ grep . /sys/kernel/debug/tcpm/*
msg-rx             = 4504   (Source_Capabilities arriving)
msg-rx-discarded   = 13370  (every PD message discarded)
msg-tx             = 0      (sink never replies)
sig-tx             = 6      (six hard-resets — TCPM gives up)
```

## The DT patch

Four-line change to the connector node:

```dts
power-role = "dual";
try-power-role = "sink";
sink-pdos = <PDO_FIXED(5000, 3000, PDO_FIXED_DUAL_ROLE | PDO_FIXED_USB_COMM | PDO_FIXED_DATA_SWAP),
             PDO_FIXED(9000, 3000, 0),
             PDO_FIXED(12000, 3000, 0)>;
op-sink-microwatt = <15000000>;
```

15 V and 20 V are deliberately omitted — PM6150's SMB5 input is rated
to roughly 12–13 V; advertising 20 V would trip OVP and suspend USBIN.

Full patch: [`patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch`](../patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch)

## Boot chain on this device

```
Qualcomm XBL/ABL
  → /dev/disk/by-partlabel/boot   (Android boot v0 wrapping U-Boot 2025.04-rc1 + a FIT containing 4 default DTBs)
  → UEFI (U-Boot's UEFI implementation, honors EFI_DT_FIXUP_PROTOCOL)
  → systemd-boot   (in cache partition / /boot, FAT32)
  → vmlinuz
```

A prior expert wrongly reported that systemd-boot's `devicetree` directive
"silently no-ops" on this stack. It does not. U-Boot's UEFI implementation
does honor `EFI_DT_FIXUP_PROTOCOL`, and adding `devicetree <path>` to the
**existing default loader entry** (not a separate entry) overrides U-Boot's
built-in FDT cleanly.

## Apply the fix

```bash
# 1. Build the patched DTB (any aarch64 host with the sm7125-mainline kernel source)
cd ~/linux                                # sm7125-mainline @ tag matching uname -r
git am /path/to/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch
LOCALVERSION= make ARCH=arm64 -j$(nproc) dtbs
# Output (pick the panel variant matching your phone):
ls arch/arm64/boot/dts/qcom/sm7125-xiaomi-joyeuse-{huaxing,tianma}.dtb
# Verify the patch landed:
dtc -I dtb -O dts arch/arm64/boot/dts/qcom/sm7125-xiaomi-joyeuse-tianma.dtb | grep -A3 "connector {"
#   power-role = "dual";     # was "source"

# 2. Identify your panel variant
cat /sys/firmware/devicetree/base/model
#   Xiaomi Redmi Note 9 Pro (Global, Tianma)    or   ... (Global, Huaxing)

# 3. Drop the patched DTB next to the vendor one (don't overwrite vendor)
sudo cp arch/arm64/boot/dts/qcom/sm7125-xiaomi-joyeuse-tianma.dtb \
        /boot/dtbs/qcom/sm7125-xiaomi-joyeuse-tianma-pd.dtb

# 4. Tell systemd-boot to load it — persistent via /etc/deviceinfo
#
#    Do NOT hand-edit /boot/loader/entries/pmos.conf. postmarketOS `boot-deploy`
#    regenerates that file from scratch on every `mkinitfs` run (which is
#    triggered by every kernel or initramfs upgrade). The supported override
#    surface is `/etc/deviceinfo` — boot-deploy reads it, emits the
#    `devicetree` line into pmos.conf, and copies the DTB to the ESP root.
sudo cp /etc/deviceinfo /etc/deviceinfo.bak
echo 'deviceinfo_dtb="qcom/sm7125-xiaomi-joyeuse-tianma-pd"' | sudo tee -a /etc/deviceinfo
sudo mkinitfs
# Inspect the regenerated entry — should now end with `devicetree /sm7125-xiaomi-joyeuse-tianma-pd.dtb`
sudo cat /boot/loader/entries/pmos.conf
sudo reboot
```

> **History — why the v0.5 / v0.6 / v0.6.1 install instructions broke after upgrades.** Earlier releases told users to `sed -i` a `devicetree` line into `pmos.conf`. That works exactly once: the next kernel package, initramfs rebuild, or `pmbootstrap install` invokes `mkinitfs`, which calls `boot-deploy`, which truncates and rewrites the entry from a heredoc that has no `devicetree` directive — silently reverting the fix. Symptom: phone discharges while plugged, port reports `power-role = "source"`, charger reports 0 W output. Fixed in v0.6.2 by routing through `deviceinfo_dtb` instead.

For the **prebuilt DTB** matching kernel `6.14.7-sm7125`, see the
[v0.5 GitHub release](https://github.com/asidko/pm6150-charger-mainline/releases/latest)
— drops in directly, skip step 1.

## Verify after reboot

```bash
cat /sys/firmware/devicetree/base/soc@0/spmi@c440000/pmic@0/typec@1500/connector/power-role
#   expect "dual" (was "source")
ls /sys/firmware/devicetree/base/soc@0/spmi@c440000/pmic@0/typec@1500/connector/sink-pdos
#   expect: file exists

# Plug PD-capable charger (laptop charger, USB-C wall adapter, Mac USB-C, ...)
TCPMP=$(echo /sys/class/power_supply/tcpm-source-psy-*)
cat $TCPMP/online            # 1
cat $TCPMP/voltage_max       # 5000000, 9000000, or 12000000 µV
cat $TCPMP/current_max       # 3000000 µA
cat /sys/class/typec/port0/power_role
#   "source [sink]" when receiving power
ls /sys/class/typec/port0-partner
#   directory now exists
```

## Rollback

```bash
# Remove the deviceinfo override and regenerate pmos.conf without the directive
sudo cp /etc/deviceinfo.bak /etc/deviceinfo        # or hand-strip the deviceinfo_dtb= line
sudo mkinitfs
sudo reboot
```

That's it. No bootloader to re-flash, no fastboot. boot-deploy stops
emitting the `devicetree` line, U-Boot's built-in (source-only) FDT
takes effect again.

## Why no PPS / 20 V

- PPS (Programmable Power Supply) needs `PDO_PPS_APDO` entries plus a
  TCPM-PPS hook driver. The mainline `qcom_pmic_typec` PD PHY supports
  PPS at hardware level but TCPM PPS policy needs more probing on this
  PMIC family.
- 20 V exceeds PM6150's SMB5 input rating (~12–13 V). Even adding 20 V
  to `sink-pdos` would just trip OVP and suspend USBIN.
