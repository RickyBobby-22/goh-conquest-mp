# Design

## Goal
Turn the Conquest prep screen into a shared, simultaneous planning session for up to 4 co-op players, so the host no longer drives everything while friends watch a stream. Everyone plans at once, and each player commands their own army.

## Decisions made by the user (2026-11-10), not to be re-litigated
1. **Spending: free-for-all.** Anyone can spend the shared MP/AP/SP. There are no allowances or approvals.
2. **Research and attack target: free-for-all.** The group talks it over on Discord voice. No voting system.
3. **Units: free-for-all shared reserve.** Anyone can put units in or take them out.
4. **Up to 4 players.**
5. **3D viewer: Option A.** Drive the game's own unit inspector (`gui_multiplayer_library`) on each client for the selected unit. Until that works, use stat cards plus portraits from game data.

6. **Native UI instead of an overlay (2026-11-28).** Everything lives in the game's own UI (GUI2 + layout mod), on the host and on clients. We may freely rearrange or replace the vanilla prep screen, add our own menus and screens, and change how Conquest works to fit this design. The ImGui overlay stays only as a developer/debug panel. This **supersedes the overlay parts** of the Architecture and Roles sections below. See "Native UI design".

There's no in-game chat; voice happens on Discord.

## Native UI design (decision 6)
Reuse the game's own Conquest pieces wherever they fit, and add widgets by layout mod only where nothing fits.
- **Troop page = stage.** Stage N (1–4) *is* player N's army. The stage tabs (I, II, ...) are relabelled with the player names, and the stage CP cap is the player's cap. At battle start, stage N is spawned and transferred to player N (eOperation 0xb, proven 2026-11-28). The data mod unlocks 4 stages from battle 1. Specials/emplacements stay shared, owned by whoever stages them.
- **Shared reserve = the Veterans panel** (stage 0), unchanged.
- **Buy / research / resupply / sell / attack target** use the game's own buttons and screens.
- **New widgets (declared in the layout mod, fixed count, so no runtime widget creation):** a players strip (4 rows: name, ready state, CP used/cap), a Ready button, an activity feed (last N lines), and confirm prompts for research/sell.
- **Clients: the "mirror" prep screen.** Each client loads a synced copy of the host's campaign save (as a separate mirror save, never their own campaigns) and gets the real prep screen, including the 3D inspector. Our DLL intercepts every action on the client and sends it to the host *instead of* applying it locally. The host applies it (authoritative) and broadcasts the ordered stream of applied actions, which every client replays. A checksum per action (wallet + squad list) detects divergence. On a mismatch, the host sends a fresh save and the client reloads. Start and Save are host-only. On clients, Start becomes Ready.
- **Main menu:** our own entry point ("Co-op Conquest": host / join planning room) via the layout mod.
- Open RE questions: whether the prep-screen actions replay deterministically (✅ proven 2026-11-28), how to open the page from code with a given save, and editing tab titles.

### "Conquest MP" mode (user, 2026-11-28)
It should feel like its own game mode, not a mod bolted onto single-player Conquest:
- **A new line under MULTIPLAYER: "CONQUEST MP"** (next to the game's own multiplayer entries).
- **Its own lobby screen** in the game's style: players who joined (Steam name + avatar via the game's `AvatarView` widget), which army (stage) each one commands, ready state. The host picks or creates the campaign there.
- **Friends join straight into the prep screen** (the client mirror), not just into a waiting room.
- **Names and/or avatars on the army tabs** (the stage tabs I, II, III ...) so it's obvious whose army is whose.
- Built so far (DLL 0.7.0): MULTIPLAYER > CONQUEST MP opens the Conquest menu in MP mode; single-player Conquest stays vanilla. The MP prep screen shows a "CONQUEST MP" players strip (stage, name, CP used/cap, ready), the owner of the selected stage next to its CP counter, a READY button with room status, and an activity feed next to SAVE.

