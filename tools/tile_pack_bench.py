#!/usr/bin/env python3
"""Micro-benchmark for the tile-pack packing shapes.

Builds one 1920x1080 synthetic desktop frame (same hue ramp + scrolling
checker family as test_pattern.cpp, frozen at frame 0), cuts it into 1, 4, 8,
16, 32, 64 and per-cell (135) rectangles, compresses each rectangle as its own
zlib level-1 stream (the protocol's per-tile rule), and sends the resulting
payload over a loopback TCP socket. Reports build time, bytes, send time,
throughput, bytes per pixel and the cost ratio (build + send relative to raw
bytes at the measured send throughput).

Usage: python3 tools/tile_pack_bench.py [--width 1920] [--height 1080]
"""
from __future__ import annotations

import argparse
import math
import socket
import struct
import threading
import time
import zlib


def render_pattern(width: int, height: int) -> bytearray:
    out = bytearray(width * height * 4)
    view = memoryview(out)
    for gy in range(height):
        g = gy * 255 // height
        row = bytearray(width * 4)
        for gx in range(width):
            r = gx * 255 // width
            checker = (((gx // 32) + (gy // 32)) & 1) != 0
            b = 200 if checker else 40
            at = gx * 4
            row[at] = b
            row[at + 1] = g
            row[at + 2] = r
            row[at + 3] = 255
        view[gy * width * 4:(gy + 1) * width * 4] = row
    return out


def partitions(width: int, height: int, cell: int, count: int):
    rects = [(0, 0, width, height)]
    while len(rects) < count:
        # Split the largest splittable rectangle along its longer cell span.
        best = -1
        best_area = -1
        for index, (x, y, w, h) in enumerate(rects):
            cw = (w + cell - 1) // cell
            ch = (h + cell - 1) // cell
            if cw * ch < 2:
                continue
            if w * h > best_area:
                best_area = w * h
                best = index
        if best < 0:
            break
        x, y, w, h = rects.pop(best)
        cw = (w + cell - 1) // cell
        ch = (h + cell - 1) // cell
        if cw >= ch and cw >= 2:
            left_cols = cw // 2
            cut = min(w - cell, left_cols * cell)
            cut = max(cell, cut)
            rects.append((x, y, cut, h))
            rects.append((x + cut, y, w - cut, h))
        else:
            top_rows = ch // 2
            cut = min(h - cell, top_rows * cell)
            cut = max(cell, cut)
            rects.append((x, y, w, cut))
            rects.append((x, y + cut, w, h - cut))
    return rects

def collect_region(pixels: bytearray, width: int, rect) -> bytes:
    x, y, w, h = rect
    stride = width * 4
    chunks = []
    for row in range(h):
        at = (y + row) * stride + x * 4
        chunks.append(pixels[at:at + w * 4])
    return b"".join(chunks)


def send_loopback(payload: bytes, repeats: int = 20):
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(("127.0.0.1", 0))
    server.listen(1)
    port = server.getsockname()[1]
    done = threading.Event()

    def drain():
        conn, _ = server.accept()
        with conn:
            while conn.recv(1 << 20):
                pass
        done.set()

    thread = threading.Thread(target=drain, daemon=True)
    thread.start()
    client = socket.create_connection(("127.0.0.1", port))
    times = []
    try:
        for _ in range(repeats):
            start = time.perf_counter()
            client.sendall(payload)
            times.append(time.perf_counter() - start)
    finally:
        client.close()
        server.close()
    thread.join(timeout=2)
    times.sort()
    median = times[len(times) // 2]
    return median, len(payload) / median if median > 0 else 0.0


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--width", type=int, default=1920)
    parser.add_argument("--height", type=int, default=1080)
    args = parser.parse_args()
    width, height = args.width, args.height
    cell = 128
    pixels = render_pattern(width, height)
    raw_bytes = len(pixels)
    print(f"frame {width}x{height} bgra raw={raw_bytes} bytes "
          f"cells={(width + 127) // 128}x{(height + 127) // 128}")
    print("blobs\tcells\tarea%\tbuild_ms\tbytes\tbytes_per_px\tsend_ms\tsend_MBps\tcost_ratio")
    for count in (1, 4, 8, 16, 32, 64, 135):
        rects = partitions(width, height, cell, count)
        start = time.perf_counter()
        total = 0
        for rect in rects:
            region = collect_region(pixels, width, rect)
            packed = zlib.compress(region, 1)
            total += len(packed)
        build = time.perf_counter() - start
        send_s, bps = send_loopback(bytes(total))
        raw_seconds = raw_bytes / bps if bps > 0 else 0.0
        ratio = (build + send_s) / raw_seconds if raw_seconds > 0 else 0.0
        covered = sum(r[2] * r[3] for r in rects)
        print(
            f"{len(rects)}\t{len(rects)}\t{100.0 * covered / (width * height):.1f}\t"
            f"{build * 1000:.2f}\t{total}\t{total / (width * height):.3f}\t"
            f"{send_s * 1000:.3f}\t{bps / 1e6:.1f}\t{ratio:.4f}"
        )


if __name__ == "__main__":
    main()
