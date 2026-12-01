// Safe reads and walks over the game's parameter tree. The runtime and the headless tests share this
// code; no OS calls live here.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace astro::cheats {

struct ParamMemory {
    void* user = nullptr;
    bool (*readable)(void*, uintptr_t, size_t) = nullptr;
    bool (*writable)(void*, uintptr_t, size_t) = nullptr;
    bool (*read)(void*, uintptr_t, void*, size_t) = nullptr;
    bool (*write)(void*, uintptr_t, const void*, size_t) = nullptr;
};

enum class ParamKind : uint8_t { Group = 1, Bool = 4, Float = 8 };

// Node layout of PPSA21567 01.019.000. Only a group owns the child list at +0x30/+0x38; a float
// node keeps its value, limits and step there instead, and a bool node is only 0x28 bytes long.
inline constexpr size_t kParamParent = 0x08;
inline constexpr size_t kParamNext = 0x10;
inline constexpr size_t kParamId = 0x18;
inline constexpr size_t kParamHash = 0x1c;
inline constexpr size_t kParamKind = 0x22;
inline constexpr size_t kParamFlags = 0x25;
inline constexpr size_t kParamBoolValue = 0x26;
inline constexpr size_t kParamValue = 0x28;
inline constexpr size_t kParamOverrideGroup = 0x28;
inline constexpr size_t kParamFirstChild = 0x30;
inline constexpr size_t kParamLastChild = 0x38;
inline constexpr size_t kParamMinNodeSize = 0x28;
inline constexpr uint8_t kParamPinned = 0x01;
inline constexpr int kParamMaxDepth = 8;
inline constexpr int kParamMaxVisits = 4096;

struct ParamHeader {
    uint32_t hash = 0;
    uint8_t kind = 0;
    uintptr_t parent = 0;
    uintptr_t next = 0;
    uintptr_t first = 0;
    uintptr_t last = 0;
};

template <typename T>
inline bool ReadParamField(const ParamMemory& memory, uintptr_t address, T* value) {
    if (memory.read == nullptr || memory.readable == nullptr || address == 0) return false;
    return memory.readable(memory.user, address, sizeof(T)) &&
           memory.read(memory.user, address, value, sizeof(T));
}

inline bool ValidNodePointer(const ParamMemory& memory, uintptr_t pointer) {
    if (pointer == 0) return true;
    if ((pointer & 7u) != 0 || memory.readable == nullptr) return false;
    return memory.readable(memory.user, pointer, kParamMinNodeSize);
}

// Reads the fields every node has; the child list only of a group.
inline bool ReadParamHeader(const ParamMemory& memory, uintptr_t address, ParamHeader* header) {
    if (address == 0 || (address & 7u) != 0 || header == nullptr) return false;
    ParamHeader result;
    if (!ReadParamField(memory, address + kParamParent, &result.parent) ||
        !ReadParamField(memory, address + kParamNext, &result.next) ||
        !ReadParamField(memory, address + kParamHash, &result.hash) ||
        !ReadParamField(memory, address + kParamKind, &result.kind)) {
        return false;
    }
    if (!ValidNodePointer(memory, result.parent) || !ValidNodePointer(memory, result.next)) return false;
    if (result.kind == static_cast<uint8_t>(ParamKind::Group)) {
        if (!ReadParamField(memory, address + kParamFirstChild, &result.first) ||
            !ReadParamField(memory, address + kParamLastChild, &result.last) ||
            !ValidNodePointer(memory, result.first) || !ValidNodePointer(memory, result.last)) {
            return false;
        }
    }
    *header = result;
    return true;
}

inline bool ValidParamHeader(const ParamMemory& memory, uintptr_t address, ParamHeader* header) {
    return ReadParamHeader(memory, address, header);
}

inline bool IsGroup(const ParamHeader& header) {
    return header.kind == static_cast<uint8_t>(ParamKind::Group);
}

struct ParamWalk {
    const ParamMemory& memory;
    int visits = 0;

    bool Find(uintptr_t root, uint32_t wanted, uintptr_t* found) {
        if (found == nullptr) return false;
        *found = 0;
        return Visit(root, wanted, found, 0);
    }

    bool FindChild(uintptr_t root, uint32_t parent, uint32_t child, uintptr_t* found) {
        if (found == nullptr) return false;
        *found = 0;
        return VisitPair(root, parent, child, found, 0);
    }

private:
    bool Visit(uintptr_t address, uint32_t wanted, uintptr_t* found, int depth) {
        if (address == 0 || depth > kParamMaxDepth || visits++ >= kParamMaxVisits) return false;
        ParamHeader header;
        if (!ReadParamHeader(memory, address, &header)) return false;
        if (header.hash == wanted) {
            *found = address;
            return true;
        }
        return IsGroup(header) && VisitChildren(address, header, wanted, found, depth);
    }

    bool VisitChildren(uintptr_t group, const ParamHeader& header, uint32_t wanted, uintptr_t* found,
                       int depth) {
        uintptr_t child = header.first;
        for (int i = 0; child != 0 && i < kParamMaxVisits; ++i) {
            ParamHeader child_header;
            if (!ReadParamHeader(memory, child, &child_header) || child_header.parent != group) return false;
            if (Visit(child, wanted, found, depth + 1)) return true;
            if (child_header.next == child) return false;
            child = child_header.next;
        }
        return false;
    }

