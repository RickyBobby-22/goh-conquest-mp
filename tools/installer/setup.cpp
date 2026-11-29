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
//         --no-update skips the GitHub release check; --update runs it even with --quiet (answers yes)
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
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
  // The game keeps profiles under Documents\my games\gates of hell\profiles\<id>. Look in both the
  // shell's Documents folder (may be redirected, e.g. to OneDrive) and %USERPROFILE%\Documents.
  std::vector<fs::path> roots;
  PWSTR docs = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) roots.push_back(fs::path(docs));
  CoTaskMemFree(docs);
  wchar_t up[MAX_PATH * 2];
  const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", up, static_cast<DWORD>(std::size(up)));
  if (n && n < std::size(up)) roots.push_back(fs::path(up) / L"Documents");
  std::vector<fs::path> out;
  std::error_code ec;
  for (const fs::path& r : roots) {
    const fs::path profiles = r / L"my games" / L"gates of hell" / L"profiles";
    for (const auto& d : fs::directory_iterator(profiles, ec)) {
      if (!d.is_directory()) continue;
      // A real profile folder has the game's own files. A fresh profile may have no options.set
      // yet (the game writes it only once an option changes); SetActivated creates it then.
      bool profile = false;
      for (const wchar_t* f : {L"options.set", L"settings.set", L"keys.set", L"game_progress.set"})
        profile = profile || fs::exists(d.path() / f, ec);
      if (!profile) continue;
      const fs::path f = fs::weakly_canonical(d.path() / L"options.set", ec);
      bool dup = false;
      for (const fs::path& o : out) dup = dup || _wcsicmp(o.c_str(), f.c_str()) == 0;
      if (!dup) out.push_back(f);
    }
  }
  return out;
}

constexpr const char* kModEntry = "\"goh_coop:0\"";

bool SetActivated(const fs::path& file, bool on) {
  std::string t;
  std::error_code fe;
  if (!fs::exists(file, fe)) {  // fresh profile: a minimal options file with just our mod
    if (!on) return true;
    return WriteFileBytes(file, std::string("{options\r\n\t{mods\r\n\t\t") + kModEntry + "\r\n\t}\r\n}\r\n");
  }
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
  if (profiles == 0)
    Tell(L"The mod files are installed, but no game profile was found to switch the mod on.\n\n"
         L"Start the game once, then run this installer again (or enable \"Conquest MP (goh_coop)\" in the game's mod list and restart).",
         MB_ICONWARNING);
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

// ---------------------------------------------------------------------------------------------
// Self-update: a newer release on GitHub is downloaded, checked against its .sha256 asset,
// unpacked to %TEMP% and its own setup is started instead (with --no-update).
// ---------------------------------------------------------------------------------------------
constexpr const wchar_t* kReleasesApi = L"/repos/RickyBobby-22/goh-conquest-mp/releases?per_page=10";

bool HttpGet(const std::wstring& url, std::string& out) {
  URL_COMPONENTS u{sizeof(u)};
  wchar_t host[256] = {}, path[2048] = {};
  u.lpszHostName = host;
  u.dwHostNameLength = static_cast<DWORD>(std::size(host));
  u.lpszUrlPath = path;
  u.dwUrlPathLength = static_cast<DWORD>(std::size(path));
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u)) return false;
  bool ok = false;
  HINTERNET s = WinHttpOpen(L"goh_coop-setup", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
  if (!s) return false;
  WinHttpSetTimeouts(s, 5000, 5000, 10000, 30000);
  if (HINTERNET c = WinHttpConnect(s, host, u.nPort, 0)) {
    if (HINTERNET r = WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)) {
      const wchar_t* hdr = L"Accept: application/vnd.github+json, application/octet-stream\r\n";
      if (WinHttpSendRequest(r, hdr, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(r, nullptr)) {
        DWORD status = 0, len = sizeof(status);
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &len, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
          out.clear();
          for (DWORD avail = 0; WinHttpQueryDataAvailable(r, &avail) && avail;) {
            std::string buf(avail, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(r, buf.data(), avail, &got) || !got) break;
            out.append(buf.data(), got);
            if (out.size() > (64u << 20)) break;  // nothing we publish is that big
          }
          ok = !out.empty();
        }
      }
      WinHttpCloseHandle(r);
    }
    WinHttpCloseHandle(c);
  }
  WinHttpCloseHandle(s);
  return ok;
}

// "0.15.2" / "v0.15.2-x" -> comparable number (major, minor, patch).
unsigned long long VersionKey(const std::string& v) {
  unsigned long long key = 0;
  size_t i = (!v.empty() && (v[0] == 'v' || v[0] == 'V')) ? 1 : 0;
  for (int part = 0; part < 3; ++part) {
    unsigned long long n = 0;
    while (i < v.size() && v[i] >= '0' && v[i] <= '9') n = n * 10 + (v[i++] - '0');
    key = key * 100000 + n;
    if (i < v.size() && v[i] == '.') ++i;
    else { for (++part; part < 3; ++part) key *= 100000; break; }
  }
  return key;
}

