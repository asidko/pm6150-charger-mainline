# Reviewer trail — what each consult caught

The first attempt at "fix joyeuse charging on mainline" went down the wrong
path three times. Each was caught by a different senior reviewer. Recording
the trail so future contributors don't redo the same dead-ends.

## Round 1 — diagnosis

**Initial hypothesis (wrong)**: "Phosh handles the battery icon correctly,
GNOME doesn't. Let's port modules/patches from Phosh."

**Senior Android hardware engineer caught**:
- Phosh is purely userspace. It uses the same UPower as GNOME. Different DE
  ≠ different driver tree. Whoever remembers Phosh working on joyeuse was
  on the downstream Xiaomi 4.14 kernel with `qpnp-smb5` + `qpnp-qg`, not
  on a mainline-kernel Phosh image.
- PM7250B (the candidate companion charger IC) doesn't exist on joyeuse —
  only PM6150 + PM6150L on the SPMI bus. PM7250B is the Fairphone 4 part.
- Pixel 4a (sunfish) is SM7150 + PM6150, not SM7125. Wrong SoC for direct
  comparison, but a sibling for PM6150 charger work.

**Senior ROM / pmaports porting engineer caught**:
- `qcom_battmgr` over `pmic_glink` is **not** the path for PM6150 on SM7125.
  `qcom_battmgr`'s compatible table covers SC8280XP / SM8350 / SM8550 /
  X1E80100 / glymur / kaanapali — nothing SM7125-class.
- Even if you forced the match, `qcom_battmgr` depends on a
  `tms/servreg → msm/adsp/charger_pd` PD service exposed by the ADSP
  firmware. The miatoll ADSP firmware doesn't expose one (Xiaomi's stock
  Android ran charging on AP via `qpnp-smb5`, not on ADSP).
- `UPOWER_IGNORE` env via udev rule does not exist in mainline UPower
  ≥ 1.90. Confirmed by reading up-device-supply.c and up-backend.c.
- A purely userspace shim is impossible — UPower scans
  `/sys/class/power_supply` only, and userspace cannot inject a PSY there.

Result: dropped the Phosh / battmgr / userspace branches. Settled on
"port downstream `qpnp-smb5` to mainline" as the only viable path.

## Round 2 — driver design

**Senior Linux PSY driver engineer reviewed the C source of the
`joyeuse_battery_shim` (the UI-fix module) and caught**:
- `PSY_EVENT_PROP_ADDED` doesn't exist in 6.14. Only `PSY_EVENT_PROP_CHANGED`.
- Current-sign polarity needs empirical confirmation — qcom_qg's mainline
  driver returns the raw ADC value with no inversion; the actual sign
  convention is hardware-dependent.
- Race window between `power_supply_register` and notifier registration —
  the notifier can fire on its own PSY before the global pointer is set.
  Fixed with a publish mutex.
- `UPOWER_IGNORE` env doesn't work in 1.91; confirmed by source.

**Senior Linux kernel driver engineer reviewed the planned `pm6150_chgr`
driver design and recommended**:
- One driver bound to `qcom,pm6150-charger` (singular), not N drivers per
  SMB peripheral. Match the upstream `qcom_smbx.c` (formerly
  `qcom_pmi8998_charger.c`) pattern.
- Reach sibling peripherals via the parent SPMI MFD's shared regmap:
  `chip->regmap = dev_get_regmap(pdev->dev.parent, NULL)`.
- DT-overlay vs source-patch: source-patch the in-tree DTSI; live DT
  overlay on pmOS-joyeuse is toolchain-fragile.

## Round 3 — registers

**Senior Qualcomm BSP porter** delivered the load-bearing knowledge: the
exact 9-register sequence from downstream `smblib_icl_override`'s
`SW_OVERRIDE_HC_MODE` path. See `docs/REGISTER_SEQUENCE.md`.

Their key technical finding:
- `ICL_OVERRIDE` alone is not enough. The PMIC's APSD reruns will re-take
  the ICL unless `ICL_OVERRIDE_AFTER_APSD` (BIT(4) of `USBIN_LOAD_CFG`)
  is also set.
- AICL hardware re-runs need to be disabled (write 0x00 to
  `USBIN_AICL_OPTIONS_CFG`) BEFORE writing the static ICL, or the AICL
  state machine throttles the ICL back to whatever the cable can supply
  without dipping VBUS below the collapse threshold.
- TCPM-supplied PD-negotiated ICL is unavailable on PM6150 in mainline
  (PD never completes). The clean way for v0 is to drive ICL statically
  from a module param + sysfs, ignoring TCPM entirely. PD hookup is
  future work once `qcom_pmic_typec.c` gets a real PD policy.

## Round 4 — final memo audit

**Linux kernel + porting reviewer audited the user-facing memo** and caught:
- Race in `try_publish()` was claimed fixed in the reviewer trail but the
  code still had a TOCTOU window — fixed with `publish_lock` mutex.
- The rebuild procedure used `git fetch + git checkout` without updating
  the local branch — added `git reset --hard origin/<branch>`.
- `zcat /proc/config.gz` requires `CONFIG_IKCONFIG_PROC=y`; documented.
- The "PM6150 charges regardless of Linux" claim overstated — corrected
  to "SBL-programmed defaults at SDP fallback".
- UPower "voting" aggregation language was wrong — corrected to reflect
  actual UPower 1.91 display-device picking behavior.

## Round 5 — live diagnosis

This one wasn't reviewer-caught, just discovered during live bring-up.
The first build of `pm6150_chgr_minimal` cleared `USBIN_MODE_CHG` thinking
it was `USB51_MODE`. Registers read back as expected, charger state machine
said `FAST_CHARGE`, but VBUS current never exceeded SDP. Fix was a 1-line
bit-polarity correction in step (5) of the SMB5 init sequence. The bit
layout of `USBIN_ICL_OPTIONS_REG` (0x1366) is documented in
`docs/REGISTER_SEQUENCE.md` so this trap doesn't recur.

## Summary of dead-ends ruled out (with citations)

| Path tried | Ruled out by | Why |
|---|---|---|
| Phosh module port | Android HW + ROM porter | Phosh is userspace; same UPower as GNOME |
| `qcom_battmgr` + `pmic_glink` | ROM porter | No match table entry for SM7125 + no ADSP charger_pd |
| `UPOWER_IGNORE` udev rule | PSY driver engineer + live test | UPower 1.91 doesn't read that env |
| Userspace daemon synthesizing PSY | ROM porter | UPower scans sysfs only |
| Sunfish (Pixel 4a) reference | Android HW | SM7150, not SM7125 |
| `qpnp-smb5` only via override (no AICL-off) | Live test | AICL throttles back; need step 2 of sequence |
| `USB51_MODE = BIT(0)` of 0x1366 | Live test | actually BIT(1); BIT(0) is `USBIN_MODE_CHG` |
