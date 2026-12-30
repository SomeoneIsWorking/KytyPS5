#include "graphics/guest_gpu/capture/cpReplay.h"

#include "graphics/guest_gpu/capture/cpCaptureFile.h"
#include "graphics/guest_gpu/capture/frameMeter.h"
#include "graphics/guest_gpu/command_processor/cpOps.h"
#include "graphics/guest_gpu/command_processor/unitCensus.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/shader/shader.h"
#include "graphics/host_gpu/renderer/drawPrep/commitStats.h"
#include "graphics/host_gpu/renderer/drawPrep/drawResolve.h"
#include "graphics/host_gpu/renderer/drawPrep/drawRun.h"
#include "graphics/host_gpu/renderer/drawPrep/resolveCensus.h"
#include "graphics/host_gpu/renderer/drawPrep/resolveDigest.h"
#include "graphics/host_gpu/renderer/drawPrep/textureSetCensus.h"
#include "kernel/memory.h"
#include "libs/agc.h"

#include <xxhash.h>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace Libs::Graphics::CpCapture {

namespace {

namespace Memory = LibKernel::Memory;

constexpr int GuestMapFixed = 0x10;
// A capture feed with no completion and no wait its next delta answers for this long is stuck.
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define KYTY_CP_REPLAY_SANITIZED 1
#endif
#endif
#if defined(KYTY_CP_REPLAY_SANITIZED)
// ThreadSanitizer runs the GPU thread many times slower; a pipeline build alone can take 10 s.
constexpr uint64_t StallNs = 600'000'000'000;
#else
constexpr uint64_t StallNs = 10'000'000'000;
#endif
// events.zst frames decoded ahead of the feed, and the threads decoding them.
constexpr uint32_t FramesAhead   = 16;
// How many later intervals' command-processor writes a delta's data must not overwrite.
constexpr size_t LaterIntervals = 8;
constexpr uint32_t DecodeThreads = 4;
// CPU read/write, GPU read/write.
constexpr int ForeignProtection = 0x33;

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

std::string Format(const char* format, uint64_t a, uint64_t b = 0, int64_t c = 0) {
	char text[256];
	std::snprintf(text, sizeof(text), format, a, b, c);
	return text;
}

template <typename T>
bool Payload(std::span<const uint8_t> payload, T* out) {
	if (payload.size() < sizeof(T)) {
		return false;
	}
	std::memcpy(out, payload.data(), sizeof(T));
	return true;
}

// events.zst frames (one per submission, offsets in events.idx) decoded ahead of the feed by
// worker threads, so the feed only writes guest bytes and submits.
class EventFrames {
public:
	EventFrames() = default;
	~EventFrames() {
		{
			std::scoped_lock lock(m_mutex);
			m_stop = true;
		}
		m_changed.notify_all();
		for (auto& worker: m_workers) {
			worker.join();
		}
	}
	EventFrames(const EventFrames&)            = delete;
	EventFrames& operator=(const EventFrames&) = delete;