## Architecture
- **Host authoritative.** The host's game holds the real campaign, and our DLL on the host is the source of truth. Clients send *intents* (take unit X, research Y). The host validates them, applies them, and broadcasts the new state.
- **Planning room**: our own Steam connection, separate from the game's lobby, because the prep screen is single-player and the game lobby only exists after Start. The host opens it when a conquest save is loaded. Friends join from the main menu (rich presence / our lobby / invite). It persists across battles, which also fixes the need to re-invite.
- **Overlay**: Dear ImGui drawn over the game (D3D11 Present hook). On clients it's a full-screen planning view usable from the main menu.
- **Data**: unit, research and stat data comes from the game's own files on each machine. Only campaign state goes over the network.
- **Overlay-owned state** (saved as a sidecar file next to the conquest save): unit ownership (reserve vs. player), each player's troop page/stage plan, caps, ready state, activity feed.
- **Game-touching actions** (host only): buy, research, resupply, sell, write stages, stage transfer at battle start, CP limits, opening the inspector on clients. Each one has a manual fallback (the overlay tells the host what to click) until it's automated through reverse-engineering.

## Roles
| | Host | Players |
|---|---|---|
| Location | Real prep screen + overlay | Main menu + full-screen overlay |
| Sees | Everything | Everything |
| Can do | Everything players can, plus host tools | Everything in the feature list (free-for-all) |
| Changes | Applied in-game directly | Sent to the host's game, applied there, and shared with everyone |

## Prep round flow
1. Battle ends. The host's game returns to prep, and the overlay shows an after-action summary (losses, kills, veterancy, resources earned, per-player stats).
2. Everyone plans at the same time: troop pages, reserve, purchases, research, map.
3. Each player marks Ready (optional host timer / auto-start when all are ready).
4. The host presses Start. The overlay writes troop pages into stages and auto-invites the planning room to the game lobby.
5. When the battle loads, each player's stage is automatically spawned and transferred to them (Update 68 mechanism).

## Features

### Shared view (everyone)
- Strategic map: owners, adjacency, risk/reward, selected target
- Resources: MP, SP, AP, RP, battles won/played
- Research tree: unlocked, available next, RP cost; **click any unit (even unresearched) for a full unit card**
- Whole-army roster: owner, veterancy, kills, damage, missing crew, resupply cost
- Activity feed of every action ("Rob researched Crusader Mk I", "Jon put Panzer IV F1 in reserve")

### Unit cards
- Weapons, ammo loads, crew positions/seats, armor, MP/CP cost, stage limits, prerequisites, squad composition and per-soldier weapons; names and descriptions from localisation
- Portrait/icon from game files
- "View in 3D" opens the game's own inspector in that player's game (Option A, needs reverse-engineering)

### Shared reserve (central pool)
- New purchases and captured vehicles land here
- Anyone can put units in or take them out
- Each unit shows "last used by <player>" plus veterancy and repair state
- If two players take the same unit at once, the host applies the first and the other sees who got it

### Each player's troop page
- Own roster = own call-in stage for the next battle
- Own CP cap, shown live. Research (`reinforcement_stage_N`) raises everyone's cap instead of unlocking a new shared stage
- Resupply/repair own units
- Loadout templates and "same as last battle"

### Shared actions (free-for-all)
- Buy units (they land in reserve), research, resupply, sell, pick the attack target
- **Confirm prompt for research and sell** (irreversible), which guards against misclicks without needing approval
- Map pings/arrows/notes

### Readiness
- Per-player Ready, visible to all; optional timer; optional auto-start when all are ready

### Host tools
- Settings: starting cap, cap gain per research, timer, lock troop pages when everyone is ready
- Override anything, move units between players, kick from the room

### Bonus ideas
- Auto re-invite to every battle lobby
- Per-player after-action stats from save data
- Defensive prep: "Skip Preparation Time" as a ready-up

## Phasing of game-touching actions
| Action | Early (no reverse-engineering) | Later (automated) |
|---|---|---|
| View, troop pages, reserve, ready, feed | Fully works | Same |
| Buy/research/resupply/sell | Host gets a checklist of actions to click in the real UI | DLL performs them |
| Troop pages → stages | Host drags per the overlay's highlighted plan | DLL writes them |
| Stage → player in battle | On-screen reminder; host clicks "i" → transfer | Auto at battle start |
| Per-player cap via research | Overlay enforces; data mod opens 4+ stages | Plus game limits adjusted in memory |
| 3D viewer on clients | Stat card + portrait | Game's own inspector |

## Data mod (if needed)
Changes `StageUnlock` so 4 stages exist from battle 1, and adjusts `StageCP`/`GlobalMaxCP`. Everyone must install it identically (resource desync otherwise).
