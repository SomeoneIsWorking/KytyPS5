// The cheat registry shared by the launcher, the F10 menu, the runtime hooks and the tests.
// One list defines the identifiers, keys, labels, help, allowed values, defaults and build mask.
#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>
#include <string_view>

namespace astro::cheats {

enum class Cheat : uint8_t {
    JumpHeight,
    InfiniteGlide,
    InfiniteHealth,
    MovementSpeed,
    CoinMultiplier,
};
inline constexpr size_t kCheatCount = 5;

constexpr size_t Index(Cheat cheat) {
    return static_cast<size_t>(cheat);
}

constexpr uint32_t Bit(Cheat cheat) {
    return uint32_t{1} << Index(cheat);
}

struct Choice {
    int value;
    const char* saved;
    const char* label;
};

inline constexpr Choice kOffOn[] = {{0, "0", "Off"}, {1, "1", "On"}};
inline constexpr Choice kSpeedChoices[] = {
    {0, "0", "Off"}, {15, "1.5", "1.5x"}, {20, "2", "2x"}, {30, "3", "3x"}, {40, "4", "4x"}};
inline constexpr Choice kJumpChoices[] = {
    {0, "0", "Off"}, {15, "1.5", "1.5x"}, {20, "2", "2x"}, {30, "3", "3x"}, {40, "4", "4x"},
    {60, "6", "6x"}, {100, "10", "10x"}};
inline constexpr Choice kCoinChoices[] = {
    {0, "0", "Off"}, {2, "2", "2x"}, {5, "5", "5x"}, {10, "10", "10x"}, {50, "50", "50x"},
    {100, "100", "100x"}};

struct CheatInfo {
    Cheat cheat;
    const char* key;       // launcher settings key
    const char* label;
    const char* help;
    std::span<const Choice> choices;
    const char* environment;
};

inline constexpr CheatInfo kCheats[] = {
    {Cheat::JumpHeight, "cheatJumpHeight", "Jump Height",
     "Jump higher. Gravity stays the same, so 2x reaches about twice the normal height.", kJumpChoices,
     "ASTROHYBRID_CHEAT_JUMP_HEIGHT"},
    {Cheat::InfiniteGlide, "cheatInfiniteGlide", "Infinite Glide",
     "Keep hovering or gliding while the button is held. Releasing it still drops Astro.", kOffOn,
     "ASTROHYBRID_CHEAT_INFINITE_GLIDE"},
    {Cheat::InfiniteHealth, "cheatInfiniteHealth", "Invincibility",
     "Become invulnerable to normal enemy damage.",
     kOffOn, "ASTROHYBRID_CHEAT_INFINITE_HEALTH"},
    {Cheat::MovementSpeed, "cheatMovementSpeed", "Movement Speed",
     "Move faster on the ground and in the air. Vertical speed, gravity and enemies are unchanged.",
     kSpeedChoices, "ASTROHYBRID_CHEAT_MOVEMENT_SPEED"},
    {Cheat::CoinMultiplier, "cheatCoinMultiplier", "Coin Multiplier",
     "Multiply coins gained from legitimate pickups. Existing balances, spending and saves are untouched.",
     kCoinChoices, "ASTROHYBRID_CHEAT_COIN_MULTIPLIER"},
};
static_assert(std::size(kCheats) == kCheatCount);

constexpr bool CheatsInOrder() {
    for (size_t i = 0; i < kCheatCount; ++i) {
        if (Index(kCheats[i].cheat) != i) return false;
    }
    return true;
}
static_assert(CheatsInOrder());

// Display order in the launcher and F10 menu; internal Cheat enum values and bitmasks stay stable.
inline constexpr std::array<Cheat, kCheatCount> kDisplayOrder = {
    Cheat::InfiniteHealth,
    Cheat::InfiniteGlide,
    Cheat::JumpHeight,
    Cheat::MovementSpeed,
    Cheat::CoinMultiplier,
};

constexpr Cheat CheatAtRow(size_t row) {
    return kDisplayOrder[row];
}

constexpr const CheatInfo& Info(Cheat cheat) {
    return kCheats[Index(cheat)];
}

constexpr int OffValue(Cheat cheat) {
    return Info(cheat).choices[0].value;
}

constexpr const char* OffSaved(Cheat cheat) {
    return Info(cheat).choices[0].saved;
}

constexpr bool IsToggle(Cheat cheat) {
    return Info(cheat).choices.data() == kOffOn;
}

constexpr int ChoiceIndex(Cheat cheat, int value) {
    const std::span<const Choice> choices = Info(cheat).choices;
    for (size_t i = 0; i < choices.size(); ++i) {
        if (choices[i].value == value) return static_cast<int>(i);
    }
    return -1;
}

constexpr bool IsListed(Cheat cheat, int value) {
    return ChoiceIndex(cheat, value) >= 0;
}

constexpr int Listed(Cheat cheat, int value) {
    return IsListed(cheat, value) ? value : OffValue(cheat);
}

constexpr int ValueFromSaved(Cheat cheat, std::string_view saved) {
    for (const Choice& choice : Info(cheat).choices) {
        if (saved == choice.saved) return choice.value;
    }
    if (IsToggle(cheat) && (saved == "true" || saved == "on" || saved == "yes")) return 1;
    return OffValue(cheat);
}

constexpr const char* SavedText(Cheat cheat, int value) {
    const int index = ChoiceIndex(cheat, value);
    return Info(cheat).choices[static_cast<size_t>(index < 0 ? 0 : index)].saved;
}

constexpr const char* Label(Cheat cheat, int value) {
    const int index = ChoiceIndex(cheat, value);
    return Info(cheat).choices[static_cast<size_t>(index < 0 ? 0 : index)].label;
}

constexpr bool IsOff(Cheat cheat, int value) {
    return Listed(cheat, value) == OffValue(cheat);
}

constexpr int NextValue(Cheat cheat, int value, int direction) {
    const std::span<const Choice> choices = Info(cheat).choices;
    const int count = static_cast<int>(choices.size());
    int index = ChoiceIndex(cheat, value);
    if (index < 0) index = 0;
    int next = index;
    if (direction == 0) {
        next = (index + 1) % count;
    } else if (direction < 0) {
        next = index > 0 ? index - 1 : 0;
    } else {
        next = index + 1 < count ? index + 1 : count - 1;
    }
    return choices[static_cast<size_t>(next)].value;
}

// What the F10 menu changed. Only a difference from the saved value is kept, so the saved
// value is never altered and a cheat changed back follows the launcher again.
class Session {
public:
    Session() { Reset(); }

