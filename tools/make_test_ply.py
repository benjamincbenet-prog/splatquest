#!/usr/bin/env python3
"""Write a synthetic 3DGS .ply (full SH3, 248 bytes/splat) for load testing.

Scene: a checkered floor disc, a ring of colored spheres, and a dome of sky
splats, stored Y-down like COLMAP/Inria output.

  make_test_ply.py out.ply --splats 1500000     (~370 MB)
"""
import argparse
import math
import random
import struct
import sys

PROPS = (["x", "y", "z", "nx", "ny", "nz", "f_dc_0", "f_dc_1", "f_dc_2"]
         + [f"f_rest_{i}" for i in range(45)]
         + ["opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"])
SH_C0 = 0.28209479177387814


def dc(c):
    return (c - 0.5) / SH_C0


def logit(a):
    return math.log(a / (1 - a))


def splat(rng, n):
    kind = rng.random()
    if kind < 0.45:  # floor disc, 8 m radius
        r = 8 * math.sqrt(rng.random())
        t = rng.random() * math.tau
        x, z, y = r * math.cos(t), r * math.sin(t), 0.0
        check = (math.floor(x) + math.floor(z)) % 2
        col = (0.85, 0.85, 0.8) if check else (0.25, 0.3, 0.35)
        s = (0.03, 0.004, 0.03)
    elif kind < 0.85:  # ring of 8 spheres
        k = rng.randrange(8)
        a = k / 8 * math.tau
        cx, cz, cy, rad = 3.5 * math.cos(a), 3.5 * math.sin(a), 0.8, 0.6
        u, v = rng.uniform(-1, 1), rng.random() * math.tau
        w = math.sqrt(1 - u * u)
        x, y, z = cx + rad * w * math.cos(v), cy + rad * u, cz + rad * w * math.sin(v)
        hue = k / 8
        col = tuple(0.5 + 0.45 * math.cos(math.tau * (hue + o)) for o in (0, 1 / 3, 2 / 3))
        s = (0.02, 0.02, 0.006)
    else:  # sky dome
        u, v = rng.random(), rng.random() * math.tau
        w = math.sqrt(1 - u * u)
        x, y, z = 20 * w * math.cos(v), 20 * u, 20 * w * math.sin(v)
        col = (0.35 + 0.3 * u, 0.5 + 0.3 * u, 0.9)
        s = (0.4, 0.4, 0.4)
    j = 0.03
    col = tuple(min(0.99, max(0.01, c + rng.uniform(-j, j))) for c in col)
    rest = [rng.uniform(-0.05, 0.05) for _ in range(45)]
    q = [rng.gauss(0, 1) for _ in range(4)]
    qn = math.sqrt(sum(c * c for c in q)) or 1
    return ([x, -y, z, 0, 0, 0] + [dc(c) for c in col] + rest
            + [logit(0.9)] + [math.log(c) for c in s] + [c / qn for c in q])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--splats", type=int, default=1_500_000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    rec = struct.Struct("<" + "f" * len(PROPS))
    header = ("ply\nformat binary_little_endian 1.0\n"
              f"element vertex {a.splats}\n"
              + "".join(f"property float {p}\n" for p in PROPS)
              + "end_header\n").encode()
    with open(a.out, "wb") as f:
        f.write(header)
        buf = bytearray()
        for i in range(a.splats):
            buf += rec.pack(*splat(rng, i))
            if len(buf) > 8 << 20:
                f.write(buf)
                buf.clear()
                print(f"\r{i + 1:,}/{a.splats:,}", end="", file=sys.stderr)
        f.write(buf)
    print(f"\nwrote {a.out}", file=sys.stderr)


if __name__ == "__main__":
    main()
