#include "game/mem.h"

#include <windows.h>

#include <cstring>
#include <vector>

namespace goh::mem {

namespace {
void* g_testBase = nullptr;
}
void UseModuleForTesting(void* base) { g_testBase = base; }

const Module& Exe() {
  static const Module m = [] {
    Module r;
    r.base = reinterpret_cast<uintptr_t>(g_testBase ? g_testBase : GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(r.base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(r.base + dos->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
      char name[9] = {};
      std::memcpy(name, sec->Name, 8);
      Section s{r.base + sec->VirtualAddress, r.base + sec->VirtualAddress + sec->Misc.VirtualSize};
      if (!std::strcmp(name, ".text")) r.text = s;
      else if (!std::strcmp(name, ".rdata")) r.rdata = s;
      else if (!std::strcmp(name, ".data")) r.data = s;
    }
    return r;
  }();
  return m;
}

bool SafeCopy(void* dst, const void* src, size_t n) {
  __try {
    std::memcpy(dst, src, n);
    return true;
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

bool ReadStdString(uintptr_t addr, std::string& out, size_t maxLen) {
  struct Raw {
    union {
      char buf[16];
      const char* ptr;
    };
    uint64_t size, cap;
  } raw{};
  if (!Read(addr, raw) || raw.size > maxLen || raw.cap < raw.size) return false;
  out.resize(raw.size);
  if (raw.size == 0) return true;
  const void* p = raw.cap > 15 ? static_cast<const void*>(raw.ptr) : static_cast<const void*>(raw.buf);
  if (raw.cap > 15) return SafeCopy(out.data(), p, raw.size);
  std::memcpy(out.data(), raw.buf, raw.size);
  return true;
}

namespace {
bool ParsePattern(const char* p, std::vector<int>& out) {
  out.clear();
  while (*p) {
    if (*p == ' ') { ++p; continue; }
    if (p[0] == '?') {
      out.push_back(-1);
      p += (p[1] == '?') ? 2 : 1;
      continue;
    }
    auto hex = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    int hi = hex(p[0]), lo = p[1] ? hex(p[1]) : -1;
    if (hi < 0 || lo < 0) return false;
    out.push_back(hi * 16 + lo);
    p += 2;
  }
  return !out.empty();
}
}  // namespace

size_t FindPattern(const char* pattern, uintptr_t* hits, size_t maxHits) {
  std::vector<int> pat;
  if (!ParsePattern(pattern, pat)) return 0;
  const Section& t = Exe().text;
  const auto* b = reinterpret_cast<const uint8_t*>(t.begin);
  const size_t n = t.end - t.begin, m = pat.size();
  size_t found = 0;
  for (size_t i = 0; i + m <= n; ++i) {
    if (pat[0] >= 0 && b[i] != pat[0]) continue;
    size_t j = 1;
    for (; j < m; ++j)
      if (pat[j] >= 0 && b[i + j] != pat[j]) break;
    if (j == m) {
      if (found < maxHits) hits[found] = t.begin + i;
      ++found;
    }
  }
  return found;
}

uintptr_t FindUnique(const char* pattern) {
  uintptr_t hit = 0;
  return FindPattern(pattern, &hit, 1) == 1 ? hit : 0;
}

uintptr_t RelTarget(uintptr_t addr, int dispOffset, int insnLen) {
  int32_t rel = 0;
  if (!Read(addr + dispOffset, rel)) return 0;
  return addr + insnLen + rel;
}

namespace {
#pragma pack(push, 4)
struct CompleteObjectLocator {
  uint32_t signature;  // 1 on x64
  uint32_t offset;     // offset of this vtable in the complete object
  uint32_t cdOffset;
  uint32_t typeDescriptor;  // RVA
  uint32_t classDescriptor;  // RVA
  uint32_t self;  // RVA of this locator
};
#pragma pack(pop)

uintptr_t FindBytes(const Section& s, const void* needle, size_t n, size_t align) {
  for (uintptr_t a = (s.begin + align - 1) & ~(align - 1); a + n <= s.end; a += align)
    if (!std::memcmp(reinterpret_cast<const void*>(a), needle, n)) return a;
  return 0;
}
}  // namespace

uintptr_t FindVtable(const char* mangledName) {
  const Module& m = Exe();
  const size_t len = std::strlen(mangledName) + 1;  // include the terminator
  // Type descriptors live in .data: {vftable*, spare*, char name[]}.
  uintptr_t name = 0;
  for (uintptr_t a = m.data.begin; a + len <= m.data.end; a += 8) {  // names are 8-aligned (+0x10 in an 8-aligned TD)
    if (!std::memcmp(reinterpret_cast<const void*>(a), mangledName, len)) { name = a; break; }
  }
  if (!name) return 0;
  const uint32_t tdRva = static_cast<uint32_t>(name - 0x10 - m.base);
  // Find the complete object locator with offset 0 pointing at it.
  for (uintptr_t a = m.rdata.begin; a + sizeof(CompleteObjectLocator) <= m.rdata.end; a += 4) {
    auto* col = reinterpret_cast<const CompleteObjectLocator*>(a);
    if (col->typeDescriptor != tdRva || col->signature != 1 || col->offset != 0) continue;
    if (col->self != static_cast<uint32_t>(a - m.base)) continue;
    // The vtable's meta pointer (vtable[-1]) points at the locator.
    const uint64_t colPtr = a;
    uintptr_t meta = FindBytes(m.rdata, &colPtr, sizeof(colPtr), 8);
    if (meta) return meta + 8;
  }
  return 0;
}

std::string ClassNameOf(uintptr_t object) {
  const Module& m = Exe();
  uintptr_t vtbl = 0, colAddr = 0;
  if (!Read(object, vtbl) || !m.rdata.Contains(vtbl)) return {};
  if (!Read(vtbl - 8, colAddr) || !m.rdata.Contains(colAddr, sizeof(CompleteObjectLocator))) return {};
  CompleteObjectLocator col{};
  if (!Read(colAddr, col) || col.signature != 1) return {};
  const uintptr_t nameAddr = m.base + col.typeDescriptor + 0x10;
  if (!m.data.Contains(nameAddr, 4)) return {};
  char buf[160] = {};
  if (!SafeCopy(buf, reinterpret_cast<const void*>(nameAddr), sizeof(buf) - 1)) return {};
  return buf;
}

}  // namespace goh::mem
