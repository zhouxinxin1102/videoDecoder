// SPDX-License-Identifier: MPL-2.0
// Persistent per-stream FFmpeg decoding service. One process hosts many independent
// stream contexts. Binary protocol over stdin/stdout (little endian), no Base64/JSON.
//
// Request : u8 type | u32 stream | u64 id | i64 timestamp | u32 length | payload
//   type 1 OPEN   payload = "h264" | "hevc"   (creates/replaces the stream context)
//   type 2 PACKET payload = one access unit    (id/timestamp identify the source packet)
//   type 3 RESET  drop decoder state (seek); frames pending before reset are discarded
//   type 4 FLUSH  drain delayed/reordered frames
//   type 5 CLOSE  destroy the stream context
// Response: u8 status | u32 stream | u64 id | i64 timestamp | u32 length | payload
//   status 0 FRAME  payload = JPEG for packet `id` (exact source identity, never substituted)
//   status 1 ERROR  payload = message; `id` is the offending packet when known
//   status 2 DONE   acknowledges OPEN/RESET/FLUSH/CLOSE
// Frames are only emitted after a keyframe has been decoded since OPEN/RESET, so a seek
// to a non-random-access point reports errors instead of returning corrupt pictures.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

namespace {
constexpr uint32_t kMaxPayload = 64u << 20;
constexpr int kMaxDim = 8192;

struct Stream {
  const AVCodec *codec = nullptr;
  AVCodecContext *ctx = nullptr;
  AVPacket *pkt = nullptr;
  AVFrame *frame = nullptr;
  std::set<uint64_t> bad;  // packet ids whose decode logged an error
  bool synced = false;  // keyframe seen since OPEN/RESET
  int scale_width = 0;  // 0 = native size
  ~Stream() {
    avcodec_free_context(&ctx);
    av_packet_free(&pkt);
    av_frame_free(&frame);
  }
};

std::map<uint32_t, std::unique_ptr<Stream>> streams;
// libavcodec reports concealed/damaged slices only through the log; a hit while decoding a
// packet marks that packet's id bad so its picture is reported as an error, never emitted.
bool g_decode_error = false;
void log_callback(void *, int level, const char *, va_list) {
  if (level <= AV_LOG_ERROR) g_decode_error = true;
}

bool read_exact(void *buf, size_t n) { return fread(buf, 1, n, stdin) == n; }

void respond(uint8_t status, uint32_t stream, uint64_t id, int64_t ts, const void *data,
             uint32_t len) {
  uint8_t head[1 + 4 + 8 + 8 + 4];
  head[0] = status;
  memcpy(head + 1, &stream, 4);
  memcpy(head + 5, &id, 8);
  memcpy(head + 13, &ts, 8);
  memcpy(head + 21, &len, 4);
  fwrite(head, 1, sizeof head, stdout);
  if (len) fwrite(data, 1, len, stdout);
  fflush(stdout);
}

void error(uint32_t stream, uint64_t id, int64_t ts, const std::string &msg) {
  respond(1, stream, id, ts, msg.data(), static_cast<uint32_t>(msg.size()));
}

bool open_stream(uint32_t sid, const std::string &name) {
  auto s = std::make_unique<Stream>();
  s->codec = avcodec_find_decoder_by_name(name == "hevc" ? "hevc" : name == "h264" ? "h264" : "");
  if (!s->codec) return false;
  s->ctx = avcodec_alloc_context3(s->codec);
  s->ctx->thread_count = 1;
  s->ctx->err_recognition = AV_EF_EXPLODE | AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_AGGRESSIVE;
  s->ctx->max_pixels = kMaxDim * kMaxDim;
  if (avcodec_open2(s->ctx, s->codec, nullptr) < 0) return false;
  s->pkt = av_packet_alloc();
  s->frame = av_frame_alloc();
  streams[sid] = std::move(s);
  return true;
}

// Encode a decoded frame to JPEG using the mjpeg encoder (YUVJ420P).
bool encode_jpeg(AVFrame *f, std::vector<uint8_t> &out, std::string &err) {
  if (f->width < 1 || f->height < 1 || f->width > kMaxDim || f->height > kMaxDim) {
    err = "invalid frame dimensions";
    return false;
  }
  const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
  if (!enc) { err = "mjpeg encoder unavailable"; return false; }
  AVCodecContext *e = avcodec_alloc_context3(enc);
  e->width = f->width;
  e->height = f->height;
  e->pix_fmt = AV_PIX_FMT_YUVJ420P;
  e->time_base = AVRational{1, 25};
  e->flags |= AV_CODEC_FLAG_QSCALE;
  e->global_quality = 3 * FF_QP2LAMBDA;
  e->color_range = AVCOL_RANGE_JPEG;
  if (avcodec_open2(e, enc, nullptr) < 0) {
    avcodec_free_context(&e);
    err = "cannot open mjpeg encoder";
    return false;
  }
  AVFrame *src = f;
  AVFrame *conv = nullptr;
  if (f->format != AV_PIX_FMT_YUVJ420P) {
    conv = av_frame_alloc();
    conv->format = AV_PIX_FMT_YUVJ420P;
    conv->width = f->width;
    conv->height = f->height;
    av_frame_get_buffer(conv, 0);
    SwsContext *sws = sws_getContext(f->width, f->height, static_cast<AVPixelFormat>(f->format),
                                     f->width, f->height, AV_PIX_FMT_YUVJ420P, SWS_BILINEAR,
                                     nullptr, nullptr, nullptr);
    if (!sws) { av_frame_free(&conv); avcodec_free_context(&e); err = "sws init failed"; return false; }
    sws_scale(sws, f->data, f->linesize, 0, f->height, conv->data, conv->linesize);
    sws_freeContext(sws);
    conv->pts = 0;
    src = conv;
  }
  AVFrame *tmpp = av_frame_clone(src);
  AVFrame &tmp = *tmpp;
  tmp.pts = 0;
  tmp.pict_type = AV_PICTURE_TYPE_NONE;
  tmp.quality = e->global_quality;
  tmp.color_range = AVCOL_RANGE_JPEG;
  bool ok = false;
  AVPacket *p = av_packet_alloc();
  int sr = avcodec_send_frame(e, &tmp);
  int rr = sr >= 0 ? avcodec_receive_packet(e, p) : sr;
  if (rr < 0 && sr >= 0) {  // mjpeg may need a flush to emit the packet
    avcodec_send_frame(e, nullptr);
    rr = avcodec_receive_packet(e, p);
  }
  if (rr >= 0) {
    out.assign(p->data, p->data + p->size);
    ok = true;
  } else {
    char b[64];
    av_strerror(rr, b, sizeof b);
    err = std::string("jpeg encode failed: ") + b;
  }
  av_packet_free(&p);
  av_frame_free(&tmpp);
  if (conv) av_frame_free(&conv);
  avcodec_free_context(&e);
  return ok;
}

// Drain every frame currently available. Frame identity comes from the source packet id
// carried through the decoder in pts, so reordered output keeps the right identity.
void drain(uint32_t sid, Stream &s) {
  for (;;) {
    int r = avcodec_receive_frame(s.ctx, s.frame);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
    if (r < 0) { error(sid, 0, 0, "decode error"); return; }
    if ((s.frame->flags & AV_FRAME_FLAG_CORRUPT) || s.frame->decode_error_flags ||
        s.bad.erase(static_cast<uint64_t>(s.frame->pts))) {
      error(sid, static_cast<uint64_t>(s.frame->pts), 0, "corrupt frame dropped");
      av_frame_unref(s.frame);
      continue;
    }
    std::vector<uint8_t> jpeg;
    std::string err;
    uint64_t id = static_cast<uint64_t>(s.frame->pts);
    int64_t ts = s.frame->pkt_dts;
    if (encode_jpeg(s.frame, jpeg, err)) {
      respond(0, sid, id, ts, jpeg.data(), static_cast<uint32_t>(jpeg.size()));
    } else {
      error(sid, id, ts, err);
    }
    av_frame_unref(s.frame);
  }
}

bool is_keyframe(const Stream &s, const uint8_t *d, int n) {
  // Scan Annex-B NAL units for IDR (h264 type 5) / IRAP (hevc types 16..23).
  bool hevc = s.codec->id == AV_CODEC_ID_HEVC;
  for (int i = 0; i + 3 < n; i++) {
    if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && i + 4 < n && d[i + 3] == 1))) {
      int h = i + (d[i + 2] == 1 ? 3 : 4);
      if (h >= n) break;
      if (hevc) {
        int t = (d[h] >> 1) & 0x3f;
        if (t >= 16 && t <= 23) return true;
      } else if ((d[h] & 0x1f) == 5) {
        return true;
      }
    }
  }
  return false;
}
}  // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);
  av_log_set_callback(log_callback);
  uint8_t head[1 + 4 + 8 + 8 + 4];
  std::vector<uint8_t> payload;
  while (read_exact(head, sizeof head)) {
    uint8_t type = head[0];
    uint32_t sid, len;
    uint64_t id;
    int64_t ts;
    memcpy(&sid, head + 1, 4);
    memcpy(&id, head + 5, 8);
    memcpy(&ts, head + 13, 8);
    memcpy(&len, head + 21, 4);
    if (len > kMaxPayload) return 2;
    payload.resize(len);
    if (len && !read_exact(payload.data(), len)) return 2;

    if (type == 1) {
      std::string name(payload.begin(), payload.end());
      if (open_stream(sid, name)) respond(2, sid, id, ts, nullptr, 0);
      else error(sid, id, ts, "cannot open decoder");
      continue;
    }
    auto it = streams.find(sid);
    if (it == streams.end()) { error(sid, id, ts, "unknown stream"); continue; }
    Stream &s = *it->second;
    if (type == 2) {
      if (!s.synced) {
        if (!is_keyframe(s, payload.data(), static_cast<int>(len))) {
          error(sid, id, ts, "no random access point yet");
          continue;
        }
        s.synced = true;
      }
      av_packet_unref(s.pkt);
      s.pkt->data = nullptr;
      if (av_new_packet(s.pkt, static_cast<int>(len)) < 0) { error(sid, id, ts, "oom"); continue; }
      memcpy(s.pkt->data, payload.data(), len);
      s.pkt->pts = static_cast<int64_t>(id);
      s.pkt->dts = ts;
      g_decode_error = false;
      int r = avcodec_send_packet(s.ctx, s.pkt);
      if (r < 0) { error(sid, id, ts, "send_packet failed"); continue; }
      if (g_decode_error) s.bad.insert(id);
      g_decode_error = false;
      drain(sid, s);
      if (g_decode_error) s.bad.insert(id);
    } else if (type == 3 || type == 4) {
      if (type == 4) {
        avcodec_send_packet(s.ctx, nullptr);
        drain(sid, s);
      }
      avcodec_flush_buffers(s.ctx);
      s.synced = false;
      s.bad.clear();
      respond(2, sid, id, ts, nullptr, 0);
    } else if (type == 5) {
      streams.erase(it);
      respond(2, sid, id, ts, nullptr, 0);
    } else {
      error(sid, id, ts, "unknown request");
    }
  }
  return 0;
}
