// SPDX-License-Identifier: MPL-2.0
// Persistent per-stream FFmpeg decoding service. One process hosts many independent stream
// contexts, each with its own worker thread and bounded queue. Binary protocol over
// stdin/stdout (little endian), no Base64/JSON.
//
// Request : u8 type | u32 stream | u64 id | i64 timestamp | u32 length | payload
//   1 OPEN    payload "h264|hevc[;width=N][;quality=Q][;queue=K][;threads=N]"  (creates/replaces stream)
//             width   : downscale to at most N px wide, aspect preserved (0/absent = native)
//             quality : JPEG qscale 2..31, lower is better (default 6)
//             queue   : max queued packets before the sender is blocked (default 64)
//             threads : decoder threads 0..32 (default 0 = FFmpeg auto)
//   2 PACKET  one access unit; `id` and `timestamp` identify the source packet
//   3 RESET   cancel queued + in-flight work, drop decoder state (seek / cancellation)
//   4 FLUSH   drain delayed/reordered frames; ids that produced no picture get an ERROR
//   5 CLOSE   destroy the stream
//   6 PARAMS  Annex-B VPS/SPS/PPS to feed before the first keyframe after OPEN/RESET
//             (for parameter sets that are only available earlier in the file)
// Response: u8 status | u32 stream | u64 id | i64 timestamp | u32 length | payload
//   0 FRAME  JPEG for packet `id`, `timestamp` = that packet's timestamp (never substituted)
//   1 ERROR  message; `id` is the offending packet (0xFFFFFFFFFFFFFFFF when not applicable)
//   2 DONE   acknowledges OPEN/RESET/FLUSH/CLOSE/PARAMS
// Backpressure: when a stream's queue is full the reader blocks, so stdin stops draining and
// the sender's pipe write blocks. Nothing is dropped silently.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

