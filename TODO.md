# esp32mac2 roadmap

Proposed work in priority order. See [Development](README.md#development) for the current project.

1. **Verify millions of colours from the guest OS.** Verified `jmfb.c`'s
   packed 24-bit RGB read/write and RGB565 rendering path on both even and
   odd pixels with `components/mac2/host/jmfb_rgb24_test.c` (13/13 checks,
   2026-12-20). Left: boot a local System image with MODE32 on the Mac II
   and exercise the 8•24 through the Monitors control panel and a graphics
   app; check the LC’s 512×384 Thousands mode as a separate Tab5 workflow.

2. **Check guest volume from the control panel.** Done (2026-12-20, host):
   wired Mac II ASC `$806` bits 7:5 (`R_VOLUME`) and Mac LC Egret DFAC
   command `0x0E` bits 2:0 (`asc_set_dfac_volume()`) into `asc.c` PCM output
   scaling, verified with `components/mac2/host/asc_vol_test.c` (6/6 checks:
   mute, mid, and full amplitude on both Mac II and LC). Left: confirm on the
   Tab5 speaker.

3. **Calibrate LC and II pacing.** Run the same Speedometer version and disk
   image under the same guest RAM and video conditions. Compare guest CPU and
   graphics scores with real-machine results and record Tab5 frame pacing
   before adjusting `CPU_SCALE`.
