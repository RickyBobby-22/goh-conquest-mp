#pragma once
// Conquest MP planning room: roles, slots, protocol (docs/NETWORK.md). Logic thread only.
#include <cstdint>
#include <functional>
#include <string>

namespace goh::room {

constexpr int kProtocol = 1;
constexpr int kSlots = 4;

enum class Role { None, Host, Client };

struct Member {
  bool present = false;
  uint64_t id = 0;
  std::string name;
  bool ready = false;
  std::string status;  // joining phase reported by the client: JOINING, DOWNLOAD n%, LOADING, PLANNING, IN BATTLE
};

Role GetRole();
const Member& Slot(int i);
void DemoNames(bool on);  // dev: Slot() reports made-up names (screenshots)
int MySlot();
uint64_t HostId();
std::string StatusLine();  // short human-readable state for the UI

// ---- host ----
// Starts hosting (or refreshes the base after a battle). saveBytes = the campaign file the prep
// screen was opened from; the applied-action log restarts from it.
void HostOpen(const std::string& campaignName, std::string saveBytes);
void HostClose();
// Every action the host applied (its own or a client's) goes out to all clients in order.
void HostApplied(int actorSlot, const std::string& intentLine, int result, uint64_t checksum);
void OpenInviteDialog();

// ---- client ----
void Join(uint64_t host);
void Leave();
void SendIntent(const std::string& intentLine);
// Tells the host what this game is doing (sent only when it changes; old hosts ignore it).
void SetMyStatus(const std::string& status);

// ---- presence (0.16+; older versions ignore it) ----
// Where each player is and what they point at: screen ("PREP", "RESEARCH", ...), the cursor as a
// fraction of the game window (-1 = outside), and the unit they have selected.
struct Presence {
  std::string screen, focus;
  float x = -1, y = -1;
  unsigned long long at = 0;  // GetTickCount64 when it last changed (0 = never)
};
const Presence& PresenceOf(int slot);
// Rate-limited inside (changes at most 10 per second, a keep-alive every 2 s).
void SetMyPresence(const std::string& screen, float x, float y, const std::string& focus);

// Pings (0.15.6+): a player marks a spot on their screen for everyone on the same screen.
struct PingEvent {
  int slot = -1;
  std::string screen, focus;
  float x = 0, y = 0;
  std::string target;  // what was pinged: "U:<unit>", "V:<squad #>", "A:<squad #>", "R:<research key>", or empty
};
void SendPing(const std::string& screen, float x, float y, const std::string& focus, const std::string& target);  // also queued locally
bool TakePing(PingEvent& out);  // next ping to show (own ones included), logic thread

// ---- both ----
void SetReady(bool ready);
void Tick();  // pumps Steam messages + loopback, call every logic tick

// In-process loopback: a fake client inside this game, for solo testing of the whole host->client
// path (save transfer, applied stream). Its view of the room is logged.
void StartLoopbackClient();
// The loopback client toggles READY (tests START gating solo).
void LoopbackReady(bool ready);
// Dev: the loopback client reports presence (screen, cursor fraction, focus) like a real friend.
void LoopbackPresence(const std::string& screen, float x, float y, const std::string& focus);
void LoopbackPing(const std::string& screen, float x, float y, const std::string& focus, const std::string& target);
// The opposite: this game joins a fake in-process host that serves saveBytes and echoes every
// forwarded action back as APPLIED. Tests the whole client side solo.
void StartFakeHost(const std::string& campaign, std::string saveBytes);
// The fake host sends a new base (as the real host does when it returns from a battle).
void FakeHostRebase(std::string saveBytes);

// ---- game callbacks ----
// Host: a client asked for an action. The game applies it and must call HostApplied itself.
extern std::function<void(int slot, const std::string& intentLine)> applyRemoteIntent;
// Client: the host's base save arrived (write the mirror campaign).
extern std::function<void(const std::string& campaign, const std::string& saveBytes)> onBase;
// Client: an applied action (seq is consecutive from 1 for the current base).
extern std::function<void(uint64_t seq, int slot, const std::string& intentLine, int result, uint64_t checksum)> onApplied;
// Both: a line for the activity feed.
extern std::function<void(const std::string& line)> feed;

}  // namespace goh::room
