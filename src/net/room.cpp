#include "net/room.h"

#include <cctype>
#include <algorithm>
#include <cstdio>
#include <windows.h>

#include <deque>
#include <map>
#include <vector>

#include "log.h"
#include "net/steam.h"
#include "version_guard.h"

namespace goh::room {

std::function<void(int, const std::string&)> applyRemoteIntent;
std::function<void(const std::string&, const std::string&)> onBase;
std::function<void(uint64_t, int, const std::string&, int, uint64_t)> onApplied;
std::function<void(const std::string&)> feed;

namespace {

// Feed lines show player names in capitals, like the game-side lines.
std::string Up(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

std::deque<PingEvent> g_pings;  // pings to show, oldest first (logic thread)

constexpr char kSep = '\x1f';
constexpr size_t kChunk = 64 * 1024;  // a 1.4 MB save is ~23 chunks, paced by the outbound queue
constexpr uint64_t kLoopbackId = 1;  // fake peer id for the in-process loopback client
constexpr uint64_t kFakeHostId = 2;  // fake in-process host for solo testing of the client side

struct Applied {
  uint64_t seq = 0;
  int slot = 0;
  std::string line;
  int result = 0;
  uint64_t checksum = 0;
};

struct State {
  Role role = Role::None;
  Member slots[kSlots];
  int mySlot = -1;
  uint64_t host = 0;
  // host
  std::string campaign;
  std::string base;  // save bytes
  uint64_t baseHash = 0;
  std::vector<Applied> log;
  // client
  std::string rxBase;
  uint64_t rxLastAt = 0;  // last SAVE chunk (stalled download -> RESYNC)
  size_t rxBaseSize = 0;
  uint64_t rxBaseHash = 0;
  uint64_t lastSeq = 0;
  bool joining = false;
  std::string sentStatus;  // last STATUS sent to the host
  int sentPct = -1;
  Presence pres[kSlots];
  std::string presSent;  // last presence sent (screen|x|y|focus)
  uint64_t presSentAt = 0;
  // heartbeat (GetTickCount64): host = last message from each member, client = from the host
  uint64_t heard[kSlots] = {};
  uint64_t hostHeard = 0;
} s;

constexpr uint64_t kPingMs = 5000, kTimeoutMs = 45000, kStallMs = 5000;
uint64_t g_lastTickMs = 0, g_lastPingMs = 0;

// Loopback: a second State acting as client, messages delivered through queues.
State lb;
bool lbActive = false;
std::deque<std::string> toLoopback, fromLoopback;

// Fake host: answers this game's client messages from inside the process.
struct FakeHost {
  bool active = false;
  std::string campaign, base;
  uint64_t seq = 0;
  bool clientReady = false;
} fh;
std::deque<std::string> toFakeHost;

uint64_t Fnv(const std::string& b) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : b) h = (h ^ c) * 1099511628211ull;
  return h;
}

std::string Msg(const char* type, std::initializer_list<std::string> fields, const std::string& payload = {}) {
  std::string m = "GOHC1 ";
  m += type;
  bool first = true;
  for (const std::string& f : fields) {
    m += first ? ' ' : kSep;
    m += f;
    first = false;
  }
  if (!payload.empty()) {
    m += '\n';
    m += payload;
  }
  return m;
}

struct Parsed {
  std::string type;
  std::vector<std::string> f;
  std::string payload;
};

bool Parse(const std::string& m, Parsed& p) {
  if (m.rfind("GOHC1 ", 0) != 0) return false;
  size_t nl = m.find('\n');
  std::string head = m.substr(6, nl == std::string::npos ? std::string::npos : nl - 6);
  if (nl != std::string::npos) p.payload = m.substr(nl + 1);
  size_t sp = head.find(' ');
  p.type = head.substr(0, sp);
  if (sp != std::string::npos) {
    std::string rest = head.substr(sp + 1), cur;
    for (char c : rest) {
      if (c == kSep) { p.f.push_back(cur); cur.clear(); } else cur += c;
    }
    p.f.push_back(cur);
  }
  return true;
}

std::string F(const Parsed& p, size_t i) { return i < p.f.size() ? p.f[i] : std::string(); }
long long N(const Parsed& p, size_t i) { return std::strtoll(F(p, i).c_str(), nullptr, 10); }
unsigned long long U(const Parsed& p, size_t i) { return std::strtoull(F(p, i).c_str(), nullptr, 10); }

// ---- sending ----
// Steam refuses sends once its per-peer buffer is full (EResult 25), which a whole campaign save
// after a battle (1.4 MB) does at once. Messages therefore go through a per-peer queue that is
// flushed as fast as Steam accepts them (in order; Tick retries).
std::map<uint64_t, std::deque<std::string>> g_outbox;

void FlushPeer(uint64_t peer, std::deque<std::string>& q) {
  while (!q.empty()) {
    const int r = steam::SendResult(peer, q.front());
    if (r == 25) return;  // buffer full: try again next tick
    if (r != 1) log::Writef("net: send to %llu failed (EResult %d, %zu bytes), dropped", (unsigned long long)peer, r, q.front().size());
    q.pop_front();
  }
}

void SteamSend(uint64_t peer, const std::string& m) {
  std::deque<std::string>& q = g_outbox[peer];
  q.push_back(m);
  FlushPeer(peer, q);
}

void FlushOutbox() {
  for (auto it = g_outbox.begin(); it != g_outbox.end();) {
    FlushPeer(it->first, it->second);
    it = it->second.empty() ? g_outbox.erase(it) : std::next(it);
  }
}

void SendTo(uint64_t peer, const std::string& m) {
  if (peer == kLoopbackId) toLoopback.push_back(m);
  else SteamSend(peer, m);
}

void ClientSend(const std::string& m) {
  if (s.host == kFakeHostId) toFakeHost.push_back(m);
  else SteamSend(s.host, m);
}

void ToHost(State& st, const std::string& m) {
  if (&st == &lb) fromLoopback.push_back(m);
  else ClientSend(m);
}

void SendStatus(State& st, const std::string& v) {
  if (st.sentStatus == v) return;
  st.sentStatus = v;
  ToHost(st, Msg("STATUS", {v}));
}

std::string RosterMsg() {
  std::string fields;
  std::vector<std::string> f;
  for (int i = 0; i < kSlots; ++i) {
    const Member& m = s.slots[i];
    f.push_back(m.present ? std::to_string(m.id) : "0");
    f.push_back(m.name);
    f.push_back(m.ready ? "1" : "0");
  }
  for (int i = 0; i < kSlots; ++i) f.push_back(s.slots[i].status);  // fields 12..15 (older clients ignore them)
  std::string out = "GOHC1 ROSTER";
  for (size_t i = 0; i < f.size(); ++i) {
    out += i ? kSep : ' ';
    out += f[i];
  }
  return out;
}

void BroadcastToClients(const std::string& m) {
  for (int i = 0; i < kSlots; ++i)
    if (s.slots[i].present && i != s.mySlot) SendTo(s.slots[i].id, m);
}

void UpdatePresence() {
  if (s.role != Role::Host) return;
  int n = 0;
  for (const Member& m : s.slots) n += m.present;
  std::string connect = "+goh_coop_join " + std::to_string(steam::MySteamId());
  steam::SetRichPresence("connect", connect.c_str());
  std::string status = "Conquest MP - planning (" + std::to_string(n) + "/4)";
  steam::SetRichPresence("status", status.c_str());
  std::string tag = "host;v=" + std::to_string(kProtocol) + ";build=" + version::kTargetBuild + ";players=" + std::to_string(n);
  steam::SetRichPresence("goh_coop", tag.c_str());
}

void SendBaseAndLog(uint64_t peer) {
  const size_t count = (s.base.size() + kChunk - 1) / kChunk;
  for (size_t i = 0; i < count; ++i)
    SendTo(peer, Msg("SAVE", {std::to_string(i), std::to_string(count)}, s.base.substr(i * kChunk, kChunk)));
  for (const Applied& a : s.log)
    SendTo(peer, Msg("APPLIED", {std::to_string(a.seq), std::to_string(a.slot), a.line, std::to_string(a.result),
                                 std::to_string(a.checksum)}));
}

// ---- host: incoming ----
void HostHandle(uint64_t from, const Parsed& p) {
  int slot = -1;
  for (int i = 0; i < kSlots; ++i)
    if (s.slots[i].present && s.slots[i].id == from) slot = i;

  if (p.type == "HELLO") {
    if (N(p, 0) != kProtocol || F(p, 1) != version::kTargetBuild) {
      SendTo(from, Msg("REJECT", {"version mismatch: host has protocol " + std::to_string(kProtocol) + ", game " +
                                  version::kTargetBuild}));
      return;
    }
    if (slot < 0)
      for (int i = 0; i < kSlots && slot < 0; ++i)
        if (!s.slots[i].present) slot = i;
    if (slot < 0) {
      SendTo(from, Msg("REJECT", {"room is full"}));
      return;
    }
    Member& m = s.slots[slot];
    m.present = true;
    m.id = from;
    m.name = F(p, 3).empty() ? steam::FriendName(from) : F(p, 3);
    m.ready = false;
    m.status = "JOINING";
    s.pres[slot] = Presence{};
    s.heard[slot] = GetTickCount64();
    log::Writef("room: %s (%llu) joined as slot %d", m.name.c_str(), (unsigned long long)from, slot);
    SendTo(from, Msg("WELCOME", {std::to_string(slot), s.campaign, std::to_string(s.base.size()),
                                 std::to_string(s.baseHash), std::to_string(s.log.size())}));
    SendBaseAndLog(from);
    BroadcastToClients(RosterMsg());
    UpdatePresence();
    if (feed) feed(Up(m.name) + " joined the room");
    return;
  }
  if (slot < 0) return;  // not a member
  Member& m = s.slots[slot];
  if (p.type == "READY") {
    m.ready = N(p, 0) != 0;
    if (m.status != "IN BATTLE") m.status = "PLANNING";  // older clients never send STATUS
    BroadcastToClients(RosterMsg());
    if (feed) feed(Up(m.name) + (m.ready ? " is ready" : " is no longer ready"));
  } else if (p.type == "INTENT") {
    if (m.status != "PLANNING") { m.status = "PLANNING"; BroadcastToClients(RosterMsg()); }
    if (applyRemoteIntent) applyRemoteIntent(slot, F(p, 0));
  } else if (p.type == "PRES") {
    Presence& pr = s.pres[slot];
    pr.screen = F(p, 0).substr(0, 16);
    pr.x = std::strtof(F(p, 1).c_str(), nullptr);
    pr.y = std::strtof(F(p, 2).c_str(), nullptr);
    pr.focus = F(p, 3).substr(0, 64);
    pr.at = GetTickCount64();
    const std::string relay = Msg("PRESB", {std::to_string(slot), pr.screen, F(p, 1), F(p, 2), pr.focus});
    for (int i = 0; i < kSlots; ++i)
      if (s.slots[i].present && i != s.mySlot && i != slot) SendTo(s.slots[i].id, relay);
  } else if (p.type == "MARK") {
    PingEvent e{slot, F(p, 0).substr(0, 16), F(p, 3).substr(0, 64), std::strtof(F(p, 1).c_str(), nullptr),
                 std::strtof(F(p, 2).c_str(), nullptr), F(p, 4).substr(0, 96)};
    if (g_pings.size() < 32) g_pings.push_back(e);
    const std::string relay = Msg("MARKB", {std::to_string(slot), e.screen, F(p, 1), F(p, 2), e.focus, e.target});
    for (int i = 0; i < kSlots; ++i)
      if (s.slots[i].present && i != s.mySlot && i != slot) SendTo(s.slots[i].id, relay);
  } else if (p.type == "STATUS") {
    const std::string now = F(p, 0).substr(0, 24);
    if (now == m.status) return;
    auto phase = [](const std::string& x) { return x.substr(0, x.find(' ')); };
    const bool newPhase = phase(now) != phase(m.status);
    m.status = now;
    BroadcastToClients(RosterMsg());
    if (!newPhase) return;
    log::Writef("room: %s is %s", m.name.c_str(), now.c_str());
    if (!feed) return;
    if (now.rfind("DOWNLOAD", 0) == 0) feed(Up(m.name) + " is downloading the campaign");
    else if (now == "LOADING") feed(Up(m.name) + " is loading the campaign");
    else if (now == "PLANNING") feed(Up(m.name) + " is on the prep screen");
    else if (now == "IN BATTLE") feed(Up(m.name) + " is in the battle");
  } else if (p.type == "RESYNC") {
    log::Writef("room: %s asked for a resync", m.name.c_str());
    SendTo(from, Msg("WELCOME", {std::to_string(slot), s.campaign, std::to_string(s.base.size()),
                                 std::to_string(s.baseHash), std::to_string(s.log.size())}));
    SendBaseAndLog(from);
  } else if (p.type == "BYE") {
    log::Writef("room: %s left", m.name.c_str());
    if (feed) feed(Up(m.name) + " left the room");
    m = Member{};
    s.pres[slot] = Presence{};
    g_outbox.erase(from);
    if (from != kLoopbackId) steam::Close(from);
    BroadcastToClients(RosterMsg());
    UpdatePresence();
  }
}

// ---- client: incoming (st = s for the real client, lb for the loopback one) ----
void ClientHandle(State& st, const Parsed& p) {
  const bool real = &st == &s;
  const char* who = real ? "room" : "loopback";
  if (p.type == "REJECT") {
    log::Writef("%s: rejected: %s", who, F(p, 0).c_str());
    if (real && feed) feed("Could not join: " + F(p, 0));
    st = State{};
  } else if (p.type == "WELCOME") {
    st.role = Role::Client;
    st.joining = false;
    st.mySlot = static_cast<int>(N(p, 0));
    st.campaign = F(p, 1);
    st.rxBaseSize = static_cast<size_t>(U(p, 2));
    st.rxBaseHash = U(p, 3);
    st.rxBase.clear();
    st.lastSeq = 0;
    st.hostHeard = GetTickCount64();
    log::Writef("%s: welcome, slot %d, campaign '%s', save %zu bytes", who, st.mySlot, st.campaign.c_str(), st.rxBaseSize);
    st.sentPct = 0;
    SendStatus(st, "DOWNLOAD 0%");
    st.rxLastAt = GetTickCount64();
  } else if (p.type == "SAVE") {
    st.rxBase += p.payload;
    st.rxLastAt = GetTickCount64();
    if (st.rxBaseSize) {
      const int pct = static_cast<int>(std::min<size_t>(st.rxBase.size() * 100 / st.rxBaseSize, 99)) / 25 * 25;
      if (pct > st.sentPct) { st.sentPct = pct; SendStatus(st, "DOWNLOAD " + std::to_string(pct) + "%"); }
    }
    if (st.rxBase.size() >= st.rxBaseSize) {
      const bool ok = Fnv(st.rxBase) == st.rxBaseHash && st.rxBase.size() == st.rxBaseSize;
      log::Writef("%s: save received (%zu bytes, hash %s)", who, st.rxBase.size(), ok ? "ok" : "MISMATCH");
      if (ok) SendStatus(st, "LOADING");
      if (ok && real && onBase) onBase(st.campaign, st.rxBase);
    }
  } else if (p.type == "APPLIED") {
    const uint64_t seq = U(p, 0);
    if (seq != st.lastSeq + 1) {
      log::Writef("%s: applied seq %llu out of order (expected %llu), resync", who, (unsigned long long)seq,
                  (unsigned long long)(st.lastSeq + 1));
      ToHost(st, Msg("RESYNC", {std::to_string(st.lastSeq)}));
      return;
    }
    st.lastSeq = seq;
    if (real && onApplied)
      onApplied(seq, static_cast<int>(N(p, 1)), F(p, 2), static_cast<int>(N(p, 3)), U(p, 4));
    else if (!real)
      log::Writef("loopback: applied #%llu from slot %lld: %s", (unsigned long long)seq, N(p, 1), F(p, 2).c_str());
  } else if (p.type == "PRESB") {
    const long long slot = N(p, 0);
    if (slot >= 0 && slot < kSlots) {
      Presence& pr = st.pres[slot];
      pr.screen = F(p, 1).substr(0, 16);
      pr.x = std::strtof(F(p, 2).c_str(), nullptr);
      pr.y = std::strtof(F(p, 3).c_str(), nullptr);
      pr.focus = F(p, 4).substr(0, 64);
      pr.at = GetTickCount64();
    }
  } else if (p.type == "MARKB") {
    const long long slot = N(p, 0);
    if (real && slot >= 0 && slot < kSlots && g_pings.size() < 32)
      g_pings.push_back(PingEvent{static_cast<int>(slot), F(p, 1).substr(0, 16), F(p, 4).substr(0, 64),
                                  std::strtof(F(p, 2).c_str(), nullptr), std::strtof(F(p, 3).c_str(), nullptr),
                                  F(p, 5).substr(0, 96)});
  } else if (p.type == "ROSTER") {
    for (int i = 0; i < kSlots; ++i) {
      Member& m = st.slots[i];
      m.id = std::strtoull(F(p, i * 3).c_str(), nullptr, 10);
      m.present = m.id != 0;
      m.name = F(p, i * 3 + 1);
      m.ready = F(p, i * 3 + 2) == "1";
      m.status = F(p, 12 + i);
    }
    if (!real) {
      std::string r;
      for (int i = 0; i < kSlots; ++i) r += st.slots[i].present ? st.slots[i].name + (st.slots[i].ready ? "*" : "") + " " : "- ";
      log::Writef("loopback: roster %s", r.c_str());
    }
  } else if (p.type == "BYE") {
    log::Writef("%s: host closed the room", who);
    if (real && feed) feed("The host closed the room");
    st = State{};
  }
}

}  // namespace

