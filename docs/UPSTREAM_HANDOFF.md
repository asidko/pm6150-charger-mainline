# Upstream handoff — PM6150 SMB5 for `qcom_smbx`

This document packages everything someone extending Casey Connolly's
[`qcom_smbx`](https://lore.kernel.org/linux-arm-msm/?q=qcom_smbx) (formerly
`qcom_pmi8998_charger`) needs to add PM6150 / miatoll / sunfish support.

The OOT modules in this repository are deliberately *not* shaped for
upstream. They walk the SPMI bus from a sibling `power_supply` rather
than binding via a real DT compatible, and they synthesise a battery
PSY in-kernel — neither pattern is acceptable in `drivers/power/supply/`.
The right shape is a `platform_driver` per peripheral, bound to a
`qcom,pm6150-charger` compatible, with battery aggregation done in
userspace (UPower) or `qcom_battmgr`. That work is best done by a
maintainer who already owns `qcom_smbx` — this document hands them
everything I learned reverse-engineering the hardware.

## Hardware layout

**SoC**: SM7125 (sdmmagpie). **PMIC**: PM6150 on SPMI slave 0 of the
main `spmi-arb` controller (`c440000.spmi`). The same family/binding
likely applies to PM6150L (sunfish, Pixel 4a) with different peripheral
base offsets — needs verification.

Sub-peripherals (all addresses are SPMI offsets within slave 0):

| Peripheral | Base | Function |
|---|---|---|
| `chgr` | 0x1000 | charge control, fast-charge current, charging-enable |
| `bat_if` | 0x1200 | battery interface, present detect, JEITA src |
| `usb_chgpth` | 0x1300 | USB input path: ICL, AICL, plug detect, IRQs |
| `dcdc` | 0x1100 | OTG / boost converter |
| `misc` | 0x1600 | bandgap refs, AICL command, thermal mitigation |
| `mbg` | 0x1700 | main bandgap |
| `typec` | 0x1500 | Type-C CC / orientation / VBUS sense (already in tree) |
| `pdphy` | 0x1700 | PD PHY: TX, RX, hard reset (already in tree, sharing the `typec` node) |

The `typec` + `pdphy` peripherals are already bound by `drivers/usb/typec/tcpm/qcom/qcom_pmic_typec.c`. **`chgr`, `bat_if`, `usb_chgpth`, `dcdc`, `misc`** are the new surface area for a `qcom_smbx`-style driver.

## Register subset that matters

The 9 writes needed to lift ICL out of the BC1.2 fallback are in
[`REGISTER_SEQUENCE.md`](REGISTER_SEQUENCE.md). They are direct lifts
from downstream `qpnp-smb5`'s `smblib_icl_override(SW_OVERRIDE_HC_MODE)`
path in `MiCode/Xiaomi_Kernel_OpenSource@curtana-q-oss`. Re-summarised:

1. `MISC_AICL_CMD` (0x1680) — clear pending AICL run/restart
2. `USBIN_AICL_OPTIONS_CFG` (0x1380) — disable hardware AICL
3. `USBIN_CURRENT_LIMIT_CFG` (0x1370) — static ICL in 50 mA steps
4. `FAST_CHARGE_CURRENT_CFG` (0x1061) — FCC target in 50 mA steps
5. `USBIN_ICL_OPTIONS` (0x1366) — **set BIT(0)** USBIN_MODE_CHG, clear BIT(1) USB51_MODE
6. `CMD_ICL_OVERRIDE` (0x1342) — set BIT(0) so SW ICL beats APSD
7. `USBIN_LOAD_CFG` (0x1365) — set BIT(4) ICL_OVERRIDE_AFTER_APSD
8. `USBIN_CMD_IL` (0x1340) — clear BIT(0) USBIN_SUSPEND
9. `CHARGING_ENABLE_CMD` (0x1042) — set BIT(0)

**The bit-polarity trap**: `USBIN_ICL_OPTIONS` (0x1366) bit 0 must be **set** for high-current mode. Clearing it locks the input at SDP-current mode despite the configured ICL. Downstream defines this as `USBIN_MODE_CHG` and the bit's polarity is non-obvious from the name alone.

Read-only status / debug registers worth wiring into a sysfs node are also tabled in `REGISTER_SEQUENCE.md`.

## Interrupts

From `/proc/interrupts` on a running miatoll board:

