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

Dependencies are SDL2, SDL2_image, ALSA, Linux V4L2 headers, and FFmpeg
libavformat/libavcodec/libavutil/libswscale development libraries. Recording
requires the SVT-AV1 (libsvtav1) and libopus encoders. Keep
`n64.png` and `menu-font.png` beside the `n64mon` executable so it can be used as the window and
taskbar icon.

## Run

```sh
./n64mon
```

Defaults match the old script:

- video: automatically detected Elgato (`cx231xx`), independent of `/dev/videoN` numbering
- format: 720x480 YUYV, NTSC, 30000/1001 fps
- audio capture: `plughw:CARD=Cx231xxAudio,DEV=0`
- audio playback: `default`

Useful options:

```sh
./n64mon --help
./n64mon --ntsc-j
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

Use `--ntsc-j` to request the Elgato's Japanese NTSC mode (0 IRE black).
If the capture still maps reference black to the wrong Y code, use
`--luma-black N` with the measured black code. This maps the preview's
black to 16 and keeps white at 235. The default is 16 and disables the
remap. HDMI and recorded video do not use this preview adjustment.

## Choosing a capture source

Right-click the video and click a capture device. The menu marks the current
source with `>` and refreshes the device list each time it opens. Click outside
or press Escape to dismiss it. A failed switch leaves the previous source active.
The Elgato remains the default; source selection lasts for the current run.

The MacroSilicon MS2109 HDMI card appears as **HDMI - MacroSilicon USB Video**.
It uses 1280x720 MJPEG at 60 fps, a 16:9 display, progressive frames, and its
PipeWire audio input. The card also advertises 1920x1080 at 60 fps, but in that
mode it sends an empty buffer every other frame, so it really delivers 30 fps;
`--width 1920 --height 1080` selects it anyway.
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

Presentation runs with VSync off so each field is shown at its capture time;
blocking on the display's refresh makes the field pacing judder. The X11
compositor is left enabled. Capture still drains stale buffers and displays the
newest frame. Set `SDL_RENDER_VSYNC=1` to force VSync on; the startup log
reports which mode the renderer is in.

## Recording

Press **R**, or right-click and choose **Start recording (R)**, to save video
while continuing to watch and play. Press R again to finish the file. A red
REC badge shows elapsed time; menus and the badge are excluded from the file.
Recordings go to `~/Videos/n64-YYYY-MM-DD_HHMMSS-NNN.mkv`; existing files are
never overwritten. Switching capture sources or exiting finishes the recording.

The file is Matroska with AV1 video (SVT-AV1, CRF 26, preset 12) and 192 kbit/s
Opus audio, all royalty-free formats. Opus needs a 48000 Hz (or 24000, 16000,
12000, 8000 Hz) `--audio-rate`.
It preserves the capture resolution, display aspect ratio, and the preview's
deinterlacing. Frame timestamps follow the live preview, so dropped preview
frames produce variable frame timing rather than slowing the recording down.
With `--no-audio`, files contain only video. The Elgato recording uses the same
noise-gated audio as playback. HDMI playback stays on native PipeWire loopback;
recording opens a separate shared capture stream for that specific HDMI source.

Encoding and disk writes run on a separate thread with a 64 MiB queue. If it
cannot keep up or a write fails, recording stops with an error instead of
blocking the preview. Matroska is written incrementally, so what reached the
disk stays playable if recording is interrupted; normal stopping flushes the
encoders and adds the seek index and duration.

Startup searches for the Elgato and reports an error if it is absent. Use
`--video DEVICE` to start on another card explicitly.

The menu font is a 16-column atlas of ASCII 32–127 in 10×20 cells. Glyphs must
fit inside each cell, otherwise adjacent letters leak into the text.

For a hardware-independent encoder smoke check, run `make check`. It generates
short synthetic audio/video and video-only recordings in a temporary directory,
checks their streams and timing with ffprobe, and decodes them with ffmpeg.
