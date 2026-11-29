#include "game/game.h"

#include <windows.h>

#include <MinHook.h>
#include <imgui.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <tuple>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "game/mem.h"
#include "net/mirror.h"
#include "net/room.h"
#include "net/steam.h"
#include "log.h"
#include "overlay.h"

namespace goh::game {
namespace {

using mem::Read;
using mem::ReadOr;

// ---------------------------------------------------------------------------------------------
// Layout constants (written against 1.0.6.7; signatures re-verified on 1.0.6.9). Every value is documented in docs/RE_NOTES.md.
// ---------------------------------------------------------------------------------------------
namespace off {
// eCampaignOptions (Meyers singleton, size 0x6f8)
constexpr uintptr_t kOptGlobalMaxCP = 0x370;   // int
constexpr uintptr_t kOptStageCPBegin = 0x648;  // std::vector<int> StageCP: begin/end/cap
constexpr uintptr_t kOptStageCPEnd = 0x650;
constexpr uintptr_t kOptSpecialCP = 0x660;      // int
constexpr uintptr_t kOptEmplacementCP = 0x664;  // int
// eCampaignSquads (Meyers singleton)
constexpr uintptr_t kSquadsBegin = 0x18;  // std::vector<CampaignSquad> (stride 0x108)
constexpr uintptr_t kSquadsEnd = 0x20;
constexpr uintptr_t kSquadStride = 0x108;
// CampaignSquad entry
constexpr uintptr_t kSqId = 0x00;            // int, squad id (per session!)
constexpr uintptr_t kSqStage = 0x68;         // int: 0 reserve, 1..N stage, N+1 specials, N+2 emplacements
constexpr uintptr_t kSqDef = 0x70;           // unit definition*
constexpr uintptr_t kSqMembersBegin = 0x90;  // std::vector<int> entity ids (-1 = empty slot)
constexpr uintptr_t kSqMembersEnd = 0x98;
// Unit definition (conquest purchasable entry)
constexpr uintptr_t kDefName = 0x48;  // std::string, e.g. "cruiser_mk1"
constexpr uintptr_t kDefCP = 0x3c0;   // float
// GUI2::eGUI_PageDynamicCampaign (size 0x4f8)
constexpr uintptr_t kPageSaveInfo = 0x140;   // eCampaignSaveInfo (copy; not live during prep)
constexpr uintptr_t kPageRoot = 0x58;        // root dialog of the page layout: FindChild must run on this, not the page
constexpr uintptr_t kPageView = 0x438;       // GUI2::eGUI_DynamicCampaignView*
constexpr uintptr_t kPageInspector = 0x448;  // GUI2::eGUI_MultiplayerLibrary*
// GUI2::eGUI_DynamicCampaignView
constexpr uintptr_t kViewSaveInfo = 0x1d8;  // eCampaignSaveInfo (the live, edited copy)
// eCampaignSaveInfo
constexpr uintptr_t kInfoWallet = 0x1c0;       // eCampaignWallet (vtable + ...)
constexpr uintptr_t kWalletValues = 0x48;      // float mp, sp, ap, rp
constexpr uintptr_t kInfoPlayedGames = 0x274;  // int
constexpr uintptr_t kInfoWonGames = 0x270;     // int
// Multiplayer::GamePlay::eGame
constexpr uintptr_t kGamePlayersBegin = 0x160;  // std::vector<Player*>
constexpr uintptr_t kGamePlayersEnd = 0x168;
constexpr uintptr_t kPlayerKey = 0x0;  // int
constexpr uintptr_t kPlayerId = 0x4;   // uint8 player id (< 0x12)
constexpr uintptr_t kPlayerSteamId = 0x1a8;  // uint64 SteamID of the human behind the player (RE_NOTES 2b)
// Interface::eOperation (player command, 0x40 bytes)
constexpr uintptr_t kOpKind = 0x08;     // uint8 operation kind (0xb = spawn campaign stage); +9 = sender
constexpr uintptr_t kOpChannel = 0x10;  // command channel object*
constexpr uintptr_t kOpMask = 0x18;     // uint16 presence mask: 1:+1c 2:+20 4:+24 8:+28 10:+2c 20:+30 40:+34
constexpr uintptr_t kOpStage = 0x24;    // int (mask 4)
constexpr uintptr_t kOpPlayer = 0x30;   // uint8 (mask 0x20)
constexpr size_t kOpSize = 0x40;
constexpr uint8_t kOpSpawnStage = 0x0b;
// GUI2 widgets (native UI spike)
constexpr uintptr_t kDialogFindChildVt = 0x1e0;  // eDialog* (dialog*, const std::string& id), recursive lookup
constexpr uintptr_t kWidgetSetTextVt = 0xc8;     // void (widget*, const std::string&)
constexpr uintptr_t kButtonFlags = 0x180;        // the view ORs in 1 before subscribing a button
constexpr int kEventClick = 7;                   // subscribe(widget, listener, 7, code): click -> listener event code
constexpr int kCodeReady = 0x41;                 // our READY button (the view's switch only covers 7..0x11)
constexpr int kCodeConquestMp = 0x40;           // our CONQUEST MP entry in the MULTIPLAYER menu (its handler covers 0x15..0x19)
constexpr int kCodeArmy1 = 0x43;                 // COMMANDERS row buttons I..IV (0x43..0x46): select that army's tab
constexpr uintptr_t kTabPanelSelectVt = 0x258;   // eDraggableTabPanel vt: select(index) (used by its remove-tab, FUN_140311420)
constexpr int kEventSelectionChanged = 9;        // fired by the panel after a selection change
constexpr int kCodeInvite = 0x42;                // our INVITE button (host): Steam overlay invite dialog
constexpr uintptr_t kPageListener = 0x60;      // menu pages subscribe their buttons to *(page+0x60)
constexpr uintptr_t kMenuHostStack = 0xf8;     // menu host (eGUI_PageSingleplayer): vector<unique_ptr<eMenu>> at +0xf8
constexpr size_t kMenuSize = 0x68;              // eMenuDynamicCampaign: vtable, host, 11 zeroed qwords
// Stage tab panel (draggable_tabpanel) of the overview
constexpr uintptr_t kViewStageTabs = 0x978;     // view[0x12f]
constexpr uintptr_t kTabPanelSelected = 0x188;  // int index
constexpr uintptr_t kTabPanelTabs = 0x170;      // array, stride 0x58, widget at +0x48
constexpr uintptr_t kTabStride = 0x58;
constexpr uintptr_t kTabWidget = 0x48;
constexpr uintptr_t kTabButtonPicture = 0x158;  // eDraggableTabButton -> spare ePictureDialog (avatar goes here)
constexpr uintptr_t kTabButtonText = 0x150;  // eDraggableTabButton -> eTextbutton (empty label; +0x148 = picture radio button)
constexpr uintptr_t kTabButton = 0x40;         // eDraggableTabButton (header); entry +0 = std::string name ("stage1".."stage5", "airstrike")
constexpr uintptr_t kTabStage = 0x1c4;          // int stage number of a stage tab
// Prep-screen actions (stage 5 intents)
constexpr uintptr_t kViewWallet = 0x3e0;            // view+0x1d8 saveinfo + 0x1c0 wallet + 0x48 values: 4 floats
constexpr uintptr_t kViewSelectedPortrait = 0x9e0;  // view[0x13c]: selected eGUI_UnitPortrait
constexpr uintptr_t kPortraitDef = 0x2e8;           // eGUI_ReinforcementsPortrait: unit definition
constexpr uintptr_t kInfoResearchBegin = 0x2b0;     // eCampaignSaveInfo: vector<std::string> unlockedResearch
constexpr uintptr_t kInfoResearchEnd = 0x2b8;
constexpr uintptr_t kResearchNodeKey = 0x58;        // research tree node: std::string key
constexpr uintptr_t kResearchNodeItem = 0x2e0;      // research tree node: item* (cost: 4 floats at item+4)
}  // namespace off

// ---------------------------------------------------------------------------------------------
// Resolved addresses
// ---------------------------------------------------------------------------------------------
using GetterFn = uintptr_t(__fastcall*)();
using GetStageCPFn = int(__fastcall*)(uintptr_t options, int stage);
using StageResearchedFn = bool(__fastcall*)(uintptr_t research, int stage);  // "reinforcement_stage_<n>" unlocked
using PageVoidFn = void(__fastcall*)(uintptr_t self);
using PageDtorFn = uintptr_t(__fastcall*)(uintptr_t self, uint32_t flags);
using TickFn = void(__fastcall*)();
using ViewStageFn = bool(__fastcall*)(uintptr_t view, const int* squadId, int stage);
using OpInitFn = void(__fastcall*)(void* op);
using OpSendFn = void(__fastcall*)(void* op);  // eOperation vtable[0]
using SubscribeFn = void(__fastcall*)(uintptr_t widget, uintptr_t listener, int eventType, int code);
using ViewEventFn = void(__fastcall*)(uintptr_t view, uintptr_t event);
using FindChildFn = uintptr_t(__fastcall*)(uintptr_t dialog, const std::string* id);
using SetTextFn = void(__fastcall*)(uintptr_t widget, const std::string* text);
using SetVisibleFn = void(__fastcall*)(uintptr_t widget, bool visible);
using LocEntryFn = uintptr_t(__fastcall*)(const char* key);
using LocTextFn = const std::string*(__fastcall*)(uintptr_t entry);
using OpenCampaignFn = void(__fastcall*)(const std::string* name);
using CampaignMgrFn = uintptr_t(__fastcall*)();
using CampaignRescanFn = void(__fastcall*)(uintptr_t mgr);
using CampaignLookupFn = uintptr_t(__fastcall*)(uintptr_t mgr, const std::string* name);
using MpBindFn = void(__fastcall*)(uintptr_t page);
using MpEventFn = void(__fastcall*)(uintptr_t listener, uintptr_t event);
using PageManagerFn = uintptr_t(__fastcall*)();
using NavigateFn = void(__fastcall*)(uintptr_t manager, const std::string* page, int mode, void* init);
using GameNewFn = uintptr_t(__fastcall*)(size_t size);
using MenuPushFn = void(__fastcall*)(uintptr_t host, uintptr_t* menu);
using BuyAndStageFn = uint64_t(__fastcall*)(uintptr_t view, uintptr_t def, int stage);
using SellFn = uint64_t(__fastcall*)(uintptr_t view, const int* id);
using ResupplyOneFn = uint64_t(__fastcall*)(const int* id, uintptr_t wallet);
using ResupplyAllFn = uint64_t(__fastcall*)(uintptr_t wallet);
using UnstageAllFn = uint64_t(__fastcall*)(uintptr_t squads, int stage);
using ResearchNodeFn = void(__fastcall*)(uintptr_t researchView, uintptr_t node);
using SetNextMapFn = void(__fastcall*)(uintptr_t view, uintptr_t point);  // FUN_140112b30: Operation Map pick
using DefKeyCtorFn = void(__fastcall*)(void* key, const std::string* name);
using DefKeyDtorFn = void(__fastcall*)(void* key);
using DefLookupFn = uintptr_t(__fastcall*)(void* key);
using CostCheckFn = bool(__fastcall*)(const float* cost, const float* wallet);
using WalletSubFn = void(__fastcall*)(float* wallet, const float* cost);
using AddResearchFn = void(__fastcall*)(uintptr_t saveInfo, const std::string* key);
using ResearchGetterFn = uintptr_t(__fastcall*)();
using MarkResearchedFn = void(__fastcall*)(uintptr_t research, const std::string* key);

// A function-local static (MSVC thread-safe init) decoded from its getter, so we never trigger construction.
struct LazyStatic {
  uintptr_t object = 0, guard = 0;
  // guard: 0 = never initialised, -1 = initialising, anything else = ready.
  uintptr_t Get() const {
    int gv = mem::ReadOr<int>(guard, 0);
    return (object && gv != 0 && gv != -1) ? object : 0;
  }
};

// Getter shape: PUSH RBX; SUB RSP,20; MOV ECX,[tls_index]; ... CMP [guard],EAX (+0x21); JG; LEA RAX,[obj] (+0x29)
LazyStatic DecodeLazyStatic(uintptr_t getter) {
  LazyStatic r;
  uint8_t b[0x30] = {};
  if (!getter || !mem::SafeCopy(b, (void*)getter, sizeof(b))) return r;
  if (b[0x21] != 0x39 || b[0x22] != 0x05 || b[0x27] != 0x7f || b[0x29] != 0x48 || b[0x2a] != 0x8d || b[0x2b] != 0x05)
    return r;
  r.guard = mem::RelTarget(getter + 0x21, 2, 6);
  r.object = mem::RelTarget(getter + 0x29, 3, 7);
  return r;
}

struct Resolved {
  LazyStatic options, squads;
  GetStageCPFn getStageCP = nullptr;
  uintptr_t stageResearched = 0;
  using AvatarTexFn = uintptr_t(__fastcall*)(const uint64_t* steamId, int size);  // ref-counted texture (+8 = refs)
  using SetPictureFn = void(__fastcall*)(uintptr_t skin, int state, uintptr_t tex);  // ePictureDialog skin at +0x148
  AvatarTexFn avatarTex = nullptr;    // FUN_1403d1990 (1.0.6.9)
  SetPictureFn setPicture = nullptr;  // FUN_140ac59b0 (1.0.6.9)  // FUN_1400dd540 (1.0.6.9): callers CanStage, tab lock UI, stage panel, in-battle spawn
  uintptr_t spawnStageWrapper = 0;  // void(int stage, uint8* playerId) - direct call, host only
  uintptr_t currentGameGlobal = 0;  // Multiplayer::GamePlay::eGame**
  uintptr_t setCurrentGame = 0;
  uintptr_t pageVtable = 0, viewVtable = 0, inspectorVtable = 0;
  uintptr_t logicTick = 0;          // FUN_1406b2b90: SteamAPI_RunCallbacks + cmSteamProcessCallbacks, once per frame
  ViewStageFn viewStage = nullptr;  // FUN_14010df50
  void(__fastcall* saveCampaign)(uintptr_t view) = nullptr;  // SV1: FUN_140112400, what the Save button does
  uintptr_t opChannel = 0, opVtable = 0;
  OpInitFn opInit = nullptr;
  SubscribeFn subscribe = nullptr;  // FUN_140aa4240 (1.0.6.7)
  using FireEventFn = void(__fastcall*)(uintptr_t widget, int event);
  FireEventFn fireEvent = nullptr;  // FUN_140ac2970 (1.0.6.9): notify a widget's subscribers of an event
  uintptr_t viewEvent = 0;          // FUN_14010b1d0 (1.0.6.7): view event handler, switch on event+8
  uintptr_t buyAndStage = 0, sell = 0, resupplyOne = 0, resupplyAll = 0, unstageAll = 0, researchNode = 0;
  uintptr_t setNextMap = 0;  // FUN_140112b30 (1.0.6.9): view+0x400 = point name, preview picture, view event 0x12
  DefKeyCtorFn defKeyCtor = nullptr;  // FUN_140556400 (1.0.6.7)
  DefKeyDtorFn defKeyDtor = nullptr;  // ctor + 0xe0
  DefLookupFn defLookup = nullptr;    // FUN_140d340d0: unit definition by name (squads loader)
  // Research replay pieces (call targets inside the node handler and View::Research)
  CostCheckFn costCheck = nullptr;
  WalletSubFn walletSub = nullptr;
  AddResearchFn addResearch = nullptr;
  ResearchGetterFn researchGetter = nullptr;
  MarkResearchedFn markResearched = nullptr;
  // Conquest MP mode (MULTIPLAYER menu entry -> single-player page -> Conquest menu)
  SetVisibleFn setVisible = nullptr;  // FUN_1400ed4f0
  LocEntryFn locEntry = nullptr;  // FUN_140485cd0: localization entry by key
  LocTextFn locText = nullptr;    // FUN_140506df0: entry -> const std::string* (UTF-8)
  // Opening a campaign by name (Load Conquest path, RE_NOTES section 12)
  OpenCampaignFn openCampaign = nullptr;    // FUN_140184100: new prep page + page->Load(name)
  CampaignMgrFn campaignMgr = nullptr;      // FUN_140119110: eCampaignManager singleton
  CampaignRescanFn campaignRescan = nullptr;  // FUN_1400d6b60: clear + rescan the campaign folder
  CampaignLookupFn campaignLookup = nullptr;  // FUN_1400d6190: entry by name or 0
  uintptr_t mpBind = 0, mpEvent = 0;  // eGUI_PageMultiplayer bind (vt[20]) + listener handler
  NavigateFn navigate = nullptr;      // FUN_140349e40
  PageManagerFn pageManager = nullptr;
  GameNewFn gameNew = nullptr;        // game operator new
  // Confirm dialog (GUI2::eStatusDialogPage), as the Conquest page's "save changes?" builds it.
  using DlgCtorFn = uintptr_t(__fastcall*)(uintptr_t mem);
  using DlgVoidFn = void(__fastcall*)(uintptr_t dlg);
  using DlgStrFn = void(__fastcall*)(uintptr_t dlg, const std::string* s);
  using DlgIntFn = void(__fastcall*)(uintptr_t dlg, int v);
  using DlgCallbackFn = void(__fastcall*)(uintptr_t dlg, uint64_t buttons, void* fn, int flag);
  using DlgShowFn = void(__fastcall*)(uintptr_t dlg, uint32_t mode, char direct);
  using PostEventFn = void(__fastcall*)(void* ev, int flag);
  DlgCtorFn dlgCtor = nullptr;          // FUN_140279dc0 (0x1f0 bytes)
  DlgVoidFn dlgInit = nullptr;          // FUN_14034a8b0
  DlgStrFn dlgTitle = nullptr;          // FUN_14027a890
  DlgIntFn dlgButtons = nullptr;        // FUN_14027a800 (+0x1ac: 4 = YES, 8 = NO)
  DlgStrFn dlgText = nullptr;           // FUN_14027a840
  DlgCallbackFn dlgCallback = nullptr;  // FUN_14027a530 (std::function<void(eStatusButton)>)
  DlgShowFn dlgShow = nullptr;          // FUN_140297fc0
  PostEventFn postEvent = nullptr;      // FUN_140663390
  uintptr_t pageCloseVtable = 0;        // Events::Dialog::cmPageClose (0x3fa)
  MenuPushFn menuPush = nullptr;      // FUN_140351730
  uintptr_t menuConquestVtable = 0, spPageVtable = 0;
} g;

PageDtorFn g_origPageDtor = nullptr;
PageVoidFn g_origPageShow = nullptr;
PageVoidFn g_origPageHide = nullptr;
TickFn g_origTick = nullptr;
ViewEventFn g_origViewEvent = nullptr;
ViewStageFn g_origViewStage = nullptr;
BuyAndStageFn g_origBuyAndStage = nullptr;
SellFn g_origSell = nullptr;
ResupplyOneFn g_origResupplyOne = nullptr;
ResupplyAllFn g_origResupplyAll = nullptr;
GetStageCPFn g_origGetStageCP = nullptr;
using TreeInitFn = void(__fastcall*)(uintptr_t tree);
TreeInitFn g_origTreeInit = nullptr;  // eGUI_CampaignResearchTree vt[19] (FUN_1400e06d0): builds the icons
using TreeDtorFn = uintptr_t(__fastcall*)(uintptr_t self, uint32_t flags);
TreeDtorFn g_origTreeDtor = nullptr;  // vt[0]: the tree is destroyed when the research screen closes
uintptr_t g_researchTree = 0;         // the research tree widget (icons map at +0x1d8)
StageResearchedFn g_origStageResearched = nullptr;
UnstageAllFn g_origUnstageAll = nullptr;
ResearchNodeFn g_origResearchNode = nullptr;
SetNextMapFn g_origSetNextMap = nullptr;
MpBindFn g_origMpBind = nullptr;
MpEventFn g_origMpEvent = nullptr;
PageVoidFn g_origSpShow = nullptr;
std::atomic<bool> g_conquestMp{false};  // true while the player came in through MULTIPLAYER > CONQUEST MP
bool g_clientMirror = false;            // logic thread: this prep page is a client mirror of a host's campaign
bool g_pendingConquestMenu = false;     // logic thread: push the Conquest menu once the single-player page shows
uintptr_t g_spPage = 0;                 // logic thread

std::atomic<uintptr_t> g_page{0};
std::atomic<uint32_t> g_pageShows{0}, g_pageHides{0}, g_pageDtors{0};
std::atomic<bool> g_installed{false};  // set last, after g is fully written
std::atomic<DWORD> g_logicThread{0};
std::atomic<uint64_t> g_logicTicks{0};
std::atomic<bool> g_wantSnapshot{false};  // set by the panel while it is visible

// Work queue executed on the logic thread inside the tick hook.
std::mutex g_queueMutex;
std::vector<std::function<void()>> g_queue;

void RunOnLogicThread(std::function<void()> fn) {
  std::lock_guard lock(g_queueMutex);
  g_queue.push_back(std::move(fn));
}

// Steam (flat API from the game's steam_api64.dll)
uint64_t g_mySteamId = 0;
std::string g_myPersona;

void ResolveSteamIdentity() {
  HMODULE steam = GetModuleHandleW(L"steam_api64.dll");
  if (!steam) return;
  using UserFn = void*(__cdecl*)();
  using GetIdFn = uint64_t(__cdecl*)(void*);
  using FriendsFn = void*(__cdecl*)();
  using NameFn = const char*(__cdecl*)(void*);
  auto user = reinterpret_cast<UserFn>(GetProcAddress(steam, "SteamAPI_SteamUser_v021"));
  auto getId = reinterpret_cast<GetIdFn>(GetProcAddress(steam, "SteamAPI_ISteamUser_GetSteamID"));
  auto friends = reinterpret_cast<FriendsFn>(GetProcAddress(steam, "SteamAPI_SteamFriends_v017"));
  auto name = reinterpret_cast<NameFn>(GetProcAddress(steam, "SteamAPI_ISteamFriends_GetPersonaName"));
  if (user && getId)
    if (void* u = user()) g_mySteamId = getId(u);
  if (friends && name)
    if (void* f = friends())
      if (const char* n = name(f)) g_myPersona = n;
  log::Writef("game: local SteamID %llu (persona length %zu)", (unsigned long long)g_mySteamId, g_myPersona.size());
}

// ---------------------------------------------------------------------------------------------
// Model reads (taken on the logic thread; the panel shows the latest copy)
// ---------------------------------------------------------------------------------------------
struct Squad {
  int id = 0, stage = 0, members = 0, alive = 0;
  float cp = 0;
  std::string name;
};

struct Player {
  uintptr_t ptr = 0;
  int key = 0, id = 0;
  std::string cls;
  int steamIdOffset = -1;  // offset of our own SteamID inside this object, if present
};

struct Snapshot {
  bool valid = false;
  uint64_t tick = 0;
  uintptr_t options = 0, squads = 0, page = 0, view = 0, inspector = 0, game = 0;
  std::string gameClass;
  int stageCount = 0, globalMaxCP = 0, specialCP = 0, emplacementCP = 0;
  std::vector<int> stageCap, stageCapFn;  // index = stage number (0 unused)
  std::vector<Squad> squadList;
  bool squadsOk = false;
  bool viewWalletOk = false, pageWalletOk = false;
  float viewWallet[4] = {}, pageWallet[4] = {};
  int played = 0, won = 0;
  std::vector<Player> players;
};

std::mutex g_snapMutex;
Snapshot g_snap;
uintptr_t g_lastGame = 0;  // logic thread only

bool IsObjectOf(uintptr_t obj, uintptr_t vtbl) { return obj && vtbl && ReadOr<uintptr_t>(obj, 0) == vtbl; }

void ReadSquads(Snapshot& s) {
  uintptr_t b = 0, e = 0;
  if (!Read(s.squads + off::kSquadsBegin, b) || !Read(s.squads + off::kSquadsEnd, e)) return;
  if (b == 0 && e == 0) { s.squadsOk = true; return; }
  if (e < b || (e - b) % off::kSquadStride != 0 || (e - b) / off::kSquadStride > 2000) return;
  for (uintptr_t p = b; p < e; p += off::kSquadStride) {
    Squad q;
    q.id = ReadOr<int>(p + off::kSqId, -1);
    q.stage = ReadOr<int>(p + off::kSqStage, -1);
    uintptr_t def = ReadOr<uintptr_t>(p + off::kSqDef, 0);
    if (def) {
      q.cp = ReadOr<float>(def + off::kDefCP, -1);
      if (!mem::ReadStdString(def + off::kDefName, q.name)) q.name = "?";
    }
    uintptr_t mb = ReadOr<uintptr_t>(p + off::kSqMembersBegin, 0), me = ReadOr<uintptr_t>(p + off::kSqMembersEnd, 0);
    if (me >= mb && (me - mb) / 4 < 256) {
      q.members = static_cast<int>((me - mb) / 4);
      for (uintptr_t m = mb; m < me; m += 4)
        if (ReadOr<int>(m, -1) != -1) ++q.alive;
    }
    s.squadList.push_back(std::move(q));
  }
  s.squadsOk = true;
}

bool ReadWallet(uintptr_t saveInfo, float (&out)[4]) {
  return Read(saveInfo + off::kInfoWallet + off::kWalletValues, out);
}

int FindQword(uintptr_t obj, size_t bytes, uint64_t value) {
  if (!value) return -1;
  std::vector<uint8_t> buf(bytes);
  if (!mem::SafeCopy(buf.data(), (void*)obj, bytes)) return -1;
  for (size_t i = 0; i + 8 <= bytes; i += 4) {
    uint64_t v;
    std::memcpy(&v, buf.data() + i, 8);
    if (v == value) return static_cast<int>(i);
  }
  return -1;
}

void ReadPlayers(Snapshot& s) {
  uintptr_t b = ReadOr<uintptr_t>(s.game + off::kGamePlayersBegin, 0);
  uintptr_t e = ReadOr<uintptr_t>(s.game + off::kGamePlayersEnd, 0);
  if (e < b || (e - b) / 8 > 32) return;
  for (uintptr_t p = b; p < e; p += 8) {
    Player pl;
    pl.ptr = ReadOr<uintptr_t>(p, 0);
    if (!pl.ptr) continue;
    pl.key = ReadOr<int>(pl.ptr + off::kPlayerKey, -1);
    pl.id = ReadOr<uint8_t>(pl.ptr + off::kPlayerId, 0xff);
    pl.cls = mem::ClassNameOf(pl.ptr);
    s.players.push_back(std::move(pl));
  }
}

Snapshot TakeSnapshot() {
  Snapshot s;
  s.valid = true;
  s.tick = g_logicTicks.load();
  s.options = g.options.Get();  // 0 until the game itself has initialised the singleton
  s.squads = g.squads.Get();
  if (s.options) {
    uintptr_t b = ReadOr<uintptr_t>(s.options + off::kOptStageCPBegin, 0);
    uintptr_t e = ReadOr<uintptr_t>(s.options + off::kOptStageCPEnd, 0);
    if (e >= b && (e - b) / 4 < 32) s.stageCount = static_cast<int>((e - b) / 4);
    s.globalMaxCP = ReadOr<int>(s.options + off::kOptGlobalMaxCP, -1);
    s.specialCP = ReadOr<int>(s.options + off::kOptSpecialCP, -1);
    s.emplacementCP = ReadOr<int>(s.options + off::kOptEmplacementCP, -1);
    s.stageCap.assign(s.stageCount + 3, 0);
    s.stageCapFn.assign(s.stageCount + 3, 0);
    for (int i = 1; i <= s.stageCount; ++i) s.stageCap[i] = ReadOr<int>(b + (i - 1) * 4, -1);
    s.stageCap[s.stageCount + 1] = s.specialCP;
    s.stageCap[s.stageCount + 2] = s.emplacementCP;
    if (g.getStageCP)
      for (int i = 1; i <= s.stageCount + 2; ++i) s.stageCapFn[i] = g.getStageCP(s.options, i);
  }
  if (s.squads) ReadSquads(s);

  s.page = g_page.load();
  if (s.page && !IsObjectOf(s.page, g.pageVtable)) s.page = 0;  // stale
  if (s.page) {
    s.view = ReadOr<uintptr_t>(s.page + off::kPageView, 0);
    if (g.viewVtable && !IsObjectOf(s.view, g.viewVtable)) s.view = 0;
    s.inspector = ReadOr<uintptr_t>(s.page + off::kPageInspector, 0);
    s.pageWalletOk = ReadWallet(s.page + off::kPageSaveInfo, s.pageWallet);
    s.played = ReadOr<int>(s.page + off::kPageSaveInfo + off::kInfoPlayedGames, -1);
    s.won = ReadOr<int>(s.page + off::kPageSaveInfo + off::kInfoWonGames, -1);
  }
  if (s.view) s.viewWalletOk = ReadWallet(s.view + off::kViewSaveInfo, s.viewWallet);

  if (g.currentGameGlobal) s.game = ReadOr<uintptr_t>(g.currentGameGlobal, 0);
  if (s.game) {
    s.gameClass = mem::ClassNameOf(s.game);
    ReadPlayers(s);
  }
  return s;
}

void DumpToLog(const Snapshot& s) {
  log::Writef("dump: tick %llu options %p squads %p page %p view %p inspector %p (%s) game %p (%s)",
              (unsigned long long)s.tick, (void*)s.options, (void*)s.squads, (void*)s.page, (void*)s.view,
              (void*)s.inspector, mem::ClassNameOf(s.inspector).c_str(), (void*)s.game, s.gameClass.c_str());
  log::Writef("dump: stages %d, GlobalMaxCP %d, SpecialCP %d, EmplacementCP %d", s.stageCount, s.globalMaxCP,
              s.specialCP, s.emplacementCP);
  for (int i = 1; i < static_cast<int>(s.stageCap.size()); ++i)
    log::Writef("dump:   stage %d cap %d (GetStageCP %d)", i, s.stageCap[i], s.stageCapFn[i]);
  if (s.viewWalletOk)
    log::Writef("dump: view wallet MP %.1f SP %.1f AP %.1f RP %.1f", s.viewWallet[0], s.viewWallet[1], s.viewWallet[2],
                s.viewWallet[3]);
  if (s.pageWalletOk)
    log::Writef("dump: page wallet MP %.1f SP %.1f AP %.1f RP %.1f, played %d won %d", s.pageWallet[0],
                s.pageWallet[1], s.pageWallet[2], s.pageWallet[3], s.played, s.won);
  log::Writef("dump: %zu squads (ok=%d)", s.squadList.size(), s.squadsOk);
  for (const Squad& q : s.squadList)
    log::Writef("dump:   id %d stage %d cp %.1f members %d/%d %s", q.id, q.stage, q.cp, q.alive, q.members,
                q.name.c_str());
  for (const Player& p : s.players)
    log::Writef("dump: battle player %p key %d id %d %s", (void*)p.ptr, p.key, p.id, p.cls.c_str());
}

// Logs everything we can learn about battle players once per battle (SteamID offset search, raw bytes).
void ProbePlayers(uintptr_t game) {
  Snapshot s;
  s.game = game;
  ReadPlayers(s);
  log::Writef("game: battle has %zu players; local SteamID %llu", s.players.size(), (unsigned long long)g_mySteamId);
  for (const Player& p : s.players) {
    int sidOff = FindQword(p.ptr, 0x800, g_mySteamId);
    log::Writef("game:   player %p key %d id %d %s; own SteamID at %s%x", (void*)p.ptr, p.key, p.id, p.cls.c_str(),
                sidOff >= 0 ? "+0x" : "(not found)", sidOff >= 0 ? sidOff : 0);
    uint8_t raw[0x40] = {};
    if (mem::SafeCopy(raw, (void*)p.ptr, sizeof(raw))) {
      char line[3 * sizeof(raw) + 1] = {};
      for (size_t i = 0; i < sizeof(raw); ++i) std::snprintf(line + 3 * i, 4, "%02x ", raw[i]);
      log::Writef("game:     raw[0..40) %s", line);
    }
    // Pointer members that might be a profile/peer object holding the SteamID.
    for (uintptr_t o = 0x8; o < 0x400; o += 8) {
      uintptr_t q = ReadOr<uintptr_t>(p.ptr + o, 0);
      if (q < 0x10000 || (q & 7)) continue;
      int inner = FindQword(q, 0x200, g_mySteamId);
      if (inner >= 0)
        log::Writef("game:     own SteamID at [player+0x%llx]+0x%x (%s)", (unsigned long long)o, inner,
                    mem::ClassNameOf(q).c_str());
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Actions (always executed on the logic thread)
// ---------------------------------------------------------------------------------------------
void ActionStageSquad(int squadId, int stage) {
  uintptr_t page = g_page.load();
  if (!page || !IsObjectOf(page, g.pageVtable) || !g.viewStage) {
    log::Write("action: stage squad: prep page not open");
    return;
  }
  uintptr_t view = ReadOr<uintptr_t>(page + off::kPageView, 0);
  if (!IsObjectOf(view, g.viewVtable)) {
    log::Write("action: stage squad: no overview view");
    return;
  }
  bool ok = g.viewStage(view, &squadId, stage);
  log::Writef("action: view->StageSquad(id %d, stage %d) = %d (thread %lu)", squadId, stage, ok, GetCurrentThreadId());
}

void ActionSpawnStage(int stage, int playerId) {
  uintptr_t game = g.currentGameGlobal ? ReadOr<uintptr_t>(g.currentGameGlobal, 0) : 0;
  if (!game || !g.opVtable || !g.opChannel || !g.opInit) {
    log::Write("action: spawn stage: not in a battle or operation pieces missing");
    return;
  }
  alignas(16) uint8_t op[off::kOpSize] = {};
  *reinterpret_cast<uintptr_t*>(op) = g.opVtable;
  *reinterpret_cast<uint16_t*>(op + off::kOpKind) = off::kOpSpawnStage;
  *reinterpret_cast<uintptr_t*>(op + off::kOpChannel) = g.opChannel;
  g.opInit(op);  // clears mask + fields, like the game's own button handler
  uint16_t mask = 0x04;
  *reinterpret_cast<int*>(op + off::kOpStage) = stage;
  op[off::kOpPlayer] = 0xff;
  if (playerId >= 0 && playerId < 0x12) {
    op[off::kOpPlayer] = static_cast<uint8_t>(playerId);
    mask |= 0x20;
  }
  *reinterpret_cast<uint16_t*>(op + off::kOpMask) = mask;
  auto send = reinterpret_cast<OpSendFn>(ReadOr<uintptr_t>(g.opVtable, 0));
  send(op);
  log::Writef("action: sent eOperation spawn stage %d to player %d (mask 0x%x, thread %lu)", stage, playerId, mask,
              GetCurrentThreadId());
}

// ---------------------------------------------------------------------------------------------
// Native co-op UI ("Conquest MP" prep screen). Widgets come from the goh_coop layout mod
// (tools/build_layout_mod.ps1) and are driven through the game's own GUI2 calls.
// Logic/UI thread only (the GUI is not thread-safe).
// Stage N (1..4) is player N's army. Until the planning-room networking lands, the room holds
// only the local player (the host) in slot 1.
// ---------------------------------------------------------------------------------------------
uintptr_t FindChild(uintptr_t dialog, const char* id) {
  uintptr_t vt = ReadOr<uintptr_t>(dialog, 0);
  auto fn = reinterpret_cast<FindChildFn>(ReadOr<uintptr_t>(vt + off::kDialogFindChildVt, 0));
  if (!fn) return 0;
  std::string s(id);
  return fn(dialog, &s);
}

// GUI2 widget geometry (RE 2026-11-29): +0x98/+0x9c position relative to the parent, +0xa0/+0xa4
// size, +0xf0 parent, +0xd8/+0xe0 children vector, +0x48 flags (bit 0x2 visible), +0x58 id.
struct WidgetHit {
  uintptr_t w = 0;
  float x = 0, y = 0, wd = 0, ht = 0;  // absolute, in game pixels
};
// Appends every visible widget under (px, py), outermost first, deepest last (later siblings
// are drawn on top, so they win).
void HitChain(uintptr_t w, float ox, float oy, float px, float py, std::vector<WidgetHit>& out, int depth) {
  if (!w || depth > 40 || !(ReadOr<uint32_t>(w + 0x48, 0) & 2)) return;
  const float x = ox + ReadOr<int>(w + 0x98, 0), y = oy + ReadOr<int>(w + 0x9c, 0);
  const float wd = static_cast<float>(ReadOr<int>(w + 0xa0, 0)), ht = static_cast<float>(ReadOr<int>(w + 0xa4, 0));
  const bool inside = px >= x && py >= y && px < x + wd && py < y + ht;
  if (depth > 0 && !inside) return;  // the root may be zero-sized; its children still count
  if (inside) out.push_back(WidgetHit{w, x, y, wd, ht});
  uintptr_t b = ReadOr<uintptr_t>(w + 0xd8, 0), e = ReadOr<uintptr_t>(w + 0xe0, 0);
  if (!b || e < b || e - b > 0x2000) return;
  // Every child under the point is explored and the deepest branch wins (topmost on a tie):
  // overlay layers such as the drag-and-drop panel cover the cards without containing them.
  std::vector<WidgetHit> best;
  for (uintptr_t c = e; c > b; c -= 8) {
    std::vector<WidgetHit> sub;
    HitChain(ReadOr<uintptr_t>(c - 8, 0), x, y, px, py, sub, depth + 1);
    if (sub.size() > best.size()) best.swap(sub);
  }
  out.insert(out.end(), best.begin(), best.end());
}

void SetText(uintptr_t widget, const std::string& text) {
  uintptr_t vt = ReadOr<uintptr_t>(widget, 0);
  auto fn = reinterpret_cast<SetTextFn>(ReadOr<uintptr_t>(vt + off::kWidgetSetTextVt, 0));
  if (fn) fn(widget, &text);
}

const char* Roman(int n) {
  static const char* r[] = {"0", "I", "II", "III", "IV", "V", "VI", "VII", "VIII"};
  return (n >= 0 && n <= 8) ? r[n] : "?";
}

// Shortens to at most n characters with a trailing "..." (the COMMANDERS tile is a fixed width).
std::string Clip(std::string s, size_t n) {
  if (s.size() > n && n > 3) s = s.substr(0, n - 3) + "...";
  return s;
}

std::string Upper(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

// "single_officer(ger)" -> "Officer", "squad_regular_vet_con(ger)" -> "Regular vet con"
std::string PrettyUnit(std::string n) {
  if (auto p = n.find('('); p != std::string::npos) n.erase(p);
  for (const char* pre : {"single_", "squad_"})
    if (n.rfind(pre, 0) == 0) n.erase(0, std::strlen(pre));
  for (char& c : n)
    if (c == '_') c = ' ';
  if (!n.empty()) n[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(n[0])));
  return n;
}

// Localized text for a key, "" if the game has no entry for it. Logic thread.
std::string Localize(const std::string& key) {
  if (!g.locEntry || !g.locText) return {};
  uintptr_t entry = g.locEntry(key.c_str());
  if (!entry) return {};
  const std::string* s = g.locText(entry);
  std::string out;
  if (!s || !mem::ReadStdString(reinterpret_cast<uintptr_t>(s), out, 512)) return {};
  if (out.empty() || out == key || out.find(key) != std::string::npos) return {};  // missing -> key echoed
  // Strip the game's inline markup, e.g. "<c(A5A095)>(2)</c> Rifle squad".
  std::string clean;
  bool tag = false;
  for (char c : out) {
    if (c == '<') tag = true;
    else if (c == '>') tag = false;
    else if (!tag) clean += c;
  }
  return clean;
}

// "squad_regular_con(ger)" -> "(2) Rifle squad", "47mm_pakt" -> "4.7cm PaK(t)" (cached).
std::string UnitDisplayName(const std::string& name) {
  static std::map<std::string, std::string> cache;
  if (auto it = cache.find(name); it != cache.end()) return it->second;
  std::string s = Localize("desc/squad/" + name);
  if (s.empty()) s = Localize("desc/entity/" + name);
  if (s.empty()) s = PrettyUnit(name);
  cache[name] = s;
  return s;
}

struct CoopPlayer {
  bool present = false;
  std::string name;
  uint64_t steamId = 0;
  bool ready = false;
  std::string status;
};

struct CoopUi {
  uintptr_t view = 0, page = 0, tried = 0;
  uintptr_t tile = 0;  // COMMANDERS tile (goh_commanders), hidden as a whole outside Conquest MP
  uintptr_t title = 0, stageOwner = 0, ready = 0, roomStatus = 0, feed[4] = {};
  uintptr_t army[4] = {}, name[4] = {}, info[4] = {}, state[4] = {};  // tile rows, player i = stage i+1
  uintptr_t tabButtons[4] = {};  // eDraggableTabButton of stage1..stage4 (tab entry +0x40)
  uintptr_t tabPics[4] = {};     // its spare ePictureDialog (+0x158): the player's Steam avatar
  uintptr_t rowPics[4] = {};     // goh_cmd_N_pic: Steam avatar on each COMMANDERS row
  int rowPicTries[4] = {};
  uintptr_t rings[4] = {};       // goh_cmd_N_ring: eProgressBar behind the picture, the player's color
  uint64_t tabAvatarId[4] = {};  // SteamID currently shown
  int tabAvatarTries[4] = {};    // re-applies left (the image arrives asynchronously)
  uintptr_t invite = 0;          // INVITE (host only)
  std::string last[40];  // last text per widget slot (SetText only on change)
  int visible = -1;      // -1 unknown, else whether our widgets are shown (Conquest MP mode)
} g_cui;  // logic thread only

CoopPlayer g_room[4];             // slot i = stage i+1 (logic thread only)
std::vector<std::string> g_feed;  // newest last

int LocalSlot() { return (room::GetRole() != room::Role::None && room::MySlot() >= 0) ? room::MySlot() : 0; }

void CoopFeed(const std::string& line) {
  g_feed.push_back(line);
  if (g_feed.size() > 20) g_feed.erase(g_feed.begin());
  log::Writef("feed: %s", line.c_str());
}

void SetIfChanged(int slot, uintptr_t w, const std::string& text) {
  if (!w || g_cui.last[slot] == text) return;
  g_cui.last[slot] = text;
  SetText(w, text);
}

uintptr_t BindText(uintptr_t dialog, const char* id) {
  uintptr_t w = FindChild(dialog, id);
  std::string cls = mem::ClassNameOf(w);
  if (!w || cls.find("eStaticText") == std::string::npos) {
    log::Writef("ui: %s missing (%p %s)", id, (void*)w, cls.c_str());
    return 0;
  }
  return w;
}

// Selected stage tab of the overview (FUN_140311760 + FUN_1400ee2e0 are plain field reads).
int SelectedStage(uintptr_t view) {
  uintptr_t panel = ReadOr<uintptr_t>(view + off::kViewStageTabs, 0);
  if (!panel) return -1;
  int idx = ReadOr<int>(panel + off::kTabPanelSelected, -1);
  uintptr_t tabs = ReadOr<uintptr_t>(panel + off::kTabPanelTabs, 0);
  if (idx < 0 || !tabs) return -1;
  uintptr_t tab = ReadOr<uintptr_t>(tabs + static_cast<uintptr_t>(idx) * off::kTabStride + off::kTabWidget, 0);
  return tab ? ReadOr<int>(tab + off::kTabStage, -1) : -1;
}

// Selects the stage tab "stage<N>" like a click on it: the panel's select + its selection-changed
// event (the view listens to that and shows the stage).
void SelectStageTab(uintptr_t view, int stage) {
  uintptr_t panel = ReadOr<uintptr_t>(view + off::kViewStageTabs, 0);
  if (!panel || !g.fireEvent) return;
  uintptr_t b = ReadOr<uintptr_t>(panel + off::kTabPanelTabs, 0), e = ReadOr<uintptr_t>(panel + off::kTabPanelTabs + 8, 0);
  const std::string want = "stage" + std::to_string(stage);
  int idx = 0;
  for (uintptr_t t = b; t && t < e && idx < 16; t += off::kTabStride, ++idx) {
    std::string nm;
    mem::ReadStdString(t, nm);
    if (nm != want) continue;
    using SelectFn = void(__fastcall*)(uintptr_t, int);
    auto sel = reinterpret_cast<SelectFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(panel, 0) + off::kTabPanelSelectVt, 0));
    if (!sel) return;
    // select() only shows the new tab; a real click first deselects the old one. Mirror what
    // select() does, inverted: uncheck its button (+0x160, vt+0x228) and hide its content
    // (visible/enabled bits 2|4 at +0x48, vt+0x28 / vt+0x30).
    const int cur = ReadOr<int>(panel + off::kTabPanelSelected, -1);
    if (cur == idx) return;
    if (cur >= 0 && b + static_cast<uintptr_t>(cur) * off::kTabStride < e) {
      const uintptr_t old = b + static_cast<uintptr_t>(cur) * off::kTabStride;
      using VoidFn = void(__fastcall*)(uintptr_t);
      if (uintptr_t ob = ReadOr<uintptr_t>(old + off::kTabButton, 0); ob && ReadOr<uint8_t>(ob + 0x160, 0)) {
        *reinterpret_cast<uint8_t*>(ob + 0x160) = 0;
        reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(ob, 0) + 0x228, 0))(ob);
      }
      if (uintptr_t oc = ReadOr<uintptr_t>(old + off::kTabWidget, 0)) {
        uint32_t& fl = *reinterpret_cast<uint32_t*>(oc + 0x48);
        if (fl & 2) { fl &= ~2u; reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(oc, 0) + 0x28, 0))(oc); }
        if (fl & 4) { fl &= ~4u; reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(oc, 0) + 0x30, 0))(oc); }
      }
    }
    sel(panel, idx);
    g.fireEvent(panel, off::kEventSelectionChanged);
    log::Writef("ui: selected army %d (tab %d)", stage, idx);
    return;
  }
}

