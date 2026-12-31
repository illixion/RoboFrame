// Animated JPEG XL, one frame at a time.
//
//   jxlframes probe FILE
//       One JSON line about the file. A still is recognised from its header; an
//       animation's frame headers are walked for its length, without decoding.
//   jxlframes frames FILE RATE PLAYS MAX_FRAMES THREADS
//       Raw rgb24 frames on stdout at the constant rate RATE ("30/1"), ready
//       for ffmpeg's rawvideo demuxer. Each output frame is the picture on
//       screen at that instant, so a long-held frame repeats and a too-fast one
//       is dropped. PLAYS repeats the animation; MAX_FRAMES (0 = no limit) ends
//       the output early, and with it the decoding.
//
// djxl writes an animation only once every frame is decoded, all of it in
// memory. This holds one frame, plus a small clip's frames when it repeats.
// Transparency is flattened onto black, as the server does for stills.

#include <jxl/decode.h>
#include <jxl/thread_parallel_runner.h>

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

namespace {

// A repeated clip whose decoded frames fit in this is decoded once.
constexpr uint64_t kReplayBudget = 128ull << 20;
constexpr size_t kReadChunk = 256 << 10;
// Shown for this long when no frame of an animation has a duration.
constexpr double kDefaultFrameSeconds = 0.1;

int Fail(const char* what) {
  fprintf(stderr, "jxlframes: %s\n", what);
  return 1;
}

// A decoder fed from a file as it asks for more.
class Reader {
 public:
  Reader(const char* path, int events, int threads) : file_(fopen(path, "rb")), dec_(JxlDecoderCreate(nullptr)) {
    if (threads > 1) {
      runner_ = JxlThreadParallelRunnerCreate(nullptr, threads);
      JxlDecoderSetParallelRunner(dec_, JxlThreadParallelRunner, runner_);
    }
    JxlDecoderSubscribeEvents(dec_, events);
  }
  ~Reader() {
    JxlDecoderDestroy(dec_);
    if (runner_) JxlThreadParallelRunnerDestroy(runner_);
    if (file_) fclose(file_);
  }
  bool ok() const { return file_ && dec_; }
  JxlDecoder* decoder() { return dec_; }

  JxlDecoderStatus Next() {
    for (;;) {
      JxlDecoderStatus status = JxlDecoderProcessInput(dec_);
      if (status != JXL_DEC_NEED_MORE_INPUT) return status;
      if (ended_) return JXL_DEC_ERROR;  // truncated
      size_t kept = JxlDecoderReleaseInput(dec_);
      if (kept) memmove(input_.data(), input_.data() + size_ - kept, kept);
      input_.resize(kept + kReadChunk);
      size_t got = fread(input_.data() + kept, 1, kReadChunk, file_);
      size_ = kept + got;
      JxlDecoderSetInput(dec_, input_.data(), size_);
      if (got < kReadChunk) {
        ended_ = true;
        JxlDecoderCloseInput(dec_);
      }
    }
  }

 private:
  FILE* file_;
  JxlDecoder* dec_;
  void* runner_ = nullptr;
  std::vector<uint8_t> input_;
  size_t size_ = 0;
  bool ended_ = false;
};

struct Info {
  JxlBasicInfo basic{};
  std::vector<uint32_t> ticks;  // per frame; empty for a still
  uint64_t total = 0;

