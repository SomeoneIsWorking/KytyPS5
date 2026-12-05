// Command-processor capture files and delta splitting (graphics/guest_gpu/capture), without a
// renderer: the record stream's frames decode apart, and written pages split into changed bytes
// and rewritten-unchanged addresses.

#include "graphics/guest_gpu/capture/cpCaptureFile.h"
#include "graphics/guest_gpu/capture/pageHashes.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace Capture = Libs::Graphics::CpCapture;

namespace {

int g_failures = 0;

void Check(bool ok, const char* message) {
	if (!ok) {
		std::fprintf(stderr, "FAIL: %s\n", message);
		g_failures++;
	}
}

void TestFrames() {
	const auto path = (std::filesystem::temp_directory_path() / "kyty_cp_capture_frames.zst").string();
	std::vector<uint64_t> offsets {0};
	{
		Capture::Writer out;
		Check(out.Open(path, 1), "writer opens");
		const uint64_t       address = 0x1000;
		std::vector<uint8_t> bytes(100000, 7);
		out.Put(Capture::Record::Data, &address, sizeof(address), bytes.data(), bytes.size());
		const Capture::SubmitRecord submit {0x2000, 16, 0};
		out.Put(Capture::Record::Submit, &submit, sizeof(submit));
		out.EndFrame();
		offsets.push_back(out.FileBytes());
		out.Put(Capture::Record::Done, nullptr, 0);
		out.Put(Capture::Record::End, nullptr, 0);
		Check(out.Close(), "writer closes");
	}
	auto* file = std::fopen(path.c_str(), "rb");
	offsets.push_back(std::filesystem::file_size(path));
	std::vector<uint8_t> frame;
	// The second frame decodes without the first.
	Check(Capture::DecodeFrame(file, offsets[1], offsets[2] - offsets[1], &frame), "second frame decodes alone");
	{
		Capture::RecordCursor cursor(frame);
		Capture::RecordHeader header;
		const uint8_t*        payload = nullptr;
		Check(cursor.Next(&header, &payload) && header.kind == Capture::Record::Done, "second frame starts with Done");
		Check(cursor.Next(&header, &payload) && header.kind == Capture::Record::End, "then End");
		Check(!cursor.Next(&header, &payload) && !cursor.Truncated(), "then ends cleanly");
	}
	Check(Capture::DecodeFrame(file, offsets[0], offsets[1] - offsets[0], &frame), "first frame decodes");
	{
		Capture::RecordCursor cursor(frame);
		Capture::RecordHeader header;
		const uint8_t*        payload = nullptr;
		Check(cursor.Next(&header, &payload) && header.kind == Capture::Record::Data && header.size == 100008,
		      "first frame holds the data record");
		uint64_t address = 0;
		std::memcpy(&address, payload, sizeof(address));
		Check(address == 0x1000 && payload[8] == 7 && payload[100007] == 7, "data record bytes");
		Check(cursor.Next(&header, &payload) && header.kind == Capture::Record::Submit, "then Submit");
	}
	// A frame cut short is an error, not a short read.
	Check(!Capture::DecodeFrame(file, offsets[0], (offsets[1] - offsets[0]) / 2, &frame), "a cut frame fails");
	Check(Capture::DecodeFrame(file, offsets[0], offsets[1] - offsets[0], &frame), "first frame decodes again");
	frame.resize(frame.size() - 1);
	{
		Capture::RecordCursor cursor(frame);
		Capture::RecordHeader header;
		const uint8_t*        payload = nullptr;
		while (cursor.Next(&header, &payload)) {
		}
		Check(cursor.Truncated(), "a record past the end is reported");
	}
	std::fclose(file);
	std::filesystem::remove(path);
}

void TestSplit() {
	using Capture::HashPage;
	std::map<uint64_t, std::vector<uint8_t>> memory;
	const auto page = [&](uint64_t address) -> std::vector<uint8_t>& {
		auto& bytes = memory[address];
		bytes.resize(HashPage, 0);
		return bytes;
	};
	const Capture::PageHashes::ReadPage read = [&](uint64_t address, uint8_t* out) {
		std::memcpy(out, page(address).data(), HashPage);
	};
	Capture::PageHashes hashes;
	for (uint64_t address = 0x10000; address < 0x14000; address += HashPage) {
		std::memset(page(address).data(), static_cast<int>(address >> 12u), HashPage);
		hashes.Record(address, page(address).data());
	}
	// 0x10000 rewritten unchanged; 0x11000 and 0x12000 changed (one run); 0x13000 changed in its
	// second half only, written in its second half; 0x20000 never recorded and still zero.
	page(0x11000)[5]    = 0xff;
	page(0x12000)[4095] = 0xff;
	page(0x13000)[3000] = 0xff;
	const std::vector<std::pair<uint64_t, uint64_t>> pieces {
	    {0x10000, HashPage}, {0x11000, 2 * HashPage}, {0x13800, 0x800}, {0x20000, HashPage}};
	std::vector<std::pair<uint64_t, uint64_t>> data;
	std::vector<uint64_t>                      touches;
	hashes.Split(pieces, read, &data, &touches);
	Check(data.size() == 2, "changed pages form two runs");
	Check(data.size() == 2 && data[0] == std::pair<uint64_t, uint64_t> {0x11000, 2 * HashPage},
	      "adjacent changed pages merge");
	Check(data.size() == 2 && data[1] == std::pair<uint64_t, uint64_t> {0x13800, 0x800},
	      "a changed page's piece keeps its bounds");
	Check(touches == std::vector<uint64_t> {0x10000, 0x20000}, "unchanged and zero pages are touched");
	// The changed pages are recorded as they are now: writing them again unchanged is a touch.
	hashes.Split(pieces, read, &data, &touches);
	Check(data.empty(), "nothing changed the second time");
	Check(touches == std::vector<uint64_t> {0x10000, 0x11000, 0x12000, 0x13800, 0x20000}, "every page piece is a touch the second time");
	// An unrecorded page with bytes is data.
	page(0x30000)[0] = 1;
	const std::vector<std::pair<uint64_t, uint64_t>> fresh {{0x30000, 16}};
	hashes.Split(fresh, read, &data, &touches);
	Check(data.size() == 1 && touches.empty(), "an unrecorded non-zero page is data");
}

} // namespace

int main() {
	TestFrames();
	TestSplit();
	if (g_failures != 0) {
		std::fprintf(stderr, "cp_capture_tests: %d failures\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("cp_capture_tests: ok\n");
	return EXIT_SUCCESS;
}
