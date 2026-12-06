#include "common/readerEpochs.h"
#include "common/slotVector.h"
#include "graphics/host_gpu/renderer/cache/multiLevelPageTable.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

// Stage 1 of docs/DRAW-RESOLVE.md: lock-free readers of SlotVector and MultiLevelPageTable while
// one writer changes them, with erased values kept until no reader can hold them. Run under
// TSan (tools/kyty_build.py --sanitize thread) as well.
namespace {

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "DrawResolveConcurrencyTests: failed: %s\n", text);
		std::abort();
	}
}

struct Value {
	explicit Value(uint64_t v): payload(v), check(~v) {}
	~Value() {
		payload = 0;
		check   = 0;
	}
	uint64_t payload;
	uint64_t check;
};

void TestEpochs() {
	Common::ReaderEpochs epochs;
	Check(!epochs.Readers(), "no readers at first");
	const auto slot = epochs.Register();
	Check(slot != Common::ReaderEpochs::NoSlot && epochs.Readers(), "a reader registers");
	const auto before = epochs.Retire();
	Check(epochs.Reclaimable(before), "nothing to wait for outside a scope");
	{
		const Common::ReaderEpochs::Scope scope(epochs, slot);
		const auto during = epochs.Retire();
		Check(!epochs.Reclaimable(during), "a reader inside its scope holds later stamps");
	}
	Check(epochs.Reclaimable(epochs.Retire()), "a finished scope holds nothing");
	epochs.Unregister(slot);
	Check(!epochs.Readers(), "the reader unregisters");
}

void TestSlotVectorWithoutReaders() {
	Common::ReaderEpochs       epochs;
	Common::SlotVector<Value>  values;
	values.attach_readers(&epochs);
	const auto id = values.insert(7u);
	Check(values.try_get_shared(id) != nullptr && values.try_get_shared(id)->payload == 7,
	      "a live value is found by a shared read");
	values.erase(id);
	Check(values.retired() == 0, "without readers an erased value is destroyed at once");
	Check(values.try_get_shared(id) == nullptr && values.try_get(id) == nullptr,
	      "an erased id is not found");
	const auto reused = values.insert(8u);
	Check(reused.index == id.index && reused.generation != id.generation,
	      "the slot is reused under a new generation");
}

void TestSlotVectorDeferredErase() {
	Common::ReaderEpochs      epochs;
	Common::SlotVector<Value> values;
	values.attach_readers(&epochs);
	const auto slot = epochs.Register();
	const auto id   = values.insert(9u);
	{
		const Common::ReaderEpochs::Scope scope(epochs, slot);
		const auto* held = values.try_get_shared(id);
		values.erase(id);
		Check(values.retired() == 1, "an erased value is kept while a reader is inside a scope");
		Check(held->payload == 9 && held->check == ~uint64_t {9}, "the held value stays valid");
		Check(values.try_get_shared(id) == nullptr, "the erased id is no longer found");
		values.reclaim();
		Check(values.retired() == 1, "reclaim waits for the reader");
		uint32_t visited = 0;
		values.ForEach([&](Common::SlotId, Value&) { visited++; });
		Check(visited == 0, "ForEach skips retired values");
	}
	values.reclaim();
	Check(values.retired() == 0, "reclaim frees once the scope ended");
	epochs.Unregister(slot);
}

void TestConcurrentReaders() {
	Common::ReaderEpochs      epochs;
	Common::SlotVector<Value> values;
	using Table = Libs::Graphics::MultiLevelPageTable<Common::SlotId, 16, 40, 16>;
	Table table;
	values.attach_readers(&epochs);
	constexpr size_t Pages = 4096;
	std::atomic<bool> stop {false};
	std::atomic<uint64_t> found {0};
	std::vector<std::thread> readers;
	for (int r = 0; r < 4; r++) {
		readers.emplace_back([&] {
			const auto slot = epochs.Register();
			Check(slot != Common::ReaderEpochs::NoSlot, "reader slot");
			uint64_t local = 0;
			while (!stop.load(std::memory_order_acquire)) {
				const Common::ReaderEpochs::Scope scope(epochs, slot);
				for (size_t page = 0; page < Pages; page += 7) {
					const auto id = table.LoadShared(page);
					if (!id) {
						continue;
					}
					if (const auto* value = values.try_get_shared(id); value != nullptr) {
						Check(value->check == ~value->payload, "a found value is intact");
						local++;
					}
				}
			}
			found.fetch_add(local);
			epochs.Unregister(slot);
		});
	}
	std::vector<Common::SlotId> live(Pages);
	for (uint64_t round = 0; round < 20000; round++) {
		const auto page = static_cast<size_t>((round * 2654435761u) % Pages);
		if (live[page]) {
			table.StoreShared(page, {});
			values.erase(live[page]);
			live[page] = {};
		} else {
			live[page] = values.insert(round + 1);
			table.StoreShared(page, live[page]);
		}
		if ((round & 255u) == 0) {
			values.reclaim();
		}
	}
	stop.store(true, std::memory_order_release);
	for (auto& reader: readers) {
		reader.join();
	}
	values.reclaim();
	Check(values.retired() == 0, "every erased value is reclaimed after the readers stop");
	Check(found.load() != 0, "readers found values");
}

} // namespace

int main() {
	TestEpochs();
	TestSlotVectorWithoutReaders();
	TestSlotVectorDeferredErase();
	TestConcurrentReaders();
	std::printf("DrawResolveConcurrencyTests: ok\n");
	return 0;
}