| Peripheral | IRQ name | Purpose |
|---|---|---|
| `chgr` | `chg-error`, `chg-state-change`, `step-chg-state-change`, `step-chg-soc-update-fail`, `step-chg-soc-update-request` | charge state machine signals |
| `bat_if` | `bat-temp`, `bat-ocp`, `bat-ov`, `bat-low`, `bat-therm-or-id-missing`, `bat-terminal-missing` | battery side faults |
| `usb_chgpth` | `usbin-collapse`, `usbin-lt-3p6v`, `usbin-uv`, `usbin-ov`, `usbin-plugin`, `usbin-revi`, `usbin-src-change`, `usbin-icl-change` | USB input path faults / events |
| `dcdc` | `otg-fail`, `otg-oc-disable-sw`, `aicl-fail`, `aicl-done`, `high-duty-cycle`, `input-current-limiting`, `concurrent-mode-disable`, `switcher-power-ok` | OTG / DC-DC events |
| `misc` | `wdog-bark`, `wdog-snarl`, `temp-alarm`, `imp-trigger`, `all-chnl-conv-done` | charger watchdog + die thermal |

`usbin-plugin` (`usb_chgpth + 0x10`, RT status bit 4) is the one
the OOT module currently polls via regmap. For a real driver, hook
it via `platform_get_irq_byname` + `request_threaded_irq`.

## Registers to NOT touch without ADC plumbing

| Address | Register | Why it's a trap |
|---|---|---|
| 0x1090 | `JEITA_EN_CFG` | hardware JEITA wants a valid BATT_THERM IIO channel; with no consumer, JEITA hard-suspend can latch |
| 0x10A2 | `CHGR_FAST_CHARGE_SAFETY_TIMER_CFG` | wrong value silently terminates a charge mid-cycle |
| 0x1070 | `CHGR_FLOAT_VOLTAGE_CFG` | over-voltage threshold; wrong write = thermal event |
| 0x1340 (bits > 0) | `USBIN_CMD_IL` | bits other than SUSPEND have OTG/boost meanings |
| 0x1140-range | `DCDC_OTG_*` | wrong write blows VBUS on TCPM source role |
| 0x135B | `HVDCP_PULSE_COUNT_MAX` | QC2/QC3 voltage negotiation; needs policy plumbing |
| 0x1643 | `BARK_BITE_WDOG_PET` | watchdog; if armed without pet timer = periodic reboot |
| 0x1651 | `WD_CFG` | watchdog config |
| 0x1670 | `MISC_THERMREG_SRC_CFG` | die/skin/connector thermal mitigation; needs PMIC TADC drivers |

## DT-side findings

### 1. Connector node is misconfigured for PD sink

`arch/arm64/boot/dts/qcom/sm7125-xiaomi-common.dtsi` declares the
connector as `power-role = "source"` with `source-pdos` only. PD never
negotiates a contract because TCPM has no sink PDOs to respond with.

Fix (full procedure + the patch in [`docs/PD_NEGOTIATION_FIX.md`](PD_NEGOTIATION_FIX.md) and [`patches/0002-...`](../patches/0002-arm64-dts-qcom-sm7125-xiaomi-joyeuse-fix-typec-connector-pd-sink.patch)):

```
power-role = "dual";
try-power-role = "sink";
sink-pdos = <PDO_FIXED(5000, 3000, ...),
             PDO_FIXED(9000, 3000, 0),
             PDO_FIXED(12000, 3000, 0)>;
op-sink-microwatt = <15000000>;
```

15 V / 20 V deliberately omitted — PM6150 SMB5 input rating is ~13 V.

### 2. ADC has BATT_THERM but no charger consumes it

`pm6150.dtsi` declares `bat_therm@4a` under `pm6150_adc` (verified live
on a running board). What's missing is a charger driver node that asks
for it via `io-channels`. The minimal config a future driver wants:

```
&pm6150_charger {
    compatible = "qcom,pm6150-charger";
    reg = <0x1000>, <0x1200>, <0x1300>, <0x1600>;
    reg-names = "chgr", "bat_if", "usb_chgpth", "misc";
    interrupts-extended = <&spmi_bus 0x0 0x13 0x0 IRQ_TYPE_EDGE_RISING>,
                          /* ...more, see "Interrupts" above... */;
    interrupt-names = "chg-state-change", "usbin-plugin",
                      "bat-temp", "wdog-bark", /* ... */;
    io-channels = <&pm6150_adc ADC5_USB_IN_V_16>,
                  <&pm6150_adc ADC5_USB_IN_I>,
                  <&pm6150_adc ADC5_BAT_THERM_100K_PU>;
    io-channel-names = "usbin_v", "usbin_i", "batt-therm";
    monitored-battery = <&battery>;
};
```

### 3. SMB5 input rating vs PD voltages

Downstream `qpnp-smb5.c` sets `USBIN_HIGH_V_THRESHOLD` around 12–13 V on
PM6150 boards. 15 V and 20 V PD profiles will trip OVP and suspend
USBIN. Any future PPS work needs to clamp the request to 12 V even when
the source advertises 20 V.

