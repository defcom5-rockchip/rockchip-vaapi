# Installation guide — rockchip-vaapi

## System requirements

### Contiguous memory (CMA) — required for 4K

The RK3588 VPU decodes into **physically contiguous** memory (CMA —
Contiguous Memory Allocator), and the Mali GPU also draws compositing buffers
from the same CMA pool. A single 4K NV12 frame is ~12.5 MB and the VP9 decoder
keeps ~10 reference frames in flight (~125–200 MB), so 4K decode **plus** 4K GPU
compositing together need well over the default `cma=256M`.

With only 256 MB CMA, 4K playback in Firefox decodes correctly for a few
seconds and then dies with `NS_ERROR_DOM_MEDIA_FATAL_ERR` and falls back to
software — the VPU can no longer allocate a contiguous buffer once the GPU has
taken its share. (1080p frames are 4× smaller and never hit the limit.)

**Set `cma=512M`** (or higher) on the kernel command line and reboot:

- Armbian / mainline u-boot: edit `/boot/armbianEnv.txt`, add or change
  `extraargs=cma=512M` (append to any existing `extraargs`).
- extlinux: edit the `append` line in `/boot/extlinux/extlinux.conf`, add `cma=512M`.

Verify after reboot:

```bash
cat /proc/cmdline | tr ' ' '\n' | grep cma     # → cma=512M
grep CmaTotal /proc/meminfo                     # → CmaTotal: 524288 kB
```

> The driver's own per-surface buffers come from MPP's DRM allocator (IOMMU-mapped
> system memory, not CMA), so they are not the constraint; the CMA pressure is MPP's decode DPB plus the
> GPU compositor. See `docs/DEVELOPMENT.md` for details.

### The `vgem` kernel module — for AV1 in Chrome and Chromium

From 5.0.0 the driver puts a write fence on the buffers Chrome and Chromium decode AV1 into, so the browser waits for
each picture instead of showing a band of the previous one in demanding scenes (KNOWN-ISSUES KI-16; measured in
Chrome, Chromium takes the same path but was not run). The fence comes
from the kernel's `vgem` module, which has to be loaded before the browser starts (Chromium's GPU sandbox lists the
render nodes when it starts).

