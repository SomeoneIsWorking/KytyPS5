#include "graphics/host_gpu/renderer/indexClamp.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/liveSwitch.h"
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
#include <cstring>

namespace Libs::Graphics::NativeIndexClamp {

// Default on: an unclamped record can run a draw until the gfx ring times out.
static Live::Switch g_enabled("KYTY_NATIVE_INDEX_CLAMP", Live::ParseDefaultOn);

bool Enabled() {
	return g_enabled.On();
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
		// CommandProcessor::DrawIndirect: min(index_count_per_instance, INDEX_BUFFER_SIZE).
		out[0] = std::min(in[0], inputs.index_buffer_size);
		out[2] += inputs.first_index;
		out[3] += inputs.first_vertex;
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
	std::atomic<uint64_t> dispatches {0};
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

// gpu_index_clamp.comp's Job.
struct Job {
	vk::DeviceAddress args              = 0;
	vk::DeviceAddress count             = 0;
	vk::DeviceAddress slot              = 0;
	vk::DeviceAddress records           = 0;
	uint32_t          stride_dwords     = 0;
	uint32_t          max_count         = 0;
	uint32_t          index_buffer_size = 0;
	uint32_t          generation        = 0;
	uint32_t          first_index       = 0;
	uint32_t          first_vertex      = 0;
};
static_assert(sizeof(Job) == 56);

// The dispatch's group counts, one group per job, padded to the jobs' alignment.
constexpr uint64_t TableHeaderBytes = 16;
static_assert(sizeof(vk::DispatchIndirectCommand) <= TableHeaderBytes);
constexpr uint64_t TableBytes = TableHeaderBytes + JobsPerTable * sizeof(Job);
// Tables made at a time; a frame of Astro Bot uses at most a few dozen.
constexpr uint32_t TablesPerBuffer = 64;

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
	const auto dispatches = g_window.dispatches.exchange(0, std::memory_order_relaxed);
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
	            ", INDEX_BUFFER_SIZE %" PRIu64 "), %" PRIu64 " dispatches%s\n",
	            draws, drawn, clamped, largest >> 32u, largest & 0xffffffffu, dispatches, span);
	std::fflush(stdout);
}

Converter::Converter(RenderContext& context): m_context(context) {}

Converter::~Converter() {
	// RenderContext shuts its scheduler down (draining the completion checks) before members die.
	auto device = m_context.GetGraphics().device;
	if (m_pipeline) device.destroyPipeline(m_pipeline);
	if (m_layout) device.destroyPipelineLayout(m_layout);
}

void Converter::Initialize() {
	if (m_pipeline) {
		return;
	}
	auto&                        graphics = m_context.GetGraphics();
	const vk::PushConstantRange  push {vk::ShaderStageFlagBits::eCompute, 0,
	                                   sizeof(vk::DeviceAddress)};
	vk::PipelineLayoutCreateInfo layout {};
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
	                                        MemoryUsage::Download, RingSize, false,
	                                        vk::BufferUsageFlagBits::eShaderDeviceAddress);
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
	slot.address    = m_ring->BufferDeviceAddress() + offset;
	slot.records    = slot.address + HeaderBytes;
	slot.max_count  = max_count;
	slot.generation = ++m_generation;
	return slot;
}

Converter::Table Converter::TakeTable() {
	{
		const std::scoped_lock lock(m_free_mutex);
		if (!m_free_tables.empty()) {
			const auto table = m_free_tables.back();
			m_free_tables.pop_back();
			return table;
		}
	}
	m_table_buffers.push_back(std::make_unique<Buffer>(
	    m_context.GetGraphics(), m_context.GetCommandScheduler(), MemoryUsage::Upload, 0,
	    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
	        vk::BufferUsageFlagBits::eShaderDeviceAddress,
	    TablesPerBuffer * TableBytes));
	auto* const buffer = m_table_buffers.back().get();
	EXIT_IF(buffer->Mapped().empty());
	const std::scoped_lock lock(m_free_mutex);
	for (uint32_t i = 1; i < TablesPerBuffer; i++) {
		m_free_tables.push_back({buffer, i * TableBytes});
	}
	return {buffer, 0};
}

