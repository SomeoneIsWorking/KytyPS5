#include "graphics/host_gpu/renderer/indexClamp.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "gpu_mesh_shaders/gpu_index_clamp_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/gpuOpProfiler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics::NativeIndexClamp {

bool Enabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_NATIVE_INDEX_CLAMP");
		// Default on: an unclamped record can run a draw until the gfx ring times out.
		if (value == nullptr || value[0] == '\0' || std::strcmp(value, "1") == 0 ||
		    std::strcmp(value, "on") == 0) {
			return true;
		}
		if (std::strcmp(value, "0") == 0) {
			return false;
		}
		std::fprintf(stderr, "KYTY_NATIVE_INDEX_CLAMP=%s is not 0, 1 or on; using on\n", value);
		return true;
	}();
	return enabled;
}

Totals& GetTotals() {
	static Totals totals;
	return totals;
}

Result Clamp(const Inputs& inputs, std::span<const uint32_t> args, uint32_t count) {
	Result     result;
	const auto records = inputs.has_count ? std::min(count, inputs.max_count) : inputs.max_count;
	result.records.resize(uint64_t {records} * RecordDwords);
	for (uint32_t i = 0; i < records; i++) {
		const auto* in  = args.data() + uint64_t {i} * inputs.stride_dwords;
		auto*       out = result.records.data() + uint64_t {i} * RecordDwords;
		std::copy_n(in, RecordDwords, out);
		// CommandProcessor::DrawIndirect: min(index_count_per_instance, INDEX_BUFFER_SIZE); the
		// start index, base vertex and instances are the record's.
		out[0] = std::min(in[0], inputs.index_buffer_size);
		if (in[0] == 0 || in[1] == 0) {
			continue;
		}
		result.drawn++;
		result.largest = std::max(result.largest, in[0]);
		if (in[0] > inputs.index_buffer_size) {
			if (result.clamped == 0) {
				result.first_clamped       = i;
				result.first_clamped_count = in[0];
			}
			result.clamped++;
		}
	}
	return result;
}

namespace {

// The 10 s window. Counters are added by Record (draws) and the completion checks; the largest
// count and its draw's INDEX_BUFFER_SIZE are packed (count << 32 | size) so one atomic max keeps
// them paired.
struct Window {
	std::atomic<uint64_t> start_ns {0};
	std::atomic<uint64_t> draws {0};
	std::atomic<uint64_t> drawn {0};
	std::atomic<uint64_t> clamped {0};
	std::atomic<uint64_t> largest {0};
};
Window g_window;

constexpr uint64_t WindowNs = 10'000'000'000ull;

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

void AtomicMax(std::atomic<uint64_t>& target, uint64_t value) {
	auto current = target.load(std::memory_order_relaxed);
	while (current < value &&
	       !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
	}
}

// Push constants of gpu_index_clamp.comp, in declaration order.
struct PushData {
	uint32_t args_word         = 0;
	uint32_t stride_dwords     = 0;
	uint32_t max_count         = 0;
	uint32_t has_count         = 0;
	uint32_t count_word        = 0;
	uint32_t index_buffer_size = 0;
	uint32_t generation        = 0;
};
static_assert(sizeof(PushData) == 28);

// 4 MiB: about 50 full slots of MaxRecords, thousands of the usual one-record slots. A slot is
// reused only after the recording that wrote it and its completion check finished (a Download ring
// waits for both on wrap).
constexpr uint64_t RingSize = uint64_t {4} << 20u;

} // namespace

void MaybeLog() {
	const auto now   = NowNs();
	auto       start = g_window.start_ns.load(std::memory_order_relaxed);
	if (start == 0) {
		g_window.start_ns.compare_exchange_strong(start, now, std::memory_order_relaxed);
		return;
	}
	if (now - start < WindowNs || g_window.draws.load(std::memory_order_relaxed) == 0) {
		return;
	}
	// One caller ends the window.
	if (!g_window.start_ns.compare_exchange_strong(start, now, std::memory_order_relaxed)) {
		return;
	}
	const auto draws    = g_window.draws.exchange(0, std::memory_order_relaxed);
	const auto drawn    = g_window.drawn.exchange(0, std::memory_order_relaxed);
	const auto clamped  = g_window.clamped.exchange(0, std::memory_order_relaxed);
	const auto largest  = g_window.largest.exchange(0, std::memory_order_relaxed);
	const auto seconds  = static_cast<double>(now - start) / 1e9;
	char       span[32] = "";
	if (seconds >= 11.0) {
		// No draw ended the window on time: the counts cover this longer span.
		std::snprintf(span, sizeof(span), " over %.1f s", seconds);
	}
	std::printf("NativeIndexClamp 10s: %" PRIu64 " native indexed draws, %" PRIu64
	            " records drawn, %" PRIu64 " records clamped (largest count %" PRIu64
	            ", INDEX_BUFFER_SIZE %" PRIu64 ")%s\n",
	            draws, drawn, clamped, largest >> 32u, largest & 0xffffffffu, span);
	std::fflush(stdout);
}

