// Configuration and probe refusals on synthetic GGUF headers. No GPU, no model
// files.

#include "src/models/nemochonk_nano/nemochonk_probe.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gufo/ext/gguf_reader.hpp>
#include <limits>
#include <string>
#include <vector>

#include "src/models/nemochonk_nano/nemochonk_config.hpp"
#include "src/models/nemochonk_nano/nemochonk_pass_plan.hpp"
#include "src/models/nemochonk_nano/nemochonk_weights.hpp"
#include "src/models/nemochonk_nano/tests/nemochonk_gguf_builder.hpp"

namespace {

using namespace gufo::models::nemochonk;
using namespace nemochonk_test;

int g_failures = 0;

#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                  \
      ++g_failures;                                                         \
    }                                                                       \
  } while (false)

// The released pattern M-M-M*EMEMEM*EMEMEMEM*...*EMEM-M-.
constexpr char kPattern[] =
    "M-M-M*EMEMEM*EMEMEMEM*EMEMEMEM*EMEMEMEM*EMEMEMEM*EMEMEMEM*EMEMEM*EMEM-M-";

std::vector<Kv> ValidMeta(std::uint32_t extra_blocks = 0) {
  const std::string p = "nemochonk";
  std::vector<std::uint32_t> kv, ff, ffe;
  for (const char* c = kPattern; *c != 0;) {
    const bool attn = *c == '*';
    ++c;
    std::uint32_t f = 0, fe = 0;
    if (*c == '-') {
      f = 12288;
      ++c;
    } else if (*c == 'E') {
      fe = 4096;
      ++c;
    }
    kv.push_back(attn ? 1 : 0);
    ff.push_back(f);
    ffe.push_back(fe);
  }
  for (std::uint32_t i = 0; i < extra_blocks; ++i) {
    kv.push_back(1);
    ff.push_back(0);
    ffe.push_back(4096);
  }
  const auto n = static_cast<std::uint32_t>(kv.size());
  std::vector<Kv> m = {
      {"general.architecture", p},
      {p + ".block_count", n},
      {p + ".context_length", 1048576U},
      {p + ".embedding_length", 3072U},
      {p + ".vocab_size", 262144U},
      {p + ".feed_forward_length", U32Array{ff}},
      {p + ".attention.head_count", 16U},
      {p + ".attention.head_count_kv", U32Array{kv}},
      {p + ".attention.layer_norm_rms_epsilon", 1e-5F},
      {p + ".attention.key_length", 256U},
      {p + ".attention.value_length", 256U},
      {p + ".expert_count", 512U},
      {p + ".expert_used_count", 10U},
      {p + ".expert_shared_count", 1U},
      {p + ".expert_feed_forward_length", U32Array{ffe}},
      {p + ".expert_weights_scale", 3.16F},
      {p + ".expert_weights_norm", true},
      {p + ".expert_gating_func", 2U},
      {p + ".moe_latent_size", 768U},
      {p + ".attention.indexer.head_count", 4U},
      {p + ".attention.indexer.key_length", 128U},
      {p + ".attention.indexer.top_k", 2048U},
      {p + ".attention.layer_norm_epsilon", 1e-6F},
      {p + ".ssm.conv_kernel", 4U},
      {p + ".ssm.group_count", 24U},
      {p + ".ssm.state_size", 128U},
      {p + ".ssm.time_step_rank", 24U},
      {p + ".ssm.inner_size", 1536U},
      {p + ".router_bias_space", std::string("score")},
      {p + ".hyper_connection.count", 3U},
  };
  if (extra_blocks != 0)
    m.push_back({p + ".nextn_predict_layers", extra_blocks});
  return m;
}

std::unique_ptr<gufo::core::GgufReader> Open(const std::vector<char>& image) {
  std::string err;
  auto r = gufo::core::GgufReader::OpenMemory(image.data(), image.size(), &err);
  if (!r)
    std::fprintf(stderr, "open: %s\n", err.c_str());
  return r;
}

