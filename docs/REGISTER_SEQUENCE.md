# PM6150 SMB5 charger init sequence

This is the load-bearing knowledge: the exact 9 register writes that move
the PMIC from SDP-fallback trickle (~500 mA) to a stable user-configured
input current limit. Lifted from downstream Xiaomi 4.14 `qpnp-smb5`'s
`smblib_icl_override(SW_OVERRIDE_HC_MODE)` code path
(`drivers/power/supply/qcom/smb-lib.c` in
`MiCode/Xiaomi_Kernel_OpenSource@curtana-q-oss`).

## Address layout

PM6150 SMB5 peripherals on SPMI slave 0 of the main spmi-arb controller:

| Peripheral | Base | Notes |
|---|---|---|
| `chgr` | 0x1000 | charge control, enable bit, fast-charge current |
| `bat_if` | 0x1200 | battery interface, present detect |
| `usb_chgpth` | 0x1300 | USB input path: ICL, AICL, plug detect, IRQs |
| `misc` | 0x1600 | bandgap refs, AICL command |
| `mbg` | 0x1700 | main bandgap |

## The 9 writes (order matters)

| # | Address | Register | Value | Meaning |
|---|---|---|---|---|
| 1 | 0x1680 | `MISC_AICL_CMD` | clear BIT(0)\|BIT(1) | cancel any pending AICL run/restart |
| 2 | 0x1380 | `USBIN_AICL_OPTIONS_CFG` | 0x00 | disable hardware AICL + suspend-on-collapse |
| 3 | 0x1370 | `USBIN_CURRENT_LIMIT_CFG` | `icl_ma / 50` | static ICL (50 mA steps; 0x24 = 1800 mA) |
| 4 | 0x1061 | `FAST_CHARGE_CURRENT_CFG` | `fcc_ma / 50` | battery-side target (0x28 = 2000 mA) |
| 5 | 0x1366 | `USBIN_ICL_OPTIONS` | set BIT(0), clear BIT(1) | `USBIN_MODE_CHG=1` (high-current), `USB51_MODE=0` |
| 6 | 0x1342 | `CMD_ICL_OVERRIDE` | set BIT(0) | software ICL beats APSD-detected value |
| 7 | 0x1365 | `USBIN_LOAD_CFG` | set BIT(4) | `ICL_OVERRIDE_AFTER_APSD` — survives APSD reruns |
| 8 | 0x1340 | `USBIN_CMD_IL` | clear BIT(0) | unsuspend USBIN (`USBIN_SUSPEND=0`) |
| 9 | 0x1042 | `CHARGING_ENABLE_CMD` | set BIT(0) | master enable bit |

**Order constraints**:
- (2) must precede (3): if AICL is still active, it overrides our static ICL.
- (6, 7) must precede (8): without ICL_OVERRIDE the PMIC defaults to
  APSD-detected current the moment USBIN comes out of suspend.

## The bit that almost killed this work

`USBIN_ICL_OPTIONS_REG` (0x1366) has both `USBIN_MODE_CHG` and
`USB51_MODE` packed into the low two bits:

```
BIT(0) = USBIN_MODE_CHG    — 0 = SDP-current mode, 1 = high-current charger mode
BIT(1) = USB51_MODE        — 0 = USB-100 mA, 1 = USB-500 mA (SDP sub-mode)
BIT(2) = CFG_USB3P0_SEL    — USB 3.0 detection select
```

The reviewer trail records that early drafts cleared BIT(0) thinking it
was USB51_MODE. With BIT(0) cleared, the PMIC stays in SDP-current mode
and silently ignores the ICL we just programmed. Symptom: registers all
read back correctly, charging state machine reports `FAST_CHARGE`, but
actual VBUS current never exceeds ~500 mA. Fix: **set BIT(0)** (high-current
charger mode), **clear BIT(1)** (don't artificially limit to 500 mA).

If you only remember one thing from this document: bit polarity of 0x1366.

## Status registers worth reading for debugging

| Address | Register | Bits of interest |
|---|---|---|
| 0x1006 | `BATTERY_CHARGER_STATUS_1` | bits 0-2: state machine (3 = FAST_CHARGE, 4 = TAPER, 5 = TERM, 6 = PAUSE, 7 = DISABLE) |
| 0x100B | `BATTERY_CHARGER_STATUS_5` | bit 7 VALID_INPUT_POWER_SOURCE, bit 6 DISABLE_CHARGING, bit 4 CHARGING_ENABLE |
| 0x100E | `BATTERY_CHARGER_STATUS_8` | misc charger flags |
| 0x1308 | `APSD_RESULT_STATUS` | bit 0 SDP, bit 3 DCP, bit 4 FLOAT |
| 0x1310 | `USBIN_INT_RT_STS` | bit 4 PLUGIN, bit 3 OV, bit 2 UV, bit 0 COLLAPSE |
| 0x1306 | `USBIN_INPUT_STATUS` | input voltage range indicator |
| 0x130E | `TYPE_C_STATUS_4` | bit 0 CC_ATTACHED, bit 1 CC_ORIENTATION |

`pm6150_chgr_minimal` loaded with `enable_writes=0` does a read-only
snapshot of all these, printed to dmesg, with no register changes.

## Registers to NOT touch (without prerequisites)

From downstream `qpnp-smb5.{c,h}`, these touch hardware that needs IIO
channels / thermal zones / ADSP coordination we don't have plumbed yet:

| Address | Register | Why dangerous |
|---|---|---|
| 0x1090 | `JEITA_EN_CFG` | hardware JEITA bound to BATT_THERM ADC; misconfig hard-suspends charging or allows hot-charge |
| 0x10A2 | `CHGR_FAST_CHARGE_SAFETY_TIMER_CFG` | wrong value silently terminates a charge mid-cycle |
| 0x1070 | `CHGR_FLOAT_VOLTAGE_CFG` | over-voltage = thermal event |
| 0x1340 (bits beyond 0) | `USBIN_CMD_IL` | bits other than SUSPEND have OTG/boost meanings; wrong write may blow VBUS in source mode |
| 0x1140-range | `DCDC_OTG_*` | OTG/boost; wrong write blows VBUS on TCPM source role |
| 0x135B | `HVDCP_PULSE_COUNT_MAX` | QC2/QC3 voltage negotiation; mainline has no policy to drive this |
| 0x1643 | `BARK_BITE_WDOG_PET` | watchdog; if armed and not petted, periodic reboot |
| 0x1651 | `WD_CFG` | same family |
| 0x1670 | `MISC_THERMREG_SRC_CFG` | die/skin/connector thermal mitigation; needs PMIC TADC drivers |

The current minimal driver only touches 0x1042, 0x1061, 0x1340 BIT(0),
0x1342, 0x1365 BIT(4), 0x1366 BIT(0,1), 0x1370, 0x1380, 0x1680. Everything
else is read-only.

## Why no PD-negotiated higher voltage yet

The mainline `qcom_pmic_typec.c` TCPM driver on this PMIC family handles
CC-line role detection but doesn't implement a complete PD policy state
machine. Plug a 60 W PD charger in and the port advertises PD/PD_PPS but
never finishes negotiating a power contract — `tcpm-source-psy-…/voltage_max`
and `current_max` stay at 0. Without a PD contract, VBUS is whatever the
source falls back to without negotiation — for a "60 W PD charger" usually
plain 5 V at whatever BC1.2 advertised (DCP = 1.5 A capability).

This is why our 1.8 A ICL gives ~700 mA actual current (system draw eats
into the available headroom). Fixing PD is a separate workstream tracked
as a separate workstream.