## Sink-PDO / OVP coexistence note

A clean `qcom_smbx`-on-PM6150 should NOT touch `USBIN_HIGH_V_THRESHOLD` at probe; the bootloader/downstream default of ~12 V is correct for this PMIC. But the TCPM `sink-pdos` MUST not advertise above 12 V regardless of what the charger is rated for. Coordinate via DT.

## Reference traces from a live board

### Boot-time IRQ register

```
$ cat /proc/interrupts | grep -E "usbin-|chg-|bat-|sig-|msg-|attach"
... (full list in this repo's HW notes; collect with the script below)
```

Collect script:
```bash
ssh redmi 'grep -iE "usbin|chgr|bat-|otg|sig-|msg-|attach|aicl|wdog|thermreg" /proc/interrupts'
```

### Working SMB5 init register snapshot (post-plug)

```
USBIN_INT_RT_STS  (0x1310) = 0x10    PLUGIN_RT_STS set
USBIN_CMD_IL      (0x1340) = 0x00    USBIN_SUSPEND cleared
CMD_ICL_OVERRIDE  (0x1342) = 0x01    SW override active
USBIN_LOAD_CFG    (0x1365) = 0xb0    ICL_OVERRIDE_AFTER_APSD set
USBIN_ICL_OPTIONS (0x1366) = 0x01    USBIN_MODE_CHG set, USB51_MODE cleared
USBIN_CURRENT_LIM (0x1370) = 0x24    1800 mA
USBIN_AICL_OPTS   (0x1380) = 0x00    hardware AICL disabled
CHARGING_EN_CMD   (0x1042) = 0x01    master enable
FAST_CHRG_CUR_CFG (0x1061) = 0x28    FCC 2000 mA
BAT_CHG_STATUS_1  (0x1006) = 0x47    state-machine = FAST_CHARGE (bit 2:0 = 3 + termination bit)
BAT_CHG_STATUS_5  (0x100B) = 0x80    VALID_INPUT_POWER_SOURCE
```

### Failing PD trace (lifetime IRQ counters)

```
sig-tx               = 6
sig-rx               = 4504
msg-tx               = 0
msg-rx               = 4504
msg-tx-failed        = 0
msg-tx-discarded     = 0
msg-rx-discarded     = 13370
attach-detach        = 9016
```

Every PD message arriving, every one discarded, zero replies, six
hard-resets. Caused by the connector-DT misconfiguration in #1 above.

## Recommended split for upstream

Casey Connolly's existing `qcom_smbx` is the right shape:

- one `platform_driver`, bound to a per-peripheral compatible string
- regmap from `dev_get_regmap(dev->parent, NULL)` — don't init SPMI again
- `power_supply_register()` per logical role (usb, battery, charger)
- IRQs via `platform_get_irq_byname_optional` + `devm_request_threaded_irq`
- IIO consumer for BATT_THERM, USBIN_V, USBIN_I via `devm_iio_channel_get`
- `monitored-battery` phandle to a battery node — TCPM/sink-PDO ranges and JEITA thresholds come from the battery
- battery PSY aggregation lives in **userspace** (UPower); no synthetic in-kernel battery

The DT bindings file should live at
`Documentation/devicetree/bindings/power/supply/qcom,pm6150-charger.yaml`.

## Why I'm handing this off rather than doing it

- Prior attempts (sdm670/sm6125 boards) stalled at v2 on
  `linux-arm-msm` 2023–2024 — no PM6150-class charger series has landed.
- Realistic scope: 1500–2500 LOC across driver + bindings + DT patch,
  6–10 review rounds, 4–8 months wall-clock for a first-time submitter.
- Casey already owns `qcom_smbx`, has maintainer trust, hardware access,
  and is generalising the driver for the SMB5 family.

Best-case path: a contributor takes this document, the register map, and
the OOT module source as inputs and produces an incremental patch
against Casey's tree extending `qcom_smbx` to PM6150. That contribution
is much more likely to land than a parallel from-scratch series.

## How to contact

If you're working on this, the maintainers and review surface are:

- Casey Connolly — `qcom_smbx` author
- Bjorn Andersson — Qualcomm SoC maintainer
- Sebastian Reichel — `power: supply:` subsystem maintainer
- Dmitry Baryshkov — frequent reviewer on PM6150 / PMI8998 charger series
- `linux-arm-msm@vger.kernel.org`, `linux-pm@vger.kernel.org`

The author of this repo (alex / joyeuse mainline) is happy to test
patches and provide register / IRQ snapshots from a live joyeuse board.
