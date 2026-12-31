# vdecoder: persistent per-stream JPEG decoding service

Replaces per-GOP `ffprobe`+`ffmpeg` CLI spawns with one long-lived process hosting
independent libavcodec contexts (one per stream id). Binary stdio protocol, no Base64/JSON;
see the header of `vdecoder.cpp`.

- Frame identity: each packet's `id` rides through the decoder in `pts`, so B-frame reordered
  output is returned under the exact source packet id. Frames are never substituted.
- Seek: `RESET` flushes state; packets are refused until a keyframe (IDR/IRAP) arrives.
- Damaged data: decoder error-log hits mark the packet id bad and it is reported as an error.
- Build: `cmake -S decoder -B decoder/build && cmake --build decoder/build`
  (needs libavcodec/libswscale dev packages; release builds should link the pinned LGPL FFmpeg).
- Test: `python3 decoder/test_vdecoder.py` (needs ffmpeg with libx264/libx265, numpy, pillow).

## Known limits / next steps
- libavcodec's HEVC decoder conceals a truncated slice silently; needs source-side integrity checks.
- Open-GOP/CRA leading pictures, parameter sets only earlier in the file, config changes,
  cancellation of in-flight work, bounded queues/backpressure and downscaling are not done yet.
- Not yet wired into Lichtblick (`IterableJpegDecoder.ts` still spawns CLIs) or release packaging.
- Frame timestamp field currently echoes the packet dts supplied by the caller.