void Set(std::vector<Kv>* m, const std::string& key, Value v) {
  for (auto& kv : *m)
    if (kv.key == key) {
      kv.value = std::move(v);
      return;
    }
  m->push_back({key, std::move(v)});
}

void TestValidConfig() {
  const auto image = BuildGguf(ValidMeta(), {});
  const auto r = Open(image);
  CHECK(r != nullptr);
  Config c;
  std::string err;
  CHECK(ReadConfig(*r, &c, &err));
  CHECK(c.n_layers == 40);
  CHECK(c.CountMixer(Mixer::kGdp) == 32);
  CHECK(c.CountMixer(Mixer::kMqa) == 8);
  CHECK(c.blocks[0].ffn == Ffn::kDense);
  CHECK(c.blocks[2].ffn == Ffn::kNone);
  CHECK(c.blocks[3].mixer == Mixer::kMqa && c.blocks[3].ffn == Ffn::kMoe);
  CHECK(c.blocks[39].ffn == Ffn::kDense);
  // No tensors: the probe refuses with the first missing tensor.
  std::string why;
  CHECK(!ProbeNemoChonkGguf(*r, &why));
  CHECK(why.find("token_embd.weight") != std::string::npos);
}

void TestRefusals() {
  const auto refuses = [](std::vector<Kv> m, const char* needle) {
    const auto image = BuildGguf(m, {});
    const auto r = Open(image);
    Config c;
    std::string err;
    const bool ok = r && ReadConfig(*r, &c, &err);
    if (ok || err.find(needle) == std::string::npos) {
      std::fprintf(stderr, "expected refusal with '%s', got '%s'\n", needle,
                   err.c_str());
      ++g_failures;
    }
  };
  auto m = ValidMeta();
  Set(&m, "general.architecture", std::string("qwen4exp"));
  refuses(m, "not a nemochonk");
  m = ValidMeta();
  Set(&m, "nemochonk.ssm.state_size", 64U);
  refuses(m, "ssm.state_size");
  m = ValidMeta();
  Set(&m, "nemochonk.router_bias_space", std::string("logit"));
  refuses(m, "router_bias_space");
  m = ValidMeta();
  Set(&m, "nemochonk.hyper_connection.count", 4U);
  refuses(m, "hyper_connection");
  refuses(ValidMeta(1), "--mtp-model");
}

void TestMtpConfig() {
  const auto trunk_image = BuildGguf(ValidMeta(), {});
  const auto trunk = Open(trunk_image);
  Config c;
  std::string err;
  CHECK(ReadConfig(*trunk, &c, &err));
  const auto mtp_image = BuildGguf(ValidMeta(1), {});
  const auto mtp = Open(mtp_image);
  CHECK(CheckMtpConfig(*mtp, c, &err));
  std::string why;
  CHECK(!MtpWeights::Bind(*mtp, c, &why).has_value());
  CHECK(why.find("nextn.eh_proj") != std::string::npos);
  CHECK(!CheckMtpConfig(*trunk, c, &err));
}

struct TempFile {
  std::filesystem::path path;
  ~TempFile() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }
};

std::uint64_t TensorBytes(gufo::core::GgmlType type,
                          const std::vector<std::uint64_t>& dims) {
  std::uint64_t elems = 1;
  for (const auto d : dims)
    elems *= d;
  switch (type) {
    case gufo::core::GgmlType::kF32:
      return elems * 4;
    case gufo::core::GgmlType::kF16:
    case gufo::core::GgmlType::kBF16:
      return elems * 2;
    case gufo::core::GgmlType::kQ8_0:
      return elems / 32 * 34;
    case gufo::core::GgmlType::kMXFP4:
      return elems / 32 * 17;
    default:
      return 0;
  }
}

