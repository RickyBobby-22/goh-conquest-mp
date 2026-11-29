#include "net/steam.h"

#include <windows.h>

#include <cstring>

#include "log.h"

namespace goh::steam {

std::function<bool(uint64_t)> onSessionRequest;
std::function<void(uint64_t, const std::string&)> onJoinRequested;
std::function<void(uint64_t)> onSessionFailed;
std::function<void(uint64_t)> onLobbyEntered;
std::function<void(uint64_t, uint64_t)> onLobbyInvite;

namespace {

constexpr int kChannel = 7;
constexpr int kSendFlags = 8 | 32;  // k_nSteamNetworkingSend_Reliable | AutoRestartBrokenSession
constexpr int kFriendFlagImmediate = 0x04;

// SteamNetworkingIdentity (136 bytes): type 16 = SteamID, cbSize 8, then the id.
#pragma pack(push, 1)
struct Identity {
  int32_t type = 16;
  int32_t cbSize = 8;
  uint64_t steamId = 0;
  uint8_t rest[120] = {};
};
#pragma pack(pop)
static_assert(sizeof(Identity) == 136, "SteamNetworkingIdentity size");

// SteamNetworkingMessage_t prefix: m_pData, m_cbSize, m_conn, m_identityPeer ...
constexpr size_t kMsgData = 0, kMsgSize = 8, kMsgPeerType = 16, kMsgPeerId = 24;

// Same declaration as Valve's CCallbackBase (steam_api_common.h). MSVC lays out the overloaded
// virtuals the same way for both of us, so steam_api64.dll can call into these objects.
class CCallbackBase {
 public:
  CCallbackBase() {
    m_nCallbackFlags = 0;
    m_iCallback = 0;
  }
  virtual void Run(void* pvParam) = 0;
  virtual void Run(void* pvParam, bool bIOFailure, uint64_t hSteamAPICall) = 0;
  int GetICallback() { return m_iCallback; }
  virtual int GetCallbackSizeBytes() = 0;

 protected:
  uint8_t m_nCallbackFlags;
  int m_iCallback;
};

template <int Id, int Size>
class Callback : public CCallbackBase {
 public:
  using Fn = void (*)(void*);
  explicit Callback(Fn fn) : fn_(fn) { m_iCallback = Id; }
  void Run(void* p) override { fn_(p); }
  void Run(void* p, bool, uint64_t) override { fn_(p); }
  int GetCallbackSizeBytes() override { return Size; }

