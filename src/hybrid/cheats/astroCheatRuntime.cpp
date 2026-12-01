#include "astroCheatRuntime.h"
#include "astro_param_tree.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <link.h>
#include <sys/types.h>
#include <unistd.h>
#else
#define ASTRO_CHEATS_UNSUPPORTED_PLATFORM
#endif

namespace astro::cheats::runtime {
namespace {

using ParamMemory = cheats::ParamMemory;
using ParamHeader = cheats::ParamHeader;
using ParamKind = cheats::ParamKind;

#if defined(_WIN32)

bool MemoryReadable(void*, uintptr_t address, size_t size) {
    SIZE_T left = size;
    uintptr_t cursor = address;
    while (left != 0) {
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &info, sizeof(info)) == 0) return false;
        if (info.State != MEM_COMMIT) return false;
        if ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress);
        const uintptr_t end = base + info.RegionSize;
        if (cursor < base || cursor >= end) return false;
        const size_t chunk = static_cast<size_t>(std::min<uintptr_t>(left, end - cursor));
        cursor += chunk;
        left -= chunk;
    }
    return true;
}

bool MemoryWritable(void*, uintptr_t address, size_t size) {
    SIZE_T left = size;
    uintptr_t cursor = address;
    while (left != 0) {
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &info, sizeof(info)) == 0) return false;
        if (info.State != MEM_COMMIT) return false;
        if ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        const DWORD protect = info.Protect & 0xffu;
        if (protect != PAGE_READWRITE && protect != PAGE_WRITECOPY &&
            protect != PAGE_EXECUTE_READWRITE && protect != PAGE_EXECUTE_WRITECOPY) {
            return false;
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress);
        const uintptr_t end = base + info.RegionSize;
        if (cursor < base || cursor >= end) return false;
        const size_t chunk = static_cast<size_t>(std::min<uintptr_t>(left, end - cursor));
        cursor += chunk;
        left -= chunk;
    }
    return true;
}

bool MemoryRead(void*, uintptr_t address, void* destination, size_t size) {
    if (!MemoryReadable(nullptr, address, size)) return false;
    std::memcpy(destination, reinterpret_cast<const void*>(address), size);
    return true;
}

bool MemoryWrite(void*, uintptr_t address, const void* source, size_t size) {
    if (!MemoryWritable(nullptr, address, size)) return false;
    std::memcpy(reinterpret_cast<void*>(address), source, size);
    return true;
}

std::atomic<uintptr_t> g_image_override{0};

uintptr_t ModuleBase() {
    const uintptr_t forced = g_image_override.load(std::memory_order_relaxed);
    return forced != 0 ? forced : reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
}

uint32_t ModuleImageSize(uintptr_t base) {
    if (base == 0 || !MemoryReadable(nullptr, base, sizeof(IMAGE_DOS_HEADER))) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return 0;
    const uintptr_t nt_address = base + static_cast<uintptr_t>(dos->e_lfanew);
    if (!MemoryReadable(nullptr, nt_address, sizeof(IMAGE_NT_HEADERS))) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(nt_address);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

uint32_t CurrentThreadId() {
    return GetCurrentThreadId();
}

bool ThreadAlive(uint32_t id) {
    HANDLE handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (handle == nullptr) return false;
    DWORD code = 0;
    const bool alive = GetExitCodeThread(handle, &code) && code == STILL_ACTIVE;
    CloseHandle(handle);
    return alive;
}

#elif defined(__linux__)

struct MapRange {
    uintptr_t begin;
    uintptr_t end;
    bool readable;
    bool writable;
};

std::mutex g_maps_mutex;
std::vector<MapRange> g_maps;

void RefreshMaps() {
    std::vector<MapRange> maps;
    FILE* file = std::fopen("/proc/self/maps", "r");
    if (file == nullptr) {
        std::lock_guard lock(g_maps_mutex);
        g_maps.clear();
        return;
    }
    char line[512];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        unsigned long long begin = 0;
        unsigned long long end = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%llx-%llx %7s", &begin, &end, perms) != 3) continue;
        MapRange range{static_cast<uintptr_t>(begin), static_cast<uintptr_t>(end),
                       perms[0] == 'r', perms[1] == 'w'};
        if (range.end > range.begin) maps.push_back(range);
    }
    std::fclose(file);
    std::lock_guard lock(g_maps_mutex);
    g_maps = std::move(maps);
}

