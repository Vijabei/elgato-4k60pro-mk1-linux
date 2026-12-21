# Test results

All tests on real hardware with one Elgato 4K60 Pro MK.1, carried out by Vijabei.
Where a result depends on a fix, the commit is named (e.g. "driver ≥ d41ce7b").

## Machine 1 (2026-12-06): Debian 13, kernel 6.12.118 (gcc), GNOME, Ryzen 7 5700X, X570, card in chipset slot, own IOMMU groups, Secure Boot with MOK

| Test | Result |
|---|---|
| Load, all four functions, firmware check | OK, ready after 1.4 s |
| ffmpeg 2560×1440 @ 60 | 120/120 frames |
| OBS, 1440p60 source, 31 min recording (1080p60 x264 + AAC) | 110 984 frames, no gap, audio to the end |
| OBS, 2160p60 source, 13 min recording | 45 454 frames, no gap; every function exactly 60.00 frames/s, audio 23.44 blocks/s (= 48 kHz) |
| Audio content | test tone audible and level shown in OBS; in the user-space prototype (same buffer handling) a 440 Hz / 1000 Hz tone was reproduced sample-exact, L/R correct, no gaps |
| Lip sync, latency to monitor | no visible offset; latency to OBS preview at the threshold of perception |
| Format change 1440p ↔ 2160p while streaming | detected, stream restarted (application must reopen) |
| `rmmod` + `modprobe` | works without power cycle |
| CPU load during 4K60 capture + OBS | load average 1.5–3.2 on 16 threads |

## Machine 2 (2026-12-07): CachyOS, kernel 7.3.7 (clang + LTO), KDE Plasma 6.8 (Wayland), Ryzen 5 5600G, B550, RX 6700 XT, card in chipset slot sharing its IOMMU group with USB, SATA and LAN, Secure Boot off

| Test | Result |
|---|---|
| Load, firmware check, one blocked write to `0x60000000` per function | OK, also with the shared IOMMU group |
| 2560×1440 @ 120 (`v4l2-ctl`, 2400 frames) | 2400/2400 frames, 120.17 fps, no drops (driver ≥ d41ce7b; before: 117 fps) |
| Audio at 2560×1440 @ 120 | test tone 440 Hz / 1000 Hz reproduced, left/right correct, full level |
| OBS, 1440p120 source, 3 min recording (720p30 x264 + AAC) | no gap, audio to the end, lip sync confirmed against the same video on another PC |
| Idle | card stops streaming as soon as no program has video or audio open |
| Black/grey/white test pattern, 1080p60 / 2160p60 (limited range) and 1440p120 / 2160p30 (full range) | black 16, grey 126, white 235 in all four modes with `range_fix` (without: 29 / 124 / 217 for limited range); 2160p60 at 60.00 fps, frame assembly 4.7 ms, no drops |
| Without IOMMU translation: `iommu=pt` only | refused to load, card left untouched |
| `iommu=pt memmap=4K$0x60000000` (no `cma=`) | refused: frame buffers cannot be allocated, card left untouched |
| `iommu=pt memmap=4K$0x60000000 cma=256M@0-4G`, cold boot | loads, start-up write landed in the reserved page (`0x00000001`), 600/600 frames at 120.18 fps, image correct |
| `install.sh` (pacman, clang kernel): install while blacklisted, then update + load | built, installed, loaded, 600/600 frames, audio source present |
| Kernel update 7.3.7 → 7.3.8 (pacman) | DKMS rebuilt the module automatically for 7.3.8 (clang) and for the installed LTS kernel 6.18.67 (gcc); after reboot it loaded on its own, 600/600 frames at 120.17 fps, no drops |
| LTS kernel 6.18.67 (gcc) | loads on its own, 600/600 frames, no drops; the same 1440p120 desktop mode arrives as **limited** range here (flags `0x10`, full range under 7.3), `range_fix` switched on by itself and the image stays correct |
| Windows PC as source (RX 6950 XT, AMD driver), 2160p60, kernel 6.18 LTS | flags `0x18`; RGB full, YCbCr 4:4:4 8 bpc, YCbCr 4:2:2 12 bpc and YCbCr 4:2:0 8 bpc: test pattern 16 / 126 / 235 without correction, ~60 fps, no drops; RGB limited: washed out with `range_fix=1`, correct with `range_fix=2` |
| Buffers allocated at 1440p120, source switched to 2160p60; 50 audio open/close cycles during a 2160p60 stream | format kept and QBUF refused until the buffers are released, then the size follows the source; audio: no errors, no drops |
| `v4l2-compliance` 1.32 with streaming (`-s 120`), 2160p60, kernel 7.3.9 | 57/57 passed (driver ≥ 2026.12.16.1; before: re-setting the current DV timings with buffers allocated was refused); one warning: no `V4L2_CID_DV_RX_POWER_PRESENT` (the card reports signal lock, not +5 V); 720 frames, no drops; USERPTR not supported, DMABUF not tested |
| VLC 3.0.24 (`cvlc`, V4L2 + PipeWire audio, recording to H.264/AAC), 2160p60, kernel 7.3.9 | 2251 frames in 38 s, after the x264 warm-up (first ~7 s) every interval 16–17 ms; image correct; audio track complete. VLC ignores `--run-time` for live capture with `--sout` |
| Firefox 162 (WebRTC `getUserMedia`, local test page), 2160p60, kernel 7.3.9 | opens `/dev/video0` directly (V4L2), audio via PipeWire; 3840×2160 @ 60 reported, 55.5 frames/s measured on the page; ~5 frames/s dropped because Firefox returns its buffers too late at 4K (driver side clean). Lower resolutions are scaled by Firefox |

