# Reverse-engineering notes (build 1.0.6.7-aaa36ed4d; retargeted to 1.0.6.9-fd5c5ce0f)

**2026-11-28, patch 1.0.6.9-fd5c5ce0f (exe 23,762,944 bytes, released about 2026-11-18)**: every signature (S1–S7, UI1, UI2) and RTTI lookup still resolves uniquely. Byte-comparing GetStageCP, StageTotal, StageSquad, page show, eOperation::Init, the value setter and the spawn wrapper shows that only call, jump and RIP-relative targets moved, so the struct offsets below are unchanged. The addresses in this file are still 1.0.6.7 VAs. The 1.0.6.9 RVAs are the expected values in `tools/probe_test`. The 1.0.6.9 Ghidra project is `C:\Tools\goh_re\project_new\goh_new` (`q.sh` targets it by default; set `GOH_BUILD=old` for 1.0.6.7).

Static analysis in Ghidra (`C:\Tools\goh_re\project\goh_1067`), with the image base at `0x140000000`. Addresses are Ghidra VAs, so **RVA = VA − 0x140000000**. The DLL never hard-codes them. It finds code by **AOB signature** and classes by **RTTI name**. The addresses are listed here so you can find things in Ghidra.

How to query the project: `tools/ghidra/q.sh <out.txt> cmd...`. It runs `tools/ghidra/Query.java` headless and read-only. Commands: `str:` `strs:` `sym:` `dec:` `decsym:` `xref:` `vt:` `dis:` `bytes:`. See the file header for details. One run takes about 45 s.
Offline signature check: `build/Release/probe_test.exe C:\Tools\goh_re\bin\call_to_arms_1.0.6.7.exe` must print `0 failure(s)`. Re-run it after every game patch.

Conventions: Windows x64 `__fastcall` (rcx, rdx, r8, r9). `std::string` is MSVC (16-byte SSO buffer, size at +0x10, capacity at +0x18; heap pointer when cap > 15). `std::vector` is {begin, end, cap}. Status flags: ✅ = confirmed statically, 🧪 = needs the in-game probe to confirm, ❓ = guess.

## 0. In-game probe results (2026-11-10, DLL 0.2.0)

Every signature and RTTI lookup resolved in the live game, and all three page hooks installed (MH_OK). Confirmed:
- **Threads**: the window and Present run on one thread (t16988), but **the prep page show/hide/destroy run on a different thread (t28044)**. So the game logic/UI runs on its own thread, not the render thread. Our panel reads are therefore racy: they are SEH-guarded and fine for display, but every *call* into the game (stage/buy/spawn) and any write must be marshalled onto the logic thread. **We need a per-tick hook on that thread** (open item).
- Page vt[11] = show ✅, vt[13] = hide ✅ (fires just before the destructor when leaving to the menu), vt[0] = destructor ✅. The page **survives into the battle** (shown, not destroyed), so "in battle" must be checked first (current game ≠ null). After a battle the page is shown again with a fresh view and inspector.
- Stage caps: 5 stages, 60/80/100/120/140, specials 50, emplacements 50, GlobalMaxCP 550. The direct reads match `GetStageCP()` ✅.
- Wallet: the **view** copy is live (MP 826, SP 3, AP 1000, RP 6). The page copy was all 0 on the first open and matched the view after re-entering, so the page copy is not authoritative during prep.
- Squads: entries read correctly (name `squad_sicherung_con(ger)`, stage 1, CP 11, 9/9 alive). **Squad ids are per session**: the same squad was id 1, then id 8 after a reload. Never persist them.
- Battle: game class `.?AVeCampaignCaptureTheFlagDef@@`. Its RTTI bases are eCampaignCaptureTheFlag → eBattleZonesGame → eFlagBattleGame → eGenericCombatGame → eCompetitiveGame → eGame, so the spawn wrapper's dynamic cast succeeds. Player ids in a solo battle were 1, 2, 3 (the local player plus AI?). Battle start and end were logged on the render thread by polling.

---

## 1. Singletons and globals

| What | VA | How the DLL finds it |
|---|---|---|
| `eCampaignOptions` instance (size 0x6f8, Meyers static) | `0x1415297d0`, guard `0x141529ec8` | getter `FUN_1400d1120` = 1st CALL target in sig **S1** (+12); decode `CMP [guard]` @+0x21 and `LEA RAX,[obj]` @+0x29 |
| `eCampaignSquads` instance (Meyers static) | `0x141529ee8`, guard `0x141529f18` | getter `FUN_1400d2d10` = CALL target in sig **S2** (+3); same decode |
| `eCampaignResearch` (static) | `0x141529f90` (+0x10 = std::set/tree root) | not used yet |
| `eCampaignIngameData` (in-battle campaign state, Meyers) | `0x14153af10`, getter `FUN_1401580f0` | not used yet |
| `eCampaignManager` (static, vector of owned files at +8) | `0x1415297a0` | not used yet |
| **Current game** `Multiplayer::GamePlay::eGame*` | `0x1415a83c0` | getter `FUN_140d0f070` (`MOV RAX,[rip+X]; RET`) = CALL target in sig **S4** (+15). Setter `FUN_140d0f080` is 0x10 bytes later. Non-null ⇔ in a battle |
| MSVC guard semantics | — | guard 0 = never initialised, −1 = initialising, other = ready. **Don't call the getters ourselves**: that would construct the singleton early |

