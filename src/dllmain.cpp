// goh_coop.asi - entry point. Loaded by the Miles Sound System from binaries\x64\mss\.
#include <windows.h>

#include "log.h"
#include "game/game.h"
#include "overlay.h"
#include "version_guard.h"

#include <cstdio>
#include <filesystem>



namespace {

void LogEnvironment() {
  FILETIME created, exited, kernel, user, now;
  GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
  GetSystemTimeAsFileTime(&now);
  const auto ticks = [](FILETIME f) { return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
  goh::log::Writef("loaded %.2f s after process start", static_cast<double>(ticks(now) - ticks(created)) / 1e7);
  for (const wchar_t* mod : {L"d3d11.dll", L"dxgi.dll", L"steam_api64.dll", L"gameoverlayrenderer64.dll",
                             L"mss64.dll", L"ReShade64.dll", L"dxgi_reshade.dll"}) {
    if (GetModuleHandleW(mod)) {
      char name[64];
      WideCharToMultiByte(CP_UTF8, 0, mod, -1, name, sizeof(name), nullptr, nullptr);
      goh::log::Writef("  module present: %s", name);
    }
  }
}

// Patch day: the game was updated and this build no longer matches. Say so once per game build
// (a topmost notice; the game keeps starting behind it), instead of silently doing nothing.
void PatchDayNotice(const goh::version::Result& guard) {
  if (!guard.gameClient || goh::log::Dir().empty()) return;
  const std::filesystem::path ack = goh::log::Dir() / L"version_notice.txt";
  char seen[80] = {};
  if (FILE* f = _wfopen(ack.c_str(), L"rb")) {
    fread(seen, 1, sizeof(seen) - 1, f);
    fclose(f);
  }
  if (guard.sha256 == seen) return;
  if (FILE* f = _wfopen(ack.c_str(), L"wb")) {
    fwrite(guard.sha256.data(), 1, guard.sha256.size(), f);
    fclose(f);
  }
  MessageBoxW(nullptr,
              L"Conquest MP is switched off for now.\n\n"
              L"This version of the mod was made for game version " TEXT(GOH_TARGET_BUILD_W)
              L", and the game has been updated since. The game runs normally without the mod.\n\n"
              L"When a Conquest MP update for this game version is out, run goh_coop_setup.exe again. It downloads the newest version by itself.",
              L"Conquest MP (goh_coop)", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}

DWORD WINAPI InitThread(LPVOID) {
  goh::log::Init();
  goh::log::Write("goh_coop " GOH_COOP_VERSION " loaded");
  LogEnvironment();

  auto guard = goh::version::Check();
  goh::log::Write(guard.reason);
  if (!guard.ok) {
    goh::log::Write("DISABLED: no hooks installed, the game runs unmodified");
    PatchDayNotice(guard);
    return 0;
  }
  if (!goh::overlay::Install()) {
    goh::log::Write("DISABLED: overlay install failed, the game runs unmodified");
    return 0;
  }
  goh::game::Install();  // after overlay::Install (MinHook initialised there)
  return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  switch (reason) {
    case DLL_PROCESS_ATTACH: {
      DisableThreadLibraryCalls(instance);
      // Pin ourselves: Miles may FreeLibrary .asi files that don't export RIB_Main, and our hooks
      // must never point into unloaded code.
      HMODULE pinned = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                         reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
      // Keep DllMain minimal (loader lock); do real work on a thread.
      if (HANDLE h = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr)) CloseHandle(h);
      break;
    }
    case DLL_PROCESS_DETACH:
      if (reserved) goh::overlay::OnProcessExit();  // process exit (the only way we unload: we're pinned)
      goh::log::Write("goh_coop unloaded (process exit)");
      goh::log::Shutdown();
      break;
  }
  return TRUE;
}