bool Converter::Joins(uint64_t instance) const {
	return instance != 0 && instance == m_instance && m_jobs < JobsPerTable &&
	       m_tick == m_context.GetCommandScheduler().CurrentTick();
}

void Converter::Record(CommandBuffer& buffer, const Slot& slot, const Inputs& inputs,
                       const Source& source, uint64_t args_addr, bool join) {
	EXIT_IF(inputs.max_count != slot.max_count || inputs.index_buffer_size == 0 ||
	        inputs.stride_dwords < RecordDwords || inputs.has_count != (source.count != 0) ||
	        ((source.args | source.count) & 3u) != 0);
	auto& scheduler = m_context.GetCommandScheduler();
	if (!join) {
		KYTY_GPU_OP_SITE("draw.index_clamp");
		m_table = TakeTable();
		m_jobs  = 0;
		m_tick  = scheduler.CurrentTick();
		// A dispatch cannot be recorded inside dynamic rendering.
		scheduler.EndRendering();
		// Every earlier write (the records' and the count's producer: a shader, a transfer, an
		// upload) before the clamp reads them. Recorded by Sink() below.
		buffer.RequestMemoryBarrier(
		    vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
		    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageRead,
		    BarrierOrigin::IndirectArgs);
		buffer.BindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
		const vk::DeviceAddress jobs =
		    m_table.buffer->BufferDeviceAddress() + m_table.offset + TableHeaderBytes;
		// Sink() records the pending batch (the barrier above) first and resets the push-constant
		// shadow, without draining the CP recorder (as MeshIndirect::Converter::Record).
		auto sink = buffer.Sink();
		sink.pushConstants(m_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(jobs), &jobs);
		sink.dispatchIndirect(m_table.buffer->Handle(), m_table.offset);
		// The clamp's writes before the draws' indirect command reads and the completion checks' host
		// reads. Recorded by the draw's BeginRendering (the instance was ended above, so the barrier
		// cannot be sunk past it).
		buffer.RequestMemoryBarrier(
		    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite,
		    vk::PipelineStageFlagBits2::eDrawIndirect | vk::PipelineStageFlagBits2::eHost,
		    vk::AccessFlagBits2::eIndirectCommandRead | vk::AccessFlagBits2::eHostRead,
		    BarrierOrigin::IndirectArgs);
		scheduler.DeferPriorityOperation([this, table = m_table] {
			const std::scoped_lock lock(m_free_mutex);
			m_free_tables.push_back(table);
		});
		GetTotals().dispatches.fetch_add(1, std::memory_order_relaxed);
		g_window.dispatches.fetch_add(1, std::memory_order_relaxed);
	}
	// The recording is not submitted yet, so the dispatch finds the job and the new group count.
	const Job  job {source.args,        source.count,         slot.address,
	                slot.records,       inputs.stride_dwords, inputs.max_count,
	                inputs.index_buffer_size, slot.generation, inputs.first_index,
	                inputs.first_vertex};
	const auto job_offset = m_table.offset + TableHeaderBytes + uint64_t {m_jobs} * sizeof(Job);
	m_jobs++;
	const vk::DispatchIndirectCommand groups {m_jobs, 1, 1};
	std::memcpy(m_table.buffer->Mapped().data() + job_offset, &job, sizeof(job));
	std::memcpy(m_table.buffer->Mapped().data() + m_table.offset, &groups, sizeof(groups));
	m_table.buffer->Flush(job_offset, sizeof(job));
	m_table.buffer->Flush(m_table.offset, sizeof(groups));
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
	m_ring->Invalidate(slot.offset, HeaderBytes);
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
			std::printf(
			    "NativeIndexClamp: clamped %u of %u drawn records of the draw at args=0x%016" PRIx64
			    " (max %u%s); record %u: count %u -> %u (INDEX_BUFFER_SIZE), instances %u, "
			    "first index %u\n",
			    header[ClampedWord], header[DrawnWord], args_addr, inputs.max_count,
			    inputs.has_count ? ", count buffer" : "", first, header[FirstClampedCountWord],
			    inputs.index_buffer_size, header[FirstClampedInstancesWord],
			    header[FirstClampedIndexWord]);
			std::fflush(stdout);
		}
	}
	MaybeLog();
}

} // namespace Libs::Graphics::NativeIndexClamp