	[[nodiscard]] bool Open(const std::string& directory, uint32_t threads, uint32_t ahead) {
		auto* index = std::fopen((directory + "/events.idx").c_str(), "rb");
		if (index == nullptr) {
			return false;
		}
		uint64_t offset = 0;
		while (std::fread(&offset, sizeof(offset), 1, index) == 1) {
			m_offsets.push_back(offset);
		}
		std::fclose(index);
		m_path = directory + "/events.zst";
		std::error_code error;
		const auto      size = std::filesystem::file_size(m_path, error);
		if (error || m_offsets.empty()) {
			return false;
		}
		m_offsets.push_back(size);
		m_slots.resize(ahead);
		for (uint32_t i = 0; i < threads; i++) {
			m_workers.emplace_back([this] { Decode(); });
		}
		return true;
	}
	[[nodiscard]] size_t Count() const noexcept { return m_offsets.size() - 1; }
	// Frame `frame`'s records (waits for its decode); nullptr when it cannot be decoded.
	[[nodiscard]] const std::vector<uint8_t>* Take(size_t frame) {
		std::unique_lock lock(m_mutex);
		auto&            slot = m_slots[frame % m_slots.size()];
		m_changed.wait(lock, [&] { return slot.frame == frame && slot.ready; });
		return slot.failed ? nullptr : &slot.bytes;
	}
	void Release(size_t frame) {
		{
			std::scoped_lock lock(m_mutex);
			auto&            slot = m_slots[frame % m_slots.size()];
			slot.ready            = false;
			m_released            = frame + 1;
		}
		m_changed.notify_all();
	}

private:
	struct Slot {
		size_t               frame  = SIZE_MAX;
		bool                 ready  = false;
		bool                 failed = false;
		std::vector<uint8_t> bytes;
	};
	void Decode() {
		std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(std::fopen(m_path.c_str(), "rb"), &std::fclose);
		std::vector<uint8_t>                            bytes;
		for (;;) {
			size_t frame = 0;
			{
				std::unique_lock lock(m_mutex);
				m_changed.wait(lock, [&] {
					return m_stop || (m_next < Count() && m_next < m_released + m_slots.size());
				});
				if (m_stop) {
					return;
				}
				frame = m_next++;
			}
			const bool ok = file != nullptr &&
			                DecodeFrame(file.get(), m_offsets[frame], m_offsets[frame + 1] - m_offsets[frame], &bytes);
			{
				std::scoped_lock lock(m_mutex);
				auto&            slot = m_slots[frame % m_slots.size()];
				slot.bytes.swap(bytes);
				slot.frame  = frame;
				slot.failed = !ok;
				slot.ready  = true;
			}
			m_changed.notify_all();
		}
	}

	std::string              m_path;
	std::vector<uint64_t>    m_offsets;
	std::vector<Slot>        m_slots;
	std::vector<std::thread> m_workers;
	std::mutex               m_mutex;
	std::condition_variable  m_changed;
	size_t                   m_next     = 0;
	size_t                   m_released = 0;
	bool                     m_stop     = false;
};

struct Table {
	std::vector<RangeRecord>      ranges;
	std::vector<AllocationRecord> allocations;
};

class Replayer {
public:
	explicit Replayer(const ReplayOptions& options): m_options(options) {}

	ReplayResult Run() {
		m_gpu = Gen5Driver::DriverGpu();
		if (m_gpu == nullptr) {
			return Error("the renderer is not running");
		}
		const auto restore_start = NowNs();
		if (!RestoreState() || !RestoreMemory()) {
			return m_result;
		}
		m_result.restore_ms = static_cast<double>(NowNs() - restore_start) * 1e-6;
		auto meter          = CpGaps::Enabled() ? std::make_unique<FrameMeter>(0) : nullptr;
		const auto feed_start = NowNs();
		if (!FeedEvents()) {
			return m_result;
		}
		m_gpu->WaitUntilIdle();
		m_result.feed_ms    = static_cast<double>(NowNs() - feed_start) * 1e-6;
		const auto digest   = m_gpu->OpDigest();
		m_result.digest     = digest.sum;
		m_result.digest_ops = digest.ops;
		DrawPrep::ResolveCensus::Report();
		DrawPrep::ResolveDigest::Report();
		DrawPrep::ReportResolveTotals();
		CommitStats::Report();
		DrawRun::PrintSummary(true);
		if (TextureSetCensus::Enabled()) {
			TextureSetCensus::Get().Report();
		}
		CpSeq::ReportVerifyTotals();
		CpSeq::UnitCensus::Report();
		if (meter != nullptr) {
			const char* const names[1] = {"replay"};
			m_result.instructions      = meter->CountsInstructions();
			if (!FrameMeter::WriteCsv(m_options.output + "/frames.csv", meter->Frames(), names, 1)) {
				return Error("cannot write frames.csv");
			}
		}
		m_result.ok = true;
		return m_result;
	}

private:
	ReplayResult Error(const std::string& error) {
		m_result.ok    = false;
		m_result.error = error;
		return m_result;
	}
	bool Fail(const std::string& error) {
		(void)Error(error);
		return false;
	}