bool RangeHas(uintptr_t address, size_t size, bool writable) {
    if (size == 0) return false;
    std::lock_guard lock(g_maps_mutex);
    const uintptr_t end = address + size;
    if (end < address) return false;
    for (const MapRange& range : g_maps) {
        if (address >= range.begin && end <= range.end) {
            return range.readable && (!writable || range.writable);
        }
    }
    return false;
}

bool MemoryReadable(void*, uintptr_t address, size_t size) {
    if (!RangeHas(address, size, false)) {
        RefreshMaps();
        return RangeHas(address, size, false);
    }
    return true;
}

bool MemoryWritable(void*, uintptr_t address, size_t size) {
    if (!RangeHas(address, size, true)) {
        RefreshMaps();
        return RangeHas(address, size, true);
    }
    return true;
}

bool MemoryRead(void*, uintptr_t address, void* destination, size_t size) {
    if (!MemoryReadable(nullptr, address, size)) return false;
    std::memcpy(destination, reinterpret_cast<const void*>(address), size);
    return true;
}

bool MemoryWrite(void*, uintptr_t address, const void* source, size_t size) {
    if (!MemoryWritable(nullptr, address, size)) return false;
    std::memcpy(reinterpret_cast<void*>(address), source, size);
    return true;
}

uintptr_t ModuleBase() { return 0; }
uint32_t ModuleImageSize(uintptr_t) { return 0; }
uint32_t CurrentThreadId() { return static_cast<uint32_t>(gettid()); }
bool ThreadAlive(uint32_t) { return true; }

#else

bool MemoryReadable(void*, uintptr_t, size_t) { return false; }
bool MemoryWritable(void*, uintptr_t, size_t) { return false; }
bool MemoryRead(void*, uintptr_t, void*, size_t) { return false; }
bool MemoryWrite(void*, uintptr_t, const void*, size_t) { return false; }
uintptr_t ModuleBase() { return 0; }
uint32_t ModuleImageSize(uintptr_t) { return 0; }
uint32_t CurrentThreadId() { return 1; }
bool ThreadAlive(uint32_t) { return true; }

#endif

const ParamMemory g_memory{nullptr, MemoryReadable, MemoryWritable, MemoryRead, MemoryWrite};

constexpr uintptr_t kCoinCounterOffset = 0x128;
constexpr float kInfiniteHoverSeconds = 3600.0f;
// The submit NIDs run several times per frame; the tree walk and the coin poll need far less.
constexpr auto kTickInterval = std::chrono::milliseconds(10);
constexpr auto kOwnerCheckInterval = std::chrono::milliseconds(250);
constexpr uint64_t kApplyEveryTicks = 3;
constexpr uint64_t kIdleApplyEveryTicks = 15;
constexpr uint64_t kRefreshEveryTicks = 60;

// One tweakable value of the game's parameter tree and what is known about it.
struct ParamSlot {
    const char* name = "";
    ParamKind kind = ParamKind::Float;
    uint32_t hash = 0;
    uintptr_t node = 0;
    uintptr_t address = 0;
    float original_float = 0.0f;
    float written_float = 0.0f;
    int32_t original_bool = 0;
    int32_t written_bool = 0;
    bool captured = false;
    bool applied = false;

    bool IsFloat() const { return kind == ParamKind::Float; }

    bool ReadValue(uintptr_t at, float* number, int32_t* flag) const {
        return IsFloat() ? cheats::ReadParamFloat(g_memory, at, number) : cheats::ReadParamBool(g_memory, at, flag);
    }

    bool PlausibleFloat(float value) const { return std::isfinite(value) && value > 0.0f && value <= 1.0e6f; }