## Xbox Series X as source (2026-12-16), machine 2 (B550, kernel 7.3.9), no monitor on the card's HDMI output

| Test | Result |
|---|---|
| Menu and a game, 2160p60, with audio (HDMI audio "stereo uncompressed"), OBS | 59.96 frames/s over 30 s, no drops; audio 48 kHz with game sound; frame assembly incl. range correction avg 5.3 ms |
| 1080p60 and 1080p120 | detected; 1080p120: 119.94 frames/s over 20 s, no drops. 1440p is not offered by the Xbox (EDID of the card) |
| Calibration pattern, colour space "Standard", 8 bit | flags `0x12`; reference black 29 without correction, **16** with `range_fix=1` (auto) → limited RGB, correction right |
| Same, "PC RGB" | flags `0x12` (unchanged); reference black **1** with `range_fix=1` → full RGB, correction wrong; use `range_fix=0` or "Standard" |
| Same, 12 bit ("Standard") | identical levels to 8 bit, correct; 10 bit not offered by the Xbox |
| UHD Blu-ray (HDCP) | Xbox shows an HDCP warning and returns to the menu; no signal change, driver unaffected, capture continued |
| Resolution change while capturing | driver detects and switches within ~6 s; OBS stays black until the source is reopened (OBS ignores `V4L2_EVENT_SOURCE_CHANGE`) |

## Audio sample rate, HDCP flag and live listening (2026-12-16), machine 2 (B550, kernel 7.3.9)

