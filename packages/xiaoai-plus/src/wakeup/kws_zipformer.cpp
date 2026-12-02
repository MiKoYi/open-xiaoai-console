#include "wakeup/kws_zipformer.hpp"
#include "wakeup/exit_echo_guard.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include <unistd.h>

#include <sherpa-onnx/c-api/c-api.h>

#include "common/log.hpp"

namespace xiaoai_plus::wakeup {

namespace {

const auto kLog = xiaoai_plus::GetLogger("kws");
constexpr const char* kExitLabel = "结束";

std::string Trim(std::string s) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

// Wake words form the spotter's default list; exit words are only added to
// the stream used during a session (sherpa-onnx merges per-stream keywords
// with the defaults).
struct KeywordSplit {
  std::string wake_lines;  // newline separated, for keywords_file
  std::string strong_lines;
  std::string exit_lines;  // '/' separated, for CreateStream(keywords)
  int wake_count{0};
  int exit_count{0};
};

KeywordSplit SplitKeywords(const std::string& path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    throw std::runtime_error("failed to open wakeup.keywords_file: " + path);
  }
  KeywordSplit out;
  std::string line;
  while (std::getline(in, line)) {
    line = Trim(std::move(line));
    if (line.empty() || line.front() == '#' || line.front() == ';') continue;
    if (line.find('/') != std::string::npos) {
      throw std::runtime_error("wakeup.keywords_file line must not contain '/': " + line);
    }
    const auto at = line.rfind('@');
    if (at != std::string::npos && Trim(line.substr(at + 1)) == kExitLabel) {
      const bool goodbye = line.rfind("z ài j iàn", 0) == 0;
      auto& lines = goodbye ? out.exit_lines : out.strong_lines;
      if (!goodbye) {
        const auto label = StrongExitLabel(line);
        if (label.empty()) throw std::runtime_error("unrecognized strong exit keyword");
        line.replace(at, std::string::npos, "@" + label);
      }
      if (!lines.empty()) lines += '/';
      lines += line;
      ++out.exit_count;
    } else {
      out.wake_lines += line;
      out.wake_lines += '\n';
      ++out.wake_count;
    }
  }
  if (out.wake_count == 0) {
    throw std::runtime_error("wakeup.keywords_file has no wake keyword: " + path);
  }
  return out;
}

SherpaOnnxKeywordSpotter* CreateSpotter(const config::Wakeup& cfg,
                                         const std::string& wake_lines) {
  char path[] = "/tmp/xiaoai-kws-XXXXXX";
  const int fd = mkstemp(path);
  if (fd < 0) throw std::runtime_error("kws: cannot create temp keywords file");
  size_t done = 0;
  while (done < wake_lines.size()) {
    const ssize_t n = write(fd, wake_lines.data() + done, wake_lines.size() - done);
    if (n <= 0) {
      close(fd);
      unlink(path);
      throw std::runtime_error("kws: cannot write temp keywords file");
    }
    done += static_cast<size_t>(n);
  }
  close(fd);

  SherpaOnnxKeywordSpotterConfig c{};
  c.feat_config.sample_rate = 16000;
  c.feat_config.feature_dim = 80;
  c.model_config.transducer.encoder = cfg.encoder_path.c_str();
  c.model_config.transducer.decoder = cfg.decoder_path.c_str();
  c.model_config.transducer.joiner = cfg.joiner_path.c_str();
  c.model_config.tokens = cfg.tokens_path.c_str();
  c.model_config.num_threads = cfg.kws_num_threads;
  c.model_config.provider = "cpu";
  c.model_config.model_type = "zipformer2";
  c.max_active_paths = 8;
  c.num_trailing_blanks = 0;
  c.keywords_score = 3.0f;
  c.keywords_threshold = cfg.kws_threshold;
  c.keywords_file = path;

  auto* spotter = SherpaOnnxCreateKeywordSpotter(&c);
  unlink(path);
  if (spotter == nullptr) {
    kLog->error("kws model load failed: spotter is null "
                "(check model files exist and memory/disk is sufficient)");
    throw std::runtime_error(
        "kws model load failed: "
        "check model files exist and memory/disk is sufficient");
  }
  return const_cast<SherpaOnnxKeywordSpotter*>(spotter);
}

}  // namespace

struct ZipformerKwsEngine::Impl {
  KeywordSplit words;
  SherpaOnnxKeywordSpotter* spotter{nullptr};
  const SherpaOnnxOnlineStream* stream{nullptr};
  bool exit_enabled{false}, goodbye_enabled{false};
  std::vector<float> samples;

