// Storage formats the qwen4exp binder accepts, and the host re-encoding the
// upload performs for the formats the packed kernels do not decode. Q4_0
// appears in third-party conversions of the built-in MTP block, so its rows
// must bind and reach the device unchanged in value.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "src/families/qwen/qwen4exp_model/cpu_ops.hpp"
#include "src/families/qwen/qwen4exp_model/weights.hpp"
#include "src/formats/gguf/cpp/gguf_reader.hpp"
#include "src/runtime/quant/ggml_dequant.hpp"
#include "tests/fixtures/gguf_builder.hpp"
#include "tests/support/temporary_directory.hpp"

namespace q = gufo::models::qwen4exp;

namespace {

using gufo::core::GgmlType;

constexpr std::size_t kQ4_0Block = 32;
constexpr std::size_t kQ4_0Bytes = 18;
constexpr std::size_t kQ8_0Bytes = 34;

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

/// Dequantizes `cols` elements of a Q4_0 row and of the same row re-encoded as
/// Q8_0, and requires the two to hold identical values.
void CheckExactRow(const std::uint8_t* q4, std::size_t cols, const char* what) {
  std::vector<std::uint8_t> q8(cols / kQ4_0Block * kQ8_0Bytes);
  q::EncodeQ4_0RowAsQ8_0(q4, q8.data(), cols);
  std::vector<float> from_q4(cols);
  std::vector<float> from_q8(cols);
  const q::TensorRef row{
      .data = q4, .type = gufo::core::GgmlType::kQ4_0, .cols = cols};
  q::cpu::DequantizeRow(row, 0, 0, from_q4.data());
  gufo::quant::DequantizeQ8_0(q8.data(), from_q8.data(), cols);
  Check(std::memcmp(from_q4.data(), from_q8.data(), cols * sizeof(float)) == 0,
        what);
  // The scale is carried over verbatim, not re-derived.
  bool scales_match = true;
  for (std::size_t b = 0; b < cols / kQ4_0Block; ++b) {
    scales_match =
        scales_match &&
        std::memcmp(q4 + b * kQ4_0Bytes, q8.data() + b * kQ8_0Bytes, 2) == 0;
  }
  Check(scales_match, "Q4_0 scales survive the re-encoding");
}

/// Every nibble value through a spread of F16 scales: zero, the smallest
/// subnormal, negative and the largest finite one. A re-encoding that rescaled
/// the codes instead of copying them would move the values under every scale
/// but zero, so the scales cover both.
void TestExactReencode() {
  constexpr std::size_t kBlocks = 5;
  constexpr std::size_t kCols = kBlocks * kQ4_0Block;
  const std::uint16_t scales[kBlocks] = {0x0000, 0x3C00, 0x0001, 0xBC00,
                                         0x7BFF};
  std::vector<std::uint8_t> q4(kCols / kQ4_0Block * kQ4_0Bytes);
  for (std::size_t b = 0; b < kBlocks; ++b) {
    std::memcpy(q4.data() + b * kQ4_0Bytes, &scales[b], 2);
    for (std::size_t j = 0; j < 16; ++j) {
      // Two nibbles per byte: element j (low) and element j + 16 (high).
      const std::uint8_t low = static_cast<std::uint8_t>(j % 16);
      const std::uint8_t high = static_cast<std::uint8_t>(15 - (j % 16));
      q4[b * kQ4_0Bytes + 2 + j] = static_cast<std::uint8_t>(low | (high << 4));
    }
  }
  CheckExactRow(q4.data(), kCols, "Q4_0 rows re-encode to Q8_0 exactly");

  // A pseudo-random pass over many blocks, so every code appears next to
  // scales the fixed set does not cover.
  constexpr std::size_t kRandomBlocks = 512;
  constexpr std::size_t kRandomCols = kRandomBlocks * kQ4_0Block;
  std::uint32_t state = 0x9E3779B9U;
  const auto next = [&state]() {
    state = (state * 1664525U) + 1013904223U;
    return state >> 16U;
  };
  std::vector<std::uint8_t> random(kRandomCols / kQ4_0Block * kQ4_0Bytes);
  for (std::size_t b = 0; b < kRandomBlocks; ++b) {
    const std::uint16_t scale = static_cast<std::uint16_t>(next());
    std::memcpy(random.data() + b * kQ4_0Bytes, &scale, 2);
    for (std::size_t j = 0; j < 16; ++j) {
      random[b * kQ4_0Bytes + 2 + j] =
          static_cast<std::uint8_t>((next() & 0x0F) | ((next() & 0x0F) << 4));
    }
  }
  CheckExactRow(random.data(), kRandomCols,
                "random Q4_0 rows re-encode to Q8_0 exactly");
}

/// The geometry the binder validates and `Binder::Slice` steps by.
void TestRowBytes() {
  q::TensorRef t;
  t.type = gufo::core::GgmlType::kQ4_0;
  t.cols = 8192;
  t.rows = 260;
  Check(t.RowBytes() == 8192 / kQ4_0Block * kQ4_0Bytes, "Q4_0 row bytes");
  Check(t.SizeBytes() == t.RowBytes() * 260, "Q4_0 tensor bytes");
}

// The MTP-only fixture uses Qwen4's real tensor shapes and distinct GGUF
// offsets. The binder reads headers and checks extents, so extending the file
// supplies the zero payload without writing or reading hundreds of MiB.
void TestMtpBinding() {
  gufo::test_fixture::GgufBuilder builder;
  builder.AddMetadataString("general.architecture", "qwen4exp");
  const auto u32 = [&](std::string_view key, std::uint32_t value) {
    builder.AddMetadataUint32("qwen4exp." + std::string(key), value);
  };
  u32("block_count", 41);
  u32("nextn_predict_layers", 1);
  u32("embedding_length", 2048);
  u32("context_length", 8192);
  u32("hyper_connection.count", 4);
  u32("hyper_connection.low_rank", 256);
  u32("full_attention_interval", 4);
  u32("attention.head_count", 16);
  u32("attention.head_count_kv", 2);
  u32("attention.key_length", 256);
  u32("attention.indexer.head_count", 4);
  u32("attention.indexer.key_length", 128);
  u32("attention.indexer.top_k", 2048);
  u32("rope.dimension_count", 64);
  u32("ssm.conv_kernel", 4);
  u32("ssm.state_size", 128);
  u32("ssm.group_count", 16);
  u32("ssm.time_step_rank", 32);
  u32("ssm.inner_size", 4096);
  u32("expert_count", 256);
  u32("expert_used_count", 8);
  u32("expert_feed_forward_length", 512);
  u32("expert_shared_feed_forward_length", 512);
  builder.AddMetadataFloat32("qwen4exp.attention.layer_norm_rms_epsilon",
                             1e-6F);
  builder.AddMetadataFloat32("qwen4exp.rope.freq_base", 1e7F);
  builder.AddMetadataInt32Array("qwen4exp.rope.dimension_sections",
                                {11, 11, 10, 0});
  std::vector<std::int32_t> ratios(41, 0);
  for (std::size_t i = 3; i < 40; i += 4)
    ratios[i] = 4;
  ratios.back() = 4;
  builder.AddMetadataInt32Array("qwen4exp.attention.compress_ratios", ratios);

  std::uint64_t offset = 0;
  const auto tensor = [&](std::string_view name, GgmlType type,
                          const std::vector<std::uint64_t>& dims) {
    builder.AddTensor("blk.40." + std::string(name), dims, type, offset);
    const auto elements = std::accumulate(
        dims.begin(), dims.end(), std::uint64_t{1}, std::multiplies<>{});
    offset += gufo::core::EncodedSizeBytes(type, elements);
    offset = (offset + 31) / 32 * 32;
  };
  constexpr auto q4 = GgmlType::kQ4_0;
  constexpr auto f32 = GgmlType::kF32;
  tensor("hc_attn_norm.weight", f32, {8192});
  tensor("hc_attn_down_inject.weight", q4, {8192, 260});
  tensor("hc_attn_up.weight", q4, {256, 8192});
  tensor("hc_ffn_norm.weight", f32, {8192});
  tensor("hc_ffn_down.weight", q4, {8192, 256});
  tensor("hc_ffn_inject.weight", q4, {8192, 4});
  tensor("hc_ffn_up.weight", q4, {256, 8192});
  tensor("attn_q.weight", q4, {2048, 8192});
  tensor("attn_k.weight", q4, {2048, 512});
  tensor("attn_v.weight", q4, {2048, 512});
  tensor("attn_output.weight", q4, {4096, 2048});
  tensor("attn_q_norm.weight", f32, {256});
  tensor("attn_k_norm.weight", f32, {256});
  tensor("indexer.q_proj.weight", GgmlType::kBF16, {2048, 512});
  tensor("indexer.k_proj.weight", GgmlType::kBF16, {2048, 128});
  tensor("indexer.q_norm.weight", f32, {128});
  tensor("indexer.k_norm.weight", f32, {128});
  tensor("ffn_gate_inp.weight", f32, {2048, 256});
  tensor("ffn_gate_exps.weight", q4, {2048, 512, 256});
  tensor("ffn_up_exps.weight", q4, {2048, 512, 256});
  tensor("ffn_down_exps.weight", q4, {512, 2048, 256});
  tensor("ffn_gate_inp_shexp.weight", f32, {2048});
  tensor("ffn_gate_shexp.weight", q4, {2048, 512});
  tensor("ffn_up_shexp.weight", q4, {2048, 512});
  tensor("ffn_down_shexp.weight", q4, {512, 2048});
  tensor("nextn.enorm.weight", f32, {2048});
  tensor("nextn.hnorm.weight", f32, {8192});
  tensor("nextn.eh_proj.weight", q4, {4096, 2048});
  tensor("nextn.hc_head_norm.weight", f32, {8192});
  tensor("nextn.hc_head_down.weight", q4, {8192, 256});
  tensor("nextn.hc_head_up.weight", q4, {256, 8192});

  const TemporaryDirectory temp("gufo-q4-mtp");
  const auto path = temp.path() / "mtp.gguf";
  const auto header = builder.BuildHeader();
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(header.data()),
            static_cast<std::streamsize>(header.size()));
  out.close();
  if (!out) {
    Check(false, "write synthetic MTP GGUF header");
    return;
  }
  std::filesystem::resize_file(path, header.size() + offset);