    bool VisitPair(uintptr_t address, uint32_t parent, uint32_t child, uintptr_t* found, int depth) {
        if (address == 0 || depth > kParamMaxDepth || visits++ >= kParamMaxVisits) return false;
        ParamHeader header;
        if (!ReadParamHeader(memory, address, &header) || !IsGroup(header)) return false;
        if (header.hash == parent) {
            ParamWalk nested{memory};
            if (nested.Find(address, child, found) && *found != address) return true;
        }
        uintptr_t next = header.first;
        for (int i = 0; next != 0 && i < kParamMaxVisits; ++i) {
            ParamHeader child_header;
            if (!ReadParamHeader(memory, next, &child_header) || child_header.parent != address) return false;
            if (IsGroup(child_header) && VisitPair(next, parent, child, found, depth + 1)) return true;
            if (child_header.next == next) return false;
            next = child_header.next;
        }
        return false;
    }
};

// The node whose value the game's inlined getter reads: an unpinned node under a group that
// carries an override list yields the override child with the same id and kind
// (PPSA21567 01.019.000, float getter 0x69fd8b3, bool getter 0x513fc02).
inline uintptr_t EffectiveParamNode(const ParamMemory& memory, uintptr_t node) {
    if (node == 0 || (node & 7u) != 0) return 0;
    uint8_t flags = 0;
    if (!ReadParamField(memory, node + kParamFlags, &flags)) return 0;
    if ((flags & kParamPinned) != 0) return node;
    uintptr_t parent = 0;
    uint8_t parent_kind = 0;
    if (!ReadParamField(memory, node + kParamParent, &parent) || parent == 0 || (parent & 7u) != 0 ||
        !ReadParamField(memory, parent + kParamKind, &parent_kind) ||
        parent_kind != static_cast<uint8_t>(ParamKind::Group)) {
        return node;
    }
    uintptr_t group = 0;
    if (!ReadParamField(memory, parent + kParamOverrideGroup, &group) || group == 0 || (group & 7u) != 0) {
        return node;
    }
    uint32_t id = 0;
    uint8_t kind = 0;
    uintptr_t child = 0;
    if (!ReadParamField(memory, node + kParamId, &id) || !ReadParamField(memory, node + kParamKind, &kind) ||
        !ReadParamField(memory, group + kParamFirstChild, &child)) {
        return 0;
    }
    for (int i = 0; child != 0 && i < kParamMaxVisits; ++i) {
        if ((child & 7u) != 0) return 0;
        uint32_t child_id = 0;
        if (!ReadParamField(memory, child + kParamId, &child_id)) return 0;
        if (child_id == id) {
            uint8_t child_kind = 0;
            if (!ReadParamField(memory, child + kParamKind, &child_kind)) return 0;
            return child_kind == kind ? child : node;
        }
        if (!ReadParamField(memory, child + kParamNext, &child)) return 0;
    }
    return node;
}

// Values are read and written as whole aligned scalars while other game threads read them.
inline bool ReadParamFloat(const ParamMemory& memory, uintptr_t address, float* value) {
    if (value == nullptr || memory.read == nullptr) return false;
    const uintptr_t target = address + kParamValue;
    if (memory.readable != nullptr && memory.user == nullptr) {
        if ((target & 3u) != 0 || !memory.readable(memory.user, target, sizeof(float))) return false;
        *value = std::atomic_ref<float>(*reinterpret_cast<float*>(target)).load(std::memory_order_relaxed);
        return true;
    }
    return memory.read(memory.user, target, value, sizeof(float));
}

inline bool WriteParamFloat(const ParamMemory& memory, uintptr_t address, float value) {
    if (memory.write == nullptr) return false;
    const uintptr_t target = address + kParamValue;
    if (memory.writable != nullptr && memory.user == nullptr) {
        if ((target & 3u) != 0 || !memory.writable(memory.user, target, sizeof(float))) return false;
        std::atomic_ref<float>(*reinterpret_cast<float*>(target)).store(value, std::memory_order_relaxed);
        return true;
    }
    return memory.write(memory.user, target, &value, sizeof(float));
}

inline bool ReadParamBool(const ParamMemory& memory, uintptr_t address, int32_t* value) {
    if (value == nullptr || memory.read == nullptr) return false;
    const uintptr_t target = address + kParamBoolValue;
    uint8_t byte = 0;
    if (memory.readable != nullptr && memory.user == nullptr) {
        if (!memory.readable(memory.user, target, sizeof(uint8_t))) return false;
        byte = std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t*>(target)).load(std::memory_order_relaxed);
    } else if (!memory.read(memory.user, target, &byte, sizeof(byte))) {
        return false;
    }
    if (byte > 1) return false;
    *value = byte;
    return true;
}

inline bool WriteParamBool(const ParamMemory& memory, uintptr_t address, int32_t value) {
    if (memory.write == nullptr || (value != 0 && value != 1)) return false;
    const uintptr_t target = address + kParamBoolValue;
    const uint8_t byte = static_cast<uint8_t>(value);
    if (memory.writable != nullptr && memory.user == nullptr) {
        if (!memory.writable(memory.user, target, sizeof(uint8_t))) return false;
        std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t*>(target)).store(byte, std::memory_order_relaxed);
        return true;
    }
    return memory.write(memory.user, target, &byte, sizeof(byte));
}

} // namespace astro::cheats