    // True when the game's current effective node is the one written before.
    bool StillAt() const { return node != 0 && address != 0 && cheats::EffectiveParamNode(g_memory, node) == address; }

    void Forget() {
        address = 0;
        captured = false;
        applied = false;
    }

    // Puts the value back only if the node it was written to is still the one the game reads; a
    // node that is gone cannot be proven alive, so nothing is written to it.
    void Restore() {
        if (!captured || !applied) return;
        if (StillAt()) {
            if (IsFloat()) {
                float value = 0.0f;
                if (cheats::ReadParamFloat(g_memory, address, &value) && value == written_float) {
                    cheats::WriteParamFloat(g_memory, address, original_float);
                }
            } else {
                int32_t value = 0;
                if (cheats::ReadParamBool(g_memory, address, &value) && value == written_bool) {
                    cheats::WriteParamBool(g_memory, address, original_bool);
                }
            }
        }
        applied = false;
    }

    bool Refresh(uintptr_t found_node) {
        uint8_t found_kind = 0;
        node = found_node;
        if (found_node == 0) {
            Restore();
            Forget();
            return false;
        }
        if (!cheats::ReadParamField(g_memory, found_node + cheats::kParamKind, &found_kind) ||
            found_kind != static_cast<uint8_t>(kind)) {
            Forget();
            return false;
        }
        const uintptr_t effective = cheats::EffectiveParamNode(g_memory, found_node);
        if (effective == 0) {
            Forget();
            return false;
        }
        if (effective != address) {
            Restore();
            address = effective;
            captured = false;
            applied = false;
        }
        float number = 0.0f;
        int32_t flag = 0;
        if (!ReadValue(address, &number, &flag) || (IsFloat() && !PlausibleFloat(number))) {
            captured = false;
            applied = false;
            return false;
        }
        if (IsFloat()) {
            if (!captured || (applied && number != written_float)) original_float = number;
        } else if (!captured || (applied && flag != written_bool)) {
            original_bool = flag;
        }
        captured = true;
        return true;
    }

    void ApplyFloat(float value) {
        if (!captured || !StillAt()) return;
        float current = 0.0f;
        int32_t unused = 0;
        if (!ReadValue(address, &current, &unused) || !PlausibleFloat(current)) {
            applied = false;
            return;
        }
        if (applied && current != written_float) original_float = current;
        if (current == value || cheats::WriteParamFloat(g_memory, address, value)) {
            written_float = value;
            applied = true;
        }
    }

    void ApplyBool(int32_t value) {
        if (!captured || !StillAt()) return;
        float unused = 0.0f;
        int32_t current = 0;
        if (!ReadValue(address, &unused, &current)) {
            applied = false;
            return;
        }
        if (applied && current != written_bool) original_bool = current;
        if (current == value || cheats::WriteParamBool(g_memory, address, value)) {
            written_bool = value;
            applied = true;
        }
    }
};

enum class ImageState : uint8_t { Unknown, Verified, Rejected };

struct RootState {
    const char* name = "";
    uint32_t hash = 0;
    uintptr_t address = 0;
    const char* problem = "not read";
    uint32_t found_hash = 0;
    uint8_t kind = 0;

    bool Ok() const { return problem == nullptr; }
};

struct RuntimeData {
    std::mutex mutex;
    std::array<int, kCheatCount> saved{};
    cheats::Session session;
    std::atomic<uint32_t> supported{0};
    std::atomic<bool> coin_found{false};
    std::atomic<uint32_t> game_thread{0};
    std::atomic<int64_t> owner_checked_ms{0};
    std::atomic<bool> pending_apply{false};
    std::atomic<bool> stopping{false};
    bool stopped = false;
    std::chrono::steady_clock::time_point next_tick{};
    bool coin_started = false;
    bool initialized = false;
    uint64_t tick = 0;
    uintptr_t image_base = 0;
    ImageState image = ImageState::Unknown;
    uintptr_t manager_root = 0;