Role GetRole() { return s.role; }
bool g_demoNames = false;
void DemoNames(bool on) { g_demoNames = on; }

const Member& Slot(int i) {
  static Member none;
  if (i < 0 || i >= kSlots) return none;
  if (!g_demoNames || !s.slots[i].present) return s.slots[i];
  // Dev "demonames 1": made-up names for public screenshots (no real Steam names).
  static const char* const kDemo[kSlots] = {"Steiner", "Winterfox", "Kovac", "Harlan"};
  static Member demo[kSlots];
  demo[i] = s.slots[i];
  demo[i].name = kDemo[i];
  return demo[i];
}
int MySlot() { return s.mySlot; }
uint64_t HostId() { return s.host; }

std::string StatusLine() {
  int n = 0, r = 0;
  for (const Member& m : s.slots) {
    n += m.present;
    r += m.present && m.ready;
  }
  switch (s.role) {
    case Role::Host: return n <= 1 ? "Hosting" : std::to_string(r) + "/" + std::to_string(n) + " ready";
    case Role::Client: return std::to_string(r) + "/" + std::to_string(n) + " ready";
    default: return s.joining ? "Joining..." : "Not connected";
  }
}

void HostOpen(const std::string& campaignName, std::string saveBytes) {
  const bool fresh = s.role != Role::Host;
  if (fresh) {
    s = State{};
    s.role = Role::Host;
    s.mySlot = 0;
    s.host = steam::MySteamId();
    s.slots[0].present = true;
    s.slots[0].id = s.host;
    s.slots[0].name = steam::MyName();
  }
  s.campaign = campaignName;
  s.base = std::move(saveBytes);
  s.baseHash = Fnv(s.base);
  s.log.clear();
  log::Writef("room: %s hosting '%s' (base %zu bytes)", fresh ? "started" : "refreshed", campaignName.c_str(), s.base.size());
  UpdatePresence();
  // Existing clients get the new base (e.g. after a battle).
  if (!fresh)
    for (int i = 1; i < kSlots; ++i)
      if (s.slots[i].present) {
        SendTo(s.slots[i].id, Msg("WELCOME", {std::to_string(i), s.campaign, std::to_string(s.base.size()),
                                              std::to_string(s.baseHash), "0"}));
        SendBaseAndLog(s.slots[i].id);
      }
}

