// xlive_steamworks.json, read once from the xlive.dll directory, then the exe directory. Every entry has a default.
#pragma once

#include "core/log.h"

#include <stdint.h>
#include <map>
#include <string>
#include <vector>

namespace xls {

struct LeaderboardMapping {
	uint32_t viewId = 0;
	std::string name;                   // Steam leaderboard API name.
	int32_t ratingColumn = -1;          // Column id whose value is the Steam score. -1 = first column.
	std::vector<uint16_t> detailColumns; // Columns packed into the Steam details array, in order.
	bool keepBest = true;               // false = force update.
	bool createIfMissing = true;        // FindOrCreateLeaderboard instead of FindLeaderboard.
	bool ascending = false;             // Sort method used when creating.
	int displayType = 1;                // ELeaderboardDisplayType used when creating.
};

struct DlcMapping {
	uint32_t appId = 0;
	uint8_t contentId[20] = {};
	uint32_t contentType = 2;           // XCONTENTTYPE_MARKETPLACE
	uint64_t offerId = 0;
	std::wstring displayName;
	std::wstring path;                  // Absolute install path of the content.
	std::wstring licensePath;
	uint32_t licenseMask = 0xFFFFFFFF;
};

struct TitleServerConfig {
	std::string name;
	std::string ip;
	uint16_t port = 0;
	uint32_t serviceId = 0;
	std::string info;
};

struct Config {
	// Diagnostics.
	LogLevel logLevel = LogLevel::Warn;
	std::wstring logPath;               // Empty = <module dir>\xlive_steamworks.log
	bool logToDebugger = false;

	// Steam.
	uint32_t appId = 0;                 // 0 = whatever steam_api resolves (steam_appid.txt or launcher).
	bool restartAppIfNecessary = false; // SteamAPI_RestartAppIfNecessary(appId) before init (default: on for app 45750).
	bool requireSteam = true;           // false = keep running signed-out when Steam is absent.
	bool steamShutdownApi = true;       // SteamAPI_Shutdown on XLiveUninitialize when no peer was ever addressed.
	uint32_t networkAppId = 480;        // lobbies and peers as this app (480 Spacewar, shared with disc copies) through
	                                    // xlive_relay.exe; 0 or the process's own app = directly

	// Title identity.
	uint32_t titleId = 0;               // 0 = from the SPA.
	uint32_t titleVersion = 0;
	uint8_t language = 0;               // XLANGUAGE_*, 0 = from Steam's game language.

	// Users.
	bool asciiGamertags = true;
	bool localUsersAllSignedIn = false; // Report user indexes 1-3 as signed in locally.

	// Achievements.
	std::string achievementNameFormat = "ACH_%u";
	std::map<uint32_t, std::string> achievements;
	bool achievementsFromSteamWhenNoSpa = true;
	bool achievementsLocalFallback = true;  // Record unlocks locally when Steam has no such achievement.

	// Stats and leaderboards.
	std::string leaderboardNameFormat = "LB_%u";
	std::map<uint32_t, LeaderboardMapping> leaderboards;
	std::map<std::string, std::string> stats; // "<viewId>:<columnId>" -> Steam stat API name.
	bool leaderboardsCreateIfMissing = true;

	// Sessions.
	std::string lobbyKeyPrefix = "xl_";
	int lobbyDistanceFilter = 3;        // ELobbyDistanceFilter, 3 = worldwide (1 = Steam default: own region only).
	bool sessionsAcceptAnyPeer = false; // Game data from anyone, not only the members of our lobby (peers.h). Never the mods' host messages.
	uint32_t asyncTimeoutMs = 15000;

	// Networking.
	bool relayOnly = true;              // Never share IP addresses: every peer connection goes through a Steam relay ("network": {"relay_only": false} allows direct paths).
	uint32_t sendRateKBytes = 0;        // Per-peer cap on outgoing bytes, 0 = Steam decides between 1 and 16 MB/s (net.cpp).

	// Presence.
	std::string richPresenceKey = "status";
	bool richPresenceSteamDisplay = true;
	std::vector<std::string> compatibleVersions; // "sessions": {"compatible_versions"}: game versions ("1.000", "1.100") that all match each other (mods/versions.cpp).
	uint32_t startWaitSeconds = 180;    // "sessions": {"start_wait_seconds"}: how long a match start waits for players still downloading maps/parts.
	bool updateAuto = false;            // "update": {"auto": true}: self-update from GitHub releases (update.cpp); off unless asked for.
	bool discordEnabled = true;         // "discord": {"enabled": false} turns Discord rich presence off.
	std::string discordAppId = "1562087240098906242"; // "Lost Planet 2 (Recolonised)" ("discord": {"app_id": ...})