Signatures (each one unique in .text; verified by `probe_test`):
- **S1** `88 54 24 10 53 48 83 ec 20 48 8b d9 e8 ?? ?? ?? ?? 48 8b c8 e8 ?? ?? ?? ?? 4c 8b 43 20 44 8b c8` is `FUN_140103130` (squads: total staged CP). +12 calls the options getter and +20 calls StageCount.
- **S2** `40 0a f0 e8 ?? ?? ?? ?? 48 8b c8 b2 01 e8 ?? ?? ?? ?? 0f 28 c8 48 8d 8f d0 04 00 00` sits inside `FUN_140110780` (view refresh). +3 calls the squads getter.
- **S3** `4c 8b 89 48 06 00 00 4c 8b 81 50 06 00 00 4d 2b c1 49 c1 f8 02 41 3b d0 7f 09` is `GetStageCP` itself (`FUN_140192650`).
- **S4** `48 89 5c 24 08 57 48 83 ec 30 48 8b da 8b f9 e8 ?? ?? ?? ?? 48 8b c8 c7 44 24 20 00 00 00 00 4c 8d 0d` is the `SpawnStageAndTransfer` wrapper (`FUN_14042f870`).
- **S5** `48 83 ec 68 ff 15 ?? ?? ?? ?? 0f 57 c0 c7 44 24 28 e6 07 00 00` is the **logic-thread tick** `FUN_1406b2b90` (see §2a).
- **S6** `0f b6 5b 20 48 8d 05 ?? ?? ?? ?? 48 89 45 97 48 8d 4d 87 48 8d 05 ?? ?? ?? ?? 66 c7 45 8f 0b 00` sits in the spawn-button handler `FUN_1402316c0`: +4 `LEA` command channel `0x14148c060`, +0x13 `LEA` `Interface::eOperation` vtable `0x141030498` (cross-checked by RTTI), +0x2f `CALL eOperation::Init` `FUN_140b81dd0`.
- **S7** `48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b f2 48 8b d9 48 8b ce 41 8b d0 41 8b f8 e8 ?? ?? ?? ?? 84 c0 75 ?? e8` is `View::StageSquad` `FUN_14010df50`.

RTTI lookup (`mem::FindVtable`): find the type-descriptor name in .data, then the complete-object-locator in .rdata with offset 0 and a matching self-RVA, then the vtable meta pointer. Primary vtables:
`eGUI_PageDynamicCampaign` `0x14101d1e0` · `eGUI_DynamicCampaignView` `0x14100ea50` · `eGUI_MultiplayerLibrary` `0x14101c4b8` · `eCampaignTransferButton` `0x1410336e8`.

---

## 2. Game state detection (target 1)

- **Prep page** = `GUI2::eGUI_PageDynamicCampaign` (ctor `FUN_14017d2c0`, size 0x4f8, layout `/interface/layout/PageDynamicCampaign.xml`). Vtable slots:
  - `[0]` `FUN_140182110` is the scalar deleting destructor ✅. The probe hooks it to drop the pointer.
  - `[11]` `FUN_14017e0a0` is **OnShow/activate** ✅ (statically). It calls `campaign_capture_the_flag` setup, sets `view+0x1d0 = inspector` and calls inspector vt+0x248. The probe hooks it to capture the page `this`. 🧪 Confirm it fires every time the prep screen opens.
  - `[13]` `FUN_14017ed90` is probably OnHide ❓. The probe logs it.
  - `[1]` `FUN_14017e740` is the event handler: event `0x143f` closes the inspector (vt+0x250).
  - `[20]` `FUN_14017d4f0` binds widgets.
- **Page fields**: +0x140 `eCampaignSaveInfo` (copy), +0x438 `eGUI_DynamicCampaignView*` ("overview"), +0x448 `eGUI_MultiplayerLibrary*` ("inspector"), +0x458 `btn_next_map`, +0x468 `btn_coop`, +0x478 `btn_save`, +0x488 `btn_open_progress`, +0x498 `btn_start` (widget refs, 0x10 each).
- **Battle**: current-game global non-null (see §1). The setter `FUN_140d0f080` is called from `FUN_140c72330` and `FUN_140c72460` (game create/destroy). The probe polls the global each frame and logs transitions. For a conquest battle, `ClassNameOf(game)` should be `.?AVeCampaignCaptureTheFlag@GamePlay@Multiplayer@@` 🧪.
- `eGame` +0x160/+0x168 is `std::vector<Player*>`. `Player+4` = uint8 player id (valid < 0x12), `Player+0` = int (compared with `game[0x28]+0x134`, probably the local/host player key ❓). `game+0x140 → +0x328` is a bool flag (unknown).

## 2a. Threads and the logic tick

