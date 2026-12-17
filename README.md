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
    ioreg -rc TBForcePower | grep TBForce
    sudo dmesg | grep TBForce

- `TBForceResult` = 0: the firmware accepted force power.
- No TBForcePower at all: your firmware has no Intel WMI force-power method (or the kext did not load).

## BIOS
Thunderbolt security: none / no security. The HP Z2 guide linked in the request uses this.

## Not included
No ICM firmware disable and no DROM (the DROM in the reference repo belongs to an HP Z2).