  std::string error;
  const auto reader = gufo::core::GgufReader::OpenFile(path, &error);
  const auto config =
      reader ? q::Config::FromGguf(*reader, false, &error) : std::nullopt;
  const auto mtp =
      config ? q::MtpWeights::Bind(*reader, *config, &error) : std::nullopt;
  if (!mtp) {
    std::fprintf(stderr, "FAIL: bind synthetic Q4_0 MTP GGUF: %s\n",
                 error.c_str());
    ++failures;
    return;
  }

  Check(reader->HasMtpTensors(), "synthetic Q4_0 MTP tensors are discoverable");
  const auto& layer = mtp->block;
  const auto& down = layer.hc_attn.down;
  const auto& inject = layer.hc_attn.inject;
  constexpr std::uint64_t kInjectOffset = 256 * (8192 / 32) * 18;
  Check(down.type == q4 && down.rows == 256 && inject.type == q4 &&
            inject.rows == 4 &&
            inject.file_offset == down.file_offset + kInjectOffset &&
            inject.data ==
                static_cast<const std::uint8_t*>(down.data) + kInjectOffset,
        "fused Q4_0 HC inject starts after the down projection's packed rows");
  Check(layer.hc_ffn.inject.type == q4 && layer.hc_ffn.inject.rows == 4,
        "separate Q4_0 HC inject binds");
  Check(layer.nextn_eh_proj.type == q4 && layer.nextn_eh_proj.cols == 4096 &&
            layer.nextn_eh_proj.RowBytes() == (4096 / 32) * 18,
        "combined MTP embedding/hidden projection binds as packed Q4_0");
  Check(layer.ffn_down_exps.type == q4 && layer.ffn_down_exps.experts == 256,
        "routed MTP expert tensor binds as Q4_0 with all experts");
}

