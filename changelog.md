# RRS 1.5.1

## Installation
- Detect the KernelSU metamodule by checking `/data/adb/metamodule` instead of scanning module directories
- Move `RRS_Daemon` from `system/bin` to the module's `bin/` directory so it no longer overlays `/system/bin`
- Allow installation on non-Xiaomi vendors

## Compatibility self-check
- Add a cached capability self-check (`/data/adb/RRS/caps.conf`) for SF 1035, DisplayManager, vendor refresh-rate keys, system native max and touch node
- Run the self-check once at install; later rerun manually from the capability card at the bottom of the WebUI home page
- Choose SF 1035 / DisplayManager / Settings+vendor-key fallback from the self-check result
- Back up and restore system refresh-rate settings when the Settings fallback is used

## Refresh rate
- Change the default system-animation boost target from the device maximum refresh rate to the highest configured ladder tier
- Cap the default refresh-rate policy to the system native max when SF bypass is unavailable
- Restrict `is_smart_fps` pinning to Xiaomi/HyperOS

## Game recognition
- Keep MIUI Game Turbo recognition and add Android `CATEGORY_GAME` plus vivo `game_dimen` support for other vendors
- Use the same fallback sources when importing the system default refresh-rate policy on non-Xiaomi devices