On the Plaid Pi images up to Plaid Pi Plus 7.5 the kernel has no `vgem`, and the line below answers "Module vgem not
found". The module for Plaid Pi Plus 7.5 is `vgem-plaid-pi-plus-7.5.zip` on the [5.0.0 release page](https://github.com/defcom5-rockchip/rockchip-vaapi/releases/tag/v5.0.0), with the
steps in [issue #2](https://github.com/defcom5-rockchip/rockchip-vaapi/issues/2#issuecomment-7494384568); install that first.

```bash
sudo modprobe vgem && echo vgem | sudo tee /etc/modules-load.d/vgem.conf   # load it now and at every boot
lsmod | grep '^vgem '                                                    # one line: loaded; then restart the browser
```

If `modprobe` answers "Module vgem not found", the driver itself is installed correctly: the kernel has no `vgem`
module (it was built without `CONFIG_DRM_VGEM`). Armbian's 6.1 vendor kernel for RK3588 is one such kernel in its stable
builds up to 26.11.6; its nightly builds have the module since
[armbian/build#12093](https://github.com/armbian/build/pull/12093). The kernel of every Plaid Pi image up to Plaid Pi
Plus 7.5, which is built from Armbian's, has none either. Plaid Pi Plus 8.0
(2026-12-09) and later have `vgem` in the kernel, loaded at boot on the Mesa Panthor desktop. On another kernel, build the module from that
kernel's source (`CONFIG_DRM_VGEM=m`) or use a kernel that has it. Without `vgem` the driver leaves the fence off and
works as 4.5.0 did, band flicker included; with `RK_VAAPI_LOG` set, its log says `no vgem render node`. Firefox, mpv
and FFmpeg wait for their pictures and do not need it. `RKVA_FENCE=off` turns the fence off.

## Option A: Install from Debian package (recommended)

```bash
sudo apt install ./rockchip-vaapi_7.5.0-1_arm64.deb
```

**Upgrading from 3.x, 4.0.0, 4.5.0, 5.0.0, 5.5.0, 6.0.0 or 7.0.0:** the same command. If an image holds the package (`apt-mark showhold` lists it), add
`--allow-change-held-packages`. Your environment answer (below) carries over; `sudo dpkg-reconfigure rockchip-vaapi`
changes it. From 4.5.0 or older, also load `vgem` (above): the write fence needs it since 5.0.0. Browsers and players
that are running keep the old driver until they are restarted. From 5.5.0, 6.0.0 or 7.0.0 nothing else changes in the installation;
from 5.0.0 the same files and environment, your `vgem` setup stays, and `RKVA_VPP` (5.5.0) is the one new setting (README).

**Chrome and Chromium 160 and newer** decode in hardware only with 5.5.0 or later (KNOWN-ISSUES KI-25): install it
before version 160 reaches you (Chrome 160's stable release is planned for 2027-01-05). It is the same package, with
the same `vgem` step (above) for AV1. A Chromium started with `--in-process-gpu` or `--single-process` needs
`RKVA_VPP=1` (Troubleshooting, below).

**Which MPP do I need?** Every codec decodes with any `librockchip-mpp1` ≥ 1.5.0. Neither Ubuntu, Debian nor Armbian's
repository carries it (or `librga2`): on Ubuntu 24.04 both come from the rockchip-multimedia PPA
(`ppa:jjriek/rockchip-multimedia`, already on Ubuntu-Rockchip images; adding it also brings that PPA's ffmpeg, GStreamer
and mpv builds), and Plaid Pi images include them. `apt-cache policy librockchip-mpp1 librga2` shows what you have. The PPA builds lose frames in VP9 sessions past ~65,536 frames (KI-10). Two more things need Plaid Pi's MPP build on RK3588: 4K60 AV1 in Firefox (otherwise each
early-synced AV1 picture is decoded twice and Firefox cannot keep up, KNOWN-ISSUES KI-14) and clean AV1 last frames in
Chrome/Chromium (KI-15). The minimum is `1.5.0+git20260805.a8b19653+ds-0ubuntu1~rk1+pd32` (patches in its source
package); `+pd33` and later also fix the VP9 reset storm (KI-10). `+pd35` (which also applies AV1 film grain) is published for Ubuntu 24.04 and 26.04 at
https://github.com/defcom5-rockchip/mpp/releases/tag/pd35, and `+pd36` (2026-12-09, Ubuntu 26.04 only; the AV1
decoder idles less in heavy 4K60 scenes), which 5.5.0, 6.0.0, 7.0.0 and 7.5.0 were built and tested with, at
https://github.com/defcom5-rockchip/mpp/releases/tag/pd36:
`sudo apt install ./librockchip-mpp1_…_arm64.deb` (the release notes give the exact file name for each Ubuntu release
and how to go back). The package's `Recommends` only hints at this; the proof that the patched
MPP is in use is the line "deferred refresh available" in an `RK_VAAPI_LOG` log. GStreamer additionally needs
`GST_VA_ALL_DRIVERS=1` (KI-18).

**Which librga do I need?** Any `librga2` gives correct pictures: from 6.0.0 the driver checks the RGA's 10-bit output
and repacks on the CPU when it is wrong (KNOWN-ISSUES KI-28). Nothing has to be installed for that. Only to have 10-bit
pictures converted on the RGA itself, librga must pass the RGA3 10-bit mode on to the kernel:

- Which kind you have: play a 10-bit video with `RK_VAAPI_LOG=/tmp/rk.log` set and look for the `rga:` line.
  `rga: NV15->P010 checked against the CPU repack: the RGA writes P010` means the RGA does it;
  `rga: the RGA wrote packed 10-bit, not P010 …` means this librga does not pass the mode on and the CPU repacks.
- A librga that does: the `librga2` package of `ppa:yi-ding/ubuntu-rock-5b`
  (https://launchpad.net/~yi-ding/+archive/ubuntu/ubuntu-rock-5b), version `2.2.0+git20260725.26a50ef-0ubuntu1~rk1`.
  It is built for **Ubuntu 26.04 ("resolute") on arm64** and tested only there; Plaid Pi images ship this package
  unchanged.
- Ones that do not: Rockchip's prebuilt librga 1.10.3 and the linux-rga-multi builds (tsukumijima/librga-rockchip,
  checked up to v2.2.0-1-20261222).
- **Do not add the whole PPA** (`add-apt-repository`) unless you want its other packages: it also carries FFmpeg, MPP,
  a kernel, Plymouth and more, and apt would upgrade yours to them. Install the one package instead, on Ubuntu 26.04
  arm64:

```sh
wget 'https://launchpad.net/~yi-ding/+archive/ubuntu/ubuntu-rock-5b/+files/librga2_2.2.0+git20260725.26a50ef-0ubuntu1~rk1_arm64.deb'
echo '5e6ea2062542bd56c6bdf294dadfabfdc7367bc7330ed9ec5e060f05da97d8ac  librga2_2.2.0+git20260725.26a50ef-0ubuntu1~rk1_arm64.deb' | sha256sum -c
sudo apt install ./librga2_2.2.0+git20260725.26a50ef-0ubuntu1~rk1_arm64.deb
```

  (The checksum is of the file as published on 2026-12-21; a newer upload has another name, listed on the PPA's page.
  `apt-cache policy librga2` before the install shows the version to go back to.) Restart the player and check the
  `rga:` line again.

This installs `rockchip_drv_video.so` to `/usr/lib/aarch64-linux-gnu/dri/` with the
`panthor`/`panfrost` name links (KI-9), and replaces the older `rockchip-vaapi-driver`
package if you had it. If an image holds the package against upgrades
(`apt-mark showhold`), add `--allow-change-held-packages`. To go back to the old package, use apt too
(`sudo apt install ./rockchip-vaapi-driver_<version>_arm64.deb`); plain `dpkg -i` refuses because the two conflict.

The package sets `LIBVA_DRIVER_NAME`, `LIBVA_DRIVERS_PATH`, `MOZ_DISABLE_RDD_SANDBOX=1`, `MOZ_ENABLE_WAYLAND=1` and
`MOZ_X11_EGL=1` system-wide by default (`/etc/environment.d/60-rockchip-vaapi.conf`, `/etc/profile.d/rockchip-vaapi.sh`).
`MOZ_DISABLE_RDD_SANDBOX=1` turns off the sandbox of Firefox's media process for every user. To opt out:
`sudo dpkg-reconfigure rockchip-vaapi` and answer No.
To uninstall: `sudo apt remove rockchip-vaapi`, and `sudo rm /etc/modules-load.d/vgem.conf` if you added it for the
write fence (5.0.0 and later).

### Self-contained .debs, for distributions without MPP and librga packages

`rockchip-vaapi-bundled` is the same driver with MPP (`+pd36`) and librga linked in. It is for Debian 13 ("trixie"), Debian
testing ("forky") and Ubuntu 26.04 ("resolute"), Armbian included: their own repositories carry neither library.
Releases up to 7.5.0 have no such .debs, so while 7.5.0 is the latest release the link below answers 404. The release
workflow is set up to add one .deb for each of the three to every later release. Pick yours by its codename:

```bash
. /etc/os-release
wget "https://github.com/defcom5-rockchip/rockchip-vaapi/releases/latest/download/rockchip-vaapi-bundled_${VERSION_CODENAME}_arm64.deb"
sudo apt install "./rockchip-vaapi-bundled_${VERSION_CODENAME}_arm64.deb"
```

- It needs a Rockchip vendor (BSP) kernel with `/dev/mpp_service`, like the normal package. For AV1 in Chrome and
  Chromium, load `vgem` too (the write fence: "The `vgem` kernel module", above): without it the driver works, but
  demanding AV1 scenes can show a band of the previous picture.
- It replaces `rockchip-vaapi`; only one of the two can be installed. The environment answer carries over, and
  `sudo dpkg-reconfigure rockchip-vaapi-bundled` changes it.
- If `rockchip-vaapi` is held (`apt-mark showhold`; Plaid Pi images hold it), apt refuses the switch, also with
  `--allow-change-held-packages`, until the removal is spelled out:
  `sudo apt install --allow-change-held-packages "./rockchip-vaapi-bundled_${VERSION_CODENAME}_arm64.deb" rockchip-vaapi-`.
  The hold does not pass to the new package.
- It never uses an installed `librockchip-mpp1` or `librga2`, so their updates don't reach it: a newer MPP comes with a
  newer `rockchip-vaapi-bundled`. If you have both libraries and want to update them yourself, use the normal package.
- `dpkg -l 'rockchip-vaapi*'` shows which one is installed: its line starts with `ii`. To uninstall:
  `sudo apt remove rockchip-vaapi-bundled`, and `sudo rm /etc/modules-load.d/vgem.conf` if you added it.

## Option B: Build and install from source

### 1. Install build dependencies

```bash
sudo apt install gcc pkg-config libva-dev librockchip-mpp-dev librga-dev
```

### 2. Build

```bash
cd /path/to/rockchip-vaapi
make
```

On a release without a `librga-dev` package (Ubuntu 26.04 "resolute" at the time of writing): unpack the headers from the
librga source, write a `librga.pc` whose `Cflags` points at them and whose `Libs` is `-l:librga.so.2` (or pass
`RGA_CFLAGS=… RGA_LIBS=-l:librga.so.2` to make), and build the package with `dpkg-buildpackage -d`; the 4.0.0, 4.5.0,
5.0.0, 5.5.0, 6.0.0, 7.0.0 and 7.5.0 .debs were built that way, with the same linkage a `librga-dev` build gives.

Expected output: `rockchip_drv_video.so` in the project root. Without `librga-dev` the
build stops with a message; `make RGA=no` builds without the RGA paths (10-bit is then
converted on the CPU).

### 3. Install

```bash
sudo make install
# installs to /usr/lib/aarch64-linux-gnu/dri/
```

To install to a custom path:

```bash
sudo install -m 755 rockchip_drv_video.so /your/path/rockchip_drv_video.so
```

## Option C: Build your own Debian package

```bash
# Create orig tarball (exclude build artifacts and debian/)
tar --exclude='rockchip-vaapi/debian' \
    --exclude='rockchip-vaapi/*.so' \
    --exclude='rockchip-vaapi/src/*.o' \
    -czf rockchip-vaapi_7.5.0.orig.tar.gz rockchip-vaapi/

# Build binary package (add -d on a release without librga-dev, see Option B)
cd rockchip-vaapi
dpkg-buildpackage -us -uc -b

# Build source package
dpkg-buildpackage -us -uc -S
```

## Verifying the installation

```bash
# Check the driver file is in place
ls -l /usr/lib/aarch64-linux-gnu/dri/rockchip_drv_video.so

# Verify VA-API sees the driver
LIBVA_DRIVER_NAME=rockchip \
LIBVA_DRIVERS_PATH=/usr/lib/aarch64-linux-gnu/dri \
vainfo
```

Expected `vainfo` output:

```
libva info: VA-API version 1.20.0
libva info: User environment variable requested driver 'rockchip'
libva info: Trying to open /usr/lib/aarch64-linux-gnu/dri/rockchip_drv_video.so
libva info: Found init function __vaDriverInit_1_20
...
VA profile VAProfileH264Main               : VAEntrypointVLD
VA profile VAProfileH264High               : VAEntrypointVLD
VA profile VAProfileHEVCMain               : VAEntrypointVLD
...
```

## Configuring Firefox

### Environment variables (required)

| Variable | Value | Reason |
|----------|-------|--------|
| `LIBVA_DRIVER_NAME` | `rockchip` | Selects this driver |
| `LIBVA_DRIVERS_PATH` | `/usr/lib/aarch64-linux-gnu/dri` | Driver search path |
| `MOZ_DISABLE_RDD_SANDBOX=1` | `1` | Allows RDD process to open `/dev/dri` |

### about:config (required)

Open `about:config` in Firefox and set:

| Key | Value |
|-----|-------|
| `media.hardware-video-decoding.enabled` | `true` |
| `media.ffmpeg.vaapi.enabled` | `true` |
| `media.rdd-ffmpeg.enabled` | `true` |
| `media.hevc.enabled` | `true` (HEVC only: off by default in Firefox on Linux) |

### Permanent launcher

```bash
sudo tee /usr/local/bin/firefox-hw > /dev/null <<'EOF'
#!/bin/sh
export LIBVA_DRIVER_NAME=rockchip
export LIBVA_DRIVERS_PATH=/usr/lib/aarch64-linux-gnu/dri
export MOZ_DISABLE_RDD_SANDBOX=1
exec /usr/bin/firefox "$@"
EOF
sudo chmod +x /usr/local/bin/firefox-hw
```

## Troubleshooting

**`vainfo` reports "driver not found"**
Verify `LIBVA_DRIVER_NAME=rockchip` and that the `.so` exists at
`/usr/lib/aarch64-linux-gnu/dri/rockchip_drv_video.so`.

**Firefox still decodes in software**
While a video plays, `sudo fuser -v /dev/mpp_service` must list Firefox's RDD process; or start Firefox with
`RK_VAAPI_LOG=/tmp/rk-vaapi.log` and look for `mpp_init OK` and `ExportSurfaceHandle` in that file. If neither shows,
verify the three `about:config` keys and that `MOZ_DISABLE_RDD_SANDBOX=1` is set.

**`/dev/dri` permission denied in RDD process**
Add your user to the `video` and `render` groups:
```bash
sudo usermod -aG video,render $USER
```
Then log out and back in (or use `newgrp video`).

**Chrome or Chromium 160 or newer decodes in software**
From version 160 these browsers clear every decode surface through VA-API video processing and give up hardware
decoding when the driver has none; 5.5.0 is the first release that has it (KNOWN-ISSUES KI-25; `vainfo` prints the
driver version). The driver offers it to Chromium only, recognised by the command line of the process that loads
the driver. A Chromium that runs its GPU code inside the browser process (`--in-process-gpu`, `--single-process`) is
not recognised: start it with `RKVA_VPP=1`. With `RK_VAAPI_LOG` set, the log says at load
`vpp: video processing offered` or `not offered`, and why.

**No frames decoded / black screen**
Enable verbose logging by setting `RK_VAAPI_LOG` to a file path:
```bash
LIBVA_DRIVER_NAME=rockchip RK_VAAPI_LOG=/tmp/rk.log MOZ_DISABLE_RDD_SANDBOX=1 firefox
tail -f /tmp/rk.log | grep -E "copied|TIMEOUT|ERROR|failed"
```
Look for errors after `BeginPicture` or `EndPicture`. Missing SPS/PPS or
MPP decode errors will appear there. Without `RK_VAAPI_LOG`, the driver
produces no output (logging is disabled by default for performance).

**4K plays for a few seconds then falls back to software
(`NS_ERROR_DOM_MEDIA_FATAL_ERR`)**
This is CMA exhaustion. The driver log will show frames decoded normally
(`copied=1`, no errors) for ~75 frames then a fatal error with no driver-side
cause — MPP cannot report a failed contiguous allocation through libva.
Increase CMA to `cma=512M` (see *System requirements* above).

Note: on some RK3588 boards the DTB hardcodes the CMA region with a fixed
physical address (`reg` property), which overrides any `cma=` command-line
parameter. If `grep CmaTotal /proc/meminfo` still shows 262144 kB after adding
`cma=512M`, patch the DTB directly:

```bash
sudo cp /boot/dtb/rockchip/rk3588-orangepi-5-plus.dtb \
        /boot/dtb/rockchip/rk3588-orangepi-5-plus.dtb.bak
sudo fdtput -t x /boot/dtb/rockchip/rk3588-orangepi-5-plus.dtb \
        /reserved-memory/cma reg 0x00 0x10000000 0x00 0x20000000
```

Then reboot and verify `grep CmaTotal /proc/meminfo` → `524288 kB`.

## Panthor / Panfrost GPU stacks

libva derives the VA driver name from the render node's kernel driver. On images whose GPU runs on the mainline `panthor` or `panfrost` driver (Armbian vendor kernels with the Panthor backport, kisak Mesa), that name is not `rockchip`. From v2.1.5 the package ships `panthor_drv_video.so` and `panfrost_drv_video.so` symlinks so auto-detection works; on older versions export `LIBVA_DRIVER_NAME=rockchip` (e.g. in `/etc/environment`).

## Checking an export before decode

`cc tests/va-export-before-decode.c -o va-export-before-decode -lva -lva-drm && LIBVA_DRIVER_NAME=rockchip ./va-export-before-decode` — a 10-bit surface must export as `P010` with layers `R16` + `GR32` (the fourcc of DRM_FORMAT_GR1616), pitch
2 × width, before any frame is decoded (KI-8).
