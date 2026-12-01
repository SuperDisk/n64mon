#!/usr/bin/env python3
"""Verify the real recording pipeline without a video device or sound server."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

binary = Path(__file__).with_name('recording-smoke').resolve()
with tempfile.TemporaryDirectory(prefix='n64mon-recording-') as directory:
    environment = dict(os.environ, HOME=directory)
    for mode in ([], ['video-only']):
        with tempfile.TemporaryFile(mode='w+') as log:
            result = subprocess.run([str(binary), *mode], env=environment,
                                    text=True, stdout=subprocess.PIPE, stderr=log)
            if result.returncode:
                log.seek(0)
                raise RuntimeError(log.read())
        filename = result.stdout.strip()
        probe = json.loads(subprocess.check_output([
            'ffprobe', '-v', 'error', '-show_streams', '-show_packets', '-of', 'json', filename]))
        streams = probe['streams']
        assert filename.endswith('.mkv')
        assert [s['codec_name'] for s in streams] == (['av1'] if mode else ['av1', 'opus'])
        assert streams[0]['display_aspect_ratio'] == '4:3'
        assert streams[0]['width'] == 320 and streams[0]['height'] == 240
        def duration(index):
            # Matroska has no per-stream duration field, and ffprobe cannot
            # always tell a packet's length, so measure the timestamps.
            times = [float(p['pts_time']) for p in probe['packets'] if p['stream_index'] == index]
            return max(times) - min(times) + (0.020 if index else 1 / 60)
        assert 2.95 < duration(0) < 3.1
        video_packets = [p for p in probe['packets'] if p['stream_index'] == 0]
        assert len(video_packets) == 180
        assert all(int(a['dts']) < int(b['dts']) for a, b in zip(video_packets, video_packets[1:]))
        if not mode:
            assert abs(duration(0) - duration(1)) < 0.06
            assert streams[1]['channels'] == 2
        subprocess.run(['ffmpeg', '-v', 'error', '-xerror', '-i', filename,
                        '-enc_time_base', 'demux', '-fps_mode', 'passthrough', '-f', 'null', '-'], check=True)
    print('Recording checks passed: AV1/Opus, video-only, timestamps, aspect, decode, and unique filenames.')