  // Whether the durations are usable; if not, every frame gets the default.
  bool timed() const { return total > 0 && basic.animation.tps_numerator > 0; }
  double TickSeconds() const {
    return timed() ? double(basic.animation.tps_denominator) / basic.animation.tps_numerator : kDefaultFrameSeconds;
  }
  uint64_t Ticks(size_t frame) const { return timed() ? ticks[frame] : 1; }
  uint64_t Total() const { return timed() ? total : ticks.size(); }
};

bool Scan(const char* path, Info* info) {
  Reader reader(path, JXL_DEC_BASIC_INFO | JXL_DEC_FRAME, 1);
  if (!reader.ok()) return false;
  for (;;) {
    switch (reader.Next()) {
      case JXL_DEC_BASIC_INFO:
        if (JxlDecoderGetBasicInfo(reader.decoder(), &info->basic) != JXL_DEC_SUCCESS) return false;
        if (!info->basic.have_animation) return true;
        break;
      case JXL_DEC_FRAME: {
        JxlFrameHeader header;
        if (JxlDecoderGetFrameHeader(reader.decoder(), &header) != JXL_DEC_SUCCESS) return false;
        info->ticks.push_back(header.duration);
        info->total += header.duration;
        break;
      }
      case JXL_DEC_SUCCESS:
        return true;
      default:
        return false;
    }
  }
}

int Probe(const char* path) {
  Info info;
  if (!Scan(path, &info)) return Fail("not a readable JPEG XL file");
  // The rate at which every frame starts on a tick.
  uint64_t num = 0, den = 1;
  if (info.ticks.size() > 1) {
    if (info.timed()) {
      uint64_t step = 0;
      for (uint32_t t : info.ticks) step = std::gcd(step, uint64_t(t));
      num = info.basic.animation.tps_numerator;
      den = info.basic.animation.tps_denominator * step;
      uint64_t common = std::gcd(num, den);
      num /= common;
      den /= common;
    } else {
      num = uint64_t(1 / kDefaultFrameSeconds + 0.5);
    }
  }
  printf("{\"animated\":%s,\"width\":%u,\"height\":%u,\"frames\":%zu,\"duration\":%.6f,"
         "\"rateNum\":%" PRIu64 ",\"rateDen\":%" PRIu64 "}\n",
         info.ticks.size() > 1 ? "true" : "false", info.basic.xsize, info.basic.ysize,
         info.ticks.size(), info.ticks.empty() ? 0.0 : info.Total() * info.TickSeconds(), num, den);
  return 0;
}

// RGBA to RGB over black, in place.
void Flatten(std::vector<uint8_t>* pixels, bool premultiplied) {
  uint8_t* out = pixels->data();
  const uint8_t* in = pixels->data();
  const size_t count = pixels->size() / 4;
  for (size_t i = 0; i < count; ++i, in += 4, out += 3) {
    const unsigned alpha = premultiplied ? 255 : in[3];
    for (int c = 0; c < 3; ++c) out[c] = (in[c] * alpha + 127) / 255;
  }
  pixels->resize(count * 3);
}

class Output {
 public:
  Output(double rate, uint64_t max) : rate_(rate), max_(max) {}
  bool full() const { return max_ && written_ >= max_; }
  // Shows `frame` until `end` seconds. False once the reader is gone.
  bool Until(const std::vector<uint8_t>& frame, double end) {
    // The margin keeps rounding from moving a frame that ends on a tick.
    while (!full() && written_ < end * rate_ - 1e-6) {
      if (fwrite(frame.data(), 1, frame.size(), stdout) != frame.size()) return false;
      ++written_;
    }
    return true;
  }

 private:
  double rate_;
  uint64_t max_;
  uint64_t written_ = 0;
};

int Frames(const char* path, double rate, uint64_t plays, uint64_t max_frames, int threads) {
  Info info;
  if (!Scan(path, &info) || info.ticks.empty()) return Fail("not a readable JPEG XL animation");
  const bool alpha = info.basic.alpha_bits > 0;
  const JxlPixelFormat format = {alpha ? 4u : 3u, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
  const uint64_t decoded = uint64_t(info.basic.xsize) * info.basic.ysize * 3 * info.ticks.size();
  const bool keep = plays > 1 && decoded <= kReplayBudget;
  const double tick = info.TickSeconds();

  std::vector<std::vector<uint8_t>> kept;
  std::vector<uint8_t> pixels;
  Output out(rate, max_frames);
  uint64_t elapsed = 0;

  for (uint64_t play = 0; play < plays && !out.full(); ++play) {
    if (kept.size() == info.ticks.size()) {
      for (size_t i = 0; i < kept.size() && !out.full(); ++i) {
        elapsed += info.Ticks(i);
        if (!out.Until(kept[i], elapsed * tick)) return Fail("output closed");
      }
      continue;
    }
    Reader reader(path, JXL_DEC_FULL_IMAGE, threads);
    if (!reader.ok()) return Fail("cannot open the file");
    size_t frame = 0;
    for (bool done = false; !done && !out.full();) {
      switch (reader.Next()) {
        case JXL_DEC_NEED_IMAGE_OUT_BUFFER: {
          size_t need = 0;
          if (JxlDecoderImageOutBufferSize(reader.decoder(), &format, &need) != JXL_DEC_SUCCESS) return Fail("no output size");
          pixels.resize(need);
          if (JxlDecoderSetImageOutBuffer(reader.decoder(), &format, pixels.data(), need) != JXL_DEC_SUCCESS) return Fail("output buffer refused");
          break;
        }
        case JXL_DEC_FULL_IMAGE:
          if (frame >= info.ticks.size()) return Fail("more frames than headers");
          if (alpha) Flatten(&pixels, info.basic.alpha_premultiplied);
          elapsed += info.Ticks(frame++);
          if (!out.Until(pixels, elapsed * tick)) return Fail("output closed");
          if (keep) kept.push_back(pixels);
          break;
        case JXL_DEC_SUCCESS:
          done = true;
          break;
        default:
          return Fail("decoding failed");
      }
    }
  }
  return fflush(stdout) == 0 ? 0 : Fail("output closed");
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "probe" && argc == 3) return Probe(argv[2]);
  if (mode == "frames" && argc == 7) {
    double num = 0, den = 1;
    if (sscanf(argv[3], "%lf/%lf", &num, &den) != 2 || !(num > 0) || !(den > 0)) return Fail("bad rate");
    const uint64_t plays = strtoull(argv[4], nullptr, 10);
    return Frames(argv[2], num / den, plays ? plays : 1, strtoull(argv[5], nullptr, 10), atoi(argv[6]));
  }
  fprintf(stderr, "usage: jxlframes probe FILE | frames FILE RATE PLAYS MAX_FRAMES THREADS\n");
  return 2;
}