- The game logic and GUI run in `Core::eMainThread` (an `eTaskThread::eTask`). Its `Run` is `FUN_14057b750`: the frame loop, which posts `cmFramePrepare` (0x16), `cmFrameStart` (0x17), `cmFrameRoEnd`, `cmFrameRwStart`, `cmFrameEnd`, `cmFrameFinallyRender` and `cmFrameFinallyQuant` through the event dispatcher `FUN_1406532b0(event, 0)`. Rendering and the window run on a different thread.
- **Tick hook**: `FUN_1406b2b90` (sig S5) is called exactly once per frame at the top of that loop, and only from there. It runs `SteamAPI_RunCallbacks()` and then posts `cmSteamProcessCallbacks` (0x7e6). The DLL hooks it, calls the original first, then drains a work queue. **All game calls go through this queue.**
- Consequence for stage 3: Steam callbacks registered with `SteamAPI_RegisterCallback` fire on the logic thread, inside this function.
- Battle simulation: `Multiplayer::eMultiplayerGameThreadManager` ("mp_game", `GameThreadStart` `FUN_14053b060`, scheduler `FUN_14053a790` "ScheduleQuants", exec `FUN_14053aca0`) runs quants for the multiplayer game. This is not a general task queue, so we don't use it.

## 2b. Battle players ↔ Steam accounts

- `eGame+0x160` is a vector of player objects (`+0` int key, `+4` u8 id). Statically we couldn't find where the SteamID lives, so probe 0.3 finds it at runtime. ~5 s into each battle it logs each player's RTTI class and first 0x40 bytes, searches the object (0x800 bytes) and every pointer member (0x200 bytes each) for the local SteamID (from `SteamAPI_SteamUser_v021` → `ISteamUser_GetSteamID`), and logs any offset it finds (`game:     own SteamID at ...`). 🧪 A solo battle is enough to find the offset; a co-op battle confirms the other players.

## 3. Campaign data model

### eCampaignSaveInfo (ctor `FUN_1400f1cc0`, (de)serialiser `FUN_1400f1ea0` for the save's `status` file)
+0x08 int `version` · +0x38 str `gameVersion` · +0x58 `timestamp` · +0x80 str `name`? · +0xa0 `army` · +0x100 `enemyArmy` · +0x160 `difficulty` · +0x218 int `duration` · +0x21c int `resources` · +0x220 `fogofwar` · +0x224 `manualControlMode` · +0x228 str `selectedMapPoint` · +0x248 `attacking` · +0x250 str `region` · +0x270 int `wonGames` · +0x274 int `playedGames` · +0x278 seed/randomizer · +0x2b0 vector<str 0x20> `unlockedResearch` · +0x2c8 vector<MapPoint 0x210> `mapPoints` · +0x2e0 vector<0x30> `history` · `roundsHistory`.
- **+0x1c0 `eCampaignWallet`**: vtable, then +0x48 **float MP**, +0x4c SP, +0x50 AP, +0x54 RP (serialised under the save keys mp/sp/ap/rp). Wallet maths: `FUN_1400e20b0` = cost ≤ wallet (all 4 components), `FUN_1400e2250` = wallet −= cost.
- Live copies: **view+0x1d8** (the one buy/research edits, so the wallet is at view+0x3e0) and page+0x140 (wallet at page+0x348). 🧪 Which one the game saves from.

### eCampaignOptions (economy config, filled by `FUN_140191a50(opts, ?, resources, duration, ...)` → `FUN_140193230` parses `/set/dynamic_campaign/resources_{low,standard,high,very_high}.set`, `FUN_140195250` parses `duration_*.set`)
+0x370 int GlobalMaxCP · **+0x648 std::vector<int> StageCP** (one entry per stage; the count is the number of stages) · +0x660 int SpecialCP · +0x664 int EmplacementCP. Other keys (sellfactor, scavengedvehiclesellfactor, resupplycost, ...) are also parsed in `FUN_140193230`.
- `FUN_1401925f0(opts)` = stage count N. `FUN_140192610` = N+1 (the specials stage index). `FUN_140192630` = N+2 (the emplacements index).
- **`GetStageCP(opts, stage)` = `FUN_140192650`** (sig S3): stage 1..N → `StageCP[stage-1]`, N+1 → SpecialCP, N+2 → EmplacementCP, else 0. Callers: CanStage `FUN_1400fe020`, `FUN_1400fe5d0`, UI `FUN_140113470` / `FUN_14017f5a0`, `FUN_14042ff10` (in-battle). **This is the hook point for per-player caps (stage 6)**: hook it and return the player's cap, or write the vector.