/// Binds a real artifact when GUFO_QWEN4_Q4_0_GGUF names one, and re-encodes
/// rows of every Q4_0 tensor it holds. Set it to the first shard of a
/// conversion with Q4_0 tensors in its built-in MTP block.
void TestArtifact() {
  const char* path = std::getenv("GUFO_QWEN4_Q4_0_GGUF");
  if (path == nullptr || *path == '\0') {
    std::printf("SKIP artifact bind: set GUFO_QWEN4_Q4_0_GGUF\n");
    return;
  }
  std::string error;
  const auto reader = gufo::core::GgufReader::OpenFile(path, &error);
  if (reader == nullptr) {
    std::fprintf(stderr, "FAIL: open artifact: %s\n", error.c_str());
    ++failures;
    return;
  }
  const auto trunk = q::ModelWeights::Bind(*reader, &error);
  if (!trunk.has_value()) {
    std::fprintf(stderr, "FAIL: bind trunk: %s\n", error.c_str());
    ++failures;
    return;
  }
  if (!reader->HasMtpTensors()) {
    Check(false, "artifact has no MTP block");
    return;
  }
  const auto mtp = q::MtpWeights::Bind(*reader, trunk->config, &error);
  if (!mtp.has_value()) {
    std::fprintf(stderr, "FAIL: bind MTP block: %s\n", error.c_str());
    ++failures;
    return;
  }

  const std::string mtp_prefix =
      "blk." + std::to_string(trunk->config.num_layers) + ".";
  std::size_t q4_0_tensors = 0;
  std::size_t q4_0_mtp_tensors = 0;
  for (const auto& tensor : reader->GetTensors()) {
    if (tensor.type != gufo::core::GgmlType::kQ4_0 ||
        tensor.dimensions.empty()) {
      continue;
    }
    ++q4_0_tensors;
    q4_0_mtp_tensors += tensor.name.starts_with(mtp_prefix);
    const std::size_t cols = tensor.dimensions[0];
    std::uint64_t rows = 1;
    for (std::size_t d = 1; d < tensor.dimensions.size(); ++d) {
      rows *= tensor.dimensions[d];
    }
    if (cols % kQ4_0Block != 0 || rows == 0) {
      std::fprintf(stderr, "FAIL: %.*s has an unaligned shape\n",
                   static_cast<int>(tensor.name.size()), tensor.name.data());
      ++failures;
      continue;
    }
    const auto* rows_bytes = static_cast<const std::uint8_t*>(tensor.data);
    const std::size_t row_bytes = cols / kQ4_0Block * kQ4_0Bytes;
    CheckExactRow(rows_bytes, cols, "artifact Q4_0 first row re-encodes");
    CheckExactRow(rows_bytes + (rows - 1) * row_bytes, cols,
                  "artifact Q4_0 last row re-encodes");
  }
  Check(q4_0_mtp_tensors != 0, "artifact MTP block has no Q4_0 tensors");
  std::printf("artifact Q4_0 tensors: %zu\n", q4_0_tensors);
}

}  // namespace

int main() {
  TestRowBytes();
  TestExactReencode();
  TestMtpBinding();
  TestArtifact();
  if (failures != 0) {
    std::fprintf(stderr, "%d failures\n", failures);
    return 1;
  }
  std::printf("PASS\n");
  return 0;
}