std::string JsonString(const std::string& j, size_t from, const char* key, size_t limit, size_t* at = nullptr) {
  const std::string k = std::string("\"") + key + "\"";
  size_t p = j.find(k, from);
  if (p == std::string::npos || p >= limit) return {};
  p = j.find('"', j.find(':', p + k.size()) + 1);
  size_t e = j.find('"', p + 1);
  if (p == std::string::npos || e == std::string::npos) return {};
  if (at) *at = e;
  return j.substr(p + 1, e - p - 1);
}

// Returns true when a newer setup was started (this one should exit).
bool SelfUpdate(int argc, wchar_t** argv) {
  std::string json;
  if (!HttpGet(std::wstring(L"https://api.github.com") + kReleasesApi, json)) return false;  // offline: carry on
  // Newest release first. Find its tag and the .zip / .zip.sha256 assets inside its object.
  size_t t = json.find("\"tag_name\"");
  if (t == std::string::npos) return false;
  const size_t next = std::min(json.find("\"tag_name\"", t + 10), json.size());
  const std::string tag = JsonString(json, t, "tag_name", next);
  if (VersionKey(tag) <= VersionKey(kModVersion)) return false;
  std::string zipUrl, shaUrl;
  for (size_t p = t, at = 0;; p = at + 1) {
    std::string u = JsonString(json, p, "browser_download_url", next, &at);
    if (u.empty()) break;
    if (u.size() > 11 && u.compare(u.size() - 11, 11, ".zip.sha256") == 0) shaUrl = u;
    else if (u.size() > 4 && u.compare(u.size() - 4, 4, ".zip") == 0) zipUrl = u;
  }
  if (zipUrl.empty() || shaUrl.empty()) return false;
  if (Ask(L"Conquest MP " + W(tag) + L" is available (this setup is " + W(kModVersion) +
              L").\n\nDownload and install it now?\n\nNo = continue with this version",
          MB_YESNO | MB_ICONQUESTION) != IDYES)
    return false;
  std::string zip, sha;
  if (!HttpGet(W(zipUrl), zip) || !HttpGet(W(shaUrl), sha)) {
    Tell(L"Download failed. Continuing with this version.", MB_ICONWARNING);
    return false;
  }
  // Check the zip against the published SHA-256.
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  const fs::path dir = fs::path(tmp) / (L"goh_coop_update_" + W(tag));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const fs::path zipFile = dir / L"update.zip";
  if (!WriteFileBytes(zipFile, zip)) return false;
  std::string want;
  for (char c : sha) if (std::isxdigit(static_cast<unsigned char>(c))) want += static_cast<char>(std::toupper(c));
  want = want.substr(0, 64);
  if (want.size() != 64 || Sha256(zipFile) != want) {
    Tell(L"The downloaded update failed its checksum. Continuing with this version.", MB_ICONWARNING);
    return false;
  }
  // Unpack (only plain relative paths).
  mz_zip_archive z{};
  if (!mz_zip_reader_init_mem(&z, zip.data(), zip.size(), 0)) return false;
  fs::path setup;
  for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); ++i) {
    char name[512] = {};
    mz_zip_reader_get_filename(&z, i, name, sizeof(name));
    std::string n = name;
    if (n.empty() || n.back() == '/' || n.find("..") != std::string::npos || n[0] == '/' || n.find(':') != std::string::npos) continue;
    size_t len = 0;
    void* p = mz_zip_reader_extract_to_heap(&z, i, &len, 0);
    if (!p) continue;
    const fs::path out = dir / L"x" / fs::path(W(n));
    fs::create_directories(out.parent_path(), ec);
    WriteFileBytes(out, std::string(static_cast<char*>(p), len));
    mz_free(p);
    if (out.filename() == L"goh_coop_setup.exe") setup = out;
  }
  mz_zip_reader_end(&z);
  if (setup.empty()) return false;
  // Run the new setup with the same arguments.
  std::wstring cmd = L"\"" + setup.wstring() + L"\" --no-update";
  for (int i = 1; i < argc; ++i)
    if (std::wstring(argv[i]) != L"--update") cmd += L" \"" + std::wstring(argv[i]) + L"\"";
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, setup.parent_path().c_str(), &si, &pi))
    return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  enum class Mode { Ask, Install, Uninstall } mode = Mode::Ask;
  bool noUpdate = false, forceUpdate = false;
  fs::path game;
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i];
    if (a == L"--install") mode = Mode::Install;
    else if (a == L"--uninstall") mode = Mode::Uninstall;
    else if (a == L"--quiet") g_quiet = true;
    else if (a == L"--game" && i + 1 < argc) game = argv[++i];
    else if (a == L"--no-update") noUpdate = true;
    else if (a == L"--update") forceUpdate = true;  // check for an update even with --quiet (auto-yes)
  }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (!noUpdate && (!g_quiet || forceUpdate) && SelfUpdate(argc, argv)) return 0;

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