void HostClose() {
  if (s.role != Role::Host) return;
  BroadcastToClients(Msg("BYE", {"host closed the room"}));
  steam::ClearRichPresence();
  log::Write("room: closed");
  s = State{};
  lbActive = false;
}

void HostApplied(int actorSlot, const std::string& intentLine, int result, uint64_t checksum) {
  if (s.role != Role::Host) return;
  Applied a;
  a.seq = s.log.size() + 1;
  a.slot = actorSlot;
  a.line = intentLine;
  a.result = result;
  a.checksum = checksum;
  s.log.push_back(a);
  BroadcastToClients(Msg("APPLIED", {std::to_string(a.seq), std::to_string(a.slot), a.line, std::to_string(a.result),
                                     std::to_string(a.checksum)}));
}

void OpenInviteDialog() {
  if (s.role == Role::Host) steam::OpenInviteDialog("+goh_coop_join " + std::to_string(steam::MySteamId()));
}

void Join(uint64_t host) {
  if (s.role == Role::Host) HostClose();
  s = State{};
  s.host = host;
  s.joining = true;
  log::Writef("room: joining host %llu", (unsigned long long)host);
  ClientSend(Msg("HELLO", {std::to_string(kProtocol), version::kTargetBuild, "0.8", steam::MyName()}));
}