void FindHintOffset(uintptr_t w);
uint64_t g_rowAvatarId[4] = {~0ull, ~0ull, ~0ull, ~0ull};  // SteamID shown per COMMANDERS row

void CoopUiBind(uintptr_t page, uintptr_t view) {
  g_cui = CoopUi{};
  for (uint64_t& a : g_rowAvatarId) a = ~0ull;  // new widgets: set every avatar again
  g_cui.tried = view;
  g_cui.view = view;
  g_cui.page = page;
  g_cui.tile = FindChild(view, "goh_commanders");
  g_cui.title = BindText(view, "goh_mode_title");
  for (int i = 0; i < 4; ++i) {
    char id[32];
    std::snprintf(id, sizeof(id), "goh_cmd_%d_army", i + 1);
    if (uintptr_t b = FindChild(view, id); b && g.subscribe &&
        (mem::ClassNameOf(b).find("eAvatarView") != std::string::npos || mem::ClassNameOf(b).find("eFrameButton") != std::string::npos)) {
      *reinterpret_cast<uint8_t*>(b + off::kButtonFlags) = ReadOr<uint8_t>(b + off::kButtonFlags, 0) | 1;
      g.subscribe(b, view, off::kEventClick, off::kCodeArmy1 + i);
      g_cui.army[i] = b;
    }
    std::snprintf(id, sizeof(id), "goh_cmd_%d_pic", i + 1);
    if (uintptr_t pic = FindChild(view, id); pic && mem::ClassNameOf(pic).find("ePictureDialog") != std::string::npos)
      g_cui.rowPics[i] = pic;
    std::snprintf(id, sizeof(id), "goh_cmd_%d_ring", i + 1);
    if (uintptr_t ring = FindChild(view, id); ring && mem::ClassNameOf(ring).find("eProgressBar") != std::string::npos)
      g_cui.rings[i] = ring;
    std::snprintf(id, sizeof(id), "goh_cmd_%d_name", i + 1);
    g_cui.name[i] = BindText(view, id);
    std::snprintf(id, sizeof(id), "goh_cmd_%d_info", i + 1);
    g_cui.info[i] = BindText(view, id);
    std::snprintf(id, sizeof(id), "goh_cmd_%d_state", i + 1);
    g_cui.state[i] = BindText(view, id);
    std::snprintf(id, sizeof(id), "goh_feed_%d", i + 1);
    g_cui.feed[i] = BindText(view, id);
  }
  FindHintOffset(g_cui.army[0]);
  g_cui.stageOwner = BindText(view, "goh_stage_owner");
  g_cui.roomStatus = BindText(view, "goh_room_status");
  uintptr_t ready = FindChild(view, "goh_ready");
  if (ready && mem::ClassNameOf(ready).find("eFrameButton") != std::string::npos && g.subscribe) {
    uint8_t flags = ReadOr<uint8_t>(ready + off::kButtonFlags, 0);
    *reinterpret_cast<uint8_t*>(ready + off::kButtonFlags) = flags | 1;  // as the view does before subscribing
    g.subscribe(ready, view, off::kEventClick, off::kCodeReady);
    g_cui.ready = ready;
  }
  uintptr_t invite = FindChild(view, "goh_invite");
  if (invite && mem::ClassNameOf(invite).find("eFrameButton") != std::string::npos && g.subscribe) {
    uint8_t flags = ReadOr<uint8_t>(invite + off::kButtonFlags, 0);
    *reinterpret_cast<uint8_t*>(invite + off::kButtonFlags) = flags | 1;
    g.subscribe(invite, view, off::kEventClick, off::kCodeInvite);
    g_cui.invite = invite;
  }
  // Log the selected stage tab's class so we can find its title/icon children for player names.
  uintptr_t panel = ReadOr<uintptr_t>(view + off::kViewStageTabs, 0);
  log::Writef("ui: stage tab panel %p (%s)", (void*)panel, mem::ClassNameOf(panel).c_str());
  // Header buttons of the player stages (names go on them).
  if (panel) {
    uintptr_t tb = ReadOr<uintptr_t>(panel + off::kTabPanelTabs, 0), te = ReadOr<uintptr_t>(panel + off::kTabPanelTabs + 8, 0);
    for (uintptr_t t = tb; t && t < te && t < tb + 16 * off::kTabStride; t += off::kTabStride) {
      std::string nm;
      mem::ReadStdString(t, nm);
      if (nm.size() == 6 && nm.rfind("stage", 0) == 0 && nm[5] >= '1' && nm[5] <= '4') {
        uintptr_t btn = ReadOr<uintptr_t>(t + off::kTabButton, 0);
        // The header button = picture radio button (+0x148) + an empty eTextbutton (+0x150): the label.
        uintptr_t pic = ReadOr<uintptr_t>(btn + off::kTabButtonPicture, 0);
        if (mem::ClassNameOf(btn).find("eDraggableTabButton") != std::string::npos) {
          g_cui.tabButtons[nm[5] - '1'] = btn;
          if (mem::ClassNameOf(pic).find("ePictureDialog") != std::string::npos) g_cui.tabPics[nm[5] - '1'] = pic;
        }
      }
    }
  }
  // One-time probe: dump each tab entry (stride 0x58) to find the header buttons.
  static bool dumped = false;
  if (panel && !dumped) {
    dumped = true;
    uintptr_t b = ReadOr<uintptr_t>(panel + off::kTabPanelTabs, 0), e = ReadOr<uintptr_t>(panel + off::kTabPanelTabs + 8, 0);
    log::Writef("ui: tabs %p..%p (%lld entries)", (void*)b, (void*)e, (long long)((e > b) ? (e - b) / off::kTabStride : -1));
    for (uintptr_t t = b; t && t < e && t < b + 12 * off::kTabStride; t += off::kTabStride) {
      std::string line;
      for (uintptr_t o = 0; o < off::kTabStride; o += 8) {
        uintptr_t q = ReadOr<uintptr_t>(t + o, 0);
        std::string c = mem::ClassNameOf(q);
        char buf[160];
        std::snprintf(buf, sizeof(buf), " +%02llx=%llx%s%s", (unsigned long long)o, (unsigned long long)q, c.empty() ? "" : ":", c.c_str());
        line += buf;
      }
      std::string name;
      mem::ReadStdString(t, name);
      log::Writef("ui: tab [%s]%s", name.c_str(), line.c_str());
    }
    // The panel object itself: pointer-sized fields with class names (header container etc.).
    std::string pl;
    for (uintptr_t o = 0x150; o < 0x1c0; o += 8) {
      uintptr_t q = ReadOr<uintptr_t>(panel + o, 0);
      std::string c = mem::ClassNameOf(q);
      if (!c.empty()) { char buf[160]; std::snprintf(buf, sizeof(buf), " +%llx:%s", (unsigned long long)o, c.c_str()); pl += buf; }
    }
    log::Writef("ui: panel fields%s", pl.c_str());
  }
  log::Writef("ui: bound view %p page %p: tile %p (%s) title %d rows %d%d%d%d owner %d ready %d status %d feed %d%d%d%d tabs %d%d%d%d",
              (void*)view, (void*)page, (void*)g_cui.tile, mem::ClassNameOf(g_cui.tile).c_str(), !!g_cui.title,
              !!g_cui.name[0], !!g_cui.name[1], !!g_cui.name[2], !!g_cui.name[3], !!g_cui.stageOwner, !!g_cui.ready,
              !!g_cui.roomStatus, !!g_cui.feed[0], !!g_cui.feed[1], !!g_cui.feed[2], !!g_cui.feed[3],
              !!g_cui.tabButtons[0], !!g_cui.tabButtons[1], !!g_cui.tabButtons[2], !!g_cui.tabButtons[3]);
  if (!g_cui.title && !g_cui.ready) log::Write("ui: no goh_ widgets: is the goh_coop mod enabled in the game's mod options?");
}

