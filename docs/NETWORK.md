# Conquest MP networking (stage 3)

## Goals
- Up to 4 players in a "planning room" around one host's Conquest campaign.
- The host's game is the only authority: it applies every action. Clients only send requests.
- Everything goes through the game's own `steam_api64.dll` (flat API, interface versions it exports: `SteamFriends_v017`, `SteamNetworkingMessages_SteamAPI_v002`, `SteamUtils_v010`, `SteamMatchmaking_v009`). We run no servers.

## Discovery and joining (native Steam flow)
- While the host has a Conquest MP prep screen open, the host's DLL sets rich presence:
  - `connect` = `+goh_coop_join <hostSteamID64>`, which makes "Join Game" appear for friends in the Steam friends list.
  - `status` = `Conquest MP - planning (N/4)`.
  - `goh_coop` = `host;v=<protocol>;build=<game build>;players=<N>`, which our menu can list.
- Invites: the host's INVITE button opens the Steam overlay invite dialog with the same connect string (`ActivateGameOverlayInviteDialogConnectString`).
- A friend who accepts, or clicks "Join Game", while the game is running fires `GameRichPresenceJoinRequested_t` (callback 337) with that string. The friend's DLL parses the host id and sends HELLO.
- A friend whose game isn't running gets it launched by Steam with the connect string on the command line. 🧪 Check whether that reaches us (`GetCommandLineW`), otherwise "start the game first".

## Transport
- `ISteamNetworkingMessages`, channel **7**, flags `Reliable | AutoRestartBrokenSession` (8|32).
- The host accepts incoming sessions in `SteamNetworkingMessagesSessionRequest_t` (callback 1251) while the room has a free slot.
- Messages are UTF-8 text: `GOHC1 <TYPE> <fields separated by \x1f>`. Binary payloads (save chunks) follow a `\n` after the header line. Max 200 KB per message (the Steam reliable limit is 512 KB).

## Messages
| Dir | Type | Fields | Meaning |
|---|---|---|---|
| C→H | HELLO | protocol, game build, mod version, persona | request to join |
| H→C | REJECT | reason | version mismatch / room full / not hosting |
| H→C | WELCOME | your slot (0..3), campaign name, save size, save sha256, base intent count | accepted; the save follows |
| H→C | SAVE | index, count, bytes | campaign save chunk (the base the host loaded) |
| H→C | ROSTER | for each slot: steamid, name, ready; then 4 status fields (0.15+, older clients ignore them) | after any change |
| C→H | READY | 0/1 | ready toggle |
| C→H | STATUS | JOINING (host-set at HELLO), DOWNLOAD 0/25/50/75%, LOADING, PLANNING, IN BATTLE | when it changes (0.15+; older hosts ignore it). READY/INTENT from an older client count as PLANNING |
| C→H | PRES | screen, cursor x, y (fractions of the window, -1 = outside), focused unit | on change, max 10/s, 2 s keep-alive (0.15.4+) |
| H→C | PRESB | slot + the PRES fields; the host relays every friend's PRES and sends its own | same |
| C→H | MARK | ping: screen, x, y, label, target ("U:<unit>", "V:<squad #>", "A:<squad #>", "R:<research key>", or empty = a spot) | on middle-click (0.16+) |
| H→C | MARKB | slot + the MARK fields; receivers outline their own copy of the target, else a ring at x, y (or a feed line when the target isn't on their screen) | relayed |
| C→H | INTENT | intent line (same format as intents.txt) | a client wants to buy/stage/sell/... |
| H→C | APPLIED | seq, actor slot, intent line, result, state checksum | the host applied an action (its own or a client's) |
| C→H | RESYNC | last good seq | the client's checksum didn't match |
| H→C | BYE / C→H | BYE | reason | leaving / closing the room |

## State model
- **Base** = the campaign save file the host's prep screen was opened from (read at page open, and re-read after each battle). **Log** = every APPLIED action since then, with seq numbers.
- A client joining at any time receives base + log, writes the base as its *mirror* campaign (its own file name **and** its own internal `{name}`, see the save-copy trap in memory), opens it (automatic once page-open-from-code is done; until then the client loads "goh_coop mirror" by hand), and replays the log. After that it applies each APPLIED as it arrives.
- On the client, local prep-screen actions are intercepted in the same hooks that record intents. They are sent as INTENT and **not** applied locally. The client's screen changes when the host's APPLIED comes back (one round trip, usually under 100 ms).
- Squads are addressed by list position and units by name (proven deterministic across processes, RE_NOTES section 10).
- Start/Save are host-only. Battle: at battle start the host spawns each stage for its player (eOperation 0xb) once the players are in the game's own co-op lobby.

## Not in v1
- Host migration, spectators, more than 4 players, voice/chat (Discord).
