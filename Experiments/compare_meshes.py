#!/usr/bin/env python3
"""Compare two preview meshes of the same STEP file (binary STL from MESH_OUT=...).

Prints one JSON line: triangle counts, surface areas, open (unshared) edges after welding,
and the sampled distance between the two surfaces as a fraction of the model's diagonal.
With --png, also renders both side by side (flat shaded, isometric) for a visual check.

usage: compare_meshes.py A.stl B.stl [--png out.png] [--labels A,B]
needs: numpy scipy pillow
"""
import json
import sys

import os

import numpy as np
from scipy.spatial import cKDTree

SAMPLES = int(os.environ.get("SAMPLES", "200000"))


def load(path):
    with open(path, "rb") as f:
        f.seek(80)
        n = int(np.frombuffer(f.read(4), "<u4")[0])
        rec = np.frombuffer(f.read(n * 50), dtype=np.dtype([("n", "<f4", 3), ("v", "<f4", (3, 3)), ("a", "<u2")]))
    return rec["v"].astype(np.float64)


def areas(t):
    return 0.5 * np.linalg.norm(np.cross(t[:, 1] - t[:, 0], t[:, 2] - t[:, 0]), axis=1)


def sample(t, n, rng):
    a = areas(t)
    if a.sum() <= 0:
        return np.zeros((0, 3))
    idx = rng.choice(len(t), size=n, p=a / a.sum())
    r1, r2 = rng.random(n), rng.random(n)
    s = np.sqrt(r1)
    tri = t[idx]
    return (1 - s)[:, None] * tri[:, 0] + (s * (1 - r2))[:, None] * tri[:, 1] + (s * r2)[:, None] * tri[:, 2]


def open_edges(t, diag):
    q = np.round(t.reshape(-1, 3) / (diag * 1e-6)).astype(np.int64)
    _, vid = np.unique(q, axis=0, return_inverse=True)
    f = vid.reshape(-1, 3)
    e = np.sort(np.concatenate([f[:, [0, 1]], f[:, [1, 2]], f[:, [2, 0]]]), axis=1)
    e = e[e[:, 0] != e[:, 1]]
    _, counts = np.unique(e, axis=0, return_counts=True)
    return int((counts == 1).sum())


def render(t, size, lo, hi):
    # Isometric view: rotate so (1,1,1) faces the camera.
    az, el = np.radians(45), np.radians(35.264)
    rz = np.array([[np.cos(az), -np.sin(az), 0], [np.sin(az), np.cos(az), 0], [0, 0, 1]])
    rx = np.array([[1, 0, 0], [0, np.cos(el), -np.sin(el)], [0, np.sin(el), np.cos(el)]])
    rot = rx @ np.array([[1, 0, 0], [0, 0, 1], [0, -1, 0]]) @ rz
    c = (lo + hi) / 2
    scale = 0.9 * size / np.linalg.norm(hi - lo)
    p = (t - c) @ rot.T * scale
    p[..., 0] += size / 2
    p[..., 1] = size / 2 - p[..., 1]
    n = np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0])
    nn = np.linalg.norm(n, axis=1)
    ok = nn > 0
    shade = np.abs(n[:, 2]) / np.where(ok, nn, 1)
    img = np.full((size, size), 255.0)
    zb = np.full((size, size), -np.inf)
    for tri, s in zip(p[ok], shade[ok]):
        x0, y0 = np.floor(tri[:, :2].min(0)).astype(int)
        x1, y1 = np.ceil(tri[:, :2].max(0)).astype(int)
        x0, y0, x1, y1 = max(x0, 0), max(y0, 0), min(x1, size - 1), min(y1, size - 1)
        if x0 > x1 or y0 > y1:
            continue
        xs, ys = np.meshgrid(np.arange(x0, x1 + 1) + 0.5, np.arange(y0, y1 + 1) + 0.5)
        (ax, ay, az_), (bx, by, bz), (cx, cy, cz) = tri
        d = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
        if abs(d) < 1e-12:
            continue
        w0 = ((by - cy) * (xs - cx) + (cx - bx) * (ys - cy)) / d
        w1 = ((cy - ay) * (xs - cx) + (ax - cx) * (ys - cy)) / d
        w2 = 1 - w0 - w1
        inside = (w0 >= 0) & (w1 >= 0) & (w2 >= 0)
        z = w0 * az_ + w1 * bz + w2 * cz
        sub = zb[y0:y1 + 1, x0:x1 + 1]
        win = inside & (z > sub)
        sub[win] = z[win]
        img[y0:y1 + 1, x0:x1 + 1][win] = 60 + 170 * s
    return img


def main():
    args = sys.argv[1:]
    a_path, b_path = args[0], args[1]
    png = args[args.index("--png") + 1] if "--png" in args else None
    labels = args[args.index("--labels") + 1].split(",") if "--labels" in args else ["A", "B"]
    A, B = load(a_path), load(b_path)
    pts = np.concatenate([A.reshape(-1, 3), B.reshape(-1, 3)])
    lo, hi = pts.min(0), pts.max(0)
    diag = float(np.linalg.norm(hi - lo))
    rng = np.random.default_rng(0)
    sa, sb = sample(A, SAMPLES, rng), sample(B, SAMPLES, rng)
    # Distance from each surface's samples to the other's dense samples: an upper bound on the
    # true surface distance, accurate to about the sample spacing.
    dab = cKDTree(sb).query(sa)[0] if len(sb) else np.array([np.inf])
    dba = cKDTree(sa).query(sb)[0] if len(sa) else np.array([np.inf])
    out = {
        labels[0] + "_triangles": len(A), labels[1] + "_triangles": len(B),
        labels[0] + "_area": float(areas(A).sum()), labels[1] + "_area": float(areas(B).sum()),
        labels[0] + "_open_edges": open_edges(A, diag), labels[1] + "_open_edges": open_edges(B, diag),
        "diag": diag,
        f"{labels[0]}_to_{labels[1]}_p99": float(np.percentile(dab, 99) / diag),
        f"{labels[1]}_to_{labels[0]}_p99": float(np.percentile(dba, 99) / diag),
        f"{labels[0]}_to_{labels[1]}_max": float(dab.max() / diag),
        f"{labels[1]}_to_{labels[0]}_max": float(dba.max() / diag),
    }
    print(json.dumps(out))
    if png:
        from PIL import Image
        size = 520
        left, right = render(A, size, lo, hi), render(B, size, lo, hi)
        Image.fromarray(np.hstack([left, np.full((size, 8), 0.0), right]).astype(np.uint8)).save(png)


if __name__ == "__main__":
    main()