 private:
  Fn fn_;
};

struct Api {
  HMODULE dll = nullptr;
  void* friends = nullptr;
  void* msgs = nullptr;
  void* user = nullptr;
  uint64_t (*getSteamId)(void*) = nullptr;
  void* (*steamUser)() = nullptr;
  const char* (*personaName)(void*) = nullptr;
  const char* (*friendPersona)(void*, uint64_t) = nullptr;
  bool (*setRp)(void*, const char*, const char*) = nullptr;
  void (*clearRp)(void*) = nullptr;
  const char* (*friendRp)(void*, uint64_t, const char*) = nullptr;
  int (*friendCount)(void*, int) = nullptr;
  uint64_t (*friendByIndex)(void*, int, int) = nullptr;
  void (*inviteDialog)(void*, const char*) = nullptr;
  bool (*requestUserInfo)(void*, uint64_t, bool) = nullptr;
  int (*send)(void*, const Identity*, const void*, uint32_t, int, int) = nullptr;
  int (*receive)(void*, int, void**, int) = nullptr;
  bool (*accept)(void*, const Identity*) = nullptr;
  bool (*closeSession)(void*, const Identity*) = nullptr;
  void (*release)(void*) = nullptr;
  void (*registerCb)(CCallbackBase*, int) = nullptr;
  void* mm = nullptr;
  bool (*inviteToLobby)(void*, uint64_t, uint64_t) = nullptr;
  int (*lobbyMemberCount)(void*, uint64_t) = nullptr;
  uint64_t (*lobbyMemberByIndex)(void*, uint64_t, int) = nullptr;
} a;
bool g_ready = false;

void OnSessionRequest(void* p) {  // SteamNetworkingMessagesSessionRequest_t { Identity remote; }
  auto* id = static_cast<Identity*>(p);
  if (id->type != 16) return;
  bool ok = onSessionRequest ? onSessionRequest(id->steamId) : false;
  log::Writef("net: session request from %llu -> %s", (unsigned long long)id->steamId, ok ? "accepted" : "ignored");
  if (ok && a.accept) a.accept(a.msgs, id);
}

void OnSessionFailed(void* p) {  // SteamNetworkingMessagesSessionFailed_t { SteamNetConnectionInfo_t info; }
  // info.m_identityRemote is the first member of SteamNetConnectionInfo_t.
  auto* id = static_cast<Identity*>(p);
  log::Writef("net: session with %llu failed", (unsigned long long)id->steamId);
  if (onSessionFailed && id->type == 16) onSessionFailed(id->steamId);
}

void OnJoinRequested(void* p) {  // GameRichPresenceJoinRequested_t { uint64 friend; char connect[256]; }
  uint64_t who = 0;
  std::memcpy(&who, p, 8);
  char connect[257] = {};
  std::memcpy(connect, static_cast<char*>(p) + 8, 256);
  log::Writef("net: join requested via Steam (friend %llu, connect '%s')", (unsigned long long)who, connect);
  if (onJoinRequested) onJoinRequested(who, connect);
}

void OnLobbyEnter(void* p) {  // LobbyEnter_t { uint64 lobby; uint32 perms; bool locked; uint32 response; } (1 = success)
  uint64_t lobby = 0;
  uint32_t resp = 0;
  std::memcpy(&lobby, p, 8);
  std::memcpy(&resp, static_cast<char*>(p) + 16, 4);
  log::Writef("net: entered lobby %llu (response %u)", (unsigned long long)lobby, resp);
  if (resp == 1 && onLobbyEntered) onLobbyEntered(lobby);
}

void OnLobbyInvite(void* p) {  // LobbyInvite_t { uint64 user; uint64 lobby; uint64 gameId; }
  uint64_t from = 0, lobby = 0;
  std::memcpy(&from, p, 8);
  std::memcpy(&lobby, static_cast<char*>(p) + 8, 8);
  log::Writef("net: lobby invite from %llu to %llu", (unsigned long long)from, (unsigned long long)lobby);
  if (onLobbyInvite) onLobbyInvite(from, lobby);
}

Callback<504, 24>* g_cbLobbyEnter = nullptr;
Callback<503, 24>* g_cbLobbyInvite = nullptr;
Callback<1251, 136>* g_cbSession = nullptr;
Callback<1252, 696>* g_cbFailed = nullptr;
Callback<337, 264>* g_cbJoin = nullptr;

template <typename T>
bool Get(T& fn, const char* name) {
  fn = reinterpret_cast<T>(GetProcAddress(a.dll, name));
  if (!fn) log::Writef("net: steam export missing: %s", name);
  return fn != nullptr;
}

Identity Id(uint64_t sid) {
  Identity i;
  i.steamId = sid;
  return i;
}

}  // namespace

bool Init() {
  if (g_ready) return true;
  a.dll = GetModuleHandleW(L"steam_api64.dll");
  if (!a.dll) {
    log::Write("net: steam_api64.dll not loaded");
    return false;
  }
  void* (*friendsFn)() = nullptr;
  void* (*msgsFn)() = nullptr;
  bool ok = Get(friendsFn, "SteamAPI_SteamFriends_v017") & Get(msgsFn, "SteamAPI_SteamNetworkingMessages_SteamAPI_v002") &
            Get(a.steamUser, "SteamAPI_SteamUser_v021") & Get(a.getSteamId, "SteamAPI_ISteamUser_GetSteamID") &
            Get(a.personaName, "SteamAPI_ISteamFriends_GetPersonaName") &
            Get(a.friendPersona, "SteamAPI_ISteamFriends_GetFriendPersonaName") &
            Get(a.setRp, "SteamAPI_ISteamFriends_SetRichPresence") & Get(a.clearRp, "SteamAPI_ISteamFriends_ClearRichPresence") &
            Get(a.friendRp, "SteamAPI_ISteamFriends_GetFriendRichPresence") &
            Get(a.friendCount, "SteamAPI_ISteamFriends_GetFriendCount") &
            Get(a.friendByIndex, "SteamAPI_ISteamFriends_GetFriendByIndex") &
            Get(a.inviteDialog, "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialogConnectString") &
            Get(a.requestUserInfo, "SteamAPI_ISteamFriends_RequestUserInformation") &
            Get(a.send, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser") &
            Get(a.receive, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel") &
            Get(a.accept, "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser") &
            Get(a.closeSession, "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser") &
            Get(a.release, "SteamAPI_SteamNetworkingMessage_t_Release") & Get(a.registerCb, "SteamAPI_RegisterCallback");
  if (!ok) return false;
  a.friends = friendsFn();
  a.msgs = msgsFn();
  a.user = a.steamUser();
  if (!a.friends || !a.msgs || !a.user) {
    log::Write("net: Steam interfaces unavailable");
    return false;
  }
  // Callback objects live for the whole process (never unregistered).
  g_cbSession = new Callback<1251, 136>(&OnSessionRequest);
  g_cbFailed = new Callback<1252, 696>(&OnSessionFailed);
  g_cbJoin = new Callback<337, 264>(&OnJoinRequested);
  a.registerCb(g_cbSession, 1251);
  a.registerCb(g_cbFailed, 1252);
  a.registerCb(g_cbJoin, 337);
  // Lobbies are optional (auto-invite to the battle lobby): missing exports only disable that.
  void* (*mmFn)() = nullptr;
  if (Get(mmFn, "SteamAPI_SteamMatchmaking_v009") && Get(a.inviteToLobby, "SteamAPI_ISteamMatchmaking_InviteUserToLobby") &&
      Get(a.lobbyMemberCount, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers") &&
      Get(a.lobbyMemberByIndex, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex")) {
    a.mm = mmFn();
    g_cbLobbyEnter = new Callback<504, 24>(&OnLobbyEnter);
    g_cbLobbyInvite = new Callback<503, 24>(&OnLobbyInvite);
    a.registerCb(g_cbLobbyEnter, 504);
    a.registerCb(g_cbLobbyInvite, 503);
  }
  g_ready = true;
  log::Writef("net: Steam ready (me %llu)", (unsigned long long)MySteamId());
  return true;
}

bool Ready() { return g_ready; }

uint64_t MySteamId() { return g_ready ? a.getSteamId(a.user) : 0; }
std::string MyName() {
  const char* n = g_ready ? a.personaName(a.friends) : nullptr;
  return n ? n : "";
}
std::string FriendName(uint64_t id) {
  const char* n = g_ready ? a.friendPersona(a.friends, id) : nullptr;
  return n ? n : "";
}

void SetRichPresence(const char* key, const char* value) {
  if (g_ready) a.setRp(a.friends, key, value);
}
void ClearRichPresence() {
  if (g_ready) a.clearRp(a.friends);
}
std::string FriendRichPresence(uint64_t id, const char* key) {
  const char* v = g_ready ? a.friendRp(a.friends, id, key) : nullptr;
  return v ? v : "";
}
std::vector<uint64_t> Friends() {
  std::vector<uint64_t> out;
  if (!g_ready) return out;
  int n = a.friendCount(a.friends, kFriendFlagImmediate);
  for (int i = 0; i < n && i < 2000; ++i) out.push_back(a.friendByIndex(a.friends, i, kFriendFlagImmediate));
  return out;
}
void OpenInviteDialog(const std::string& connect) {
  if (g_ready) a.inviteDialog(a.friends, connect.c_str());
}

void RequestUserInfo(uint64_t id) {
  if (g_ready && id) a.requestUserInfo(a.friends, id, false);
}

bool InviteToLobby(uint64_t lobby, uint64_t who) {
  return g_ready && a.mm && a.inviteToLobby(a.mm, lobby, who);
}
std::vector<uint64_t> LobbyMembers(uint64_t lobby) {
  std::vector<uint64_t> out;
  if (!g_ready || !a.mm) return out;
  int n = a.lobbyMemberCount(a.mm, lobby);
  for (int i = 0; i < n && i < 64; ++i) out.push_back(a.lobbyMemberByIndex(a.mm, lobby, i));
  return out;
}

int SendResult(uint64_t to, const std::string& bytes) {
  if (!g_ready || !to) return 0;
  Identity id = Id(to);
  return a.send(a.msgs, &id, bytes.data(), static_cast<uint32_t>(bytes.size()), kSendFlags, kChannel);
}

bool Send(uint64_t to, const std::string& bytes) {
  if (!g_ready || !to) return false;
  Identity id = Id(to);
  int r = a.send(a.msgs, &id, bytes.data(), static_cast<uint32_t>(bytes.size()), kSendFlags, kChannel);
  if (r != 1) log::Writef("net: send to %llu failed (EResult %d, %zu bytes)", (unsigned long long)to, r, bytes.size());
  return r == 1;
}

std::vector<Message> Receive(int max) {
  std::vector<Message> out;
  if (!g_ready) return out;
  void* msgs[64] = {};
  if (max > 64) max = 64;
  int n = a.receive(a.msgs, kChannel, msgs, max);
  for (int i = 0; i < n; ++i) {
    auto* m = static_cast<uint8_t*>(msgs[i]);
    Message msg;
    const void* data = *reinterpret_cast<void**>(m + kMsgData);
    int size = *reinterpret_cast<int*>(m + kMsgSize);
    if (*reinterpret_cast<int32_t*>(m + kMsgPeerType) == 16) msg.from = *reinterpret_cast<uint64_t*>(m + kMsgPeerId);
    if (data && size > 0) msg.bytes.assign(static_cast<const char*>(data), static_cast<size_t>(size));
    a.release(m);
    out.push_back(std::move(msg));
  }
  return out;
}

void Close(uint64_t peer) {
  if (!g_ready) return;
  Identity id = Id(peer);
  a.closeSession(a.msgs, &id);
}

}  // namespace goh::steam