void Leave() {
  if (s.role == Role::Client) ClientSend(Msg("BYE", {"left"}));
  fh.active = false;
  s = State{};
}

void SendIntent(const std::string& intentLine) {
  if (s.role == Role::Client) ClientSend(Msg("INTENT", {intentLine}));
}

const Presence& PresenceOf(int slot) {
  static Presence none;
  return (slot >= 0 && slot < kSlots) ? s.pres[slot] : none;
}

void SetMyPresence(const std::string& screen, float x, float y, const std::string& focus) {
  if (s.role == Role::None || s.mySlot < 0) return;
  char xs[16], ys[16];
  std::snprintf(xs, sizeof(xs), "%.3f", x);
  std::snprintf(ys, sizeof(ys), "%.3f", y);
  const std::string key = screen + "|" + xs + "|" + ys + "|" + focus;
  const uint64_t now = GetTickCount64();
  if (now - s.presSentAt < 100) return;                         // at most 10 per second
  if (key == s.presSent && now - s.presSentAt < 2000) return;   // unchanged: keep-alive only
  s.presSent = key;
  s.presSentAt = now;
  Presence& me = s.pres[s.mySlot];
  me.screen = screen; me.x = x; me.y = y; me.focus = focus; me.at = now;
  if (s.role == Role::Host) BroadcastToClients(Msg("PRESB", {std::to_string(s.mySlot), screen, xs, ys, focus}));
  else if (s.host != kFakeHostId) ClientSend(Msg("PRES", {screen, xs, ys, focus}));
}

