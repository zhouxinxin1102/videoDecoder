// SPDX-License-Identifier: MPL-2.0
const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const path = require("node:path");
const fixture = require("./fixture.json");

const target = process.argv[2] ?? process.platform + "-" + process.arch;
const dir = process.argv[3] ?? path.join(__dirname, "dist", target);
const extension = target.startsWith("win32-") ? ".exe" : "";
const run = (binary, args, input) =>
  execFileSync(path.join(dir, binary + extension), args, {
    input,
    maxBuffer: 8 * 1024 * 1024,
    stdio: ["pipe", "pipe", "pipe"],
  });
for (const [codec, encoded] of Object.entries(fixture)) {
  const data = Buffer.from(encoded, "base64");
  const opts = ["-threads", "1", "-err_detect", "explode", "-max_pixels", "9437184", "-f", codec];
  const frames = JSON.parse(
    run(
      "ffprobe",
      [
        "-v",
        "error",
        ...opts,
        "-show_frames",
        "-show_entries",
        "frame=pkt_pos,pict_type,width,height,key_frame",
        "-of",
        "json",
        "-i",
        "pipe:0",
      ],
      data,
    ),
  ).frames;
  assert.equal(frames.length, 4);
  assert.ok(frames.some((frame) => frame.pict_type === "B"));
  assert.equal(new Set(frames.map((frame) => frame.pkt_pos)).size, 4);
  const jpeg = run(
    "ffmpeg",
    [
      "-v",
      "error",
      "-xerror",
      ...opts,
      "-i",
      "pipe:0",
      "-map",
      "0:v:0",
      "-vf",
      "showinfo=checksum=0",
      "-fps_mode",
      "passthrough",
      "-c:v",
      "mjpeg",
      "-threads",
      "1",
      "-q:v",
      "3",
      "-f",
      "mpjpeg",
      "pipe:1",
    ],
    data,
  );
  assert.equal(jpeg.toString("latin1").match(/Content-type: image\/jpeg/g)?.length, 4);
  console.log("Bundled JPEG smoke passed:", target, codec);
}

// Persistent service: every access unit must come back as a JPEG under its own packet id.
for (const [codec, encoded] of Object.entries(fixture)) {
  const data = Buffer.from(encoded, "base64");
  const packets = JSON.parse(
    run(
      "ffprobe",
      ["-v", "error", "-f", codec, "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", "-i", "pipe:0"],
      data,
    ),
  ).packets.map((p) => data.subarray(Number(p.pos), Number(p.pos) + Number(p.size)));
  const frame = (type, id, payload = Buffer.alloc(0)) => {
    const head = Buffer.alloc(25);
    head.writeUInt8(type, 0);
    head.writeUInt32LE(1, 1);
    head.writeBigUInt64LE(BigInt(id), 5);
    head.writeBigInt64LE(BigInt(id), 13);
    head.writeUInt32LE(payload.length, 21);
    return Buffer.concat([head, payload]);
  };
  const input = Buffer.concat([
    frame(1, 0, Buffer.from(codec)),
    ...packets.map((p, i) => frame(2, i, p)),
    frame(4, 99),
  ]);
  const out = run("vdecoder", [], input);
  const ids = [];
  for (let off = 0; off < out.length; ) {
    const status = out.readUInt8(off);
    const id = Number(out.readBigUInt64LE(off + 5));
    const len = out.readUInt32LE(off + 21);
    const body = out.subarray(off + 25, off + 25 + len);
    assert.notEqual(status, 1, "decoder error: " + body.toString());
    if (status === 0) {
      assert.equal(body.readUInt16BE(0), 0xffd8);
      assert.equal(body.readUInt16BE(body.length - 2), 0xffd9);
      ids.push(id);
    }
    off += 25 + len;
  }
  assert.deepEqual(ids.sort(), packets.map((_, i) => i));
  console.log("Persistent vdecoder smoke passed:", target, codec);
}
