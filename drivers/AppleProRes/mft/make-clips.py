#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Clips and reference pictures for mft-decode-test.exe, made with ffmpeg: make-clips.py OUT_DIR

NAME.ref holds, for each picture that has to come, width, height (32 bits each) and P010 out of ffmpeg's decoder. The way to
4:2:0 is written here a second time on purpose, so that it checks the plug-in's.
"""
import pathlib
import struct
import subprocess
import sys

import numpy as np

FFMPEG = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y"]
# H.273 code points -> Media Foundation's numbers (mfobjects.h)
SDR = (2, 5, 1)         # BT.709, BT.709, BT.709
SD = (5, 5, 2)          # SMPTE 170M, BT.709, BT.601
HDR = (9, 15, 4)        # BT.2020, ST 2084, BT.2020 (10 bits)

TAGS = {SDR: ("bt709", "bt709", "bt709"), SD: ("smpte170m", "bt709", "smpte170m"), HDR: ("bt2020", "smpte2084", "bt2020nc")}


def run(*args):
    subprocess.run([*FFMPEG, *map(str, args)], check=True)


def encode(path, size, frames, profile, pixels="yuv422p10le", extra=(), tags=("smpte170m", "bt709", "smpte170m"), field="prog"):
    colours = "setparams=color_primaries={}:color_trc={}:colorspace={}:field_mode={}".format(*tags, field)
    run("-f", "lavfi", "-i", f"testsrc2=size={size[0] + size[0] % 2}x{size[1] + size[1] % 2}:rate=24", "-frames:v", frames,
        "-vf", f"noise=alls=6:allf=t,format={pixels},crop={size[0]}:{size[1]}:0:0:exact=1,{colours}", "-c:v", "prores_ks", "-profile:v", profile, *extra, path)


def planes(path, size, select=None):
    """ffmpeg's pictures as float numbers of 10 bits: a list of (Y, Cb, Cr)."""
    name = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=pix_fmt", "-of", "csv=p=0", str(path)],
                          check=True, capture_output=True, text=True).stdout.strip().strip(",")
    depth = 12 if "12" in name else 10
    wide = "444" in name
    raw = subprocess.run([*FFMPEG, "-i", str(path), "-fps_mode", "passthrough", "-f", "rawvideo",
                          "-pix_fmt", f"yuv{'444' if wide else '422'}p{depth}le", "-"], check=True, capture_output=True).stdout
    data = np.frombuffer(raw, "<u2").astype(np.float64) / (1 << (depth - 10))
    out, at = [], 0
    sizes = size if isinstance(size, list) else None
    while at < len(data):
        w, h = sizes[len(out)] if sizes else size
        c = w if wide else (w + 1) // 2
        y = data[at:at + w * h].reshape(h, w)
        at += w * h
        u = data[at:at + c * h].reshape(h, c)
        at += c * h
        v = data[at:at + c * h].reshape(h, c)
        at += c * h
        out.append((y, u, v))
    return out, wide


def even(plane, axis):
    return plane if plane.shape[axis] % 2 == 0 else np.concatenate([plane, np.take(plane, [-1], axis)], axis)


def p010(picture, wide):
    y, u, v = picture
    y = even(even(y, 0), 1)
    chroma = []
    for c in (u, v):
        if wide:                                        # 1 2 1 around the left one of each pair
            c = even(c, 1)
            left = np.concatenate([c[:, :1], c[:, :-1]], 1)
            right = np.concatenate([c[:, 1:], c[:, -1:]], 1)
            c = ((left + 2 * c + right) / 4)[:, ::2]
        c = even(c, 0)
        chroma.append((c[::2] + c[1::2]) / 2)           # midway between two rows
    both = np.stack(chroma, 2).reshape(chroma[0].shape[0], -1)
    pixels = [np.clip(np.floor(p + 0.5), 0, 1023).astype("<u2") << 6 for p in (y, both)]
    return struct.pack("<II", y.shape[1], y.shape[0]) + b"".join(p.tobytes() for p in pixels)


def frames_of(path):
    """Where every packet of the file begins."""
    text = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "packet=pos", "-of", "csv=p=0", str(path)],
                          check=True, capture_output=True, text=True).stdout
    return [int(line.strip(",")) for line in text.split()]


def main():
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True)
    lines = []

    def clip(name, size, colours, refs, expect="play", at=0, count=None):
        if refs:
            (out / f"{name}.ref").write_bytes(b"".join(refs))
        lines.append(" ".join(map(str, (name, expect, at, *size, len(refs) if count is None else count, *colours, len(refs)))))

    def plain(name, size, frames, profile, colours, pixels="yuv422p10le", extra=(), check=True):
        path = out / f"{name}.mov"
        encode(path, size, frames, profile, pixels, extra, TAGS[colours])
        refs = []
        if check:
            pictures, wide = planes(path, size)
            refs = [p010(p, wide) for p in pictures]
            assert len(refs) == frames
        clip(name, size, colours, refs, count=frames)
        return path

    plain("hq", (480, 272), 12, 3, SDR)
    for name, profile in (("proxy", 0), ("lt", 1), ("standard", 2)):
        plain(name, (256, 144), 3, profile, SD)
    plain("4444", (256, 144), 3, 4, SD, "yuv444p10le")
    plain("4444xq", (256, 144), 3, 5, SD, "yuv444p10le")
    plain("alpha", (256, 144), 3, 4, SD, "yuva444p10le", ("-alpha_bits", "16"))
    plain("odd", (321, 183), 3, 4, SD, "yuv444p10le")
    plain("hdr", (256, 144), 3, 3, HDR)
    plain("uhd", (3840, 2160), 3, 2, SDR, check=False)

    encode(out / "interlaced.mov", (640, 360), 3, 3, extra=("-flags", "+ildct"), field="tff")
    clip("interlaced", (640, 360), SDR, [], "refuse")

    # Frame 2 says it is another frame's kind of data, frame 4 has a slice table that runs out of the frame.
    path = plain("damaged", (256, 144), 7, 3, SD)
    lines.pop()
    pictures, wide = planes(path, (256, 144))
    data, at = bytearray(path.read_bytes()), frames_of(path)
    data[at[2] + 4:at[2] + 8] = b"junk"
    header = at[4] + 8 + int.from_bytes(data[at[4] + 8:at[4] + 10], "big")
    table = header + (data[header] >> 3)
    data[table:table + 8] = b"\xff" * 8
    path.write_bytes(data)
    clip("damaged", (256, 144), SD, [p010(p, wide) for i, p in enumerate(pictures) if i not in (2, 4)], at=2)

    # Two sizes in one track.
    encode(out / "a.mov", (256, 144), 3, 3)
    encode(out / "b.mov", (480, 272), 3, 3)
    (out / "list").write_text("file a.mov\nfile b.mov\n")
    run("-f", "concat", "-i", out / "list", "-c", "copy", out / "resize.mov")
    refs = [p010(p, wide) for name, size in (("a", (256, 144)), ("b", (480, 272))) for p in planes(out / f"{name}.mov", size)[0]]
    clip("resize", (256, 144), SD, refs, at=3)
    for name in ("a.mov", "b.mov", "list"):
        (out / name).unlink()
    (out / "clips.txt").write_text("\n".join(lines) + "\n")


main()