    int Effective(Cheat cheat, int saved) const {
        const int changed = changed_[Index(cheat)].load(std::memory_order_relaxed);
        return changed == kFollowsSaved ? Listed(cheat, saved) : changed;
    }

    int Change(Cheat cheat, int saved, int direction) {
        const int next = NextValue(cheat, Effective(cheat, saved), direction);
        changed_[Index(cheat)].store(next == Listed(cheat, saved) ? kFollowsSaved : next,
                                     std::memory_order_relaxed);
        return next;
    }

    bool Overridden(Cheat cheat) const {
        return changed_[Index(cheat)].load(std::memory_order_relaxed) != kFollowsSaved;
    }

    void Set(Cheat cheat, int saved, int value) {
        const int listed = Listed(cheat, value);
        changed_[Index(cheat)].store(listed == Listed(cheat, saved) ? kFollowsSaved : listed,
                                     std::memory_order_relaxed);
    }

    void Reset() {
        for (std::atomic<int>& changed : changed_) {
            changed.store(kFollowsSaved, std::memory_order_relaxed);
        }
    }

private:
    static constexpr int kFollowsSaved = -1;
    std::array<std::atomic<int>, kCheatCount> changed_;
};

// The single gate every reader passes: Online Play, or a cheat without a verified hook on
// this build, is Off.
constexpr int GatedValue(Cheat cheat, int value, bool online_locked, uint32_t supported) {
    return online_locked || (supported & Bit(cheat)) == 0 ? OffValue(cheat) : Listed(cheat, value);
}

struct BuildSupport {
    std::string_view title;
    std::string_view version_prefix;
    uint32_t mask;
};

// PPSA21567 01.019.000 is the build with verified parameter blocks and the coin counter.
// PPSA21564 01.007.000 is recognised but not verified; its cheats stay Off.
inline constexpr BuildSupport kBuilds[] = {
    {"PPSA21567", "01.019", (uint32_t{1} << kCheatCount) - 1u},
    {"PPSA21564", "01.007", 0u},
};

constexpr uint32_t SupportedForBuild(std::string_view title, std::string_view version) {
    for (const BuildSupport& build : kBuilds) {
        if (title != build.title) continue;
        if (version.size() < build.version_prefix.size()) return 0;
        if (version.substr(0, build.version_prefix.size()) != build.version_prefix) return 0;
        return build.mask;
    }
    return 0;
}

// A saved multiplier is stored in tenths (15 = 1.5x). Coin multipliers are stored directly.
constexpr bool HasMultiplier(Cheat cheat) {
    return cheat == Cheat::JumpHeight || cheat == Cheat::MovementSpeed || cheat == Cheat::CoinMultiplier;
}

constexpr float SpeedMultiplier(int value) {
    return static_cast<float>(value) / 10.0f;
}

// Height grows with the square of the launch speed while gravity is constant.
inline float JumpVelocityScale(int value) {
    return std::sqrt(SpeedMultiplier(value));
}

inline int ScaleSpeed(float original, int value) {
    if (value <= 0) return static_cast<int>(std::lround(original));
    return static_cast<int>(std::lround(original * SpeedMultiplier(value)));
}

// A pickup raises the pending coin count (temp) while the balance (total) stays put; the game later
// moves temp into total. Anything else that changes either counter is not a pickup.
inline constexpr int kMaxCoinPickup = 100;
inline constexpr int kCoinCap = 99999;

constexpr bool IsCoinPickup(int previous_total, int previous_temp, int total, int temp) {
    return total == previous_total && temp > previous_temp && temp - previous_temp <= kMaxCoinPickup;
}

// Extra pending coins for a pickup of `delta` at `multiplier`, kept so that total + temp stays within
// the game's own cap. Returns 0 for Off, a non-pickup or a full balance.
constexpr int ExtraPendingCoins(int total, int temp, int delta, int multiplier, int cap = kCoinCap) {
    if (delta <= 0 || multiplier <= 1 || total < 0 || temp < 0) return 0;
    const int64_t room = static_cast<int64_t>(cap) - total - temp;
    if (room <= 0) return 0;
    const int64_t wanted = static_cast<int64_t>(delta) * (multiplier - 1);
    return static_cast<int>(wanted < room ? wanted : room);
}
constexpr uint32_t ParamHash(std::string_view name) {
    uint32_t hash = 0x811c9dc5u;
    for (const char c : name) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 0x01000193u;
    }
    return hash;
}

