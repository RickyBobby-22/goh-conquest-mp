#include "version_guard.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <filesystem>
#include <vector>

#include "log.h"

namespace goh::version {
namespace {

std::string Sha256File(const std::wstring& path, unsigned long long& size_out) {
  size_out = 0;
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (f == INVALID_HANDLE_VALUE) return {};
  LARGE_INTEGER sz{};
  GetFileSizeEx(f, &sz);
  size_out = static_cast<unsigned long long>(sz.QuadPart);

  std::string hex;
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
      BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
    std::vector<unsigned char> buf(1 << 20);
    DWORD read = 0;
    bool ok = true;
    while (ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr) && read > 0) {
      if (!BCRYPT_SUCCESS(BCryptHashData(hash, buf.data(), read, 0))) { ok = false; break; }
    }
    unsigned char digest[32];
    if (ok && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0))) {
      char tmp[3];
      for (unsigned char b : digest) { std::snprintf(tmp, sizeof(tmp), "%02X", b); hex += tmp; }
    }
  }
  if (hash) BCryptDestroyHash(hash);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  CloseHandle(f);
  return hex;
}

}  // namespace

Result Check() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  std::filesystem::path exe(std::wstring(buf, n));
  log::Write("host exe: " + exe.string());

  auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
  auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  log::Writef("PE timestamp 0x%08X, SizeOfImage 0x%X", nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);

  std::wstring name = exe.filename().wstring();
  if (_wcsicmp(name.c_str(), L"call_to_arms.exe") != 0) {
    return {false, "not the game client (" + exe.filename().string() + ")"};
  }

  unsigned long long size = 0;
  std::string sha = Sha256File(exe.wstring(), size);
  log::Writef("exe size %llu, sha256 %s", size, sha.empty() ? "(failed)" : sha.c_str());
#ifdef GOH_FAKE_PATCH_DAY
  sha = "0000FAKEPATCHDAY";  // dev test build: behave as if the game was updated
#endif
  if (size != kTargetSize || sha != kTargetSha256) {
    return {false,
            std::string("game build mismatch: this goh_coop build targets ") + kTargetBuild +
                ". Update the mod for this game version.",
            true, sha};
  }
  return {true, std::string("game build ") + kTargetBuild + " verified", true, sha};
}

}  // namespace goh::version
