# RRS 1.5.1

## Installation
- Detect the KernelSU metamodule by checking `/data/adb/metamodule` instead of scanning module directories
- Move `RRS_Daemon` from `system/bin` to the module's `bin/` directory so it no longer overlays `/system/bin`

## Refresh rate
- Low-brightness checks are now triggered by inotify on the backlight brightness node, with a 200 ms debounce; the threshold still uses `settings screen_brightness`
- Skip brightness checks while the screen is off
- Remove the periodic low-brightness poll and fallback timer
- Merge `screen_toggled` into the foreground events logcat, removing the separate logcat process and thread
- Coalesce touch input into a 20 ms polling window (max 50 Hz) to reduce main-loop CPU during touch
- Fix foreground fallback on multi-display devices so per-app refresh-rate overrides are not cleared by an unknown focus
- Change the default system-animation boost target from the device maximum refresh rate to the highest configured ladder tier
- Add a cached capability self-check (`/data/adb/RRS/caps.conf`) for SF 1035, DisplayManager, vendor refresh-rate keys, system native max and touch node; run once at install, with manual recheck in WebUI
- Choose SF 1035 / DisplayManager / Settings+vendor-key fallback from the self-check result, and cap the default policy to the system native max when SF bypass is unavailable
- Allow installation on non-Xiaomi vendors and restrict `is_smart_fps` pinning to Xiaomi/HyperOS
- Recognize games on other vendors via Android `CATEGORY_GAME` and vivo `game_dimen`, in addition to MIUI Game Turbo

## Touch sampling
- On KernelSU without an active metamodule, reissue the touch sampling command on screen-on to restore global sampling after lock screen (K100-class `touch_thp_ic_cmd` path)
- `--probe` now reports `no_meta_overlay`

## Other
- Document the low-brightness event trigger and no-metamodule sampling restore