inline constexpr uint32_t kHeroHash = ParamHash("Hero");
inline constexpr uint32_t kMoveHash = ParamHash("Move");
inline constexpr uint32_t kSpeedHash = ParamHash("Speed");
inline constexpr uint32_t kBaseSpeedHash = ParamHash("BaseSpeed");
inline constexpr uint32_t kMaxSpeedHash = ParamHash("MaxSpeed");
inline constexpr uint32_t kJumpHash = ParamHash("Jump");
inline constexpr uint32_t kHeightMinHash = ParamHash("HeightMin");
inline constexpr uint32_t kHeightMaxHash = ParamHash("HeightMax");
inline constexpr uint32_t kMaxSpeedYHash = ParamHash("MaxSpeedY");
inline constexpr uint32_t kHoverHash = ParamHash("Hover");
inline constexpr uint32_t kMaxDurationHash = ParamHash("MaxDuration");
inline constexpr uint32_t kContinuousHash = ParamHash("Continuous");
inline constexpr uint32_t kDebugHash = ParamHash("Debug");
inline constexpr uint32_t kInvincibleHash = ParamHash("Invincible");

// Code of PPSA21567 01.019.000 (PE image base 0x3f0000) that must be present before any global
// is read: the stores/loads of the parameter roots, the coin counter access and the param getter.
struct ImageBytes {
    const char* name;
    uint32_t rva;
    std::span<const uint8_t> bytes;
    uint32_t global_rva;  // RIP-relative target of the 7-byte instruction, 0 when none
};

