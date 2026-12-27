#!/usr/bin/env python3
"""Pack a clip for the TempoTec V1 Bad Apple player.

The V1 has a 240x320 RGB565 panel, a single MIPS32 core and no hardware video
decoder. Bad Apple is a high-contrast silhouette clip, so the picture is kept
as one bit per pixel (white/black), compressed per frame with zlib and shown
one frame at a time on the framebuffer. Audio is a small stereo MP3 decoded on
the same core.

Outputs:
  <prefix>.bv   BAV1 container: 24-byte header, uint32 frame offset table and
                one zlib stream per frame. Each frame inflates to
                stride * height bytes, MSB first, 1 = white.
  <prefix>.mp3  MP3 audio, 44.1 kHz stereo 56 kbps by default.

Usage:
  python3 tools/pack_badapple.py source.mp4 out/badapple
Requires python3, numpy and ffmpeg in PATH.
"""
import argparse
import os
import struct
import subprocess
import sys
import zlib

import numpy as np

MAGIC = b"BAV1"
HEADER = struct.Struct("<4sIIIII")  # magic, width, height, fps, frames, stride


def read_frames(path, width, height, fps):
    vf = f"fps={fps},scale={width}:{height}:flags=bicubic,format=gray"
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-i", path,
        "-vf", vf, "-pix_fmt", "gray", "-f", "rawvideo", "-",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    frame_bytes = width * height
    while True:
        buf = proc.stdout.read(frame_bytes)
        if not buf or len(buf) < frame_bytes:
            break
        yield np.frombuffer(buf, dtype=np.uint8).reshape(height, width)
    proc.stdout.close()
    if proc.wait() != 0:
        sys.exit(f"ffmpeg failed to read video from {path}")


def main():
    ap = argparse.ArgumentParser(description="Pack Bad Apple for the TempoTec V1")
    ap.add_argument("input", help="source video (mp4/avi/mkv...)")
    ap.add_argument("prefix", help="output prefix: <prefix>.bv and <prefix>.mp3")
    ap.add_argument("--width", type=int, default=320)
    ap.add_argument("--height", type=int, default=240)
    ap.add_argument("--fps", type=int, default=20)
    ap.add_argument("--threshold", type=int, default=128)
    ap.add_argument("--sr", type=int, default=44100)
    ap.add_argument("--audio-bitrate", default="56k")
    ap.add_argument("--no-verify", action="store_true")
    args = ap.parse_args()

    if args.width % 8 != 0:
        sys.exit("--width must be a multiple of 8")
    if not os.path.exists(args.input):
        sys.exit(f"no such file: {args.input}")

    stride = (args.width + 7) // 8
    frame_bytes = stride * args.height
    expected_out = stride * args.height

    print(f"[badapple] reading {args.width}x{args.height} @ {args.fps} fps from {args.input}")
    blocks = []
    for frame in read_frames(args.input, args.width, args.height, args.fps):
        bits = np.packbits(frame > args.threshold, axis=1).tobytes()
        assert len(bits) == expected_out
        blocks.append(zlib.compress(bits, 9))

    if not blocks:
        sys.exit("no frames read")
    frames = len(blocks)
    print(f"[badapple] {frames} frames, compressed video {sum(len(b) for b in blocks) / 1e6:.2f} MB")

    data_start = HEADER.size + 4 * (frames + 1)
    offsets = [data_start]
    for block in blocks:
        offsets.append(offsets[-1] + len(block))

    vid_path = args.prefix + ".bv"
    os.makedirs(os.path.dirname(os.path.abspath(vid_path)), exist_ok=True)
    with open(vid_path, "wb") as f:
        f.write(HEADER.pack(MAGIC, args.width, args.height, args.fps, frames, stride))
        f.write(struct.pack(f"<{frames + 1}I", *offsets))
        for block in blocks:
            f.write(block)
    print(f"[badapple] wrote {vid_path}: {os.path.getsize(vid_path)} bytes")

    if not args.no_verify:
        with open(vid_path, "rb") as f:
            data = f.read()
        magic, w, h, fps, n, st = HEADER.unpack_from(data, 0)
        assert (magic, w, h, fps, n, st) == (MAGIC, args.width, args.height, args.fps, frames, stride)
        offs = struct.unpack_from(f"<{n + 1}I", data, HEADER.size)
        assert offs[0] == data_start and offs[-1] == len(data)
        for i, block in enumerate(blocks):
            out = zlib.decompress(data[offs[i]:offs[i + 1]])
            assert len(out) == frame_bytes
        print("[badapple] verify OK")

    pcm_path = args.prefix + ".mp3"
    audio_cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", args.input,
        "-vn", "-c:a", "libmp3lame", "-b:a", args.audio_bitrate,
        "-ar", str(args.sr), "-ac", "2", pcm_path,
    ]
    r = subprocess.run(audio_cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"ffmpeg audio failed: {(r.stderr or '').strip()}")
    print(f"[badapple] wrote {pcm_path}: {os.path.getsize(pcm_path)} bytes")


if __name__ == "__main__":
    main()
