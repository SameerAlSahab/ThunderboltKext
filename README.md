# TBForce (experimental, not yet built or tested)

Goal: keep an Alpine Ridge (JHL6340) controller visible with nothing plugged in.

## Build
- macOS: `./build.sh` -> `build/TBForce.kext.zip`
- GitHub: put these files (including `.github`) at the root of a repo and push. Download `TBForce-kext` from the run page under Actions.

## Install (OpenCore)
Keep a USB stick with your working EFI. Copy `TBForce.kext` to `EFI/OC/Kexts`, then add to `Kernel > Add`:
BundlePath `TBForce.kext`, ExecutablePath `Contents/MacOS/TBForce`, PlistPath `Contents/Info.plist`, Arch `x86_64`.
Disable it with boot-arg `-tbforceoff`.

## Check (nothing plugged in)
    ioreg -rc TBForcePower -l | grep -E "TBForce|TBF-"
    sudo log show --last boot --predicate 'eventMessage CONTAINS "TBForce"' --style compact --info
    ioreg -l | grep -E '"device-id" = <(d915|da15)'

The WMI call runs on a worker thread after boot, so read `TBForceStatus` rather than just `TBForceResult`.

| Property | Meaning |
|---|---|
| `TBForceResult` = 0 | WMI call returned success. This does NOT prove the GPIO was driven. |
| `TBF-FPAT/FPEN/FPGN/FPLV` | Firmware force-power GPIO config. The DSDT only toggles the pin when `FPAT` = 1. |
| `TBF-TBSE`, `TBForceHostPort` | Root port the firmware says hosts Thunderbolt (e.g. RP05). |
| `TBForceHostBuses` / `...After` | Bus window of that port before and after rescan. Secondary and subordinate must grow. |
| `TBForceLinkUp` | PCIe link on the host port came up after power on. |
| `TBForceNHIFound` | An NHI device id was enumerated after the rescan. |

If `TBForceResult` = 0 but `TBF-FPAT` != 1, this firmware ignores the WMI force-power call.
If `TBForceLinkUp` is false, the controller was not powered (GPIO or BIOS issue), not a macOS problem.
If link is up but no NHI, the host port bus range is too small: add `pci-aspm-default`/hotplug SSDT for that port.

## BIOS
Thunderbolt security: none / no security. The HP Z2 guide linked in the request uses this.

## Not included
No ICM firmware disable and no DROM (the DROM in the reference repo belongs to an HP Z2).