void SetMyStatus(const std::string& status) {
  if (s.role == Role::Client) SendStatus(s, status);
}

void SetReady(bool ready) {
  if (s.role == Role::Client) {
    ClientSend(Msg("READY", {ready ? "1" : "0"}));
  } else if (s.role == Role::Host && s.mySlot >= 0) {
    s.slots[s.mySlot].ready = ready;
    BroadcastToClients(RosterMsg());
  }
}

void LoopbackReady(bool ready) {
  if (lbActive) fromLoopback.push_back(Msg("READY", {ready ? "1" : "0"}));
}

void SendPing(const std::string& screen, float x, float y, const std::string& focus, const std::string& target) {
  if (s.role == Role::None || s.mySlot < 0) return;
  char xs[16], ys[16];
  std::snprintf(xs, sizeof(xs), "%.3f", x);
  std::snprintf(ys, sizeof(ys), "%.3f", y);
  if (g_pings.size() < 32) g_pings.push_back(PingEvent{s.mySlot, screen, focus, x, y, target});
  if (s.role == Role::Host) BroadcastToClients(Msg("MARKB", {std::to_string(s.mySlot), screen, xs, ys, focus, target}));
  else if (s.host != kFakeHostId) ClientSend(Msg("MARK", {screen, xs, ys, focus, target}));
}

