# PD negotiation fix (5 V → 9 V / 12 V) — known blocker, design ready

This document captures the **complete design** for unlocking USB-PD 9 V / 12 V
negotiation on PM6150-based phones running mainline, but also records the
**hardware-bootloader blocker** that prevents the change from being applied
purely from running Linux. If you have the build environment to rebuild
U-Boot, you can finish the job. If you only have a running phone, the
default 5 V / 1.8 A BC1.2 path remains your best charging speed.

## Diagnosis (verified live)

The `pm6150_typec` connector child in
`arch/arm64/boot/dts/qcom/sm7125-xiaomi-common.dtsi` is declared as a
**source-only** USB-C connector:

```
connector {
    compatible = "usb-c-connector";
    power-role = "source";
    data-role  = "dual";
    self-powered;
    source-pdos = <PDO_FIXED(5000, 3000, ...)>;
};
```

No `sink-pdos`, no `op-sink-microwatt`, role is hard-source. TCPM has no
sink PDOs to respond with when a PD source sends `Source_Capabilities`,
so the contract never completes. Verified by IRQ counters on a running
device:

```
msg-rx             = 4504   (PD Source_Capabilities arriving)
msg-rx-discarded   = 13370  (every PD message discarded)
msg-tx             = 0      (sink never replies)
sig-tx             = 6      (six hard-resets — TCPM gives up)
```

## The DT patch

Four-line change to the connector node:

```
power-role = "dual";
try-power-role = "sink";
sink-pdos = <PDO_FIXED(5000, 3000, PDO_FIXED_DUAL_ROLE | PDO_FIXED_USB_COMM | PDO_FIXED_DATA_SWAP),
             PDO_FIXED(9000, 3000, 0),
             PDO_FIXED(12000, 3000, 0)>;
op-sink-microwatt = <15000000>;
```

15 V and 20 V are deliberately omitted — PM6150's SMB5 input is rated to
roughly 12–13 V; advertising 20 V would trip OVP and suspend USBIN.

Full patch: [`patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch`](../patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch)

## Why this can't be flipped from running Linux (the blocker)

On `xiaomi-miatoll` / `sm7125-mainline` postmarketOS, the bootflow is:

```
Qualcomm XBL/ABL → U-Boot (in `boot` partition) → systemd-boot (in `cache` partition, FAT32) → kernel
```

**U-Boot supplies the DTB to the kernel via the UEFI configuration table**.
The DTB is **embedded** in `u-boot-sm7125.img` itself (`CONFIG_OF_EMBED` /
`CONFIG_OF_SEPARATE` — DTB appended to the U-Boot binary at build time).
The `/boot/dtbs/qcom/*.dtb` files that the kernel package installs are
decorative — U-Boot never reads them.

In theory, systemd-boot's `devicetree FILE` directive can replace the
DTB-via-UEFI-config-table using `EFI_DT_FIXUP_PROTOCOL`. **In practice on
this U-Boot, it does not.** We verified across three test reboots with a
oneshot-armed second loader entry:

- `LoaderEntries` listed both `pmos.conf` and the test entry
- `LoaderEntryOneShot` was set to the test entry name (with and without `.conf`)
- After boot: `LoaderEntryOneShot` was consumed; `LoaderEntrySelected` was always `pmos.conf`
- Live DT unchanged (still `power-role = "source"`)

systemd-boot silently fell back to the default. This is a known
50/50-reliability area on freshly-mainlined Qualcomm boards. The DT
fixup protocol is advertised but not exercised the way systemd-boot
expects.

## The path that actually works: rebuild U-Boot

```bash
# In a pmbootstrap dev environment on a Linux host (or container)
pmbootstrap aportgen u-boot-qcom-sm7125
cd ~/.local/var/pmbootstrap/cache_git/aports/main/u-boot-qcom-sm7125
# add the connector-PD-sink patch to the APKBUILD source list, or apply manually
# rebuild
pmbootstrap build u-boot-qcom-sm7125 --strict
# Find the built image
ls ~/.local/var/pmbootstrap/chroot_buildroot_aarch64/home/pmos/packages/...
# u-boot-sm7125.img
```

Flash to the boot partition (NOT cache):

```bash
# Phone in fastboot
fastboot getvar product           # joyeuse / curtana
# Back up first!
fastboot flash boot u-boot-sm7125.img
fastboot reboot
```

**Recovery** if the new U-Boot fails to chain into systemd-boot:

```bash
# Phone in fastboot (Vol-Down + Power)
fastboot flash boot /path/to/original-u-boot-sm7125.img   # from asidko/redmi-note-9s-postmarketos release
fastboot reboot
```

## Verify after flashing

```bash
ssh redmi
TCPMP=/sys/class/power_supply/tcpm-source-psy-c440000.spmi:pmic@0:typec@1500
# Plug a PD-capable charger (laptop charger works)
cat $TCPMP/online                                    # expect 1
cat $TCPMP/voltage_max                               # expect 9000000 or 12000000 µV
cat $TCPMP/current_max                               # expect 3000000 µA

cat /sys/firmware/devicetree/base/soc@0/spmi@c440000/pmic@0/typec@1500/connector/power-role
# expect "dual" (was "source")
ls /sys/firmware/devicetree/base/soc@0/spmi@c440000/pmic@0/typec@1500/connector/sink-pdos
# expect file present
```

## What you get when this lands

- 9 V / 3 A = 27 W, or 12 V / 3 A = 36 W into the charger (vs. ≈ 9 W at 5 V / 1.8 A BC1.2)
- Charge time roughly cut in half
- BC1.2 fallback still works for non-PD chargers (the change is additive)

## Why no PPS / 20 V

- PPS (Programmable Power Supply) needs `PDO_PPS_APDO` entries plus a TCPM-PPS hook driver. The mainline `qcom_pmic_typec` PD PHY supports PPS at hardware level but TCPM PPS policy needs more probing on this PMIC family.
- 20 V exceeds PM6150's SMB5 input rating (~12–13 V). Even adding 20 V to `sink-pdos` would just trip OVP and suspend USBIN.

## Status of this work

This is one of the three remaining ❌ items in the [README](../README.md) Status section. The other two:

- ❌ Hardware JEITA — deferred (needs IIO thermistor plumbing). Software JEITA in `pm6150_chgr_minimal` v0.2 covers ~99 % of users.
- ❌ Upstreamable shape — see [`docs/UPSTREAM_HANDOFF.md`](UPSTREAM_HANDOFF.md).

If you take this on, please open a PR with your built `u-boot-sm7125.img`
and a dmesg snippet showing PD negotiation in action.
