// Lost Planet 2 specific mods, enabled from the "mods" section of the configuration.
#pragma once

#include <stdint.h>

#include <string>
#include <functional>
#include <vector>

struct ImFont; // Dear ImGui (ui.cpp)

namespace xls::mods {

// Called from DllMain. Starts a worker that loads the plugin mods and waits for SteamStub to
// decrypt the game's code to apply the mod-support patches.
void Start();
// The game builds the per-build address tables list, in this order: the Steam exes (1.000) LP2DX11, LP2DX9, then
// the disc exes (1.100) LP2DX11, LP2DX9 (even = DX11). BuildName(i) for log lines.
const int kBuildCount = 4;
const char* BuildName(int build);
// Which of those this game is (-1: unknown): DX11 / DX9 from the exe's name, Steam / disc from its version string
// (" 1.000" / " 1.100" in .rdata). Hooks use their table's row for it.
int GameBuild();
void CrashLogInstall(); // logs faults (module + offset, registers, call trail) to the xlive log
void MemoryArcOpened(const wchar_t* path); // the game opened this .arc: its contents count toward "files loaded"
void MemoryLogNow(const char* why); // address space free / largest block / limit to the log
void* CountedMalloc(size_t size);     // malloc / free counted as this DLL's own memory (the memory log's "own allocations")
void CountedFree(void* p);

// Keeps the drawing thread count within the buffers the game made at start-up (threads.cpp).
void ThreadsInstall(unsigned char* base);

// Hooks the game's file opens so files in enabled mod folders replace the game's own
// (mods/<name>/nativePC/... overrides <game>/nativePC/...). Called from DllMain.
void OverlayInstall();
// ui.cpp frame watch: frames much slower than the running average are logged with the time our hooks took in them
// (a CostScope at the top of a hook adds its time; scopes can nest: think includes the routing it calls).
enum CostKind { kCostThink, kCostRoute, kCostPath, kCostHit, kCostRadar, kCostKinds };
void CostAdd(int kind, int64_t ticks);
int64_t CostNow();
struct CostScope {
	int kind;
	int64_t at;
	explicit CostScope(int k) : kind(k), at(CostNow()) {}
	~CostScope() { CostAdd(kind, CostNow() - at); }
};
// ui.cpp: our own UI drawn over the game each frame (Dear ImGui). A layer draws with ImGui (width, height = the back
// buffer); none draws anything unless it chooses to. UiFont: our normal and large fonts (nullptr before the first frame).
using UiDrawFn = void (*)(float width, float height);
void UiEarly(); // hooks the game's D3D create import once it is filled in (call from start-up on)
void UiInstall(int build);
void UiAddLayer(const char* name, UiDrawFn draw);
uint32_t UiPresents(); // the game's presents seen so far (diagnostics)
uint32_t UiFrames();   // overlay frames drawn so far
::ImFont* UiFont(bool large);
::ImFont* UiFontNamed(const char* name, bool large); // a font this PC has (ModCache\fonts.txt), loaded on first ask; ours until then
// lives.cpp: each match slot's life state, as rules.cpp reports it, and what follows from it (who an out player watches,
// what the overlay tells the player). LivesMatch: called every battle HUD frame. LivesPickWatch: dir 0 keeps a still
// watchable current one; -1 / 1 step; -1 for nobody.
enum class LifeState { None, Alive, Dead, Out, Held };
void LivesInstall();
void LivesReport(int slot, LifeState state, int team, int respawnsLeft, const char* name);
void LivesMatch(int local, bool survival, bool teams);
void LivesReset();
LifeState LivesState(int slot);
int LivesTeam(int slot);
int LivesPickWatch(int self, int current, int dir);
void LivesWatching(int slot);
void LivesTick(); // every battle HUD frame, game thread, after the reports: modes' logic (the Arena test for now)
// On-screen messages (overlay): style 0 banner (middle), 1 top line, 2 under the HUD; colour 0xRRGGBB; slot -1 everyone
// on this PC's screen, else only when that slot is the local player.
void LivesMessage(const char* text, int style, uint32_t rgb, float seconds, int slot = -1);
// rules.cpp: held players (out of play, not out of the match) and releasing them at a point (pos cm, yaw degrees as
// CharacterTeleport; pos null: where the game spawns them)
void RulesHold(int slot, bool hold);
bool RulesHeld(int slot);
void RulesRelease(int slot, const float* pos, float yaw);
// scripts.cpp: the map's script markers matching a name / wildcard: x, y, z (cm, floor centre), yaw; how many found
int ScriptMarkerFind(const char* pattern, float (*out)[4], int max);
// Extra online map slots declared by mod.json files (maps.cpp). MapsWanted loads them;
// MapsTryInstall patches the game once its code is decrypted and returns true when done.
bool MapsWanted();
bool MapsTryInstall(unsigned char* base);
void MapsPatchPickers(unsigned char* base);
// Extra match rules (rules.cpp): unlimited ammo / grenades. The host's apply in its lobby.
void RulesInstall(unsigned char* base);
void GravityInstall(unsigned char* base); // map packages' gravity (gravity.cpp)
// Map packages' post-process volumes (post.cpp): PostSetMap at area load (null: not ours); the map's own colour
// filter grades them.
struct MapPhysics;
void PostInstall(unsigned char* base);
void PostSetMap(const MapPhysics* physics);
// Map packages' water volumes (water.cpp): the game's water lookups redirected; WaterSetMap at area load (null: not ours).
void WaterInstall(unsigned char* base);
// Live create-match pictures (mappics.cpp): rTexture file data for slot index k (0: 13, 1: 14) into its loaded picture.
void MapPicsInstall(unsigned char* base);
void MapPicsUpdate(int k, const std::vector<uint8_t>& rtexture);
// The create-match Flash (id221) given pictures for the mod slots' frames (thumbflash.cpp): 1 patched, 0 already, -1 not the stock layout.
int ThumbsPatchMenuFlash(std::vector<uint8_t>* gfx);
void WaterSetMap(const MapPhysics* physics);
// Map packages' sound emitters (sounds.cpp): SoundsSetMap at area load (null: not ours), SoundsFrame every frame (HudUpdate).
void SoundsInstall(unsigned char* base);
void SoundsSetMap(const MapPhysics* physics);
void SoundsFrame();
// Map packages' damage volumes (damage.cpp): the game's slip damage with our values; DamageSetMap at area load (null:
// not ours), DamageCharacter from the per-character update (gravity.cpp).
void DamageInstall(unsigned char* base);
void DamageSetMap(const MapPhysics* physics);
void DamageCharacter(unsigned char* character);
// A character's health and T-Eng (damage.cpp); false when not known yet.
struct CharacterVitals {
	float life, lifeMax, energy, energyMax;
};
bool CharacterStats(const unsigned char* character, CharacterVitals* out);
void CharacterDamage(unsigned char* character, float amount);    // the game's damage (deaths, kill feed, network)
void CharacterAddEnergy(unsigned char* character, float amount); // T-Eng, kept within 0..its maximum
// A character / VS moved without collision drag (all four position copies) and, euler not null, turned as the set
// spawner turns units (radians, x pitch / y yaw / z roll as the game's SetAngle takes them).
void CharacterPlace(unsigned char* character, const float pos[3], const float* euler);
void CharacterTeleport(unsigned char* character, const float pos[3], float yaw); // cm, game axes; yaw degrees as
                                                                                 // the markers' (NaN: keep facing)
// Map packages' one-way volumes (oneway.cpp): characters', VS's and shells' updates wrapped; OnewaySetMap at area load.
void OnewayInstall(unsigned char* base);
// Map packages' force volumes (force.cpp): ForceUnit(unit, kOneway* kind) from oneway.cpp's update wrappers;
// ForceSetMap from OnewaySetMap.
void ForceInstall(unsigned char* base);
void ForceUnit(unsigned char* unit, int kind);
void ForceSetMap(const MapPhysics* physics);
// A character thrown (cm/s, game axes) on its next update and carried through the air as a force volume's launch
// (the jeep's run-overs); ForceThrowing: one was thrown in the last 10 s (the update wrapper keeps calling ForceUnit).
void ForceThrow(unsigned char* unit, const float vel[3]);
bool ForceThrowing();
// zones.cpp: bot zone outlines drawn as fences on the overlay (script node zoneoutline). ZonesShow: every zone whose
// name or tag matches the pattern (* ?), rgb rrggbb, height cm, seconds (0: until hidden); host side, sent to all
// scripts.cpp: game modes (<game>\Modes\<name>.lp2mode "compiled"; mode.txt in the game folder names the one to run:
// its name, then "setting = value" lines). The host (offline: this PC) runs it; players get its holds and texts.
enum ModeEventKind { kEvMatchStart, kEvRoundStart, kEvRoundEnd, kEvDeath, kEvKill, kEvSpawn };
void ModeLoad();                     // a new match: (re)reads mode.txt
// The installed mode packages (GameModes\*.zip manifests: name, description, base), sorted by name; this PC's pick
// (mode.txt's first line, "" none) and picking one (the create-match menu's Custom Modes; "" = the stock rules);
// ModeSetLobby: the lobby owner's pick (rules member data), which a lobby member's ModeLoad runs.
struct ModeInfo {
	std::string file, name, description;
	bool team = true;
};
std::vector<ModeInfo> ModesList();
std::string ModePicked();
void ModePick(const std::string& name);
void ModeSetLobby(const std::string& name);
void ModeEvent(int kind, int a = -1, int b = -1); // any thread: queued for ModeFrame
void ModeFrame();                    // the game thread, every frame (HudUpdate)
bool ModeActive();
bool ModeEndPending(int* side, bool* team, bool* match); // End round / End match fired this round
bool ModeScores(int id, bool team, int* match, int* round);
int ModeLivesLeft(int slot);         // the mode's lives left this round (respawn rules), -2 none / not known here // the mode's score (Score node) of a player / team; false no mode
std::string LivesName(int slot);     // lives.cpp: the player's name ("" unknown)
// rules.cpp, for modes
void RulesEliminate(int slot, bool out); // out of the match until the next round: held, shown as eliminated
bool RulesEliminated(int slot);
bool RulesInPlay(int slot);
bool RulesRunsHere(int slot);         // this PC runs that player (its own, a bot on the host, offline: all)
int RulesTeamOf(int slot);           // the lobby's team (0 / 1), -1 none
bool RulesTeams();                   // a team game type
bool RulesSpawning();                // a spawn is being set up (on another thread): its slots are still being filled
void ZonesSetMap(const struct MapPhysics* physics);
int ZonesShow(const char* pattern, bool show, uint32_t rgb, float height, float seconds);
void ZonesPack(std::vector<uint8_t>* m);
void ZonesUnpack(const uint8_t*& p, const uint8_t* end);
void BotsSetMap(const MapPhysics* physics); // the package's bot zones (none: areas from the start points)
bool StockNavZones(int map, struct NavZones* out); // a stock online map's bot zones (stocknav.cpp), false: none
// stockarea.cpp: a stock online area's archive with the bots' navmesh added (packages.cpp, when the game opens it)
bool StockAreaHas(int map);
bool StockAreaGenerate(int map, const std::wstring& source, const std::wstring& out);
float RulesGrappleRange(); // the match's anchor reach, cm (0: grappling off)

// The game's text language: game.language in the json, handed to the game through its registry value
// before it starts (language.cpp). LanguageName / LanguageStep: the Mod Settings row (from the next start).
void LanguageStartup();
const char* LanguageName();
void LanguageStep(int step);

// Game versions that may play together (sessions.compatible_versions; versions.cpp).
void VersionsInstall(unsigned char* base);

// Bot brains per game type and the "other weapon" FilterWeapon mode (bots.cpp).
void BotsInstall(unsigned char* base);
// The AI Enemy Battle screen's bot rows (rules.cpp), read by bots.cpp as each bot is set up
struct BotOptions {
	int difficulty;  // 0 easy, 1 normal, 2 hard, 3 veteran
	bool improved;   // our per-mode brains (else the stock HumanBotBt)
	int personality; // 0 mixed, else archetype 1..5 for every bot
	int taunts;      // 0 off, 1 rare, 2 normal, 3 lots
};
BotOptions BotMenuOptions();
void RadarInstall(uint8_t* base, int build); // radar.cpp
void ResupplyInstall(uint8_t* base, int build); // resupply.cpp
void CareerInstall(uint8_t* base, int build); // career.cpp: bot matches add to the career points
void GameLogInstall(uint8_t* base, int build); // gamelog.cpp: the game network library's messages to our log
void ResupplySet(bool on);
uint8_t* ResupplyViewerBody(); // the local player's character, or nullptr
struct RadarShotInfo {
	float pos[3];
	float dir[2]; // the shooter's facing then (x, z, unit length; 0, 0 unknown): UnitFacing
	uint8_t* who; // compare only: it may be gone
	uint8_t team;
	unsigned long at;
};
// A unit's facing seen from above (x, z, unit length): its world matrix's Z row (uCoord: matrix at +0xa0, rows X Y Z,
// then the position at +0xd0, which everything here reads). False when the row is degenerate.
inline bool UnitFacing(const uint8_t* unit, float out[2])
{
	const float* z = (const float*)(unit + 0xc0);
	float n = z[0] * z[0] + z[2] * z[2];
	if (!(n > 1e-6f) || n > 1e6f) {
		out[0] = out[1] = 0.0f;
		return false;
	}
	n = 1.0f / __builtin_sqrtf(n);
	out[0] = z[0] * n;
	out[1] = z[2] * n;
	return true;
}
int RadarRecentShots(RadarShotInfo* out, int max, unsigned long age); // gunfire in the last age ms, newest not first
// mode: 0 Always On, 1 Near Data Post, 2 Hidden; players / vs: 0 Always, 1 Moving, 2 Running, 3 Shooting; team: 1 = blips in team colours (own blue, enemy red)
void RadarRulesSet(int mode, int players, int vs, int team);
// voice.cpp: the match's voice chat rules (0 Always, 1 Living, 2 Nearby, 3 None; enemy: everyone outside team games)
void VoiceInstall();
void VoiceRulesSet(int team, int enemy);
void VoiceFrame(); // every battle HUD frame, game thread, after the life reports
// respawn.cpp: Spawning rules (pick 0 Default / 1 Random / 2 Safe / 3 Unsafe; area 0 Whole Map / 1 Near Allies / 2 Zones:
// Set / 3 Zones: Dynamic; distance 0 Any / 1 Near / 2 Medium / 3 Far; posts 0 Default / 1 Add Nearby Points / 2 Ignored).
// After follows the player controller's update (rules.cpp) for the players this PC runs (free: not held by survival or
// rounds); Frame every battle HUD frame.
void RespawnInit(unsigned char* base, unsigned char** game);
void RespawnRulesSet(int pick, int area, int distance, int posts);
void RespawnSetMap(const struct MapPhysics* physics);
void RespawnFrame();
void RespawnAfter(unsigned char* ctl, int slot, bool free);
float VoiceGain(uint64_t xuid); // any thread: how loud this talker is played here now (0 not at all)
void RulesNextCreateIsBotMatch(); // the next create screen comes from the Multiplayer screen's Bot Match (rules.cpp)
bool BotsInPlayerMatch(); // this machine hosts a player match with bots filled in (rules.cpp)
// The overlay mod file that replaces a game file (overlay.cpp), or nullptr.
const std::wstring* OverlayRedirect(const std::wstring& path);
void OnewaySetMap(const MapPhysics* physics);
// Scripts' spawns (spawn.cpp): a weapon pickup (kSpawnWeapon: grenades, VS weapons too) or an empty VS (kSpawnVs) of
// item / VS type at pos (cm), turned yaw degrees; on the game thread. False when the game refused (VS setting).
enum { kSpawnVs = 2, kSpawnWeapon = 4 };
void SpawnInstall(unsigned char* base);
bool SpawnObject(int kind, int item, const float pos[3], float yaw);
// Map packages' visual scripts (scripts.cpp): ScriptSetMap at area load (null: not ours), ScriptCharacter from the
// per-character update (gravity.cpp); ScriptVolumeOn(sid): whether a script volume's effects are on (-1: not a script's).
void ScriptsInit();
void ScriptSetMap(const MapPhysics* physics);
// The jeep test (jeep_drive.cpp): JeepSetMap at area load (online map number, -1 none), JeepFrame from the HUD update.
void JeepSetMap(int onlineMap);
void JeepFrame();
void JeepUnit(unsigned char* unit); // every character's update (oneway.cpp), after the game's own
void ScriptCharacter(unsigned char* character);
bool ScriptVolumeOn(int sid);
// A script volume's setting (ScriptSetting) as a script has set it (fading to it), else base.
float ScriptValue(int sid, int setting, float base);
// The create-match rows of our rules (offsets 0x2e.. of the rules bytes): steps one (true when it
// was ours), answers our MsgOnline texts, adds the rows to the menu's Flash (id221 GFx).
int RulesStep(int rule, int key, uint8_t* value, const std::function<int()>& original); // -1 not ours, 0 unchanged, 1 changed, 2 changed by original (sound made)
const char* RulesMessage(uint32_t id);
void MenuSound(void* screen, uint32_t id);
struct LobbyMap {
	uint8_t map;   // rules byte 0x1b
	int package;   // ours (slot 13): its package index, else -1
	std::string name;
};
std::vector<LobbyMap> MapsLobbyChoices(const uint8_t* rules);
std::string MapsOnlineText(uint32_t id); // the game's MsgOnline text in its language, "" before it has asked for one
const char* RulesBattleMessage(uint32_t id); // MsgBattle: the Eliminated text while a battle message is being formatted, else null
int RulesSlotOf(const uint8_t* character); // the match slot whose body it is, -1 none (AI, akrid)
unsigned char* RulesController(int slot); // the slot's entry (pad, +0x480 player, +0x484 camera), null none
int RulesLocalSlot();                      // the local player's match slot, -1 not known
// the local player's camera (eye, look-at point, up; fov as the game holds it): false when there is none
bool RulesCamera(float eye[3], float target[3], float up[3], float* fov);
unsigned char* RulesBody(int slot);        // the slot's character (on foot or its VS), null none
uint32_t RulesMessageAlias(uint32_t id); // our ids that reuse a game message -> that message
bool RulesPatchMenuFlash(std::vector<uint8_t>* gfx);
bool RulesPatchTrainingFlash(std::vector<uint8_t>* gfx); // our AI Enemy Battle rows (flash\training\id300)
// Adds a DoAction with script before a GFx movie's first ShowFrame (after the root's own script).
bool FlashAddRootScript(std::vector<uint8_t>* gfx, const std::vector<uint8_t>& script, const char* what);
// Options > Network (netmenu.cpp): the entry's script for the Options Flash (flash\option\id500_PC),
// and the hook that answers it.
bool NetMenuPatchFlash(std::vector<uint8_t>* gfx);
bool TitlePatchFlash(std::vector<uint8_t>* gfx);
// Adds the Network entry's texts to message\msgPC\MsgOption, every language (netmenu.cpp).
bool NetMenuPatchMessages(std::vector<uint8_t>* file);
void NetMenuInstall(unsigned char* base);
struct ArcEntry;
bool BotsBuildBrains(std::vector<ArcEntry>* entries);
void BotMatchInstall(unsigned char* base);
void BotMatchLogSlots();
bool BotMatchPatchFlash(std::vector<uint8_t>* gfx);
bool BotMatchEvent(uint8_t* screen, int event, int value);
// A map package was bound to online slot 13 / 14 (packages.cpp): its base map's preload list and its size class.
void MapsRebind(int slot, int base, int size, const std::vector<std::string>& preload);

// Enabled mod folders in load order (zip mods unpacked into ModCache), computed once.
const std::vector<std::wstring>& ModRootList();

// Code plugins (plugins.cpp, contract in sdk/lp2mod.h): top-level .dll files of enabled mods.
void PluginsLoad();
bool PluginsPoll(); // true while some plugin still wants polling
void PluginsGiveUp();
// Called on the game's first XLiveInitialize: its code is decrypted by then.
void NotifyTitleStarted();
bool TitleStarted();

// First run under a new gamertag: copies the newest other gamertag's save in (GFWL → Steam switch);
// then converts our save if another game version wrote it (the original kept as <save>.original).
void SavesImport(const std::string& gamertag);
// A save file from any game version (a GFWL-era file has GFWL's protected header in front): fills `out`
// with the save in the current format and returns true; false = already current, or not an LP2 save.
bool SavesConvert(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

// Re-applies the import hooks if something (SteamStub) restored the import table.
void OverlayVerify();

}