bool TakePing(PingEvent& out) {
  if (g_pings.empty()) return false;
  out = g_pings.front();
  g_pings.pop_front();
  return true;
}

void LoopbackPing(const std::string& screen, float x, float y, const std::string& focus, const std::string& target) {
  if (!lbActive) return;
  char xs[16], ys[16];
  std::snprintf(xs, sizeof(xs), "%.3f", x);
  std::snprintf(ys, sizeof(ys), "%.3f", y);
  fromLoopback.push_back(Msg("MARK", {screen, xs, ys, focus, target}));
}

void LoopbackPresence(const std::string& screen, float x, float y, const std::string& focus) {
  if (!lbActive) return;
  char xs[16], ys[16];
  std::snprintf(xs, sizeof(xs), "%.3f", x);
  std::snprintf(ys, sizeof(ys), "%.3f", y);
  fromLoopback.push_back(Msg("PRES", {screen, xs, ys, focus}));
}

void StartLoopbackClient() {
  if (s.role != Role::Host) {
    log::Write("loopback: not hosting");
    return;
  }
  lb = State{};
  lb.host = s.host;
  lb.joining = true;
  lbActive = true;
  fromLoopback.push_back(Msg("HELLO", {std::to_string(kProtocol), version::kTargetBuild, "0.8", g_demoNames ? "Winterfox" : "LOOPBACK"}));
  log::Write("loopback: fake client says HELLO");
}