    RootState hero{"Hero", cheats::kHeroHash};
    RootState move{"Move", cheats::kMoveHash};
    RootState speed{"Speed", cheats::kSpeedHash};
    RootState jump{"Jump", cheats::kJumpHash};
    RootState hover{"Hover", cheats::kHoverHash};

    ParamSlot speed_base{"speed_base", ParamKind::Float, cheats::kBaseSpeedHash};
    ParamSlot speed_max{"speed_max", ParamKind::Float, cheats::kMaxSpeedHash};
    ParamSlot jump_min{"jump_min", ParamKind::Float, cheats::kHeightMinHash};
    ParamSlot jump_max{"jump_max", ParamKind::Float, cheats::kHeightMaxHash};
    ParamSlot jump_max_speed_y{"jump_max_speed_y", ParamKind::Float, cheats::kMaxSpeedYHash};
    ParamSlot hover_duration{"hover_duration", ParamKind::Float, cheats::kMaxDurationHash};
    ParamSlot hover_continuous{"hover_continuous", ParamKind::Bool, cheats::kContinuousHash};
    ParamSlot invincible{"invincible", ParamKind::Bool, cheats::kInvincibleHash};

    uintptr_t coin_counter = 0;
    int previous_total = 0;
    int previous_temp = 0;
    bool previous_valid = false;
};

RuntimeData& Data() {
    static RuntimeData data;
    return data;
}

std::array<ParamSlot*, 8> AllSlots(RuntimeData& data) {
    return {&data.speed_base, &data.speed_max, &data.jump_min, &data.jump_max, &data.jump_max_speed_y,
            &data.hover_duration, &data.hover_continuous, &data.invincible};
}

bool ReadU64(uintptr_t address, uintptr_t* value) {
    return MemoryRead(nullptr, address, value, sizeof(*value));
}

uintptr_t Global(uintptr_t base, uintptr_t rva) {
    uintptr_t value = 0;
    if (base == 0) return 0;
    if (!ReadU64(base + rva, &value)) return 0;
    return value;
}

// A root is a group node of the expected name; anything else is another object or not built yet.
void ProbeRoot(RootState& root, uintptr_t address, bool check_hash) {
    root.address = address;
    root.found_hash = 0;
    root.kind = 0;
    if (address == 0) {
        root.problem = "global is null: the game has not built this block yet";
    } else {
        cheats::ParamHeader header;
        if (!cheats::ReadParamHeader(g_memory, address, &header)) {
            root.problem = "header unreadable or misaligned";
        } else {
            root.found_hash = header.hash;
            root.kind = header.kind;
            if (!cheats::IsGroup(header)) root.problem = "not a group node";
            else if (check_hash && header.hash != root.hash) root.problem = "hash mismatch";
            else root.problem = nullptr;
        }
    }
}

uintptr_t FindDirectChild(uintptr_t group, uint32_t hash) {
    if (group == 0) return 0;
    cheats::ParamHeader header;
    if (!cheats::ReadParamHeader(g_memory, group, &header) || !cheats::IsGroup(header)) return 0;
    uintptr_t child = header.first;
    for (int i = 0; child != 0 && i < cheats::kParamMaxVisits; ++i) {
        cheats::ParamHeader child_header;
        if (!cheats::ReadParamHeader(g_memory, child, &child_header) || child_header.parent != group) return 0;
        if (child_header.hash == hash) return child;
        if (child_header.next == child) return 0;
        child = child_header.next;
    }
    return 0;
}

uintptr_t FindChild(uintptr_t root, uint32_t hash) {
    if (root == 0) return 0;
    cheats::ParamWalk walk{g_memory};
    uintptr_t found = 0;
    walk.Find(root, hash, &found);
    return found == root ? 0 : found;
}

uintptr_t FindNested(uintptr_t root, uint32_t parent, uint32_t child) {
    if (root == 0) return 0;
    cheats::ParamWalk walk{g_memory};
    uintptr_t found = 0;
    walk.FindChild(root, parent, child, &found);
    return found;
}

const char* Env(Cheat cheat) {
    return std::getenv(Info(cheat).environment);
}