	// Storage.
	bool cloudEnabled = true;
	std::wstring titleStorageDir;       // Read-only per-title files.. empty = <exe dir>\xlive-title-storage
	std::wstring localStorageDir;       // Fallback when Steam Cloud is off, empty = <exe dir>\xlive-storage

	// Content.
	bool dlcAutoDiscover = true;
	std::wstring dlcRootDir;            // Auto discovered DLC lives in <dlcRootDir>\<appid>, empty = <exe dir>\DLC
	std::vector<DlcMapping> dlc;

	// Title servers (XLSP).
	std::vector<TitleServerConfig> titleServers;

	// Voice.
	bool voiceEnabled = true;

	// UI.
	bool nativeDialogs = true;          // Win32 fallbacks for keyboard and message box UI.
	bool homeKeyOpensOverlay = true;    // GFWL opened the Guide on Home

	// Lost Planet 2 mods (src/mods).
	std::wstring modDir;                // <exe dir>\Mods\ unless "mods": {"dir": ...}: overlay mods (folders or .zip).
	std::wstring mapsDir;               // <exe dir>\Maps\ ("mods": {"maps_dir": ...}): map packages (.zip).
	bool partsAnyFaction = false;       // "mods": {"parts_any_faction": true}: every part (stock and custom) for every faction.
	bool partsShare = true;             // "mods": {"share_parts": false}: others get none of our custom parts (they see stock ones).
	bool partsReceive = true;           // "mods": {"receive_parts": false}: no downloads of others' parts, they show stock ones.
	int partsReceiveLore = 0;           // "mods": {"receive_parts_lore": 1 or 2}: only parts of at least this lore level (1 adjacent, 2 accurate).
	bool rulesUnlimitedAmmo = false;    // "mods": {"rules": {"unlimited_ammo": true}}: our matches' extra rules (until the
	bool rulesUnlimitedGrenades = false; // create-match rows exist); hosts' rules apply in their lobbies.
	std::string rulesSecondary;         // "mods": {"rules": {"secondary": "sidearm"}}: spawn with it as the second weapon.
	std::wstring partsDir;              // <exe dir>\Parts\ ("mods": {"parts_dir": ...}): part packages (.zip).
	int ambientOcclusion = 0;           // "graphics": {"ambient_occlusion": 0 off, 1 low, 2 high} (Options; DX11).
	std::string gameLanguage;           // "game": {"language": "en"} (fr de it es pl ru ja): the game's text language (language.cpp).
	bool bounceLight = false;           // "graphics": {"bounce_light": ...}: with ambient occlusion on.
	bool helperProcess = true;          // "mods": {"helper_process": ...}: unpack maps and write crash dumps in xlive_relay.exe --worker.
	std::wstring modCacheDir;           // <exe dir>\ModCache\: unpacked and generated files.
	std::vector<std::wstring> modsEnabled; // If set, only these overlay mods, in this order (later ones win).
	std::vector<std::wstring> modsDisabled; // Otherwise every mod in modDir except these, alphabetically.
	int modTraceOpens = 0;              // Log the first N file opens the overlay sees.
};

bool ConfigLoad();
// Loads the configuration once, from whichever thread asks first.
void ConfigEnsureLoaded();
const Config& Cfg();
const std::wstring& ConfigPath();
// The Options menu's Network page (mods/netmenu.cpp): sets these in the running configuration and
// writes them to xlive_steamworks.json ("mods": share_parts / receive_parts, "network":
// send_rate_kbytes), keeping the file's other text and comments.
void ConfigSetGraphics(int ambientOcclusion, bool bounceLight);
void ConfigSetLanguage(const std::string& code);
void ConfigSetNetwork(bool share, bool receive, int receiveLore, uint32_t sendRateKBytes, bool updateAuto, int lobbyDistanceFilter);

// Run-time overrides from the extension API, consulted before the file.
bool ExtAchievementName(uint32_t achievementId, std::string* out);
bool ExtLeaderboardName(uint32_t viewId, std::string* out);

std::string AchievementApiName(uint32_t achievementId);
const LeaderboardMapping* LeaderboardFor(uint32_t viewId);
std::string LeaderboardName(uint32_t viewId);
const std::string* StatNameFor(uint32_t viewId, uint16_t columnId);

}