  explicit Impl(const config::Wakeup& cfg)
      : words(SplitKeywords(cfg.keywords_file)),
        spotter(CreateSpotter(cfg, words.wake_lines)) {
    stream = MakeStream(false, false);
    if (words.exit_count > 0) {
      auto* probe = MakeStream(true, true);
      SherpaOnnxDestroyOnlineStream(probe);
    }
    kLog->info("kws keywords: {} wake, {} exit (exit only during a session)",
               words.wake_count, words.exit_count);
  }

  ~Impl() {
    if (stream != nullptr) SherpaOnnxDestroyOnlineStream(stream);
    if (spotter != nullptr) SherpaOnnxDestroyKeywordSpotter(spotter);
  }

  const SherpaOnnxOnlineStream* MakeStream(bool strong, bool goodbye) const {
    std::string lines = strong ? words.strong_lines : "";
    if (goodbye && !words.exit_lines.empty()) {
      if (!lines.empty()) lines += '/';
      lines += words.exit_lines;
    }
    const auto* s = lines.empty() ? SherpaOnnxCreateKeywordStream(spotter)
                            : SherpaOnnxCreateKeywordStreamWithKeywords(spotter,
                                                                        lines.c_str());
    if (s == nullptr) {
      kLog->error("kws model load failed: CreateStream returned null");
      throw std::runtime_error("kws model load failed: CreateStream returned null");
    }
    return s;
  }

  std::optional<KwsHit> Accept(const uint8_t* pcm, size_t size_bytes, int sample_rate,
                               int channels, int bits_per_sample) {
    if (!pcm || size_bytes < 2 || bits_per_sample != 16 || channels != 1 || sample_rate <= 0) {
      return std::nullopt;
    }

    const size_t n = size_bytes / sizeof(int16_t);
    if (n == 0) {
      return std::nullopt;
    }
    const auto* in = reinterpret_cast<const int16_t*>(pcm);

    samples.resize(n);
    for (size_t i = 0; i < n; ++i) {
      samples[i] = static_cast<float>(in[i]) / 32768.0f;
    }

    SherpaOnnxOnlineStreamAcceptWaveform(stream, sample_rate, samples.data(),
                                         static_cast<int32_t>(n));

    while (SherpaOnnxIsKeywordStreamReady(spotter, stream)) {
      SherpaOnnxDecodeKeywordStream(spotter, stream);
      const SherpaOnnxKeywordResult* r = SherpaOnnxGetKeywordResult(spotter, stream);
      if (r != nullptr && r->keyword != nullptr && r->keyword[0] != '\0') {
        std::string keyword = r->keyword;
        float score = 0.0f;
        if (r->json != nullptr) {
          try {
            const auto meta = nlohmann::json::parse(r->json);
            score = meta.value("score", 0.0f);
          } catch (...) {
          }
        }
        SherpaOnnxDestroyKeywordResult(r);
        Reset();
        return KwsHit{keyword, score};
      }
      if (r != nullptr) SherpaOnnxDestroyKeywordResult(r);
    }

    return std::nullopt;
  }

  void Reset() {
    if (stream != nullptr) SherpaOnnxDestroyOnlineStream(stream);
    stream = MakeStream(exit_enabled, goodbye_enabled);
  }

  void SetExitWordsEnabled(bool strong, bool goodbye) {
    if (strong == exit_enabled && goodbye == goodbye_enabled) return;
    exit_enabled = strong;
    goodbye_enabled = goodbye;
    Reset();
  }
};

ZipformerKwsEngine::ZipformerKwsEngine(config::Wakeup cfg)
    : cfg_(std::move(cfg)), impl_(std::make_unique<Impl>(cfg_)) {}

ZipformerKwsEngine::~ZipformerKwsEngine() = default;

std::optional<KwsHit> ZipformerKwsEngine::AcceptPcm16(const uint8_t* pcm, size_t size_bytes,
                                                       int sample_rate, int channels,
                                                       int bits_per_sample) {
  if (!impl_) {
    return std::nullopt;
  }
  return impl_->Accept(pcm, size_bytes, sample_rate, channels, bits_per_sample);
}

void ZipformerKwsEngine::Reset() {
  if (impl_) {
    impl_->Reset();
  }
}

void ZipformerKwsEngine::SetExitWordsEnabled(bool enabled) {
  if (impl_) {
    impl_->SetExitWordsEnabled(enabled, enabled);
  }
}

void ZipformerKwsEngine::SetExitWordsEnabled(bool strong, bool goodbye) {
  if (impl_) impl_->SetExitWordsEnabled(strong, goodbye);
}
}  // namespace xiaoai_plus::wakeup