bool OverwriteGameString(uintptr_t str, const std::string& text);  // (army caps section)
int g_dbgOff = 0;  // test switches (cmd "dbgoff N"): 1 tab avatar picture, 2 row avatar, 4 tooltips, 8 tab mouse flags, 16 research labels
bool g_demoPics = false;  // dev "demonames 1": no real Steam pictures (public screenshots)

// Tooltip text offset inside a widget, found once from our army button's layout hint.
int g_hintOff = -1;
void FindHintOffset(uintptr_t w) {
  if (g_hintOff >= 0 || !w) return;
  for (int o = 0x40; o < 0x400; o += 8) {
    std::string s;
    if (mem::ReadStdString(w + o, s, 64) && s == "Show this army") {
      g_hintOff = o;
      log::Writef("ui: widget tooltip text at +0x%x", o);
      return;
    }
  }
  log::Write("ui: tooltip text offset not found");
}

void SetTooltip(uintptr_t w, const std::string& text) {
  if (w && g_hintOff >= 0 && !(g_dbgOff & 4)) OverwriteGameString(w + g_hintOff, Clip(text, 15));
}

// Army tab i: the player's Steam avatar on the tab, their name in its tooltip.
void UpdateArmyTab(int i, const CoopPlayer& p) {
  uintptr_t pic = g_cui.tabPics[i], btn = g_cui.tabButtons[i];
  const uint64_t id = p.present ? (g_demoPics ? 1ull : p.steamId) : 0;  // demo: Steam's neutral picture
  const std::string tip = p.present ? Upper(p.name) : std::string("Open slot");
  SetTooltip(btn, tip);
  SetTooltip(ReadOr<uintptr_t>(btn + 0x148, 0), tip);  // the picture radio button takes the hover
  SetTooltip(pic, tip);
  if (!pic || !g.avatarTex || !g.setPicture) return;
  if (id != g_cui.tabAvatarId[i]) {
    g_cui.tabAvatarId[i] = id;
    g_cui.tabAvatarTries[i] = 12;
    if (id) steam::RequestUserInfo(id);
    if (g.setVisible) g.setVisible(pic, id != 0);
    if (!(g_dbgOff & 8)) *reinterpret_cast<uint32_t*>(pic + 0x48) |= 0x40;  // take the mouse so hovering the avatar shows the tooltip
    if (!(g_dbgOff & 8)) *reinterpret_cast<uint16_t*>(pic + 0x4c) |= 0x06;  // (same bits as the badge button next to it)
  }
  if (!id || (g_dbgOff & 1) || g_cui.tabAvatarTries[i] <= 0 || (g_logicTicks.load() % 60) >= 10) return;
  --g_cui.tabAvatarTries[i];
  uintptr_t tex = g.avatarTex(&id, 0);
  g.setPicture(pic + 0x148, 0, tex);
  using SizeFn = void(__fastcall*)(uintptr_t, const int*);
  const int size[2] = {16, 16};
  reinterpret_cast<SizeFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(pic, 0) + 0x1c8, 0))(pic, size);
  if (tex) {  // drop our reference (the picture holds its own), never the last one
    volatile LONG* refs = reinterpret_cast<volatile LONG*>(tex + 8);
    if (*refs > 1) InterlockedDecrement(refs);
  }
}

// COMMANDERS row avatar: a plain PictureDialog from the layout, filled the same way as the army
// tabs. (The game's own AvatarView widget crashed the page teardown, see 0.15.1.)
void SetRowAvatar(int i, uint64_t id) {
  uintptr_t pic = g_cui.rowPics[i];
  if (!pic || (g_dbgOff & 2) || !g.avatarTex || !g.setPicture) return;
  if (g_rowAvatarId[i] != id) {
    g_rowAvatarId[i] = id;
    g_cui.rowPicTries[i] = 12;
    if (id) steam::RequestUserInfo(id);
    if (g.setVisible) g.setVisible(pic, id != 0);
  }
  if (!id || g_cui.rowPicTries[i] <= 0 || (g_logicTicks.load() % 60) >= 10) return;
  --g_cui.rowPicTries[i];  // re-applied a few times while Steam downloads the image
  uintptr_t tex = g.avatarTex(&id, 0);
  g.setPicture(pic + 0x148, 0, tex);
  if (tex) {  // drop our reference (the picture holds its own), never the last one
    volatile LONG* refs = reinterpret_cast<volatile LONG*>(tex + 8);
    if (*refs > 1) InterlockedDecrement(refs);
  }
}

uintptr_t CurrentView();

// Player colors are tied to the Steam account (same color every session, like a locator bar):
// palette index = hash of the SteamID. In a room, a later slot that collides with an earlier one
// takes the next free color, so the 4 players always differ.
constexpr unsigned kPalette[12] = {0x4FA3FF, 0xFF6B5A, 0x6BD46B, 0xFFD24D, 0xC77DFF, 0xFF9F43,
                                   0x3ED9D9, 0xFF7EB6, 0xA3E048, 0xB0B7C3, 0x8C7CFF, 0xE8C39E};

unsigned PlayerRgb(int slot) {
  int used[4] = {-1, -1, -1, -1};
  for (int i = 0; i <= slot && i < 4; ++i) {
    uint64_t id = g_room[i].present ? g_room[i].steamId : 0;
    if (!id) id = 0x9E3779B97F4A7C15ull * (i + 1);  // open slot: a fixed color per slot
    uint64_t h = id * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    int c = static_cast<int>(h % 12);
    for (int tries = 0; tries < 12; ++tries) {
      bool taken = false;
      for (int j = 0; j < i; ++j) taken = taken || used[j] == c;
      if (!taken) break;
      c = (c + 1) % 12;
    }
    used[i] = c;
  }
  return kPalette[used[slot & 3] < 0 ? 0 : used[slot & 3]];
}

std::string ColorTag(int slot) {
  char b[16];
  std::snprintf(b, sizeof(b), "<c(%06x)>", PlayerRgb(slot));
  return b;
}

// Which Conquest screen this game shows (presence).
std::string LocalScreen() {
  if (g_lastGame) return "BATTLE";
  if (!CurrentView()) return "MENU";
  const uintptr_t t = g_researchTree;
  if (t && (ReadOr<uint32_t>(t + 0x48, 0) & 2) && mem::ClassNameOf(t).find("eGUI_CampaignResearchTree") != std::string::npos)
    return "RESEARCH";  // bit 1 at +0x48 = visible (FUN_1400ed4f0)
  return "PREP";
}

// The unit selected in the recruit list (presence "focus").
std::string LocalFocus() {
  const uintptr_t view = CurrentView();
  const uintptr_t portrait = view ? ReadOr<uintptr_t>(view + off::kViewSelectedPortrait, 0) : 0;
  if (!portrait || mem::ClassNameOf(portrait).find("ReinforcementsPortrait") == std::string::npos) return {};
  const uintptr_t def = ReadOr<uintptr_t>(portrait + off::kPortraitDef, 0);
  std::string name;
  return (def && mem::ReadStdString(def + off::kDefName, name, 96)) ? name : std::string();
}

// Sends this game's presence and turns the others' into cursors on the same screen.
std::string PingTargetAt(const std::string& screen, float px, float py, std::string* label);
bool ResolvePingTarget(const std::string& target, float& x, float& y, float& wd, float& ht);
void ResearchButtonOutlines(const std::string& screen);
HWND GameHwnd();
unsigned PlayerRgb(int slot);

int g_fakePres = 0;  // dev "fakepres 1": the loopback friend circles its cursor on our screen and pings; 2: it sits in the research tree

void PresenceTick() {
  static bool hadCursors = false;
  if (room::GetRole() == room::Role::None) {
    if (hadCursors) {
      overlay::SetRemoteCursors(nullptr, 0);
      overlay::SetOutlines(nullptr, 0);
    }
    hadCursors = false;
    return;
  }
  float x = -1, y = -1;
  const bool inside = overlay::LocalCursor(x, y);
  const std::string screen = LocalScreen();
  room::SetMyPresence(screen, inside ? x : -1.f, inside ? y : -1.f, LocalFocus());
  if (g_fakePres && (g_logicTicks.load() % 6) == 0) {
    const float t = static_cast<float>(GetTickCount64() % 8000) / 8000.0f * 6.2832f;
    room::LoopbackPresence(g_fakePres == 2 ? std::string("RESEARCH") : screen, 0.45f + 0.2f * std::cos(t), 0.45f + 0.2f * std::sin(t),
                           "Panzer IV Ausf. H");
  }
  static unsigned long long lastFakePing = 0;
  if (g_fakePres == 1 && GetTickCount64() - lastFakePing > 3000) {  // rotates: veteran card, army card, empty space
    static int n = 0;
    lastFakePing = GetTickCount64();
    const int k = n++ % 3;
    if (screen == "RESEARCH") room::LoopbackPing(screen, 0.5f, 0.5f, "Call-in Stage", k == 2 ? "" : "R:reinforcement_stage_3");
    else if (k == 0) room::LoopbackPing(screen, 0.62f, 0.3f, "Veteran squad", "V:1");
    else if (k == 1) room::LoopbackPing(screen, 0.8f, 0.3f, "leIG 18", "A:0");
    else room::LoopbackPing(screen, 0.55f, 0.75f, "", "");
  }
  // Pings: middle-click on the prep/research screen. On a card or research node, everyone's game
  // outlines its own copy of it; on empty space, a ring marks the spot.
  {
    static unsigned long long lastPing = 0;
    float px = 0, py = 0;
    RECT rc{};
    const bool haveRc = GameHwnd() && GetClientRect(GameHwnd(), &rc) && rc.right > 0 && rc.bottom > 0;
    if (overlay::TakeLocalPing(px, py) && (screen == "PREP" || screen == "RESEARCH") && haveRc &&
        GetTickCount64() - lastPing > 400) {
      lastPing = GetTickCount64();
      std::string label;
      const std::string target = PingTargetAt(screen, px * rc.right, py * rc.bottom, &label);
      room::SendPing(screen, px, py, label, target);
    }
    room::PingEvent e;
    while (room::TakePing(e)) {
      if (e.screen != screen || e.slot < 0 || e.slot >= 4 || !haveRc) continue;
      overlay::Ping p;
      p.x = e.x;
      p.y = e.y;
      p.rgb = PlayerRgb(e.slot);
      const std::string who = Clip(Upper(room::Slot(e.slot).name), 16);
      std::snprintf(p.name, sizeof(p.name), "%s", who.c_str());
      if (!e.focus.empty()) std::snprintf(p.label, sizeof(p.label), "%s", Clip(e.focus, 28).c_str());
      float x, y, wd, ht;
      if (!e.target.empty()) {
        if (!ResolvePingTarget(e.target, x, y, wd, ht)) {  // not on our screen right now (other tab, scrolled)
          CoopFeed(ColorTag(e.slot) + who + "<c(9a8f80)> pinged " + (e.focus.empty() ? std::string("something") : e.focus));
          log::Writef("ping: slot %d target %s not visible here", e.slot, e.target.c_str());
          continue;
        }
        p.hasRect = true;
        p.rx = x / rc.right;
        p.ry = y / rc.bottom;
        p.rw = wd / rc.right;
        p.rh = ht / rc.bottom;
      }
      overlay::AddPing(p);
      log::Writef("ping: slot %d on %s target '%s' %s", e.slot, e.screen.c_str(), e.target.c_str(), p.hasRect ? "outlined" : "ring");
    }
  }
  if ((g_logicTicks.load() % 10) == 0) ResearchButtonOutlines(screen);
  if ((g_logicTicks.load() % 3) != 0) return;
  overlay::RemoteCursor list[4];
  int n = 0;
  const int me = room::MySlot();
  const uint64_t now = GetTickCount64();
  if (screen == "PREP" || screen == "RESEARCH") {
    for (int i = 0; i < 4; ++i) {
      const room::Presence& pr = room::PresenceOf(i);
      if (i == me || !room::Slot(i).present || !pr.at || now - pr.at > 5000) continue;
      if (pr.screen != screen || pr.x < 0 || pr.y < 0) continue;
      overlay::RemoteCursor& c = list[n++];
      c.x = pr.x;
      c.y = pr.y;
      c.rgb = PlayerRgb(i);
      std::snprintf(c.name, sizeof(c.name), "%s", Clip(Upper(room::Slot(i).name), 16).c_str());
    }
  }
  overlay::SetRemoteCursors(list, n);
  hadCursors = n > 0;
}

// Conquest MP battles must be Cooperative: Singleplayer starts the battle without a lobby, so
// nobody can join. The mode is a byte on the page (+0x4e8: 0 single, 1 coop); the page's own
// refresh (vt[5], FUN_140185290) redraws btn_coop (+0x468) from it. The button is then disabled
// (bit 2 at +0x48 + vt+0x30, as the game does for btn_save) so it can't be flipped back.
void ForceCoopMode(uintptr_t page) {
  if (!page || mem::ClassNameOf(page).find("eGUI_PageDynamicCampaign") == std::string::npos) return;
  using VoidFn = void(__fastcall*)(uintptr_t);
  uint8_t* coop = reinterpret_cast<uint8_t*>(page + 0x4e8);
  if (*coop == 0) {
    *coop = 1;
    if (auto fn = reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(page, 0) + 5 * 8, 0))) fn(page);
    log::Write("ui: battle mode set to Cooperative (Conquest MP)");
  }
  uintptr_t btn = ReadOr<uintptr_t>(page + 0x468, 0);
  if (btn && (ReadOr<uint32_t>(btn + 0x48, 0) & 4)) {
    *reinterpret_cast<uint32_t*>(btn + 0x48) &= ~4u;
    if (auto fn = reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(btn, 0) + 0x30, 0))) fn(btn);
  }
}

// Host START (+0x498) stays disabled until every friend in the room is READY. START appears once a
// battle is picked on the Operation Map (SELECT CAMPAIGN, +0x488, which stays free for everyone). Only our own disable is ever undone, so the game's own
// reasons for a disabled button still apply.
void GateStartButton(uintptr_t page) {
  static bool weDisabled[1] = {false};
  if (!page || mem::ClassNameOf(page).find("eGUI_PageDynamicCampaign") == std::string::npos) return;
  int friends = 0, ready = 0;
  for (int i = 1; i < 4; ++i)
    if (g_room[i].present) { ++friends; ready += g_room[i].ready ? 1 : 0; }
  const bool allow = friends == 0 || ready == friends;
  using VoidFn = void(__fastcall*)(uintptr_t);
  const int offs[1] = {0x498};
  for (int k = 0; k < 1; ++k) {
    uintptr_t btn = ReadOr<uintptr_t>(page + offs[k], 0);
    if (!btn) continue;
    const bool enabled = (ReadOr<uint32_t>(btn + 0x48, 0) & 4) != 0;
    auto apply = [&](bool on) {
      uint32_t* flags = reinterpret_cast<uint32_t*>(btn + 0x48);
      *flags = on ? (*flags | 4u) : (*flags & ~4u);
      if (auto fn = reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(btn, 0) + 0x30, 0))) fn(btn);
    };
    if (!allow && enabled) {
      apply(false);
      if (!weDisabled[k]) log::Writef("ui: %s waits for everyone to be ready (%d/%d)", "START", ready, friends);
      weDisabled[k] = true;
    } else if (allow && weDisabled[k]) {
      if (!enabled) apply(true);
      weDisabled[k] = false;
      log::Writef("ui: %s enabled (everyone ready)", "START");
    }
  }
}

void CoopUiRefresh() {
  Snapshot s;
  s.squads = g.squads.Get();
  if (s.squads) ReadSquads(s);
  uintptr_t opts = g.options.Get();
  int stages = 0;
  uintptr_t capB = opts ? ReadOr<uintptr_t>(opts + off::kOptStageCPBegin, 0) : 0;
  uintptr_t capE = opts ? ReadOr<uintptr_t>(opts + off::kOptStageCPEnd, 0) : 0;
  if (capE >= capB && (capE - capB) / 4 < 32) stages = static_cast<int>((capE - capB) / 4);

  // Widget slots: 0 title, 1 owner, 2 status, 3..6 feed, 8+4i.. rows, 30..33 tab labels.
  SetIfChanged(0, g_cui.title, "CONQUEST MP");
  const int me = LocalSlot();
  int present = 0, ready = 0;
  for (int i = 0; i < 4; ++i) {
    const CoopPlayer& p = g_room[i];
    float used = 0;
    int squads = 0;
    for (const Squad& q : s.squadList)
      if (q.stage == i + 1) {
        used += q.cp;
        ++squads;
      }
    int cap = (i < stages) ? (g.getStageCP ? g.getStageCP(opts, i + 1) : ReadOr<int>(capB + i * 4, 0)) : 0;
    char info[96];
    std::string name, state;
    if (p.present) {
      ++present;
      if (p.ready) ++ready;
      name = ColorTag(i) + std::string(Roman(i + 1)) + "  " + Clip(Upper(p.name), 13);
      const char* tag = (i == me && i != 0) ? "YOU   " : "";  // the host is always army I
      std::snprintf(info, sizeof(info), "%s%.0f/%d CP   %d squad%s", tag, used, cap, squads, squads == 1 ? "" : "s");
      state = p.ready ? "READY" : "PLANNING";
      if (!p.status.empty() && p.status != "PLANNING" && !p.ready) state = p.status;  // JOINING, DOWNLOAD n%, LOADING, IN BATTLE
    } else {
      name = std::string(Roman(i + 1)) + "  Open slot";
      std::snprintf(info, sizeof(info), "%.0f/%d CP   %d squad%s", used, cap, squads, squads == 1 ? "" : "s");
    }
    SetIfChanged(9 + 4 * i, g_cui.name[i], name);
    SetRowAvatar(i, p.present ? (g_demoPics ? 1ull : p.steamId) : 0);
    // Player color ring: eProgressBar fill color at +0x1b0 (ARGB; the layout string is RRGGBBAA).
    if (uintptr_t ring = g_cui.rings[i]) {
      const uint32_t argb = p.present ? (0xff000000u | PlayerRgb(i)) : 0u;
      if (ReadOr<uint32_t>(ring + 0x1b0, 0) != argb) *reinterpret_cast<uint32_t*>(ring + 0x1b0) = argb;
    }
    std::string infoLine = info;
    if (p.present && i != me) {  // presence replaces the squad count: where they are, what they look at
      const room::Presence& pr = room::PresenceOf(i);
      if (pr.at && GetTickCount64() - pr.at < 10000) {
        std::string extra;
        if (!pr.focus.empty()) extra = UnitDisplayName(pr.focus);
        else if (pr.screen == "RESEARCH") extra = "in Research";
        else if (pr.screen == "MENU") extra = "in the menus";
        if (!extra.empty()) {
          char cp[32];
          std::snprintf(cp, sizeof(cp), "%.0f/%d CP   ", used, cap);
          infoLine = cp + Clip(extra, 16);
        }
      }
    }
    SetIfChanged(10 + 4 * i, g_cui.info[i], infoLine);
    SetIfChanged(11 + 4 * i, g_cui.state[i], state);
    UpdateArmyTab(i, p);
  }

  int st = SelectedStage(g_cui.view);
  std::string owner;
  if (st >= 1 && st <= 4) owner = g_room[st - 1].present ? Upper(g_room[st - 1].name) : "OPEN";
  else if (st > 4) owner = "SHARED";
  SetIfChanged(1, g_cui.stageOwner, owner);

  // Once everyone in a room of 2+ is ready, say so (once per "all ready").
  static bool allReady = false;
  const bool nowAll = present > 1 && ready == present;
  if (nowAll && !allReady) CoopFeed(room::GetRole() == room::Role::Client ? "Everyone is ready: waiting for the host to start"
                                                                        : "Everyone is ready: press START");
  allReady = nowAll;

  std::string status;
  if (room::GetRole() != room::Role::None)
    status = room::StatusLine();
  else if (present <= 1)
    status = g_room[me].ready ? "Ready" : "Solo";
  else
    status = std::to_string(ready) + "/" + std::to_string(present) + " ready";
  SetIfChanged(2, g_cui.roomStatus, status);

  const size_t n = g_feed.size();
  for (size_t k = 0; k < 4; ++k)
    SetIfChanged(3 + static_cast<int>(k), g_cui.feed[k],
                 n > k ? Clip(g_feed[n - 1 - k], 36) : (k == 0 && n == 0 ? std::string("Plan together: army N belongs to player N") : std::string()));
}
// Called every logic tick: binds once per prep-page view, refreshes a few times per second.
void CoopUiTick() {
  if (!g_room[0].present && !g_myPersona.empty()) {
    g_room[0].present = true;
    g_room[0].name = g_myPersona;
    g_room[0].steamId = g_mySteamId;
  }
  uintptr_t page = g_page.load();
  uintptr_t view = (page && IsObjectOf(page, g.pageVtable)) ? ReadOr<uintptr_t>(page + off::kPageView, 0) : 0;
  if (view && !IsObjectOf(view, g.viewVtable)) view = 0;
  if (!view) {
    g_cui.view = 0;
    return;
  }
  if (view != g_cui.tried) CoopUiBind(page, view);
  if (!g_cui.view) return;
  // Our widgets only exist for Conquest MP; plain single-player Conquest stays vanilla.
  const bool want = g_conquestMp.load();
  if (g_cui.visible != static_cast<int>(want) && g.setVisible) {
    g_cui.visible = want;
    for (uintptr_t w : {g_cui.tile, g_cui.stageOwner, g_cui.tabPics[0], g_cui.tabPics[1], g_cui.tabPics[2], g_cui.tabPics[3]})
      if (w) g.setVisible(w, want);
    if (want && g_cui.invite) g.setVisible(g_cui.invite, room::GetRole() != room::Role::Client);
    log::Writef("ui: Conquest MP widgets %s", want ? "shown" : "hidden (single-player Conquest)");
  }
  if (want && (g_logicTicks.load() % 10) == 0) {
    CoopUiRefresh();
    if (room::GetRole() != room::Role::Client) {
      ForceCoopMode(page);
      GateStartButton(page);
    }
  }
}

void ToggleReady() {
  CoopPlayer& me = g_room[LocalSlot()];
  const bool next = !me.ready;
  if (room::GetRole() == room::Role::Client) {
    room::SetReady(next);  // shows up when the host's ROSTER comes back
    return;
  }
  me.ready = next;
  if (room::GetRole() == room::Role::Host) room::SetReady(next);
  CoopFeed(Upper(me.name) + (next ? " is ready" : " is no longer ready"));
}

// ---------------------------------------------------------------------------------------------
// Conquest MP mode: MULTIPLAYER > CONQUEST MP opens the single-player page and pushes the game's
// own Conquest menu (Continue / Create / Load) onto its menu stack, with the mode flag set so the
// prep screen shows the co-op UI. Entering Conquest through SINGLEPLAYER clears the flag.
// ---------------------------------------------------------------------------------------------
void Navigate(const char* page, int mode) {
  if (!g.navigate || !g.pageManager) return;
  std::string name(page);
  alignas(16) uint8_t init[0x40] = {};  // empty std::function (impl pointer at +0x38 = null)
  g.navigate(g.pageManager(), &name, mode, init);
}

void OpenConquestMp() {
  log::Write("mode: CONQUEST MP selected");
  g_conquestMp = true;
  g_pendingConquestMenu = true;
  Navigate("page_singleplayer", 1);
}

// Pushes eMenuDynamicCampaign onto the single-player page's menu stack, exactly like the
// Conquest entry of the single-player menu does (FUN_140177b30).
void PushConquestMenu(uintptr_t host) {
  if (!g.gameNew || !g.menuPush || !g.menuConquestVtable) return;
  uintptr_t menu = g.gameNew(off::kMenuSize);
  if (!menu) return;
  std::memset(reinterpret_cast<void*>(menu), 0, off::kMenuSize);
  *reinterpret_cast<uintptr_t*>(menu) = g.menuConquestVtable;
  *reinterpret_cast<uintptr_t*>(menu + 8) = host;
  uintptr_t owned = menu;
  g.menuPush(host, &owned);
  if (owned) {  // not taken: delete it like the game does
    using DelFn = void(__fastcall*)(uintptr_t, int);
    reinterpret_cast<DelFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(owned, 0), 0))(owned, 1);
  }
  log::Writef("mode: pushed Conquest menu %p onto %p", (void*)menu, (void*)host);
}

