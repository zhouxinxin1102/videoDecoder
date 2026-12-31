#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Tests for v2 features: exact timestamps, downscale, cancellation, backpressure,
parameter sets supplied out of band, open-GOP random access, all-intra, long GOP."""
import io, os, struct, sys, tempfile, time
import numpy as np
from PIL import Image
sys.argv = sys.argv[:1] + sys.argv[1:2]
import test_vdecoder as T


def nal_types(packet, hevc):
    out, i, n = [], 0, len(packet)
    while i + 3 < n:
        if packet[i] == 0 and packet[i + 1] == 0 and packet[i + 2] == 1:
            h = packet[i + 3]
            out.append(((h >> 1) & 0x3F) if hevc else (h & 0x1F))
            i += 3
        else:
            i += 1
    return out


def split_nals(packet):
    starts = []
    i = 0
    while i + 3 < len(packet):
        if packet[i:i + 3] == b"\x00\x00\x01":
            starts.append(i if i == 0 or packet[i - 1] != 0 else i - 1)
            i += 3
        else:
            i += 1
    starts.append(len(packet))
    return [packet[a:b] for a, b in zip(starts, starts[1:])]


def strip_params(packet, hevc):
    params, rest = b"", b""
    for nal in split_nals(packet):
        t = nal_types(nal, hevc)[0]
        if (hevc and t in (32, 33, 34)) or (not hevc and t in (7, 8)):
            params += nal
        else:
            rest += nal
    return params, rest


def open_stream(svc, sid, spec):
    svc.send(1, sid, payload=spec.encode())
    r = svc.recv()
    assert r[0] == 2, r


def run(svc, sid, packets, ids, tss=None):
    for i in ids:
        svc.send(2, sid, i, (tss or {}).get(i, i), packets[i])
    svc.send(4, sid)
    return svc.until_done()


def test_timestamps_and_downscale(d):
    codec = "h264"
    packets, ref = T.make_fixture(codec, d, "ds.h264")
    svc = T.Service()
    open_stream(svc, 1, "h264;width=160;quality=4")
    tss = {i: 1_000_000 + i * 40_000 for i in range(T.N)}
    res = run(svc, 1, packets, range(T.N), tss)
    frames = [r for r in res if r[0] == 0]
    assert sorted(r[2] for r in frames) == list(range(T.N))
    for r in frames:
        assert r[3] == tss[r[2]], "timestamp must be the source packet's timestamp"
        im = Image.open(io.BytesIO(r[4]))
        assert im.size == (160, 120), im.size  # aspect ratio preserved
        small = np.asarray(Image.fromarray(ref[r[2]]).resize((160, 120), Image.BILINEAR)).astype(int)
        assert np.abs(np.asarray(im.convert("L")).astype(int) - small).mean() < 8
    print("timestamps exact and downscale 320x240 -> 160x120 OK")
    svc.p.stdin.close()


def test_cancel(d):
    packets, ref = T.make_fixture("h264", d, "c.h264", n=120, keyint=24)
    svc = T.Service()
    open_stream(svc, 1, "h264")
    for i in range(120):
        svc.send(2, 1, i, i, packets[i])
    svc.send(3, 1, 777, 0)  # cancel everything queued / in flight
    while True:
        r = svc.recv()
        if r[0] == 2 and r[2] == 777:
            break
    time.sleep(0.5)
    assert svc.q.empty(), "output continued after cancellation was acknowledged"
    # The context is reusable and decodes correctly after cancellation.
    res = run(svc, 1, packets, range(48, 120))
    got = sorted(r[2] for r in res if r[0] == 0)
    assert got == list(range(48, 120)), got
    for r in res:
        if r[0] == 0:
            T.check_frame(ref, r[2], r[4], "post-cancel")
    print("cancellation OK (nothing emitted after ack; context reusable)")
    svc.p.stdin.close()


def test_backpressure(d):
    # Tiny queue: sender blocks instead of the service buffering unbounded input.
    packets, ref = T.make_fixture("h264", d, "b.h264", n=96, keyint=24)
    svc = T.Service()
    open_stream(svc, 1, "h264;queue=2")
    res = run(svc, 1, packets, range(96))
    got = sorted(r[2] for r in res if r[0] == 0)
    assert got == list(range(96)), len(got)
    print("backpressure (queue=2) OK: all 96 frames, none dropped")
    svc.p.stdin.close()


def test_params_out_of_band(d):
    for codec in ("h264", "hevc"):
        hevc = codec == "hevc"
        packets, ref = T.make_fixture(codec, d, f"p.{codec}")
        params, rest = strip_params(packets[0], hevc)
        assert params and rest
        svc = T.Service()
        open_stream(svc, 1, codec)
        # Without parameter sets the stripped keyframe cannot produce a correct picture.
        svc.send(2, 1, 0, 0, rest)
        svc.send(4, 1)
        res = svc.until_done()
        assert not [r for r in res if r[0] == 0], "decoded without parameter sets?"
        # With out-of-band parameter sets (from earlier in the file) it decodes exactly.
        svc.send(6, 1, 0, 0, params)
        assert svc.recv()[0] == 2
        mod = list(packets)
        mod[0] = rest
        res = run(svc, 1, mod, range(T.N))
        got = sorted(r[2] for r in res if r[0] == 0)
        assert got == list(range(T.N)), (codec, got)
        for r in res:
            if r[0] == 0:
                T.check_frame(ref, r[2], r[4], codec + " params")
        print(f"{codec}: out-of-band parameter sets OK")
        svc.p.stdin.close()


def test_open_gop_cra(d):
    packets, ref = T.make_fixture("hevc", d, "og.hevc", open_gop=True, keyint=12, n=60)
    cras = [i for i in range(13, 60) if any(16 <= t <= 23 for t in nal_types(packets[i], True))]
    assert cras, "fixture has no mid-stream IRAP"
    start = cras[0]
    svc = T.Service()
    open_stream(svc, 1, "hevc")
    res = run(svc, 1, packets, range(start, 60))
    frames = {r[2] for r in res if r[0] == 0}
    errors = {r[2] for r in res if r[0] == 1}
    submitted = set(range(start, 60))
    assert frames | errors == submitted, "every submitted packet must end in a frame or an error"
    assert not frames & errors
    for r in res:
        if r[0] == 0:
            T.check_frame(ref, r[2], r[4], "open-gop")
    print(f"open-GOP start at IRAP {start}: {len(frames)} exact frames, "
          f"{len(errors)} undecodable leading pictures reported (none substituted)")
    svc.p.stdin.close()


def test_all_intra_and_long_gop(d):
    for name, kw in (("all-intra", dict(keyint=1, bframes=0)), ("long-gop", dict(keyint=250))):
        packets, ref = T.make_fixture("h264", d, f"{name}.h264", **kw)
        svc = T.Service()
        open_stream(svc, 1, "h264")
        res = run(svc, 1, packets, range(T.N))
        got = sorted(r[2] for r in res if r[0] == 0)
        assert got == list(range(T.N)), (name, got)
        for r in res:
            if r[0] == 0:
                T.check_frame(ref, r[2], r[4], name)
        print(f"{name}: OK")
        svc.p.stdin.close()


def test_config_change(d):
    # Resolution change mid-stream: concatenate two streams with different sizes.
    a, ra = T.make_fixture("h264", d, "a1.h264", w=320, h=240, n=24)
    b, rb = T.make_fixture("h264", d, "a2.h264", w=256, h=192, n=24)
    svc = T.Service()
    open_stream(svc, 1, "h264")
    pk = a + b
    res = run(svc, 1, pk, range(48))
    got = sorted(r[2] for r in res if r[0] == 0)
    assert got == list(range(48)), got
    sizes = {r[2]: Image.open(io.BytesIO(r[4])).size for r in res if r[0] == 0}
    assert all(sizes[i] == (320, 240) for i in range(24))
    assert all(sizes[i] == (256, 192) for i in range(24, 48))
    print("configuration change mid-stream OK (320x240 -> 256x192)")
    svc.p.stdin.close()


if __name__ == "__main__":
    d = tempfile.mkdtemp()
    test_timestamps_and_downscale(d)
    test_cancel(d)
    test_backpressure(d)
    test_params_out_of_band(d)
    test_open_gop_cra(d)
    test_all_intra_and_long_gop(d)
    test_config_change(d)
    print("EXTRA PASSED")
