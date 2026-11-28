// goh_coop_setup.exe - installs / updates / uninstalls Conquest MP (goh_coop).
//
// The release zip holds this exe next to a payload\ folder with our own files only: the DLL,
// mod.info, the localization file and the layout fragments we insert. The game's own layout
// files are read from the player's install (resource\interface\interface.pak) and patched here,
// so no game files are redistributed and the patch always applies to the current game version.
//
// Usage:  goh_coop_setup.exe                      interactive (message boxes)
//         goh_coop_setup.exe --install   [--game <dir>] [--quiet]
//         goh_coop_setup.exe --uninstall [--game <dir>] [--quiet]
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "miniz.h"
#include "version_guard.h"

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kTitle[] = L"Conquest MP (goh_coop) setup";
constexpr const char* kModVersion = GOH_COOP_VERSION;
bool g_quiet = false;
std::wstring g_log;

std::wstring W(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

void Log(const std::wstring& line) {
  g_log += line + L"\n";
  if (g_quiet) std::fwprintf(stdout, L"%ls\n", line.c_str());
}

int Ask(const std::wstring& text, UINT flags) {
  if (g_quiet) return IDYES;
  return MessageBoxW(nullptr, text.c_str(), kTitle, flags | MB_SETFOREGROUND);
}

void Tell(const std::wstring& text, UINT icon = MB_ICONINFORMATION) {
  Log(text);
  if (!g_quiet) MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | icon | MB_SETFOREGROUND);
}

bool ReadFileBytes(const fs::path& p, std::string& out) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

bool WriteFileBytes(const fs::path& p, const std::string& data) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f.write(data.data(), static_cast<std::streamsize>(data.size()));
  return static_cast<bool>(f);
}

// ---------------------------------------------------------------------------------------------
// Finding the game: Steam's library folders, else ask.
// ---------------------------------------------------------------------------------------------
std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value) {
  wchar_t buf[1024];
  DWORD size = sizeof(buf);
  if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
  return buf;
}

// All "path" values in steamapps\libraryfolders.vdf (plus Steam's own folder).
std::vector<fs::path> SteamLibraries() {
  std::vector<fs::path> libs;
  std::wstring steam = RegString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
  if (steam.empty()) steam = RegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
  if (steam.empty()) return libs;
  libs.push_back(fs::path(steam).make_preferred());
  std::string vdf;
  if (!ReadFileBytes(fs::path(steam) / L"steamapps" / L"libraryfolders.vdf", vdf)) return libs;
  size_t pos = 0;
  while ((pos = vdf.find("\"path\"", pos)) != std::string::npos) {
    size_t a = vdf.find('"', pos + 6), b = a == std::string::npos ? a : vdf.find('"', a + 1);
    if (a == std::string::npos || b == std::string::npos) break;
    std::string p = vdf.substr(a + 1, b - a - 1);
    std::string unescaped;
    for (size_t i = 0; i < p.size(); ++i) {
      if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i;
      unescaped += p[i];
    }
    libs.push_back(fs::path(W(unescaped)));
    pos = b + 1;
  }
  return libs;
}

bool IsGameDir(const fs::path& dir) {
  std::error_code ec;
  return fs::exists(dir / L"binaries" / L"x64" / L"call_to_arms.exe", ec) &&
         fs::exists(dir / L"resource" / L"interface" / L"interface.pak", ec);
}

fs::path FindGameDir() {
  for (const fs::path& lib : SteamLibraries()) {
    std::string acf;
    if (!ReadFileBytes(lib / L"steamapps" / L"appmanifest_400750.acf", acf)) continue;
    size_t k = acf.find("\"installdir\"");
    if (k == std::string::npos) continue;
    size_t a = acf.find('"', k + 12), b = a == std::string::npos ? a : acf.find('"', a + 1);
    if (b == std::string::npos) continue;
    fs::path dir = lib / L"steamapps" / L"common" / W(acf.substr(a + 1, b - a - 1));
    if (IsGameDir(dir)) return dir.lexically_normal().make_preferred();
  }
  return {};
}

fs::path PickFolder() {
  fs::path result;
  IFileOpenDialog* dlg = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Select the Call to Arms - Gates of Hell game folder");
    IShellItem* item = nullptr;
    if (SUCCEEDED(dlg->Show(nullptr)) && SUCCEEDED(dlg->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        result = path;
        CoTaskMemFree(path);
      }
      item->Release();
    }
    dlg->Release();
  }
  return result;
}

