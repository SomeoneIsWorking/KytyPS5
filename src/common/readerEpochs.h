#ifndef EMULATOR_SRC_COMMON_READEREPOCHS_H_
#define EMULATOR_SRC_COMMON_READEREPOCHS_H_

#include <array>
#include <atomic>
#include <cstdint>

namespace Common {

// Epoch-based reclamation for a structure one writer thread changes while reader threads look it
// up without locks (docs/DRAW-RESOLVE.md). A reader brackets its lookups with a Scope on its slot.
// The writer first removes a value from every place a reader can find it, then takes a stamp with
// Retire(), and destroys the value only once Reclaimable(stamp): every reader inside a scope then
// entered it after the removal, so none can hold the value.
class ReaderEpochs {
public:
	static constexpr uint32_t MaxReaders = 32;
	static constexpr uint32_t NoSlot     = MaxReaders;

	// Unique per instance in the process: a reader keys its cached registration on it, since a new
	// instance can take a destroyed one's address.
	[[nodiscard]] uint64_t Id() const noexcept { return m_id; }

	// A reader thread's slot, or NoSlot when every slot is taken.
	[[nodiscard]] uint32_t Register() noexcept {
		for (uint32_t i = 0; i < MaxReaders; i++) {
			bool expected = false;
			if (m_taken[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
				m_readers.fetch_add(1, std::memory_order_seq_cst);
				return i;
			}
		}
		return NoSlot;
	}

	void Unregister(uint32_t slot) noexcept {
		m_entered[slot].value.store(0, std::memory_order_release);
		m_taken[slot].store(false, std::memory_order_release);
		m_readers.fetch_sub(1, std::memory_order_seq_cst);
	}

	// Whether any reader is registered. Writer side: while none is, a removed value can be
	// destroyed at once.
	[[nodiscard]] bool Readers() const noexcept {
		return m_readers.load(std::memory_order_seq_cst) != 0;
	}

	class Scope {
	public:
		Scope(ReaderEpochs& epochs, uint32_t slot) noexcept: m_epochs(epochs), m_slot(slot) {
			m_epochs.m_entered[m_slot].value.store(m_epochs.m_epoch.load(std::memory_order_seq_cst),
			                                       std::memory_order_seq_cst);
		}
		~Scope() { m_epochs.m_entered[m_slot].value.store(0, std::memory_order_release); }
		Scope(const Scope&)            = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		ReaderEpochs& m_epochs;
		uint32_t      m_slot;
	};

	// Writer, after removing a value from every reader-visible place: its stamp.
	[[nodiscard]] uint64_t Retire() noexcept {
		return m_epoch.fetch_add(1, std::memory_order_seq_cst) + 1u;
	}

	// Writer: no reader that entered before the stamp is still inside its scope.
	[[nodiscard]] bool Reclaimable(uint64_t stamp) const noexcept {
		for (const auto& entered: m_entered) {
			const auto epoch = entered.value.load(std::memory_order_seq_cst);
			if (epoch != 0 && epoch < stamp) {
				return false;
			}
		}
		return true;
	}

private:
	inline static std::atomic<uint64_t> s_next_id {1};
	const uint64_t                      m_id = s_next_id.fetch_add(1, std::memory_order_relaxed);
	struct alignas(64) Entered {
		std::atomic<uint64_t> value {0};
	};

	alignas(64) std::atomic<uint64_t> m_epoch {1};
	std::atomic<uint32_t>             m_readers {0};
	std::array<std::atomic<bool>, MaxReaders> m_taken {};
	std::array<Entered, MaxReaders>           m_entered {};
};

} // namespace Common

#endif // EMULATOR_SRC_COMMON_READEREPOCHS_H_
