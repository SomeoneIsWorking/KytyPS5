#include "graphics/shader/recompiler/frontend/decode/FoliageMotion.h"

#include <algorithm>
#include <array>

namespace Libs::Graphics::ShaderRecompiler::Decoder {

namespace {

struct Vec3 {
	uint8_t x, y, z;
};

// Positions in words of the code, registers as VGPR numbers.
struct Shader {
	uint64_t hash;
	uint32_t words;
	uint32_t touch_sum;  // an instruction of one word, reached with `touch` still whole
	uint32_t last_frame; // the last frame's bend, up to `resume`
	uint32_t resume;
	Vec3     touch;    // how far the plant is pushed aside
	Vec3     previous; // last frame's vertex: unbent before last_frame, bent from resume on
	Vec3     current;  // this frame's vertex, bent
	Vec3     unbent;   // this frame's vertex, unbent
	uint8_t  touched;  // the value read back, 0 to 1
};

constexpr std::array<Shader, 3> Shaders {{
    {0xa93d2973527d02e9,
	 3824,
	 1802,
	 2039,
	 3451,
	 {75, 74, 76},
	 {50, 51, 52},
	 {23, 24, 25},
	 {53, 54, 55},
	 26},
    {0x3f4ade30dbfc6e0e,
	 3864,
	 1835,
	 2070,
	 3482,
	 {119, 76, 77},
	 {50, 51, 52},
	 {23, 24, 25},
	 {70, 71, 72},
	 26},
    {0x3a12b9a535b6126a,
	 4452,
	 2369,
	 2605,
	 4072,
	 {98, 97, 96},
	 {62, 63, 64},
	 {23, 24, 27},
	 {70, 74, 75},
	 28},
}};

// Not used by any of the shaders between touch_sum and last_frame, nor after resume.
constexpr uint32_t Scratch = 110;

enum Vop2 : uint32_t { AddF32 = 0x03, SubF32 = 0x04, MulF32 = 0x08, MacF32 = 0x1f };

constexpr uint32_t Binary(Vop2 op, uint32_t dst, uint32_t a, uint32_t b) {
	return op << 25u | dst << 17u | b << 9u | (0x100u + a);
}

constexpr uint32_t Branch(uint32_t at, uint32_t target) {
	return 0xbf820000u | ((target - at - 1u) & 0xffffu);
}

} // namespace

std::vector<uint32_t> ShareFoliageBend(uint64_t shader_hash, std::span<const uint32_t> code) {
	const auto* shader = std::ranges::find(Shaders, shader_hash, &Shader::hash);
	if (shader == Shaders.end() || code.size() < shader->words) {
		return {};
	}
	std::vector<uint32_t> out(code.begin(), code.end());

	auto       at   = shader->last_frame;
	const auto emit = [&](std::initializer_list<uint32_t> words) {
		for (const auto word: words) {
			out[at++] = word;
		}
	};
	const auto shift = [&](uint32_t previous, uint32_t current, uint32_t unbent) {
		emit({Binary(AddF32, previous, previous, current),
		      Binary(SubF32, previous, previous, unbent)});
	};
	shift(shader->previous.x, shader->current.x, shader->unbent.x);
	shift(shader->previous.y, shader->current.y, shader->unbent.y);
	shift(shader->previous.z, shader->current.z, shader->unbent.z);
	emit({
	    0x7e006700u | Scratch << 17u | Scratch, // v_sqrt_f32 scratch, scratch
	    0xd5088000u | shader->touched,          // v_mul_f32 touched, 10.0, scratch clamp
	    0x020000ffu | (0x100u + Scratch) << 9u,
	    0x41200000u,
	    0xf4080110u,
	    0xfa000040u,
	    0xbf8cc07fu, // s_load_dwordx4 s[4:7], s[32:33], 0x40
	    0xf4280002u,
	    0xfa0001f0u,
	    0xbf8cc07fu, // s_buffer_load_dwordx4 s[0:3], s[4:7], 0x1f0
	    0xd404006au,
	    0x02010003u, // v_cmp_gt_f32 vcc, s3, 0
	});
	out[at] = Branch(at, shader->resume);
	at++;

	// The place of touch_sum has room for a branch only: its instruction moves into the free code.
	const auto  moved      = out[shader->touch_sum];
	const auto& touch      = shader->touch;
	out[shader->touch_sum] = Branch(shader->touch_sum, at);
	emit({Binary(MulF32, Scratch, touch.x, touch.x), Binary(MacF32, Scratch, touch.y, touch.y),
	      Binary(MacF32, Scratch, touch.z, touch.z), moved});
	out[at] = Branch(at, shader->touch_sum + 1u);
	return out;
}

} // namespace Libs::Graphics::ShaderRecompiler::Decoder
