# Changelog - noknok LEDs (8x) module firmware

Newest first. One entry per version bump, written in the same commit as the bump. Format:
`## <version> - <date>` then `- DEV-xx - what changed and why. Breaking: yes/no.`
Convention: Confluence "Development Conventions" (SD space, page 120160257).

## 1.9.0 - 2026-12-15

- DEV-102 - watchdog-aware app (ADR-017, three strikes for USB modules). New 20-byte app header at app base `+0x200` (`NKA1`, `V203`, layout 4, version, flags bit 0 = watchdog-aware; placed by `app.ld`, which also ASSERTs the 1 KB vector-table alignment and now ends the app region at `0x7E00`, the layout-4 control block). The main loop kicks the IWDG on every pass and clears the attempt cell `0x200027FC` after 5 s of normal running. On USB stage-1 2.1.0 the module is then protected: a version that crashes or hangs early is booted three times and the module waits in its bootloader (PID `0x4E42`) for the brain's rescue instead of needing SWD. On stage-1 2.0.0 / 1.1.0 nothing changes (the IWDG is never started there). Test-only build flag `TEST_HANG_AT_BOOT` (never released) hangs before the first kick, for the bench. Bench 15 Dec 2026 (rig3, 8x cdab5ff1... on USB bootloader 1.x, written through the bootloader like a brain OTA): 60/60 alive over 60 s, 30/30 after a J2 power cut. On bootloader 1.x and stage-1 2.0.0 the watchdog is never started, so the app runs exactly like 1.8.3; the three strikes need stage-1 2.1.0 (layout 4, DEV-380). Breaking: no.

## Full image - 2026-12-15

- DEV-102 - `firmware/bin/usb_leds_full.bin` rebuilt with app 1.9.0 (still USB bootloader 1.1.0, old layout; `firmware/full.json`, bootloader label corrected by hand to 1.1.0, tool fix in DEV-380). Breaking: no.

## Full image - 2026-11-19

- DEV-197 - new `firmware/bin/usb_leds_full.bin`: the full flash image (USB bootloader 1.1.0 + usb_leds firmware 1.8.3 + valid-app marker) for a first flash or recovery over SWD, recorded in `firmware/full.json`. Built from released parts by the new `tools/mk_full_image.py`; `--check` fails when the full image no longer matches `firmware/index.json`, which still points at the app-only OTA image. README: how to flash it, and why the app image must never go to `0x08000000`. No firmware change. Breaking: no.

## 1.8.3 - 2026-11-19

- DEV-269 - LED output hardened like the LEDs 16x 2.2.2 (DEV-78): compare preload on, each frame starts from a stopped bit timer with a leading low slot, interrupts off during the frame. Removes a race that could shift a quickly re-sent frame by one bit (not seen on the 8x bench, seen on the 16x). New `tools/leds8_stream.py` fast-host test. Breaking: no.

## Baseline - 2026-10-02

- Changelog starts here. Current: usb_leds firmware 1.8.2 (released 2026-09-29). Earlier history: git log and the README.
