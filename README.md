# avmcv710

A Linux kernel driver for the **AVerMedia ExtremeCap U3 (CV710)**, USB ID
`07ca:0710`. It exposes uncompressed HDMI video as a standard V4L2
`YUYV` capture device and embedded stereo audio as an ALSA capture device.
Use it directly in OBS, FFmpeg, or any other V4L2 application.

## Install

You need GNU Make, a compiler compatible with your kernel, and the matching
kernel development package. The build uses the checked-in headers. The target
kernel needs V4L2 and ALSA PCM support.

**DKMS** rebuilds the module after kernel upgrades. Install your distribution's
DKMS package, then run:

```sh
sudo make dkms-install
sudo modprobe avmcv710
```

For a manual installation against the running kernel:

```sh
make KDIR="/lib/modules/$(uname -r)/build"
sudo make KDIR="/lib/modules/$(uname -r)/build" install
sudo depmod -a
sudo modprobe avmcv710
```

If Secure Boot enforces module signatures, follow your distribution's procedure
to sign the module and enroll the signing key. Close video and audio capture
clients before replacing a loaded module.

## Capture in OBS

1. Connect the CV710 over USB 3 and set your HDMI source to **1920×1080 at
   60 Hz**.
2. Add a **Video Capture Device (V4L2)** in OBS. Select **AVerMedia ExtremeCap
   U3 (CV710)** and the **YUYV** format.
3. Add the **AVMCV710** audio device as an **Audio Input Capture** source.
   Start with 48 kHz audio if your HDMI source offers it.
4. For a more responsive preview, start with OBS source buffering disabled.
   Set the OBS project's FPS to 60 separately if you want 60 fps output.

Capture follows the HDMI input resolution. Reopen the OBS source after an HDMI
resolution change to refresh the capture buffers. Before the driver detects
the input, the advertised format defaults to 1920×1080.

## Check the device

Use the video node printed by `v4l2-ctl --list-devices` in place of
`/dev/videoN`. Close OBS before running the video capture test.

```sh
v4l2-ctl --list-devices
v4l2-ctl -d /dev/videoN --list-formats-ext
v4l2-ctl -d /dev/videoN --stream-mmap --stream-count=120 --stream-to=/dev/null
arecord -D hw:CARD=AVMCV710 -f S16_LE -r 48000 -c 2 -d 5 capture.wav
v4l2-ctl -d /dev/videoN --log-status
journalctl -k -b --no-pager | tail -60
```

On one Fedora system running Linux 7.3.6, the driver passed 1080p60 and 720p60
capture, HDMI signal loss and recovery, and 48 kHz audio capture. The driver
also returned to idle after the last capture client closed. The full hardware
matrix is tracked in [UPSTREAMING.md](UPSTREAMING.md).

## Module options

| Option | Default | Effect |
| --- | --- | --- |
| `avm_audio` | `1` | Register the AVMCV710 ALSA capture device |
| `avm_audio_index` | `-1` | Assign an ALSA card index automatically |
| `avm_audio_id` | `AVMCV710` | Set the ALSA card ID |
| `cvx8897` | `0` | Enable hardware half-rate conversion when set to `1`, for source modes with a supported table |
| `auto_reset` | `0` | Allow the watchdog to queue a USB reset for a silent stream when set to `1` |

To remove a DKMS installation, close capture clients and run
`sudo make dkms-remove` from this checkout.

## Project notes

- **Official Windows driver compatibility notice:** Using third-party drivers carries a chance that your CV710 will stop working with the official AVerMedia driver on Windows. In particular, earlier versions of the bootstrap table replayed AT88SC CryptoMemory challenges that permanently decrement the chip's non-volatile authentication counters to `0x00`, irreversibly preventing the official Windows/macOS driver from recognizing the card. Current builds remove all AT88SC commands, though there is still a chance the official driver on Windows may stop working with the device. Use at your own risk.
- The FPGA passes through the source raster. Resize output in OBS or another
  application. Clients that handle `V4L2_EVENT_SOURCE_CHANGE` can release and
  reallocate their buffers when the raster changes.
- The driver draws standby messages when it loses signal or the HDMI raster
  differs from the active capture format. The ALSA endpoint supplies timed
  silence when HDMI audio is unavailable.
- For a standalone preview or protocol reference, see the companion
  [cv710userspace](https://github.com/0kogg/cv710userspace) project.
- See the [driver documentation](Documentation/admin-guide/media/avmcv710.rst),
  [development log](docs/DEVLOG.md), and [bootstrap notes](docs/BOOTSTRAP.md).

## Legal

This is an independent interoperability project. AVerMedia has no
affiliation with the project and has not authorized or endorsed it.
The AVerMedia and ExtremeCap names identify the supported hardware.

The driver was developed from observed USB traffic and vendor-driver
behavior. Its generated initialization data includes the capture device's
EDID and recorded hardware commands. The standby messages use original
project artwork. Capture is supported over unencrypted HDMI.

The driver is licensed under the [GNU General Public License, version
2](LICENSE) and comes without warranty. Load and use it at your own risk.