void ConquestMpTick() {
  if (!g_pendingConquestMenu || !g_spPage) return;
  if (!IsObjectOf(g_spPage, g.spPageVtable)) return;  // page gone or not the single-player page
  // Wait until the page has pushed its own root menu, then put the Conquest menu on top.
  uintptr_t b = ReadOr<uintptr_t>(g_spPage + off::kMenuHostStack, 0);
  uintptr_t e = ReadOr<uintptr_t>(g_spPage + off::kMenuHostStack + 8, 0);
  if (e <= b) return;
  g_pendingConquestMenu = false;
  PushConquestMenu(g_spPage);
}

void __fastcall HkMpBind(uintptr_t page) {
  g_origMpBind(page);
  uintptr_t root = ReadOr<uintptr_t>(page + off::kPageRoot, 0);
  uintptr_t btn = root ? FindChild(root, "btn_conquest_mp") : 0;
  std::string cls = mem::ClassNameOf(btn);
  uintptr_t listener = ReadOr<uintptr_t>(page + off::kPageListener, 0);
  log::Writef("mode: MULTIPLAYER page %p: btn_conquest_mp %p (%s), listener %p", (void*)page, (void*)btn, cls.c_str(),
              (void*)listener);
  if (btn && listener && g.subscribe && cls.find("Button") != std::string::npos)
    g.subscribe(btn, listener, off::kEventClick, off::kCodeConquestMp);
  // The layout ships it hidden, so a switched-off DLL (game patch day) leaves no dead button.
  if (btn && g.setVisible && cls.find("Button") != std::string::npos) g.setVisible(btn, true);
}

void __fastcall HkMpEvent(uintptr_t listener, uintptr_t event) {
  if (ReadOr<int>(event + 8, 0) == off::kCodeConquestMp) {
    OpenConquestMp();
    return;
  }
  g_origMpEvent(listener, event);
}

void __fastcall HkSpShow(uintptr_t page) {
  g_origSpShow(page);
  g_spPage = page;
  if (!g_pendingConquestMenu && g_conquestMp) {
    g_conquestMp = false;  // came in through SINGLEPLAYER: vanilla Conquest
    log::Write("mode: single-player page opened normally, Conquest MP off");
  }
}

// ---------------------------------------------------------------------------------------------
// Intent recorder / replayer (stage 5 spike): every prep-screen action becomes an explicit intent
// with a state checksum after it. Replaying the intents on a fresh load of the same save must
// reproduce the same checksums; that is how client mirrors stay in sync with the host.
// All hooks fire on the logic thread.
// ---------------------------------------------------------------------------------------------
enum class IntentKind : uint8_t { Buy, Stage, Sell, ResupplyOne, ResupplyAll, UnstageAll, Research, NextMap };
const char* KindName(IntentKind k) {
  switch (k) {
    case IntentKind::Buy: return "buy";
    case IntentKind::Stage: return "stage";
    case IntentKind::Sell: return "sell";
    case IntentKind::ResupplyOne: return "resupply";
    case IntentKind::ResupplyAll: return "resupply-all";
    case IntentKind::UnstageAll: return "unstage-all";
    case IntentKind::Research: return "research";
    case IntentKind::NextMap: return "next-map";
  }
  return "?";
}

struct Intent {
  IntentKind kind{};
  uintptr_t def = 0;  // Buy: unit definition (same process only); defName is the portable key
  std::string defName, key;
  int id = -1, stage = 0;
  int index = -1;  // squad position in eCampaignSquads (stable across loads; ids are per session)
  float cost[4] = {};  // Research: MP/SP/AP/RP price
  std::string unitName;  // for the activity feed (captured before the action)
  uint64_t result = 0;
  uint64_t checksum = 0;  // state after the action
};

std::vector<Intent> g_intents;  // logic thread only
int g_intentDepth = 0;          // >0 while inside a recorded action (nested calls are not recorded)
bool g_replaying = false;
std::atomic<size_t> g_intentCount{0};
std::mutex g_intentTextMutex;
std::vector<std::string> g_intentText;  // last lines for the panel

uintptr_t CurrentView() {
  uintptr_t page = g_page.load();
  if (!page || !IsObjectOf(page, g.pageVtable)) return 0;
  uintptr_t view = ReadOr<uintptr_t>(page + off::kPageView, 0);
  return IsObjectOf(view, g.viewVtable) ? view : 0;
}

uint64_t Fnv(uint64_t h, const void* p, size_t n) {
  auto b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
  return h;
}

// Wallet (cents), research count, and every squad's id/stage/unit/alive members.
uint64_t StateChecksum(uintptr_t view, std::string* summary = nullptr) {
  uint64_t h = 1469598103934665603ull;
  float w[4] = {};
  if (view) Read(view + off::kViewWallet, w);
  for (float f : w) {
    long long c = static_cast<long long>(f * 100.0f + (f >= 0 ? 0.5f : -0.5f));
    h = Fnv(h, &c, sizeof(c));
  }
  uintptr_t rb = view ? ReadOr<uintptr_t>(view + off::kViewSaveInfo + off::kInfoResearchBegin, 0) : 0;
  uintptr_t re = view ? ReadOr<uintptr_t>(view + off::kViewSaveInfo + off::kInfoResearchEnd, 0) : 0;
  long long research = (re >= rb) ? static_cast<long long>((re - rb) / 0x20) : -1;
  h = Fnv(h, &research, sizeof(research));
  Snapshot s;
  s.squads = g.squads.Get();
  if (s.squads) ReadSquads(s);
  for (const Squad& q : s.squadList) {
    int v[2] = {q.stage, q.alive};  // list order, not ids: ids are per session
    h = Fnv(h, v, sizeof(v));
    h = Fnv(h, q.name.data(), q.name.size());
  }
  if (summary) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "MP %.1f SP %.1f AP %.1f RP %.1f, %lld research, %zu squads", w[0], w[1], w[2],
                  w[3], research, s.squadList.size());
    *summary = buf;
  }
  return h;
}

std::string DescribeIntent(const Intent& it) {
  char buf[200];
  switch (it.kind) {
    case IntentKind::Buy: std::snprintf(buf, sizeof(buf), "buy %s -> stage %d", it.defName.c_str(), it.stage); break;
    case IntentKind::Stage:
      std::snprintf(buf, sizeof(buf), "stage squad #%d (id %d) -> %d", it.index, it.id, it.stage);
      break;
    case IntentKind::Sell:
    case IntentKind::ResupplyOne:
      std::snprintf(buf, sizeof(buf), "%s squad #%d (id %d)", KindName(it.kind), it.index, it.id);
      break;
    case IntentKind::ResupplyAll: std::snprintf(buf, sizeof(buf), "resupply all"); break;
    case IntentKind::UnstageAll: std::snprintf(buf, sizeof(buf), "unstage all from stage %d", it.stage); break;
    case IntentKind::Research:
      std::snprintf(buf, sizeof(buf), "research %s (cost %.0f/%.0f/%.0f/%.0f)", it.key.c_str(), it.cost[0], it.cost[1],
                    it.cost[2], it.cost[3]);
      break;
    case IntentKind::NextMap: std::snprintf(buf, sizeof(buf), "next battle %s (%s)", it.key.c_str(), it.defName.c_str()); break;
  }
  return buf;
}

std::vector<int> SquadIds() {
  Snapshot s;
  s.squads = g.squads.Get();
  if (s.squads) ReadSquads(s);
  std::vector<int> ids;
  for (const Squad& q : s.squadList) ids.push_back(q.id);
  return ids;
}
int IndexOfId(int id) {
  std::vector<int> ids = SquadIds();
  for (size_t i = 0; i < ids.size(); ++i)
    if (ids[i] == id) return static_cast<int>(i);
  return -1;
}
int IdAtIndex(int index) {
  std::vector<int> ids = SquadIds();
  return (index >= 0 && index < static_cast<int>(ids.size())) ? ids[index] : -1;
}
std::string SquadNameById(int id) {
  Snapshot s;
  s.squads = g.squads.Get();
  if (s.squads) ReadSquads(s);
  for (const Squad& q : s.squadList)
    if (q.id == id) return q.name;
  return {};
}

// Activity feed line for a locally performed action (nullopt-like empty string = nothing to show).
int VanillaStageCP(uintptr_t opts, int n);  // army caps section
std::string FeedLine(const Intent& it, const std::string& actor) {
  const bool ok = !(it.kind == IntentKind::Stage || it.kind == IntentKind::Buy) || (it.result & 0xff);
  if (!ok) return {};
  const std::string unit = UnitDisplayName(it.kind == IntentKind::Buy ? it.defName : it.unitName);
  switch (it.kind) {
    case IntentKind::Buy:
      return actor + " recruited " + unit + (it.stage > 0 ? std::string(" into stage ") + Roman(it.stage) : "");
    case IntentKind::Stage:
      return it.stage == 0 ? actor + " moved " + unit + " to the reserve"
                           : actor + " deployed " + unit + " to stage " + Roman(it.stage);
    case IntentKind::Sell: return actor + " dismissed " + unit;
    case IntentKind::ResupplyOne: return actor + " resupplied " + unit;
    case IntentKind::ResupplyAll: return actor + " resupplied all units";
    case IntentKind::UnstageAll: return actor + " cleared stage " + Roman(it.stage);
    case IntentKind::Research:
      if (!it.result) return std::string();
      if (it.key.rfind("reinforcement_stage_", 0) == 0 && it.key.size() == 21 && g_conquestMp)
        return actor + " researched +" + std::to_string(VanillaStageCP(g.options.Get(), it.key.back() - '0')) + " CP for the team";
      return actor + " researched " + UnitDisplayName(it.key);
    case IntentKind::NextMap: return actor + " picked the next battle";
  }
  return {};
}

// Intents file (Documents\my games\gates of hell\goh_coop\intents.txt), one per line:
// kind|index|stage|defName|def(hex)|key|result|checksum(hex)|cost0..cost3
// The same line format travels over the network (INTENT / APPLIED), plus the unit name for the feed.
std::string IntentToLine(const Intent& it) {
  char buf[640];
  std::snprintf(buf, sizeof(buf), "%d|%d|%d|%s|%llx|%s|%llu|%llx|%.4f|%.4f|%.4f|%.4f|%s", static_cast<int>(it.kind),
                it.index, it.stage, it.defName.c_str(), (unsigned long long)it.def, it.key.c_str(),
                (unsigned long long)(it.result & 0xff), (unsigned long long)it.checksum, it.cost[0], it.cost[1],
                it.cost[2], it.cost[3], it.unitName.c_str());
  return buf;
}

bool IntentFromLine(const std::string& line, Intent& it) {
  std::vector<std::string> p;
  std::string cur;
  for (char c : line) {
    if (c == '\n' || c == '\r') break;
    if (c == '|') { p.push_back(cur); cur.clear(); } else cur += c;
  }
  p.push_back(cur);
  if (p.size() < 8) return false;
  const int kind = std::atoi(p[0].c_str());
  if (kind < 0 || kind > static_cast<int>(IntentKind::NextMap)) return false;
  it = Intent{};
  it.kind = static_cast<IntentKind>(kind);
  it.index = std::atoi(p[1].c_str());
  it.stage = std::atoi(p[2].c_str());
  it.defName = p[3];
  it.def = static_cast<uintptr_t>(std::strtoull(p[4].c_str(), nullptr, 16));
  it.key = p[5];
  it.result = std::strtoull(p[6].c_str(), nullptr, 10);
  it.checksum = std::strtoull(p[7].c_str(), nullptr, 16);
  if (p.size() >= 12)
    for (int k = 0; k < 4; ++k) it.cost[k] = static_cast<float>(std::atof(p[8 + k].c_str()));
  if (p.size() >= 13) it.unitName = p[12];
  return true;
}

void SaveIntentsFile() {
  if (log::Dir().empty()) return;
  FILE* f = _wfopen((log::Dir() / L"intents.txt").c_str(), L"w");
  if (!f) return;
  for (const Intent& it : g_intents) std::fprintf(f, "%s\n", IntentToLine(it).c_str());
  std::fclose(f);
}

void LoadIntentsFile() {
  FILE* f = log::Dir().empty() ? nullptr : _wfopen((log::Dir() / L"intents.txt").c_str(), L"r");
  if (!f) {
    log::Write("intent: no intents.txt to load");
    return;
  }
  std::vector<Intent> list;
  char line[1024];
  while (std::fgets(line, sizeof(line), f)) {
    Intent it;
    if (IntentFromLine(line, it)) list.push_back(std::move(it));
  }
  std::fclose(f);
  g_intents = std::move(list);
  g_intentCount = g_intents.size();
  std::lock_guard lock(g_intentTextMutex);
  g_intentText.clear();
  for (size_t i = 0; i < g_intents.size(); ++i) g_intentText.push_back("#" + std::to_string(i) + " " + DescribeIntent(g_intents[i]));
  if (g_intentText.size() > 12) g_intentText.erase(g_intentText.begin(), g_intentText.end() - 12);
  log::Writef("intent: loaded %zu intents from intents.txt", g_intents.size());
}

void RecordIntent(Intent it, uintptr_t view) {
  std::string sum;
  it.checksum = StateChecksum(view ? view : CurrentView(), &sum);
  std::string text = DescribeIntent(it);
  log::Writef("intent #%zu: %s = %llu; state %016llx (%s)", g_intents.size(), text.c_str(),
              (unsigned long long)(it.result & 0xff), (unsigned long long)it.checksum, sum.c_str());
  if (std::string line = FeedLine(it, Upper(g_room[LocalSlot()].name)); !line.empty()) CoopFeed(line);
  if (room::GetRole() == room::Role::Host)
    room::HostApplied(room::MySlot(), IntentToLine(it), static_cast<int>(it.result & 0xff), it.checksum);
  g_intents.push_back(std::move(it));
  g_intentCount = g_intents.size();
  SaveIntentsFile();
  std::lock_guard lock(g_intentTextMutex);
  char line[260];
  std::snprintf(line, sizeof(line), "#%zu %s (%016llx)", g_intents.size() - 1, text.c_str(),
                (unsigned long long)g_intents.back().checksum);
  g_intentText.push_back(line);
  if (g_intentText.size() > 12) g_intentText.erase(g_intentText.begin());
}

bool Recording() { return !g_replaying && g_intentDepth == 0; }

// Client mirror: local actions are sent to the host instead of being applied (the host's APPLIED
// comes back and is replayed). The game call is skipped entirely.
bool Forwarding() { return g_clientMirror && Recording(); }

void ForwardIntent(const Intent& it) {
  log::Writef("net: forwarding %s to the host", DescribeIntent(it).c_str());
  room::SendIntent(IntentToLine(it));
}

Intent SquadIntent(IntentKind kind, int sid, int stage) {
  Intent it;
  it.kind = kind;
  it.id = sid;
  it.index = IndexOfId(sid);
  it.unitName = SquadNameById(sid);
  it.stage = stage;
  return it;
}

struct DepthGuard {
  DepthGuard() { ++g_intentDepth; }
  ~DepthGuard() { --g_intentDepth; }
};

// ---------------------------------------------------------------------------------------------
// Confirm prompts (Conquest MP): resources and research are shared, so spending them asks first.
// Uses the game's own YES/NO dialog; onYes runs from the dialog's callback on the logic thread.
// ---------------------------------------------------------------------------------------------
bool g_confirmed = false;  // set while re-running an action the player confirmed

bool ShowConfirm(const std::string& text, std::function<void()> onYes) {
  if (!g.dlgCtor || !g.dlgInit || !g.dlgTitle || !g.dlgButtons || !g.dlgText || !g.dlgCallback || !g.dlgShow ||
      !g.postEvent || !g.pageCloseVtable || !g.gameNew)
    return false;
  uintptr_t mem = g.gameNew(0x1f0);
  if (!mem) return false;
  uintptr_t dlg = g.dlgCtor(mem);
  g.dlgInit(dlg);
  std::string title = Localize("dialog_box/title_confirm");
  if (title.empty()) title = "CONFIRM";
  g.dlgTitle(dlg, &title);
  g.dlgButtons(dlg, 0x0c);  // YES | NO
  g.dlgText(dlg, &text);
  g.dlgButtons(dlg, 0x0c);
  // The dialog closes itself on YES/NO. (Do NOT post cmPageClose like the game's "save changes?"
  // callback does: that closes the page *under* the dialog, i.e. the whole Conquest screen.)
  std::function<void(int)> cb = [onYes](int button) {
    if (button == 4 && onYes) onYes();
  };
  g.dlgCallback(dlg, 0xff, &cb, 1);  // copies cb and empties it
  g.dlgShow(dlg, 0, 0);
  return true;
}

uint64_t __fastcall HkBuyAndStage(uintptr_t view, uintptr_t def, int stage) {
  if (Forwarding()) {
    Intent it;
    it.kind = IntentKind::Buy;
    mem::ReadStdString(def + off::kDefName, it.defName);
    it.stage = stage;
    ForwardIntent(it);
    return 0;
  }
  const bool rec = Recording();
  uint64_t r;
  {
    DepthGuard d;
    r = g_origBuyAndStage(view, def, stage);
  }
  if (rec) {
    Intent it;
    it.kind = IntentKind::Buy;
    it.def = def;
    mem::ReadStdString(def + off::kDefName, it.defName);
    it.stage = stage;
    it.result = r;
    RecordIntent(std::move(it), view);
  }
  return r;
}

bool __fastcall HkViewStage(uintptr_t view, const int* id, int stage) {
  if (Forwarding()) {
    ForwardIntent(SquadIntent(IntentKind::Stage, id ? *id : -1, stage));
    return false;
  }
  const bool rec = Recording();
  const int sid = id ? *id : -1;
  const int idx = rec ? IndexOfId(sid) : -1;
  const std::string uname = rec ? SquadNameById(sid) : std::string();
  bool r;
  {
    DepthGuard d;
    r = g_origViewStage(view, id, stage);
  }
  if (rec) {
    Intent it;
    it.kind = IntentKind::Stage;
    it.id = sid;
    it.index = idx;
    it.unitName = uname;
    it.stage = stage;
    it.result = r;
    RecordIntent(std::move(it), view);
  }
  return r;
}

uint64_t __fastcall HkSell(uintptr_t view, const int* id) {
  if (g_conquestMp && !g_confirmed && Recording() && id) {
    const int sid = *id;
    std::string unit = UnitDisplayName(SquadNameById(sid));
    if (ShowConfirm("Dismiss " + unit + "? Resources are shared by everyone.", [view, sid] {
          g_confirmed = true;
          int idCopy = sid;
          HkSell(view, &idCopy);
          g_confirmed = false;
        }))
      return 0;
  }
  if (Forwarding()) {
    ForwardIntent(SquadIntent(IntentKind::Sell, id ? *id : -1, 0));
    return 0;
  }
  const bool rec = Recording();
  const int sid = id ? *id : -1;
  const int idx = rec ? IndexOfId(sid) : -1;
  const std::string uname = rec ? SquadNameById(sid) : std::string();
  uint64_t r;
  {
    DepthGuard d;
    r = g_origSell(view, id);
  }
  if (rec) {
    Intent it;
    it.kind = IntentKind::Sell;
    it.id = sid;
    it.index = idx;
    it.unitName = uname;
    it.result = r;
    RecordIntent(std::move(it), view);
  }
  return r;
}

uint64_t __fastcall HkResupplyOne(const int* id, uintptr_t wallet) {
  if (Forwarding()) {
    ForwardIntent(SquadIntent(IntentKind::ResupplyOne, id ? *id : -1, 0));
    return 0;
  }
  const bool rec = Recording();
  const int sid = id ? *id : -1;
  const int idx = rec ? IndexOfId(sid) : -1;
  const std::string uname = rec ? SquadNameById(sid) : std::string();
  uint64_t r;
  {
    DepthGuard d;
    r = g_origResupplyOne(id, wallet);
  }
  if (rec) {
    Intent it;
    it.kind = IntentKind::ResupplyOne;
    it.id = sid;
    it.index = idx;
    it.unitName = uname;
    it.result = r;
    RecordIntent(std::move(it), wallet - off::kViewWallet);
  }
  return r;
}

uint64_t __fastcall HkResupplyAll(uintptr_t wallet) {
  if (Forwarding()) {
    Intent it;
    it.kind = IntentKind::ResupplyAll;
    ForwardIntent(it);
    return 0;
  }
  const bool rec = Recording();
  uint64_t r;
  {
    DepthGuard d;
    r = g_origResupplyAll(wallet);
  }
  if (rec) {
    Intent it;
    it.kind = IntentKind::ResupplyAll;
    it.result = r;
    RecordIntent(std::move(it), wallet - off::kViewWallet);
  }
  return r;
}

uint64_t __fastcall HkUnstageAll(uintptr_t squads, int stage) {
  if (Forwarding()) {
    Intent it;
    it.kind = IntentKind::UnstageAll;
    it.stage = stage;
    ForwardIntent(it);
    return 0;
  }
  const bool rec = Recording();
  uint64_t r;
  {
    DepthGuard d;
    r = g_origUnstageAll(squads, stage);
  }
  if (rec) {
    Intent it;
    it.kind = IntentKind::UnstageAll;
    it.stage = stage;
    it.result = r;
    RecordIntent(std::move(it), 0);
  }
  return r;
}

struct PendingResearch {
  uintptr_t view = 0, node = 0;
  std::string key;
  float cost[4] = {};
};
std::vector<PendingResearch> g_pendingResearch;  // nodes from one RESEARCH SELECTED, waiting for YES

void __fastcall HkResearchNode(uintptr_t researchView, uintptr_t node);

// Called each logic tick: RESEARCH SELECTED calls the node handler once per selected node; they are
// gathered into one prompt with the total price.
void ResearchConfirmTick() {
  static bool asking = false;
  if (g_pendingResearch.empty() || asking) return;
  float rp = 0;
  for (const PendingResearch& p : g_pendingResearch) rp += p.cost[3];
  char text[200];
  if (g_pendingResearch.size() == 1)
    std::snprintf(text, sizeof(text), "Research %s for %.0f RP? Research points are shared by everyone.",
                  UnitDisplayName(g_pendingResearch[0].key).c_str(), rp);
  else
    std::snprintf(text, sizeof(text), "Research %zu items for %.0f RP? Research points are shared by everyone.",
                  g_pendingResearch.size(), rp);
  std::vector<PendingResearch> list = g_pendingResearch;
  asking = ShowConfirm(text, [list] {
    // RESEARCH SELECTED has cleared the selection meanwhile (refresh FUN_1400e1e10), and the node
    // handler only researches a node whose check box (*(node+0x1c8)+0x178) is set: set it again.
    g_confirmed = true;
    for (const PendingResearch& p : list) {
      if (uintptr_t box = ReadOr<uintptr_t>(p.node + 0x1c8, 0)) *reinterpret_cast<uint8_t*>(box + 0x178) = 1;
      HkResearchNode(p.view, p.node);
    }
    g_confirmed = false;
  });
  g_pendingResearch.clear();
  asking = false;  // the dialog is modal; nothing else can queue research until it closes
}

void __fastcall HkResearchNode(uintptr_t researchView, uintptr_t node) {
  if (!g_researchTree) g_researchTree = researchView;  // fallback if the tree was built before our hooks
  if (g_conquestMp && !g_confirmed && Recording() && g.dlgShow) {
    PendingResearch p;
    p.view = researchView;
    p.node = node;
    mem::ReadStdString(node + off::kResearchNodeKey, p.key);
    if (uintptr_t item = ReadOr<uintptr_t>(node + off::kResearchNodeItem, 0)) Read(item + 4, p.cost);
    g_pendingResearch.push_back(std::move(p));
    return;
  }
  if (Forwarding()) {
    Intent it;
    it.kind = IntentKind::Research;
    mem::ReadStdString(node + off::kResearchNodeKey, it.key);
    uintptr_t item = ReadOr<uintptr_t>(node + off::kResearchNodeItem, 0);
    if (item) Read(item + 4, it.cost);
    ForwardIntent(it);
    return;
  }
  const bool rec = Recording();
  std::string key;
  mem::ReadStdString(node + off::kResearchNodeKey, key);
  uintptr_t view = CurrentView();
  uintptr_t rb = view ? ReadOr<uintptr_t>(view + off::kViewSaveInfo + off::kInfoResearchBegin, 0) : 0;
  uintptr_t re = view ? ReadOr<uintptr_t>(view + off::kViewSaveInfo + off::kInfoResearchEnd, 0) : 0;
  {
    DepthGuard d;
    g_origResearchNode(researchView, node);
  }
  uintptr_t re2 = view ? ReadOr<uintptr_t>(view + off::kViewSaveInfo + off::kInfoResearchEnd, 0) : 0;
  if (rec) {
    Intent it;
    it.kind = IntentKind::Research;
    it.key = key;
    uintptr_t item = ReadOr<uintptr_t>(node + off::kResearchNodeItem, 0);
    if (item) Read(item + 4, it.cost);
    it.result = (re2 != re) ? 1 : 0;  // unlockedResearch grew
    (void)rb;
    RecordIntent(std::move(it), view);
  }
}

// Operation Map CONFIRM with a different point (eCampaignMap teardown, FUN_1400da4c0). Friends'
// picks go to the host; the host's pick (its own or a friend's) is relayed to everyone.
void __fastcall HkSetNextMap(uintptr_t view, uintptr_t point) {
  Intent it;
  it.kind = IntentKind::NextMap;
  mem::ReadStdString(point + 0x58, it.key);
  if (uintptr_t data = ReadOr<uintptr_t>(point + 0x1f8, 0)) mem::ReadStdString(data + 0x1c8, it.defName);
  if (Forwarding()) {
    ForwardIntent(it);
    return;
  }
  const bool rec = Recording();
  {
    DepthGuard d;
    g_origSetNextMap(view, point);
  }
  if (rec) {
    it.result = 1;
    RecordIntent(std::move(it), view);
  }
}

// Unit definition by name (e.g. "single_officer(ger)"), the same way the CampaignSquads loader does.
uintptr_t LookupDef(const std::string& name) {
  if (!g.defKeyCtor || !g.defKeyDtor || !g.defLookup || name.empty()) return 0;
  alignas(16) uint8_t key[0x80] = {};  // the loader uses a 0x60-byte stack object
  g.defKeyCtor(key, &name);
  uintptr_t def = g.defLookup(key);
  g.defKeyDtor(key);
  return def;
}