inline constexpr uint8_t kStoreR14[] = {0x4c, 0x89, 0x35};
inline constexpr uint8_t kStoreRbx[] = {0x48, 0x89, 0x1d};
inline constexpr uint8_t kLoadRax[] = {0x48, 0x8b, 0x05};
inline constexpr uint8_t kCoinCounterLoad[] = {0x48, 0x8b, 0x80, 0x28, 0x01, 0x00, 0x00};
inline constexpr uint8_t kStoreCoins[] = {0x89, 0xf2, 0x8b, 0x77, 0x04, 0x89, 0xf0, 0x29, 0xd0, 0x7d, 0x0e};
inline constexpr uint8_t kParamGetter[] = {
    0xf6, 0x40, 0x25, 0x01, 0x75, 0x35, 0x48, 0x8b, 0x48, 0x08, 0x48, 0x85, 0xc9, 0x74, 0x2c, 0x80,
    0x79, 0x22, 0x01, 0x75, 0x26, 0x48, 0x8b, 0x49, 0x28, 0x48, 0x85, 0xc9, 0x74, 0x1d, 0x48, 0x8b,
    0x59, 0x30, 0x48, 0x85, 0xdb, 0x74, 0x14, 0x8b, 0x48, 0x18, 0x0f, 0x1f, 0x00, 0x39, 0x4b, 0x18,
    0x74, 0x18, 0x48, 0x8b, 0x5b, 0x10, 0x48, 0x85, 0xdb, 0x75, 0xf2, 0x48, 0x89, 0xc3, 0xc5, 0xfa,
    0x10, 0x43, 0x28};

