#include "graphics/guest_gpu/capture/cpCapture.h"

#include "graphics/guest_gpu/capture/frameMeter.h"
#include "graphics/guest_gpu/capture/pageHashes.h"
#include "graphics/guest_gpu/capture/writtenPages.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"

#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
extern char** environ; // NOLINT: POSIX
#endif

namespace Libs::Graphics::CpCapture {

namespace {

namespace Memory = LibKernel::Memory;

constexpr uint64_t DataChunk     = 16ull << 20u;
constexpr int      StateLevel    = 3;
constexpr int      MemoryLevel   = 1;
constexpr int      EventLevel    = 1;
constexpr size_t   FramesKept    = 600;
constexpr uint32_t PhaseCapture  = 1;
constexpr uint32_t PhaseAfter    = 2;
const char* const  PhaseNames[3] = {"before", "capture", "after"};

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

void CopyString(char* destination, size_t size, const char* source) {
	std::snprintf(destination, size, "%s", source != nullptr ? source : "");
}

// The range table, the direct-memory allocations and the backing views, as records.
void PutTable(Writer& out) {
	for (const auto& range: Memory::VirtualRangeTable()) {
		RangeRecord record;
		record.start       = range.start;
		record.size        = range.size;
		record.offset      = range.offset;
		record.protection  = range.protection;
		record.memory_type = range.memory_type;
		CopyString(record.type, sizeof(record.type), range.type);
		CopyString(record.name, sizeof(record.name), range.name);
		out.Put(Record::Range, &record, sizeof(record));
	}
	for (const auto& allocation: Memory::DirectAllocations()) {
		AllocationRecord record;
		record.start       = allocation.start;
		record.size        = allocation.size;
		record.memory_type = allocation.memory_type;
		out.Put(Record::Allocation, &record, sizeof(record));
	}
	for (const auto& view: Memory::BackingViews()) {
		const ViewRecord record {view.vaddr, view.size, view.backing_offset};
		out.Put(Record::View, &record, sizeof(record));
	}
}

struct DataSink {
	Writer*     out    = nullptr;
	uint64_t    bytes  = 0;
	PageHashes* hashes = nullptr;
};

void PutData(Writer& out, uint64_t vaddr, const uint8_t* bytes, uint64_t size) {
	for (uint64_t done = 0; done < size; done += DataChunk) {
		const auto part    = std::min(DataChunk, size - done);
		const auto address = vaddr + done;
		out.Put(Record::Data, &address, sizeof(address), bytes + done, part);
	}
}

void PutViewData(void* context, uint64_t vaddr, const uint8_t* bytes, uint64_t size) {
	auto* sink = static_cast<DataSink*>(context);
	PutData(*sink->out, vaddr, bytes, size);
	sink->bytes += size;
	// Data extents are page aligned (SEEK_DATA/SEEK_HOLE).
	for (uint64_t at = 0; at + HashPage <= size; at += HashPage) {
		sink->hashes->Record(vaddr + at, bytes + at);
	}
}

class Capture {
public:
	Capture(std::string directory, uint32_t frames)
	    : m_directory(std::move(directory)), m_frame_limit(frames) {
		if (CpGaps::Enabled()) {
			m_meter = std::make_unique<FrameMeter>(FramesKept);
		}
		std::printf("CpCapture: armed, %u frames into %s once %s/start exists%s\n", m_frame_limit,
		            m_directory.c_str(), m_directory.c_str(),
		            m_meter != nullptr ? "" : " (KYTY_CP_GAP_STATS is off: no frames.csv)");
		std::fflush(stdout);
	}

	[[gnu::noinline]] void NoteVideoOut(VideoOutCall call, int32_t result, std::span<const int64_t> args,
	                                    const void* first, uint32_t first_size, const void* second,
	                                    uint32_t second_size) {
		VideoOutRecord record;
		record.call   = call;
		record.result = result;
		std::copy_n(args.begin(), std::min<size_t>(args.size(), 5), record.args);
		record.first_size  = first_size;
		record.second_size = second_size;
		std::scoped_lock lock(m_journal_mutex);
		const auto       at = m_journal.size();
		m_journal.resize(at + sizeof(record) + first_size + second_size);
		std::memcpy(m_journal.data() + at, &record, sizeof(record));
		if (first_size != 0) {
			std::memcpy(m_journal.data() + at + sizeof(record), first, first_size);
		}
		if (second_size != 0) {
			std::memcpy(m_journal.data() + at + sizeof(record) + first_size, second, second_size);
		}
		m_journal_sizes.push_back(sizeof(record) + first_size + second_size);
	}