// The exact code that publishes the globals must be present; anything else is another build.
bool ImageVerified(uintptr_t base) {
    RuntimeData& data = Data();
    if (base == data.image_base && data.image != ImageState::Unknown) {
        return data.image == ImageState::Verified;
    }
    data.image_base = base;
    data.image = ImageState::Rejected;
    const char* failed = nullptr;
    const uint32_t size = ModuleImageSize(base);
    if (size != cheats::kImageSize) failed = "image size";
    for (const cheats::ImageBytes& check : cheats::kImageChecks) {
        if (failed != nullptr) break;
        const size_t length = std::max<size_t>(check.bytes.size(), check.global_rva != 0 ? 7 : 0);
        std::array<uint8_t, 96> code{};
        if (length > code.size() || !MemoryRead(nullptr, base + check.rva, code.data(), length) ||
            !cheats::ImageBytesMatch(check, code.data(), length)) {
            failed = check.name;
        }
    }
    if (failed == nullptr) data.image = ImageState::Verified;
    return failed == nullptr;
}

bool CoinLoad(uintptr_t address, int32_t* value) {
    if (address == 0 || (address & 3u) != 0 || !MemoryReadable(nullptr, address, sizeof(int32_t))) {
        return false;
    }
    *value = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(address)).load(std::memory_order_relaxed);
    return true;
}

void RefreshCoinCounter(uintptr_t base, uint32_t* mask) {
    RuntimeData& data = Data();
    const uintptr_t manager = Global(base, cheats::kGameManagerRva);
    data.manager_root = manager;
    uintptr_t counter = 0;
    if (manager == 0) return;
    if (!MemoryReadable(nullptr, manager + kCoinCounterOffset, sizeof(counter)) ||
        !ReadU64(manager + kCoinCounterOffset, &counter) || counter == 0) {
        data.coin_counter = 0;
        data.previous_valid = false;
        data.coin_found.store(false, std::memory_order_relaxed);
        return;
    }
    const bool shape = (counter & 3u) == 0 && MemoryWritable(nullptr, counter, 8);
    int32_t total = 0;
    int32_t temp = 0;
    if (!shape || !CoinLoad(counter, &total) || !CoinLoad(counter + 4, &temp) || total < 0 ||
        total > cheats::kCoinCap || temp < 0 || temp > cheats::kCoinCap) {
        data.coin_counter = 0;
        data.previous_valid = false;
        data.coin_found.store(false, std::memory_order_relaxed);
        return;
    }
    if (!data.coin_started) {
        data.coin_started = true;
    }
    if (data.coin_counter != counter) {
        data.coin_counter = counter;
        data.previous_valid = false;
    }
    data.coin_found.store(true, std::memory_order_relaxed);
    *mask |= cheats::Bit(Cheat::CoinMultiplier);

}

bool EnvBuildUnsupported() {
    const char* title = std::getenv("ASTROHYBRID_GAME_TITLE_ID");
    const char* version = std::getenv("ASTROHYBRID_GAME_VERSION");
    if (title == nullptr || version == nullptr || title[0] == '\0' || version[0] == '\0') {
        return false;
    }
    return cheats::SupportedForBuild(title, version) == 0;
}

void ClearRoots(RuntimeData& data) {
    for (ParamSlot* slot : AllSlots(data)) {
        slot->Restore();
        slot->Forget();
        slot->node = 0;
    }
    data.coin_counter = 0;
    data.previous_valid = false;
    data.coin_found.store(false, std::memory_order_relaxed);
    data.supported.store(0, std::memory_order_relaxed);
}

