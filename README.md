# Conquest MP (goh_coop)

Co-op Conquest for **Call to Arms - Gates of Hell: Ostfront**. Up to 4 players plan one Conquest campaign together, right on the game's own prep screen, and each player commands their own army in battle.

> Unofficial fan mod. Not affiliated with or endorsed by the game's developers or publisher. It is a native (DLL) mod, so it is distributed here rather than on the Steam Workshop.

## What it does

- **A new mode:** MULTIPLAYER > CONQUEST MP. Single-player Conquest stays vanilla.
- **Everyone on the prep screen.** Friends join through Steam (invite or "Join Game"). Each friend gets a live copy of the host's campaign and can recruit, stage, resupply and research. The host's game applies every action, so everyone always sees the same campaign.
- **One army per player.** Army I is the host's, II-IV belong to friends. Steam avatars sit on the army tabs (hover for the name), and a COMMANDERS panel shows who is in, each army's CP and who is ready.
- **Army caps.** Every army starts at 60 CP. The "Call-in Stage" research nodes become "+20 CP per army", up to 140.
- **Battles.** When the battle lobby opens, room members get invited automatically. At battle start each player receives their own army. Afterwards, everyone's game loads the updated campaign by itself.
- **Shared resources, shared courtesy.** Dismissing units and researching ask for confirmation.

## Install

Get the zip from [Releases](../../releases), extract it, close the game and run `goh_coop_setup.exe`. It finds the game through Steam, installs the mod and switches it on. Run it again to update, repair or uninstall. Everyone in the group needs it. See the bundled `README.txt` for how to play.

**Game version:** each release supports exactly one game build (currently **1.0.6.9**). After a game update the mod switches itself off and says so once; wait for the matching release.

**No game files are distributed.** The installer reads the game's own menu layouts from your installation and adds the mod's parts to them.

## Build from source

Requirements: Visual Studio 2022 (MSVC x64), CMake 3.24+, Git. Dependencies (MinHook, Dear ImGui, miniz) are fetched by CMake.

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
powershell -ExecutionPolicy Bypass -File tools\package.ps1
```

`dist\goh_coop-<version>\` then holds `goh_coop_setup.exe`, the `payload\` folder and the README, and there's a matching zip.

## How it works (short)

- `goh_coop.asi` is loaded by the game's Miles sound system from `binaries\x64\mss\`. It checks the exact game build (SHA-256) and does nothing on a mismatch.
- It hooks the prep screen's actions (buy, stage, sell, resupply, research). The UI uses the game's own GUI widgets, declared in a small layout mod (`mod_src/`).
- Networking runs over Steam (`ISteamNetworkingMessages`, rich presence for "Join Game"). The host's game is authoritative; clients forward their actions and replay the host's ordered stream, with a state checksum after every action. See `docs/NETWORK.md`.
- Reverse-engineering notes are in `docs/RE_NOTES.md`; design notes are in `docs/DESIGN.md`.

## License

MIT, see `LICENSE`. Third-party licenses are in `THIRD_PARTY_NOTICES.txt`.