	// Taken by every submitter while armed or running.
	std::mutex& Lock() { return m_mutex; }
	[[nodiscard]] bool Active() const noexcept { return m_active.load(std::memory_order_acquire); }

	// m_mutex held.
	[[gnu::noinline]] void Submit(GuestGpu& gpu, uint32_t queue, std::span<const uint32_t> commands) {
		if (!Active()) {
			return;
		}
		Delta(gpu);
		const SubmitRecord record {reinterpret_cast<uint64_t>(commands.data()),
		                           static_cast<uint32_t>(commands.size()), queue};
		if (!InViews(record.address, uint64_t {record.dwords} * 4u)) {
			Fail("a submission's commands lie outside the captured memory");
			return;
		}
		m_events.Put(Record::Submit, &record, sizeof(record));
		m_events.EndFrame();
		m_frame_offsets.push_back(m_events.FileBytes());
		m_submissions++;
		m_submitted_since_start.store(true, std::memory_order_release);
	}

	[[gnu::noinline]] void Done(GuestGpu& gpu) {
		std::unique_lock lock(m_mutex);
		if (Finished()) {
			return;
		}
		if (!Active()) {
			std::error_code error;
			if (std::filesystem::exists(m_directory + "/start", error)) {
				Start(gpu);
			}
			return;
		}
		m_events.Put(Record::Done, nullptr, 0);
		if (++m_frames == m_frame_limit) {
			Finish("ok");
		}
	}

	[[gnu::noinline]] void CpuFlip() {
		if (Active()) {
			std::scoped_lock lock(m_mutex);
			Fail("a CPU flip (sceVideoOutSubmitFlip) is not captured");
		}
	}