### eCampaignSquads (all owned units; serialiser `FUN_140103f10` writes `CampaignSquads`, loader `FUN_140103990`)
- +0x18/+0x20 `std::vector<CampaignSquad>`, stride **0x108**.
- CampaignSquad: +0x00 int **squad id** · +0x2c bool (resupply cost cached) · +0x30 float[4] cached resupply cost · **+0x68 int stage** (0 = reserve, 1..5 = `stage_N`, 6 = `stage_specials`, 7 = `stage_emplacements`; really N+1 and N+2) · **+0x70 UnitDef*** · +0x90/+0x98 `std::vector<int>` member entity ids (−1 = dead/empty).
- UnitDef (conquest purchasable entry): +0x48 std::string name (e.g. `cruiser_mk1`) · **+0x3c0 float CP** · +0x888 std::string (compared with the current army/faction string at `0x1415a7f50`, which marks a captured/foreign unit ❓) · +0x898 used as "has X" in `FUN_140101980`.
- Helpers: `FUN_1401037d0(squads, &id)` find by id · `FUN_140103620(squads, &id, stage)` **SetStage (raw write, no checks)** · `FUN_1401031b0(squads, stage)` = Σ CP in a stage · `FUN_140103130(squads, bool)` = Σ CP staged · `FUN_140103400` = Σ CP of alive members ×10 (the in-battle value?) · `FUN_140103830(squads)` = &vector.

## 4. Prep-screen actions (target 4 + 5)

