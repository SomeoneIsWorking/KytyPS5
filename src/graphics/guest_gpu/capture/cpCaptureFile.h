#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPCAPTUREFILE_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPCAPTUREFILE_H_

// The files of a command-processor capture (cpCapture.h writes them, cpReplay.h reads them):
//   state.zst   the renderer's state at the capture start, one record per item;
//   memory.zst  the guest memory at the capture start, one Data record per extent holding data;
//   events.zst  what reached the command processor afterwards, in order: one zstd frame per
//               submission (the records up to and including its Submit), so frames decode apart;
//   events.idx  the file offset of each events.zst frame (uint64 each);
//   env.txt     the process's KYTY_ and ASTROHYBRID_ variables (NAME=VALUE per line);
//   frames.csv  the game's command-processor frames around the capture (frameMeter.h);
//   capture.json a summary for people and tools.
// Every .zst file is a zstd stream of records: a RecordHeader, then `size` payload bytes.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace Libs::Graphics::CpCapture {

inline constexpr uint32_t FormatVersion = 4;

enum class Record : uint32_t {
	// state.zst
	Version = 1,      // uint32 FormatVersion
	Range,            // RangeRecord
	Allocation,       // AllocationRecord
	View,             // ViewRecord
	Shader,           // ShaderRecord
	VideoOutCall,     // VideoOutRecord, then its two byte arrays
	ComputeState,     // uint32 queue, then CommandProcessor::SaveRegisters bytes
	Foreign,          // ForeignRecord: host memory outside the guest views that registered shaders
	                  // point into (an executable's embedded shaders); its bytes are in memory.zst
	// memory.zst and events.zst
	Data,             // uint64 vaddr, then the bytes
	// events.zst
	Delta,            // DeltaRecord, then emulator writes (EmulatorWrite[count]); Data records follow
	Submit,           // SubmitRecord
	Done,             // a frame boundary (sceAgcSuspendPoint)
	Ranges,           // the virtual range table changed: the whole new table (Range, Allocation
	                  // and View records) follows, then RangesEnd, then the new views' Data
	RangesEnd,
	End,
	// events.zst, after a Delta's Data records: uint64 addresses of guest bytes the game rewrote
	// with what their 4 KiB page already held. The replay writes each byte with its own value, so
	// the renderer sees the write without the bytes being carried.
	Touch,
};

struct RecordHeader {
	Record   kind = Record::End;
	uint32_t pad  = 0;
	uint64_t size = 0;
};
static_assert(sizeof(RecordHeader) == 16);

// LibKernel::Memory::VirtualRangeEntry.
struct RangeRecord {
	uint64_t start       = 0;
	uint64_t size        = 0;
	uint64_t offset      = 0;
	int32_t  protection  = 0;
	int32_t  memory_type = 0;
	char     type[16]    = {}; // "direct", "flexible", ...
	char     name[32]    = {};
};

// Guest pages (16 KiB aligned) the replay maps as flexible memory before restoring their bytes.
struct ForeignRecord {
	uint64_t start = 0;
	uint64_t size  = 0;
};

// LibKernel::Memory::BackingView.
struct ViewRecord {
	uint64_t vaddr          = 0;
	uint64_t size           = 0;
	uint64_t backing_offset = 0;
};

struct AllocationRecord {
	uint64_t start       = 0;
	uint64_t size        = 0;
	int32_t  memory_type = 0;
	uint32_t pad         = 0;
};

// ShaderMappedData with its pointers as addresses (they point into guest memory).
struct ShaderRecord {
	uint64_t address             = 0;
	uint64_t user_data           = 0;
	uint64_t input_semantics     = 0;
	uint32_t type                = 0;
	uint32_t num_input_semantics = 0;
	uint32_t code_size_bytes     = 0;
	uint32_t scratch_size_dwords = 0;
};

enum class VideoOutCall : uint32_t {
	Open,                         // args: user_id, bus_type, index; result: the handle
	Close,                        // args: handle
	RegisterBuffers2,             // args: handle, set_index, buffer_index_start, buffer_num, category;
	                              // first: VideoOutBuffers[buffer_num], second: the attribute
	SubmitChangeBufferAttribute2, // args: handle, set_index; first: the attribute
	UnregisterBuffers,            // args: handle, set_index
	SetFlipRate,                  // args: handle, rate
	AdjustColor,                  // args: handle; first: VideoOutColorSettings
};

