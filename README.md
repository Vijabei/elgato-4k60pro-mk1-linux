# mz0380 – Linux driver for the Elgato Game Capture 4K60 Pro **MK.1**

> ⚠️ **This is the `dev` branch: experimental code.** It may send commands to the card that Elgato's
> Windows driver never sends to the MK.1. In the worst case the card stops responding until the PC is
> switched off completely. For normal use install from the `main` branch.
> Current experiments (all off by default):
> * `edid_read` – reads the card's EDID through the MCU once (read only, never writes):
>   `echo 1 | sudo tee /sys/module/mz0380/parameters/edid_read` (own EDID; tested: the MCU firmware returns
>   only zeros) or `echo 2` (monitor at the HDMI output; tested: valid EDID); result in the kernel log.
> * `probe_mcu22=1` – logs MCU register 0x22 (tested: always zero on the MK.1).

A V4L2 + ALSA kernel driver for the first generation of the Elgato 4K60 Pro
(PCI ID `12ab:0371`, YUAN "MZ0380"). With it the card works in OBS, ffmpeg and
any other V4L2/PipeWire application – picture and HDMI audio, up to 3840×2160 @ 60 Hz
and 2560×1440 @ 120 Hz, practically without dropped frames (last measured: 2 missing in 10 minutes at 120 Hz).

