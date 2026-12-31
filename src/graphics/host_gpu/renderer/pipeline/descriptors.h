#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORS_H_

#include "common/assert.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/shaderBindings.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

namespace Libs::Graphics {

class RenderContext;
struct ShaderStageRuntime;

namespace DrawPrep {
struct StagePlan;
} // namespace DrawPrep

struct TextureBinding {
	ImageId                    image_id;
	vk::ImageView              image_view = nullptr;
	TextureCache::ImageDesc    desc;
	vk::ImageLayout            layout = vk::ImageLayout::eUndefined;
	std::vector<vk::ImageView> mip_views;
	// TextureBindingMemo entry (slot, unique tag) whose description `desc` equals; tag 0: none.
	uint64_t                   memo_tag  = 0;
	uint32_t                   memo_slot = 0;
};

struct PreparedBindings {
	struct BufferSource {
		uint64_t address = 0;
		uint64_t size    = 0;
		BufferId id;
	};

	// The draw owns the immutable compiled-program/runtime-snapshot association through commit.
	const ShaderStageRuntime* runtime = nullptr;
	// Keep the resolved guest range through cache preparation; only the host buffer ID may
	// become stale and need resolving again when bindings are rebound.
	std::vector<BufferSource>             buffer_sources;
	std::vector<vk::DescriptorBufferInfo> buffers;
	// The offset adjustment and the proof of every read in `buffers`. They stay for the stage's next
	// use with the same program: a range that is the same then keeps its descriptor while the proof
	// holds (RebindBuffers). No signature: looked up again.
	std::vector<uint32_t>                                buffer_offsets;
	std::vector<BufferCache::ReadProof>                  buffer_proofs;
	const ShaderRecompiler::IR::CompiledShaderInfo*      buffers_program = nullptr;
	std::vector<TextureBinding>           images;
	std::vector<vk::Sampler>              samplers;
	vk::DescriptorBufferInfo              gds {nullptr, 0, VK_WHOLE_SIZE};
	vk::DescriptorBufferInfo              flattened_srt;
	vk::DescriptorBufferInfo              shader_data_buffer;
	vk::DescriptorBufferInfo              shared_memory;
	std::vector<uint32_t>                 shader_data;
	// Workgroup count of a direct compute dispatch, for write-range proofs that bound addresses
	// by workgroup ids. Unknown for draws and indirect dispatches.
	std::array<uint32_t, 3>               dispatch_groups {};
	bool                                  has_dispatch_groups = false;
	// GET_LOD_STATS: some image of the stage has a mip-statistics counter (its per-draw field lacks
	// the no-counter flag), set with the fields in RebindBuffers. mip_stats_canary: bind the
	// verify canary instead of the counters (KYTY_LOD_STATS_PLAIN_VARIANT=verify, draw path).
	bool                                  mip_stats_active = false;
	bool                                  mip_stats_canary = false;
	// KYTY_DRAW_SEQUENCE_FAST (textures): the program and T# words `images` were last resolved from
	// by RenderExecutor::PrepareBindings (null program: none).
	const ShaderRecompiler::IR::CompiledShaderInfo*      texture_program = nullptr;
	std::vector<ShaderRecompiler::IR::DescriptorValue> texture_words;
	// The stage's earlier texture sets (program, T# words, resolved bindings), most recent first,
	// for stages alternating between a few sets (desert mesh stamps: about three per frame). Swapped
	// with the current set, never copied; their bindings are revalidated like the current ones.
	struct TextureSet {
		const ShaderRecompiler::IR::CompiledShaderInfo*      program = nullptr;
		std::vector<ShaderRecompiler::IR::DescriptorValue> words;
		std::vector<TextureBinding>                         images;
	};
	std::array<TextureSet, 3> texture_history {};
	// KYTY_XFRAME_REUSE=verify: the current set came from the cross-frame store and passed its
	// revalidation; RebindImages checks the views it acquires (reset by PrepareBindings).
	bool xframe_verify_views = false;
	// RebindBuffers: flattened_srt or shader_data_buffer was allocated for this binding (not a
	// reused upload of the same recording), so no earlier descriptor set refers to it.
	bool                                  fresh_upload = false;
	uint64_t                              write_preparation_tick = UINT64_MAX;
	// KYTY_DRAW_PREP_BINDINGS: the committed draw's plan for this stage (set by PrepareBindings,
	// null for dispatches and draws without a plan), and whether shader_data is the plan's
	// (user dwords and mip-statistics fields filled in, memory offsets zero).
	DrawPrep::StagePlan*                  plan             = nullptr;
	bool                                  plan_shader_data = false;
	// Draw resolution (drawResolve.h): bit i, FindBuffers took binding i's buffer from the plan's resolution.
	uint64_t                              resolved_buffers = 0;
};

// NoteBufferOutOfBoundsMode's combination of a V# (OOB_SELECT, stride, swizzle, ADD_TID): the bit
// index it logs once per run.
[[nodiscard]] uint32_t BufferOutOfBoundsCombination(const ShaderBufferResource& descriptor);
// The size FindBuffers binds at most for a read through an unbounded V# (NUM_RECORDS = ~0).
[[nodiscard]] uint64_t UnboundedReadLimit(const GraphicContext& graphics);
// KYTY_BUFFER_RANGE_FIXES (descriptors.cpp).
[[nodiscard]] bool BufferRangeFixesEnabled();
// Whether buffer binding i is also bound as a uniform buffer (KYTY_UNIFORM_BUFFERS), for i = 0, 1,
// ... in order: walks the layout's sorted uniform-view indices beside the bindings.
class UniformViewWalk {
public:
	explicit UniformViewWalk(const ShaderRecompiler::IR::BindingLayout& layout);
	[[nodiscard]] bool Next(uint32_t i) {
		const bool view = m_next < m_indices.size() && m_indices[m_next] == i;
		m_next += view ? 1u : 0u;
		return view;
	}

private:
	std::span<const uint32_t> m_indices;
	size_t                    m_next = 0;
};
// A binding RebindBuffers binds as a plain read: not written, and no image aliases to synchronize.
[[nodiscard]] bool IsPlainReadBinding(const ShaderRecompiler::IR::BufferResource& resource);
// The storage descriptor and shader-data offset adjustment of a read of guest
// [address, address + size) in `buffer`, as RebindBuffers builds them; false where they are
// unsupported (the normal lookup then stops the emulator).
[[nodiscard]] bool ReadBindingDescriptor(const GraphicContext& graphics, const Buffer& buffer,
                                         uint64_t address, uint64_t size, bool uniform_view,
                                         vk::DescriptorBufferInfo& descriptor,
                                         uint32_t&                 buffer_offset);
// The final sampler dwords of a program's sampler binding (depth-compare bits cleared unless the
// shader compares, point filtering forced where the shader needs it): the SamplerCache key.
[[nodiscard]] ShaderSamplerResource
NativeSamplerDescriptor(const ShaderRecompiler::IR::CompiledShaderInfo& program, uint32_t index,
                        const ShaderRecompiler::IR::DescriptorValue& value);
// The user-data dwords of a stage's shader data (PrepareBindings), appended to `shader_data`.
void AppendUserShaderData(const ShaderRecompiler::IR::CompiledShaderInfo& program,
                          const ShaderRecompiler::IR::ResourceSnapshot&   snapshot,
                          std::vector<uint32_t>&                          shader_data);
// The GET_LOD_STATS field of every instrumented image (RebindBuffers), written into the
// shader data; true when some image has a mip-statistics counter.
bool WriteMipStatsFields(const ShaderRecompiler::IR::CompiledShaderInfo& program,
                         const ShaderRecompiler::IR::ResourceSnapshot&   snapshot,
                         std::vector<uint32_t>&                          shader_data);

// Description of the fallback image for a null shader image descriptor.
[[nodiscard]] TextureCache::ImageDesc
NullTextureDesc(const ShaderRecompiler::IR::ImageResource& resource,
                TextureCache::BindingType binding);

[[nodiscard]] vk::DescriptorType
NativeDescriptorType(ShaderRecompiler::IR::DescriptorBindingKind kind);
[[nodiscard]] uint32_t
NativeDescriptorCount(const ShaderRecompiler::IR::DescriptorBinding& binding);
// Arrays with room for everything appended: the writes point into the other two.
struct DescriptorArrays {
	std::vector<vk::DescriptorBufferInfo>& buffers;
	std::vector<vk::DescriptorImageInfo>&  images;
	std::vector<vk::WriteDescriptorSet>&   writes;
};
// The descriptor writes of a stage's bindings. buffers_only: neither images nor samplers. pushed:
// the buffers of an earlier push with the same layout still in effect; only changed ones are written.
void AppendStageDescriptors(RenderContext& context, const PreparedBindings& descriptors,
                            bool buffers_only, std::vector<uint32_t>& occurrences,
                            const DescriptorArrays& out,
                            const std::vector<vk::DescriptorBufferInfo>* pushed);
[[nodiscard]] vk::DescriptorImageInfo MakeImageInfo(const TextureBinding& texture,
                                                    uint32_t              element = 0);

template <typename T>
[[nodiscard]] T DecodeNativeDescriptor(const ShaderRecompiler::IR::DescriptorValue& value) {
	static_assert(std::is_trivially_copyable_v<T>);
	static_assert(sizeof(T) % sizeof(uint32_t) == 0);
	T result {};
	EXIT_IF(value.dword_count < sizeof(result) / sizeof(uint32_t));
	std::memcpy(&result, value.dwords.data(), sizeof(result));
	return result;
}

[[nodiscard]] bool IsSupportedDepthTextureEncoding(const ShaderTextureResource& descriptor,
                                                   bool r128 = false);
[[nodiscard]] bool IsSupportedSampledDepthBinding(const ShaderRecompiler::IR::ImageResource& resource,
                                                   const ShaderTextureResource& descriptor,
                                                   vk::Format image_format, vk::Format view_format);
[[nodiscard]] uint64_t SampledDepthBindingSignature(const ShaderRecompiler::IR::ImageResource& resource,
                                                    const ShaderTextureResource& descriptor,
                                                    vk::Format image_format, vk::Format view_format);
// Exits on an unsupported storage view unless `fatal` is false: then it prints the report (once)
// and returns false.
bool ValidateStorageTexture(const ShaderRecompiler::IR::ImageResource& resource,
                            const ShaderTextureResource& descriptor, uint64_t size,
                            bool fatal = true);

struct RenderColorInfo;
// ASTROHYBRID_PASS_TRACE (passTrace.h): one line for a traced draw or dispatch.
void TracePass(TextureCache& cache, const char* kind, std::span<PreparedBindings* const> stages,
               std::span<const RenderColorInfo> colors);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORS_H_