	bool RestoreState() {
		Reader in;
		if (!in.Open(m_options.directory + "/state.zst")) {
			return Fail("cannot open state.zst");
		}
		RecordHeader         header;
		std::vector<uint8_t> payload;
		Table                table;
		std::vector<std::vector<uint8_t>> videoout;
		std::vector<ShaderRecord>         shaders;
		std::vector<ForeignRecord>        foreign;
		std::vector<std::pair<uint32_t, std::vector<uint8_t>>> compute;
		bool versioned = false;
		while (in.Next(&header, &payload)) {
			switch (header.kind) {
				case Record::Version: {
					uint32_t version = 0;
					versioned        = Payload(payload, &version) && version == FormatVersion;
					break;
				}
				case Record::Range: {
					RangeRecord range;
					if (Payload(payload, &range)) {
						table.ranges.push_back(range);
					}
					break;
				}
				case Record::Allocation: {
					AllocationRecord allocation;
					if (Payload(payload, &allocation)) {
						table.allocations.push_back(allocation);
					}
					break;
				}
				case Record::Shader: {
					ShaderRecord shader;
					if (Payload(payload, &shader)) {
						shaders.push_back(shader);
					}
					break;
				}
				case Record::VideoOutCall: videoout.push_back(payload); break;
				case Record::Foreign: {
					ForeignRecord range;
					if (Payload(payload, &range)) {
						foreign.push_back(range);
					}
					break;
				}
				case Record::ComputeState: {
					uint32_t queue = 0;
					if (Payload(payload, &queue)) {
						compute.emplace_back(queue, std::vector<uint8_t>(payload.begin() + sizeof(queue), payload.end()));
					}
					break;
				}
				default: break;
			}
		}
		if (in.Failed() || !versioned) {
			return Fail("state.zst is unreadable or of another format version");
		}
		if (!ApplyTable(table)) {
			return false;
		}
		for (const auto& range: foreign) {
			void*      address = reinterpret_cast<void*>(range.start);
			const auto result  = Memory::KernelMapNamedFlexibleMemory(&address, range.size, ForeignProtection,
			                                                          GuestMapFixed, "cp-capture-foreign");
			if (result != 0 || reinterpret_cast<uint64_t>(address) != range.start) {
				return Fail(Format("foreign range 0x%" PRIx64 " + 0x%" PRIx64 " could not be mapped (%" PRId64 ")",
				                   range.start, range.size, result));
			}
		}
		for (const auto& shader: shaders) {
			ShaderMappedData data;
			data.type                = static_cast<Prospero::ShaderBinaryType>(shader.type);
			data.user_data           = reinterpret_cast<ShaderUserData*>(shader.user_data);
			data.input_semantics     = reinterpret_cast<ShaderSemantic*>(shader.input_semantics);
			data.num_input_semantics = shader.num_input_semantics;
			data.code_size_bytes     = shader.code_size_bytes;
			data.scratch_size_dwords = shader.scratch_size_dwords;
			m_shaders.push_back({shader.address, data});
		}
		m_videoout = std::move(videoout);
		m_compute  = std::move(compute);
		return true;
	}

