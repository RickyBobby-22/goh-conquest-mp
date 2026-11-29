# Conquest MP (goh_coop)

Co-op Conquest for **Call to Arms - Gates of Hell: Ostfront**. Up to 4 players plan one Conquest campaign together on the game's own prep screen, and each player commands their own army in battle.

![The prep screen in Conquest MP: the COMMANDERS pane on the left, a friend's cursor over the unit lists](images/prep_screen.png)

> Unofficial fan mod, not affiliated with or endorsed by the game's developers or publisher. It's a native (DLL) mod, so it's distributed here instead of on the Steam Workshop.

## What it does

- **A new mode:** MULTIPLAYER > CONQUEST MP. Single-player Conquest stays vanilla.
- **Everyone on the prep screen.** Friends join through Steam (INVITE, or "Join Game" from your friends list). Each friend gets a live copy of the host's campaign and can recruit, deploy, resupply, dismiss and research. The host's game applies every action, so everyone always sees the same campaign.
- **One army per player.** Army I belongs to the host, and II to IV belong to friends. At battle start each player gets their own army.
- **See who's doing what.** The COMMANDERS pane shows each player's Steam picture and name in their own color, their army's CP, and whether they're planning, loading or ready. When you're on the same screen, you see other players' cursors and which unit they're looking at. A feed lists what everyone recruits and researches.
- **Colors that stick.** Each Steam account always gets the same color, so after a few sessions you know who's who at a glance.
- **Pick the battle together.** Anyone can open SELECT CAMPAIGN and choose the next battle on the Operation Map.
- **The host starts when everyone's ready.** START stays greyed until every friend has pressed READY. Battles always run in Cooperative mode.
- **Pings.** Middle-click a unit card, a squad or a research node, and it lights up in your color on everyone's screen. Middle-click empty space to mark a spot. While a friend is in the research tree, the RESEARCH TREE button glows in their color.
- **Balanced CP.** The team gets what one vanilla Conquest player would have (60 CP in round 1, more with each "Call-in Stage" research, up to 500), split evenly between the players. More players means less CP each.
- **After the battle**, everyone's game loads the updated campaign and returns to the prep screen by itself.

<p>
  <img src="images/commanders.png" alt="The COMMANDERS pane: each player's picture framed in their color, CP, status and the activity feed" width="330">
  <img src="images/operation_map.png" alt="The Operation Map, where anyone can pick the next battle" width="520">
</p>

## Install

1. Get the zip from [Releases](../../releases) and extract it.
2. Close the game and run `goh_coop_setup.exe`. It finds the game through Steam, installs the mod and switches it on.
3. Everyone in the group needs it.

**Updating:** run `goh_coop_setup.exe` again. It checks GitHub, downloads the newest release, verifies its checksum and installs it. Run it again to repair or uninstall too.

**How to play:** the host opens MULTIPLAYER > CONQUEST MP, loads or creates a campaign, and presses INVITE. Friends accept the Steam invite (or use "Join Game"). Plan together, everyone presses READY, the host picks a battle under SELECT CAMPAIGN and presses START. See the bundled `README.txt` for details.

**Game version:** each release supports exactly one game build (currently **1.0.6.9**). After a game update the mod switches itself off, says so once, and the game runs as normal until a matching release is out.

**No game files are distributed.** The installer reads the game's own menu layouts from your installation and adds the mod's parts to them.

## Known issues

- Friends may still have to accept a Steam invite to get into the battle lobby.
- Cursors and the Operation Map pick are new in 0.15.4 and have only been tested lightly with real players. Reports are welcome in [Issues](../../issues).

## Build from source

Requirements: Visual Studio 2022 (MSVC x64), CMake 3.24+, Git. CMake fetches the dependencies (MinHook, Dear ImGui, miniz).

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
powershell -ExecutionPolicy Bypass -File tools\package.ps1
```

`dist\goh_coop-<version>\` then holds `goh_coop_setup.exe`, the `payload\` folder and the README, next to a matching zip and its `.sha256`.

## How it works (short)

- The game's Miles sound system loads `goh_coop.asi` from `binaries\x64\mss\`. It checks the exact game build (SHA-256) and does nothing on a mismatch.
- It hooks the prep screen's actions (buy, deploy, dismiss, resupply, research, Operation Map pick). The UI uses the game's own GUI widgets, declared in a small layout mod (`mod_src/`). Those widgets ship hidden and only appear when the DLL is running.
- Networking runs over Steam (`ISteamNetworkingMessages`, rich presence for "Join Game"). The host's game is authoritative: friends forward their actions and replay the host's ordered stream, with a state checksum after every action. See `docs/NETWORK.md`.
- Reverse-engineering notes are in `docs/RE_NOTES.md`, and design notes in `docs/DESIGN.md`.

## License

MIT, see `LICENSE`. Third-party licenses are in `THIRD_PARTY_NOTICES.txt`.