Converter::Converter(RenderContext& context): m_context(context) {}

Converter::~Converter() {
	// RenderContext shuts its scheduler down (draining the completion checks) before members die.
	auto device = m_context.GetGraphics().device;
	if (m_pipeline) device.destroyPipeline(m_pipeline);
	if (m_layout) device.destroyPipelineLayout(m_layout);
	if (m_descriptors) device.destroyDescriptorSetLayout(m_descriptors);
}

void Converter::Initialize() {
	if (m_pipeline) {
		return;
	}
	// Push descriptors (VK_KHR_push_descriptor) are required by the renderer itself.
	auto&                                               graphics = m_context.GetGraphics();
	const std::array<vk::DescriptorSetLayoutBinding, 3> bindings {{
	    {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
	    {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
	    {2, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
	}};
	vk::DescriptorSetLayoutCreateInfo                   descriptor {};
	descriptor.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptor.bindingCount = static_cast<uint32_t>(bindings.size());
	descriptor.pBindings    = bindings.data();
	RequireVulkanSuccess(
	    graphics.device.createDescriptorSetLayout(&descriptor, nullptr, &m_descriptors),
	    "create index-clamp descriptors");
	const vk::PushConstantRange  push {vk::ShaderStageFlagBits::eCompute, 0, sizeof(PushData)};
	vk::PipelineLayoutCreateInfo layout {};
	layout.setLayoutCount         = 1;
	layout.pSetLayouts            = &m_descriptors;
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges    = &push;
	RequireVulkanSuccess(graphics.device.createPipelineLayout(&layout, nullptr, &m_layout),
	                     "create index-clamp layout");
	const auto                    module = CompileSPV(GPU_INDEX_CLAMP_SPV, graphics.device);
	vk::ComputePipelineCreateInfo pipeline {};
	pipeline.layout       = m_layout;
	pipeline.stage.stage  = vk::ShaderStageFlagBits::eCompute;
	pipeline.stage.module = module;
	pipeline.stage.pName  = "main";
	const auto result =
	    graphics.device.createComputePipelines(nullptr, 1, &pipeline, nullptr, &m_pipeline);
	graphics.device.destroyShaderModule(module);
	RequireVulkanSuccess(result, "create index-clamp pipeline");
	m_ring = std::make_unique<StreamBuffer>(graphics, m_context.GetCommandScheduler(),
	                                        MemoryUsage::Download, RingSize, false);
	SetVulkanObjectNameF(graphics.device, m_ring->Handle(), "Kyty.IndexClampRing");
}

Converter::Slot Converter::Reserve(uint32_t max_count) {
	EXIT_IF(max_count == 0 || max_count > MaxRecords);
	Initialize();
	const auto size             = SlotBytes(max_count);
	const auto alignment        = m_context.GetGraphics().StorageMinAlignment();
	const auto [mapped, offset] = m_ring->Map(size, alignment);
	EXIT_IF(mapped == nullptr);
	m_ring->Commit();
	Slot slot;
	slot.buffer     = m_ring->Handle();
	slot.offset     = offset;
	slot.max_count  = max_count;
	slot.generation = ++m_generation;
	return slot;
}

void Converter::Record(CommandBuffer& buffer, const Slot& slot, const Inputs& inputs,
                       vk::Buffer args, uint64_t args_offset, vk::Buffer count,
                       uint64_t count_offset, uint64_t args_addr) {
	KYTY_GPU_OP_SITE("draw.index_clamp");
	EXIT_IF(inputs.max_count != slot.max_count || inputs.index_buffer_size == 0 ||
	        inputs.stride_dwords < RecordDwords);
	Initialize();
	auto& graphics  = m_context.GetGraphics();
	auto& scheduler = m_context.GetCommandScheduler();
	// A dispatch cannot be recorded inside dynamic rendering.
	scheduler.EndRendering();
	// Every earlier write (the records' and the count's producer: a shader, a transfer, an
	// upload) before the clamp reads them. Recorded by Sink() below.
	buffer.RequestMemoryBarrier(
	    vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
	    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageRead,
	    BarrierOrigin::IndirectArgs);
	const auto storage_alignment = graphics.StorageMinAlignment();
	const auto args_size =
	    uint64_t {inputs.max_count - 1u} * inputs.stride_dwords * 4u + RecordBytes;
	const auto args_aligned = Common::AlignDown(args_offset, storage_alignment);
	EXIT_IF(((args_offset - args_aligned) & 3u) != 0);
	// Without a count buffer binding 1 repeats the records (the shader does not read it).
	const auto count_buffer  = inputs.has_count ? count : args;
	const auto count_at      = inputs.has_count ? count_offset : args_offset;
	const auto count_aligned = Common::AlignDown(count_at, storage_alignment);
	EXIT_IF(((count_at - count_aligned) & 3u) != 0);
	const std::array<vk::DescriptorBufferInfo, 3> infos {{
	    {args, args_aligned, args_offset - args_aligned + args_size},
	    {count_buffer, count_aligned, count_at - count_aligned + 4u},
	    {slot.buffer, slot.offset, SlotBytes(slot.max_count)},
	}};
	std::array<vk::WriteDescriptorSet, 3>         writes {};
	for (uint32_t i = 0; i < writes.size(); i++) {
		writes[i].dstBinding      = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType  = vk::DescriptorType::eStorageBuffer;
		writes[i].pBufferInfo     = &infos[i];
	}
	buffer.BindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
	(void)buffer.PushDescriptors(vk::PipelineBindPoint::eCompute, m_layout, 0,
	                             static_cast<uint32_t>(writes.size()), writes.data());
	PushData push;
	push.args_word         = static_cast<uint32_t>((args_offset - args_aligned) / 4u);
	push.stride_dwords     = inputs.stride_dwords;
	push.max_count         = inputs.max_count;
	push.has_count         = inputs.has_count ? 1u : 0u;
	push.count_word        = static_cast<uint32_t>((count_at - count_aligned) / 4u);
	push.index_buffer_size = inputs.index_buffer_size;
	push.generation        = slot.generation;
	// Sink() records the pending batch (the barrier above) first and resets the push-constant
	// shadow, without draining the CP recorder (as MeshIndirect::Converter::Record).
	auto sink = buffer.Sink();
	sink.pushConstants(m_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
	sink.dispatch(1, 1, 1);
	// The clamp's writes before the draw's indirect command reads and the completion check's host
	// read. Recorded by the draw's BeginRendering (the instance was ended above, so the barrier
	// cannot be sunk past it).
	buffer.RequestMemoryBarrier(
	    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite,
	    vk::PipelineStageFlagBits2::eDrawIndirect | vk::PipelineStageFlagBits2::eHost,
	    vk::AccessFlagBits2::eIndirectCommandRead | vk::AccessFlagBits2::eHostRead,
	    BarrierOrigin::IndirectArgs);
	scheduler.DeferPriorityOperation(
	    [this, slot, inputs, args_addr] { Check(slot, inputs, args_addr); });
	GetTotals().draws.fetch_add(1, std::memory_order_relaxed);
	g_window.draws.fetch_add(1, std::memory_order_relaxed);
	MaybeLog();
}

std::vector<uint32_t> Converter::ReadSlot(const Slot& slot) const {
	const auto            size = SlotBytes(slot.max_count);
	std::vector<uint32_t> words(size / 4u);
	m_ring->Invalidate(slot.offset, size);
	std::memcpy(words.data(), m_ring->Mapped().data() + slot.offset, size);
	return words;
}

void Converter::Check(const Slot& slot, const Inputs& inputs, uint64_t args_addr) {
	// Completion runner: the recording that wrote the slot has finished. Only the header is read.
	auto&                              totals = GetTotals();
	std::array<uint32_t, HeaderDwords> header {};
	m_ring->Invalidate(slot.offset, SlotBytes(slot.max_count));
	std::memcpy(header.data(), m_ring->Mapped().data() + slot.offset, HeaderBytes);
	if (header[GenerationWord] != slot.generation) {
		// Not reachable with the Download ring (reuse waits for this check); counted, not trusted.
		totals.stale.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	totals.checks.fetch_add(1, std::memory_order_relaxed);
	totals.drawn.fetch_add(header[DrawnWord], std::memory_order_relaxed);
	totals.clamped.fetch_add(header[ClampedWord], std::memory_order_relaxed);
	g_window.drawn.fetch_add(header[DrawnWord], std::memory_order_relaxed);
	g_window.clamped.fetch_add(header[ClampedWord], std::memory_order_relaxed);
	if (header[DrawnWord] != 0) {
		AtomicMax(g_window.largest,
		          (uint64_t {header[LargestWord]} << 32u) | inputs.index_buffer_size);
	}
	if (header[ClampedWord] != 0) {
		static std::atomic<uint32_t> logged {0};
		const auto                   first = header[FirstClampedWord];
		if (first < slot.max_count && logged.fetch_add(1, std::memory_order_relaxed) < 16) {
			std::array<uint32_t, RecordDwords> record {};
			std::memcpy(record.data(),
			            m_ring->Mapped().data() + slot.RecordsOffset() +
			                uint64_t {first} * RecordBytes,
			            RecordBytes);
			std::printf(
			    "NativeIndexClamp: clamped %u of %u drawn records of the draw at args=0x%016" PRIx64
			    " (max %u%s); record %u: count %u -> %u (INDEX_BUFFER_SIZE), instances %u, "
			    "first index %u, base vertex %d, first instance %u\n",
			    header[ClampedWord], header[DrawnWord], args_addr, inputs.max_count,
			    inputs.has_count ? ", count buffer" : "", first, header[FirstClampedCountWord],
			    record[0], record[1], record[2], static_cast<int32_t>(record[3]), record[4]);
			std::fflush(stdout);
		}
	}
	MaybeLog();
}

} // namespace Libs::Graphics::NativeIndexClamp