namespace {
void DeliverToClient(const std::string& m) {
  Parsed p;
  if (Parse(m, p) && s.host == kFakeHostId) ClientHandle(s, p);
}

std::string FakeRoster() {
  std::string me = std::to_string(steam::MySteamId());
  std::vector<std::string> f = {std::to_string(kFakeHostId), "FAKEHOST", "0", me, steam::MyName(), fh.clientReady ? "1" : "0",
                                "0", "", "0", "0", "", "0"};
  std::string out = "GOHC1 ROSTER";
  for (size_t i = 0; i < f.size(); ++i) {
    out += i ? kSep : ' ';
    out += f[i];
  }
  return out;
}

void FakeSendBase() {
  fh.seq = 0;
  DeliverToClient(Msg("WELCOME", {"1", fh.campaign, std::to_string(fh.base.size()), std::to_string(Fnv(fh.base)), "0"}));
  const size_t count = (fh.base.size() + kChunk - 1) / kChunk;
  for (size_t i = 0; i < count; ++i)
    DeliverToClient(Msg("SAVE", {std::to_string(i), std::to_string(count)}, fh.base.substr(i * kChunk, kChunk)));
  DeliverToClient(FakeRoster());
}

// The fake host: WELCOME + SAVE + ROSTER on HELLO, echoes INTENT as APPLIED (checksum 0 = unchecked).
void FakeHostHandle(const std::string& m) {
  Parsed p;
  if (!fh.active || !Parse(m, p)) return;
  if (p.type == "HELLO") {
    FakeSendBase();
  } else if (p.type == "INTENT") {
    ++fh.seq;
    log::Writef("fakehost: echoing intent #%llu: %s", (unsigned long long)fh.seq, F(p, 0).c_str());
    DeliverToClient(Msg("APPLIED", {std::to_string(fh.seq), "1", F(p, 0), "1", "0"}));
  } else if (p.type == "READY") {
    fh.clientReady = N(p, 0) != 0;
    DeliverToClient(FakeRoster());
  } else if (p.type == "BYE") {
    fh.active = false;
  }
}
}  // namespace