// Only Stage and Buy return a meaningful bool; the others return garbage in AL.
bool ResultMatters(IntentKind k) { return k == IntentKind::Stage || k == IntentKind::Buy; }

// Applies one intent on the given prep-page view through the game's own functions (logic thread).
// Not recorded or forwarded (g_replaying). Returns false if it could not run (bad index/unit).
void RefreshAfterResearch(uintptr_t view, const std::string& key);  // (army caps section)

bool ApplyIntent(const Intent& it, uintptr_t view, uint64_t& r) {
  r = 0;
  // Squad intents address the squad by list position; ids differ per load/machine.
  int id = -1;
  if (it.kind == IntentKind::Stage || it.kind == IntentKind::Sell || it.kind == IntentKind::ResupplyOne) {
    id = IdAtIndex(it.index);
    if (id < 0) return false;  // never call the game with a bad id: StageSquad crashes on it
  }
  struct ReplayGuard {
    bool prev = g_replaying;
    ReplayGuard() { g_replaying = true; }
    ~ReplayGuard() { g_replaying = prev; }
  } guard;
  switch (it.kind) {
    case IntentKind::Buy: {
      // Definitions are reallocated per load (and differ per machine): resolve by name.
      uintptr_t def = LookupDef(it.defName);
      std::string name;
      if (!def || !mem::ReadStdString(def + off::kDefName, name) || name != it.defName) return false;
      r = g_origBuyAndStage(view, def, it.stage);
      return true;
    }
    case IntentKind::Stage: r = g_origViewStage(view, &id, it.stage); return true;
    case IntentKind::Sell: r = g_origSell(view, &id); return true;
    case IntentKind::ResupplyOne: r = g_origResupplyOne(&id, view + off::kViewWallet); return true;
    case IntentKind::ResupplyAll: r = g_origResupplyAll(view + off::kViewWallet); return true;
    case IntentKind::UnstageAll: r = g_origUnstageAll(g.squads.Get(), it.stage); return true;
    case IntentKind::Research: {
      // Same steps as the tree node handler + View::Research: price check, pay, unlock, mark researched.
      if (!g.costCheck || !g.walletSub || !g.addResearch || !g.researchGetter || !g.markResearched || it.key.empty())
        return false;
      float* wallet = reinterpret_cast<float*>(view + off::kViewWallet);
      if (!g.costCheck(it.cost, wallet)) return true;  // r = 0: not affordable (any more)
      g.walletSub(wallet, it.cost);
      g.addResearch(view + off::kViewSaveInfo, &it.key);
      g.markResearched(g.researchGetter(), &it.key);
      r = 1;
      RefreshAfterResearch(view, it.key);
      return true;
    }
    case IntentKind::NextMap: {
      // The game only reads the point: its name (+0x58) and its map data (+0x1f8 -> +0x1c8 preview map).
      if (!g_origSetNextMap || it.key.empty()) return false;
      alignas(16) uint8_t point[0x200] = {};
      alignas(16) uint8_t data[0x200] = {};
      static_assert(sizeof(std::string) == 0x20, "MSVC release std::string layout");
      std::memcpy(point + 0x58, &it.key, sizeof(std::string));
      std::memcpy(data + 0x1c8, &it.defName, sizeof(std::string));
      *reinterpret_cast<uintptr_t*>(point + 0x1f8) = reinterpret_cast<uintptr_t>(data);
      g_origSetNextMap(view, reinterpret_cast<uintptr_t>(point));
      // Opening the map fires view event 0x13, which makes the page swap SELECT CAMPAIGN for START
      // (FUN_140113d10). A replayed pick never opened the map: fire it too.
      if (g.fireEvent) g.fireEvent(view, 0x13);
      r = 1;
      return true;
    }
  }
  return false;
}

// Replays the recorded intents in order on the current prep page (logic thread).
void ReplayIntents() {
  uintptr_t view = CurrentView();
  if (!view) {
    log::Write("replay: prep page not open");
    return;
  }
  std::vector<Intent> list = g_intents;
  log::Writef("replay: %zu intents on view %p; start state %016llx", list.size(), (void*)view,
              (unsigned long long)StateChecksum(view));
  int match = 0, diff = 0, skipped = 0;
  for (size_t i = 0; i < list.size(); ++i) {
    const Intent& it = list[i];
    uint64_t r = 0;
    if (!ApplyIntent(it, view, r)) {
      ++skipped;
      log::Writef("replay #%zu: %s SKIPPED", i, DescribeIntent(it).c_str());
      continue;
    }
    std::string sum;
    uint64_t c = StateChecksum(view, &sum);
    const bool ok = c == it.checksum && (!ResultMatters(it.kind) || (r & 0xff) == (it.result & 0xff));
    ok ? ++match : ++diff;
    log::Writef("replay #%zu: %s = %llu (rec %llu); state %016llx (rec %016llx) %s; %s", i, DescribeIntent(it).c_str(),
                (unsigned long long)(r & 0xff), (unsigned long long)(it.result & 0xff), (unsigned long long)c,
                (unsigned long long)it.checksum, ok ? "MATCH" : "DIFF", sum.c_str());
  }
  log::Writef("replay: done, %d match, %d diff, %d skipped", match, diff, skipped);
}

void __fastcall HkViewEvent(uintptr_t view, uintptr_t event) {
  int code = ReadOr<int>(event + 8, 0);
  // The Buy button (event 9) inlines the purchase instead of calling BuyAndStage: record it here.
  if (code == 9 && Recording()) {
    uintptr_t portrait = ReadOr<uintptr_t>(view + off::kViewSelectedPortrait, 0);
    std::string cls = mem::ClassNameOf(portrait);
    uintptr_t def = cls.find("ReinforcementsPortrait") != std::string::npos
                        ? ReadOr<uintptr_t>(portrait + off::kPortraitDef, 0)
                        : 0;
    if (Forwarding()) {
      if (def) {
        Intent it;
        it.kind = IntentKind::Buy;
        mem::ReadStdString(def + off::kDefName, it.defName);
        ForwardIntent(it);
      }
      return;
    }
    Snapshot before;
    before.squads = g.squads.Get();
    if (before.squads) ReadSquads(before);
    {
      DepthGuard d;
      g_origViewEvent(view, event);
    }
    Snapshot after;
    after.squads = before.squads;
    if (after.squads) ReadSquads(after);
    if (def) {
      Intent it;
      it.kind = IntentKind::Buy;
      it.def = def;
      mem::ReadStdString(def + off::kDefName, it.defName);
      it.stage = 0;
      it.result = after.squadList.size() > before.squadList.size() ? 1 : 0;
      RecordIntent(std::move(it), view);
    }
    return;
  }
  if (code == off::kCodeReady) {
    ToggleReady();
    return;  // the view's own switch would ignore it anyway
  }
  if (code == off::kCodeInvite) {
    room::OpenInviteDialog();
    return;
  }
  if (code >= off::kCodeArmy1 && code < off::kCodeArmy1 + 4) {
    SelectStageTab(view, code - off::kCodeArmy1 + 1);
    return;
  }
  g_origViewEvent(view, event);
}

// ---------------------------------------------------------------------------------------------
// Conquest MP army caps (DESIGN: stage N = player N's army). In Conquest MP only:
//  - armies I..IV are open from the first battle (IsStageResearched -> true for 1..4);
//  - the TEAM gets what one vanilla Conquest player would have: the sum of the vanilla stage caps
//    unlocked so far (stage I + one more per researched "Call-in Stage 2..5": 50, 125, 225, 350,
//    500 with the stock StageCP 50 75 100 125 150), split evenly between the players in the room.
//    More players = less CP each; the team total never exceeds vanilla;
//  - the unowned 5th stage gets cap 0; specials/emplacements stay vanilla;
//  - GlobalMaxCP is raised only if the armies plus specials/emplacements would not fit.
// The cap derives from the research list and the roster (both shared), so host and mirrors agree
// without any extra message.
// ---------------------------------------------------------------------------------------------
constexpr int kArmies = 4;
uintptr_t g_researchObj = 0;  // the eCampaignResearch the game passes to IsStageResearched
int g_armyCap = 0;            // current cap per army (0 = not computed yet / not in MP)
int g_savedGlobalMaxCP = -1;  // vanilla GlobalMaxCP while we override it

int StageCount(uintptr_t opts) {
  uintptr_t b = ReadOr<uintptr_t>(opts + off::kOptStageCPBegin, 0), e = ReadOr<uintptr_t>(opts + off::kOptStageCPEnd, 0);
  return (e >= b && (e - b) / 4 < 32) ? static_cast<int>((e - b) / 4) : 0;
}

// Vanilla cap of stage n (1-based) from the campaign options, bypassing our hook.
int VanillaStageCP(uintptr_t opts, int n) {
  return (opts && g_origGetStageCP && n >= 1 && n <= StageCount(opts)) ? std::max(0, g_origGetStageCP(opts, n)) : 0;
}

// Players sharing the team CP: everyone present in the room (1 when alone or not hosting).
int CapPlayers() {
  int n = 0;
  for (int i = 0; i < kArmies; ++i) n += g_room[i].present ? 1 : 0;
  return std::max(1, n);
}

int __fastcall HkGetStageCP(uintptr_t opts, int stage) {
  if (g_conquestMp && g_armyCap > 0) {
    const int n = StageCount(opts);
    // Armies of players in the room share the team CP; open slots get none.
    if (stage >= 1 && stage <= n) return (stage <= kArmies && g_room[stage - 1].present) ? g_armyCap : 0;
  }
  return g_origGetStageCP(opts, stage);
}

bool __fastcall HkStageResearched(uintptr_t research, int stage) {
  g_researchObj = research;
  if (g_conquestMp && stage >= 1 && stage <= kArmies) return true;
  return g_origStageResearched(research, stage);
}

// Overwrites a game-owned std::string in place, only when the text fits its buffer (no allocation
// crosses CRTs). Used for widget tooltips.
bool OverwriteGameString(uintptr_t str, const std::string& text) {
  const uint64_t cap = ReadOr<uint64_t>(str + 0x18, 0);
  if (cap < 15 || text.size() > cap) return false;
  char* data = cap > 15 ? ReadOr<char*>(str, nullptr) : reinterpret_cast<char*>(str);
  if (!data) return false;
  std::memcpy(data, text.data(), text.size());
  data[text.size()] = '\0';
  *reinterpret_cast<uint64_t*>(str + 0x10) = text.size();
  return true;
}

// Research tree labels: in Conquest MP the "Call-in Stage N" nodes raise every army's cap, so
// their titles say so. The tree builds its icons once (vt[19]); the titles are re-set directly on
// each icon's title text (icon+0x220) whenever the mode flips.
uintptr_t __fastcall HkTreeDtor(uintptr_t self, uint32_t flags) {
  if (self == g_researchTree) g_researchTree = 0;
  return g_origTreeDtor(self, flags);
}

void __fastcall HkTreeInit(uintptr_t tree) {
  g_origTreeInit(tree);
  g_researchTree = tree;
  log::Writef("caps: research tree %p built", (void*)tree);
}

// In-order walk of an MSVC std::map<std::string, T*> (head node at `headField`).
template <typename F>
void ForEachMapEntry(uintptr_t headField, F f) {
  uintptr_t head = ReadOr<uintptr_t>(headField, 0);
  if (!head) return;
  std::vector<uintptr_t> stack;
  uintptr_t n = ReadOr<uintptr_t>(head + 8, 0);  // root
  int guard = 0;
  while ((n && n != head && !ReadOr<uint8_t>(n + 0x19, 1)) || !stack.empty()) {
    if (++guard > 4096) return;
    while (n && n != head && !ReadOr<uint8_t>(n + 0x19, 1)) {
      stack.push_back(n);
      n = ReadOr<uintptr_t>(n, 0);  // left
    }
    if (stack.empty()) return;
    n = stack.back();
    stack.pop_back();
    f(n + 0x20, ReadOr<uintptr_t>(n + 0x40, 0));  // key std::string, mapped value
    n = ReadOr<uintptr_t>(n + 0x10, 0);  // right
  }
}

// ---------------------------------------------------------------------------------------------
// Ping targets and UI outlines. A ping names what it points at, so every game outlines its own
// copy of that card (layouts differ between screen sizes, so raw positions don't line up):
//   "U:<unit>"      reinforcement card (eGUI_ReinforcementsPortrait, unit def at +0x2e8)
//   "V:<squad #>"   veteran card (eGUI_VeteransPortrait, squad id at +0x2f4)
//   "A:<squad #>"   army (stage) card (eGUI_StagePortrait, squad id at +0x2f4)
//   "R:<key>"       research node (research tree icon map, key -> icon)
// Squads go by list position (ids differ per game).
// ---------------------------------------------------------------------------------------------
int IndexOfId(int id);
int IdAtIndex(int index);
std::string SquadNameById(int id);

HWND GameHwnd() {
  static HWND h = nullptr;
  if (!h || !IsWindow(h)) h = FindWindowW(L"GoH_WND", nullptr);
  return h;
}

// Absolute rect (game pixels) of a visible widget, clipped to scroll viewports: false when it is
// hidden, scrolled out of view or zero-sized.
bool WidgetAbsRect(uintptr_t w, float& x, float& y, float& wd, float& ht) {
  std::vector<uintptr_t> chain;
  for (uintptr_t p = w; p && chain.size() < 64; p = ReadOr<uintptr_t>(p + 0xf0, 0)) {
    if (!(ReadOr<uint32_t>(p + 0x48, 0) & 2)) return false;
    chain.push_back(p);
  }
  float ax = 0, ay = 0;
  float cx0 = -1e9f, cy0 = -1e9f, cx1 = 1e9f, cy1 = 1e9f;  // clip from viewports
  for (size_t i = chain.size(); i-- > 0;) {
    const uintptr_t p = chain[i];
    ax += ReadOr<int>(p + 0x98, 0);
    ay += ReadOr<int>(p + 0x9c, 0);
    if (i > 0 && mem::ClassNameOf(p).find("eViewport") != std::string::npos) {
      cx0 = std::max(cx0, ax);
      cy0 = std::max(cy0, ay);
      cx1 = std::min(cx1, ax + ReadOr<int>(p + 0xa0, 0));
      cy1 = std::min(cy1, ay + ReadOr<int>(p + 0xa4, 0));
    }
  }
  wd = static_cast<float>(ReadOr<int>(w + 0xa0, 0));
  ht = static_cast<float>(ReadOr<int>(w + 0xa4, 0));
  x = ax;
  y = ay;
  const float mx = x + wd / 2, my = y + ht / 2;
  return wd > 0 && ht > 0 && mx >= cx0 && mx <= cx1 && my >= cy0 && my <= cy1;
}

template <typename F>
void ForEachVisibleWidget(uintptr_t w, F&& f, int depth = 0) {
  if (!w || depth > 40 || !(ReadOr<uint32_t>(w + 0x48, 0) & 2)) return;
  f(w);
  uintptr_t b = ReadOr<uintptr_t>(w + 0xd8, 0), e = ReadOr<uintptr_t>(w + 0xe0, 0);
  if (!b || e < b || e - b > 0x2000) return;
  for (uintptr_t c = b; c < e; c += 8) ForEachVisibleWidget(ReadOr<uintptr_t>(c, 0), f, depth + 1);
}

std::string CardTarget(uintptr_t w, std::string* label) {
  const std::string cls = mem::ClassNameOf(w);
  if (cls.find("eGUI_ReinforcementsPortrait") != std::string::npos) {
    std::string name;
    uintptr_t def = ReadOr<uintptr_t>(w + 0x2e8, 0);
    if (!def || !mem::ReadStdString(def + 0x48, name, 96) || name.empty()) return {};
    if (label) *label = UnitDisplayName(name);
    return "U:" + name;
  }
  const bool vet = cls.find("eGUI_VeteransPortrait") != std::string::npos, army = cls.find("eGUI_StagePortrait") != std::string::npos;
  if (vet || army) {
    const int id = ReadOr<int>(w + 0x2f4, -1), idx = id >= 0 ? IndexOfId(id) : -1;  // squad id (+0x2e8 = veterancy)
    if (idx < 0) return {};
    if (label) *label = UnitDisplayName(SquadNameById(id));
    return std::string(vet ? "V:" : "A:") + std::to_string(idx);
  }
  return {};
}

// What the player points at (game pixels px, py) on their current screen, or "" for empty space.
std::string PingTargetAt(const std::string& screen, float px, float py, std::string* label) {
  if (screen == "RESEARCH" && g_researchTree) {
    std::string found;
    ForEachMapEntry(g_researchTree + 0x1d8, [&](uintptr_t keyStr, uintptr_t icon) {
      float x, y, wd, ht;
      std::string key;
      if (!found.empty() || !icon || !WidgetAbsRect(icon, x, y, wd, ht)) return;
      if (px >= x && py >= y && px < x + wd && py < y + ht && mem::ReadStdString(keyStr, key, 128)) {
        found = "R:" + key;
        if (label) *label = UnitDisplayName(key);
      }
    });
    return found;
  }
  uintptr_t page = g_page.load();
  uintptr_t root = page ? ReadOr<uintptr_t>(page + off::kPageRoot, 0) : 0;
  std::vector<WidgetHit> chain;
  HitChain(root, 0, 0, px, py, chain, 0);
  for (size_t i = chain.size(); i-- > 0;)
    if (std::string t = CardTarget(chain[i].w, label); !t.empty()) return t;
  return {};
}

// This game's widget for a ping target, as a rect in game pixels.
bool ResolvePingTarget(const std::string& target, float& x, float& y, float& wd, float& ht) {
  if (target.size() < 3 || target[1] != ':') return false;
  const std::string val = target.substr(2);
  if (target[0] == 'R') {
    if (!g_researchTree) return false;
    bool ok = false;
    ForEachMapEntry(g_researchTree + 0x1d8, [&](uintptr_t keyStr, uintptr_t icon) {
      std::string key;
      if (!ok && icon && mem::ReadStdString(keyStr, key, 128) && key == val) ok = WidgetAbsRect(icon, x, y, wd, ht);
    });
    return ok;
  }
  uintptr_t page = g_page.load();
  uintptr_t root = page ? ReadOr<uintptr_t>(page + off::kPageRoot, 0) : 0;
  bool ok = false;
  ForEachVisibleWidget(root, [&](uintptr_t w) {
    if (ok) return;
    const std::string t = CardTarget(w, nullptr);
    if (t == target) ok = WidgetAbsRect(w, x, y, wd, ht);
  });
  return ok;
}

// Friends in the research tree: their color frames the RESEARCH TREE button on our prep screen.
void ResearchButtonOutlines(const std::string& screen) {
  static bool had = false;
  std::vector<overlay::Outline> list;
  RECT rc{};
  uintptr_t view = CurrentView();
  uintptr_t btn = view ? FindChild(view, "btn_open_research") : 0;
  float x, y, wd, ht;
  if (screen == "PREP" && btn && GameHwnd() && GetClientRect(GameHwnd(), &rc) && rc.right > 0 && rc.bottom > 0 &&
      WidgetAbsRect(btn, x, y, wd, ht)) {
    const int me = room::MySlot();
    const unsigned long long now = GetTickCount64();
    for (int i = 0; i < 4; ++i) {
      const room::Presence& pr = room::PresenceOf(i);
      if (i == me || !room::Slot(i).present || !pr.at || now - pr.at > 5000 || pr.screen != "RESEARCH") continue;
      overlay::Outline o;
      o.x = x / rc.right;
      o.y = y / rc.bottom;
      o.w = wd / rc.right;
      o.h = ht / rc.bottom;
      o.rgb = PlayerRgb(i);
      list.push_back(o);
    }
  }
  if (!list.empty() || had) overlay::SetOutlines(list.data(), static_cast<int>(list.size()));
  had = !list.empty();
}

// A research applied from the network (host replaying a friend's, or a mirror replaying the
// host's) skips the UI updates the tree's own node handler does. Do them here:
//  - research tree (if built): the node's state = researched (icon+0x2e8 = 1, then its vt+0x1d0
//    redraw, as FUN_1400e1a50 does), then the tree's state refresh (vt[20], FUN_1400e1ae0);
//  - recruit list: the view's own "tab clicked" event (8) rebuilds the open tab's unit list,
//    which is where research-locked units become buyable.
bool g_researchRefresh = true;  // tested in game (0.15.4); "researchrefresh 0" turns it off
void RefreshAfterResearch(uintptr_t view, const std::string& key) {
  if (!g_researchRefresh) return;
  using VoidFn = void(__fastcall*)(uintptr_t);
  uintptr_t tree = g_researchTree;
  if (tree && mem::ClassNameOf(tree).find("eGUI_CampaignResearchTree") != std::string::npos) {
    int marked = 0;
    ForEachMapEntry(tree + 0x1d8, [&](uintptr_t keyStr, uintptr_t icon) {
      std::string k;
      if (!icon || !mem::ReadStdString(keyStr, k, 128) || k != key) return;
      int& state = *reinterpret_cast<int*>(icon + 0x2e8);
      if (state != 1 && state != 4) {
        state = 1;
        if (auto fn = reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(icon, 0) + 0x1d0, 0))) fn(icon);
      }
      ++marked;
    });
    if (auto fn = reinterpret_cast<VoidFn>(ReadOr<uintptr_t>(ReadOr<uintptr_t>(tree, 0) + 20 * 8, 0))) fn(tree);
    log::Writef("research: tree refreshed for %s (%d node)", key.c_str(), marked);
  }
  if (view && g_origViewEvent) {
    alignas(16) unsigned char ev[0x40] = {};
    *reinterpret_cast<int*>(ev + 8) = 8;  // "tab changed": re-lists the current tab's units
    g_origViewEvent(view, reinterpret_cast<uintptr_t>(ev));
    log::Writef("research: recruit list refreshed for %s", key.c_str());
  }
}

void ResearchLabelsTick() {
  static int shownMp = -1;
  static uintptr_t forTree = 0;
  const int mp = g_conquestMp ? 1 : 0;
  if (!g_researchTree || (g_dbgOff & 16) || (shownMp == mp && forTree == g_researchTree)) return;
  if (mem::ClassNameOf(g_researchTree).find("eGUI_CampaignResearchTree") == std::string::npos) {
    g_researchTree = 0;
    return;
  }
  int done = 0;
  ForEachMapEntry(g_researchTree + 0x1d8, [&](uintptr_t keyStr, uintptr_t icon) {
    std::string key;
    if (!mem::ReadStdString(keyStr, key, 128) || key.rfind("reinforcement_stage_", 0) != 0 || key.size() != 21) return;
    const char n = key.back();
    if (n < '2' || n > '5') return;
    uintptr_t title = ReadOr<uintptr_t>(icon + 0x220, 0);
    if (!title) return;
    const int add = VanillaStageCP(g.options.Get(), n - '0');
    std::string text = mp ? "+" + std::to_string(add) + " CP for the team" : Localize("main_menu2/dynamic_campaign/" + key);
    if (text.empty()) return;
    SetText(title, text);
    ++done;
  });
  log::Writef("caps: research tree labels %s (%d nodes)", mp ? "set to +N CP for the team" : "restored", done);
  shownMp = mp;
  forTree = g_researchTree;
}

// Logic tick: recompute the cap from research, keep GlobalMaxCP in step.
void ArmyCapsTick() {
  ResearchLabelsTick();
  uintptr_t opts = g.options.Get();
  if (!opts || !g_origStageResearched) return;
  if (!g_conquestMp) {
    if (g_savedGlobalMaxCP >= 0) {
      *reinterpret_cast<int*>(opts + off::kOptGlobalMaxCP) = g_savedGlobalMaxCP;
      log::Writef("caps: GlobalMaxCP restored to %d", g_savedGlobalMaxCP);
      g_savedGlobalMaxCP = -1;
    }
    g_armyCap = 0;
    return;
  }
  if (!g_researchObj && g.researchGetter) g_researchObj = g.researchGetter();
  if (!g_researchObj) return;
  int researched = 0;
  for (int n = 2; n <= 5; ++n) researched += g_origStageResearched(g_researchObj, n) ? 1 : 0;
  int team = 0;
  for (int n = 1; n <= 1 + researched; ++n) team += VanillaStageCP(opts, n);
  if (team <= 0) return;  // options not readable yet
  const int players = CapPlayers();
  const int cap = team / players;
  static int lastTeam = 0, lastPlayers = 0;
  if (cap != g_armyCap || team != lastTeam || players != lastPlayers) {
    log::Writef("caps: team %d CP (%d stage research%s) / %d player%s = %d CP per army", team, researched,
                researched == 1 ? "" : "es", players, players == 1 ? "" : "s", cap);
    log::Writef("caps: vanilla stage caps %d %d %d %d %d", VanillaStageCP(opts, 1), VanillaStageCP(opts, 2),
                VanillaStageCP(opts, 3), VanillaStageCP(opts, 4), VanillaStageCP(opts, 5));
    if (g_armyCap > 0 && cap != g_armyCap)
      CoopFeed("Every army can now field " + std::to_string(cap) + " CP (" + std::to_string(team) + " for the team)");
    g_armyCap = cap;
    lastTeam = team;
    lastPlayers = players;
    // Redraw the stage panel (its "used/cap" header): the view's own "stage tab changed" event.
    if (uintptr_t view = CurrentView(); view && g_origViewEvent) {
      alignas(16) unsigned char ev[0x40] = {};
      *reinterpret_cast<int*>(ev + 8) = 0x10;
      g_origViewEvent(view, reinterpret_cast<uintptr_t>(ev));
    }
  }
  const int total = players * cap + ReadOr<int>(opts + off::kOptSpecialCP, 0) + ReadOr<int>(opts + off::kOptEmplacementCP, 0);
  int& gmax = *reinterpret_cast<int*>(opts + off::kOptGlobalMaxCP);
  if (g_savedGlobalMaxCP < 0) g_savedGlobalMaxCP = gmax;
  const int want = std::max(g_savedGlobalMaxCP, total);
  if (gmax != want) {
    log::Writef("caps: GlobalMaxCP %d -> %d", gmax, want);
    gmax = want;
  }
}

