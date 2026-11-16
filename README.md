# n64mon

A vibecoded tool I use to view n64 output through an old composite capture card. Just for myself really.

# LLM readme

Low-latency N64 capture monitor for a V4L2 video device plus ALSA audio
pass-through. It is meant to replace `../n64mon.sh` without running two
separate `ffplay` processes.

## Build

```sh
make
```

Dependencies are SDL2, SDL2_image, ALSA, and Linux V4L2 headers. Keep
`n64.png` and `menu-font.png` beside the `n64mon` executable so it can be used as the window and
taskbar icon.

## Run

```sh
./n64mon
```

Defaults match the old script:

- video: `/dev/video4`
- format: 720x480 YUYV, NTSC, 30000/1001 fps
- audio capture: `plughw:1,0`
- audio playback: `default`

Useful options:

```sh
./n64mon --help
./n64mon --no-audio
./n64mon --deinterlace 480i
./n64mon --deinterlace 240p
./n64mon --field-order bottom
./n64mon --audio-in hw:1,0
./n64mon --audio-period 128 --audio-buffer 512
./n64mon --audio-out hw:0,0
```

The video loop drains queued V4L2 frames and renders only the newest one, so if
the machine falls behind it should drop stale frames instead of accumulating
input lag. Deinterlacing defaults to auto-detecting the field layout. `240p`
mode uses phase-stable bob deinterlacing by expanding both fields onto the same
output line grid. `480i` mode preserves each field's captured line parity, which
avoids a one-scanline bounce on true interlaced material.

## Choosing a capture source

Right-click the video and click a capture device. The menu marks the current
source with `>` and refreshes the device list each time it opens. Click outside
or press Escape to dismiss it. A failed switch leaves the previous source active.
The Elgato remains the default; source selection lasts for the current run.

The MacroSilicon MS2109 HDMI card appears as **HDMI - MacroSilicon USB Video**.
It uses 1920x1080 MJPEG at a requested 60 fps, a 16:9 display, progressive frames,
and its PipeWire audio input. Actual frame delivery depends on the card and signal.
The Elgato keeps the existing composite capture and deinterlacing settings.
Other V4L2 capture devices are listed too, with video-only 1280x720 presets.
Metadata-only device nodes are excluded.

To start directly with the HDMI card, use its stable device path:

```sh
./n64mon --video /dev/v4l/by-id/usb-MACROSILICON_USB_Video-video-index0
```

Explicit width, height, frame rate, aspect, and audio input options override the
HDMI startup preset. `--no-audio` applies to every source. HDMI audio requires
PipeWire, `pw-loopback`, and the card's enabled input profile.

Presentation requests VSync to prevent display tearing and leaves the X11
compositor enabled. Capture still drains stale buffers and displays the newest
frame. VSync may add up to one display refresh interval of latency; the startup
log reports whether the renderer supports it.
