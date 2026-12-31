#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Benchmark: persistent service vs. the previous per-GOP ffprobe+ffmpeg CLI approach."""
import os, subprocess, sys, tempfile, time
import test_vdecoder as T
import test_vdecoder_extra as E

W, H, N, KEY, CAMS = 1280, 720, 120, 30, 4
d = tempfile.mkdtemp()
packets, _ = T.make_fixture("h264", d, "b.h264", w=W, h=H, n=N, keyint=KEY)
gops = [list(range(i, min(i + KEY, N))) for i in range(0, N, KEY)]
raw = [b"".join(packets[i] for i in g) for g in gops]

def old_cli():
    t = time.time()
    for r in raw:
        p = os.path.join(d, "g.h264"); open(p, "wb").write(r)
        subprocess.run(["ffprobe", "-v", "error", "-threads", "1", "-f", "h264", "-show_frames",
                        "-show_entries", "frame=pkt_pos,pict_type", "-of", "json", "-i", "pipe:0"],
                       input=r, capture_output=True, check=True)
        subprocess.run(["ffmpeg", "-v", "error", "-threads", "1", "-f", "h264", "-i", "pipe:0",
                        "-fps_mode", "passthrough", "-c:v", "mjpeg", "-q:v", "3", "-f", "mpjpeg",
                        "pipe:1"], input=r, capture_output=True, check=True)
    return time.time() - t

def new_service(cams, spec="h264"):
    svc = T.Service()
    for c in range(cams):
        E.open_stream(svc, c + 1, spec)
    t = time.time()
    for i in range(N):
        for c in range(cams):
            svc.send(2, c + 1, i, i, packets[i])
    for c in range(cams):
        svc.send(4, c + 1)
    done = frames = 0
    while done < cams:
        r = svc.recv()
        if r[0] == 2: done += 1
        elif r[0] == 0: frames += 1
    el = time.time() - t
    assert frames == N * cams
    svc.p.stdin.close()
    return el

old = old_cli()
print(f"{W}x{H}, {N} frames, GOP {KEY}")
print(f"old per-GOP CLI (ffprobe+ffmpeg), 1 cam : {old:6.2f}s  {N/old:7.1f} fps")
one = new_service(1)
print(f"new persistent service, 1 cam           : {one:6.2f}s  {N/one:7.1f} fps  ({old/one:.1f}x)")
four = new_service(CAMS)
print(f"new persistent service, {CAMS} cams parallel : {four:6.2f}s  {N*CAMS/four:7.1f} fps total")
half = new_service(1, "h264;width=640")
print(f"new service, 1 cam, downscale to 640    : {half:6.2f}s  {N/half:7.1f} fps")
print(f"cores: {os.cpu_count()}")
