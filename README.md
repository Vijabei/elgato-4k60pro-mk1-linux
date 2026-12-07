# mz0380 – Linux driver for the Elgato Game Capture 4K60 Pro **MK.1**

A V4L2 + ALSA kernel driver for the first generation of the Elgato 4K60 Pro
(PCI ID `12ab:0371`, YUAN "MZ0380"). With it the card works in OBS, ffmpeg and
any other V4L2/PipeWire application – picture and HDMI audio, up to 3840×2160 @ 60 Hz
and 2560×1440 @ 120 Hz.

> **Status: experimental.** Tested with one card in two machines. It works well there
> (see *Test results*), but please read *Requirements* and *Known limitations* first.

The newer 4K60 Pro **MK.2** and 4K Pro (`12ab:0710`) are a different chip and are
handled by [sc0710](https://github.com/Nakildias/sc0710), not by this driver.

## Is this my card?

```
$ lspci -nn | grep 12ab
08:00.0 Multimedia controller [0480]: YUAN High-Tech Development Co., Ltd. Device [12ab:0371]
09:00.0 Multimedia controller [0480]: YUAN High-Tech Development Co., Ltd. Device [12ab:0371]
0a:00.0 Multimedia controller [0480]: YUAN High-Tech Development Co., Ltd. Device [12ab:0371]
0b:00.0 Multimedia controller [0480]: YUAN High-Tech Development Co., Ltd. Device [12ab:0371]
```

Four functions `12ab:0371` behind a Pericom PCIe switch = MK.1. The card is
really four small ARM SoCs; each one captures a vertical quarter of the picture.
The driver joins the four stripes into one frame.

## What works

| | |
|---|---|
| Video | `/dev/videoN`, YUV 4:2:0 (I420), BT.709 limited range, size follows the HDMI source |
| Tested modes | 2560×1440 @ 60, 2560×1440 @ 120, 3840×2160 @ 60 (with this driver); the card also reported 1080p60/120 and 2160p30 correctly in earlier protocol tests |
| Audio | ALSA capture device "Elgato 4K60 Pro MK.1", 48 kHz, 16 bit, stereo |
| PipeWire | source "Elgato 4K60 Pro MK.1 HDMI" (with the included profile, see below) |
| Format change | detected, stream stopped at once, new format announced after 3 s of stable signal (`V4L2_EVENT_SOURCE_CHANGE`) |
| DV timings | `QUERY_DV_TIMINGS`, `G_DV_TIMINGS` report the incoming mode |
| Reload | `rmmod` / `modprobe` works without power cycle |

## Requirements

* **Either an active IOMMU with DMA translation (recommended), or two boot parameters (see below).**
  The driver refuses to load if neither is in place.
  Reason: when bus mastering is enabled, the card firmware writes once to bus address
  `0x60000000`. With the IOMMU this write is blocked (you will see one harmless
  `IO_PAGE_FAULT … address=0x60000000` per function, only on the first load after power-on).
  Without an IOMMU it would overwrite real memory of your computer.
  Check: `cat /sys/kernel/iommu_groups/*/type` should show `DMA` or `DMA-FQ` (not `identity`).
  Most current distributions enable this by default on AMD; on Intel you may need `intel_iommu=on`.
  The card does not need its own IOMMU group: it also works when it shares a group with USB, SATA
  and network controllers (tested, the write was still blocked).
* **Without IOMMU translation** (no IOMMU, IOMMU disabled, or `iommu=pt`) add both of these kernel parameters:

  ```
  memmap=4K$0x60000000 cma=256M@0-4G
  ```

  `memmap=` keeps the kernel away from the page the card writes to (the driver checks that it is
  reserved and reports the write: `reserved page 0x60000000: 0x00000001 … harmless`).
  `cma=` provides physically contiguous memory below 4 GiB for the frame buffers (the card only
  addresses 32 bits; 4 functions × 8 buffers × 6.3 MiB ≈ 203 MiB). Without it the driver reports
  `cannot allocate the frame buffers`.
  Watch out when adding them:
  * In config files the `$` usually needs escaping, because they are read by a shell (and by GRUB's own
    script parser). In `/etc/default/limine` (CachyOS) write `\$`; for `/etc/default/grub` the commonly
    used form is `\\\$`. Whatever you use, check the result with `cat /proc/cmdline` after booting.
  * Boot menu editors usually use a US keyboard layout: `@` is Shift+2, `$` is Shift+4.
  * If `0x60000000` is already reserved by the firmware on your machine, `memmap=` is not needed;
    the driver checks this itself and tells you if the page is not reserved.

  The module parameter `allow_no_iommu=1` skips the reservation check – **don't**, unless you know what you are doing.
* Card firmware **30.85** (what Elgato's Windows driver 1.1.0.194 installs). Other versions are refused;
  the driver never flashes the card.
* Kernel headers and DKMS. Tested on Debian 13 (kernel 6.12, gcc) and CachyOS (kernel 7.3, clang + LTO).
  For kernels built with clang, `LLVM=1` is added automatically (by the Makefile and by recent DKMS).
* Secure Boot: modules must be signed. DKMS can do this with a MOK key (see below).

## Installation

### Automatic (recommended)

```sh
git clone https://github.com/Vijabei/elgato-4k60pro-mk1-linux.git
cd elgato-4k60pro-mk1-linux
./install.sh --dry-run     # optional: only shows what it would do
sudo ./install.sh
```

The script:

* installs DKMS and the kernel headers if they are missing (apt, pacman, dnf or zypper; it asks first),
  plus clang/lld/llvm for kernels built with clang;
* builds and installs the module with DKMS (removing older versions first) and installs the audio
  profile and udev rule;
* with Secure Boot on, checks that the DKMS signing key is enrolled and offers to enroll it;
* checks the DMA protection (see Requirements). It **never changes your boot loader**: if your system
  has no IOMMU translation, it tells you which boot parameters to add and does not load the driver;
* loads the driver and shows its messages (`--no-load` skips this; nothing is loaded if `mz0380` is
  blacklisted in `/etc/modprobe.d`).

Update: `git pull`, then `sudo ./install.sh` again. Remove: `sudo ./install.sh --uninstall`.

### Manual

```sh
# 1. Tools
sudo apt install dkms linux-headers-$(uname -r)     # Debian/Ubuntu; use your distro's equivalent

# 2. Secure Boot only: create and enroll the DKMS signing key (once per machine)
sudo dkms generate_mok          # creates /var/lib/dkms/mok.{key,pub} if missing
sudo mokutil --import /var/lib/dkms/mok.pub
#    → choose a one-time password, reboot, in the blue MokManager screen:
#      "Enroll MOK" → "Continue" → "Yes" → password → "Reboot"
#      (the screen waits only ~10 s for a key press)
mokutil --test-key /var/lib/dkms/mok.pub   # should say "is already enrolled"

# 3. Driver
git clone https://github.com/Vijabei/elgato-4k60pro-mk1-linux.git
cd elgato-4k60pro-mk1-linux
sudo mkdir -p /usr/src/mz0380-0.1
sudo cp mz0380.c Makefile dkms.conf /usr/src/mz0380-0.1/
sudo dkms install mz0380/0.1

# 4. Audio profile for PipeWire / PulseAudio, otherwise only "Off"/"Pro Audio" is offered
#    (run in the same directory)
sudo install -m644 mz0380-hdmi.conf /usr/share/alsa-card-profile/mixer/profile-sets/   # PipeWire
sudo install -m644 mz0380-hdmi.conf /usr/share/pulseaudio/alsa-mixer/profile-sets/     # only if you run PulseAudio
sudo install -m644 90-mz0380.rules /etc/udev/rules.d/
sudo udevadm control --reload

# 5. Load
sudo modprobe mz0380
sudo dmesg | grep mz0380
```

Expected messages:

```
mz0380 0000:08:00.0: main function: firmware 30.85, status 0xaaaaaaaa
mz0380 0000:09:00.0: secondary function: firmware 30.85, status 0xaaaaaaaa
...
mz0380 0000:08:00.0: ready: video2, audio yes
mz0380 0000:08:00.0: signal: 3840x2160@60 (total 4400x2250, flags 0x10)
```

After installation the module loads automatically at boot. To test by hand first, block that with
`echo "blacklist mz0380" | sudo tee /etc/modprobe.d/mz0380.conf` and load it with `modprobe`.

Starting the driver resets the card's HDMI input. Your graphics card may see a short hotplug:
the screen connected through the card can go black for a few seconds and your desktop may
switch to the monitor's preferred resolution.

### Updating

`dkms install --force` does **not** rebuild – it reinstalls the old build. Use:

```sh
cd elgato-4k60pro-mk1-linux && git pull
sudo dkms remove mz0380/0.1 --all
sudo cp mz0380.c Makefile dkms.conf /usr/src/mz0380-0.1/
sudo dkms install mz0380/0.1
sudo rmmod mz0380 && sudo modprobe mz0380
```

If `rmmod` says "Module is in use", close OBS and anything else using the card.

### Uninstall

```sh
sudo rmmod mz0380
sudo dkms remove mz0380/0.1 --all
sudo rm -r /usr/src/mz0380-0.1 /etc/udev/rules.d/90-mz0380.rules \
           /usr/share/alsa-card-profile/mixer/profile-sets/mz0380-hdmi.conf
sudo udevadm control --reload
```

## Usage

### OBS

* **Video:** Sources → + → *Video Capture Device (V4L2)* → device *Elgato 4K60 Pro MK.1*.
  Video format *YUV 4:2:0*, colour range *Limited*.
  Recommended: Settings → Advanced → Colour space *Rec. 709*, range *Limited*;
  Settings → Video → base resolution = source resolution, 60 FPS.
* **Audio:** Sources → + → *Audio Input Capture (PulseAudio)* → *Elgato 4K60 Pro MK.1 HDMI*.
  (Not *Audio Output Capture* and not *Desktop Audio* – those record what your PC plays, not the card.)
* **After the source changes its resolution** OBS keeps waiting for the old size and shows black.
  Select another device in the source properties and back again (or re-add the source).
  Hiding/showing the source (eye icon) is not enough.
* Closing the OBS window may only minimise it to the system tray. OBS then keeps the card open
  and streaming; quit it from the tray icon (or File → Exit) to release the card.

### ffmpeg / command line

Replace `/dev/video2` with your device (`dmesg | grep mz0380` shows it as "ready: videoN").

```sh
ffmpeg -f v4l2 -i /dev/video2 -frames:v 120 -c:v rawvideo test.nut      # 2 s of video
arecord -D hw:MK1 -f S16_LE -r 48000 -c 2 -d 5 test.wav                  # 5 s of audio
ffplay -f v4l2 -i /dev/video2 -vf setparams=colorspace=bt709:range=tv    # live view
```

The video device can only be streamed by one program at a time; the audio device can be
open while video is streaming (and vice versa).

With PipeWire tools, give the source by name, not by its numeric ID:

```sh
pw-record --target alsa_input.pci-0000_08_00.0.hdmi-stereo-input test.wav   # bus address from lspci
```

**Default input:** if no other microphone is available (no headset plugged in), PipeWire picks
the card as the default input. Any program that then opens the default input – a video call,
for example – starts the card. Any real microphone (analog, USB or Bluetooth) has a higher
priority and wins as soon as it is connected. To be sure, select your microphone as the default
input in the sound settings; PipeWire remembers that choice.

### Diagnostics

The main function has a read-only counter file. Please include it in bug reports:

```
$ cat /sys/bus/pci/devices/0000:08:00.0/stats
signal 2560x1440@120 flags 0x14
delivered 2400
drop_no_buffer 0
drop_busy 0
range_fix inactive
assembly_us avg 880 max 2033
stripe3 0000:08:00.0 frames 2542 overruns 113
...
```

`delivered` counts frames handed to the application, `drop_no_buffer` frames lost because the
application did not return its buffers in time, `drop_busy` frames lost because the previous frame
was still being assembled. `frames`/`overruns` per stripe: frames received from each SoC, and how
often a stripe was replaced before the other three arrived (a few hundred right after start are
normal, the four SoCs do not start at the same moment). `range_fix`/`assembly_us`: whether the last
frame was range-corrected (see below) and how long assembling a frame takes.

### Limited-range sources (washed-out image)

The card converts RGB input as if it were always full range. A source that sends limited-range RGB
(16–235) would come out with grey black and dim white. The driver can expand the values again while
assembling the frame, so the output is always BT.709 limited range (black 16, white 235). This costs
CPU time only while it is active: about 4.7 ms per 3840×2160 frame on a Ryzen 5 5600G (plain copy:
1.4 ms). `range_fix` in `stats` shows whether it is active.

The signal flags do not reliably say which range arrives. Measured with a black/grey/white pattern:

| Source | `flags` | Received | Correction |
|---|---|---|---|
| Linux (amdgpu), PC formats such as 1440p, HDMI-VIC 4K30 | `0x14` | full RGB | not needed |
| Linux (amdgpu), TV formats 1080p, 2160p50/60 | `0x10` | limited RGB | needed |
| Windows (AMD driver), YCbCr 4:4:4 or RGB full | `0x18` | correct | not needed |
| Windows (AMD driver), RGB limited | `0x18` | limited RGB | needed |

The module parameter `range_fix` selects the behaviour:

- `1` (default, auto): correct only when bits `0x04` and `0x08` are both clear – the case that is
  always limited range.
- `2` (always): correct every frame. Use this if the source is set to limited-range RGB and the
  image still looks washed out (e.g. Windows with "RGB 4:4:4 limited"). Better: set the source to
  full RGB or YCbCr 4:4:4.
- `0` (off).

At runtime: `echo 2 | sudo tee /sys/module/mz0380/parameters/range_fix` (takes effect with the next
frame); permanently: `options mz0380 range_fix=2` in `/etc/modprobe.d/mz0380.conf`.

## Known limitations

* **No suspend / hibernate while the driver is loaded.** The card's SoCs do not survive power
  state D3 or a PCI bus reset: afterwards they stop answering until the PC is switched off completely.
  The driver therefore keeps the card in D0, disables all reset methods and blocks system suspend
  (suspend fails with "suspend is not supported with the MK.1").
* **After the card was used by VFIO** (VM passthrough) or reset in any other way, a full power cycle
  is needed before this driver can talk to it again ("card does not respond (command 1)").
* Format change needs the application to restart streaming (see OBS above). The driver itself handles it.
* Only firmware 30.85 is accepted.
* Only progressive modes; interlaced input and HDR were not tested. HDCP-protected sources were not tested.
* The card's HDMI output (pass-through) works independently of the driver; its EDID is what your
  graphics card sees, so the monitor connected to the output decides which modes are offered.
* Audio: only the HDMI stereo stream (48 kHz). Other sample rates were not tested.
* Timestamps are taken when the frame is complete in the driver (all four stripes), not from the card.

## Test results

### Machine 1 (2026-12-06): Debian 13, kernel 6.12.118 (gcc), GNOME, Ryzen 7 5700X, X570, card in chipset slot, own IOMMU groups, Secure Boot with MOK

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

### Machine 2 (2026-12-07): CachyOS, kernel 7.3.7 (clang + LTO), KDE Plasma 6.8 (Wayland), Ryzen 5 5600G, B550, RX 6700 XT, card in chipset slot sharing its IOMMU group with USB, SATA and LAN, Secure Boot off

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

## How this driver was made

There is no documentation for the MK.1. The protocol was worked out by

1. static analysis of Elgato's Windows driver (`eMZ0380.X64.SYS`) and of the card firmware
   (`ep.ko` on the card side),
2. passing the card to a Windows VM (VFIO) with a patched QEMU that logged every register access
   of the official driver – including a quirk that fixes the card's BAR address window for the VM,
3. a user-space VFIO prototype (Python) that reproduced capture natively,
4. this kernel driver, which follows the prototype command by command.

Only commands that the Windows driver uses in normal operation are sent. Firmware download
commands are never sent. Detailed protocol notes (German) are available on request.

## Maintenance

This driver works and was tested as described above, but it is a hobby project without
long-term maintenance: new kernel versions may break the build, and fixes may take a while.
Reports are still very welcome. Please open an issue with your distribution, kernel version,
mainboard and the `mz0380` lines from `dmesg`. I can test changes with my own card.

Anyone who wants to take the code over or merge it into another project is welcome to,
within the terms of the GPL.

## License

GPL-2.0-only. Not affiliated with Elgato/Corsair or YUAN. "Elgato" and "4K60 Pro" are trademarks of their owners.

---

*Developed with Claude (Anthropic). All tests on real hardware were carried out and validated by Vijabei.*
