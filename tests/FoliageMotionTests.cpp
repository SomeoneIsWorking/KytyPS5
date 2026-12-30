// The shortened plant vertex shaders run every instruction of the game's code outside the last
// frame's bend, once and in order (Decoder::ShareFoliageBend).
#include "graphics/shader/recompiler/frontend/decode/FoliageMotion.h"

#include <cstdio>

namespace {

using Libs::Graphics::ShaderRecompiler::Decoder::ShareFoliageBend;

constexpr uint32_t NopWords = 0xffff; // s_nop with the word's position as its operand
constexpr uint32_t Nop = 0xbf800000u;
constexpr uint32_t Branch = 0xbf820000u;

struct Shader {
  uint64_t hash;
  uint32_t words, last_frame, resume;
};

// Follows the branches from the first word and returns whether the kept words come in order.
bool RunsTheRest(const Shader &shader) {
  std::vector<uint32_t> code(shader.words);
  for (uint32_t i = 0; i < shader.words; i++) {
    code[i] = Nop | (i & NopWords);
  }
  const auto cut = ShareFoliageBend(shader.hash, code);
  if (cut.size() != code.size()) {
    std::printf("%016llx: not recognised\n", static_cast<unsigned long long>(shader.hash));
    return false;
  }
  uint32_t expected = 0;
  uint32_t steps = 0;
  for (uint32_t at = 0; at < cut.size() && steps < 2 * cut.size(); steps++) {
    const auto word = cut[at];
    if ((word & 0xffff0000u) == Branch) {
      at += 1u + static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(word & 0xffffu)));
      continue;
    }
    if ((word & 0xffff0000u) == Nop) {
      if ((word & 0xffffu) != expected) {
        std::printf("%016llx: word %u runs where %u belongs\n",
                    static_cast<unsigned long long>(shader.hash), word & 0xffffu, expected);
        return false;
      }
      expected = expected + 1 == shader.last_frame ? shader.resume : expected + 1;
    }
    at++;
  }
  return expected == shader.words;
}

} // namespace

int main() {
  constexpr Shader Shaders[] = {{0xa93d2973527d02e9, 3824, 2039, 3451},
                                {0x3f4ade30dbfc6e0e, 3864, 2070, 3482},
                                {0x3a12b9a535b6126a, 4452, 2605, 4072}};
  bool ok = true;
  for (const auto &shader : Shaders) {
    ok = RunsTheRest(shader) && ok;
  }
  const std::vector<uint32_t> other(4452, Nop);
  if (!ShareFoliageBend(0x7c5921c705e23c93, other).empty()) {
    std::printf("a shader without last frame's bend was changed\n");
    ok = false;
  }
  std::printf("foliage motion: %s\n", ok ? "ok" : "FAILED");
  return ok ? 0 : 1;
}
