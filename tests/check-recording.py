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
        assert [s['codec_name'] for s in streams] == (['h264'] if mode else ['h264', 'aac'])
        assert streams[0]['display_aspect_ratio'] == '4:3'
        assert streams[0]['width'] == 320 and streams[0]['height'] == 240
        assert 2.95 < float(streams[0]['duration']) < 3.1
        video_packets = [p for p in probe['packets'] if p['stream_index'] == 0]
        assert len(video_packets) == 180
        assert all(int(a['dts']) < int(b['dts']) for a, b in zip(video_packets, video_packets[1:]))
        if not mode:
            assert abs(float(streams[0]['duration']) - float(streams[1]['duration'])) < 0.06
            assert streams[1]['channels'] == 2
        subprocess.run(['ffmpeg', '-v', 'error', '-xerror', '-i', filename,
                        '-enc_time_base', 'demux', '-fps_mode', 'passthrough', '-f', 'null', '-'], check=True)
    print('Recording checks passed: H.264/AAC, video-only, timestamps, aspect, decode, and unique filenames.')