struct VideoOutRecord {
	VideoOutCall call        = VideoOutCall::Open;
	int32_t      result      = 0;
	int64_t      args[5]     = {};
	uint32_t     first_size  = 0;
	uint32_t     second_size = 0;
};

struct DeltaRecord {
	// Submissions the command processor had completed (since the capture start) when the delta was
	// taken: a replay in `capture` feed mode waits for as many before writing it.
	uint64_t completed       = 0;
	uint32_t emulator_writes = 0;
	uint32_t runs            = 0; // Data records that follow
	uint32_t touches         = 0; // addresses in the Touch record after them (none when 0)
	uint32_t pad             = 0;
};

// Guest bytes the command processor itself wrote (labels, WRITE_DATA, DMA), with the XXH3-64 of
// what it wrote: a captured page whose bytes there still hash the same leaves them to the replay.
struct EmulatorWrite {
	uint64_t address = 0;
	uint64_t size    = 0;
	uint64_t hash    = 0;
};

struct SubmitRecord {
	uint64_t address = 0;
	uint32_t dwords  = 0;
	uint32_t queue   = 0; // 0 graphics, else the AGC compute queue (0x20..0x57)
};

// One zstd-compressed record stream being written.
class Writer {
public:
	Writer() = default;
	~Writer();
	Writer(const Writer&)            = delete;
	Writer& operator=(const Writer&) = delete;

	[[nodiscard]] bool Open(const std::string& path, int level);
	void               Put(Record kind, const void* payload, uint64_t size);
	// A record whose payload is `head` then `tail`.
	void               Put(Record kind, const void* head, uint64_t head_size, const void* tail, uint64_t tail_size);
	// Ends the current zstd frame; the next record starts a new one at FileBytes().
	void               EndFrame();
	[[nodiscard]] bool Close();
	[[nodiscard]] uint64_t RawBytes() const noexcept { return m_raw; }
	[[nodiscard]] uint64_t FileBytes() const noexcept { return m_file; }

private:
	void Feed(const void* data, uint64_t size);
	void Flush(bool end);

	std::FILE*           m_out    = nullptr;
	void*                m_stream = nullptr; // ZSTD_CStream
	std::vector<uint8_t> m_buffer;
	uint64_t             m_raw    = 0;
	uint64_t             m_file   = 0;
	bool                 m_failed = false;
};

// One record stream being read.
class Reader {
public:
	Reader() = default;
	~Reader();
	Reader(const Reader&)            = delete;
	Reader& operator=(const Reader&) = delete;

	[[nodiscard]] bool Open(const std::string& path);
	// The next record (false at the end of the stream or on an error; Failed() tells which).
	[[nodiscard]] bool Next(RecordHeader* header, std::vector<uint8_t>* payload);
	[[nodiscard]] bool Failed() const noexcept { return m_failed; }

private:
	bool Read(void* data, uint64_t size);

	std::FILE*           m_in     = nullptr;
	void*                m_stream = nullptr; // ZSTD_DStream
	std::vector<uint8_t> m_input;
	uint64_t             m_input_pos  = 0;
	uint64_t             m_input_size = 0;
	std::vector<uint8_t> m_output;
	uint64_t             m_output_pos  = 0;
	uint64_t             m_output_size = 0;
	bool                 m_eof         = false;
	bool                 m_failed      = false;
};

// One whole zstd frame of `size` bytes at `offset` of `file`, decompressed into `out`.
[[nodiscard]] bool DecodeFrame(std::FILE* file, uint64_t offset, uint64_t size, std::vector<uint8_t>* out);

// The records of a decoded frame, in order.
class RecordCursor {
public:
	explicit RecordCursor(const std::vector<uint8_t>& bytes): m_bytes(bytes) {}
	// The next record (false at the end, or when a record runs past it: Truncated()).
	[[nodiscard]] bool Next(RecordHeader* header, const uint8_t** payload);
	[[nodiscard]] bool Truncated() const noexcept { return m_truncated; }

private:
	const std::vector<uint8_t>& m_bytes;
	uint64_t                    m_at        = 0;
	bool                        m_truncated = false;
};

} // namespace Libs::Graphics::CpCapture

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPCAPTUREFILE_H_