// ---------------------------------------------------------------------------------------------
// Conquest MP networking glue (docs/NETWORK.md). Host: a Conquest MP prep page opens a room with
// the campaign's save as the base. Client: the host's save becomes the "goh_coop mirror" campaign;
// in it, local actions are forwarded (Forwarding) and the host's APPLIED stream is replayed here.
// ---------------------------------------------------------------------------------------------
struct PendingApplied {
  uint64_t seq = 0;
  int slot = 0;
  std::string line;
  int result = 0;
  uint64_t checksum = 0;
};
std::vector<PendingApplied> g_applied;  // client: APPLIED for the current base, in order
size_t g_appliedNext = 0;               // next one to apply on the open mirror page
uintptr_t g_mirrorView = 0, g_hostView = 0;
// Client: a base arrived and the mirror has to be (re)opened. Opening a campaign while one (or a
// battle) is running throws "Core already initialized" (mp.cpp), which is fatal, so this always
// goes: 1 = wait for a safe moment (startup done, no battle), leave to the main menu;
// 2 = wait for the prep page to be destroyed and the core to wind down, then open the mirror.
int g_reopenMirror = 0;
uint64_t g_firstTickMs = 0;  // GetTickCount64 at the first logic tick (startup settle time)
uint64_t g_battleLobby = 0;  // host: the game's battle lobby during a Conquest MP session
int g_reopenMode = 0x2005;  // page manager mode for leaving (cmd "reopenmode <n>" to experiment)
uint64_t g_reopenTick = 0;
bool g_netInit = false;
int g_nameOffset = -1;  // offset of the campaign name std::string inside eCampaignSaveInfo

std::filesystem::path CampaignDir() { return mirror::CampaignDir(steam::MySteamId()); }

std::string LowerAscii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Name of the open campaign. The game saves it as "<lowercased name>.sav", so the field is found
// once by looking for a string in eCampaignSaveInfo whose file exists.
std::string CampaignName(uintptr_t view) {
  const uintptr_t si = view + off::kViewSaveInfo;
  std::string s;
  if (g_nameOffset >= 0) return mem::ReadStdString(si + g_nameOffset, s, 128) ? s : std::string();
  const std::filesystem::path dir = CampaignDir();
  for (int o = 0; o < 0x300; o += 8) {
    if (!mem::ReadStdString(si + o, s, 128) || s.empty() || s.size() > 100) continue;
    bool printable = true;
    for (unsigned char c : s) printable &= c >= 0x20 && c < 0x7f;
    std::error_code ec;
    if (printable && std::filesystem::exists(dir / (LowerAscii(s) + ".sav"), ec)) {
      g_nameOffset = o;
      log::Writef("net: campaign name is eCampaignSaveInfo+0x%x ('%s')", o, s.c_str());
      return s;
    }
  }
  return {};
}

// Friends keep SELECT CAMPAIGN (their Operation Map pick goes to the host) and the map preview.
void HideHostOnlyButtons(uintptr_t page) {
  uintptr_t root = ReadOr<uintptr_t>(page + off::kPageRoot, 0);
  if (!root || !g.setVisible) return;
  for (const char* id : {"btn_save", "btn_start", "btn_coop"})
    if (uintptr_t w = FindChild(root, id)) g.setVisible(w, false);
  if (g_cui.invite) g.setVisible(g_cui.invite, false);
}

void HostRemoteIntent(int slot, const std::string& line) {
  uintptr_t view = CurrentView();
  Intent it;
  if (!view || g_clientMirror || !IntentFromLine(line, it)) return;
  // Name for the feed, before the action (a sold squad is gone afterwards).
  if (it.kind == IntentKind::Stage || it.kind == IntentKind::Sell || it.kind == IntentKind::ResupplyOne)
    it.unitName = SquadNameById(IdAtIndex(it.index));
  uint64_t r = 0;
  if (!ApplyIntent(it, view, r)) {
    log::Writef("net: intent from slot %d could not run: %s", slot, DescribeIntent(it).c_str());
    return;
  }
  it.result = r & 0xff;
  it.checksum = StateChecksum(view);
  if (std::string fl = FeedLine(it, Upper(room::Slot(slot).name)); !fl.empty()) CoopFeed(fl);
  log::Writef("net: applied for slot %d: %s = %llu", slot, DescribeIntent(it).c_str(), (unsigned long long)it.result);
  room::HostApplied(slot, IntentToLine(it), static_cast<int>(it.result), it.checksum);
}

// Opens the "goh_coop mirror" campaign directly (as LOAD CONQUEST would), after rescanning the
// campaign folder so the freshly written file is in the game's list. False -> fall back to the menu.
// Opens a campaign by name (file stem) in Conquest MP mode, as LOAD CONQUEST would. Only call it
// from the main menu (never while a campaign or battle runs: "Core already initialized").
bool OpenCampaignByName(const std::string& name) {
  if (!g.openCampaign || !g.campaignMgr || !g.campaignRescan || !g.campaignLookup) return false;
  uintptr_t mgr = g.campaignMgr();
  if (!mgr) return false;
  g.campaignRescan(mgr);
  if (!g.campaignLookup(mgr, &name)) {
    log::Writef("net: campaign '%s' not in the game's list after rescan", name.c_str());
    return false;
  }
  g_conquestMp = true;
  log::Writef("net: opening campaign '%s'", name.c_str());
  g.openCampaign(&name);
  return true;
}

bool OpenMirrorCampaign() { return OpenCampaignByName(mirror::kMirrorName); }

void ClientBase(const std::string& campaign, const std::string& bytes) {
  std::filesystem::path written;
  if (!mirror::WriteMirror(CampaignDir(), bytes, written)) {
    CoopFeed("Could not save the host's campaign");
    return;
  }
  g_applied.clear();
  g_appliedNext = 0;
  CoopFeed(g_clientMirror ? "The host's campaign was updated" : "Received " + campaign + " from the host");
  g_mirrorView = 0;
  g_reopenMirror = 1;  // opened from NetTick once it is safe
}

void ClientApplied(uint64_t seq, int slot, const std::string& line, int result, uint64_t checksum) {
  PendingApplied p;
  p.seq = seq;
  p.slot = slot;
  p.line = line;
  p.result = result;
  p.checksum = checksum;
  g_applied.push_back(std::move(p));
}

void ApplyPendingOnMirror(uintptr_t view) {
  while (g_appliedNext < g_applied.size()) {
    const PendingApplied& p = g_applied[g_appliedNext++];
    Intent it;
    if (!IntentFromLine(p.line, it)) continue;
    if (it.kind == IntentKind::Stage || it.kind == IntentKind::Sell || it.kind == IntentKind::ResupplyOne)
      it.unitName = it.unitName.empty() ? SquadNameById(IdAtIndex(it.index)) : it.unitName;
    uint64_t r = 0;
    const bool ran = ApplyIntent(it, view, r);
    const uint64_t c = StateChecksum(view);
    it.result = static_cast<uint64_t>(p.result);
    const bool ok = ran && (p.checksum == 0 || c == p.checksum);  // 0 = not checked (fake host)
    log::Writef("net: APPLIED #%llu slot %d %s: %s", (unsigned long long)p.seq, p.slot, DescribeIntent(it).c_str(),
                ok ? "in sync" : "OUT OF SYNC");
    if (std::string fl = FeedLine(it, Upper(room::Slot(p.slot).name)); !fl.empty()) CoopFeed(fl);
    if (!ok) CoopFeed("Out of sync with the host: leave and rejoin");
  }
}

// Host: invites every room member who isn't in the battle lobby yet (Steam's own invite, which
// the game shows like any other battle invite).
void InviteRoomToBattle() {
  static uint64_t forLobby = 0;
  static std::vector<uint64_t> invited;  // once per member per lobby (no invite spam)
  if (!g_battleLobby) return;
  if (forLobby != g_battleLobby) {
    forLobby = g_battleLobby;
    invited.clear();
  }
  const std::vector<uint64_t> in = steam::LobbyMembers(g_battleLobby);
  for (int i = 1; i < room::kSlots; ++i) {
    const room::Member& m = room::Slot(i);
    if (!m.present || m.id < 0x0110000100000000ull) continue;  // empty, loopback or fake ids
    if (std::find(in.begin(), in.end(), m.id) != in.end()) continue;
    if (std::find(invited.begin(), invited.end(), m.id) != invited.end()) continue;
    invited.push_back(m.id);
    const bool ok = steam::InviteToLobby(g_battleLobby, m.id);
    log::Writef("net: battle lobby %llu: invited %s -> %d", (unsigned long long)g_battleLobby, m.name.c_str(), ok ? 1 : 0);
    if (ok) CoopFeed("Invited " + Upper(m.name) + " to the battle");
  }
}

void HandleJoinString(const std::string& connect) {
  const std::string tag = "+goh_coop_join ";
  size_t p = connect.find(tag);
  if (p == std::string::npos) return;
  uint64_t host = std::strtoull(connect.c_str() + p + tag.size(), nullptr, 10);
  if (host == 2) {  // developer test: "+goh_coop_join 2" joins the fake in-process host
    std::string bytes;
    if (mirror::ReadAll(CampaignDir() / "zz goh_coop test.sav", bytes)) room::StartFakeHost("zz goh_coop test", std::move(bytes));
    return;
  }
  if (host && host != steam::MySteamId()) room::Join(host);
}

void NetInit() {
  g_netInit = true;
  if (!steam::Init()) return;
  steam::onSessionRequest = [](uint64_t) { return room::GetRole() == room::Role::Host; };
  steam::onJoinRequested = [](uint64_t, const std::string& connect) { HandleJoinString(connect); };
  room::feed = [](const std::string& line) { CoopFeed(line); };
  room::applyRemoteIntent = &HostRemoteIntent;
  room::onBase = &ClientBase;
  room::onApplied = &ClientApplied;
  // Host: the game made its battle lobby (START in a co-op Conquest battle) -> invite the room.
  steam::onLobbyEntered = [](uint64_t lobby) {
    if (room::GetRole() != room::Role::Host || !g_conquestMp) return;
    g_battleLobby = lobby;
    InviteRoomToBattle();
  };
  steam::onLobbyInvite = [](uint64_t from, uint64_t) {
    if (room::GetRole() == room::Role::Client && from == room::HostId())
      CoopFeed("Joining " + Upper(room::Slot(0).name) + "'s battle...");
  };
  // Started by Steam from a friend's "Join Game" / invite: the connect string is on the command line.
  std::wstring cl = GetCommandLineW();
  size_t p = cl.find(L"+goh_coop_join ");
  if (p != std::wstring::npos) {
    std::string s(cl.begin() + p, cl.end());
    log::Writef("net: started with a join request: %s", s.c_str());
    RunOnLogicThread([s] { HandleJoinString(s); });
  }
}

// Developer test channel: commands in Documents\...\goh_coop\cmd.txt (one per line), so tests can
// run without touching the mouse. The file is deleted after reading; results go to the log.
void TestChannel() {
  if (log::Dir().empty()) return;
  const std::filesystem::path f = log::Dir() / L"cmd.txt";
  std::string text;
  std::error_code ec;
  if (!std::filesystem::exists(f, ec) || !mirror::ReadAll(f, text) || text.empty()) return;  // empty: still being written
  std::filesystem::remove(f, ec);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    std::string cmd = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == ' ')) cmd.pop_back();
    if (cmd.empty()) continue;
    log::Writef("cmd: %s", cmd.c_str());
    if (cmd == "conquestmp") OpenConquestMp();
    else if (cmd == "loopback") room::StartLoopbackClient();
    else if (cmd.rfind("shot ", 0) == 0) overlay::RequestShot(cmd.c_str() + 5);  // "shot <path.bmp>"
    else if (cmd.rfind("fakehost", 0) == 0) {
      // "fakehost <campaign file stem>": this game joins a fake in-process host that sends that save.
      std::string stem = cmd.size() > 9 ? cmd.substr(9) : std::string("zz goh_coop test");
      std::string bytes;
      if (mirror::ReadAll(CampaignDir() / (stem + ".sav"), bytes)) room::StartFakeHost(stem, std::move(bytes));
      else log::Writef("cmd: no campaign file '%s.sav'", stem.c_str());
    }
    else if (cmd.rfind("fakerebase", 0) == 0) {
      std::string stem = cmd.size() > 11 ? cmd.substr(11) : std::string("zz goh_coop test");
      std::string bytes;
      if (mirror::ReadAll(CampaignDir() / (stem + ".sav"), bytes)) room::FakeHostRebase(std::move(bytes));
      else log::Writef("cmd: no campaign file '%s.sav'", stem.c_str());
    }
    else if (cmd.rfind("reopenmode ", 0) == 0) g_reopenMode = static_cast<int>(std::strtol(cmd.c_str() + 11, nullptr, 0));
    else if (cmd.rfind("host ", 0) == 0) {  // "host <campaign stem>": open it as the Conquest MP host (from the main menu)
      if (g_page.load() || g_lastGame) log::Write("cmd: leave the current campaign/battle first");
      else OpenCampaignByName(cmd.substr(5));
    }
    else if (cmd == "openmirror") log::Writef("cmd: open mirror -> %d", OpenMirrorCampaign() ? 1 : 0);
    else if (cmd == "invite") room::OpenInviteDialog();
    else if (cmd == "leave") Navigate("page_main", 0x2005);  // close the Conquest page like the mirror reload does
    else if (cmd.rfind("loopready ", 0) == 0) room::LoopbackReady(cmd[10] == '1');
    else if (cmd.rfind("researchrefresh ", 0) == 0) { g_researchRefresh = cmd[16] == '1'; log::Writef("cmd: research refresh %d", g_researchRefresh ? 1 : 0); }
    else if (cmd.rfind("dbgoff ", 0) == 0) { g_dbgOff = std::atoi(cmd.c_str() + 7); log::Writef("cmd: dbgoff %d", g_dbgOff); }
    else if (cmd.rfind("join ", 0) == 0) room::Join(std::strtoull(cmd.c_str() + 5, nullptr, 10));
    else if (cmd == "leave") room::Leave();
    else if (cmd == "close") room::HostClose();
    else if (cmd == "ready") ToggleReady();
    else if (cmd == "replay") ReplayIntents();
    else if (cmd == "loadintents") LoadIntentsFile();
    else if (cmd == "act resupplyall") {
      // Same path as clicking RESUPPLY ALL: forwarded on a client mirror, applied + recorded otherwise.
      if (uintptr_t v = CurrentView()) log::Writef("cmd: resupply all -> %llu", (unsigned long long)HkResupplyAll(v + off::kViewWallet));
      else log::Write("cmd: no prep view");
    }
    else if (cmd.rfind("act sell ", 0) == 0) {  // "act sell <squad list position>": same path as DISMISS
      int idx = std::atoi(cmd.c_str() + 9), id = IdAtIndex(idx);
      if (id >= 0 && CurrentView()) log::Writef("cmd: sell squad #%d (%s) = %llu", idx, SquadNameById(id).c_str(),
                                                (unsigned long long)HkSell(CurrentView(), &id));
    }
    else if (cmd.rfind("act stage ", 0) == 0) {
      // "act stage <squad list position> <stage>": same path as dragging a squad onto a stage tab.
      int idx = -1, st = 0;
      if (std::sscanf(cmd.c_str() + 10, "%d %d", &idx, &st) == 2 && CurrentView()) {
        int id = IdAtIndex(idx);
        log::Writef("cmd: stage squad #%d (id %d, %s) -> stage %d = %d", idx, id, SquadNameById(id).c_str(), st,
                    id >= 0 ? (int)HkViewStage(CurrentView(), &id, st) : -1);
      }
    }
    else if (cmd.rfind("act nextmap ", 0) == 0) {
      // "act nextmap <point> <map>": what the host does with a friend's Operation Map pick.
      char point[128] = {}, map[128] = {};
      if (std::sscanf(cmd.c_str() + 12, "%127s %127s", point, map) == 2 && CurrentView()) {
        Intent it;
        it.kind = IntentKind::NextMap;
        it.key = point;
        it.defName = map;
        uint64_t r = 0;
        const bool ran = ApplyIntent(it, CurrentView(), r);
        it.result = r;
        if (ran) RecordIntent(it, CurrentView());
        log::Writef("cmd: nextmap %s (%s) ran %d", point, map, ran ? 1 : 0);
      }
    }
    else if (cmd.rfind("act research ", 0) == 0) {
      // "act research <key> <rp>": what the host does with a friend's research request.
      char key[128] = {};
      float rp = 0;
      if (std::sscanf(cmd.c_str() + 13, "%127s %f", key, &rp) == 2 && CurrentView()) {
        Intent it;
        it.kind = IntentKind::Research;
        it.key = key;
        it.cost[3] = rp;
        uint64_t r = 0;
        const bool ran = ApplyIntent(it, CurrentView(), r);
        it.result = r;
        if (ran) RecordIntent(it, CurrentView());
        log::Writef("cmd: research %s (%.1f RP) ran %d = %llu", key, rp, ran ? 1 : 0, (unsigned long long)r);
      }
    }
    else if (cmd == "dumphint") {  // compare a widget with a layout tooltip against the tab button pieces
      auto dump = [](const char* tag, uintptr_t w) {
        if (!w) return;
        std::string line;
        for (int o = 0x40; o < 0x110; o += 4) {
          char b[16];
          std::snprintf(b, sizeof(b), "%08x ", ReadOr<uint32_t>(w + o, 0));
          line += b;
          if ((o & 0x1f) == 0x1c) line += "| ";
        }
        log::Writef("cmd: %s %p (%s) +40: %s", tag, (void*)w, mem::ClassNameOf(w).c_str(), line.c_str());
      };
      dump("armybtn", g_cui.army[0]);
      dump("armybtn2", g_cui.army[1]);
      dump("ready", g_cui.ready);
      dump("tabbtn", g_cui.tabButtons[0]);
      dump("tabradio", ReadOr<uintptr_t>(g_cui.tabButtons[0] + 0x148, 0));
      dump("tabpic", g_cui.tabPics[0]);
    }
    else if (cmd.rfind("fakepres ", 0) == 0) g_fakePres = cmd[9] - '0';
    else if (cmd.rfind("demonames ", 0) == 0) {  // made-up names, no Steam pictures (public screenshots)
      const bool on = cmd[10] == '1';
      room::DemoNames(on);
      g_demoPics = on;
    }
    else if (cmd == "hit") {  // widget chain under the mouse (deepest last)
      float fx = 0, fy = 0;
      RECT rc{};
      HWND hwnd = FindWindowW(L"GoH_WND", nullptr);
      if (!overlay::LocalCursor(fx, fy) || !hwnd || !GetClientRect(hwnd, &rc)) {
        log::Write("cmd: hit: cursor not over the game");
      } else {
        const float px = fx * rc.right, py = fy * rc.bottom;
        uintptr_t page = g_page.load();
        uintptr_t root = page ? ReadOr<uintptr_t>(page + off::kPageRoot, 0) : 0;
        std::vector<WidgetHit> chain;
        HitChain(root, 0, 0, px, py, chain, 0);
        log::Writef("cmd: hit at %.0f,%.0f: %zu widgets", px, py, chain.size());
        for (const WidgetHit& h : chain) {
          std::string id;
          mem::ReadStdString(h.w + 0x58, id, 64);
          log::Writef("cmd:   %p %s '%s' rect %.0f,%.0f %.0fx%.0f", (void*)h.w, mem::ClassNameOf(h.w).c_str(), id.c_str(), h.x, h.y,
                      h.wd, h.ht);
        }
        for (const WidgetHit& h : chain) {  // card-like widgets: fields that point at game objects
          const std::string cls = mem::ClassNameOf(h.w);
          if (cls.find("Portrait") == std::string::npos && cls.find("Research") == std::string::npos && cls.find("Icon") == std::string::npos) continue;
          for (int o = 0x1c0; o < 0x340; o += 8) {
            uintptr_t v = ReadOr<uintptr_t>(h.w + o, 0);
            std::string vc = v > 0x10000 ? mem::ClassNameOf(v) : std::string();
            std::string s;
            if (vc.empty()) mem::ReadStdString(h.w + o, s, 48);
            if (!vc.empty() || (s.size() > 2 && s.size() < 48 && std::isalpha(static_cast<unsigned char>(s[0]))))
              log::Writef("cmd:   %s +%03x = %p %s %s", cls.c_str(), o, (void*)v, vc.c_str(), s.c_str());
            int iv = ReadOr<int>(h.w + o, -1);
            if (vc.empty() && s.empty() && iv >= 0 && iv < 64) log::Writef("cmd:   %s +%03x = int %d", cls.c_str(), o, iv);
          }
        }
        if (!chain.empty()) {  // the deepest widget's children (two levels)
          std::function<void(uintptr_t, int)> kids = [&](uintptr_t w, int lvl) {
            uintptr_t b = ReadOr<uintptr_t>(w + 0xd8, 0), e = ReadOr<uintptr_t>(w + 0xe0, 0);
            if (!b || e < b || e - b > 0x2000) return;
            int shown = 0;
            for (uintptr_t c = b; c < e && shown < 8; c += 8, ++shown) {
              uintptr_t k = ReadOr<uintptr_t>(c, 0);
              log::Writef("cmd:   %*s child %p %s pos %d,%d size %dx%d flags %x", lvl * 2, "", (void*)k, mem::ClassNameOf(k).c_str(),
                          ReadOr<int>(k + 0x98, 0), ReadOr<int>(k + 0x9c, 0), ReadOr<int>(k + 0xa0, 0), ReadOr<int>(k + 0xa4, 0),
                          ReadOr<uint32_t>(k + 0x48, 0));
              if (lvl < 2) kids(k, lvl + 1);
            }
          };
          kids(chain.back().w, 1);
        }
      }
    }
    else if (cmd.rfind("pingat ", 0) == 0) {  // "pingat <fx> <fy>": as if this player middle-clicked there
      float fx = 0, fy = 0;
      RECT rc{};
      if (std::sscanf(cmd.c_str() + 7, "%f %f", &fx, &fy) == 2 && GameHwnd() && GetClientRect(GameHwnd(), &rc)) {
        std::string label;
        const std::string screen = LocalScreen();
        const std::string target = PingTargetAt(screen, fx * rc.right, fy * rc.bottom, &label);
        log::Writef("cmd: pingat %.2f,%.2f on %s -> target '%s' (%s)", fx, fy, screen.c_str(), target.c_str(), label.c_str());
        room::SendPing(screen, fx, fy, label, target);
      }
    }
    else if (cmd == "cards") {  // squad cards vs squad ids (what +0x2e8 holds)
      std::string ids;
      for (int id : SquadIds()) ids += std::to_string(id) + " ";
      log::Writef("cmd: squad ids in list order: %s", ids.c_str());
      {  // offsets that hold the squad id on every veteran card (cards are in list order)
        std::vector<int> idv = SquadIds();
        std::vector<uintptr_t> cards;
        uintptr_t pg = g_page.load();
        ForEachVisibleWidget(pg ? ReadOr<uintptr_t>(pg + off::kPageRoot, 0) : 0, [&](uintptr_t w) {
          if (mem::ClassNameOf(w).find("eGUI_VeteransPortrait") != std::string::npos) cards.push_back(w);
        });
        std::string hits;
        for (int o = 0; o < 0x800 && !cards.empty() && cards.size() == idv.size(); o += 4) {
          bool all = true;
          for (size_t k = 0; k < cards.size() && all; ++k) all = ReadOr<int>(cards[k] + o, -1) == idv[k];
          if (all) hits += "+" + std::to_string(o) + " ";
          bool ptr = true;  // or a pointer to an object holding the id at +0..+0x80
          (void)ptr;
        }
        log::Writef("cmd: %zu veteran cards; id offsets (decimal): %s", cards.size(), hits.c_str());
      }
      uintptr_t page = g_page.load();
      ForEachVisibleWidget(page ? ReadOr<uintptr_t>(page + off::kPageRoot, 0) : 0, [](uintptr_t w) {
        const std::string cls = mem::ClassNameOf(w);
        if (cls.find("eGUI_VeteransPortrait") == std::string::npos && cls.find("eGUI_StagePortrait") == std::string::npos) return;
        log::Writef("cmd:   %s +2b0 %d +2e0 %d +2e4 %d +2e8 %d +2ec %d +2f0 %d", cls.c_str(), ReadOr<int>(w + 0x2b0, -1), ReadOr<int>(w + 0x2e0, -1),
                    ReadOr<int>(w + 0x2e4, -1), ReadOr<int>(w + 0x2e8, -1), ReadOr<int>(w + 0x2ec, -1), ReadOr<int>(w + 0x2f0, -1));
      });
    }
    else if (cmd == "dumprect") {  // widget geometry: the ring is 50x50, the picture 44x44 (layout)
      uintptr_t view = CurrentView();
      uintptr_t ring = view ? FindChild(view, "goh_cmd_1_ring") : 0, pic = view ? FindChild(view, "goh_cmd_1_pic") : 0;
      for (auto [tag, w, want] : {std::tuple{"ring", ring, 50}, std::tuple{"pic", pic, 44}}) {
        if (!w) continue;
        std::string ints, floats;
        for (int o = 0x40; o < 0x200; o += 4) {
          const int v = ReadOr<int>(w + o, 0);
          const float f = ReadOr<float>(w + o, 0);
          char b[48];
          if (v == want) { std::snprintf(b, sizeof(b), "+%03x ", o); ints += b; }
          if (std::fabs(f - want) < 0.01f) { std::snprintf(b, sizeof(b), "+%03x ", o); floats += b; }
        }
        log::Writef("cmd: %s %p int %d at %s| float at %s", tag, (void*)w, want, ints.c_str(), floats.c_str());
        std::string line;
        for (int o = 0x40; o < 0x120; o += 4) {
          char b[16];
          std::snprintf(b, sizeof(b), "%08x ", ReadOr<uint32_t>(w + o, 0));
          line += b;
        }
        log::Writef("cmd: %s +40: %s", tag, line.c_str());
      }
      // parent: an object near the ring that holds pointers to both ring and pic (children list)
      for (int o = 0; o < 0x200 && ring && pic; o += 8) {
        uintptr_t cand = ReadOr<uintptr_t>(ring + o, 0);
        if (cand < 0x10000 || cand == ring) continue;
        for (int q = 0; q < 0x400; q += 8) {
          uintptr_t vb = ReadOr<uintptr_t>(cand + q, 0), ve = ReadOr<uintptr_t>(cand + q + 8, 0);
          if (vb < 0x10000 || ve <= vb || ve - vb > 0x800) continue;
          bool hasRing = false, hasPic = false;
          for (uintptr_t e = vb; e < ve; e += 8) {
            uintptr_t x = ReadOr<uintptr_t>(e, 0);
            hasRing |= x == ring;
            hasPic |= x == pic;
          }
          if (hasRing && hasPic)
            log::Writef("cmd: ring+%03x -> %p (%s) children vector at +%03x (%llu entries)", o, (void*)cand,
                        mem::ClassNameOf(cand).c_str(), q, (unsigned long long)((ve - vb) / 8));
        }
      }
    }
    else if (cmd == "findring") {  // where a BackgroundPanel keeps backgroundColor="FF5A3C1E"
      uintptr_t view = CurrentView();
      uintptr_t w = view ? FindChild(view, "goh_cmd_1_ring") : 0;
      log::Writef("cmd: ring %p %s", (void*)w, w ? mem::ClassNameOf(w).c_str() : "-");
      if (w) {
        const uint32_t pats[] = {0xFF5A3C1Eu, 0x1E3C5AFFu, 0xFF1E3C5Au, 0x5A3C1EFFu, 0x005A3C1Eu, 0x001E3C5Au};
        for (int o = 0; o < 0x800; o += 4) {
          uint32_t v = ReadOr<uint32_t>(w + o, 0);
          for (uint32_t p : pats)
            if (v == p) log::Writef("cmd: ring +%03x = %08x", o, v);
          float f = ReadOr<float>(w + o, 0);
          if (std::fabs(f - 0x5A / 255.0f) < 0.002f || std::fabs(f - 0x3C / 255.0f) < 0.002f || std::fabs(f - 0x1E / 255.0f) < 0.002f ||
              std::fabs(f - 0.1022f) < 0.002f || std::fabs(f - 0.0452f) < 0.001f || std::fabs(f - 0.0130f) < 0.0005f || std::fabs(f - 90.0f) < 0.01f)
            log::Writef("cmd: ring +%03x = float %.4f", o, f);
        }
        std::string line;
        for (int o = 0x100; o < 0x260; o += 4) {
          char b[12];
          std::snprintf(b, sizeof(b), "%08x ", ReadOr<uint32_t>(w + o, 0));
          line += b;
        }
        log::Writef("cmd: ring +100: %s", line.c_str());
      }
    }
    else if (cmd == "dumpbtns") {  // the Conquest page's bottom buttons: class, flags (+0x48), first fields
      uintptr_t page = g_page.load();
      for (int o = 0x450; o <= 0x4a0; o += 8) {
        uintptr_t w = ReadOr<uintptr_t>(page + o, 0);
        log::Writef("cmd: page+%03x = %p %s flags %08x", o, (void*)w, w ? mem::ClassNameOf(w).c_str() : "-",
                    w ? ReadOr<uint32_t>(w + 0x48, 0) : 0);
      }
      uintptr_t root = ReadOr<uintptr_t>(page + off::kPageRoot, 0);
      for (const char* id : {"btn_save", "btn_start", "btn_open_progress", "btn_next_map", "btn_coop"}) {
        uintptr_t w = root ? FindChild(root, id) : 0;
        log::Writef("cmd: %s = %p %s flags %08x", id, (void*)w, w ? mem::ClassNameOf(w).c_str() : "-",
                    w ? ReadOr<uint32_t>(w + 0x48, 0) : 0);
      }
    }
    else if (cmd == "caps") {
      uintptr_t opts = g.options.Get();
      if (opts && g.getStageCP)
        log::Writef("cmd: caps I %d II %d III %d IV %d V %d special %d empl %d, GlobalMaxCP %d", g.getStageCP(opts, 1),
                    g.getStageCP(opts, 2), g.getStageCP(opts, 3), g.getStageCP(opts, 4), g.getStageCP(opts, 5),
                    g.getStageCP(opts, 6), g.getStageCP(opts, 7), ReadOr<int>(opts + off::kOptGlobalMaxCP, -1));
      Snapshot s;
      s.squads = g.squads.Get();
      if (s.squads) ReadSquads(s);
      for (size_t i = 0; i < s.squadList.size(); ++i)
        log::Writef("cmd:   #%zu stage %d cp %.0f %s", i, s.squadList[i].stage, s.squadList[i].cp, s.squadList[i].name.c_str());
    }
    else if (cmd.rfind("navigate ", 0) == 0) Navigate(cmd.c_str() + 9, 1);
    else if (cmd == "status") {
      log::Writef("cmd: role %d, my slot %d, host %llu, %s, view %p, campaign '%s', mirror %d, applied %zu/%zu",
                  static_cast<int>(room::GetRole()), room::MySlot(), (unsigned long long)room::HostId(),
                  room::StatusLine().c_str(), (void*)CurrentView(), CurrentView() ? CampaignName(CurrentView()).c_str() : "",
                  g_clientMirror ? 1 : 0, g_appliedNext, g_applied.size());
      for (int i = 0; i < room::kSlots; ++i)
        if (room::Slot(i).present)
          log::Writef("cmd:   slot %d %s (%llu)%s", i, room::Slot(i).name.c_str(), (unsigned long long)room::Slot(i).id,
                      room::Slot(i).ready ? " ready" : "");
    } else log::Write("cmd: unknown command");
  }
}

