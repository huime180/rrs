# RRS — Adaptive Refresh Rate (KernelSU / Magisk)

Adaptive refresh-rate module for Xiaomi HyperOS and other Android 11+ devices: it selects refresh-rate tiers for the current app and scene, supports per-app frame caps, touch sampling rate and 1 Hz AOD, and includes a KernelSU WebUI. A capability self-check chooses SurfaceFlinger, DisplayManager or Settings/vendor-key fallback per device.

## Features

- Dynamic refresh-rate tiers (e.g. `185 → 120 → 60`) with per-tier dwell time
- Per-app and per-game frame caps, including dynamic tiers
- Low-brightness refresh-rate limit
- Touch sampling rate control (device-dependent)
- 1 Hz AOD
- WebUI for all settings
- Capability self-check (SF 1035, DisplayManager, vendor keys, native max, touch node) shown at the bottom of the WebUI home page; runs once at install and can be rechecked manually
- Generic game recognition for non-Xiaomi vendors (Android GAME category and vivo game database, in addition to MIUI Game Turbo)
- Settings/vendor-key fallback when SF 1035 and DisplayManager are unavailable

## Install

1. Download `rrs-<version>-ksu.zip` from [Releases](https://github.com/huime180/rrs/releases).
2. Flash it with KernelSU or Magisk.
3. Reboot.

## Update

Update checks use `update.json`; update through your root manager or the WebUI.

## Compatibility

Tested on Xiaomi Pad, Redmi K70 and Redmi K100 Pro Max. Other Xiaomi/Redmi/POCO, OPPO/OnePlus/realme and vivo devices use the same logic through capability detection and fallback. Unsupported devices keep the stock refresh-rate policy.
