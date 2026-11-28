#include "log.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace goh::log {
namespace {
std::mutex g_mutex;
FILE* g_file = nullptr;
std::filesystem::path g_dir;
}  // namespace

void Init() {
  std::lock_guard lock(g_mutex);
  if (g_file) return;
  PWSTR docs = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) return;
  g_dir = std::filesystem::path(docs) / L"my games" / L"gates of hell" / L"goh_coop";
  CoTaskMemFree(docs);
  std::error_code ec;
  std::filesystem::create_directories(g_dir, ec);
  // Keep the previous session's log so a relaunch doesn't erase it.
  std::filesystem::rename(g_dir / L"goh_coop.log", g_dir / L"goh_coop.prev.log", ec);
  // Shared read so the user can open the log while the game runs.
  g_file = _wfsopen((g_dir / L"goh_coop.log").c_str(), L"w", _SH_DENYWR);
}

void Write(std::string_view msg) {
  std::lock_guard lock(g_mutex);
  if (!g_file) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::fprintf(g_file, "[%02d:%02d:%02d.%03d] [t%05lu] %.*s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
               GetCurrentThreadId(), static_cast<int>(msg.size()), msg.data());
  std::fflush(g_file);
}

void Writef(const char* fmt, ...) {
  char buf[1024];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  Write(buf);
}

void Shutdown() {
  std::lock_guard lock(g_mutex);
  if (g_file) {
    std::fclose(g_file);
    g_file = nullptr;
  }
}

const std::filesystem::path& Dir() { return g_dir; }
}  // namespace goh::log