inline constexpr uint8_t kStoreMember50[] = {0x4c, 0x89, 0x73, 0x50};
inline constexpr uint8_t kStoreMember60[] = {0x4c, 0x89, 0x73, 0x60};
inline constexpr uint8_t kStoreMember70[] = {0x4c, 0x89, 0x73, 0x70};
inline constexpr uint8_t kStoreMember78[] = {0x4c, 0x89, 0x73, 0x78};
inline constexpr uint8_t kStoreMember80[] = {0x4c, 0x89, 0xb3, 0x80, 0x00, 0x00, 0x00};
inline constexpr uint8_t kFloatNodeKind[] = {0xb9, 0x08, 0x00, 0x00, 0x00, 0x41, 0xb8, 0x08, 0x00, 0x00, 0x00};
inline constexpr uint8_t kBoolNodeKind[] = {0xb9, 0x04, 0x00, 0x00, 0x00, 0x41, 0xb8, 0x08, 0x00, 0x00, 0x00};
inline constexpr uint8_t kHoverDurationGetter[] = {0x48, 0x8b, 0x05, 0x4c, 0xd7, 0x0f, 0x09, 0x48, 0x8b, 0x40, 0x70};
inline constexpr uint8_t kHoverContinuousGetter[] = {0x48, 0x8b, 0x05, 0x5c, 0xd6, 0x0f, 0x09, 0x48, 0x8b, 0x40, 0x50};
inline constexpr uint8_t kSpeedBaseGetter[] = {0x48, 0x8b, 0x05, 0x0c, 0xdc, 0xf1, 0x0a, 0x48, 0x8b, 0x40, 0x50, 0xf6, 0x40, 0x25, 0x01};
inline constexpr uint8_t kSpeedMaxGetter[] = {0x48, 0x8b, 0x05, 0x5c, 0x4c, 0x1b, 0x09, 0x48, 0x8b, 0x40, 0x60, 0xf6, 0x40, 0x25, 0x01};
inline constexpr uint8_t kJumpHeightMinGetter[] = {0x48, 0x8b, 0x05, 0x2c, 0x24, 0xe1, 0x0a, 0x48, 0x8b, 0x40, 0x60, 0xf6, 0x40, 0x25, 0x01};
inline constexpr uint8_t kJumpHeightMaxGetter[] = {0x48, 0x8b, 0x05, 0x3c, 0x23, 0xe1, 0x0a, 0x48, 0x8b, 0x40, 0x70, 0xf6, 0x40, 0x25, 0x01};
inline constexpr uint8_t kJumpMaxSpeedYGetter[] = {0x48, 0x8b, 0x05, 0x9c, 0xf1, 0x11, 0x09, 0x48, 0x8b, 0x80, 0x80, 0x00, 0x00, 0x00, 0xf6};
inline constexpr uint8_t kInvincibleChain[] = {0x48, 0x8b, 0x80, 0x08, 0x31, 0x00, 0x00, 0x48, 0x8b, 0x80, 0x80, 0x02, 0x00, 0x00, 0xf6, 0x40, 0x25, 0x01};
inline constexpr uint8_t kGameFnv1a[] = {0xb8, 0xc5, 0x9d, 0x1c, 0x81, 0x48, 0x85, 0xf6, 0x74, 0x1a, 0x31, 0xc9, 0x0f, 0x1f, 0x40, 0x00, 0x0f, 0xb6, 0x14, 0x0f, 0x48, 0xff, 0xc1, 0x31, 0xc2, 0x69, 0xc2, 0x93, 0x01, 0x00, 0x01, 0x48, 0x39, 0xce, 0x75, 0xec, 0xc3};
inline constexpr uint8_t kNodeIdAndHash[] = {0x89, 0x43, 0x18, 0xe8, 0xde, 0x0d, 0xd8, 0xff, 0x89, 0x43, 0x1c, 0x5b, 0x41, 0x5c};
inline constexpr uint8_t kNodeKindStore[] = {0x88, 0x4f, 0x22, 0x44, 0x88, 0x47, 0x23, 0xc6, 0x47, 0x24, 0x00, 0x80};
inline constexpr uint32_t kHeroRva = 0x0f2a8488u;
inline constexpr uint32_t kHeroMoveRva = 0x0f2a85e8u;
inline constexpr uint32_t kHeroSpeedRva = 0x0f2a8628u;
inline constexpr uint32_t kHeroJumpRva = 0x0f2a8828u;
inline constexpr uint32_t kHoverRva = 0x0f2a8918u;
inline constexpr uint32_t kGameManagerRva = 0x0f363078u;
inline constexpr uint32_t kImageSize = 0x107b3000u;

