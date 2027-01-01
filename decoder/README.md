# vdecoder: persistent per-stream JPEG decoding service

Replaces per-GOP `ffprobe`+`ffmpeg` CLI spawns with one long-lived process hosting
independent libavcodec contexts (one per stream id). Binary stdio protocol, no Base64/JSON;
see the header of `vdecoder.cpp`.

- Frame identity: each packet's `id` rides through the decoder in `pts`, so B-frame reordered
  output is returned under the exact source packet id. Frames are never substituted.
- Seek: `RESET` flushes state; packets are refused until a keyframe (IDR/IRAP) arrives.
- OPEN accepts `h264|hevc[;width=N][;quality=Q][;queue=K][;threads=N]`.
  Decode threads default to `0` (FFmpeg auto). Use `threads=1` for single-threaded decode,
  or request up to 32 threads per stream. Frame threading can delay output until more packets
  arrive. Send `FLUSH` at the end of a batch to collect all remaining frames.
- JPEG qscale defaults to 6. Set `quality=3` for the previous default. Full-range 4:2:0
  frames at the requested size can go straight to the JPEG encoder.
- Damaged pictures flagged by FFmpeg are reported under their source packet id. Codec
  failures without a frame id use the protocol's unknown-id marker. At `FLUSH`, any
  submitted packet still without a picture receives an error under its own id.
- Build: `cmake -S decoder -B decoder/build && cmake --build decoder/build`
  (needs libavcodec/libswscale dev packages). The pinned LGPL release build uses
  `bash ffmpeg/build.sh <target>` and requires NASM on x86-64.
- Test: `python3 decoder/test_vdecoder.py` (needs ffmpeg with libx264/libx265, numpy, pillow).

## Known limits / next steps
- libavcodec's HEVC decoder conceals a truncated slice silently; needs source-side integrity checks.
- Open-GOP/CRA leading pictures, parameter sets only earlier in the file, config changes,
  cancellation of in-flight work, bounded queues/backpressure and downscaling are not done yet.
- Not yet wired into Lichtblick (`IterableJpegDecoder.ts` still spawns CLIs) or release packaging.
- Frame timestamp field currently echoes the packet dts supplied by the caller.
