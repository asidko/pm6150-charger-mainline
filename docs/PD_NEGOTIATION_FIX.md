# PD negotiation fix (5 V → 9 V / 12 V)

The default charging path delivered by the modules in this repo works
purely from BC1.2 detection: ~5 V at 1.8 A, ≈ 9 W to the battery. Many
phones with PD-capable chargers leave a lot of watts on the table that way.

This document explains why the upstream sm7125-mainline DT prevents PD
from ever completing a contract, gives the one-line patch that fixes it,
and walks through a safe build / boot / flash procedure that won't brick
the device if the patch is wrong.

## Diagnosis

The `pm6150_typec` connector child node in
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

There is **no `sink-pdos`**, **no `op-sink-microwatt`**, and the role is
hard-source. When a PD charger sends `Source_Capabilities`, TCPM has no
sink PDOs to respond with, so it never issues a `Request`. The PD state
machine eventually emits a hard-reset and gives up.

This is observable directly in `/proc/interrupts` on an affected device:

```
msg-rx             ↑ (PD Source_Capabilities arrive)
msg-rx-discarded   ↑ ↑ ↑   (TCPM discards every one)
msg-tx             = 0     (sink never replies)
sig-tx             ↑       (TCPM sends Hard_Reset, gives up)
```

And in sysfs:

```
/sys/class/power_supply/tcpm-source-psy-.../online        = 0
/sys/class/power_supply/tcpm-source-psy-.../voltage_max   = 0
/sys/class/power_supply/tcpm-source-psy-.../usb_type      = [C] PD PD_PPS
```

The hardware is fine. The pdphy driver is fine. The fix is purely in DT.

## The patch

[`patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch`](../patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch)

Changes the connector to dual-role with `try-power-role = "sink"`, adds
three `sink-pdos` (5 / 9 / 12 V at 3 A), an `op-sink-microwatt` of 15 W,
and trims the OTG source advertisement to a realistic 500 mA.

15 V and 20 V are **omitted on purpose** — PM6150's SMB5 input is rated
to roughly 13 V. Advertising 20 V would let TCPM accept VBUS that the
PMIC's OVP comparator would suspend.

## Build and flash — safe procedure

The procedure tests the patched DT **non-persistently first** via
`fastboot boot`. A simple reboot reverts to the working bundle. Only
after the test passes do you persist with `fastboot flash`.

### 1. Apply the patch

```sh
cd ~/linux       # your sm7125-mainline tree
git apply /path/to/pm6150-charger-mainline/patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch
```

### 2. Sanity-check the DT compiles

```sh
LOCALVERSION= make ARCH=arm64 dtbs 2>&1 | tee /tmp/dtbs.log
grep -iE "error|warning.*conflict" /tmp/dtbs.log    # must be empty
ls -la arch/arm64/boot/dts/qcom/sm7125-xiaomi-joyeuse*.dtb
```

A DTB compile failure means the patch was applied to the wrong tree
state — fix before continuing.

### 3. Back up the current working bundle

```sh
# On the phone (saves the kernel partition that currently boots fine)
sudo dd if=/dev/disk/by-partlabel/cache of=~/cache-backup-pre-pd.img bs=4M
ls -la ~/cache-backup-pre-pd.img       # ~256 MB expected
sha256sum ~/cache-backup-pre-pd.img > ~/cache-backup-pre-pd.img.sha256

# Pull to your PC
scp redmi:cache-backup-pre-pd.img .
scp redmi:cache-backup-pre-pd.img.sha256 .
```

This image is the recovery target if anything goes wrong:
`fastboot flash cache cache-backup-pre-pd.img` returns the phone to
exactly its present working state.

### 4. Build a new boot.img with the patched DTB

```sh
cd ~/pmaports      # or however your build tree is laid out
pmbootstrap build linux-postmarketos-qcom-sm7125 --strict
pmbootstrap install --no-fde --filesystem ext4   # regenerates xiaomi-miatoll-boot.img
ls -la ~/.local/var/pmbootstrap/chroot_native/home/pmos/rootfs/xiaomi-miatoll-boot.img
```

Pull this `xiaomi-miatoll-boot.img` to the PC that has `fastboot`.

### 5. Non-persistent test boot

Power the phone off, hold **Vol-Down + Power** to enter fastboot, plug USB.

```sh
fastboot devices                              # one line expected
fastboot getvar product                       # joyeuse / curtana
fastboot boot xiaomi-miatoll-boot.img         # NOT 'flash' — just 'boot'
```

The phone boots once from this image without persisting anything. If
the patched DT is broken (kernel panic / no display / no Type-C),
reboot the phone and it returns to the bundle in cache untouched.

### 6. Validate PD negotiation

Once booted, plug a **PD-capable charger** (any USB-PD laptop charger):

```sh
ssh redmi
TCPMP=/sys/class/power_supply/tcpm-source-psy-c440000.spmi:pmic@0:typec@1500
cat $TCPMP/online                                # expect: 1
cat $TCPMP/voltage_max                           # expect: 9000000 or 12000000 (µV)
cat $TCPMP/current_max                           # expect: 3000000 (µA)

grep -E "msg-tx|msg-rx" /proc/interrupts          # msg-tx should now be > 0
sudo dmesg | grep -iE "tcpm|pd contract"          # 'pd_set_charge_current ...'
```

If `online` is still 0 with a PD charger plugged, the patch did not take
effect. Inspect `/sys/firmware/devicetree/base/soc@0/spmi@c440000/pmic@0/typec@1500/connector/`
and confirm `sink-pdos` and `op-sink-microwatt` are present.

### 7. Persist (only after validation passes)

```sh
# Phone back in fastboot
fastboot flash cache xiaomi-miatoll-boot.img    # ~10 s
fastboot reboot
```

### 8. Recovery (if step 6 ever fails after a flash)

```sh
# Phone in fastboot, on PC
fastboot flash cache cache-backup-pre-pd.img    # rolls back to working bundle
fastboot reboot
```

## What this changes vs. doesn't

- ✅ With a PD charger: TCPM negotiates 9 V or 12 V depending on charger.
  Actual wattage delivered roughly doubles or triples vs. the 5 V/1.8 A
  BC1.2 path.
- ✅ With a non-PD charger (BC1.2 / SDP): zero change. The
  `pm6150_chgr_minimal` driver writes USBIN_ICL directly from BC1.2 APSD
  detection, independent of any PD outcome.
- ✅ OTG works (the connector is now dual-role, not sink-only). The
  trimmed `source-pdos` advertises 5 V / 500 mA — realistic for a phone
  battery-driven VBUS.
- ❌ No PPS (Programmable Power Supply) yet. Adding `PDO_PPS_APDO` would
  let TCPM negotiate 3.3–11 V continuously, but mainline tcpm-pps needs
  more probing on this PMIC family.
- ❌ No 15 V / 20 V — deliberately excluded; SMB5 input rating is ~13 V.

## Future work

If someone wants 20 V from a 65 W+ laptop charger, the path is:

1. Verify PM6150 SMB5's actual OVP threshold from PM6150 reference
   schematic (downstream `qpnp-smb5.c` calls it `USBIN_HIGH_V_THRESHOLD`).
2. If OVP is set to 13 V hardware-side, add `PDO_FIXED(20000, ...)` and
   document that input voltage will trip OVP and suspend USBIN
   (defeating the purpose).
3. Better: design a PD-rev3 PPS hook that asks for a fixed 9 V even when
   the charger advertises 20 V — caps voltage but uses the full current
   capability of the charger.

This is beyond the scope of this repo.