namespace {
constexpr uint32_t kMaxPayload = 64u << 20;
constexpr int kMaxDim = 8192;
constexpr uint64_t kNoId = ~0ull;
constexpr size_t kMaxQueueBytes = 256u << 20;

std::mutex g_out;
void respond(uint8_t status, uint32_t stream, uint64_t id, int64_t ts, const void *data,
             uint32_t len) {
  uint8_t head[25];
  head[0] = status;
  memcpy(head + 1, &stream, 4);
  memcpy(head + 5, &id, 8);
  memcpy(head + 13, &ts, 8);
  memcpy(head + 21, &len, 4);
  std::lock_guard<std::mutex> lock(g_out);
  fwrite(head, 1, sizeof head, stdout);
  if (len) fwrite(data, 1, len, stdout);
  fflush(stdout);
}
void error(uint32_t stream, uint64_t id, int64_t ts, const std::string &msg) {
  respond(1, stream, id, ts, msg.data(), static_cast<uint32_t>(msg.size()));
}

enum Type : uint8_t { OPEN = 1, PACKET, RESET, FLUSH, CLOSE, PARAMS };

struct Task {
  uint8_t type;
  uint64_t id;
  int64_t ts;
  uint64_t gen;
  std::vector<uint8_t> payload;
};

bool has_keyframe(bool hevc, const uint8_t *d, int n) {
  // Scan Annex-B NAL units for IDR (h264 type 5) / IRAP (hevc types 16..23).
  for (int i = 0; i + 3 < n; i++) {
    if (d[i] == 0 && d[i + 1] == 0 &&
        (d[i + 2] == 1 || (d[i + 2] == 0 && i + 4 < n && d[i + 3] == 1))) {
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

class Stream {
 public:
  Stream(uint32_t sid, bool hevc, int width, int qscale, size_t queue_limit, int threads)
      : sid_(sid), hevc_(hevc), width_(width), qscale_(qscale), limit_(queue_limit),
        threads_(threads) {}
  ~Stream() { stop(); }

  bool init() {
    const AVCodec *codec = avcodec_find_decoder_by_name(hevc_ ? "hevc" : "h264");
    if (!codec) return false;
    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) return false;
    ctx_->thread_count = threads_;
    ctx_->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
    ctx_->err_recognition = AV_EF_EXPLODE | AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_BUFFER |
                            AV_EF_AGGRESSIVE;
    ctx_->max_pixels = kMaxDim * kMaxDim;
    if (avcodec_open2(ctx_, codec, nullptr) < 0) return false;
    pkt_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!pkt_ || !frame_) return false;
    worker_ = std::thread([this] { run(); });
    return true;
  }

  // Reader-thread API. Blocks (backpressure) while the packet queue is full.
  void submit(Task t) {
    std::unique_lock<std::mutex> lock(m_);
    if (t.type == PACKET) {
      not_full_.wait(lock, [&] {
        return stopping_ || (queue_.size() < limit_ && bytes_ < kMaxQueueBytes) ||
               t.gen != gen_.load();
      });
      if (stopping_) return;
      bytes_ += t.payload.size();
    }
    queue_.push_back(std::move(t));
    not_empty_.notify_one();
  }

  // Cancels everything queued, invalidates in-flight output, then schedules the state reset.
  void reset(uint64_t id, int64_t ts) {
    std::lock_guard<std::mutex> lock(m_);
    queue_.clear();
    bytes_ = 0;
    gen_++;
    queue_.push_back(Task{RESET, id, ts, gen_.load(), {}});
    not_empty_.notify_one();
    not_full_.notify_all();
  }

  uint64_t generation() const { return gen_.load(); }

  // Graceful shutdown on stdin EOF: finish everything already queued before exiting.
  void finish() {
    std::unique_lock<std::mutex> lock(m_);
    idle_.wait(lock, [&] { return stopping_ || (queue_.empty() && !busy_); });
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(m_);
      stopping_ = true;
      gen_++;
      queue_.clear();
      not_empty_.notify_all();
      not_full_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    if (enc_) avcodec_free_context(&enc_);
    if (sws_) sws_freeContext(sws_);
    sws_ = nullptr;
    avcodec_free_context(&ctx_);
    av_packet_free(&pkt_);
    av_frame_free(&frame_);
  }

 private:
  void run() {
    for (;;) {
      Task t;
      {
        std::unique_lock<std::mutex> lock(m_);
        not_empty_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
        if (stopping_) return;
        t = std::move(queue_.front());
        queue_.pop_front();
        busy_ = true;
        bytes_ -= t.type == PACKET ? t.payload.size() : 0;
        not_full_.notify_all();
      }
      handle(t);
      {
        std::lock_guard<std::mutex> lock(m_);
        busy_ = false;
      }
      idle_.notify_all();
    }
  }

  bool stale(const Task &t) const { return t.gen != gen_.load(); }

  void handle(Task &t) {
    switch (t.type) {
      case PACKET:
        if (!stale(t)) packet(t);
        break;
      case PARAMS:
        params_ = std::move(t.payload);
        respond(2, sid_, t.id, t.ts, nullptr, 0);
        break;
      case FLUSH:
        avcodec_send_packet(ctx_, nullptr);
        drain(t.gen);
        // Any packet that never produced a picture (e.g. RASL leading pictures after a CRA
        // random access point) is reported instead of being silently missing.
        for (auto &p : pending_) error(sid_, p.first, p.second, "no picture produced");
        pending_.clear();
        avcodec_flush_buffers(ctx_);
        synced_ = false;
        respond(2, sid_, t.id, t.ts, nullptr, 0);
        break;
      case RESET:
        avcodec_flush_buffers(ctx_);
        pending_.clear();
        synced_ = false;
        respond(2, sid_, t.id, t.ts, nullptr, 0);
        break;
      case CLOSE:
        respond(2, sid_, t.id, t.ts, nullptr, 0);
        break;
      default:
        break;
    }
  }

  void packet(Task &t) {
    if (!synced_ && !has_keyframe(hevc_, t.payload.data(), static_cast<int>(t.payload.size()))) {
      error(sid_, t.id, t.ts, "no random access point yet");
      return;
    }
    // Send out-of-band parameter sets with the first picture so the frame-threaded
    // decoder sees a complete access unit and a single source packet id.
    const size_t prefix = synced_ ? 0 : params_.size();
    av_packet_unref(pkt_);
    int r = av_new_packet(pkt_, static_cast<int>(prefix + t.payload.size()));
    if (r >= 0) {
      if (prefix) memcpy(pkt_->data, params_.data(), prefix);
      memcpy(pkt_->data + prefix, t.payload.data(), t.payload.size());
      pkt_->pts = static_cast<int64_t>(t.id);
      r = avcodec_send_packet(ctx_, pkt_);
    }
    // With frame threading, send_packet can surface a decode error from an earlier
    // packet after accepting this one. FLUSH reports the ids that produced no picture.
    if (r == AVERROR_INVALIDDATA && (ctx_->active_thread_type & FF_THREAD_FRAME)) {
      if (!stale(t)) error(sid_, kNoId, 0, "decode error");
    } else if (r < 0) {
      if (!stale(t)) error(sid_, t.id, t.ts, "send_packet failed");
      return;
    }
    synced_ = true;
    pending_[t.id] = t.ts;
    drain(t.gen);
  }

  void drain(uint64_t gen) {
    for (;;) {
      int r = avcodec_receive_frame(ctx_, frame_);
      if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
      if (r < 0) {
        if (gen == gen_.load()) error(sid_, kNoId, 0, "decode error");
        if (r == AVERROR_INVALIDDATA) continue;
        return;
      }
      uint64_t id = static_cast<uint64_t>(frame_->pts);
      auto it = pending_.find(id);
      if (it == pending_.end()) {
        av_frame_unref(frame_);
        if (gen == gen_.load()) error(sid_, kNoId, 0, "picture has no matching packet");
        continue;
      }
      int64_t ts = it->second;
      pending_.erase(it);
      if (gen != gen_.load()) {  // canceled while decoding: output is no longer wanted
        av_frame_unref(frame_);
        continue;
      }
      if ((frame_->flags & AV_FRAME_FLAG_CORRUPT) || frame_->decode_error_flags) {
        error(sid_, id, ts, "damaged picture dropped");
      } else {
        std::vector<uint8_t> jpeg;
        std::string err;
        if (encode(frame_, jpeg, err))
          respond(0, sid_, id, ts, jpeg.data(), static_cast<uint32_t>(jpeg.size()));
        else
          error(sid_, id, ts, err);
      }
      av_frame_unref(frame_);
    }
  }

  // JPEG encode with optional aspect-preserving downscale. One sws pass also converts
  // pixel format and range, and the encoder context is reused while the size is unchanged.
  bool encode(AVFrame *f, std::vector<uint8_t> &out, std::string &err) {
    if (f->width < 1 || f->height < 1 || f->width > kMaxDim || f->height > kMaxDim) {
      err = "invalid frame dimensions";
      return false;
    }
    int w = f->width, h = f->height;
    if (width_ > 0 && w > width_) {
      h = static_cast<int>((static_cast<int64_t>(f->height) * width_ + f->width / 2) / f->width);
      w = width_;
    }
    w &= ~1;
    h &= ~1;
    if (w < 2 || h < 2) {
      err = "invalid output dimensions";
      return false;
    }
    if (!enc_ || enc_->width != w || enc_->height != h) {
      if (enc_) avcodec_free_context(&enc_);
      const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
      if (!enc) {
        err = "mjpeg encoder unavailable";
        return false;
      }
      enc_ = avcodec_alloc_context3(enc);
      if (!enc_) {
        err = "out of memory";
        return false;
      }
      enc_->width = w;
      enc_->height = h;
      enc_->pix_fmt = AV_PIX_FMT_YUVJ420P;
      enc_->time_base = AVRational{1, 25};
      enc_pts_ = 0;
      enc_->flags |= AV_CODEC_FLAG_QSCALE;
      enc_->global_quality = qscale_ * FF_QP2LAMBDA;
      enc_->color_range = AVCOL_RANGE_JPEG;
      if (avcodec_open2(enc_, enc, nullptr) < 0) {
        avcodec_free_context(&enc_);
        err = "cannot open mjpeg encoder";
        return false;
      }
    }
    AVFrame *input = f;
    AVFrame *converted = nullptr;
    // YUV420P and YUVJ420P have the same plane layout. Only full-range input
    // can go straight to the JPEG encoder without a range conversion.
    const bool full_range_420 = f->format == AV_PIX_FMT_YUVJ420P ||
                                (f->format == AV_PIX_FMT_YUV420P &&
                                 f->color_range == AVCOL_RANGE_JPEG);
    if (f->width == w && f->height == h && full_range_420) {
      input->format = enc_->pix_fmt;
      input->color_range = enc_->color_range;
    } else {
      const auto source_format = full_range_420 ? AV_PIX_FMT_YUVJ420P
                                                : static_cast<AVPixelFormat>(f->format);
      sws_ = sws_getCachedContext(sws_, f->width, f->height, source_format,
                                  w, h, enc_->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
      if (!sws_) {
        err = "sws init failed";
        return false;
      }
      converted = av_frame_alloc();
      if (!converted) {
        err = "out of memory";
        return false;
      }
      converted->format = enc_->pix_fmt;
      converted->width = w;
      converted->height = h;
      converted->color_range = enc_->color_range;
      if (av_frame_get_buffer(converted, 0) < 0) {
        av_frame_free(&converted);
        err = "out of memory";
        return false;
      }
      int rows = sws_scale(sws_, f->data, f->linesize, 0, f->height,
                           converted->data, converted->linesize);
      if (rows != h) {
        av_frame_free(&converted);
        err = "sws conversion failed";
        return false;
      }
      input = converted;
    }
    input->pts = enc_pts_++;
    input->pict_type = AV_PICTURE_TYPE_I;
    input->quality = enc_->global_quality;
    AVPacket *p = av_packet_alloc();
    int r = p ? avcodec_send_frame(enc_, input) : AVERROR(ENOMEM);
    if (r >= 0) r = avcodec_receive_packet(enc_, p);
    if (r >= 0) {
      out.assign(p->data, p->data + p->size);
    } else {
      char b[64];
      av_strerror(r, b, sizeof b);
      err = std::string("jpeg encode failed: ") + b;
    }
    av_packet_free(&p);
    av_frame_free(&converted);
    return r >= 0;
  }

  const uint32_t sid_;
  const bool hevc_;
  const int width_;
  const int qscale_;
  const size_t limit_;
  const int threads_;
  AVCodecContext *ctx_ = nullptr;
  AVCodecContext *enc_ = nullptr;
  SwsContext *sws_ = nullptr;
  AVPacket *pkt_ = nullptr;
  AVFrame *frame_ = nullptr;
  std::vector<uint8_t> params_;
  std::map<uint64_t, int64_t> pending_;  // worker-thread only: submitted id -> timestamp
  bool synced_ = false;
  int64_t enc_pts_ = 0;

  std::mutex m_;
  std::condition_variable not_empty_, not_full_, idle_;
  bool busy_ = false;
  std::deque<Task> queue_;
  size_t bytes_ = 0;
  bool stopping_ = false;
  std::atomic<uint64_t> gen_{0};
  std::thread worker_;
};

bool read_exact(void *buf, size_t n) { return fread(buf, 1, n, stdin) == n; }

int option(const std::string &spec, const char *key, int def, int lo, int hi) {
  std::string k = std::string(";") + key + "=";
  size_t p = spec.find(k);
  if (p == std::string::npos) return def;
  long v = strtol(spec.c_str() + p + k.size(), nullptr, 10);
  return v < lo ? lo : v > hi ? hi : static_cast<int>(v);
}
}  // namespace

int main() {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  av_log_set_level(AV_LOG_ERROR);
  std::map<uint32_t, std::unique_ptr<Stream>> streams;
  uint8_t head[25];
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
    std::vector<uint8_t> payload(len);
    if (len && !read_exact(payload.data(), len)) return 2;

    if (type == OPEN) {
      std::string spec(payload.begin(), payload.end());
      std::string codec = spec.substr(0, spec.find(';'));
      if (codec != "h264" && codec != "hevc") {
        error(sid, id, ts, "unsupported codec");
        continue;
      }
      streams.erase(sid);
      auto s = std::make_unique<Stream>(sid, codec == "hevc", option(spec, "width", 0, 0, kMaxDim),
                                        option(spec, "quality", 6, 2, 31),
                                        static_cast<size_t>(option(spec, "queue", 64, 1, 4096)),
                                        option(spec, "threads", 0, 0, 32));
      if (!s->init()) {
        error(sid, id, ts, "cannot open decoder");
        continue;
      }
      streams[sid] = std::move(s);
      respond(2, sid, id, ts, nullptr, 0);
      continue;
    }
    auto it = streams.find(sid);
    if (it == streams.end()) {
      error(sid, id, ts, "unknown stream");
      continue;
    }
    Stream &s = *it->second;
    switch (type) {
      case PACKET:
      case PARAMS:
      case FLUSH:
        s.submit(Task{type, id, ts, s.generation(), std::move(payload)});
        break;
      case RESET:
        s.reset(id, ts);
        break;
      case CLOSE:
        streams.erase(it);
        respond(2, sid, id, ts, nullptr, 0);
        break;
      default:
        error(sid, id, ts, "unknown request");
    }
  }
  for (auto &entry : streams) entry.second->finish();
  streams.clear();
  return 0;
}