// Conquest MP battle start (host only): each room member gets their army, stage N = slot N-1,
// spawned and transferred to their battle player through the game's own eOperation 0xb (the
// in-battle "i" button path). The game spawns a stage at most once per battle.
struct AutoSpawn {
  uintptr_t game = 0;
  uint64_t seenAt[room::kSlots] = {};  // GetTickCount64 when the member's battle player was first seen
  bool done[room::kSlots] = {};
} g_autoSpawn;

void BattleAutoSpawnTick(uintptr_t game, uint64_t tick) {
  if (game != g_autoSpawn.game) g_autoSpawn = AutoSpawn{game};
  if (!game || !g_conquestMp || room::GetRole() != room::Role::Host) return;
  if (mem::ClassNameOf(game).find("Campaign") == std::string::npos) return;
  if (tick % 30) return;
  Snapshot s;
  s.game = game;
  ReadPlayers(s);
  for (int i = 0; i < room::kSlots; ++i) {
    const room::Member& m = room::Slot(i);
    if (!m.present || !m.id || g_autoSpawn.done[i]) continue;
    const Player* who = nullptr;
    for (const Player& p : s.players)
      if (ReadOr<uint64_t>(p.ptr + off::kPlayerSteamId, 0) == m.id) who = &p;
    if (!who) continue;
    // Give the battle a few seconds to finish setting the player up (as a human would click).
    // (Wall clock: logic ticks race while the map loads.)
    const uint64_t now = GetTickCount64();
    if (!g_autoSpawn.seenAt[i]) {
      g_autoSpawn.seenAt[i] = now;
      log::Writef("battle: %s is player id %d", m.name.c_str(), who->id);
      continue;
    }
    if (now < g_autoSpawn.seenAt[i] + 5000) continue;
    g_autoSpawn.done[i] = true;
    log::Writef("battle: giving army %s to %s (player id %d)", Roman(i + 1), m.name.c_str(), who->id);
    ActionSpawnStage(i + 1, who->id);
  }
}

// Every logic tick, after the UI tick.
void NetTick() {
  ArmyCapsTick();
  ResearchConfirmTick();
  if (!g_netInit) NetInit();
  room::Tick();
  if ((g_logicTicks.load() % 60) == 0) TestChannel();

  // Mirror the room's roster into the UI model.
  if (room::GetRole() != room::Role::None)
    for (int i = 0; i < room::kSlots; ++i) {
      const room::Member& m = room::Slot(i);
      g_room[i].present = m.present;
      g_room[i].name = m.name;
      g_room[i].steamId = m.id;
      g_room[i].ready = m.ready;
      g_room[i].status = m.status;
    }
  PresenceTick();

  const uintptr_t view = CurrentView();
  std::string campaign = view ? CampaignName(view) : std::string();
  g_clientMirror = view && room::GetRole() == room::Role::Client && campaign == mirror::kMirrorName;
  if (room::GetRole() == room::Role::Client) {  // tell the host what we are doing (deduplicated)
    if (g_lastGame) room::SetMyStatus("IN BATTLE");
    else if (g_clientMirror && g_reopenMirror == 0) room::SetMyStatus("PLANNING");
  }

  if (g_reopenMirror == 1) {  // outside the network callback, on a clean tick
    const uint64_t now = GetTickCount64();
    if (!g_firstTickMs || now < g_firstTickMs + 15000) return;  // started by "Join Game": let the menu load
    if (g_lastGame) return;                                     // in a battle: wait for it to end
    log::Write("net: going to the main menu to open the host's campaign");
    g_reopenMirror = 2;
    g_reopenTick = GetTickCount64();
    Navigate("page_main", g_reopenMode);  // 5 = how the game opens its main page (clears the stack); 0x2000 = unique ok
    return;
  }
  if (g_reopenMirror == 2) {
    // The page closes at once, but the campaign's mp core shuts down a little later.
    static uint64_t gone = 0;
    const uint64_t now = GetTickCount64();
    if (g_page.load()) {
      gone = 0;
      if (now < g_reopenTick + 20000) return;
      // Never open on top of a live campaign ("Core already initialized" is fatal).
      log::Write("net: the old mirror page is still alive after 20 s; not reopening");
      CoopFeed("Go to the main menu to load the host's new campaign");
      g_reopenMirror = 0;
      return;
    }
    if (!gone) gone = now;
    if (now < gone + 3000) return;
    gone = 0;
    g_reopenMirror = 0;
    if (!OpenMirrorCampaign()) {
      CoopFeed("Choose LOAD CONQUEST > \"goh_coop mirror\"");
      OpenConquestMp();  // fallback: lands on Continue / Create / Load
    }
    return;
  }
  if (g_clientMirror) {
    if (view != g_mirrorView) {  // a freshly loaded mirror: replay everything for this base
      g_mirrorView = view;
      g_appliedNext = 0;
      HideHostOnlyButtons(g_page.load());
      CoopFeed("Joined " + Upper(room::Slot(0).name) + "'s Conquest MP room");
    }
    // The game shows START again after a map pick (view event 0x12): keep it host-only.
    if ((g_logicTicks.load() % 10) == 0)
      if (uintptr_t start = ReadOr<uintptr_t>(g_page.load() + 0x498, 0); start && g.setVisible && (ReadOr<uint32_t>(start + 0x48, 0) & 2))
        g.setVisible(start, false);
    ApplyPendingOnMirror(view);
    return;
  }

  // Host: someone who joins the room while the battle lobby is up gets their invite too.
  if (g_battleLobby && room::GetRole() == room::Role::Host && (g_logicTicks.load() % 120) == 0) InviteRoomToBattle();

  // Host side.
  if (room::GetRole() == room::Role::Host && !g_conquestMp) {
    room::HostClose();
    g_hostView = 0;
    return;
  }
  // A brand-new campaign has no .sav yet (the game only writes one at the first battle, and its
  // Save button stays greyed), so the host saves it once through the game's own Save path.
  static uint64_t hostRetryUntil = 0;  // after that save: keep looking for the file a few seconds
  const bool retry = hostRetryUntil && view == g_hostView &&
                     room::GetRole() == room::Role::None && (g_logicTicks.load() % 30) == 0;
  if (g_conquestMp && view && (view != g_hostView || retry) && room::GetRole() != room::Role::Client) {
    const bool first = view != g_hostView;
    g_hostView = view;
    if (campaign == mirror::kMirrorName) {
      log::Writef("net: not hosting (campaign '%s')", campaign.c_str());
      return;
    }
    std::string bytes;
    bool have = !campaign.empty() && mirror::ReadAll(CampaignDir() / (LowerAscii(campaign) + ".sav"), bytes);
    if (!have && first && g.saveCampaign) {
      log::Write("net: campaign has no save file yet: saving it so friends can join");
      g.saveCampaign(view);
      hostRetryUntil = GetTickCount64() + 10000;
      const std::string name = CampaignName(view);
      have = !name.empty() && mirror::ReadAll(CampaignDir() / (LowerAscii(name) + ".sav"), bytes);
      log::Writef("net: saved campaign '%s': %s", name.c_str(), have ? "file found" : "file not there yet");
      if (have) campaign = name;
    }
    if (!have) {
      if (hostRetryUntil && GetTickCount64() < hostRetryUntil) return;  // still waiting for the file
      hostRetryUntil = 0;
      log::Writef("net: not hosting (campaign '%s', no save file)", campaign.c_str());
      CoopFeed("Save this campaign once so friends can join");
      return;
    }
    hostRetryUntil = 0;
    g_battleLobby = 0;  // back on the prep screen: that battle is over
    room::HostOpen(campaign, std::move(bytes));
  }
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
uintptr_t __fastcall HkPageDtor(uintptr_t self, uint32_t flags) {
  ++g_pageDtors;
  uintptr_t expected = self;
  if (g_page.compare_exchange_strong(expected, 0)) log::Writef("game: prep page %p destroyed", (void*)self);
  return g_origPageDtor(self, flags);
}

void __fastcall HkPageShow(uintptr_t self) {
  g_origPageShow(self);
  ++g_pageShows;
  g_page = self;
  log::Writef("game: prep page shown %p (view %p %s, inspector %p %s)", (void*)self,
              (void*)ReadOr<uintptr_t>(self + off::kPageView, 0),
              mem::ClassNameOf(ReadOr<uintptr_t>(self + off::kPageView, 0)).c_str(),
              (void*)ReadOr<uintptr_t>(self + off::kPageInspector, 0),
              mem::ClassNameOf(ReadOr<uintptr_t>(self + off::kPageInspector, 0)).c_str());
}

void __fastcall HkPageHide(uintptr_t self) {
  ++g_pageHides;
  log::Writef("game: prep page hidden %p", (void*)self);
  g_origPageHide(self);
}

// Once per frame on the game's logic thread (right after SteamAPI_RunCallbacks).
void __fastcall HkLogicTick() {
  g_origTick();
  const uint64_t n = ++g_logicTicks;
  if (n == 1) {
    g_logicThread = GetCurrentThreadId();
    g_firstTickMs = GetTickCount64();
    log::Writef("game: logic tick running on thread %lu", GetCurrentThreadId());
    ResolveSteamIdentity();
  }

  if (g.currentGameGlobal) {
    uintptr_t game = ReadOr<uintptr_t>(g.currentGameGlobal, 0);
    if (game != g_lastGame) {
      if (game) {
        log::Writef("game: battle started, game %p (%s)", (void*)game, mem::ClassNameOf(game).c_str());
      } else {
        log::Writef("game: battle ended (game %p cleared)", (void*)g_lastGame);
      }
      g_lastGame = game;
    }
    BattleAutoSpawnTick(game, n);
    // Players are filled in a little after the game object appears: probe once, ~5 s into the battle.
    static uint64_t probeAt = 0;
    static uintptr_t probedGame = 0;
    if (!game) probeAt = 0;
    if (game && game != probedGame) {
      if (!probeAt) probeAt = n + 300;
      if (n >= probeAt) {
        ProbePlayers(game);
        probedGame = game;
        probeAt = 0;
      }
    }
  }

  std::vector<std::function<void()>> work;
  {
    std::lock_guard lock(g_queueMutex);
    work.swap(g_queue);
  }
  for (auto& fn : work) fn();
  CoopUiTick();
  ConquestMpTick();
  NetTick();

  if (g_wantSnapshot.load() && (n % 6) == 0) {
    Snapshot s = TakeSnapshot();
    std::lock_guard lock(g_snapMutex);
    g_snap = std::move(s);
  }
}

// ---------------------------------------------------------------------------------------------
// Resolution
// ---------------------------------------------------------------------------------------------
template <typename T>
bool Hook(uintptr_t target, T* detour, T*& original, const char* what) {
  if (!target) {
    log::Writef("game: hook %s skipped (target missing)", what);
    return false;
  }
  MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(target), reinterpret_cast<void*>(detour),
                               reinterpret_cast<void**>(&original));
  if (st == MH_OK) st = MH_EnableHook(reinterpret_cast<void*>(target));
  log::Writef("game: hook %s at %p: %s", what, (void*)target, MH_StatusToString(st));
  return st == MH_OK;
}

uintptr_t Rva(uintptr_t a) { return a ? a - mem::Exe().base : 0; }

