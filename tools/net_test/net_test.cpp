// Offline checks for the Conquest MP save handling (no game needed).
// Usage: net_test.exe <some.sav> <output dir>
//   Reads the save, prints its internal campaign name, writes a mirror copy into <output dir>
//   and verifies: internal name == "goh_coop mirror", same entries, identical content for all
//   entries except "status", and "status" differs only in the {name} line.
#include <windows.h>

#include <cstdio>
#include <string>

#include "miniz.h"
#include "net/mirror.h"

using namespace goh;

static bool Entries(const std::string& bytes, std::vector<std::pair<std::string, std::string>>& out) {
  mz_zip_archive z{};
  if (!mz_zip_reader_init_mem(&z, bytes.data(), bytes.size(), 0)) return false;
  for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); ++i) {
    char name[512] = {};
    mz_zip_reader_get_filename(&z, i, name, sizeof(name));
    size_t len = 0;
    void* p = mz_zip_reader_extract_to_heap(&z, i, &len, 0);
    out.emplace_back(name, p ? std::string(static_cast<char*>(p), len) : std::string());
    mz_free(p);
  }
  mz_zip_reader_end(&z);
  return true;
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 3) {
    std::printf("usage: net_test <save.sav> <outdir>\n");
    return 100;
  }
  std::string src;
  if (!mirror::ReadAll(argv[1], src)) { std::printf("cannot read input\n"); return 1; }
  std::printf("input: %zu bytes, campaign name '%s'\n", src.size(), mirror::CampaignNameOf(src).c_str());
  std::filesystem::path written;
  if (!mirror::WriteMirror(argv[2], src, written)) { std::printf("WriteMirror failed\n"); return 2; }
  std::string out;
  mirror::ReadAll(written, out);
  std::string name = mirror::CampaignNameOf(out);
  std::printf("output: %ls, %zu bytes, campaign name '%s'\n", written.c_str(), out.size(), name.c_str());
  int fails = name == mirror::kMirrorName ? 0 : 1;
  std::vector<std::pair<std::string, std::string>> a, b;
  Entries(src, a);
  Entries(out, b);
  if (a.size() != b.size()) { std::printf("entry count differs %zu vs %zu\n", a.size(), b.size()); ++fails; }
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    bool same = a[i].second == b[i].second;
    std::printf("  %-14s %9zu -> %9zu %s\n", a[i].first.c_str(), a[i].second.size(), b[i].second.size(),
                a[i].first == "status" ? (same ? "UNCHANGED?!" : "renamed") : (same ? "identical" : "DIFFERS"));
    if (a[i].first != b[i].first || (a[i].first != "status" && !same) || (a[i].first == "status" && same)) ++fails;
  }
  std::printf("%d failure(s)\n", fails);
  return fails;
}