	// Creates the allocations and mappings of `table` that do not exist yet and removes direct and
	// flexible mappings that are not in it.
	bool ApplyTable(const Table& table) {
		const auto existing_allocations = Memory::DirectAllocations();
		for (const auto& allocation: table.allocations) {
			const auto same = std::any_of(existing_allocations.begin(), existing_allocations.end(), [&](const auto& a) {
				return a.start == allocation.start && a.size == allocation.size;
			});
			if (same) {
				continue;
			}
			int64_t address = 0;
			const auto result = Memory::KernelAllocateDirectMemory(
			    static_cast<int64_t>(allocation.start), static_cast<int64_t>(allocation.start + allocation.size),
			    allocation.size, 0, allocation.memory_type, &address);
			if (result != 0 || static_cast<uint64_t>(address) != allocation.start) {
				return Fail(Format("direct memory 0x%" PRIx64 " + 0x%" PRIx64 " could not be allocated (%" PRId64 ")",
				                   allocation.start, allocation.size, result));
			}
		}
		const auto existing = Memory::VirtualRangeTable();
		for (const auto& range: existing) {
			const bool mapped = std::strcmp(range.type, "direct") == 0 || std::strcmp(range.type, "flexible") == 0;
			const bool kept   = std::any_of(table.ranges.begin(), table.ranges.end(), [&](const RangeRecord& r) {
                return r.start == range.start && r.size == range.size;
            });
			const bool foreign = std::strcmp(range.name, "cp-capture-foreign") == 0;
			if (mapped && !kept && !foreign && m_restored) {
				(void)Memory::KernelMunmap(range.start, range.size);
			}
		}
		for (const auto& range: table.ranges) {
			const bool same = std::any_of(existing.begin(), existing.end(), [&](const auto& e) {
				return e.start == range.start && e.size == range.size && std::strcmp(e.type, range.type) == 0;
			});
			if (same) {
				m_result.skipped_ranges++;
				continue;
			}
			void* address = reinterpret_cast<void*>(range.start);
			int   result  = 0;
			if (std::strcmp(range.type, "direct") == 0) {
				result = Memory::KernelMapNamedDirectMemory(&address, range.size, range.protection, GuestMapFixed,
				                                            static_cast<int64_t>(range.offset), 0, range.name);
			} else if (std::strcmp(range.type, "flexible") == 0) {
				result = Memory::KernelMapNamedFlexibleMemory(&address, range.size, range.protection, GuestMapFixed,
				                                              range.name);
			} else {
				m_result.skipped_ranges++;
				std::printf("CpReplay: %s range 0x%" PRIx64 " + 0x%" PRIx64 " (%s) is not restored\n", range.type,
				            range.start, range.size, range.name);
				continue;
			}
			if (result != 0 || reinterpret_cast<uint64_t>(address) != range.start) {
				return Fail(Format("mapping 0x%" PRIx64 " + 0x%" PRIx64 " failed (%" PRId64 ")", range.start,
				                   range.size, result));
			}
		}
		m_restored = true;
		return true;
	}

	bool RestoreMemory() {
		Reader in;
		if (!in.Open(m_options.directory + "/memory.zst")) {
			return Fail("cannot open memory.zst");
		}
		RecordHeader         header;
		std::vector<uint8_t> payload;
		while (in.Next(&header, &payload)) {
			if (header.kind != Record::Data) {
				continue;
			}
			uint64_t vaddr = 0;
			if (!Payload(payload, &vaddr)) {
				return Fail("a memory record is truncated");
			}
			const auto size = payload.size() - sizeof(vaddr);
			if (!Memory::TryWriteBacking(vaddr, payload.data() + sizeof(vaddr), size)) {
				return Fail(Format("memory 0x%" PRIx64 " + 0x%" PRIx64 " could not be restored", vaddr, size));
			}
			m_result.restored_bytes += size;
		}
		if (in.Failed()) {
			return Fail("memory.zst is unreadable");
		}
		// Registrations read the restored bytes (shader headers, video-out buffers).
		for (const auto& [address, data]: m_shaders) {
			ShaderMapUserData(address, data);
		}
		for (const auto& call: m_videoout) {
			if (!ReplayVideoOut(call)) {
				return false;
			}
		}
		for (const auto& [queue, bytes]: m_compute) {
			if (!m_gpu->LoadComputeRegisters(queue, bytes)) {
				return Fail(Format("compute queue 0x%" PRIx64 " registers do not fit this build", queue));
			}
		}
		return true;
	}