bool GameRunning() {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W pe{sizeof(pe)};
  bool found = false;
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    if (_wcsicmp(pe.szExeFile, L"call_to_arms.exe") == 0) found = true;
  CloseHandle(snap);
  return found;
}

std::string Sha256(const fs::path& path) {
  std::string data;
  if (!ReadFileBytes(path, data)) return {};
  BCRYPT_ALG_HANDLE alg = nullptr;
  unsigned char digest[32] = {};
  std::string hex;
  if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
    if (BCRYPT_SUCCESS(BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()),
                                  digest, sizeof(digest)))) {
      char tmp[3];
      for (unsigned char b : digest) {
        std::snprintf(tmp, sizeof(tmp), "%02X", b);
        hex += tmp;
      }
    }
    BCryptCloseAlgorithmProvider(alg, 0);
  }
  return hex;
}

// ---------------------------------------------------------------------------------------------
// Layouts: vanilla file from the game's pak + our fragment inserted before a unique anchor line.
// ---------------------------------------------------------------------------------------------
bool ReadPakEntry(const fs::path& pak, const char* entry, std::string& out) {
  FILE* f = _wfopen(pak.c_str(), L"rb");
  if (!f) return false;
  _fseeki64(f, 0, SEEK_END);
  const mz_uint64 size = static_cast<mz_uint64>(_ftelli64(f));
  _fseeki64(f, 0, SEEK_SET);
  mz_zip_archive z{};
  bool ok = false;
  if (mz_zip_reader_init_cfile(&z, f, size, 0)) {
    int i = mz_zip_reader_locate_file(&z, entry, nullptr, 0);
    size_t len = 0;
    void* p = i >= 0 ? mz_zip_reader_extract_to_heap(&z, static_cast<mz_uint>(i), &len, 0) : nullptr;
    if (p) {
      out.assign(static_cast<char*>(p), len);
      mz_free(p);
      ok = true;
    }
    mz_zip_reader_end(&z);
  }
  std::fclose(f);
  return ok;
}

std::string Normalize(std::string s, const std::string& nl) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r') continue;
    if (s[i] == '\n') out += nl;
    else out += s[i];
  }
  while (out.size() >= nl.size() && out.compare(out.size() - nl.size(), nl.size(), nl) == 0) out.resize(out.size() - nl.size());
  return out;
}

bool InsertBefore(std::string& text, const std::string& anchor, const std::string& fragment, const wchar_t* what) {
  const std::string nl = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  size_t i = text.find(anchor);
  if (i == std::string::npos || text.find(anchor, i + 1) != std::string::npos) {
    Log(std::wstring(L"layout anchor ") + (i == std::string::npos ? L"not found: " : L"not unique: ") + what);
    return false;
  }
  i = text.rfind(nl, i);  // insert at the start of the anchor's line
  i = (i == std::string::npos) ? 0 : i + nl.size();
  text.insert(i, Normalize(fragment, nl) + nl);
  return true;
}

struct Patch {
  const char* pakEntry;   // in resource\interface\interface.pak
  const wchar_t* outRel;  // under mods\goh_coop\resource\interface\layout
  struct Insert {
    const char* anchor;
    const wchar_t* fragment;  // payload\layout\...
  };
  std::vector<Insert> inserts;
};

const std::vector<Patch>& Patches() {
  static const std::vector<Patch> p = {
      {"layout/views/DynamicCampaignOverview.xml",
       L"views\\DynamicCampaignOverview.xml",
       {{"<PercentPanel direction=\"horizontal\" placement=\"center\">", L"overview_commanders_tile.xml"},
        {"<StaticText id=\"available_stage_cp\"/>", L"overview_stage_owner.xml"}}},
      {"layout/PageMultiplayer.xml",
       L"PageMultiplayer.xml",
       {{"<LargeFrameButton id=\"btn_skirmish_game\">", L"multiplayer_conquest_mp.xml"}}},
  };
  return p;
}

