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
`n64.png` beside the `n64mon` executable so it can be used as the window and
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