	bool ReplayVideoOut(const std::vector<uint8_t>& payload) {
		VideoOutRecord record;
		if (!Payload(payload, &record) || payload.size() != sizeof(record) + record.first_size + record.second_size) {
			return Fail("a video-out record is truncated");
		}
		const auto* first  = payload.data() + sizeof(record);
		const auto* second = first + record.first_size;
		const auto  arg    = [&](int i) { return static_cast<int>(record.args[i]); };
		int         result = 0;
		switch (record.call) {
			case VideoOutCall::Open: result = Libs::VideoOut::VideoOutOpen(arg(0), arg(1), arg(2), nullptr); break;
			case VideoOutCall::Close: result = Libs::VideoOut::VideoOutClose(arg(0)); break;
			case VideoOutCall::SetFlipRate: result = Libs::VideoOut::VideoOutSetFlipRate(arg(0), arg(1)); break;
			case VideoOutCall::RegisterBuffers2:
				result = Libs::VideoOut::VideoOutRegisterBuffers2(
				    arg(0), arg(1), arg(2), reinterpret_cast<const Libs::VideoOut::VideoOutBuffers*>(first), arg(3),
				    reinterpret_cast<const Libs::VideoOut::VideoOutBufferAttribute2*>(second), arg(4), nullptr);
				break;
			case VideoOutCall::SubmitChangeBufferAttribute2:
				result = Libs::VideoOut::VideoOutSubmitChangeBufferAttribute2(
				    arg(0), arg(1), reinterpret_cast<const Libs::VideoOut::VideoOutBufferAttribute2*>(first), nullptr);
				break;
			case VideoOutCall::UnregisterBuffers: result = Libs::VideoOut::VideoOutUnregisterBuffers(arg(0), arg(1)); break;
			case VideoOutCall::AdjustColor:
				result = Libs::VideoOut::VideoOutAdjustColor(arg(0),
				                                       reinterpret_cast<const Libs::VideoOut::VideoOutColorSettings*>(first));
				break;
		}
		if (result != record.result) {
			return Fail(Format("video-out call %" PRIu64 " returned %" PRId64 " instead of %" PRId64,
			                   static_cast<uint64_t>(record.call), static_cast<uint64_t>(static_cast<int64_t>(result)),
			                   record.result));
		}
		return true;
	}

	// Capture feed: a delta is written when the command processor has completed the submissions
	// it had completed in the game when the delta was taken, or earlier when a queue is suspended
	// on a WAIT_REG_MEM whose address the delta writes (in the game, that CPU write let it pass).
	// The command-processor writes the game made after the delta at `index` was taken.
	static std::vector<EmulatorWrite> LaterCpWrites(EventFrames& frames, size_t index) {
		std::vector<EmulatorWrite> writes;
		const auto                 end = std::min(frames.Count(), index + 1 + LaterIntervals);
		for (auto next = index + 1; next < end; next++) {
			const auto* bytes = frames.Take(next);
			if (bytes == nullptr) {
				break;
			}
			RecordCursor   cursor(*bytes);
			RecordHeader   header;
			const uint8_t* data = nullptr;
			while (cursor.Next(&header, &data)) {
				DeltaRecord delta;
				if (header.kind != Record::Delta || header.size < sizeof(delta)) {
					continue;
				}
				std::memcpy(&delta, data, sizeof(delta));
				const auto count = std::min<uint64_t>(delta.emulator_writes,
				                                      (header.size - sizeof(delta)) / sizeof(EmulatorWrite));
				const auto first = writes.size();
				writes.resize(first + count);
				std::memcpy(writes.data() + first, data + sizeof(delta), count * sizeof(EmulatorWrite));
				break;
			}
		}
		return writes;
	}