void TestTensorTypes() {
  using C = Config;
  using T = gufo::core::GgmlType;

  auto meta = ValidMeta();
  Set(&meta, "nemochonk.block_count", 2U);
  Set(&meta, "nemochonk.attention.head_count_kv", U32Array{{0U, 1U}});
  Set(&meta, "nemochonk.feed_forward_length", U32Array{{C::kDenseFf, 0U}});
  Set(&meta, "nemochonk.expert_feed_forward_length",
      U32Array{{0U, C::kExpertFf}});

  const auto make_tensors = [](T mix_type, T idx_proj_type, T router_type) {
    std::vector<TensorSpec> ts;
    const auto add = [&](std::string name, T type,
                         std::vector<std::uint64_t> dims) {
      const std::uint64_t bytes = TensorBytes(type, dims);
      ts.push_back({std::move(name), std::move(dims),
                    static_cast<std::uint32_t>(type), bytes});
    };
    const auto blk = [](int il, const char* leaf) {
      return "blk." + std::to_string(il) + "." + leaf;
    };

    add("token_embd.weight", T::kQ8_0, {C::kEmbd, C::kVocab});
    add("output.weight", T::kQ8_0, {C::kEmbd, C::kVocab});
    add("output_norm.weight", T::kF32, {C::kEmbd});
    add("hc_head_read.weight", T::kF32, {C::kStreams});

    // Block 0: GDP + Dense.
    add(blk(0, "attn_norm.weight"), T::kF32, {C::kEmbd});
    add(blk(0, "hc_attn_read.weight"), T::kF32, {C::kStreams});
    add(blk(0, "hc_attn_write.weight"), T::kF32, {C::kStreams});
    add(blk(0, "hc_attn_mix.weight"), mix_type, {C::kStreams, C::kStreams});
    add(blk(0, "attn_q.weight"), T::kQ8_0, {C::kEmbd, C::kGdpQ});
    add(blk(0, "attn_k.weight"), T::kQ8_0, {C::kEmbd, C::kGdpK});
    add(blk(0, "attn_v.weight"), T::kQ8_0, {C::kEmbd, C::kGdpV});
    add(blk(0, "attn_gate.weight"), T::kQ8_0, {C::kEmbd, C::kGdpInner});
    add(blk(0, "attn_output.weight"), T::kQ8_0, {C::kGdpInner, C::kEmbd});
    add(blk(0, "ssm_alpha.weight"), T::kQ8_0, {C::kEmbd, C::kGdpHeads});
    add(blk(0, "ssm_beta.weight"), T::kQ8_0, {C::kEmbd, C::kGdpBeta});
    add(blk(0, "ssm_conv1d.weight"), T::kF32, {C::kGdpConv, C::kGdpChannels});
    add(blk(0, "ssm_a.weight"), T::kF32, {C::kGdpHeads});
    add(blk(0, "ssm_dt.bias"), T::kF32, {C::kGdpHeads});
    add(blk(0, "ssm_norm.weight"), T::kF32, {C::kGdpInner});
    add(blk(0, "ffn_norm.weight"), T::kF32, {C::kEmbd});
    add(blk(0, "hc_ffn_read.weight"), T::kF32, {C::kStreams});
    add(blk(0, "hc_ffn_write.weight"), T::kF32, {C::kStreams});
    add(blk(0, "hc_ffn_mix.weight"), mix_type, {C::kStreams, C::kStreams});
    add(blk(0, "ffn_up.weight"), T::kQ8_0, {C::kEmbd, C::kDenseFf});
    add(blk(0, "ffn_down.weight"), T::kQ8_0, {C::kDenseFf, C::kEmbd});

    // Block 1: MQA + MoE.
    add(blk(1, "attn_norm.weight"), T::kF32, {C::kEmbd});
    add(blk(1, "hc_attn_read.weight"), T::kF32, {C::kStreams});
    add(blk(1, "hc_attn_write.weight"), T::kF32, {C::kStreams});
    add(blk(1, "hc_attn_mix.weight"), mix_type, {C::kStreams, C::kStreams});
    add(blk(1, "attn_q.weight"), T::kQ8_0, {C::kEmbd, C::kQ});
    add(blk(1, "attn_k.weight"), T::kQ8_0, {C::kEmbd, C::kHeadDim});
    add(blk(1, "attn_v.weight"), T::kQ8_0, {C::kEmbd, C::kHeadDim});
    add(blk(1, "attn_output.weight"), T::kQ8_0, {C::kQ, C::kEmbd});
    add(blk(1, "indexer.attn_k.weight"), T::kQ8_0, {C::kEmbd, C::kIdxDim});
    add(blk(1, "indexer.attn_q_b.weight"), T::kQ8_0,
        {C::kEmbd, C::kIdxDim * C::kIdxHeads});
    add(blk(1, "indexer.k_norm.weight"), T::kF32, {C::kIdxDim});
    add(blk(1, "indexer.k_norm.bias"), T::kF32, {C::kIdxDim});
    add(blk(1, "indexer.q_norm.weight"), T::kF32, {C::kEmbd});
    add(blk(1, "indexer.q_norm.bias"), T::kF32, {C::kEmbd});
    add(blk(1, "indexer.proj.weight"), idx_proj_type, {C::kEmbd, C::kIdxHeads});
    add(blk(1, "ffn_norm.weight"), T::kF32, {C::kEmbd});
    add(blk(1, "hc_ffn_read.weight"), T::kF32, {C::kStreams});
    add(blk(1, "hc_ffn_write.weight"), T::kF32, {C::kStreams});
    add(blk(1, "hc_ffn_mix.weight"), mix_type, {C::kStreams, C::kStreams});
    add(blk(1, "hc_moe_read.weight"), T::kF32, {C::kStreams});
    add(blk(1, "ffn_gate_inp.weight"), router_type, {C::kEmbd, C::kExperts});
    add(blk(1, "exp_probs_b.bias"), T::kF32, {C::kExperts});
    add(blk(1, "ffn_latent_down.weight"), T::kQ8_0, {C::kEmbd, C::kLatent});
    add(blk(1, "ffn_latent_up.weight"), T::kQ8_0, {C::kLatent, C::kEmbd});
    add(blk(1, "ffn_routed_norm.weight"), T::kF32, {C::kLatent});
    add(blk(1, "ffn_pre_exp_norm.weight"), T::kF32, {C::kEmbd});
    add(blk(1, "ffn_up_exps.weight"), T::kMXFP4,
        {C::kLatent, C::kExpertFf, C::kExperts});
    add(blk(1, "ffn_down_exps.weight"), T::kMXFP4,
        {C::kExpertFf, C::kLatent, C::kExperts});
    add(blk(1, "ffn_up_shexp.weight"), T::kQ8_0, {C::kEmbd, C::kExpertFf});
    add(blk(1, "ffn_down_shexp.weight"), T::kQ8_0, {C::kExpertFf, C::kEmbd});
    return ts;
  };

  std::atomic<int> seq{0};
  const auto probe_case = [&](T mix_type, T idx_proj_type, T router_type,
                              bool expect_ok, const char* needle = nullptr) {
    const auto tensors = make_tensors(mix_type, idx_proj_type, router_type);
    std::uint64_t payload = 0;
    const auto header =
        BuildGgufHeader(meta, tensors, &payload, /*share_offsets=*/true);
    TempFile tmp{std::filesystem::temp_directory_path() /
                 ("nemochonk_probe_test_" +
                  std::to_string(reinterpret_cast<std::uintptr_t>(&seq)) + "_" +
                  std::to_string(seq.fetch_add(1)) + ".gguf")};
    {
      std::ofstream out(tmp.path, std::ios::binary | std::ios::trunc);
      CHECK(out.is_open());
      out.write(header.data(), static_cast<std::streamsize>(header.size()));
      CHECK(out.good());
    }
    std::filesystem::resize_file(tmp.path, header.size() + payload);
    {
      std::string err;
      const auto r = gufo::core::GgufReader::OpenFile(tmp.path, &err);
      if (!r) {
        std::fprintf(stderr, "OpenFile(%s): %s\n", tmp.path.string().c_str(),
                     err.c_str());
        ++g_failures;
        return;
      }
      std::string why;
      const bool ok = ProbeNemoChonkGguf(*r, &why);
      if (ok != expect_ok) {
        std::fprintf(stderr, "probe mismatch (expect %d, got %d): %s\n",
                     expect_ok ? 1 : 0, ok ? 1 : 0, why.c_str());
        ++g_failures;
      }
      if (needle != nullptr && why.find(needle) == std::string::npos) {
        std::fprintf(stderr, "expected '%s' in '%s'\n", needle, why.c_str());
        ++g_failures;
      }
    }
  };

  probe_case(T::kF32, T::kF32, T::kF32, true);
  probe_case(T::kBF16, T::kBF16, T::kBF16, true);
  probe_case(T::kF16, T::kF32, T::kF32, false, "expected F32 or BF16");
  probe_case(T::kF32, T::kF16, T::kF32, false, "expected F32 or BF16");
  probe_case(T::kF32, T::kF32, T::kF16, false, "expected F32 or BF16");
}

}  // namespace