void RefreshLocked() {
    RuntimeData& data = Data();
    const uintptr_t base = ModuleBase();
    // Only the Windows PE produced by the relinker is verified; the Linux ELF layout is not.
    if (base == 0 || EnvBuildUnsupported() || !ImageVerified(base)) {
        ClearRoots(data);
        return;
    }
    uint32_t mask = 0;
    ProbeRoot(data.hero, Global(base, cheats::kHeroRva), true);
    ProbeRoot(data.move, Global(base, cheats::kHeroMoveRva), true);
    ProbeRoot(data.speed, Global(base, cheats::kHeroSpeedRva), true);
    ProbeRoot(data.jump, Global(base, cheats::kHeroJumpRva), true);
    ProbeRoot(data.hover, Global(base, cheats::kHoverRva), true);
    const uintptr_t hero = data.hero.Ok() ? data.hero.address : 0;
    const uintptr_t move = data.move.Ok() ? data.move.address : FindDirectChild(hero, cheats::kMoveHash);
    const uintptr_t speed = data.speed.Ok() ? data.speed.address : FindDirectChild(move, cheats::kSpeedHash);
    const uintptr_t jump = data.jump.Ok() ? data.jump.address : FindDirectChild(hero, cheats::kJumpHash);

    data.speed_base.Refresh(FindDirectChild(speed, cheats::kBaseSpeedHash));
    data.speed_max.Refresh(FindDirectChild(speed, cheats::kMaxSpeedHash));
    data.jump_min.Refresh(FindDirectChild(jump, cheats::kHeightMinHash));
    data.jump_max.Refresh(FindDirectChild(jump, cheats::kHeightMaxHash));
    data.jump_max_speed_y.Refresh(FindDirectChild(jump, cheats::kMaxSpeedYHash));

    const uintptr_t hover = data.hover.Ok() ? data.hover.address : 0;
    data.hover_duration.Refresh(hover != 0 ? FindChild(hover, cheats::kMaxDurationHash) : 0);
    data.hover_continuous.Refresh(hover != 0 ? FindChild(hover, cheats::kContinuousHash) : 0);

    const uintptr_t invincible = hero != 0 ? FindNested(hero, cheats::kDebugHash, cheats::kInvincibleHash) : 0;
    data.invincible.Refresh(invincible);

    if (data.speed_base.captured && data.speed_max.captured) mask |= cheats::Bit(Cheat::MovementSpeed);
    if (data.jump_min.captured && data.jump_max.captured) mask |= cheats::Bit(Cheat::JumpHeight);
    if (data.hover_duration.captured) mask |= cheats::Bit(Cheat::InfiniteGlide);
    if (data.invincible.captured) mask |= cheats::Bit(Cheat::InfiniteHealth);
    RefreshCoinCounter(base, &mask);

    data.supported.store(mask, std::memory_order_relaxed);
}

// True while every block the slots were resolved from is the one the game still holds.
bool RootsCurrent() {
    const uintptr_t base = ModuleBase();
    if (base == 0) return true;
    const RuntimeData& data = Data();
    if (data.image != ImageState::Verified) return true;
    return Global(base, cheats::kHeroRva) == data.hero.address &&
           Global(base, cheats::kHeroMoveRva) == data.move.address &&
           Global(base, cheats::kHeroSpeedRva) == data.speed.address &&
           Global(base, cheats::kHeroJumpRva) == data.jump.address &&
           Global(base, cheats::kHoverRva) == data.hover.address &&
           Global(base, cheats::kGameManagerRva) == data.manager_root;
}

int EffectiveLocked(Cheat cheat) {
    RuntimeData& data = Data();
    return cheats::GatedValue(cheat, data.session.Effective(cheat, data.saved[cheats::Index(cheat)]), false,
                              data.supported.load(std::memory_order_relaxed));
}

void ApplyScaled(ParamSlot& slot, bool on, float scale) {
    if (on) {
        slot.ApplyFloat(slot.original_float * scale);
    } else {
        slot.Restore();
    }
}

bool AnyCheatOn() {
    for (size_t i = 0; i < kCheatCount; ++i) {
        if (EffectiveLocked(static_cast<Cheat>(i)) != OffValue(static_cast<Cheat>(i))) return true;
    }
    return false;
}