bool Resolve() {
  bool ok = true;
  auto report = [&](const char* name, uintptr_t a, bool required = true) {
    log::Writef("game: %-30s %s (rva 0x%llx)", name, a ? "found" : "MISSING", (unsigned long long)Rva(a));
    if (!a && required) ok = false;
  };

  // S1: FUN_140103130 (Σ staged CP): CALL OptionsGetter (+12); MOV RCX,RAX; CALL StageCount.
  uintptr_t optionsGetter = 0, squadsGetter = 0;
  if (uintptr_t h = mem::FindUnique(
          "88 54 24 10 53 48 83 ec 20 48 8b d9 e8 ?? ?? ?? ?? 48 8b c8 e8 ?? ?? ?? ?? 4c 8b 43 20 44 8b c8"))
    optionsGetter = mem::RelTarget(h + 12);
  // S2: view refresh: OR SIL,AL; CALL SquadsGetter (+3); MOV RCX,RAX; MOV DL,1; CALL ...; LEA RCX,[RDI+0x4d0]
  if (uintptr_t h = mem::FindUnique(
          "40 0a f0 e8 ?? ?? ?? ?? 48 8b c8 b2 01 e8 ?? ?? ?? ?? 0f 28 c8 48 8d 8f d0 04 00 00"))
    squadsGetter = mem::RelTarget(h + 3);
  g.options = DecodeLazyStatic(optionsGetter);
  g.squads = DecodeLazyStatic(squadsGetter);
  report("eCampaignOptions static", g.options.object);
  report("eCampaignSquads static", g.squads.object);

  // S3: GetStageCP itself.
  g.getStageCP = reinterpret_cast<GetStageCPFn>(
      mem::FindUnique("4c 8b 89 48 06 00 00 4c 8b 81 50 06 00 00 4d 2b c1 49 c1 f8 02 41 3b d0 7f 09"));
  report("eCampaignOptions::GetStageCP", reinterpret_cast<uintptr_t>(g.getStageCP));
  // C1: IsStageResearched(research, n): formats "reinforcement_stage_%1%" (LEA at +0xf) and checks its state.
  if (uintptr_t h = mem::FindUnique(
          "89 54 24 10 53 48 81 ec 80 00 00 00 48 8b d9 48 8d 15 ?? ?? ?? ?? 48 8d 4c 24 20 e8 ?? ?? ?? ?? 48 8d 94 24 98 00 00 00")) {
    char fmt[24] = {};
    if (mem::SafeCopy(fmt, reinterpret_cast<void*>(mem::RelTarget(h + 0xf, 3, 7)), sizeof(fmt) - 1) &&
        std::strcmp(fmt, "reinforcement_stage_%1%") == 0)
      g.stageResearched = h;
  }
  report("IsStageResearched", g.stageResearched, false);
  // UI4: eAvatarView load: ADD RCX,0x1a0 (steam id); MOV EDX,[RBX+0x1a8] (size); CALL avatarTex;
  //      LEA RCX,[RBX+0x148]; MOV R8,RAX; XOR EDX,EDX; MOV RDI,RAX; CALL setPicture.
  if (uintptr_t h = mem::FindUnique("48 89 5c 24 10 57 48 83 ec 20 48 8b d9 48 81 c1 a0 01 00 00 8b 93 a8 01 00 00 e8 ?? ?? ?? ?? "
                                    "48 8d 8b 48 01 00 00 4c 8b c0 33 d2 48 8b f8 e8")) {
    g.avatarTex = reinterpret_cast<Resolved::AvatarTexFn>(mem::RelTarget(h + 26));
    g.setPicture = reinterpret_cast<Resolved::SetPictureFn>(mem::RelTarget(h + 46));
  }
  report("Steam avatar texture", reinterpret_cast<uintptr_t>(g.avatarTex), false);
  // D1..D5: the Conquest page's confirm dialog (FUN_1401859e0) and its callback (FUN_140187310).
  if (uintptr_t h = mem::FindUnique("48 8b c8 e8 ?? ?? ?? ?? 48 8b f8 eb 03 48 8b fe 48 8b cf e8 ?? ?? ?? ?? 48 8d 0d ?? ?? ?? ?? "
                                    "e8 ?? ?? ?? ?? 48 8b c8 e8 ?? ?? ?? ?? 48 8b d0 48 8d 4c 24 60 e8 ?? ?? ?? ?? 48 8d 54 24 60 48 8b cf e8")) {
    g.dlgCtor = reinterpret_cast<Resolved::DlgCtorFn>(mem::RelTarget(h + 3));
    g.dlgInit = reinterpret_cast<Resolved::DlgVoidFn>(mem::RelTarget(h + 19));
    g.dlgTitle = reinterpret_cast<Resolved::DlgStrFn>(mem::RelTarget(h + 65));
    // Same function: CALL setCallback at +0xea, CALL show at +0x123, and at -0x5f the LEA of the
    // callback's std::function vtable, whose _Do_call (slot 2) posts cmPageClose with a CALL at +0x81.
    auto call = [](uintptr_t at) { return ReadOr<uint8_t>(at, 0) == 0xe8 ? mem::RelTarget(at) : 0; };
    g.dlgCallback = reinterpret_cast<Resolved::DlgCallbackFn>(call(h + 0xea));
    g.dlgShow = reinterpret_cast<Resolved::DlgShowFn>(call(h + 0x123));
    if ((ReadOr<uint32_t>(h - 0x5f, 0) & 0xffffff) == 0x058d48) {  // LEA RAX,[rip+x]
      uintptr_t vt = mem::RelTarget(h - 0x5f, 3, 7);
      uintptr_t doCall = ReadOr<uintptr_t>(vt + 0x10, 0);
      if (doCall) g.postEvent = reinterpret_cast<Resolved::PostEventFn>(call(doCall + 0x81));
      if (doCall && (ReadOr<uint32_t>(doCall + 0x5a, 0) & 0xffffff) == 0x058d48)  // LEA RAX,[cmPageClose vtable]
        g.pageCloseVtable = mem::RelTarget(doCall + 0x5a, 3, 7);
    }
  }
  if (uintptr_t h = mem::FindUnique("ba 0c 00 00 00 48 8b cf e8 ?? ?? ?? ?? 48 8d 55 a0 48 8b cf e8 ?? ?? ?? ?? ba 0e 00 00 00")) {
    g.dlgButtons = reinterpret_cast<Resolved::DlgIntFn>(mem::RelTarget(h + 8));
    g.dlgText = reinterpret_cast<Resolved::DlgStrFn>(mem::RelTarget(h + 20));
  }
  if (!g.pageCloseVtable) g.pageCloseVtable = mem::FindVtable(".?AVcmPageClose@Dialog@Events@@");
  log::Writef("game: confirm pieces ctor %p init %p title %p buttons %p text %p cb %p show %p post %p closeVt %p",
              (void*)g.dlgCtor, (void*)g.dlgInit, (void*)g.dlgTitle, (void*)g.dlgButtons, (void*)g.dlgText,
              (void*)g.dlgCallback, (void*)g.dlgShow, (void*)g.postEvent, (void*)g.pageCloseVtable);
  report("confirm dialog", (g.dlgCtor && g.dlgInit && g.dlgTitle && g.dlgButtons && g.dlgText && g.dlgCallback && g.dlgShow &&
                            g.postEvent && g.pageCloseVtable) ? reinterpret_cast<uintptr_t>(g.dlgCtor) : 0, false);

  // S4: SpawnStageAndTransfer wrapper; its first CALL is GetCurrentGame ("MOV RAX,[rip+X]; RET"), setter at +0x10.
  g.spawnStageWrapper = mem::FindUnique(
      "48 89 5c 24 08 57 48 83 ec 30 48 8b da 8b f9 e8 ?? ?? ?? ?? 48 8b c8 c7 44 24 20 00 00 00 00 4c 8d 0d");
  report("SpawnStageAndTransfer wrapper", g.spawnStageWrapper, false);
  if (g.spawnStageWrapper) {
    uintptr_t getter = mem::RelTarget(g.spawnStageWrapper + 15);
    uint8_t b[3] = {};
    if (mem::SafeCopy(b, (void*)getter, 3) && b[0] == 0x48 && b[1] == 0x8b && b[2] == 0x05)
      g.currentGameGlobal = mem::RelTarget(getter, 3, 7);
    uint8_t s[3] = {};
    if (mem::SafeCopy(s, (void*)(getter + 0x10), 3) && s[0] == 0x48 && s[1] == 0x89 && s[2] == 0x0d &&
        mem::RelTarget(getter + 0x10, 3, 7) == g.currentGameGlobal)
      g.setCurrentGame = getter + 0x10;
  }
  report("current game global", g.currentGameGlobal);
  report("SetCurrentGame", g.setCurrentGame, false);

  // S5: logic-thread per-frame function (SUB RSP,68; CALL [SteamAPI_RunCallbacks]; ...; MOV [RSP+28],0x7e6).
  g.logicTick = mem::FindUnique("48 83 ec 68 ff 15 ?? ?? ?? ?? 0f 57 c0 c7 44 24 28 e6 07 00 00");
  report("logic tick (Steam callbacks)", g.logicTick);

  // S6: in-battle spawn button handler: LEA RAX,[channel] (+4); ... LEA RAX,[eOperation vtbl] (+0x13);
  //     MOV word [op+8],0xb; ...; CALL eOperation::Init (+0x2f).
  if (uintptr_t h = mem::FindUnique(
          "0f b6 5b 20 48 8d 05 ?? ?? ?? ?? 48 89 45 97 48 8d 4d 87 48 8d 05 ?? ?? ?? ?? 66 c7 45 8f 0b 00")) {
    g.opChannel = mem::RelTarget(h + 4, 3, 7);
    g.opVtable = mem::RelTarget(h + 0x13, 3, 7);
    if (ReadOr<uint8_t>(h + 0x2f, 0) == 0xe8) g.opInit = reinterpret_cast<OpInitFn>(mem::RelTarget(h + 0x2f));
  }
  report("command channel", g.opChannel, false);
  report("eOperation vtbl", g.opVtable, false);
  report("eOperation::Init", reinterpret_cast<uintptr_t>(g.opInit), false);
  const uintptr_t rttiOp = mem::FindVtable(".?AVeOperation@Interface@@");
  if (rttiOp != g.opVtable) {
    log::Writef("game: eOperation vtbl mismatch (sig %p, RTTI %p): spawn action disabled", (void*)g.opVtable,
                (void*)rttiOp);
    g.opVtable = 0;
  }

  // S7: view StageSquad(view, &id, stage): prologue + CALL CanStage; TEST AL,AL; JNZ; CALL SquadsGetter.
  g.viewStage = reinterpret_cast<ViewStageFn>(mem::FindUnique(
      "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b f2 48 8b d9 48 8b ce 41 8b d0 41 8b f8 e8 ?? ?? ?? ?? 84 c0 "
      "75 ?? e8"));
  report("View::StageSquad", reinterpret_cast<uintptr_t>(g.viewStage), false);
  // SV1: save the open campaign (the prep page's Save/YES path): save info at view+0x1d8, then reset the dirty hash.
  g.saveCampaign = reinterpret_cast<decltype(g.saveCampaign)>(mem::FindUnique(
      "48 89 5c 24 08 57 48 83 ec 50 48 8b f9 e8 ?? ?? ?? ?? e8 ?? ?? ?? ?? 48 8b c8 4c 8d 87 d8 01 00 00 45 33 c9 48 8d 54 24 20 e8"));
  report("View::SaveCampaign", reinterpret_cast<uintptr_t>(g.saveCampaign), false);

  // UI1: GUI2 subscribe(widget, listener, eventType, code) prologue (FUN_140aa4240 in 1.0.6.7).
  g.subscribe = reinterpret_cast<SubscribeFn>(mem::FindUnique(
      "48 89 5c 24 10 44 89 4c 24 20 44 89 44 24 18 55 56 57 41 56 41 57 48 8d 6c 24 c9 48 81 ec c0 00 00 00 4c 8b 91 "
      "c8 00 00 00 48 8b fa 4c 8b f9"));
  report("GUI2 subscribe", reinterpret_cast<uintptr_t>(g.subscribe), false);
  // UI3: fire-event, from the tab panel's remove-tab: CALL [RAX+0x268]; MOV EDX,0xa; MOV RCX,RBX; CALL fire.
  if (uintptr_t h = mem::FindUnique("ff 90 68 02 00 00 ba 0a 00 00 00 48 8b cb e8 ?? ?? ?? ?? 48 8b cb e8"))
    g.fireEvent = reinterpret_cast<Resolved::FireEventFn>(mem::RelTarget(h + 14));
  report("GUI2 fire event", reinterpret_cast<uintptr_t>(g.fireEvent), false);
  // UI2: view event handler: ... MOV EAX,[RDX+8]; MOV RDI,RCX; ADD EAX,-7; CMP EAX,0xa; JA (FUN_14010b1d0 in 1.0.6.7).
  g.viewEvent = mem::FindUnique(
      "48 89 5c 24 18 48 89 7c 24 20 55 48 8d 6c 24 a9 48 81 ec d0 00 00 00 8b 42 08 48 8b f9 83 c0 f9 83 f8 0a 0f 87");
  report("view event handler", g.viewEvent, false);
  // A1..A6: prep-screen actions (stage 5 intents). 1.0.6.7 VAs in RE_NOTES section 10.
  g.buyAndStage = mem::FindUnique(
      "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 50 48 8b ea 48 8b d9 48 8d 91 e0 03 00 00 41 8b f0 48 8b cd e8");
  g.sell = mem::FindUnique(
      "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 40 48 8b d9 48 8b f2 48 8d 4c 24 30 e8 ?? ?? ?? ?? 48 8b d0 48 8d 8b e0 03 00 00 e8");
  g.resupplyOne = mem::FindUnique(
      "48 89 5c 24 08 48 89 74 24 10 48 89 7c 24 18 4c 89 74 24 20 55 48 8b ec 48 81 ec 80 00 00 00 48 8b f2 4c 8b f1 e8 ?? ?? ?? ?? "
      "48 8b c8 49 8b d6 e8 ?? ?? ?? ?? 48 8b f8 80 78 2c 00");
  g.resupplyAll = mem::FindUnique(
      "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8b e9 40 b7 01 e8 ?? ?? ?? ?? 48 8b c8 e8 ?? ?? ?? ?? 48 8b 70 08 48 8b 18");
  g.unstageAll = mem::FindUnique(
      "4c 8b 41 20 48 8b 41 18 49 3b c0 74 16 33 c9 90 39 50 68 75 03 89 48 68 48 05 08 01 00 00");
  g.researchNode = mem::FindUnique(
      "48 89 5c 24 10 57 48 83 ec 20 48 8b f9 48 8b da 48 8b ca e8 ?? ?? ?? ?? 84 c0 74 63 48 8b 93 e0 02 00 00 4c 8d 43 58");
  report("View::BuyAndStage", g.buyAndStage, false);
  report("View::SellSquad", g.sell, false);
  report("ResupplySquad", g.resupplyOne, false);
  report("ResupplyAll", g.resupplyAll, false);
  report("Squads::UnstageAll", g.unstageAll, false);
  report("ResearchView::Research(node)", g.researchNode, false);
  g.setNextMap = mem::FindUnique(
      "48 89 5c 24 08 57 48 83 ec 40 48 8b d9 4c 8d 42 58 48 81 c1 00 04 00 00 48 8b fa 49 3b c8");
  report("View::SetNextMap (Operation Map)", g.setNextMap, false);
  // D1: unit definition by name, as the CampaignSquads loader does: key(name) -> lookup -> ~key.
  if (uintptr_t c = mem::FindUnique("48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 33 ed 48 8d 41 08 48 89 29 0f 57 c0 "
                                    "40 88 69 28 48 8b fa 48 89 41 30 48 8b d9 48 89 41 38 ba 1f 00 00 00")) {
    uint8_t d[5] = {};
    if (mem::SafeCopy(d, (void*)(c + 0xe0), 5) && d[0] == 0x48 && d[1] == 0x83 && d[2] == 0xc1 && d[3] == 0x38 && d[4] == 0xe9) {
      g.defKeyCtor = reinterpret_cast<DefKeyCtorFn>(c);
      g.defKeyDtor = reinterpret_cast<DefKeyDtorFn>(c + 0xe0);
    }
  }
  g.defLookup = reinterpret_cast<DefLookupFn>(
      mem::FindUnique("48 83 ec 68 48 83 79 58 0f 48 8d 51 40 76 03 48 8b 12 4c 8b 41 50 0f 57 c0 48 8d 4c 24 40 48 89 5c 24 60"));
  report("unit def key ctor/dtor", reinterpret_cast<uintptr_t>(g.defKeyCtor), false);
  report("unit def lookup by name", reinterpret_cast<uintptr_t>(g.defLookup), false);
  if (g.researchNode) {
    auto call = [](uintptr_t at) -> uintptr_t { return ReadOr<uint8_t>(at, 0) == 0xe8 ? mem::RelTarget(at) : 0; };
    uintptr_t research = call(g.researchNode + 0x33);
    g.researchGetter = reinterpret_cast<ResearchGetterFn>(call(g.researchNode + 0x3c));
    g.markResearched = reinterpret_cast<MarkResearchedFn>(call(g.researchNode + 0x48));
    if (research) {
      g.costCheck = reinterpret_cast<CostCheckFn>(call(research + 0x28));
      g.walletSub = reinterpret_cast<WalletSubFn>(call(research + 0x3b));
      g.addResearch = reinterpret_cast<AddResearchFn>(call(research + 0x4a));
    }
  }
  report("research replay pieces", (g.costCheck && g.walletSub && g.addResearch && g.researchGetter && g.markResearched) ? 1 : 0, false);
  // M1..M6: Conquest MP mode entry (RE_NOTES section 11).
  g.setVisible = reinterpret_cast<SetVisibleFn>(mem::FindUnique(
      "48 89 5c 24 08 57 48 83 ec 20 48 8b d9 0f b6 fa 8b 49 48 8b c1 d1 e8 83 e0 01 3b c7 74 14 83 e1 fd"));
  g.mpBind = mem::FindUnique(
      "48 89 5c 24 18 55 56 57 48 8b ec 48 83 ec 50 48 8b d9 e8 ?? ?? ?? ?? 33 f6 b9 20 00 00 00 48 89 75 e8 e8");
  g.mpEvent = mem::FindUnique(
      "48 89 5c 24 20 55 48 8b ec 48 81 ec 80 00 00 00 33 db 89 5d 18 44 8b 42 08 41 83 e8 15 0f 84");
  g.navigate = reinterpret_cast<NavigateFn>(mem::FindUnique(
      "40 53 48 83 ec 60 48 8d 05 ?? ?? ?? ?? 48 89 54 24 28 48 89 44 24 20 48 8d 54 24 20 48 8d 44 24 20 49 8b d9"));
  g.menuPush = reinterpret_cast<MenuPushFn>(mem::FindUnique(
      "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8d 99 f8 00 00 00 48 8b f2 48 8b 43 08 48 8b e9 48 39 03 74 11"));
  // Page manager getter: the CALL right before the first CALL navigate inside the MULTIPLAYER handler.
  if (g.mpEvent && g.navigate) {
    uintptr_t lastCall = 0;
    for (uintptr_t p = g.mpEvent; p < g.mpEvent + 0x200; ++p) {
      if (ReadOr<uint8_t>(p, 0) != 0xe8) continue;
      uintptr_t t = mem::RelTarget(p);
      if (t == reinterpret_cast<uintptr_t>(g.navigate)) {
        if (lastCall) g.pageManager = reinterpret_cast<PageManagerFn>(lastCall);
        break;
      }
      if (mem::Exe().text.Contains(t)) lastCall = t;
    }
  }
  // Conquest menu: the single-player menu lambda that does new(0x68), LEA rcx,[eMenuDynamicCampaign vtbl] (+0x52), push (+0x77).
  g.menuConquestVtable = mem::FindVtable(".?AVeMenuDynamicCampaign@GUI2@@");
  {
    uintptr_t hits[32] = {};
    size_t n = mem::FindPattern("48 89 5c 24 10 57 48 83 ec 20 48 8b 59 08 48 8b f9 b9 68 00 00 00 e8", hits, 32);
    for (size_t i = 0; i < n && g.menuConquestVtable; ++i) {
      uintptr_t h = hits[i];
      if (ReadOr<uint8_t>(h + 0x52, 0) != 0x48 || mem::RelTarget(h + 0x52, 3, 7) != g.menuConquestVtable) continue;
      g.gameNew = reinterpret_cast<GameNewFn>(mem::RelTarget(h + 0x16));
      if (ReadOr<uint8_t>(h + 0x77, 0) == 0xe8 && mem::RelTarget(h + 0x77) != reinterpret_cast<uintptr_t>(g.menuPush)) {
        log::Write("game: Conquest menu push mismatch, mode entry disabled");
        g.menuPush = nullptr;
      }
      break;
    }
  }
  g.spPageVtable = mem::FindVtable(".?AVeGUI_PageSingleplayer@GUI2@@");
  // L1: localization. Text getter = X in "CALL locEntry; MOV RCX,RAX; CALL X" (majority over call sites).
  g.locEntry = reinterpret_cast<LocEntryFn>(mem::FindUnique(
      "40 53 48 81 ec a0 00 00 00 33 c0 0f 57 c0 0f 11 44 24 20 48 89 44 24 30 48 8b d9 48 89 44 24 38 49 c7 c0 ff ff ff ff 49 ff c0 42 38 04 01 75 f7"));
  if (g.locEntry) {
    const auto& t = mem::Exe().text;
    const uintptr_t target = reinterpret_cast<uintptr_t>(g.locEntry);
    uintptr_t cand = 0;
    int agree = 0, disagree = 0;
    for (uintptr_t p = t.begin; p + 13 < t.end && agree < 8; ++p) {
      const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
      if (b[0] != 0xe8 || b[5] != 0x48 || b[6] != 0x8b || b[7] != 0xc8 || b[8] != 0xe8) continue;
      if (mem::RelTarget(p) != target) continue;
      uintptr_t x = mem::RelTarget(p + 8);
      if (!cand) cand = x;
      (x == cand) ? ++agree : ++disagree;
    }
    if (agree >= 3 && disagree == 0) g.locText = reinterpret_cast<LocTextFn>(cand);
    log::Writef("game: localization text getter %p (%d sites agree, %d disagree)", (void*)cand, agree, disagree);
  }
  report("localization", g.locText ? reinterpret_cast<uintptr_t>(g.locEntry) : 0, false);
  // C1..C4: open a campaign by name. The manager getter = the CALL right before CALL lookup (majority).
  g.openCampaign = reinterpret_cast<OpenCampaignFn>(mem::FindUnique(
      "48 89 5c 24 08 48 89 74 24 18 48 89 7c 24 20 55 41 56 41 57 48 8d 6c 24 b9 48 81 ec a0 00 00 00 4c 8b f1 33 db b9 f8 04 00 00"));
  g.campaignRescan = reinterpret_cast<CampaignRescanFn>(mem::FindUnique(
      "40 55 53 57 41 54 41 56 48 8d ac 24 b0 fe ff ff 48 81 ec 50 02 00 00 48 8b 59 08 4c 8b f1 48 8b 79 10 48 3b df 74 23"));
  g.campaignLookup = reinterpret_cast<CampaignLookupFn>(mem::FindUnique(
      "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 40 48 8b 59 08 48 8b f2 48 8b 69 10 48 3b dd 0f 84"));
  if (g.campaignLookup) {
    const auto& t = mem::Exe().text;
    const uintptr_t target = reinterpret_cast<uintptr_t>(g.campaignLookup);
    uintptr_t cand = 0;
    int agree = 0, disagree = 0;
    for (uintptr_t p = t.begin + 24; p + 5 < t.end; ++p) {
      const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
      if (b[0] != 0xe8 || mem::RelTarget(p) != target) continue;
      for (uintptr_t q = p - 5; q > p - 24; --q)  // the closest preceding CALL
        if (*reinterpret_cast<const uint8_t*>(q) == 0xe8 && mem::Exe().text.Contains(mem::RelTarget(q))) {
          uintptr_t x = mem::RelTarget(q);
          if (!cand) cand = x;
          (x == cand) ? ++agree : ++disagree;
          break;
        }
    }
    // Few call sites exist, so also require the lazy-singleton getter shape: SUB RSP,28; MOV ECX,[tls_index].
    uint8_t pro[6] = {};
    const bool shape = cand && mem::SafeCopy(pro, (void*)cand, 6) && pro[0] == 0x48 && pro[1] == 0x83 && pro[2] == 0xec &&
                       pro[3] == 0x28 && pro[4] == 0x8b && pro[5] == 0x0d;
    if (agree >= 1 && disagree == 0 && shape) g.campaignMgr = reinterpret_cast<CampaignMgrFn>(cand);
    log::Writef("game: campaign manager getter %p (%d agree, %d disagree)", (void*)cand, agree, disagree);
  }
  report("open campaign by name", (g.openCampaign && g.campaignMgr && g.campaignRescan) ? reinterpret_cast<uintptr_t>(g.openCampaign) : 0, false);
  report("SetVisible", reinterpret_cast<uintptr_t>(g.setVisible), false);
  report("MULTIPLAYER page bind / handler", (g.mpBind && g.mpEvent) ? g.mpBind : 0, false);
  report("navigate / page manager", (g.navigate && g.pageManager) ? reinterpret_cast<uintptr_t>(g.pageManager) : 0, false);
  report("Conquest menu new / push / vtbl", (g.gameNew && g.menuPush && g.menuConquestVtable) ? g.menuConquestVtable : 0, false);
  report("eGUI_PageSingleplayer vtbl", g.spPageVtable, false);

  g.pageVtable = mem::FindVtable(".?AVeGUI_PageDynamicCampaign@GUI2@@");
  report("eGUI_PageDynamicCampaign vtbl", g.pageVtable);
  g.viewVtable = mem::FindVtable(".?AVeGUI_DynamicCampaignView@GUI2@@");
  report("eGUI_DynamicCampaignView vtbl", g.viewVtable);
  g.inspectorVtable = mem::FindVtable(".?AVeGUI_MultiplayerLibrary@GUI2@@");
  report("eGUI_MultiplayerLibrary vtbl", g.inspectorVtable, false);
  return ok;
}

// Panel inputs
int g_inSquadId = 0, g_inStage = 1, g_inSpawnStage = 1, g_inSpawnPlayer = -1;

}  // namespace

bool Install() {
  const bool resolved = Resolve();
  if (g.pageVtable) {
    uintptr_t* vt = reinterpret_cast<uintptr_t*>(g.pageVtable);
    Hook(vt[0], &HkPageDtor, g_origPageDtor, "page vt[0] (destructor)");
    Hook(vt[11], &HkPageShow, g_origPageShow, "page vt[11] (show)");
    Hook(vt[13], &HkPageHide, g_origPageHide, "page vt[13] (hide)");
  }
  Hook(g.logicTick, &HkLogicTick, g_origTick, "logic tick");
  if (g.subscribe) Hook(g.viewEvent, &HkViewEvent, g_origViewEvent, "view event handler");
  Hook(reinterpret_cast<uintptr_t>(g.viewStage), &HkViewStage, g_origViewStage, "View::StageSquad");
  Hook(g.buyAndStage, &HkBuyAndStage, g_origBuyAndStage, "View::BuyAndStage");
  Hook(g.sell, &HkSell, g_origSell, "View::SellSquad");
  Hook(g.resupplyOne, &HkResupplyOne, g_origResupplyOne, "ResupplySquad");
  Hook(g.resupplyAll, &HkResupplyAll, g_origResupplyAll, "ResupplyAll");
  Hook(g.unstageAll, &HkUnstageAll, g_origUnstageAll, "Squads::UnstageAll");
  Hook(g.researchNode, &HkResearchNode, g_origResearchNode, "ResearchView::Research(node)");
  Hook(g.setNextMap, &HkSetNextMap, g_origSetNextMap, "View::SetNextMap (Operation Map)");
  if (uintptr_t treeVt = mem::FindVtable(".?AVeGUI_CampaignResearchTree@GUI2@@")) {
    Hook(reinterpret_cast<uintptr_t*>(treeVt)[19], &HkTreeInit, g_origTreeInit, "research tree vt[19] (build icons)");
    Hook(reinterpret_cast<uintptr_t*>(treeVt)[0], &HkTreeDtor, g_origTreeDtor, "research tree vt[0] (destructor)");
  }
  if (g.getStageCP && g.stageResearched) {
    Hook(reinterpret_cast<uintptr_t>(g.getStageCP), &HkGetStageCP, g_origGetStageCP, "eCampaignOptions::GetStageCP");
    Hook(g.stageResearched, &HkStageResearched, g_origStageResearched, "IsStageResearched");
  }
  if (g.subscribe && g.navigate && g.pageManager && g.menuPush && g.gameNew && g.spPageVtable) {
    Hook(g.mpBind, &HkMpBind, g_origMpBind, "MULTIPLAYER page bind (vt[20])");
    Hook(g.mpEvent, &HkMpEvent, g_origMpEvent, "MULTIPLAYER menu handler");
    Hook(reinterpret_cast<uintptr_t*>(g.spPageVtable)[11], &HkSpShow, g_origSpShow, "single-player page vt[11] (show)");
  }
  g_installed = true;
  log::Writef("game: probe %s", resolved ? "ready" : "running with missing pieces (see MISSING above)");
  return resolved;
}

void Tick() {}  // everything moved to the logic-thread hook

void DrawProbePanel() {
  if (!ImGui::CollapsingHeader("Game state (stage 4 probe)", ImGuiTreeNodeFlags_DefaultOpen)) {
    g_wantSnapshot = false;
    return;
  }
  if (!g_installed) {
    ImGui::TextUnformatted("probe not installed");
    return;
  }
  g_wantSnapshot = true;
  Snapshot s;
  {
    std::lock_guard lock(g_snapMutex);
    s = g_snap;
  }
  ImGui::Text("Logic thread %lu, ticks %llu; render thread %lu", g_logicThread.load(),
              (unsigned long long)g_logicTicks.load(), GetCurrentThreadId());
  if (!s.valid) {
    ImGui::TextUnformatted("waiting for the first logic-thread snapshot...");
    return;
  }
  const char* screen = s.game ? "battle" : s.page ? "conquest prep page" : "menu / other";
  ImGui::Text("Screen: %s   (page shows %u, hides %u, dtors %u)", screen, g_pageShows.load(), g_pageHides.load(),
              g_pageDtors.load());
  if (s.game) {
    ImGui::Text("Game %p %s", (void*)s.game, s.gameClass.c_str());
    for (const Player& p : s.players) ImGui::BulletText("player key %d id %d", p.key, p.id);
  }
  if (s.viewWalletOk)
    ImGui::Text("Wallet (view): MP %.0f  SP %.0f  AP %.0f  RP %.0f", s.viewWallet[0], s.viewWallet[1],
                s.viewWallet[2], s.viewWallet[3]);
  if (s.pageWalletOk)
    ImGui::Text("Wallet (page copy): MP %.0f  SP %.0f  AP %.0f  RP %.0f  games %d/%d won", s.pageWallet[0],
                s.pageWallet[1], s.pageWallet[2], s.pageWallet[3], s.played, s.won);

  ImGui::Text("Options %p: %d stages, GlobalMaxCP %d", (void*)s.options, s.stageCount, s.globalMaxCP);
  if (s.stageCount > 0 && ImGui::BeginTable("stages", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
    ImGui::TableSetupColumn("Stage");
    ImGui::TableSetupColumn("Cap");
    ImGui::TableSetupColumn("GetStageCP()");
    ImGui::TableSetupColumn("Used CP");
    ImGui::TableHeadersRow();
    for (int i = 0; i < static_cast<int>(s.stageCap.size()); ++i) {
      float used = 0;
      int count = 0;
      for (const Squad& q : s.squadList)
        if (q.stage == i) { used += q.cp; ++count; }
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      if (i == 0) ImGui::TextUnformatted("reserve");
      else if (i == s.stageCount + 1) ImGui::TextUnformatted("specials");
      else if (i == s.stageCount + 2) ImGui::TextUnformatted("emplacements");
      else ImGui::Text("%d", i);
      ImGui::TableNextColumn();
      if (i) ImGui::Text("%d", s.stageCap[i]);
      ImGui::TableNextColumn();
      if (i) ImGui::Text("%d", s.stageCapFn[i]);
      ImGui::TableNextColumn();
      ImGui::Text("%.0f (%d squads)", used, count);
    }
    ImGui::EndTable();
  }

  ImGui::Text("Squads %p: %zu entries%s", (void*)s.squads, s.squadList.size(), s.squadsOk ? "" : " (read failed)");
  if (!s.squadList.empty() && ImGui::TreeNode("Squad list")) {
    if (ImGui::BeginTable("squads", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0, 260))) {
      ImGui::TableSetupColumn("Id");
      ImGui::TableSetupColumn("Stage");
      ImGui::TableSetupColumn("CP");
      ImGui::TableSetupColumn("Alive");
      ImGui::TableSetupColumn("Unit");
      ImGui::TableHeadersRow();
      for (const Squad& q : s.squadList) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn(); ImGui::Text("%d", q.id);
        ImGui::TableNextColumn(); ImGui::Text("%d", q.stage);
        ImGui::TableNextColumn(); ImGui::Text("%.0f", q.cp);
        ImGui::TableNextColumn(); ImGui::Text("%d/%d", q.alive, q.members);
        ImGui::TableNextColumn(); ImGui::TextUnformatted(q.name.c_str());
      }
      ImGui::EndTable();
    }
    ImGui::TreePop();
  }
  if (ImGui::Button("Dump game state to log")) DumpToLog(s);

  ImGui::SeparatorText("Intent recorder (stage 5 spike)");
  ImGui::Text("%zu intents recorded", g_intentCount.load());
  {
    std::lock_guard lock(g_intentTextMutex);
    for (const std::string& line : g_intentText) ImGui::BulletText("%s", line.c_str());
  }
  if (s.page && !s.game) {
    if (ImGui::Button("Replay intents on this page")) RunOnLogicThread([] { ReplayIntents(); });
    ImGui::SameLine();
  }
  if (ImGui::Button("Load intents.txt")) RunOnLogicThread([] { LoadIntentsFile(); });
  ImGui::SameLine();
  if (ImGui::Button("Clear intents"))
    RunOnLogicThread([] {
      g_intents.clear();
      g_intentCount = 0;
      std::lock_guard lock(g_intentTextMutex);
      g_intentText.clear();
      log::Write("intent: cleared");
    });

  ImGui::SeparatorText("Test actions (run on the logic thread)");
  if (s.page && !s.game) {
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("squad id", &g_inSquadId);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("stage (0 = reserve)", &g_inStage);
    if (ImGui::Button("Stage squad via game")) {
      int id = g_inSquadId, st = g_inStage;
      RunOnLogicThread([id, st] { ActionStageSquad(id, st); });
    }
  } else if (s.game) {
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("stage##spawn", &g_inSpawnStage);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("player id (-1 = me)", &g_inSpawnPlayer);
    if (ImGui::Button("Spawn stage (send eOperation 0xb)")) {
      int st = g_inSpawnStage, pl = g_inSpawnPlayer;
      RunOnLogicThread([st, pl] { ActionSpawnStage(st, pl); });
    }
  } else {
    ImGui::TextDisabled("open the conquest prep page or start a battle");
  }
}

}  // namespace goh::game