void StartFakeHost(const std::string& campaign, std::string saveBytes) {
  if (s.role == Role::Host) HostClose();
  s = State{};
  s.host = kFakeHostId;
  s.joining = true;
  fh = FakeHost{};
  fh.active = true;
  fh.campaign = campaign;
  fh.base = std::move(saveBytes);
  log::Writef("fakehost: started with '%s' (%zu bytes)", campaign.c_str(), fh.base.size());
  ClientSend(Msg("HELLO", {std::to_string(kProtocol), version::kTargetBuild, "0.8", steam::MyName()}));
}

void FakeHostRebase(std::string saveBytes) {
  if (!fh.active) return;
  fh.base = std::move(saveBytes);
  log::Writef("fakehost: new base (%zu bytes)", fh.base.size());
  FakeSendBase();
}

void Tick() {
  FlushOutbox();
  // Client: a save download that stopped arriving is asked for again.
  if (s.role == Role::Client && s.host != kFakeHostId && s.rxBaseSize && s.rxBase.size() < s.rxBaseSize &&
      s.rxLastAt && GetTickCount64() - s.rxLastAt > 20000) {
    log::Writef("room: save download stalled at %zu/%zu bytes, asking the host again", s.rxBase.size(), s.rxBaseSize);
    s.rxLastAt = GetTickCount64();
    ClientSend(Msg("RESYNC", {std::to_string(s.lastSeq)}));
  }
  while (!toFakeHost.empty()) {
    std::string m = std::move(toFakeHost.front());
    toFakeHost.pop_front();
    FakeHostHandle(m);
  }
  // Heartbeat. Map loads can block the logic thread for a long time: after such a stall, give
  // everyone a fresh timeout instead of dropping them.
  const uint64_t now = GetTickCount64();
  if (g_lastTickMs && now - g_lastTickMs > kStallMs) {
    for (uint64_t& h : s.heard) h = h ? now : 0;
    if (s.hostHeard) s.hostHeard = now;
  }
  g_lastTickMs = now;
  if (now - g_lastPingMs > kPingMs) {
    g_lastPingMs = now;
    if (s.role == Role::Host) BroadcastToClients(Msg("PING", {}));
    else if (s.role == Role::Client && s.host != kFakeHostId) ClientSend(Msg("PING", {}));
  }
  if (s.role == Role::Host) {
    for (int i = 0; i < kSlots; ++i) {
      Member& m = s.slots[i];
      if (i == s.mySlot || !m.present || m.id == kLoopbackId || !s.heard[i] || now - s.heard[i] < kTimeoutMs) continue;
      log::Writef("room: %s timed out", m.name.c_str());
      if (feed) feed(Up(m.name) + " lost connection");
      g_outbox.erase(m.id);
      steam::Close(m.id);
      m = Member{};
      s.pres[i] = Presence{};
      s.heard[i] = 0;
      BroadcastToClients(RosterMsg());
      UpdatePresence();
    }
  } else if (s.role == Role::Client && s.host != kFakeHostId && s.hostHeard && now - s.hostHeard > kTimeoutMs) {
    log::Write("room: host timed out");
    if (feed) feed("Lost connection to the host");
    steam::Close(s.host);
    s = State{};
  }
  // Steam messages
  for (steam::Message& m : steam::Receive()) {
    Parsed p;
    if (!Parse(m.bytes, p)) continue;
    if (s.role == Role::Host) {
      for (int i = 0; i < kSlots; ++i)
        if (s.slots[i].present && s.slots[i].id == m.from) s.heard[i] = now;
    } else if (m.from == s.host) {
      s.hostHeard = now;
    }
    if (s.role == Role::Host) HostHandle(m.from, p);
    else if (m.from == s.host && (s.role == Role::Client || s.joining)) ClientHandle(s, p);
  }
  // Loopback in both directions
  while (!fromLoopback.empty()) {
    Parsed p;
    if (Parse(fromLoopback.front(), p) && s.role == Role::Host) HostHandle(kLoopbackId, p);
    fromLoopback.pop_front();
  }
  while (!toLoopback.empty()) {
    Parsed p;
    if (lbActive && Parse(toLoopback.front(), p)) ClientHandle(lb, p);
    toLoopback.pop_front();
  }
}

}  // namespace goh::room
