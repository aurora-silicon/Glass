#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Writes face-model.h from the YuNet model file.

The model is face_detection_yunet_2023mar.onnx from the OpenCV model zoo
(MIT, Copyright (c) 2020 Shiqi Yu), the file camera-denoise ships in
data/framing. Needs nothing but Python.

    face-model.py face_detection_yunet_2023mar.onnx > face-model.h
"""
import hashlib
import struct
import sys

SHA256 = "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4"


def varint(b, i):
    value = shift = 0
    while True:
        c = b[i]
        i += 1
        value |= (c & 127) << shift
        shift += 7
        if c < 128:
            return value, i


def fields(b):
    i = 0
    while i < len(b):
        key, i = varint(b, i)
        kind = key & 7
        if kind == 0:
            value, i = varint(b, i)
        elif kind == 2:
            size, i = varint(b, i)
            value = b[i:i + size]
            i += size
        elif kind in (1, 5):
            size = 8 if kind == 1 else 4
            value = b[i:i + size]
            i += size
        else:
            raise SystemExit("not an ONNX file")
        yield key >> 3, value


def load(data):
    graph = next(v for f, v in fields(data) if f == 7)
    convs, tensors = [], {}
    for field, value in fields(graph):
        if field == 1:
            names = [v.decode() for f, v in fields(value) if f == 1]
            op = next(v.decode() for f, v in fields(value) if f == 4)
            if op == "Conv":
                convs.append(names)
        elif field == 5:
            name, dims, floats = "", [], ()
            for f, v in fields(value):
                if f == 1:
                    dims.append(v)
                elif f == 8:
                    name = v.decode()
                elif f == 9 and len(v) % 4 == 0:
                    floats = struct.unpack("<%df" % (len(v) // 4), v)
            tensors[name] = (dims, floats)
    return convs, tensors


def main():
    data = open(sys.argv[1], "rb").read()
    if hashlib.sha256(data).hexdigest() != SHA256:
        raise SystemExit("this is not the expected model file")
    convs, tensors = load(data)

    def mix(name):  # [out][in] -> [in][out]
        (outs, ins, _, _), v = tensors[name]
        return [v[o * ins + i] for i in range(ins) for o in range(outs)]

    def kernel(name):  # [channel][3x3] -> [3x3][channel]
        (channels, _, _, _), v = tensors[name]
        return [v[c * 9 + k] for k in range(9) for c in range(channels)]

    # First layer: the picture is grey, so its three colour weights add up.
    first = tensors[convs[0][1]][1]
    out = [first[c * 27 + k] + first[c * 27 + 9 + k] + first[c * 27 + 18 + k]
           for k in range(9) for c in range(16)]
    out += tensors[convs[0][2]][1]

    pairs = [convs[i:i + 2] for i in range(1, len(convs), 2)]
    body, heads = pairs[:14], pairs[14:]
    # Heads come as class, box, object, landmarks, each for the three levels.
    # Landmarks are not used; the order here is by level.
    order = body + [heads[kind * 3 + level] for level in range(3) for kind in range(3)]
    for one, three in order:
        out += mix(one[1])
        out += tensors[one[2]][1]
        out += kernel(three[1])
        out += tensors[three[2]][1]

    words = struct.unpack("<%dI" % len(out), struct.pack("<%df" % len(out), *out))
    print("/* SPDX-License-Identifier: MIT */")
    print("/* Made by face-model.py. YuNet weights, Copyright (c) 2020 Shiqi Yu. */")
    print("static const union {\n\tuint32_t bits[%d];\n\tfloat v[%d];\n} g_FaceModel = { {" % (len(words), len(words)))
    for i in range(0, len(words), 8):
        print("\t" + " ".join("0x%08x," % w for w in words[i:i + 8]))
    print("} };")


if __name__ == "__main__":
    main()
