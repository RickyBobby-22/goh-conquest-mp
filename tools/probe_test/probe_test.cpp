// Offline check of the stage 4 signatures/RTTI lookups against a copy of call_to_arms.exe.
// Usage: probe_test.exe <path to call_to_arms.exe copy>
// Maps the exe as an image (no imports, no entry point) and checks every lookup against the RVAs
// of build 1.0.6.9-fd5c5ce0f (1.0.6.7 values: docs/RE_NOTES.md). Exit code = number of failures.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>

#include "game/mem.h"

using namespace goh;

static int g_fail = 0;
static uintptr_t Rva(uintptr_t a) { return a ? a - mem::Exe().base : 0; }
static void Check(const char* what, uintptr_t got, uintptr_t expectRva) {
  bool ok = Rva(got) == expectRva;
  std::printf("%-34s rva 0x%08llx expected 0x%08llx %s\n", what, (unsigned long long)Rva(got),
              (unsigned long long)expectRva, ok ? "OK" : "FAIL");
  if (!ok) ++g_fail;
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) { std::printf("usage: probe_test <call_to_arms.exe copy>\n"); return 100; }
  HMODULE h = LoadLibraryExW(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES);
  if (!h) { std::printf("LoadLibraryEx failed %lu\n", GetLastError()); return 101; }
  mem::UseModuleForTesting(h);
  // probe_test <exe> --bytes <rva hex> <len hex>: hex dump (for writing signatures)
  if (argc >= 5 && std::wcscmp(argv[2], L"--bytes") == 0) {
    uintptr_t rva = std::wcstoull(argv[3], nullptr, 16), len = std::wcstoull(argv[4], nullptr, 16);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(mem::Exe().base + rva);
    for (uintptr_t i = 0; i < len; ++i) std::printf("%02x%s", p[i], (i % 32 == 31) ? "\n" : " ");
    std::printf("\n");
    return 0;
  }
  // probe_test <exe> --find "<aob>": every match (rva)
  if (argc >= 4 && std::wcscmp(argv[2], L"--find") == 0) {
    char pat[1024] = {};
    WideCharToMultiByte(CP_ACP, 0, argv[3], -1, pat, sizeof(pat) - 1, nullptr, nullptr);
    uintptr_t one = mem::FindUnique(pat);
    std::printf("unique match: %s rva 0x%llx\n", one ? "yes" : "no", (unsigned long long)Rva(one));
    return one ? 0 : 1;
  }
  std::printf("mapped at %p\n", (void*)h);

  uintptr_t s1 = mem::FindUnique("88 54 24 10 53 48 83 ec 20 48 8b d9 e8 ?? ?? ?? ?? 48 8b c8 e8 ?? ?? ?? ?? 4c 8b 43 20 44 8b c8");
  Check("sig StageTotal", s1, 0x1081b0);
  Check("  -> options getter", s1 ? mem::RelTarget(s1 + 12) : 0, 0xd3e90);
  uintptr_t s2 = mem::FindUnique("40 0a f0 e8 ?? ?? ?? ?? 48 8b c8 b2 01 e8 ?? ?? ?? ?? 0f 28 c8 48 8d 8f d0 04 00 00");
  Check("  -> squads getter", s2 ? mem::RelTarget(s2 + 3) : 0, 0xd5a80);
  Check("GetStageCP", mem::FindUnique("4c 8b 89 48 06 00 00 4c 8b 81 50 06 00 00 4d 2b c1 49 c1 f8 02 41 3b d0 7f 09"), 0x1996d0);
  uintptr_t w = mem::FindUnique("48 89 5c 24 08 57 48 83 ec 30 48 8b da 8b f9 e8 ?? ?? ?? ?? 48 8b c8 c7 44 24 20 00 00 00 00 4c 8d 0d");
  Check("SpawnStage wrapper", w, 0x438d20);
  uintptr_t getter = w ? mem::RelTarget(w + 15) : 0;
  Check("  -> GetCurrentGame", getter, 0xd2bcc0);
  Check("  -> current game global", getter ? mem::RelTarget(getter, 3, 7) : 0, 0x15d6080);
  uintptr_t og = s1 ? mem::RelTarget(s1 + 12) : 0;
  Check("options guard", og ? mem::RelTarget(og + 0x21, 2, 6) : 0, 0x1551668);
  Check("options static", og ? mem::RelTarget(og + 0x29, 3, 7) : 0, 0x1550f70);
  uintptr_t sg = s2 ? mem::RelTarget(s2 + 3) : 0;
  Check("squads guard", sg ? mem::RelTarget(sg + 0x21, 2, 6) : 0, 0x15516b8);
  Check("squads static", sg ? mem::RelTarget(sg + 0x29, 3, 7) : 0, 0x1551688);
  Check("vtbl eGUI_PageDynamicCampaign", mem::FindVtable(".?AVeGUI_PageDynamicCampaign@GUI2@@"), 0x103e4c0);
  Check("vtbl eGUI_DynamicCampaignView", mem::FindVtable(".?AVeGUI_DynamicCampaignView@GUI2@@"), 0x102f6e0);
  Check("vtbl eCampaignTransferButton", mem::FindVtable(".?AVeCampaignTransferButton@SceneUI@GUI2@@"), 0x1054a18);
  uintptr_t inspector = mem::FindVtable(".?AVeGUI_MultiplayerLibrary@GUI2@@");
  std::printf("vtbl eGUI_MultiplayerLibrary        rva 0x%08llx (1.0.6.7 had 0x101c4b8)\n", (unsigned long long)Rva(inspector));
  Check("logic tick (S5)", mem::FindUnique("48 83 ec 68 ff 15 ?? ?? ?? ?? 0f 57 c0 c7 44 24 28 e6 07 00 00"), 0x6c5bd0);
  uintptr_t s6 = mem::FindUnique("0f b6 5b 20 48 8d 05 ?? ?? ?? ?? 48 89 45 97 48 8d 4d 87 48 8d 05 ?? ?? ?? ?? 66 c7 45 8f 0b 00");
  Check("spawn button handler (S6)", s6, 0x23864c);
  Check("  -> command channel", s6 ? mem::RelTarget(s6 + 4, 3, 7) : 0, 0x14b3520);
  Check("  -> eOperation vtbl", s6 ? mem::RelTarget(s6 + 0x13, 3, 7) : 0, 0x10517c8);
  Check("  -> eOperation::Init", s6 ? mem::RelTarget(s6 + 0x2f) : 0, 0xba23d0);
  Check("View::SaveCampaign (SV1)", mem::FindUnique("48 89 5c 24 08 57 48 83 ec 50 48 8b f9 e8 ?? ?? ?? ?? e8 ?? ?? ?? ?? 48 8b c8 4c 8d 87 d8 01 00 00 45 33 c9 48 8d 54 24 20 e8"), 0x112400);
  Check("vtbl eOperation (RTTI)", mem::FindVtable(".?AVeOperation@Interface@@"), 0x10517c8);
  Check("View::StageSquad (S7)", mem::FindUnique("48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b f2 48 8b d9 48 8b ce 41 8b d0 41 8b f8 e8 ?? ?? ?? ?? 84 c0 75 ?? e8"), 0x112690);
  uintptr_t page = mem::FindVtable(".?AVeGUI_PageDynamicCampaign@GUI2@@");
  if (page) {
    const uintptr_t* vt = reinterpret_cast<const uintptr_t*>(page);
    Check("  page vt[0] dtor", vt[0], 0x189190);
    Check("  page vt[11] show", vt[11], 0x185110);
    Check("  page vt[13] hide?", vt[13], 0x185e00);
  }
  std::printf("%d failure(s)\n", g_fail);
  return g_fail;
}