void ApplyLocked() {
    RuntimeData& data = Data();
    // Every slot is resolved again right before it is written: a node is only touched while the
    // game still reads it through the same effective address.
    for (ParamSlot* slot : AllSlots(data)) {
        if (slot->node != 0) slot->Refresh(slot->node);
    }

    const int jump = EffectiveLocked(Cheat::JumpHeight);
    const float height_scale = jump == 0 ? 1.0f : cheats::SpeedMultiplier(jump);
    const float speed_y_scale = jump == 0 ? 1.0f : cheats::JumpVelocityScale(jump);
    ApplyScaled(data.jump_min, jump != 0, height_scale);
    ApplyScaled(data.jump_max, jump != 0, height_scale);
    ApplyScaled(data.jump_max_speed_y, jump != 0, speed_y_scale);

    const int speed = EffectiveLocked(Cheat::MovementSpeed);
    const float speed_scale = speed == 0 ? 1.0f : cheats::SpeedMultiplier(speed);
    ApplyScaled(data.speed_base, speed != 0, speed_scale);
    ApplyScaled(data.speed_max, speed != 0, speed_scale);

    if (EffectiveLocked(Cheat::InfiniteGlide) != 0) {
        data.hover_duration.ApplyFloat(kInfiniteHoverSeconds);
        data.hover_continuous.ApplyBool(1);
    } else {
        data.hover_duration.Restore();
        data.hover_continuous.Restore();
    }

    if (EffectiveLocked(Cheat::InfiniteHealth) != 0) {
        data.invincible.ApplyBool(1);
    } else {
        data.invincible.Restore();
    }
}

// A pickup raises the pending count; the extra coins join it, and the game banks the whole amount
// itself, so the balance, the HUD and the save mirror stay consistent.
void CoinTickLocked() {
    RuntimeData& data = Data();
    if (data.coin_counter == 0 || !MemoryWritable(nullptr, data.coin_counter, 8)) return;
    int32_t total = 0;
    int32_t temp = 0;
    if (!CoinLoad(data.coin_counter, &total) || !CoinLoad(data.coin_counter + 4, &temp)) return;
    if (total < 0 || total > cheats::kCoinCap || temp < 0 || temp > cheats::kCoinCap) {
        data.previous_valid = false;
        return;
    }
    if (data.previous_valid && cheats::IsCoinPickup(data.previous_total, data.previous_temp, total, temp)) {
        const int delta = temp - data.previous_temp;
        const int multiplier = EffectiveLocked(Cheat::CoinMultiplier);
        const int extra = cheats::ExtraPendingCoins(total, temp, delta, multiplier);
        if (extra > 0) {
            std::atomic_ref<int32_t> temp_ref(*reinterpret_cast<int32_t*>(data.coin_counter + 4));
            int32_t expected = temp;
            if (!temp_ref.compare_exchange_strong(expected, temp + extra, std::memory_order_relaxed)) {
                data.previous_valid = false;
                return;
            }
            temp += extra;
        }
    }
    data.previous_total = total;
    data.previous_temp = temp;
    data.previous_valid = true;
}

void RestoreLocked() {
    RuntimeData& data = Data();
    for (ParamSlot* slot : AllSlots(data)) slot->Restore();
    data.previous_valid = false;
    data.supported.store(0, std::memory_order_relaxed);
}

void InitializeLocked() {
    RuntimeData& data = Data();
    if (data.initialized) return;
    for (size_t i = 0; i < kCheatCount; ++i) {
        const Cheat cheat = static_cast<Cheat>(i);
        const char* value = Env(cheat);
        data.saved[i] = value == nullptr ? OffValue(cheat) : ValueFromSaved(cheat, value);
    }
    data.initialized = true;
    std::fprintf(stderr, "Cheats: runtime %s\n", kRuntimeId);
}

// The thread that serializes every access. It only changes when the owner has exited, which proves
// it can no longer be inside a write.
bool OwnsThread(RuntimeData& data, uint32_t current, std::chrono::steady_clock::time_point now) {
    uint32_t owner = 0;
    if (data.game_thread.compare_exchange_strong(owner, current, std::memory_order_acq_rel)) {
        return true;
    }
    if (owner == current) return true;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    if (now_ms - data.owner_checked_ms.load(std::memory_order_relaxed) < kOwnerCheckInterval.count()) return false;
    data.owner_checked_ms.store(now_ms, std::memory_order_relaxed);
    if (ThreadAlive(owner) || !data.game_thread.compare_exchange_strong(owner, current, std::memory_order_acq_rel)) {
        return false;
    }
    return true;
}

} // namespace