Tested with one card on two machines (AMD X570 and B550; Debian 13 and CachyOS; kernels 6.12 to 7.3;
with and without IOMMU translation), including half-hour OBS recordings without a single lost frame.
See [Tested hardware](#tested-hardware).

The newer 4K60 Pro **MK.2**, 4K Pro and Cam Link Pro (`12ab:0710`) are a different chip and are
handled by [sc0710](https://github.com/Nakildias/sc0710), not by this driver.

**Packaged fork:** [Nakildias/mz0380](https://github.com/Nakildias/mz0380) maintains a fork of this
driver with an AUR package, NixOS module, Fedora Atomic/SteamOS support and a management tool; the
sc0710 installer installs it automatically when it finds an MK.1. Both are the same driver at heart
and both are called `mz0380` – install only one of them. The `ready:` line in `dmesg` shows which
version is running. The fork started from the state of 7 December 2026; later additions here (frame
rate fix at 120 Hz, 4:2:2, colour range handling, clean live listening, running without IOMMU) are free
to be taken over – the goal is one well-packaged driver, not two competing ones.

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
| Video | `/dev/videoN`, YUV 4:2:0 (I420), BT.709 limited range, size follows the HDMI source; optional 4:2:2 (YUYV) up to 2160p30 / 1440p60 / 1080p120, see [4:2:2 capture](#422-capture-sharper-colour) |
| Tested modes | 1920×1080 @ 60 and 120, 2560×1440 @ 60 and 120, 3840×2160 @ 30 and 60 |
| Sources | Linux (amdgpu), Windows (AMD driver: RGB, YCbCr 4:4:4 / 4:2:2 / 4:2:0, 8 and 12 bit), Xbox Series X (games and menu, with audio) |
| Audio | ALSA capture device "Elgato 4K60 Pro MK.1", 48 kHz, 16 bit, stereo (the card converts 44.1 kHz sources itself); live listening without crackling, see [Live listening](#live-listening-audio) |
| PipeWire | source "Elgato 4K60 Pro MK.1 HDMI" (with the included profile) |
| Format change | detected, stream stopped at once, new format announced after 3 s of stable signal (`V4L2_EVENT_SOURCE_CHANGE`) |
| DV timings | `QUERY_DV_TIMINGS`, `G_DV_TIMINGS` report the incoming mode |
| Reload | `rmmod` / `modprobe` works without power cycle |
| Applications | OBS, ffmpeg, VLC, Firefox (WebRTC camera, e.g. for video calls) |
| V4L2 conformance | `v4l2-compliance -s`: 57/57 tests passed |
| Colour range | washed-out limited-range sources are corrected automatically (see [below](#limited-range-sources-washed-out-image)), in software or optionally in the card (`hw_range`) |
| Picture controls | brightness, contrast, saturation, hue and colour range, plus signal status, in OBS, `qv4l2` and `v4l2-ctl` – see [Picture controls](#picture-controls-and-status) |

## Tested hardware

One card, two machines; in both the card sits in a slot of the chipset. Details in [TESTS.md](TESTS.md).

| Machine | System | IOMMU group of the card | DMA protection | Result |
|---|---|---|---|---|
| Ryzen 7 5700X, MSI X570 Gaming Plus (BIOS A.R4) | Debian 13, kernel 6.12 (gcc), GNOME, Secure Boot with MOK | one group per function | IOMMU translation | works: 1440p60 and 2160p60, 31-min and 13-min OBS recordings without a lost frame |
| Ryzen 5 5600G, ASUS B550-F | CachyOS, kernels 7.3 (clang + LTO) and 6.18 LTS (gcc), KDE Plasma, Secure Boot off | **shared** with USB, SATA and LAN controllers | IOMMU translation | works: up to 1440p120 and 2160p60, no drops; the card's start-up write was blocked as well |
| same B550 | same | – | `iommu=pt` only | refused to load, card left untouched (as intended) |
| same B550 | same | – | `iommu=pt` + `memmap=` + `cma=` | works: start-up write landed in the reserved page, 1440p120 without drops |

The driver works in a separate as well as in a shared IOMMU group; separate groups only matter for
passing the card to a virtual machine. One small theoretical difference: in a shared group the card's
one-time start-up write to `0x60000000` could land in a buffer of another device in that group, if one
happened to be mapped at exactly that address. In all tests it was blocked (`IO_PAGE_FAULT`).

## Requirements

* **IOMMU with DMA translation** – the default on current AMD systems and most distributions.
  Check: `cat /sys/kernel/iommu_groups/*/type` shows `DMA` or `DMA-FQ`.
  On Intel you may need `intel_iommu=on`. Without IOMMU translation the driver needs two boot
  parameters instead, see [Running without IOMMU translation](#running-without-iommu-translation).
* Card firmware **30.85** (what Elgato's Windows driver 1.1.0.194 installs). The driver never flashes the card.
* Kernel headers and DKMS (the installer gets them for you). Tested on kernels 6.12 (gcc), 6.18 (gcc)
  and 7.3 (clang + LTO); for clang-built kernels `LLVM=1` is added automatically.
* Secure Boot: modules must be signed. DKMS does this with a MOK key; the installer helps you enroll it.
* Not on the **CachyOS Easy Anti-Cheat kernel** (`linux-cachyos-eac`): it only loads modules signed by
  CachyOS. Boot the regular `linux-cachyos` kernel to capture.

## Installation

### Automatic (recommended)

```sh
git clone https://github.com/Vijabei/elgato-4k60pro-mk1-linux.git
cd elgato-4k60pro-mk1-linux
./install.sh --dry-run     # optional: only shows what it would do
sudo ./install.sh
```

The script installs missing packages (apt, pacman, dnf or zypper; it asks first), builds the module
with DKMS, installs the audio profile, udev rule and WirePlumber rule, checks Secure Boot signing and the DMA protection,
and loads the driver. It **never changes your boot loader**; if something is missing it tells you what to do.

* **Update:** `git pull`, then `sudo ./install.sh` again.
* **Remove:** `sudo ./install.sh --uninstall`.
* Options: `--no-load` (install only), `--yes` (don't ask), `--help`.

Starting the driver resets the card's HDMI input. Your graphics card may see a short hotplug:
the screen connected through the card can go black for a few seconds and your desktop may
switch to the monitor's preferred resolution.

After installation the module loads automatically at boot whenever the card is present.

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

# 3. Driver
git clone https://github.com/Vijabei/elgato-4k60pro-mk1-linux.git
cd elgato-4k60pro-mk1-linux
V=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' dkms.conf)
sudo mkdir -p /usr/src/mz0380-$V
sudo cp mz0380.c Makefile dkms.conf /usr/src/mz0380-$V/
sudo dkms install mz0380/$V

# 4. Audio profile for PipeWire / PulseAudio, otherwise only "Off"/"Pro Audio" is offered
sudo install -m644 mz0380-hdmi.conf /usr/share/alsa-card-profile/mixer/profile-sets/   # PipeWire
sudo install -m644 mz0380-hdmi.conf /usr/share/pulseaudio/alsa-mixer/profile-sets/     # only if you run PulseAudio
sudo install -m644 90-mz0380.rules /etc/udev/rules.d/
sudo udevadm control --reload
sudo install -Dm644 51-mz0380.conf /etc/wireplumber/wireplumber.conf.d/51-mz0380.conf   # WirePlumber 0.5+
systemctl --user restart wireplumber                                                    # as normal user

# 5. Load
sudo modprobe mz0380
sudo dmesg | grep mz0380
```

To update by hand, remove the old version first (`sudo dkms remove mz0380/<old version> --all`);
`dkms install --force` does **not** rebuild.

Expected messages:

```
mz0380 0000:08:00.0: main function: firmware 30.85, status 0xaaaaaaaa
mz0380 0000:09:00.0: secondary function: firmware 30.85, status 0xaaaaaaaa
...
mz0380 0000:08:00.0: ready: video2, audio yes (driver 2026.12.21)
mz0380 0000:08:00.0: signal: 3840x2160@60 (total 4400x2250, flags 0x10)
```

## Usage

### OBS

* **Video:** Sources → + → *Video Capture Device (V4L2)* → device *Elgato 4K60 Pro MK.1*.
  Video format *YUV 4:2:0* (or *YUYV 4:2:2* with `yuv422=1`), colour range *Limited*.
  Formats marked *(Emulated)* are converted by OBS itself (libv4l2) and only cost CPU – pick the one without that mark.
  Recommended: Settings → Advanced → Colour space *Rec. 709*, range *Limited*;
  Settings → Video → base resolution = source resolution, 60 FPS.
* **Audio:** Sources → + → *Audio Input Capture (PulseAudio)* → *Elgato 4K60 Pro MK.1 HDMI*.
  (Not *Audio Output Capture* and not *Desktop Audio* – those record what your PC plays, not the card.)
* **After the source changes its resolution** OBS keeps waiting for the old size and shows black.
  Select another device in the source properties and back again (or re-add the source).
  Hiding/showing the source (eye icon) is not enough.
* Closing the OBS window may only minimise it to the system tray. OBS then keeps the card open;
  quit it from the tray icon (or File → Exit) to release the card.

### ffmpeg / command line

Replace `/dev/video2` with your device (`dmesg | grep mz0380` shows it as "ready: videoN").

```sh
ffmpeg -f v4l2 -i /dev/video2 -frames:v 120 -c:v rawvideo test.nut      # 2 s of video
arecord -D hw:MK1 -f S16_LE -r 48000 -c 2 -d 5 test.wav                  # 5 s of audio
ffplay -f v4l2 -i /dev/video2 -vf setparams=colorspace=bt709:range=tv    # live view
```

One program at a time can stream video; the audio device can be open at the same time.
With PipeWire tools, give the source by name, not by its numeric ID:
`pw-record --target alsa_input.pci-0000_08_00.0.hdmi-stereo-input test.wav` (bus address from `lspci`).

**Default input:** if no other microphone is connected, PipeWire may pick the card as the default
input, and e.g. a video call would then start the card. Any real microphone (analog, USB, Bluetooth)
has priority; to be sure, select it as the default input in the sound settings.

## Troubleshooting

| Message / problem | What to do |
|---|---|
| `no IOMMU DMA translation and 0x60000000 is not reserved … Refusing to load` | Enable IOMMU / AMD-Vi / VT-d in the firmware setup, remove `iommu=pt` or `amd_iommu=off`, on Intel add `intel_iommu=on`. Or see [Running without IOMMU translation](#running-without-iommu-translation). |
| `cannot allocate the frame buffers (… boot with cma=256M@0-4G)` | Only without IOMMU translation: the `cma=` parameter is missing or the area lies above 4 GiB. |
| `card does not respond (command 1)` | The card was reset (VM passthrough, suspend attempt, bus reset). Switch the PC off completely, wait a few seconds, switch it on again. |
| `unsupported firmware` | Only firmware 30.85 is supported. Install Elgato's Windows driver 1.1.0.194 once on a Windows PC; it updates the card. |
| `Key was rejected by service` | Secure Boot: the DKMS key is not enrolled. Run `sudo ./install.sh` again, it offers to enroll it. |
| Module does not load at all on CachyOS | Check `uname -r`: on the `-eac` kernel no self-built module loads. Boot the regular kernel. |
| No `/dev/video*` | `sudo dmesg \| grep mz0380`; all four functions must report firmware 30.85. |
| Audio source missing, only "Off"/"Pro Audio" | The audio profile or udev rule is missing: run `sudo ./install.sh` again. |
| Listening to the card's audio stutters, crackles or "morses" (recording is fine) | The WirePlumber rule is missing or not active yet: run `sudo ./install.sh` again, then log in again or `systemctl --user restart wireplumber`. Also check that no other program (e.g. OBS) pulls the quantum down, see [Live listening](#live-listening-audio). |
| Image looks washed out (grey black) | See [Limited-range sources](#limited-range-sources-washed-out-image); try `range_fix=2` (control "Colour Range Correction" → "Always"). |
| Black image in OBS after a resolution change | Re-select the device in the source properties (see OBS above). |
| `rmmod`: "Module is in use" | Close OBS (also from the system tray) and every other program using the card. |

For bug reports please include your distribution, kernel version, mainboard, the `mz0380` lines from
`dmesg` and the [stats file](#diagnostics).

## Picture controls and status

The driver offers V4L2 controls. OBS shows them in the source properties, `qv4l2 -d /dev/video0` as a
small control window with live picture, and on the command line `v4l2-ctl -d /dev/video0 -L` lists them.
No root needed.

- **Brightness, Contrast, Saturation, Hue** (0–255, **128 = neutral**): done by the card itself, no CPU
  time. Example: `v4l2-ctl -d /dev/video0 -c brightness=140`
- **Colour Range Correction**: the same as `range_fix` below.
- **Colour Range in Card**: the same as `hw_range` below.
- **Read-only status**: signal (size, refresh rate, flags), HDCP, the range the source announces, and
  whether the range correction is active.

The settings last until the driver is reloaded. They apply to every application that uses the card.

## Limited-range sources (washed-out image)

The card converts RGB input as if it were always full range. A source that sends limited-range RGB
(16–235) would come out with grey black and dim white. The driver expands the values again while
assembling the frame, so the output is always BT.709 limited range (black 16, white 235). This costs
CPU time only while it is active (about 4.7 ms per 3840×2160 frame on a Ryzen 5 5600G).

The card reports a flag byte with every signal (`flags` in the kernel log and in `stats`). Its meaning
is now known from the card's own microcontroller firmware (Nuvoton MCU, taken from Elgato's
4K Capture Utility and disassembled), and it matches every measurement below:

| Bit | Meaning |
|---|---|
| `0x01` | interlaced |
| `0x02` | negative H-sync |
| `0x04` | **full range according to the source's AVI InfoFrame**: RGB with Q = full, or YCbCr with YQ = full. If the source leaves Q at "default", the MCU applies the HDMI rule: PC formats (no TV video code, e.g. 1440p) are full, TV formats (1080p, 2160p50/60 …) are limited |
| `0x08` | HDCP active |
| `0x30` | colour matrix from the InfoFrame: `0x10` BT.709, `0x20` BT.601 variants, `0x30` BT.2020 |
| `0x40` | change marker (cleared by the MCU after reading) |

Two things cannot be told from the flags:

- **RGB or YCbCr.** The MCU knows it but does not report it, and it cannot be read from the HDMI
  receiver without disturbing the MCU. The card converts YCbCr correctly; only limited-range RGB needs
  the correction – so a YCbCr source without `0x04` looks exactly like limited RGB in the flags.
  The default `range_fix=3` therefore also checks the picture itself (see below).
- **Sources that break the rule.** The card's EDID has no "selectable quantization range" entry, so
  sources are supposed to leave Q at "default". A source that nevertheless sends full RGB on a TV format
  (Xbox "PC RGB", Windows "RGB full" at 4K60) is indistinguishable from limited RGB for any receiver.

> **Note:** these findings come from reverse engineering. The driver only uses bits `0x02`, `0x04`
> and `0x08`. Experimental work happens on the `dev` branch – use `main` for normal use.

| Source | `flags` | Received | Correction | `range_fix=3` (default) |
|---|---|---|---|---|
| Linux (amdgpu), PC formats such as 1440p, HDMI-VIC 4K30 | `0x14` | full RGB | not needed | off (flag) |
| Linux (amdgpu), TV formats 1080p, 2160p50/60 | `0x10` | limited RGB | needed | on |
| Windows (AMD driver, HDCP on = default), YCbCr 4:4:4 or RGB full | `0x18` | correct | not needed | off (flag) |
| Windows (AMD driver, HDCP on = default), RGB limited | `0x18` | limited RGB | needed | off – use `range_fix=2` |
| Windows (AMD driver, HDCP switched off), YCbCr 4:4:4 | `0x10` | correct | **not** needed | off after ~1 s (content) |
| Windows (AMD driver, HDCP switched off), RGB limited | `0x10` | limited RGB | needed | on |
| Xbox Series X, colour space "Standard" (default), 8 or 12 bit | `0x12` | limited RGB | needed | on |
| Xbox Series X, colour space "PC RGB" | `0x12` | full RGB | **not** needed | off after ~1 s (content, expected; not yet measured) |

The module parameter `range_fix` selects the behaviour:

- `3` (default, flags + content check): like `1`, but the driver also looks at the picture. Limited RGB
  that the card converted as full range can never contain real black (Y ≤ 16) or real white (Y ≥ 235).
  When enough of them appear in 10 frames in a row, the source is full range and the correction is
  switched off until the next stream start (`dmesg`: "content is full scale"; `stats`: "content: full
  scale seen"). The first second of every stream (60 frames, which can be the card's own start-up
  pictures) is ignored, so the auto rule of `1` applies there. A scene without black or white (dark
  grey, a fade-in) proves nothing and stays corrected until black or white appears.
- `1` (flags only): correct only when bits `0x04` and `0x08` are both clear. `0x04` is exact; using
  `0x08` (HDCP) is a rule of thumb – Windows with HDCP usually sends YCbCr or full RGB. It is wrong for
  full-range or YCbCr sources without HDCP (Xbox "PC RGB", Windows with HDCP switched off): black crushed.
- `2` (always): correct every frame. Use this if the source sends limited-range RGB and still reports
  `0x04` or `0x08` (e.g. Windows "RGB 4:4:4 limited" with HDCP). Better: set the source to full RGB or YCbCr 4:4:4.
- `0` (off).

At runtime: the control "Colour Range Correction" (see [above](#picture-controls-and-status)) or
`echo 2 | sudo tee /sys/module/mz0380/parameters/range_fix`;
permanently: `options mz0380 range_fix=2` in `/etc/modprobe.d/mz0380.conf`.

### Colour range in the card (`hw_range`)

The card can expand (or shrink) the range itself – the same setting as "HDMI Color Range" in Elgato's
4K Capture Utility. It costs no CPU time, but it is a fixed setting: like `range_fix=2` it does not
detect what the source sends.

- `0` bypass (default) · `2` expand: for a source that sends **limited RGB** · `1` shrink (the opposite, rarely useful)

Use it instead of the software correction, not together with it:

```sh
echo 0 | sudo tee /sys/module/mz0380/parameters/range_fix
echo 2 | sudo tee /sys/module/mz0380/parameters/hw_range
```

It takes effect at once and stays across format changes. Measured with a black/grey/white pattern from a
limited-RGB source: 29 / 124 / 217 → **15 / 124 / 232** with `hw_range=2` (the software correction gives
exactly 16 / 126 / 235; Elgato's expand factor is slightly smaller). Permanently:
`options mz0380 hw_range=2 range_fix=0` in `/etc/modprobe.d/mz0380.conf`.

## 4:2:2 capture (sharper colour)

By default the driver delivers YUV 4:2:0 (I420): colour has half the resolution in both directions.
With the load-time parameter `yuv422` the card delivers 4:2:2 (full vertical colour resolution, as
most HDMI sources send it) wherever its firmware allows it:

| Mode | Format with `yuv422=1` |
|---|---|
| up to 2160p30, 1440p60, 1080p120 | YUYV 4:2:2 |
| 2160p50/60, 1440p120/144 | I420 (the card's 4:2:2 limit is 69.12 Mpixel/s per quarter of the picture) |

```sh
sudo rmmod mz0380 && sudo modprobe mz0380 yuv422=1     # 2 = UYVY instead of YUYV
```

Permanently: `options mz0380 yuv422=1` in `/etc/modprobe.d/mz0380.conf`. The format follows the
source; after a change between a 4:2:2 and a 4:2:0 mode the application has to reopen the device
(like any resolution change). Costs a little more CPU (about 5 ms per 4K frame) and 33 % more memory bandwidth.

## Running without IOMMU translation

When bus mastering is enabled, the card firmware writes once to bus address `0x60000000`. With the
IOMMU this write is blocked (you will see one harmless `IO_PAGE_FAULT … address=0x60000000` per
function after power-on). Without an IOMMU it would overwrite real memory, so the driver refuses to
load unless both of these kernel parameters are set:

```
memmap=4K$0x60000000 cma=256M@0-4G
```

* `memmap=` keeps the kernel away from the page the card writes to (the driver checks that it is
  reserved and reports the write: `reserved page 0x60000000: 0x00000001 … harmless`). If your
  firmware already reserves that page, it is not needed; the driver checks this itself.
* `cma=` provides physically contiguous memory below 4 GiB for the frame buffers (the card only
  addresses 32 bits; 4 functions × 8 buffers × 6.3 MiB ≈ 203 MiB).
* In config files the `$` usually needs escaping: in `/etc/default/limine` (CachyOS) write `\$`, for
  `/etc/default/grub` the commonly used form is `\\\$`. Check the result with `cat /proc/cmdline`.
* Boot menu editors usually use a US keyboard layout: `@` is Shift+2, `$` is Shift+4.

The module parameter `allow_no_iommu=1` skips the reservation check – **don't**, unless you know what you are doing.

## Live listening (audio)

The card delivers audio in bursts of 2048 frames. PipeWire's default quantum is 1024, so a playback
device that follows the card's clock underruns when you listen live. The installer therefore adds a
WirePlumber rule (`/etc/wireplumber/wireplumber.conf.d/51-mz0380.conf`, WirePlumber 0.5+) that keeps
the quantum at 2048 (42.7 ms) while the card's audio is in use.
The driver also marks the capture as *batch* (the position advances in whole 2048-frame blocks), so
PipeWire wakes on the card's interrupts instead of estimating its clock with a timer. Before that
(up to 2026.12.20.1) live listening on onboard audio still crackled every few seconds.

To listen live:

```sh
pw-loopback -C alsa_input.pci-0000_08_00.0.hdmi-stereo-input
```

(use the node name of your card, see `pactl list short sources`). If it still crackles, check with
`pw-top` whether the card runs at quantum 1024: another program in the same graph asking for a lower
latency (e.g. OBS with the card's audio as a source) pulls the quantum down. Close it, or force 2048 for
the moment with `pw-metadata -n settings 0 clock.force-quantum 2048` (back: `… 0`). Recordings are not
affected either way – only what you hear live.

## Diagnostics

The main function has a read-only counter file. Please include it in bug reports:

```
$ cat /sys/bus/pci/devices/0000:08:00.0/stats
signal 2560x1440@120 flags 0x14
delivered 2400
drop_no_buffer 0
drop_busy 0
range_fix inactive
assembly_us avg 880 max 2033
stripe3 0000:08:00.0 frames 2542 overruns 113 recovered 1
...
```

`delivered`: frames handed to the application; `drop_no_buffer`: lost because the application did
not return its buffers in time; `drop_busy`: lost because the previous frame was still being assembled.
Per stripe, `frames` counts frames from each SoC and `overruns` how often a stripe was replaced before
the other three arrived (a few hundred right after start are normal, the SoCs do not start at the same moment).
`recovered` counts frames whose interrupt was lost and that the driver found through the buffer index;
a few per minute on the main function are normal while audio is running.

## Good to know

* **No suspend / hibernate while the driver is loaded.** The card's SoCs do not survive power state D3
  or a PCI bus reset; afterwards only a full power cycle helps. The driver therefore keeps the card
  awake and refuses system suspend ("suspend is not supported with the MK.1"). Shutdown and reboot are fine.
* After the card was passed to a virtual machine (VFIO), switch the PC off once before using this driver.
* The card's HDMI output (pass-through) works independently of the driver. Its EDID is what your
  graphics card sees, so the monitor connected to the output decides which modes are offered.
* HDCP-protected content (UHD Blu-ray, streaming apps) cannot be captured – as with Elgato's own software.
  An Xbox shows an HDCP warning and refuses to play; the driver keeps running unaffected.
* HDR: the card's EDID does not offer HDR, so sources send SDR. Elgato's Windows software enables HDR
  input only by writing a different EDID into the card; this driver never writes the EDID.
* Not tested yet: interlaced input.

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

This is a hobby project without long-term maintenance; new kernel versions may break the build,
and fixes may take a while. For packaging and broader distribution support, see the
[fork by Nakildias](https://github.com/Nakildias/mz0380). Reports are welcome here as well –
I can test changes with my own card.

## License

GPL-2.0-only. Not affiliated with Elgato/Corsair or YUAN. "Elgato" and "4K60 Pro" are trademarks of their owners.

---

*Developed with Claude (Anthropic). All tests on real hardware were carried out and validated by Vijabei.*
