#include "net/mirror.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <cstring>
#include <regex>

#include "log.h"
#include "miniz.h"

namespace goh::mirror {

std::filesystem::path CampaignDir(uint64_t steamId) {
  PWSTR docs = nullptr;
  std::filesystem::path p;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) p = docs;
  CoTaskMemFree(docs);
  const uint32_t account = static_cast<uint32_t>(steamId & 0xffffffffull);
  return p / L"my games" / L"gates of hell" / L"profiles" / std::to_wstring(account) / L"campaign";
}

bool ReadAll(const std::filesystem::path& p, std::string& out) {
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  long n = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  out.resize(n > 0 ? static_cast<size_t>(n) : 0);
  size_t got = n > 0 ? std::fread(out.data(), 1, out.size(), f) : 0;
  std::fclose(f);
  return got == out.size();
}

namespace {

const std::regex kNameRe(R"re(\{name "([^"]*)"\})re");

bool ExtractStatus(mz_zip_archive& zip, std::string& status, int& index) {
  index = mz_zip_reader_locate_file(&zip, "status", nullptr, 0);
  if (index < 0) return false;
  size_t len = 0;
  void* p = mz_zip_reader_extract_to_heap(&zip, static_cast<mz_uint>(index), &len, 0);
  if (!p) return false;
  status.assign(static_cast<const char*>(p), len);
  mz_free(p);
  return true;
}

}  // namespace

std::string CampaignNameOf(const std::string& saveBytes) {
  mz_zip_archive zip{};
  if (!mz_zip_reader_init_mem(&zip, saveBytes.data(), saveBytes.size(), 0)) return {};
  std::string status, name;
  int idx = -1;
  if (ExtractStatus(zip, status, idx)) {
    std::smatch m;
    if (std::regex_search(status, m, kNameRe)) name = m[1];
  }
  mz_zip_reader_end(&zip);
  return name;
}

bool WriteMirror(const std::filesystem::path& dir, const std::string& saveBytes, std::filesystem::path& written) {
  mz_zip_archive in{}, out{};
  if (!mz_zip_reader_init_mem(&in, saveBytes.data(), saveBytes.size(), 0)) {
    log::Write("mirror: host save is not a zip");
    return false;
  }
  bool ok = mz_zip_writer_init_heap(&out, 0, saveBytes.size() + 65536) != 0;
  const mz_uint n = mz_zip_reader_get_num_files(&in);
  for (mz_uint i = 0; ok && i < n; ++i) {
    char fname[512] = {};
    mz_zip_reader_get_filename(&in, i, fname, sizeof(fname));
    if (std::strcmp(fname, "status") == 0) {
      std::string status;
      int idx = -1;
      ok = ExtractStatus(in, status, idx);
      if (!ok) break;
      std::string renamed = std::regex_replace(status, kNameRe, std::string("{name \"") + kMirrorName + "\"}",
                                               std::regex_constants::format_first_only);
      if (renamed == status) {
        log::Write("mirror: no {name} in status, refusing to write");
        ok = false;
        break;
      }
      ok = mz_zip_writer_add_mem(&out, "status", renamed.data(), renamed.size(), static_cast<mz_uint>(MZ_DEFAULT_LEVEL)) != 0;
    } else {
      ok = mz_zip_writer_add_from_zip_reader(&out, &in, i) != 0;  // copies the compressed data as is
    }
  }
  void* buf = nullptr;
  size_t size = 0;
  if (ok) ok = mz_zip_writer_finalize_heap_archive(&out, &buf, &size) != 0;
  if (ok) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    written = dir / (std::wstring(kMirrorName, kMirrorName + std::strlen(kMirrorName)) + L".sav");
    std::filesystem::path tmp = written;
    tmp += L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    ok = f && std::fwrite(buf, 1, size, f) == size;
    if (f) std::fclose(f);
    if (ok) {
      std::filesystem::rename(tmp, written, ec);
      ok = !ec;
    }
  }
  mz_zip_writer_end(&out);
  mz_zip_reader_end(&in);
  log::Writef("mirror: %s %ls (%zu bytes)", ok ? "wrote" : "FAILED to write", written.c_str(), size);
  return ok;
}

}  // namespace goh::mirror