| Test | Result |
|---|---|
| Windows PC, HDCP switched off in the AMD driver | flags `0x10` instead of `0x18` → bit `0x08` = HDCP active. With YCbCr 4:4:4 the automatic range correction then fires wrongly (black 1, white 254); documented, `range_fix=0` |
| Windows PC, sound format 44.1 kHz | the AMD driver sends 48 kHz over HDMI anyway; test tone 440.00 / 1000.01 Hz, no gaps |
| Linux (amdgpu) playing a 44.1 kHz test tone directly to the HDMI port (`aplay -D hw:0,3`, port runs at 44100 Hz) | the card still delivers 48 kHz (one IRQ per 2048 frames, 47 996 Hz measured) with the correct pitch (440.01 / 1000.02 Hz, amplitude as sent, no gaps) → **the card converts to 48 kHz itself** |
| Live listening via PipeWire (`pw-loopback` to a monitor's HDMI output) | with the default quantum 1024 the output underruns constantly (12 000+ errors, audible stutter); with the WirePlumber rule (`node.latency = 2048/48000`) 0 errors, clean sound. The recording itself is clean either way |

## 4:2:2 capture and colour range in the card (2026-12-19/20), machine 2 (B550, kernel 7.3.9), Windows PC as source

| Test | Result |
|---|---|
| `hw_range=2` (expand), limited-RGB source, 1440p60 | black/grey/white 29 / 124 / 217 → 15 / 124 / 232; no blackout, no drops |
| `hw_range` across a format change 1440p60 → 2160p60 | setting kept by the card, same values after the change |
| `hw_range=1` (shrink) / `0` (bypass), full-RGB source, 2160p60 | 29 / 124 / 218 / exactly 16 / 126 / 235 |
| `yuv422=1`, 1080p60, colour test pattern | YUYV, image byte-identical to the reference reconstruction, 60 fps, no drops, 1.4 ms per frame |
| `yuv422=1`, 1080p120 / 1440p60 / 2160p30 | YUYV at 119.5 / 60.00 / 30.00 fps, no drops, image correct (2160p30: 5 ms per frame) |
| `yuv422=1`, 2160p60 | stays I420 automatically, 60.02 fps |
| OBS with `yuv422=1`, 2160p30 | OBS offers *YUYV 4:2:2* (other formats only "Emulated"), image correct and smooth |


## Content check for the colour range (`range_fix=3`, 2026-12-20), machine 2 (B550, kernel 7.3.9), Windows PC 2160p60, HDCP switched off (flags `0x10`)

| Test | Result |
|---|---|
| YCbCr 4:4:4, black/grey/white pattern, `range_fix=1` | correction fires wrongly: 1 / 128 / 254 |
| Same, `range_fix=3`, 3 stream starts | "content is full scale" ~1.2 s after each start (60 skipped + 10 confirming frames), then 16 / 125 / 234 |
| RGB 4:4:4 limited, `range_fix=3`, 5 stream starts | correction stays on every time: 16 / 125 / 235 |
| First version without skipping the start frames | fired wrongly on 2 of 3 stream starts with limited RGB (single frames right after the start) → start frames skipped, 10 frames in a row required |

## Live listening on onboard audio (2026-12-20), machine 2 (B550, kernel 7.3.9), Windows PC as source (Twitch stream, 48 kHz)

| Test | Result |
|---|---|
| `pw-loopback` card → onboard analog output, OBS open | quantum 1024 (OBS asks for 1200 frames), output underruns constantly, crackling |
| Same, OBS closed (quantum 2048), driver without BATCH | output still underruns every 2–5 s (`pw-top` ERR); a recording taken from the card at the same time is clean (no gaps, played back cleanly) |
| Driver with `SNDRV_PCM_INFO_BATCH` (PipeWire then uses period IRQs, no timer) | no further underruns (ERR unchanged over 30 s), sound clean |

## 8-hour run and lost frame interrupts (2026-12-20/21), machine 2 (B550, kernel 7.3.9), Windows PC 1440p120, video and audio read and discarded

| Test | Result |
|---|---|
| 8 h with driver 2026.12.20.2 | no abort, signal never lost, kernel log empty, no memory leak visible, `drop_*` 0; but ~5 output frames per minute (0.07 %) missing: the main function reported ~2430 frames fewer than the other three |
| 10 min with the frame recovery (development build 2026.12.21-dev) | 70 frames recovered on the main function, 2 output frames missing, 120.17 fps on average, kernel log empty |

## Picture controls (2026-12-21), machine 2 (B550, kernel 7.3.9), Windows PC 1440p120, development build 2026.12.21-dev

| Test | Result |
|---|---|
| Brightness, black/grey/white pattern | shifts Y by (value − 128) |
| Contrast | multiplies Y by value / 128 (from 0, not from 16) |
| Saturation, colour pattern | multiplies U/V by value / 128 (0 = grey; strong colours clip above 128) |
| Hue | rotates all colours by ~0.48° per step (0 → +62°, 255 → −62°), brightness and saturation unchanged |
| All back to 128 | same values as before |
| Colour Range Correction → "Always" with limited RGB announced as full range | washed-out picture corrected at once |
| `qv4l2` and OBS source properties | all controls present and working |
| `v4l2-compliance -s`, also with 2026.12.21 | 57/57 passed, one known warning (`V4L2_CID_DV_RX_POWER_PRESENT`) |
| 2026.12.21: 100 s video and audio, second half with ~30 brightness changes per second | 12018 frames, none missing, 120.17 fps, kernel log empty; the picture follows a dragged slider almost smoothly |
