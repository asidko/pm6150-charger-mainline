# Rebuilding after a kernel upgrade

A kernel-package bump (e.g. `linux-postmarketos-qcom-sm7125` 6.14.x →
6.15.y) invalidates all three `.ko` files (vermagic mismatch) AND overwrites
the patched `qcom_qg` in `/lib/modules/$(uname -r)/kernel/`.

This procedure rebuilds everything against the new kernel source tree.

## Prerequisites

- `~/linux/` clone of `sm7125-mainline/linux` (or whichever kernel source
  tree matches your running kernel)
- `apk add git build-base bison flex elfutils-dev openssl-dev linux-headers`
  (or the equivalent on your distro)
- `CONFIG_IKCONFIG_PROC=y` in the running kernel (so `/proc/config.gz`
  exists). All sm7125-mainline builds enable this. If absent, copy
  `/boot/config-$(uname -r)` instead.

## Steps

```bash
cd ~/linux
git fetch origin
git checkout linux-<new-version>                # whatever branch matches the new kernel
git reset --hard origin/linux-<new-version>     # actually update local branch

# re-apply the qcom_qg SCOPE=Device patch (kept in this repo)
git apply /path/to/pm6150-charger-mainline/patches/0001-power-supply-qcom_qg-expose-SCOPE-Device.patch

# config + prepare
zcat /proc/config.gz > .config
LOCALVERSION= make ARCH=arm64 olddefconfig
LOCALVERSION= make ARCH=arm64 -j$(nproc) modules_prepare

# rebuild patched qcom_qg
LOCALVERSION= KBUILD_MODPOST_WARN=1 make ARCH=arm64 drivers/power/supply/qcom_qg.ko
sudo install -m644 drivers/power/supply/qcom_qg.ko \
    /lib/modules/$(uname -r)/kernel/drivers/power/supply/qcom_qg.ko

# rebuild OOT modules
cd /path/to/pm6150-charger-mainline/kernel/joyeuse_battery_shim
make clean
LOCALVERSION= KBUILD_MODPOST_WARN=1 make
sudo install -D -m644 joyeuse_battery_shim.ko /lib/modules/$(uname -r)/extra/joyeuse_battery_shim.ko

cd ../pm6150_chgr_minimal
make clean
LOCALVERSION= KBUILD_MODPOST_WARN=1 make
sudo install -D -m644 pm6150_chgr_minimal.ko /lib/modules/$(uname -r)/extra/pm6150_chgr_minimal.ko

sudo depmod -a
sudo modprobe -r pm6150_chgr_minimal joyeuse_battery_shim qcom_qg
sudo modprobe qcom_qg joyeuse_battery_shim pm6150_chgr_minimal
```

## Critical: `LOCALVERSION=`

You **must** pass `LOCALVERSION=` (empty value, exported in the env) to
every kernel-tree `make` invocation. Without it, `scripts/setlocalversion`
appends `+` to `UTS_RELEASE` when the working tree has any uncommitted
diff. Modules built with the trailing `+` won't load:

```
modprobe: ERROR: could not insert 'qcom_qg': Exec format error
```

Setting `LOCALVERSION=` (even to empty string) tells `setlocalversion`
to skip the suffix entirely. `CONFIG_LOCALVERSION_AUTO=n` is necessary
but not sufficient on its own — the `--short` path still echoes `+` for
non-tagged HEAD.

## Critical: `KBUILD_MODPOST_WARN=1`

OOT module builds against `modules_prepare`-only tree (no full kernel
build) lack `Module.symvers`, so `modpost` can't verify the exported
symbols our modules reference. Without this flag, modpost errors out:

```
ERROR: modpost: "power_supply_get_by_name" [...] undefined!
```

With `KBUILD_MODPOST_WARN=1`, these are downgraded to warnings; the .ko
links cleanly; symbols resolve at insmod time from the running kernel.

## DTB / PD-fix persistence across kernel upgrades

If you also installed the PD-fix DTB (see [`PD_NEGOTIATION_FIX.md`](PD_NEGOTIATION_FIX.md)),
remember that `/etc/deviceinfo` is the durable selector. As long as the
`deviceinfo_dtb` line points at a file that still exists under
`/boot/dtbs/qcom/`, `boot-deploy` will keep emitting the `devicetree`
directive into `pmos.conf` on every regeneration. If you rebuild a new
PD-fix DTB against the new kernel and write it under the same filename
(`sm7125-xiaomi-joyeuse-tianma-pd.dtb` / `…-huaxing-pd.dtb`), nothing
else needs to change. If you rename it, update `/etc/deviceinfo` and
run `sudo mkinitfs` to re-emit the entry.