inline constexpr ImageBytes kImageChecks[] = {
    {"Hero global store", 0x01d14e26u, kStoreRbx, kHeroRva},
    {"Hero Move global store", 0x01d233b6u, kStoreR14, kHeroMoveRva},
    {"Hero Speed global store", 0x01d35230u, kStoreR14, kHeroSpeedRva},
    {"Hero Jump global store", 0x01d233f7u, kStoreR14, kHeroJumpRva},
    {"Hover global store", 0x04629fe1u, kStoreR14, kHoverRva},
    {"GameManager global load", 0x05d15facu, kLoadRax, kGameManagerRva},
    {"CoinCounter manager offset", 0x05d15fb3u, kCoinCounterLoad, 0},
    {"CoinCounter StoreCoins", 0x05971c30u, kStoreCoins, 0},
    {"Param getter", 0x0660d8b3u, kParamGetter, 0},
    {"Game hash is FNV-1a 32", 0x00010140u, kGameFnv1a, 0},
    {"Node id at +0x18, hash at +0x1c", 0x0028f35au, kNodeIdAndHash, 0},
    {"Node kind at +0x22", 0x0028f22fu, kNodeKindStore, 0},
    {"Speed.BaseSpeed member", 0x01d36bbau, kStoreMember50, 0},
    {"Speed.MaxSpeed member", 0x01d36c39u, kStoreMember60, 0},
    {"Jump.HeightMin member", 0x01d43d99u, kStoreMember60, 0},
    {"Jump.HeightMax member", 0x01d43e14u, kStoreMember70, 0},
    {"Jump.MaxSpeedY member", 0x01d43e8fu, kStoreMember80, 0},
    {"Hover.Continuous member", 0x01d48ebau, kStoreMember50, 0},
    {"Hover.MaxDuration member", 0x01d48fb0u, kStoreMember70, 0},
    {"Debug.Invincible member", 0x01d24bd2u, kStoreMember78, 0},
    {"Speed.BaseSpeed float node", 0x01d36b83u, kFloatNodeKind, 0},
    {"Jump.HeightMin float node", 0x01d43d62u, kFloatNodeKind, 0},
    {"Hover.Continuous bool node", 0x01d48e92u, kBoolNodeKind, 0},
    {"Debug.Invincible bool node", 0x01d24bb5u, kBoolNodeKind, 0},
    {"Hover.MaxDuration getter", 0x061ab1c5u, kHoverDurationGetter, 0},
    {"Hover.Continuous getter", 0x061ab2b5u, kHoverContinuousGetter, 0},
    {"Speed.BaseSpeed getter", 0x0438aa15u, kSpeedBaseGetter, 0},
    {"Speed.MaxSpeed getter", 0x060f39c5u, kSpeedMaxGetter, 0},
    {"Jump.HeightMin getter", 0x044963f5u, kJumpHeightMinGetter, 0},
    {"Jump.HeightMax getter", 0x044964e5u, kJumpHeightMaxGetter, 0},
    {"Jump.MaxSpeedY getter", 0x06189685u, kJumpMaxSpeedYGetter, 0},
    {"IsInvincible slot chain", 0x04d4fbf4u, kInvincibleChain, 0},
};

// Checks one entry against image bytes; `code` holds at least bytes.size() (7 for a global).
constexpr bool ImageBytesMatch(const ImageBytes& check, const uint8_t* code, size_t size) {
    const size_t needed = check.global_rva != 0 ? 7 : check.bytes.size();
    if (code == nullptr || size < needed) return false;
    for (size_t i = 0; i < check.bytes.size(); ++i) {
        if (code[i] != check.bytes[i]) return false;
    }
    if (check.global_rva == 0) return true;
    const int32_t displacement = static_cast<int32_t>(
        static_cast<uint32_t>(code[3]) | (static_cast<uint32_t>(code[4]) << 8) |
        (static_cast<uint32_t>(code[5]) << 16) | (static_cast<uint32_t>(code[6]) << 24));
    return static_cast<int64_t>(check.rva) + 7 + displacement == static_cast<int64_t>(check.global_rva);
}

inline constexpr char kRuntimeId[] = "AstroHybridCheatRuntime/3";
inline constexpr char kMenuTitle[] = "CHEATS";
inline constexpr char kMenuNote[] = "Not saved to the launcher";
inline constexpr char kMenuHelp[] = "Changes apply only to this session. F10 closes.";
inline constexpr char kUnavailable[] = "Unavailable";

} // namespace astro::cheats