void Initialize() {
    RuntimeData& data = Data();
    std::lock_guard lock(data.mutex);
    InitializeLocked();
}

void UseImageForTesting(uintptr_t base) {
#if defined(_WIN32)
    g_image_override.store(base, std::memory_order_relaxed);
#else
    (void) base;
#endif
}

// Runs on one guest thread that submits GPU work. Every write is a validated, aligned scalar store
// (or a CAS for coins) to a node resolved moments before, so other game threads never see a torn
// value and nothing is written to an object that is not provably live.
void GameThreadTick() {
    RuntimeData& data = Data();
    const auto now = std::chrono::steady_clock::now();
    if (!OwnsThread(data, CurrentThreadId(), now)) return;

    const bool pending = data.pending_apply.load(std::memory_order_relaxed) || data.stopping.load(std::memory_order_relaxed);
    if (!pending && now < data.next_tick) return;
    data.next_tick = now + kTickInterval;

    std::lock_guard lock(data.mutex);
    if (data.stopped) return;
    InitializeLocked();
    ++data.tick;
    if (data.stopping.load(std::memory_order_relaxed)) {
        data.stopped = true;
        RestoreLocked();
        return;
    }
    const bool refreshed = data.tick % kRefreshEveryTicks == 1 || !RootsCurrent();
    if (refreshed) RefreshLocked();
    const uint64_t every = AnyCheatOn() ? kApplyEveryTicks : kIdleApplyEveryTicks;
    if (data.pending_apply.exchange(false, std::memory_order_relaxed) || refreshed || data.tick % every == 0) {
        ApplyLocked();
    }
    CoinTickLocked();
}

// The host thread that shuts the bridge down does not own the game objects; the restore runs
// on the next game tick, if there is one.
void Shutdown() {
    Data().stopping.store(true, std::memory_order_relaxed);
}

bool Usable(Cheat cheat) {
    return (Data().supported.load(std::memory_order_relaxed) & Bit(cheat)) != 0;
}

int MenuValue(Cheat cheat) {
    RuntimeData& data = Data();
    std::lock_guard lock(data.mutex);
    return EffectiveLocked(cheat);
}

int Change(Cheat cheat, int direction) {
    RuntimeData& data = Data();
    std::lock_guard lock(data.mutex);
    InitializeLocked();
    if (!Usable(cheat)) return EffectiveLocked(cheat);
    const int saved = data.saved[Index(cheat)];
    data.session.Change(cheat, saved, direction);
    data.pending_apply.store(true, std::memory_order_relaxed);
    const int value = EffectiveLocked(cheat);
    return value;
}

void ResetAll() {
    RuntimeData& data = Data();
    std::lock_guard lock(data.mutex);
    InitializeLocked();
    for (size_t i = 0; i < kCheatCount; ++i) {
        const Cheat cheat = static_cast<Cheat>(i);
        data.session.Set(cheat, data.saved[i], OffValue(cheat));
    }
    data.pending_apply.store(true, std::memory_order_relaxed);
}

uint32_t SupportedMask() {
    return Data().supported.load(std::memory_order_relaxed);
}

const char* ValueText(Cheat cheat) {
    if (!Usable(cheat)) return kUnavailable;
    return Label(cheat, MenuValue(cheat));
}

bool CoinCounterFound() {
    return Data().coin_found.load(std::memory_order_relaxed);
}

uint32_t GameThread() {
    return Data().game_thread.load(std::memory_order_relaxed);
}

bool Stopped() {
    RuntimeData& data = Data();
    std::lock_guard lock(data.mutex);
    return data.stopped;
}

} // namespace astro::cheats::runtime