	// Writes a delta's data run through the guest view, as the game's own writes reach the
	// renderer. Bytes the replay's command processor already wrote as the game's did only after
	// the delta (a label it completed sooner than the game) keep the command processor's value.
	void WriteRun(std::span<const uint8_t> run, const std::vector<EmulatorWrite>& later) {
		uint64_t vaddr = 0;
		std::memcpy(&vaddr, run.data(), sizeof(vaddr));
		const auto* bytes = run.data() + sizeof(vaddr);
		const auto  end   = vaddr + run.size() - sizeof(vaddr);
		m_kept.clear();
		for (const auto& write: later) {
			if (write.address < end && write.address + write.size > vaddr &&
			    XXH3_64bits(reinterpret_cast<const void*>(write.address), write.size) == write.hash) {
				m_kept.emplace_back(std::max(vaddr, write.address), std::min(end, write.address + write.size));
			}
		}
		std::sort(m_kept.begin(), m_kept.end());
		auto at = vaddr;
		for (const auto& [kept_begin, kept_end]: m_kept) {
			if (kept_begin > at) {
				std::memcpy(reinterpret_cast<void*>(at), bytes + (at - vaddr), kept_begin - at);
			}
			if (kept_end > at) {
				m_result.kept_cp_bytes += kept_end - std::max(at, kept_begin);
				at = kept_end;
			}
		}
		if (end > at) {
			std::memcpy(reinterpret_cast<void*>(at), bytes + (at - vaddr), end - at);
		}
		m_result.delta_bytes += end - vaddr;
	}

	bool AwaitDelta(const DeltaRecord& delta, const std::vector<std::span<const uint8_t>>& runs, uint64_t base) {
		const auto writes = [&](uint64_t address) {
			return std::any_of(runs.begin(), runs.end(), [&](std::span<const uint8_t> run) {
				uint64_t vaddr = 0;
				std::memcpy(&vaddr, run.data(), sizeof(vaddr));
				return address >= vaddr && address - vaddr < run.size() - sizeof(vaddr);
			});
		};
		auto completed = m_gpu->CompletedSubmissions();
		auto progress  = NowNs();
		while (completed - base < delta.completed) {
			const auto waits = m_gpu->GuestWaits();
			if (std::any_of(waits.begin(), waits.end(), writes)) {
				m_result.wait_releases++;
				return true;
			}
			std::this_thread::yield();
			const auto now = m_gpu->CompletedSubmissions();
			if (now != completed) {
				completed = now;
				progress  = NowNs();
			} else if (NowNs() - progress > StallNs) {
				char text[200];
				std::snprintf(text, sizeof(text),
				              "the feed stalled before delta %" PRIu64 ": %" PRIu64 " of %" PRIu64
				              " submissions completed, %zu queues waiting, first on 0x%" PRIx64,
				              m_result.deltas, completed - base, delta.completed, waits.size(),
				              waits.empty() ? uint64_t {0} : waits.front());
				return Fail(text);
			}
		}
		return true;
	}

