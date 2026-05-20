# pm6150-charger-mainline

**Fixes "battery drains while plugged in" on Qualcomm PM6150 phones running mainline Linux** (postmarketOS, `miatoll`, `sunfish`). Adds a working `STATUS=Charging` to a `qcom_qg` fuel gauge that defaults to `Unknown`, and writes the PMIC's SMB5 init sequence so the phone actually pulls real current from the USB input — not just the SDP-fallback 500 mA.

<p align="center">
  <img src="docs/img/charging-icon.png" width="320" alt="GNOME Power panel showing 74% charging, time to full 1h57m"/>
  <br/>
  <em>After install: direction, percentage, and time-to-full populate. Before: <code>battery-missing-symbolic</code>, status <code>Unknown</code>, battery losing charge while plugged.</em>
</p>

## Status

- ✅ Battery icon, percentage, time-to-full populate (UPower reports `state: charging`)
- ✅ Real VBUS draw ≈ 700–750 mA at 5 V (vs. 500 mA SDP trickle on stock mainline)
- ✅ Five-band software JEITA: cold ≤ 10 °C (25 % FCC), cool ≤ 15 °C (50 %), normal, warm ≥ 45 °C (50 %), hot ≥ 50 °C (charging off, USBIN stays live)
- ✅ OCV-corrected capacity from the OEM joyeuse battery curve — recovers qg's coulomb counter when it locks low after deep-discharge cycles
- ✅ Stable, monotonic-while-charging battery readings (Android-like). EMA smoothing (τ = 15 s default) over the corrected value plus a monotonicity floor that won't let the meter drop while charging or full. Low rail (≤ 15 %) bypasses smoothing so UPower's low/critical warnings fire on time. Panic switch (`shim_passthrough`) forwards raw qg for field debug.
- ✅ Termination at 100 % SoC, backed by SMB5 hardware ITERM
- ✅ Survives reboot via `modules-load.d` + `pm6150-chgr-late.service` (avoids the `qcom_qg`-probe race)
- ✅ Module unload restores PMIC defaults
- ✅ Charges from any USB-C source — Mac, laptop, PD-only wall adapter, power bank — via DT patch applied at boot through systemd-boot's `devicetree` directive. No bootloader rebuild needed. PD negotiates 5 / 9 / 12 V depending on charger. See [`docs/PD_NEGOTIATION_FIX.md`](docs/PD_NEGOTIATION_FIX.md).
- ❌ PD-negotiated 20 V — deliberately not enabled (PM6150's SMB5 input rated ~13 V)
- ❌ Hardware JEITA — deferred (needs IIO thermistor plumbing); software bands cover ≈ 99 % of users
- ❌ Upstreamable shape — current modules are OOT bus-walk; planned contribution path: Casey Connolly's `qcom_smbx`, see [`docs/UPSTREAM_HANDOFF.md`](docs/UPSTREAM_HANDOFF.md)

## What was broken on stock mainline

- No driver bound to PM6150's SMB5 peripherals (`chgr@1000`, `usb_chgpth@1300`, …). Bootloader leaves ICL at SDP-fallback ≈ 500 mA, below screen-on draw, so the battery drains while plugged in.
- `qcom_qg.c` is a pure fuel gauge — it returns `POWER_SUPPLY_STATUS_UNKNOWN`. UPower sees `joyeuse charging` as state=unknown and shows `battery-missing-symbolic`.

## What this fixes

| Component | What it does |
|---|---|
| `kernel/pm6150_chgr_minimal/` (v0.3) | Fires the SMB5 init sequence on every plug-in, sets a static 1.8 A ICL and 2 A FCC, terminates at 100 %. Five-band JEITA including a hot zone that toggles charging off while leaving USBIN powered. Hot-cell-plug race fixed via a zone-aware policy step under the apply lock. |
| `kernel/joyeuse_battery_shim/` (v0.3) | Synthesises a `battery` PSY with honest `STATUS` from typec role + current sign. OCV-based capacity correction recovers qg from stuck-low states (live OCV from `V_now + I·R_int`, mapped through the OEM joyeuse SoC-OCV-temperature curve, one-way + rate-limited + heavily gated). EMA capacity smoother + monotonicity clamp on top give Android-like stable readings under load. Six runtime-tunable params (`cap_smooth_*`, `cap_mono_*`, `cap_debug`, `shim_passthrough`). |
| `patches/0001-…qcom_qg-expose-SCOPE-Device.patch` | 4-line in-tree patch — moves the raw fuel gauge to peripheral scope so it stops being counted as a second system battery. |

## Install (precompiled — fastest)

> **Match your kernel exactly.** The precompiled `.ko` files in the release target `linux-postmarketos-qcom-sm7125 6.14.7-r0` (`uname -r` = `6.14.7-sm7125`). Anything else → vermagic mismatch → build from source instead.

Grab the three `.ko` files from [`releases/latest`](https://github.com/asidko/pm6150-charger-mainline/releases/latest):

```bash
KREL=$(uname -r)                        # must be 6.14.7-sm7125
sudo install -m644 joyeuse_battery_shim.ko   /lib/modules/$KREL/extra/
sudo install -m644 pm6150_chgr_minimal.ko    /lib/modules/$KREL/extra/
sudo install -m644 qcom_qg.ko.patched        /lib/modules/$KREL/kernel/drivers/power/supply/qcom_qg.ko
sudo depmod -a
sudo modprobe -r qcom_qg
sudo modprobe qcom_qg
sudo modprobe joyeuse_battery_shim
sudo modprobe pm6150_chgr_minimal

# persist across reboots
echo joyeuse_battery_shim | sudo tee /etc/modules-load.d/joyeuse-battery.conf
echo pm6150_chgr_minimal  | sudo tee /etc/modules-load.d/pm6150-charger.conf
echo 'options pm6150_chgr_minimal icl_ma=1800 fcc_ma=2000' \
    | sudo tee /etc/modprobe.d/pm6150-charger.conf

# systemd-modules-load races qcom_qg probe → load pm6150_chgr after the gauge is ready
sudo install -m644 systemd/pm6150-chgr-late.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable pm6150-chgr-late.service

# OPTIONAL — enable charging from any USB-C source (PD-only chargers, Mac, laptops)
# Pick the DTB matching your panel: tianma or huaxing — `cat /sys/firmware/devicetree/base/model`
sudo install -m644 sm7125-xiaomi-joyeuse-tianma-pd.dtb /boot/dtbs/qcom/

# Persistent DTB override via /etc/deviceinfo. boot-deploy regenerates
# /boot/loader/entries/pmos.conf on every mkinitfs/kernel/initramfs upgrade,
# so a hand-edited `devicetree` line WILL NOT persist — this is the supported
# pmOS path that survives all regenerations.
sudo cp /etc/deviceinfo /etc/deviceinfo.bak
echo 'deviceinfo_dtb="qcom/sm7125-xiaomi-joyeuse-tianma-pd"' | sudo tee -a /etc/deviceinfo
sudo mkinitfs        # boot-deploy emits `devicetree …-pd.dtb` into pmos.conf and copies the DTB to /boot/
sudo reboot
# Verify after reboot: `cat /sys/firmware/devicetree/base/soc@0/spmi@c440000/pmic@0/typec@1500/connector/power-role` → "dual"
```

Module load order matters: `qcom_qg` → `joyeuse_battery_shim` → `pm6150_chgr_minimal`. The `MODULE_SOFTDEP` only orders the module list, not probe completion — `pm6150_chgr_minimal` queries the gauge's PSY at insmod time, which races against `qcom_qg` registering it. The `pm6150-chgr-late.service` unit waits for `/sys/class/power_supply/qcom_qg` to appear, then modprobes — guaranteed-good ordering.

**Try it safely first.** Load `pm6150_chgr_minimal` with `enable_writes=0` to do a read-only register snapshot and confirm SPMI access before any writes:

```bash
sudo modprobe pm6150_chgr_minimal enable_writes=0
sudo dmesg | grep pm6150_chgr | tail -25     # see the full register state
sudo modprobe -r pm6150_chgr_minimal
sudo modprobe pm6150_chgr_minimal            # writes-enabled by default
```

For any other PM6150 device or kernel version → [`docs/REBUILD_AFTER_KERNEL_UPGRADE.md`](docs/REBUILD_AFTER_KERNEL_UPGRADE.md).

## Verify it worked

```bash
cat /sys/class/power_supply/battery/status         # Charging
cat /sys/class/power_supply/qcom_qg/current_now    # negative when charging (-700000ish µA)
cat /sys/class/power_supply/qcom_qg/scope          # Device
upower -i /org/freedesktop/UPower/devices/DisplayDevice | grep -E "state|icon|empty|full"
# state: charging
# time to full: 2.1 hours
# icon-name: 'battery-full-charging-symbolic'
sudo dmesg | grep "pm6150_chgr: SMB5 init"          # one line per plug-in
```

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| `modprobe: Exec format error` | Kernel version doesn't match the release. Rebuild from source, see REBUILD doc. |
| `modprobe: could not find module` | Forgot `depmod -a` after copying into `/lib/modules/…/extra/`. |
| Status flips Charging → Discharging despite cable in | Source is SDP-only or PD didn't negotiate. Even our 1.8 A ICL can't pull more than the source advertises. Try a known-good PD or BC1.2 charger. |
| UPower still shows `state: unknown` | The `qcom_qg.ko` you loaded isn't the patched one. Re-check `cat /sys/class/power_supply/qcom_qg/scope` — must return `Device`. |
| Current draw stuck near 500 mA | `USBIN_MODE_CHG` got cleared; check `sudo dmesg | grep "drift detected"` — drift recovery should re-apply within 5 s. |

## Module knobs

`pm6150_chgr_minimal` (v0.3):

```
icl_ma=1800              USB input current limit (50 mA steps)
fcc_ma=2000              battery fast-charge current target
term_capacity=100        suspend USBIN at this capacity (101 disables)
temp_hot_dc=500          enter JEITA hot zone at ≥ 50.0 °C; CHARGING_ENABLE off
                         in this zone, USBIN stays live (999 disables hot zone)
temp_warm_dc=450         enter JEITA warm zone (FCC reduced) at ≥ 45.0 °C
temp_cool_dc=150         enter JEITA cool zone at ≤ 15.0 °C
temp_cold_dc=100         enter JEITA cold zone at ≤ 10.0 °C
fcc_hot_pct=0            FCC scale in hot zone (% of fcc_ma; 0 = charging off)
fcc_warm_pct=50          FCC scale in warm zone
fcc_cool_pct=50          FCC scale in cool zone
fcc_cold_pct=25          FCC scale in cold zone
temp_zone_hyst_dc=20     hysteresis on JEITA zone exits (2.0 °C)
enable_writes=true       set 0 for read-only / snapshot-only mode
```

`joyeuse_battery_shim` (v0.2):

```
qg_current_sign=-1       multiplier on qcom_qg CURRENT_NOW (qg-raw → kernel)
ocv_correct_enabled=1    enable OCV-based capacity correction (0 disables)
ocv_i_quiet_ua=300000    OCV only trusted when |current| < this (default 300 mA)
ocv_disagree_pp=15       raw-vs-OCV gap that triggers correction (pp)
ocv_max_step_pp=3        max pp the corrected value advances per query
ocv_temp_min_dc=50       disable correction below this temp (5.0 °C)
ocv_temp_max_dc=500      disable correction above this temp (50.0 °C)
ocv_plug_holdoff_ms=30000 suppress correction this long after a plug edge
```

Tune live, e.g.: `echo 1500 | sudo tee /sys/module/pm6150_chgr_minimal/parameters/icl_ma`. Static module-param changes that affect the apply sequence require a module reload to take effect.

## Supported devices

Tested: **Xiaomi Redmi Note 9 Pro Global** (`joyeuse`, SM7125 + PM6150).
Expected to work, **unverified — PRs with dmesg welcome**:

- The rest of the `miatoll` family (Redmi Note 9S / Note 9 Pro / Note 9 Pro Max / Note 10 Lite / POCO M2 Pro)
- Google Pixel 4a (`sunfish`, SM7150 + PM6150) — the hardcoded TCPM PSY suffix in `joyeuse_battery_shim.c` may need adjusting.
- Other PM6150-class boards (Nothing Phone 1 carries PM6150L; needs base-offset tweaks).

## How it works

- [`docs/REGISTER_SEQUENCE.md`](docs/REGISTER_SEQUENCE.md) — the 9 register writes, addresses, bit semantics, ordering constraints. Includes the **`USBIN_MODE_CHG` bit-polarity trap** that nearly killed this project.
- [`docs/DESIGN_DECISIONS.md`](docs/DESIGN_DECISIONS.md) — paths tried, paths ruled out, what each senior reviewer caught. Read this before re-walking the "is `qcom_battmgr` the answer?" trail.
- [`docs/REBUILD_AFTER_KERNEL_UPGRADE.md`](docs/REBUILD_AFTER_KERNEL_UPGRADE.md) — kernel-bump rebuild procedure, including the `LOCALVERSION=` env trick.
- [`docs/PD_NEGOTIATION_FIX.md`](docs/PD_NEGOTIATION_FIX.md) — the DT-only patch that unlocks 9 V / 12 V PD; safe build / non-persistent test / rollback procedure.
- [`docs/UPSTREAM_HANDOFF.md`](docs/UPSTREAM_HANDOFF.md) — register map, IRQ list, DT findings packaged for a future `qcom_smbx` contribution.

## Related

- Upstream reference — Casey Connolly's `qcom_smbx` series (rename of `qcom_pmi8998_charger`) is the closest in-tree analogue and the template for an eventual upstream rewrite.
- Downstream reference — register sequence is lifted from `qpnp-smb5`'s `smblib_icl_override(SW_OVERRIDE_HC_MODE)` in [`MiCode/Xiaomi_Kernel_OpenSource@curtana-q-oss`](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/tree/curtana-q-oss/drivers/power/supply/qcom).
- Companion device-specific repo — [`asidko/redmi-note-9s-postmarketos`](https://github.com/asidko/redmi-note-9s-postmarketos) — `miatoll`-specific install / backup / restore notes for postmarketOS.

## License

GPL-2.0, matching the Linux kernel.
