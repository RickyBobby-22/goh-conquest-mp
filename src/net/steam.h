#pragma once
// Thin binding to the game's own steam_api64.dll (flat API, resolved with GetProcAddress).
// Everything here must be used on the game's logic thread: that is where the game calls
// SteamAPI_RunCallbacks, so our callbacks fire there too.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace goh::steam {

bool Init();  // resolves the exports and registers callbacks; false if Steam is unavailable
bool Ready();

uint64_t MySteamId();
std::string MyName();
std::string FriendName(uint64_t id);

// Rich presence (friends see "Join Game" when "connect" is set).
void SetRichPresence(const char* key, const char* value);
void ClearRichPresence();
std::string FriendRichPresence(uint64_t id, const char* key);
std::vector<uint64_t> Friends();  // immediate friends
void OpenInviteDialog(const std::string& connect);
void RequestUserInfo(uint64_t id);  // persona + avatar download (ISteamFriends::RequestUserInformation)

// Steam matchmaking lobbies (the game's own battle lobby).
bool InviteToLobby(uint64_t lobby, uint64_t who);
std::vector<uint64_t> LobbyMembers(uint64_t lobby);

// P2P messages (ISteamNetworkingMessages), reliable, on our channel.
bool Send(uint64_t to, const std::string& bytes);
// Same, but returns the EResult (1 = OK, 25 = LimitExceeded: the send buffer is full, retry later).
int SendResult(uint64_t to, const std::string& bytes);
struct Message {
  uint64_t from = 0;
  std::string bytes;
};
std::vector<Message> Receive(int max = 64);
void Close(uint64_t peer);

// Callbacks (set by the room layer).
extern std::function<bool(uint64_t)> onSessionRequest;           // return true to accept
extern std::function<void(uint64_t, const std::string&)> onJoinRequested;  // friend id, connect string
extern std::function<void(uint64_t)> onSessionFailed;
extern std::function<void(uint64_t lobby)> onLobbyEntered;                // LobbyEnter_t, success only
extern std::function<void(uint64_t from, uint64_t lobby)> onLobbyInvite;  // LobbyInvite_t

}  // namespace goh::steam