All of these live in `GUI2::eGUI_DynamicCampaignView` (`this` = view):
- **Stage a squad**: `FUN_14010df50(view, &squadId, stage)`. It calls `CanStage FUN_1400fe020(&squadId, stage)` (research `reinforcement_stage_%d` unlocked via `FUN_1400da7d0(research, n)`, cap check `used + unitCP ≤ GetStageCP`). Then `SetStage`, then refreshes the UI. Returns bool. Stage 0 = unstage.
- **Buy unit**: `FUN_14010de70(view, unitDef?, stage)`. It checks affordability `FUN_1400fe330(def, wallet)`, creates the squad `FUN_1400fe7a0(&out, def, view+0x278)`, does wallet −= cost, then stages it if stage ≠ 0 (and refunds on failure).
- **Buy research**: `FUN_14010de00(view, researchItem, key)`. If `cost(item+4) ≤ wallet`, wallet −= cost and `FUN_1400f37b0(view+0x1d8, key)` (adds to unlockedResearch).
- **Resupply squad**: `FUN_1400fea00(squad, wallet)` computes the cost (`FUN_1400ff6b0` + `FUN_1400ff1c0`), pays, `FUN_1401003c0` refills, then re-checks the stage. **Resupply all**: `FUN_1400fec10(wallet)`.
- View event handler `FUN_14010b1d0` (switch on `event+8`): 7 = ?, 8 = tab switch (reinforcements/airstrikes/emplacements), **9 = buy** the selected shop portrait (`FUN_1400fe330` affordable, `FUN_1400fe7a0` create, wallet −= cost), **10 = resupply all** (`FUN_1400fec10`), **0xb = resupply selected** (`FUN_1400fea00`), **0xc = stage selected** into the stage chosen in the stage selector (`FUN_14010df50`), **0xd = sell selected** (`FUN_14010e070`), **0xe = unstage all** of the selected stage (`FUN_140103650(squads, stage)`: sets every squad's stage to 0), **0xf = unstage selected** (`FUN_14010df50(view, id, 0)`), 0x10 = stage-tab refresh, 0x11 = close.
- **Sell**: `FUN_14010e070(view, &squadId)` → `FUN_1400fe9b0(&refund, &squadId)` (`FUN_1400fedc0` computes the refund, `FUN_1401036e0(squads, &id)` **removes the squad**) → `FUN_1400e2200(wallet, refund)` (wallet += refund) → reselects a neighbour portrait and refreshes the UI.
- The view's per-frame refresh is `FUN_140110780` (vt[2] `FUN_14010d3e0`).
- ⚠ These mutate GUI-owned state and refresh widgets. Call them **only on the game logic/UI thread** (NOT the render thread our Present hook runs on; see §0) and only while the page is open.

## 5. Spawn & transfer stage to player (target 3, Update 68)

- **`FUN_14042f870(int stage, uint8* playerId)`** (sig S4) gets the current game, RTTI-casts it to `eCampaignCaptureTheFlag` and calls **`FUN_14042a130(game, stage, &playerId)`** (mp_game_campaign.cpp).
  - It returns early unless `FUN_1400d2560(ingameData, stage)` succeeds. That inserts the stage into the set of spawned stages, so **each stage spawns once per battle**.
  - A player id ≥ 0x12 means the host's own player.
  - It spawns every squad whose +0x68 == stage, then calls **`Transfer FUN_140d0a380(game, std::vector<uint16> entityIds, uint16* ?, uint8* playerId)`** (mp_game.cpp, asserts "Invalid player id to transfer"), then deducts the CP sum from `*game[0x8e]` and raises a `cmSC_CampaignEvent`.
- It is dispatched from the scene-command handler `FUN_140b81ae0` case **0xb** (`cmd+0x24` stage, `cmd+0x30` player) and from `FUN_140b82c80`.
- Generic in-battle "transfer selected units" (not stage based): `eCampaignTransferButton` (`FUN_14023d1c0`, event 9 = player picked) → `FUN_14023c5e0` collects selected unit ids → `FUN_140c72cc0(gameClient, ids, ?, player)` sends net message **0x2e** → host `FUN_140c75a70` → `Transfer`.
- **How the game's own button does it (use this path)**: the in-battle stage "i" button is `GUI2::SceneUI::eGUI_GC_CampaignSpawnButton`, handled by `FUN_1402316c0`. Event 9 (player picked in the dropdown) and event 7/8 (spawn for yourself) **do not call the spawn directly**. They build an **`Interface::eOperation`** player command and send it:
  - Layout (0x40 bytes): +0x00 vtable `0x141030498` · +0x08 u8 op kind (**0xb = spawn campaign stage**) · +0x09 u8 sender (filled on receipt) · +0x10 command channel `0x14148c060` · +0x18 u16 presence mask (1:+0x1c, 2:+0x20, **4:+0x24 stage**, 8:+0x28, 0x10:+0x2c, **0x20:+0x30 u8 player**, 0x40:+0x34 vec3) · `Init FUN_140b81dd0` clears the mask/fields and sets +0x2c = −1 and the vec3 default.
  - Send = `op->vtable[0]` (`FUN_1401ebda0`) → `FUN_140b77670(channel, op)`: it serialises `{local player, kind, op[+8], payload}` into the channel's outgoing command stream (`vt[4] FUN_140b81e10` writes only the masked fields).
  - Receive/execute: `FUN_140b77ab0` → `FUN_140b77f70(cmd, ...)`, command type 4 = eOperation (`FUN_140b81ef0` deserialise) → `FUN_140b81ae0` → case 0xb → `FUN_14042f870(stage, &player)`. Other command types: 1 eControl, 2 eManual, 3 eInventory, 5 eSelect.
  - The probe's "Spawn stage" button builds exactly this op (mask 4, plus 0x20 when a player id is given).
- **Plan for stage 6**: at battle start, on the host's logic thread, send one eOperation 0xb per player (their stage, their player id). Each stage spawns only once per battle. The player ids come from `eGame+0x160` (`Player+4`); see §2b for the SteamID mapping.

## 6. Unit inspector (target 6)

- `GUI2::eGUI_MultiplayerLibrary` (layout `/interface/layout/views/MultiplayerLibraryView.xml`) is created inside the page as widget `inspector` (page+0x448). The view keeps it at view+0x1d0.
- **`FUN_140178980(inspector, int* squadId)`** shows an owned squad (it reads the squad, its veterancy and its members).
- **`FUN_1401796c0(inspector, UnitDef*)`** shows a shop (reinforcement) unit.
- Inspector vt+0x248 = activate and vt+0x250 = hide. `FUN_140281e60(inspector, std::string)` is probably an army/filter setter ❓.
- ❗ On clients there is no prep page, so there's no inspector instance. Options: (a) create the page off-screen on clients, (b) open the game's main-menu library (`GUI2::eGUI_Library` / `eMultiplayerLibrary`, `GUI2::eLibraryData` singleton) for that unit, or (c) our own stat cards (stage 5 fallback). This needs runtime experiments.

## 7. Co-op lobby (target 7)

- The game uses **Steam matchmaking lobbies**: `ISteamMatchmaking` "SteamMatchMaking009", `Multiplayer::eSteamLobby`, `eSteamMMServer` / `eSteamMMClient`, `eSteamLobbyRequest`, plus `GameLobbyJoinRequested` and the `connect_lobby` launch argument.
- `eSteamLobby` (ctor `FUN_140599a70`): +0x10 **CSteamID lobby** (uint64), +0x18 bool valid. Create = matchmaking vt+0x68 `CreateLobby(type, max)` (`FUN_140599d40`). Join = vt+0x70 `JoinLobby` (`FUN_140599dd0`). OnCreated `FUN_14059a4d0` (vt[6]) and OnEntered `FUN_14059a540` (vt[7]) store the id and post `cmLobbyCreated` (0x82b) / `cmLobbyEntered` (0x82e). The log strings `eSteamLobby::OnLobbyCreated code=%d id=%lld` go to the game's own log.
- **Auto-invite (stage 6)**: capture the lobby id (hook eSteamLobby vt[6]/vt[7], or listen for LobbyEnter_t ourselves). Then `ISteamMatchmaking::InviteUserToLobby(lobby, friend)`. The game handles invites through `Steam::eSteamInvites` (`OnInviteRecieved`, `OnLobbyDataUpdated`).
- Planning room (stage 3): still prefer **SteamNetworkingMessages + rich presence** over a second lobby, so we never clash with the game's lobby.

## 8. Status of the stage 4 targets / remaining questions
1. State detection ✅ (in-game). 2. Stage caps ✅ (in-game). 3. Spawn+transfer ✅ statically: the eOperation path; 🧪 probe 0.3 "Spawn stage" button. 4. Staging/reserve ✅ statically; 🧪 probe 0.3 "Stage squad via game". 5. Buy/research/resupply/sell ✅ statically (§4). 6. Inspector ✅ on the host; ❗ clients have no inspector instance (stage 5 decides: off-screen page, main-menu library or our own cards). 7. Lobby ✅ (Steam lobby, id at `eSteamLobby+0x10`).
- Logic-thread tick ✅ statically (S5); 🧪 probe 0.3 logs `logic tick running on thread N`, which should equal the thread of the page show hook.
- Player ↔ SteamID: ✅ in-game (solo battle): the local SteamID is a uint64 at **`Player+0x1a8`** (§2b). 🧪 Confirm for remote players in co-op.
- Unknown: the meaning of `Player+0` (key) and `game[0x28]+0x134` (the local/host player key?); what `eCampaignCaptureTheFlagDef` (Def) adds over the base (defensive missions?); whether client peers also execute op 0xb, or only the server does (it doesn't matter for us: the host sends).

## 9. GUI2 widget toolkit (native UI integration)
Layouts (`/interface/layout/**.xml`, Digitalmindsoft xmllayout) only position widgets. The schema's `action` attribute exists only on in-battle action-bar items (`gc_cp_*` hotkey commands), and `enableif` is a visibility condition (`game.multiplayer`, `game.campaign and gameclient.master`, ...). **All behaviour is C++**, but the C++ side is generic enough to drive from our DLL:
- **Find a child by id** ✅: `dialog->vt[0x1e0/8](dialog, const std::string* id)` returns an `eDialog*` (recursive). The view then `__RTDynamicCast`s (`FUN_140f1c498`) to the expected class and stores it in a weak-ref slot (`{ptr, next}` linked into `widget+0x18`, lock at `+0x20`). Typed wrappers: `FUN_140111e10` (eResourceButton), `FUN_1400dfd40` (eFrameButton), `FUN_1400ccae0` (eStaticText?).
- **Subscribe a click** ✅: `FUN_140aa4240(widget, listener, 7, code)` (sig UI1). Before subscribing a button the view does `*(u8*)(btn+0x180) |= 1`. Clicks then arrive at the listener's event handler as `event+8 == code`.
- **View event handler** ✅: `FUN_14010b1d0(view, event)` (sig UI2) `switch(event+8)` covers 7..0x11 (§4). Anything else is ignored, so **0x40+ is free for us**.
- **Set text** ✅: `widget->vt[0xc8/8](widget, const std::string*)`. The view's animated number labels (`FUN_140110e80`, value at +0x18, widget at +0x28) format a float through a bound `std::function<string(float)>` and then call this slot.
- Slots unchanged in 1.0.6.9: the view init still makes 9 `vt+0x1e0` calls and 7 `or byte [reg+0x180],1`, and the value setter has one `vt+0xc8` call.
- **Layout mods** ✅ (template readme): local mods live in `<game>\mods\<name>\` (name `[a-zA-Z_]+`) with `mod.info` + `resource\...`, overriding pak paths (`resource\interface\layout\views\DynamicCampaignOverview.xml`). They must be enabled in the game's mod options, and MP needs identical mod lists on every machine.
- ✅ (in-game 2026-11-28) DLL 0.4.0 spike: the `mod\goh_coop` layout adds `FrameButton goh_coop_test` + `StaticText goh_coop_status` to the stage panel's bottom bar. The logic tick binds them once per view and the view event hook handles code 0x40 by rewriting the label.
- Open: creating widgets at runtime (lists of per-player rows, portraits); how the page is opened (`FUN_14017d2c0` loads the layout; `_Binder<eGUI_PageDynamicCampaign, eCampaignInitData>`), which matters for a client "mirror" prep page loaded from a synced save copy.

## 10. Prep-screen action layer (stage 5 intents; 1.0.6.9 RVAs, 1.0.6.7 VA in brackets)
Every prep-screen action, whether from a button or a drag-and-drop, funnels into these. All run on the logic thread. `view` = `eGUI_DynamicCampaignView`, wallet = `view+0x3e0` (4 floats).
- **BuyAndStage** `0x1125b0` [`14010de70`] `bool(view, def, stage)`: CanAfford(def, wallet) → CreateSquad(def) → wallet −= cost → if stage ≠ 0, StageSquad, and on failure it sells the squad again and restores the wallet. stage 0 = buy into reserve. The **Buy button (view event 9) inlines** the same steps instead of calling it, so the DLL records that case in its view-event hook (selected portrait `view+0x9e0` → `eGUI_ReinforcementsPortrait+0x2e8` = def).
- **StageSquad** `0x112690` (S7) `bool(view, const int* id, int stage)`: also every drag-and-drop (`FUN_1400ef6a0` and siblings), and UNDEPLOY (event 0xf, stage 0).
- **SellSquad** `0x1127b0` [`14010e070`] `(view, const int* id)`: DISMISS (event 0xd). Return value is garbage.
- **ResupplySquad** `0x103a80` [`1400fea00`] `(const int* id, wallet*)`, **ResupplyAll** `0x103c90` [`1400fec10`] `(wallet*)`, **UnstageAll** `0x1086d0` [`140103650`] `(squads, stage)`.
- **Research** `0x112540` `bool(view, item, const std::string* key)` (cost at `item+4`; appends key to `saveinfo+0x2b0` vector<string>). The tree node handler **`0x0e1a50`** [`1400dec70`] `(researchView, node)` calls it with `node[0x5c]`, `node+0x58` (key) and then updates the node state. Recorded, not replayed yet.
- **Unit def by name** ✅: `key = FUN_140564f30(key, const std::string* name)` (0x60-byte stack object), `def = FUN_140d50d20(&key)`, `FUN_140565010(&key)` (= ctor + 0xe0) [`140556400` / `140d340d0` / `1405564e0`]. That's how the CampaignSquads loader resolves `{"single_officer(ger)" "stage_1" ...}`. Defs are **reallocated on every campaign load**.
- **Squad ids are per session** ✅: the counter keeps running across loads in one process (a bought squad got id 22 in a 7-squad army), and every machine numbers differently. **Address squads by their position in `eCampaignSquads`** instead: buy appends, sell removes, staging doesn't reorder.
- `StageSquad` with a nonexistent id crashes (`FUN_140106a00` reads `squad->def->+0x898`), so always validate before calling.
- ✅ **Determinism (2026-11-28, solo)**: recorded undeploy, sell and buy on the prep screen, wrote them to `intents.txt` (index/name, no ids or pointers), restarted the game, loaded the same save and replayed. All 3 state checksums (wallet in cents, research count, squads in list order: stage, unit name, alive members) **matched**. The game UI showed the replayed result.

## 11. Pages, menus and navigation (1.0.6.9 VAs)
- **Navigate to a page by name** ✅: `FUN_140349e40(PageManager(), const std::string* name, int mode, std::function<...>* init)`, with `PageManager = FUN_140171ae0()` and `init` a 0x40-byte MSVC `std::function` (impl pointer at +0x38; null = empty). Names in the exe: `page_main`, `page_singleplayer`, `page_dynamic_campaign`, `page_session_list`, `page_session_list_lan`, `page_session_create`, `page_multiplayer_ranked`, `page_lobby_lookup`, `page_lobby_connect`, `page_game_connect`, `page_load_popup`, `page_save_popup`, `page_back`, ... (full list via `strs:page_`).
- **MULTIPLAYER menu** (`PageMultiplayer.xml`, class `GUI2::eGUI_PageMultiplayer`, vtable `14107b618`): plain layout `LargeFrameButton`s `btn_training_game` (commented out) / `btn_skirmish_game` / `btn_custom_game` / `btn_local_game` in FlowPanel `menu_multiplayer_content`. Bound in vt[20] `FUN_14034fd70`: FindChild on the **page root `page+0x58`** (same as the prep page), cast to `eButton`, subscribe `(btn, *(page+0x60), 7, code)` with codes 0x15–0x19. The listener `page+0x60` is a secondary base (vtable `14107b6e8`) whose `[1]` = **`FUN_140350230`** handles them: `if (event+8 == 0x15) navigate("page_multiplayer_ranked", 1)`, 0x16 → `page_session_list`, 0x17 → `page_session_list_lan`, ... A **"CONQUEST MP" button** = layout entry + DLL subscribe with a free code + hook `FUN_140350230`.
- **Prep page creation** ✅: `FUN_140186eb0(const eCampaignInitData&)` allocates `eGUI_PageDynamicCampaign` (0x4f8), constructs it (`FUN_140184330`), registers it (`FUN_14034a8b0`), and binds `page->Init(initData)` (`LAB_140186520`) into the std::function. Its only caller is the **Create Conquest** menu `FUN_1400ccd50`, which fills: a name string, 3 key objects (army/enemy/...), a key list (enabled options), difficulty, resources, fog flag, 3, and a string from `param_1[0x38]`.
- **Back to the prep page** (after a battle / after loading?): `FUN_140177670` = `FUN_140351a20(); navigate("page_dynamic_campaign", 2, empty)`. 🧪 Whether Load Conquest uses this path (load save into the singletons, then navigate) is the next thing to confirm for the client mirror.
- Prep page binding for our widgets: view widgets via `view->FindChild` (vt+0x1e0); page widgets via `*(page+0x58)` (the root, an `eStackPanel`). Calling vt+0x1e0 on the page object itself is NOT FindChild and crashes (2026-11-28).
- Stage tabs: `eDraggableTabPanel` at `view+0x978`. Selected index at +0x188, entries at +0x170 (stride 0x58, content widget at +0x48, stage number at `content+0x1c4`). The tab header buttons (pictures from `/interface/skin/game/button/stages`) are not mapped yet; that's needed for names/avatars on the tabs. Per-stage background `/interface/pages/main/dynamic_campaign/stage_background_<n>` and the empty-stage hint `main_menu2/dynamic_campaign/hint_stage` are set in `FUN_140115000`.
- ✅ **Conquest MP entry (DLL 0.7.0, in-game 2026-11-28)**: the layout mod adds `LargeFrameButton btn_conquest_mp` (localized via `mods/goh_coop/localizations/default/interface/text/main.pot`, gettext msgctxt keys `goh_coop/multiplayer/conquest_mp[_desc]`). The hook on MULTIPLAYER bind vt[20] subscribes it to `*(page+0x60)` with code 0x40, and the hook on `FUN_140350230` catches 0x40 → `navigate("page_singleplayer", 1)` + mode flag. The `eGUI_PageSingleplayer` vt[11] (show) hook remembers the page, and once its menu stack (`+0xf8` vector<unique_ptr<eMenu>>) is non-empty the DLL pushes a new `eMenuDynamicCampaign` (game `new(0x68)`, zeroed, [0]=vtable, [1]=host) with `FUN_140351730(host, &ptr)`, exactly like the single-player menu's Conquest entry (lambda `FUN_140177b30`: new at +0x16, LEA vtable at +0x52, push at +0x77). The page manager getter is the CALL before the first `CALL navigate` in `FUN_140350230` (= `FUN_140171ae0`). `SetVisible(widget, bool)` = `FUN_1400ed4f0` (visible/enabled bits at `widget+0x48`, then vt[5]/vt[6]) hides our prep-screen widgets outside Conquest MP.
- ✅ **Localization**: `entry = FUN_140485cd0(const char* key)`, `const std::string* text = FUN_140506df0(entry)` (returns `*(entry+0x50)`, UTF-8 with inline markup like `<c(A5A095)>(2)</c>`). The DLL finds the getter as the X in `CALL locEntry; MOV RCX,RAX; CALL X` (8 call sites agree). Unit names: `desc/squad/<unit>` for infantry, `desc/entity/<unit>` for guns, vehicles and crates (from `localizations/default.pak`). ✅ in-game: the feed shows "(2) Rifle squad".
- **Stage tab entries** ✅ (runtime dump): `+0x00` std::string name (`stage1`..`stage5`, `airstrike`), `+0x20` std::string (34 chars, probably the tab picture resource), `+0x40` **`eDraggableTabButton`** (header), `+0x48` `eCampaignStagePanel` (content). `eDialog` vt[25] (+0xc8) = `FUN_1400d4240` SetText is shared by every widget class, so it's safe on the tab button, but **the tab button doesn't draw text** (picture only). Names/avatars on the tabs need per-player tab pictures (swap the resource at `+0x20`?) or an overlay widget. Open.

## 12. Conquest MP additions (0.15.x, 1.0.6.9 VAs)
- **SV1 save** `FUN_140112400(view)`: the Save/YES path (campaign manager save of view+0x1d8, then a dirty-hash reset). Used once to give a fresh campaign a .sav before hosting.
- **Page bottom buttons** (refs at page+0x458..0x498): `btn_next_map` is only the battle-location preview popup. `btn_open_progress` = **SELECT CAMPAIGN**, which opens the Operation Map (`FUN_140113d10`: `FUN_1400db500` then view event 0x13). `btn_start` (+0x498) is hidden at bind; the page swaps SELECT CAMPAIGN for START when it gets view event 0x13 (page listener codes: 0x12→0x15, 0x13→0x16). Widget flags +0x48: bit 0x2 visible, 0x4 enabled (vt+0x30 applies).
- **Battle mode** byte page+0x4e8 (0 single, 1 coop); page vt[5] `FUN_140185290` redraws `btn_coop`.
- **Operation Map** `GUI2::eCampaignMap` (vt 0x141028270, ctor `FUN_1400d9b60(mem, dialog, view)`, layout DynamicCampaignMap.xml): view at +0x1d0, initial point +0x1d8, selected point +0x1e0, confirmed flag +0x1c0. Event handler vt[34] `FUN_1400da720`: event 7 = point click (selectable if `*(point+0x1f8)+0x1e8`), 8 = CONFIRM. Teardown vt[62] `FUN_1400da4c0` calls **`FUN_140112b30(view, point)`** when confirmed and changed: view+0x400 = point name (point+0x58, e.g. `point_2_3`), preview picture from `*(point+0x1f8)+0x1c8` (e.g. `camo`) via `FUN_140289920(view+0x1d0)`, then view event 0x12. It only reads the point, so a stand-in point replays a pick (our NextMap intent; also fire 0x13 so START appears).
- **eProgressBar** fill color: dword at +0x1b0, ARGB; the layout `color` string is RRGGBBAA. Our player-color rings use it. `BackgroundPanel backgroundColor` is in the schema but does nothing in this build.
- **Research refresh**: tree vt[20] `FUN_1400e1ae0`; view event 8 re-lists the current tab.
- **Steam invites**: `FUN_1406c2d50(eSteamInvites, &lobby)` = join request (RequestLobbyData, pending set +0x30); `FUN_1406c3240` moves it to the ready set +0x40 ("Lobby data received"). All join paths (LobbyInvite_t callback, `+connect_lobby` via vt[1] `FUN_1406c2bb0`, friend UI event 0xb) go through it. eSteamInvites lives at Steam services (global 0x1414a5780)+0x70, which nothing reads directly; the ready-set consumer is still unknown. **Night 7 friend log: on "Lobby invite received" the game joined by itself within the same second** (closed page_dynamic_campaign, page_online, page_session_list, genereic_status_dialog = connecting). A second round needed a manual accept; get those logs to see what differed (state, or the invite came through the Steam overlay rather than InviteUserToLobby).