// Serving sizes a step in two calls: a capture is accepted when it lies inside
// the pass planned for the whole prompt, then the step may end at a later
// boundary. The pass of that shorter step must still contain the capture.
void TestPassPlan() {
  constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();
  struct Scratch {
    std::size_t resident, widest;
  };
  std::size_t uncovered = 0;  // steps that need `cover`
  for (const Scratch s : {Scratch{kLastPassRows, 32768},
                          Scratch{kNarrowPassRows, kNarrowPassRows}})
    for (const std::size_t limit :
         {std::size_t{1}, std::size_t{512}, std::size_t{2048},
          std::size_t{kNarrowPassRows}, std::size_t{kLastPassRows}, kNoLimit})
      for (std::size_t prompt = 1; prompt < 40000; prompt += 397) {
        const std::size_t planned =
            PlanPassRows(prompt, limit, 0, s.resident, s.widest);
        CHECK(planned >= 1 && planned <= std::min({prompt, limit, s.widest}));
        for (std::size_t capture = 1; capture < planned; capture += 701)
          for (std::size_t end = capture + 1; end <= prompt; end += 911) {
            const std::size_t most = std::min(limit, end);
            const std::size_t rows =
                PlanPassRows(end, most, capture + 1, s.resident, s.widest);
            CHECK(rows > capture && rows <= std::min(most, s.widest));
            uncovered +=
                PlanPassRows(end, most, 0, s.resident, s.widest) <= capture;
          }
      }
  CHECK(uncovered > 0);
  // A shared pass stays narrow even when a few more rows would end its prompt:
  // an arrival waits for all of it. Alone, one pass ends that prompt.
  constexpr std::size_t kShared = kNarrowPassRows;
  constexpr std::size_t kLast = kLastPassRows;
  CHECK(PlanPassRows(4600, kShared, 0, kLast, 32768) == kShared);
  CHECK(PlanPassRows(kLast + 1, kShared, 0, kLast, 32768) == kShared);
  CHECK(PlanPassRows(4600, kNoLimit, 0, kLast, 32768) == 4600);
  CHECK(PlanPassRows(11000, kNoLimit, 0, kLast, 32768) == 5504);
  CHECK(PlanPassRows(30000, kNoLimit, 0, kLast, 32768) == 30000);
}

int main(int argc, char** argv) {
  std::string model_path;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
      model_path = argv[++i];
    } else {
      std::fprintf(stderr, "usage: %s [--model <path>]\n", argv[0]);
      return 2;
    }
  }
  if (!model_path.empty()) {
    std::string err;
    const auto r = gufo::core::GgufReader::OpenFile(model_path, &err);
    if (!r) {
      std::fprintf(stderr, "open %s failed: %s\n", model_path.c_str(),
                   err.c_str());
      return 1;
    }
    std::string why;
    if (!ProbeNemoChonkGguf(*r, &why)) {
      std::fprintf(stderr, "probe %s refused: %s\n", model_path.c_str(),
                   why.c_str());
      return 1;
    }
    std::printf("nemochonk_nano probe (%s): ok\n", model_path.c_str());
    return 0;
  }
  TestPassPlan();
  TestValidConfig();
  TestRefusals();
  TestMtpConfig();
  TestTensorTypes();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("nemochonk_nano probe: ok\n");
  return 0;
}
