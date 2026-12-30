#ifndef EMULATOR_SRC_GRAPHICS_SHADER_RECOMPILER_FRONTEND_DECODE_FOLIAGEMOTION_H_
#define EMULATOR_SRC_GRAPHICS_SHADER_RECOMPILER_FRONTEND_DECODE_FOLIAGEMOTION_H_

#include <cstdint>
#include <span>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::Decoder {

// Astro Bot's plant vertex shaders bend every vertex twice, for this frame and for the last one,
// and use the second result only for the motion vector and for the "plant was touched" value the
// game reads back. The returned code moves the last frame's vertex by this frame's bend instead,
// so a motion vector keeps the movement of plant and camera and leaves out the change of the bend.
// Empty when `shader_hash` is none of these shaders.
[[nodiscard]] std::vector<uint32_t> ShareFoliageBend(uint64_t                  shader_hash,
                                                     std::span<const uint32_t> code);

} // namespace Libs::Graphics::ShaderRecompiler::Decoder

#endif // EMULATOR_SRC_GRAPHICS_SHADER_RECOMPILER_FRONTEND_DECODE_FOLIAGEMOTION_H_
