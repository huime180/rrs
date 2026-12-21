# RRS 1.5.0

## Refresh rate
- Low-brightness checks are now triggered by inotify on the backlight brightness node, with a 200 ms debounce; the threshold still uses `settings screen_brightness`
- Skip brightness checks while the screen is off
- Remove the periodic low-brightness poll and fallback timer
- Merge `screen_toggled` into the foreground events logcat, removing the separate logcat process and thread
- Coalesce touch input into a 20 ms polling window (max 50 Hz) to reduce main-loop CPU during touch
- Fix foreground fallback on multi-display devices so per-app refresh-rate overrides are not cleared by an unknown focus

## Touch sampling
- On KernelSU without an active metamodule, reissue the touch sampling command on screen-on to restore global sampling after lock screen (K100-class `touch_thp_ic_cmd` path)
- `--probe` now reports `no_meta_overlay`

## Other
- Document the low-brightness event trigger and no-metamodule sampling restore