	[[gnu::noinline]] void NoteEmulatorWrite(uint64_t address, uint64_t size) {
		if (!m_submitted_since_start.load(std::memory_order_acquire)) {
			return; // nothing replayed would write it again
		}
		const EmulatorWrite write {address, size, XXH3_64bits(reinterpret_cast<const void*>(address), size)};
		std::scoped_lock lock(m_writes_mutex);
		m_writes.push_back(write);
	}

private:
	void Start(GuestGpu& gpu) {
		const auto start_ns = NowNs();
		std::error_code error;
		std::filesystem::remove(m_directory + "/start", error);
		if (const auto* uffd = std::getenv("KYTY_UFFD_WP"); uffd != nullptr && std::strcmp(uffd, "1") == 0) {
			Fail("KYTY_UFFD_WP=1 owns the guest views' write-protection");
			return;
		}
		// Every submission before this point has been consumed and its labels written.
		gpu.WaitUntilIdle();
		for (int i = 0; i < 5000 && gpu.HasDeferredLabels(); i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (gpu.HasDeferredLabels()) {
			Fail("end-of-pipe labels still pending after 5 s at the capture start");
			return;
		}
		std::string reason;
		if (!m_pages.Open(&reason)) {
			Fail("write tracking: " + reason);
			return;
		}
		// Watch first: bytes written while the state is copied are also in the first delta.
		m_views = Memory::BackingViews();
		for (const auto& view: m_views) {
			if (!m_pages.Watch(view.vaddr, view.size, &reason)) {
				Fail("write tracking: " + reason);
				return;
			}
		}
		m_generation = Memory::VirtualRangesGeneration();
		const auto watched_ns = NowNs();

		Writer state;
		if (!state.Open(m_directory + "/state.zst", StateLevel)) {
			Fail("cannot write state.zst");
			return;
		}
		state.Put(Record::Version, &FormatVersion, sizeof(FormatVersion));
		PutTable(state);
		ShaderVisit visit {&state, this};
		ShaderForEachMapped(&Capture::PutShader, &visit);
		if (!visit.error.empty()) {
			Fail(visit.error);
			return;
		}
		for (const auto& range: m_foreign) {
			state.Put(Record::Foreign, &range, sizeof(range));
		}
		{
			std::scoped_lock lock(m_journal_mutex);
			size_t at = 0;
			for (const auto size: m_journal_sizes) {
				state.Put(Record::VideoOutCall, m_journal.data() + at, size);
				at += size;
			}
			m_videoout_calls = m_journal_sizes.size();
		}
		for (const auto& [queue, bytes]: gpu.SaveComputeRegisters()) {
			state.Put(Record::ComputeState, &queue, sizeof(queue), bytes.data(), bytes.size());
			m_compute_queues++;
		}
		state.Put(Record::End, nullptr, 0);
		if (!state.Close()) {
			Fail("writing state.zst failed");
			return;
		}

		Writer   memory;
		DataSink sink {&memory, 0, &m_page_hashes};
		if (!memory.Open(m_directory + "/memory.zst", MemoryLevel)) {
			Fail("cannot write memory.zst");
			return;
		}
		for (const auto& view: m_views) {
			(void)Memory::VisitBackingData({view.vaddr, view.size, view.backing_offset}, &PutViewData, &sink);
		}
		for (const auto& [start, size]: m_foreign_data) {
			PutData(memory, start, reinterpret_cast<const uint8_t*>(start), size);
			sink.bytes += size;
		}
		memory.Put(Record::End, nullptr, 0);
		if (!memory.Close()) {
			Fail("writing memory.zst failed");
			return;
		}
		m_memory_raw  = sink.bytes;
		m_memory_file = memory.FileBytes();

		if (!m_events.Open(m_directory + "/events.zst", EventLevel)) {
			Fail("cannot write events.zst");
			return;
		}
		m_frame_offsets.assign(1, 0);
		WriteEnvironment();
		m_completed_base = gpu.CompletedSubmissions();
		m_start_ns       = NowNs();
		m_snapshot_ms    = static_cast<double>(m_start_ns - start_ns) * 1e-6;
		m_watch_ms       = static_cast<double>(watched_ns - start_ns) * 1e-6;
		if (m_meter != nullptr) {
			m_meter->SetPhase(PhaseCapture);
		}
		m_active.store(true, std::memory_order_release);
		std::printf("CpCapture: started, %zu views, %.1f MiB of memory (%.1f MiB written) in %.0f ms\n",
		            m_views.size(), static_cast<double>(m_memory_raw) / 1048576.0,
		            static_cast<double>(m_memory_file) / 1048576.0, m_snapshot_ms);
		std::fflush(stdout);
	}

	struct ShaderVisit {
		Writer*     out     = nullptr;
		Capture*    capture = nullptr;
		std::string error;
		uint64_t    count = 0;
	};

	static void PutShader(void* context, uint64_t addr, const ShaderMappedData& data) {
		auto* visit = static_cast<ShaderVisit*>(context);
		ShaderRecord record;
		record.address             = addr;
		record.user_data           = reinterpret_cast<uint64_t>(data.user_data);
		record.input_semantics     = reinterpret_cast<uint64_t>(data.input_semantics);
		record.type                = static_cast<uint32_t>(data.type);
		record.num_input_semantics = data.num_input_semantics;
		record.code_size_bytes     = data.code_size_bytes;
		record.scratch_size_dwords = data.scratch_size_dwords;
		const bool inside = visit->capture->InViews(addr, std::max<uint32_t>(data.code_size_bytes, 1)) &&
		                    (record.user_data == 0 || visit->capture->InViews(record.user_data, 1)) &&
		                    (record.input_semantics == 0 || visit->capture->InViews(record.input_semantics, 1));
		if (!inside) {
			// Shaders the game's executable or a system library embeds: their host mappings are captured.
			for (const auto address: {addr, record.user_data, record.input_semantics}) {
				if (address != 0 && !visit->capture->InViews(address, 1) && !visit->capture->AddForeign(address) &&
				    visit->error.empty()) {
					char text[128];
					std::snprintf(text, sizeof(text), "shader 0x%" PRIx64 ": 0x%" PRIx64 " is not readable memory",
					              addr, address);
					visit->error = text;
				}
			}
		}
		visit->out->Put(Record::Shader, &record, sizeof(record));
		visit->count++;
		visit->capture->m_shaders++;
	}

	[[nodiscard]] bool InViews(uint64_t address, uint64_t size) const {
		return std::any_of(m_views.begin(), m_views.end(), [&](const Memory::BackingView& view) {
			       return address >= view.vaddr && address - view.vaddr + size <= view.size;
		       }) ||
		       std::any_of(m_foreign.begin(), m_foreign.end(), [&](const ForeignRecord& range) {
			       return address >= range.start && address - range.start + size <= range.size;
		       });
	}

	// The readable host mapping (/proc/self/maps) holding `address`, widened to the guest's 16 KiB
	// pages, as a foreign range. False when no readable mapping holds it.
	bool AddForeign(uint64_t address) {
		auto* maps = std::fopen("/proc/self/maps", "r");
		if (maps == nullptr) {
			return false;
		}
		char line[512];
		bool found = false;
		while (std::fgets(line, sizeof(line), maps) != nullptr) {
			unsigned long long start = 0;
			unsigned long long end   = 0;
			char               perms[8] {};
			if (std::sscanf(line, "%llx-%llx %7s", &start, &end, perms) != 3 || address < start || address >= end) {
				continue;
			}
			found = perms[0] == 'r';
			if (found) {
				constexpr uint64_t Page = 0x4000;
				ForeignRecord range;
				range.start = start & ~(Page - 1);
				range.size  = ((end + Page - 1) & ~(Page - 1)) - range.start;
				// Merged with any range it touches: the replay maps whole guest pages once.
				for (auto it = m_foreign.begin(); it != m_foreign.end();) {
					if (it->start <= range.start + range.size && range.start <= it->start + it->size) {
						const auto merged_end = std::max(it->start + it->size, range.start + range.size);
						range.start           = std::min(it->start, range.start);
						range.size            = merged_end - range.start;
						it                    = m_foreign.erase(it);
					} else {
						++it;
					}
				}
				m_foreign.push_back(range);
				m_foreign_data.emplace_back(start, end - start);
			}
			break;
		}
		std::fclose(maps);
		return found;
	}

	void WriteEnvironment() {
		auto* out = std::fopen((m_directory + "/env.txt").c_str(), "w");
		if (out == nullptr) {
			return;
		}
#if defined(__linux__)
		for (char** entry = environ; *entry != nullptr; entry++) {
			if (std::strncmp(*entry, "KYTY_", 5) == 0 || std::strncmp(*entry, "ASTROHYBRID_", 12) == 0) {
				std::fprintf(out, "%s\n", *entry);
			}
		}
#endif
		std::fclose(out);
	}

	// The table changed (a map or unmap): the whole new table, and the new views' bytes.
	void RangesChanged() {
		auto views = Memory::BackingViews();
		m_events.Put(Record::Ranges, nullptr, 0);
		PutTable(m_events);
		m_events.Put(Record::RangesEnd, nullptr, 0);
		std::string reason;
		for (const auto& view: views) {
			const bool known = std::any_of(m_views.begin(), m_views.end(), [&](const Memory::BackingView& old) {
				return old.vaddr == view.vaddr && old.size == view.size && old.backing_offset == view.backing_offset;
			});
			if (known) {
				continue;
			}
			if (!m_pages.Watch(view.vaddr, view.size, &reason)) {
				Fail("write tracking of a new view: " + reason);
				return;
			}
			DataSink sink {&m_events, 0, &m_page_hashes};
			(void)Memory::VisitBackingData(view, &PutViewData, &sink);
			m_delta_bytes += sink.bytes;
		}
		m_views      = std::move(views);
		m_generation = Memory::VirtualRangesGeneration();
		m_range_changes++;
	}

	// The guest bytes written since the previous submission (m_mutex held).
	void Delta(GuestGpu& gpu) {
		const auto begin_ns = NowNs();
		if (Memory::VirtualRangesGeneration() != m_generation) {
			RangesChanged();
			if (!Active()) {
				return;
			}
		}
		m_runs.clear();
		for (const auto& view: m_views) {
			if (!m_pages.Scan(view.vaddr, view.size, &m_runs)) {
				Fail("PAGEMAP_SCAN failed (a view was mapped again)");
				return;
			}
		}
		std::vector<EmulatorWrite> writes;
		{
			std::scoped_lock lock(m_writes_mutex);
			writes.swap(m_writes);
		}
		// The command processor's own writes of this and the previous interval that still hold its
		// bytes are its to write again in the replay.
		m_exclusions.clear();
		for (const auto* list: {&m_previous_writes, &writes}) {
			for (const auto& write: *list) {
				m_scratch.resize(write.size);
				if (Memory::TryReadSparseBacking(write.address, m_scratch.data(), write.size) &&
				    XXH3_64bits(m_scratch.data(), write.size) == write.hash) {
					m_exclusions.emplace_back(write.address, write.address + write.size);
				}
			}
		}
		std::sort(m_exclusions.begin(), m_exclusions.end());
		m_pieces.clear();
		for (const auto& [run_start, run_size]: m_runs) {
			auto       at  = run_start;
			const auto end = run_start + run_size;
			for (const auto& [ex_start, ex_end]: m_exclusions) {
				if (ex_end <= at || ex_start >= end) {
					continue;
				}
				if (ex_start > at) {
					m_pieces.emplace_back(at, ex_start - at);
				}
				at = std::max(at, ex_end);
			}
			if (at < end) {
				m_pieces.emplace_back(at, end - at);
			}
		}
		// Pages that still hold what the capture last recorded were rewritten, not changed: only
		// their addresses go out (Touch).
		m_page_hashes.Split(
		    m_pieces, [](uint64_t page, uint8_t* out) { (void)Memory::TryReadSparseBacking(page, out, HashPage); },
		    &m_data, &m_touches);
		DeltaRecord record;
		record.completed       = gpu.CompletedSubmissions() - m_completed_base;
		record.emulator_writes = static_cast<uint32_t>(writes.size());
		uint32_t runs          = 0;
		for (const auto& [address, size]: m_data) {
			runs += static_cast<uint32_t>((size + DataChunk - 1) / DataChunk);
		}
		record.runs    = runs;
		record.touches = static_cast<uint32_t>(m_touches.size());
		m_events.Put(Record::Delta, &record, sizeof(record), writes.data(), writes.size() * sizeof(EmulatorWrite));
		for (const auto& [address, size]: m_data) {
			for (uint64_t done = 0; done < size; done += DataChunk) {
				const auto part = std::min(DataChunk, size - done);
				m_scratch.resize(part);
				(void)Memory::TryReadSparseBacking(address + done, m_scratch.data(), part);
				PutData(m_events, address + done, m_scratch.data(), part);
				m_delta_bytes += part;
			}
		}
		if (!m_touches.empty()) {
			m_events.Put(Record::Touch, m_touches.data(), m_touches.size() * sizeof(uint64_t));
			m_touched_pages += m_touches.size();
		}
		m_previous_writes = std::move(writes);
		m_deltas++;
		m_delta_ns += NowNs() - begin_ns;
	}

	bool WriteFrameIndex() {
		auto* out = std::fopen((m_directory + "/events.idx").c_str(), "wb");
		if (out == nullptr) {
			return false;
		}
		const bool written = std::fwrite(m_frame_offsets.data(), sizeof(uint64_t), m_frame_offsets.size(), out) ==
		                     m_frame_offsets.size();
		return std::fclose(out) == 0 && written;
	}

	void Fail(const std::string& reason) {
		std::printf("CpCapture: failed: %s\n", reason.c_str());
		std::fflush(stdout);
		Finish("failed: " + reason);
	}

	void Finish(const std::string& outcome) {
		const bool was_active = Active();
		m_active.store(false, std::memory_order_release);
		m_submitted_since_start.store(false, std::memory_order_release);
		m_finished.store(true, std::memory_order_release);
		if (was_active) {
			m_events.Put(Record::End, nullptr, 0);
			if (!m_events.Close() && outcome == "ok") {
				Finish("failed: writing events.zst failed");
				return;
			}
			if (!WriteFrameIndex() && outcome == "ok") {
				Finish("failed: writing events.idx failed");
				return;
			}
		}
		for (const auto& view: m_views) {
			m_pages.Unwatch(view.vaddr, view.size);
		}
		const auto seconds = m_start_ns != 0 ? static_cast<double>(NowNs() - m_start_ns) * 1e-9 : 0.0;
		char       summary[640];
		std::snprintf(summary, sizeof(summary),
		              "%s: %u frames, %" PRIu64 " submissions, %" PRIu64 " deltas (%.1f MiB changed, %" PRIu64
		              " pages rewritten unchanged, %.1f ms/delta), "
		              "events %.1f MiB on disk, memory %.1f MiB (%.1f MiB on disk), %" PRIu64
		              " shaders (%zu foreign ranges), %zu video-out calls, %u compute queues, %" PRIu64
		              " range changes, snapshot %.0f ms (watch %.0f ms), window %.1f s",
		              outcome.c_str(), m_frames, m_submissions, m_deltas,
		              static_cast<double>(m_delta_bytes) / 1048576.0, m_touched_pages,
		              m_deltas != 0 ? static_cast<double>(m_delta_ns) * 1e-6 / static_cast<double>(m_deltas) : 0.0,
		              static_cast<double>(m_events.FileBytes()) / 1048576.0,
		              static_cast<double>(m_memory_raw) / 1048576.0,
		              static_cast<double>(m_memory_file) / 1048576.0, m_shaders, m_foreign.size(), m_videoout_calls,
		              m_compute_queues, m_range_changes, m_snapshot_ms, m_watch_ms, seconds);
		std::printf("CpCapture: %s\n", summary);
		std::fflush(stdout);
		if (auto* json = std::fopen((m_directory + "/capture.json").c_str(), "w"); json != nullptr) {
			std::fprintf(json,
			             "{\n  \"format\": %u,\n  \"outcome\": \"%s\",\n  \"frames\": %u,\n  \"submissions\": %" PRIu64
			             ",\n  \"deltas\": %" PRIu64 ",\n  \"delta_bytes\": %" PRIu64 ",\n  \"touched_pages\": %" PRIu64
			             ",\n  \"events_file_bytes\": %" PRIu64
			             ",\n  \"memory_bytes\": %" PRIu64 ",\n  \"memory_file_bytes\": %" PRIu64 ",\n  \"shaders\": %" PRIu64
			             ",\n  \"videoout_calls\": %zu,\n  \"compute_queues\": %u,\n  \"range_changes\": %" PRIu64
			             ",\n  \"snapshot_ms\": %.1f,\n  \"delta_ms_mean\": %.3f,\n  \"window_s\": %.2f\n}\n",
			             FormatVersion, outcome.c_str(), m_frames, m_submissions, m_deltas, m_delta_bytes,
			             m_touched_pages, m_events.FileBytes(), m_memory_raw, m_memory_file, m_shaders, m_videoout_calls,
			             m_compute_queues, m_range_changes, m_snapshot_ms,
			             m_deltas != 0 ? static_cast<double>(m_delta_ns) * 1e-6 / static_cast<double>(m_deltas) : 0.0,
			             seconds);
			std::fclose(json);
		}
		if (m_meter != nullptr) {
			m_meter->SetPhase(PhaseAfter);
			// The CP still has the window's last frames queued: frames.csv is written at the next
			// boundaries (WriteFramesLater).
			m_frames_due = true;
		}
		if (auto* done = std::fopen((m_directory + "/done").c_str(), "w"); done != nullptr) {
			std::fprintf(done, "%s\n", summary);
			std::fclose(done);
		}
	}

public:
	// Called at frame boundaries after the end: writes frames.csv once the CP has run a few frames
	// past the window.
	[[gnu::noinline]] void WriteFramesLater() {
		if (!m_frames_due || m_meter == nullptr) {
			return;
		}
		const auto frames = m_meter->Frames();
		const auto after  = std::count_if(frames.begin(), frames.end(),
		                                  [](const FrameRecord& f) { return f.phase == PhaseAfter; });
		if (after < 4) {
			return;
		}
		m_frames_due = false;
		(void)FrameMeter::WriteCsv(m_directory + "/frames.csv", frames, PhaseNames, 3);
		std::printf("CpCapture: frames.csv written (%zu frames, instructions %s)\n", frames.size(),
		            m_meter->CountsInstructions() ? "counted" : "not counted");
		std::fflush(stdout);
	}

	[[nodiscard]] bool Finished() const noexcept { return m_finished.load(std::memory_order_acquire); }

private:
	std::string      m_directory;
	uint32_t         m_frame_limit = 0;
	std::mutex       m_mutex;
	std::atomic_bool m_active {false};
	std::atomic_bool m_submitted_since_start {false};
	std::atomic_bool m_finished {false};
	bool             m_frames_due = false;

	std::mutex             m_journal_mutex;
	std::vector<uint8_t>   m_journal;
	std::vector<size_t>    m_journal_sizes;

	std::mutex                 m_writes_mutex;
	std::vector<EmulatorWrite> m_writes;
	std::vector<EmulatorWrite> m_previous_writes;

	std::vector<ForeignRecord>                   m_foreign;      // guest pages to map in the replay
	std::vector<std::pair<uint64_t, uint64_t>>   m_foreign_data; // the host mappings' bytes
	WrittenPages                                 m_pages;
	std::vector<Memory::BackingView>             m_views;
	uint64_t                                     m_generation = 0;
	Writer                                       m_events;
	std::vector<std::pair<uint64_t, uint64_t>>   m_runs;
	std::vector<std::pair<uint64_t, uint64_t>>   m_exclusions;
	std::vector<std::pair<uint64_t, uint64_t>>   m_pieces;
	std::vector<uint8_t>                         m_scratch;
	std::vector<std::pair<uint64_t, uint64_t>>   m_data;
	std::vector<uint64_t>                        m_touches;
	PageHashes                                   m_page_hashes;
	std::vector<uint64_t>                        m_frame_offsets;
	uint64_t                                     m_touched_pages = 0;
	std::unique_ptr<FrameMeter>                  m_meter;

	uint64_t m_completed_base = 0;
	uint64_t m_start_ns       = 0;
	uint32_t m_frames         = 0;
	uint64_t m_submissions    = 0;
	uint64_t m_deltas         = 0;
	uint64_t m_delta_bytes    = 0;
	uint64_t m_delta_ns       = 0;
	uint64_t m_memory_raw     = 0;
	uint64_t m_memory_file    = 0;
	uint64_t m_shaders        = 0;
	size_t   m_videoout_calls = 0;
	uint32_t m_compute_queues = 0;
	uint64_t m_range_changes  = 0;
	double   m_snapshot_ms    = 0;
	double   m_watch_ms       = 0;
};

class Instance {
public:
	Instance() {
		const auto* directory = std::getenv("KYTY_CP_CAPTURE");
		if (directory == nullptr || directory[0] == '\0') {
			return;
		}
		const auto* frames = std::getenv("KYTY_CP_CAPTURE_FRAMES");
		const auto  count  = frames != nullptr ? std::strtoul(frames, nullptr, 10) : 30ul;
		std::error_code error;
		std::filesystem::create_directories(directory, error);
		m_capture = std::make_unique<Capture>(directory, static_cast<uint32_t>(std::max(1ul, count)));
	}
	[[nodiscard]] Capture* Get() const noexcept { return m_capture.get(); }

private:
	std::unique_ptr<Capture> m_capture;
};

// KYTY_CP_CAPTURE is read once, when the module loads.
const Instance g_instance;

// With no capture configured, each hook below is a load and a branch (Capture calls stay out of line).
Capture* TheCapture() {
	return g_instance.Get();
}

} // namespace

bool Configured() noexcept {
	return TheCapture() != nullptr;
}

void NoteVideoOutCall(VideoOutCall call, int32_t result, std::span<const int64_t> args, const void* first,
                      uint32_t first_size, const void* second, uint32_t second_size) {
	if (auto* capture = TheCapture(); capture != nullptr) {
		capture->NoteVideoOut(call, result, args, first, first_size, second, second_size);
	}
}

SubmitScope::SubmitScope(GuestGpu& gpu, uint32_t queue, std::span<const uint32_t> commands) {
	auto* capture = TheCapture();
	if (capture == nullptr || capture->Finished()) {
		return;
	}
	capture->Lock().lock();
	m_locked = true;
	capture->Submit(gpu, queue, commands);
}

SubmitScope::~SubmitScope() {
	if (m_locked) {
		TheCapture()->Lock().unlock();
	}
}

void BeforeDone(GuestGpu& gpu) {
	if (auto* capture = TheCapture(); capture != nullptr) {
		if (capture->Finished()) {
			capture->WriteFramesLater();
			return;
		}
		capture->Done(gpu);
	}
}

void BeforeFlipPreparation() {
	if (auto* capture = TheCapture(); capture != nullptr) {
		capture->CpuFlip();
	}
}

void NoteEmulatorWrite(uint64_t address, uint64_t size) noexcept {
	auto* capture = TheCapture();
	if (capture != nullptr && capture->Active() && address != 0 && size != 0) {
		capture->NoteEmulatorWrite(address, size);
	}
}

} // namespace Libs::Graphics::CpCapture
