#pragma once
// Low-level memory helpers: guarded reads, AOB scanning and MSVC RTTI lookups inside call_to_arms.exe.
#include <cstddef>
#include <cstdint>
#include <string>

namespace goh::mem {

struct Section {
  uintptr_t begin = 0, end = 0;
  bool Contains(uintptr_t a, size_t n = 1) const { return a >= begin && a + n <= end; }
};

struct Module {
  uintptr_t base = 0;
  Section text, rdata, data;
};

// Parses the exe's PE headers once (the running exe, or the module passed to UseModuleForTesting first).
const Module& Exe();
void UseModuleForTesting(void* base);

// Copies n bytes, returning false instead of crashing on an access violation.
bool SafeCopy(void* dst, const void* src, size_t n);

template <typename T>
bool Read(uintptr_t addr, T& out) {
  return addr != 0 && SafeCopy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
}
template <typename T>
T ReadOr(uintptr_t addr, T fallback) {
  T v{};
  return Read(addr, v) ? v : fallback;
}

// Reads an MSVC std::string (x64 layout: 16-byte SSO buffer/pointer, size at +0x10, capacity at +0x18).
bool ReadStdString(uintptr_t addr, std::string& out, size_t maxLen = 256);

// IDA-style pattern ("48 8b ?? 05"). Returns every match in .text (up to maxHits).
size_t FindPattern(const char* pattern, uintptr_t* hits, size_t maxHits);
// Exactly one match or 0.
uintptr_t FindUnique(const char* pattern);

// Resolves the target of a rel32 CALL/JMP (E8/E9) at addr, or of a RIP-relative operand whose rel32
// starts at addr + dispOffset and whose instruction ends at addr + insnLen.
uintptr_t RelTarget(uintptr_t addr, int dispOffset = 1, int insnLen = 5);

// Primary vtable (the one whose complete-object-locator has offset 0) of the class with the given
// RTTI mangled name, e.g. ".?AVeGUI_PageDynamicCampaign@GUI2@@". 0 if not found.
uintptr_t FindVtable(const char* mangledName);

// RTTI mangled class name of a polymorphic object (e.g. ".?AVeGame@GamePlay@Multiplayer@@"), or "" if the
// pointer does not look like an object of this module.
std::string ClassNameOf(uintptr_t object);

}  // namespace goh::mem