	bool FeedEvents() {
		m_gpu->TrackGuestWaits();
		EventFrames frames;
		if (!frames.Open(m_options.directory, DecodeThreads, FramesAhead)) {
			return Fail("cannot open events.zst and events.idx");
		}
		const auto base      = m_gpu->CompletedSubmissions();
		Table      table;
		bool       in_ranges = false;
		for (size_t index = 0; index < frames.Count(); index++) {
			const auto* bytes = frames.Take(index);
			if (bytes == nullptr) {
				return Fail(Format("events.zst frame %" PRIu64 " is unreadable", index));
			}
			RecordCursor   cursor(*bytes);
			RecordHeader   header;
			const uint8_t* data = nullptr;
			const auto     next = [&](Record kind, std::span<const uint8_t>* payload) {
				if (!cursor.Next(&header, &data) || header.kind != kind) {
					return false;
				}
				*payload = {data, header.size};
				return true;
			};
			while (cursor.Next(&header, &data)) {
				const std::span<const uint8_t> payload {data, header.size};
				switch (header.kind) {
					case Record::Delta: {
						DeltaRecord delta;
						if (!Payload(payload, &delta)) {
							return Fail("a delta record is truncated");
						}
						// The delta's Data records follow it, then its Touch record.
						std::vector<std::span<const uint8_t>> runs(delta.runs);
						for (auto& run: runs) {
							if (!next(Record::Data, &run) || run.size() < sizeof(uint64_t)) {
								return Fail("a delta's data records are missing");
							}
						}
						std::span<const uint8_t> touches;
						if (delta.touches != 0 &&
						    (!next(Record::Touch, &touches) || touches.size() != uint64_t {delta.touches} * 8u)) {
							return Fail("a delta's touch record is missing");
						}
						if (m_options.feed == Feed::Capture && !AwaitDelta(delta, runs, base)) {
							return false;
						}
						const auto later = LaterCpWrites(frames, index);
						for (const auto& run: runs) {
							WriteRun(run, later);
						}
						for (size_t at = 0; at < touches.size(); at += sizeof(uint64_t)) {
							uint64_t address = 0;
							std::memcpy(&address, touches.data() + at, sizeof(address));
							// The game rewrote these bytes with what they held: the same write.
							auto* byte = reinterpret_cast<volatile uint8_t*>(address);
							*byte      = *byte;
						}
						m_result.touches += delta.touches;
						m_result.deltas++;
						m_gpu->NotifyProgress();
						break;
					}
					case Record::Data: {
						// A new view's bytes (after a Ranges table), like the snapshot's.
						uint64_t vaddr = 0;
						if (!Payload(payload, &vaddr) ||
						    !Memory::TryWriteBacking(vaddr, payload.data() + sizeof(vaddr), payload.size() - sizeof(vaddr))) {
							return Fail("a new view's data cannot be written");
						}
						break;
					}
					case Record::Submit: {
						SubmitRecord submit;
						if (!Payload(payload, &submit)) {
							return Fail("a submit record is truncated");
						}
						Gen5Driver::Packet packet {};
						packet.addr   = reinterpret_cast<uint32_t*>(submit.address);
						packet.dw_num = submit.dwords;
						if (submit.queue == 0) {
							(void)Gen5Driver::AgcDriverSubmitDcb(&packet);
						} else {
							(void)Gen5Driver::AgcDriverSubmitAcb(submit.queue, &packet);
						}
						m_result.submissions++;
						break;
					}
					case Record::Done:
						if (m_options.on_frame) {
							m_options.on_frame(m_result.frames);
						}
						(void)Gen5::AgcSuspendPoint();
						m_result.frames++;
						break;
					case Record::Ranges:
						table     = {};
						in_ranges = true;
						break;
					case Record::Range: {
						RangeRecord range;
						if (in_ranges && Payload(payload, &range)) {
							table.ranges.push_back(range);
						}
						break;
					}
					case Record::Allocation: {
						AllocationRecord allocation;
						if (in_ranges && Payload(payload, &allocation)) {
							table.allocations.push_back(allocation);
						}
						break;
					}
					case Record::RangesEnd:
						in_ranges = false;
						if (!ApplyTable(table)) {
							return false;
						}
						break;
					case Record::End: return true;
					default: break;
				}
			}
			if (cursor.Truncated()) {
				return Fail(Format("events.zst frame %" PRIu64 " ends inside a record", index));
			}
			frames.Release(index);
		}
		return Fail("events.zst ends without an End record");
	}

	ReplayOptions                                          m_options;
	std::vector<std::pair<uint64_t, uint64_t>>             m_kept;
	ReplayResult                                           m_result;
	GuestGpu*                                              m_gpu      = nullptr;
	bool                                                   m_restored = false;
	std::vector<std::pair<uint64_t, ShaderMappedData>>     m_shaders;
	std::vector<std::vector<uint8_t>>                      m_videoout;
	std::vector<std::pair<uint32_t, std::vector<uint8_t>>> m_compute;
};

} // namespace

ReplayResult Replay(const ReplayOptions& options) {
	Replayer replayer(options);
	return replayer.Run();
}

} // namespace Libs::Graphics::CpCapture