bool BuildLayouts(const fs::path& game, const fs::path& payload, const fs::path& outLayoutDir) {
  const fs::path pak = game / L"resource" / L"interface" / L"interface.pak";
  for (const Patch& p : Patches()) {
    std::string text;
    if (!ReadPakEntry(pak, p.pakEntry, text)) {
      Log(L"cannot read " + W(p.pakEntry) + L" from interface.pak");
      return false;
    }
    for (const Patch::Insert& ins : p.inserts) {
      std::string frag;
      if (!ReadFileBytes(payload / L"layout" / ins.fragment, frag)) {
        Log(std::wstring(L"payload file missing: layout\\") + ins.fragment);
        return false;
      }
      if (!InsertBefore(text, ins.anchor, frag, ins.fragment)) return false;
    }
    if (!WriteFileBytes(outLayoutDir / p.outRel, text)) {
      Log(std::wstring(L"cannot write ") + p.outRel);
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// Activation: every game profile's options.set lists enabled mods as {mods "name:0" ...}.
// ---------------------------------------------------------------------------------------------
std::vector<fs::path> ProfileOptionFiles() {
  std::vector<fs::path> out;
  PWSTR docs = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) return out;
  fs::path profiles = fs::path(docs) / L"my games" / L"gates of hell" / L"profiles";
  CoTaskMemFree(docs);
  std::error_code ec;
  for (const auto& d : fs::directory_iterator(profiles, ec))
    if (d.is_directory() && fs::exists(d.path() / L"options.set", ec)) out.push_back(d.path() / L"options.set");
  return out;
}

constexpr const char* kModEntry = "\"goh_coop:0\"";

bool SetActivated(const fs::path& file, bool on) {
  std::string t;
  if (!ReadFileBytes(file, t)) return false;
  const std::string nl = t.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  const bool present = t.find("\"goh_coop:") != std::string::npos;
  if (on == present) return true;
  std::error_code ec;
  const fs::path backup = file.string() + ".goh_coop_backup";
  if (!fs::exists(backup, ec)) fs::copy_file(file, backup, ec);
  if (on) {
    size_t m = t.find("{mods");
    if (m != std::string::npos) {
      size_t eol = t.find(nl, m);
      if (eol == std::string::npos) return false;
      t.insert(eol + nl.size(), std::string("\t\t") + kModEntry + nl);
    } else {
      size_t end = t.rfind('}');
      if (end == std::string::npos) return false;
      t.insert(end, std::string("\t{mods") + nl + "\t\t" + kModEntry + nl + "\t}" + nl);
    }
  } else {
    size_t q = t.find("\"goh_coop:");
    size_t ls = t.rfind(nl, q);
    ls = ls == std::string::npos ? 0 : ls;
    size_t le = t.find(nl, q);
    if (le == std::string::npos) return false;
    t.erase(ls, le - ls);  // drop the whole line (from the previous line break)
  }
  return WriteFileBytes(file, t);
}

// ---------------------------------------------------------------------------------------------
// Install / uninstall
// ---------------------------------------------------------------------------------------------
fs::path PayloadDir() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  return fs::path(std::wstring(buf, n)).parent_path() / L"payload";
}

bool Installed(const fs::path& game) {
  std::error_code ec;
  return fs::exists(game / L"binaries" / L"x64" / L"mss" / L"goh_coop.asi", ec);
}

bool Install(const fs::path& game) {
  const fs::path payload = PayloadDir();
  std::error_code ec;
  if (!fs::exists(payload / L"goh_coop.asi", ec)) {
    Tell(L"The payload folder is missing next to the setup program. Extract the whole zip first.", MB_ICONERROR);
    return false;
  }
  const fs::path modDir = game / L"mods" / L"goh_coop";
  const fs::path staging = game / L"mods" / L"goh_coop.new";
  fs::remove_all(staging, ec);
  // Build the layout mod first (in a staging folder): if the game's layouts changed so much that
  // our anchors no longer match, nothing is touched.
  if (!BuildLayouts(game, payload, staging / L"resource" / L"interface" / L"layout")) {
    fs::remove_all(staging, ec);
    Tell(L"Could not prepare the menu changes for this game version, so nothing was installed.\n\n" + g_log +
             L"\nThis usually means the game was updated: get the matching Conquest MP update.",
         MB_ICONERROR);
    return false;
  }
  fs::copy_file(payload / L"mod.info", staging / L"mod.info", fs::copy_options::overwrite_existing, ec);
  fs::create_directories(staging / L"localizations" / L"default" / L"interface" / L"text", ec);
  fs::copy_file(payload / L"main.pot", staging / L"localizations" / L"default" / L"interface" / L"text" / L"main.pot",
                fs::copy_options::overwrite_existing, ec);
  fs::remove_all(modDir, ec);
  fs::rename(staging, modDir, ec);
  if (ec) {
    Tell(L"Could not write the mod folder:\n" + modDir.wstring(), MB_ICONERROR);
    return false;
  }
  fs::create_directories(game / L"binaries" / L"x64" / L"mss", ec);
  fs::copy_file(payload / L"goh_coop.asi", game / L"binaries" / L"x64" / L"mss" / L"goh_coop.asi",
                fs::copy_options::overwrite_existing, ec);
  if (ec) {
    Tell(L"Could not copy goh_coop.asi into the game folder (is the game still running?).", MB_ICONERROR);
    return false;
  }
  int profiles = 0;
  for (const fs::path& f : ProfileOptionFiles()) profiles += SetActivated(f, true) ? 1 : 0;
  Log(L"installed into " + game.wstring() + L"; activated in " + std::to_wstring(profiles) + L" profile(s)");
  return true;
}

bool Uninstall(const fs::path& game) {
  std::error_code ec;
  fs::remove(game / L"binaries" / L"x64" / L"mss" / L"goh_coop.asi", ec);
  if (ec) {
    Tell(L"Could not remove goh_coop.asi (is the game still running?).", MB_ICONERROR);
    return false;
  }
  fs::remove_all(game / L"mods" / L"goh_coop", ec);
  for (const fs::path& f : ProfileOptionFiles()) SetActivated(f, false);
  Log(L"uninstalled from " + game.wstring());
  return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  enum class Mode { Ask, Install, Uninstall } mode = Mode::Ask;
  fs::path game;
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i];
    if (a == L"--install") mode = Mode::Install;
    else if (a == L"--uninstall") mode = Mode::Uninstall;
    else if (a == L"--quiet") g_quiet = true;
    else if (a == L"--game" && i + 1 < argc) game = argv[++i];
  }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  if (game.empty()) game = FindGameDir();
  if (game.empty() && !g_quiet) {
    Tell(L"Could not find Call to Arms - Gates of Hell through Steam. Please select the game folder.");
    game = PickFolder();
  }
  if (game.empty() || !IsGameDir(game)) {
    Tell(L"No Call to Arms - Gates of Hell installation selected.", MB_ICONERROR);
    return 2;
  }

  const bool installed = Installed(game);
  const bool supported = Sha256(game / L"binaries" / L"x64" / L"call_to_arms.exe") == goh::version::kTargetSha256;
  std::wstring info = L"Conquest MP " + W(kModVersion) + L"\nGame folder: " + game.wstring() + L"\nGame version: " +
                      (supported ? W(goh::version::kTargetBuild) + L" (supported)"
                                 : std::wstring(L"not the supported one (") + W(goh::version::kTargetBuild) +
                                       L"). The mod will stay switched off until an update for this game version.");

  if (mode == Mode::Ask) {
    if (installed) {
      int r = Ask(info + L"\n\nConquest MP is installed.\n\nYes = update / repair\nNo = uninstall\nCancel = do nothing",
                  MB_YESNOCANCEL | MB_ICONQUESTION);
      mode = r == IDYES ? Mode::Install : r == IDNO ? Mode::Uninstall : Mode::Ask;
    } else {
      int r = Ask(info + L"\n\nInstall Conquest MP?", MB_OKCANCEL | MB_ICONQUESTION);
      mode = r == IDOK ? Mode::Install : Mode::Ask;
    }
    if (mode == Mode::Ask) return 0;
  }

  while (GameRunning()) {
    if (g_quiet || Ask(L"Please close the game first.", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) {
      Tell(L"The game is running: nothing was changed.", MB_ICONWARNING);
      return 3;
    }
  }

  if (mode == Mode::Install) {
    if (!Install(game)) return 1;
    Tell(L"Conquest MP " + W(kModVersion) + L" is installed and switched on." +
         (supported ? L"\n\nStart the game: MULTIPLAYER > CONQUEST MP."
                    : L"\n\nNote: your game version is not the supported one, so the mod stays off until an update."));
  } else {
    if (!Uninstall(game)) return 1;
    Tell(L"Conquest MP was uninstalled. Your campaigns are untouched.");
  }
  return 0;
}
