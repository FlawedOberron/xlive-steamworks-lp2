// The game's text language, kept in xlive_steamworks.json ("game": {"language": "en"}).
//
// The game reads it once at start (DX9 Steam FUN_0083e4b0, from FUN_0083e670): REG_SZ "Language" under
// HKCU, then HKLM, SOFTWARE\CAPCOM\LOSTPLANET 2, matched against its table of Windows language ids
// ("1033" English ...). With no value it falls back to Russian (table index 11), which is what a disc
// install without Capcom's launcher gets. So before the game runs (from DllMain) we write our setting
// into the HKCU value: the json is the setting, the registry only carries it to the game, in every build
// without a hook.
//
// No setting yet: the registry's value is taken over (Steam's install script writes Steam's language
// there), else English; either way it is saved to the json. Only languages whose text archive
// (nativePC\arcLp2Xml\ID_CORE_xx.arc) is installed are offered. Options > Mod Settings > Language
// changes it from the next start.

#include "mods/lp2.h"

#include "core/config.h"
#include "core/log.h"

#include <windows.h>

#include <string.h>

#include <string>
#include <vector>

namespace xls::mods {

namespace {

struct Language {
	const char* code;   // the json's value
	const char* lcid;   // the game's registry value
	const wchar_t* arc; // ID_CORE_<arc>.arc
	const char* native; // its own name (UTF-8)
	const char* english;
	bool latin;         // native name drawable in every language's font
};
const Language kLanguages[] = {
	{"en", "1033", L"EN", "English", "English", true},
	{"fr", "1036", L"FR", "Français", "French", true},
	{"de", "1031", L"GE", "Deutsch", "German", true},
	{"it", "1040", L"IT", "Italiano", "Italian", true},
	{"es", "1034", L"SP", "Español", "Spanish", true},
	{"pl", "1045", L"PL", "Polski", "Polish", true},
	{"ru", "1049", L"RU", "Русский", "Russian", false},
	{"ja", "1041", L"JA", "日本語", "Japanese", false},
};
const int kLanguageCount = (int)(sizeof(kLanguages) / sizeof(kLanguages[0]));
const char kKey[] = "SOFTWARE\\CAPCOM\\LOSTPLANET 2";

std::vector<int> g_installed; // indices into kLanguages
int g_running = 0;            // the language this run of the game uses
int g_chosen = 0;             // the json's (from the next start)

int ByCode(const std::string& code)
{
	for (int i = 0; i < kLanguageCount; i++) {
		if (_stricmp(kLanguages[i].code, code.c_str()) == 0) {
			return i;
		}
	}
	return -1;
}

bool Installed(int i)
{
	for (int j : g_installed) {
		if (j == i) {
			return true;
		}
	}
	return false;
}

// The game's own order: HKCU, then HKLM.
int FromRegistry()
{
	const HKEY roots[] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
	for (HKEY root : roots) {
		HKEY key;
		if (RegOpenKeyExA(root, kKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
			continue;
		}
		char value[64] = {};
		DWORD type = 0, size = sizeof(value) - 1;
		LSTATUS status = RegQueryValueExA(key, "Language", nullptr, &type, (BYTE*)value, &size);
		RegCloseKey(key);
		if (status != ERROR_SUCCESS || type != REG_SZ) {
			continue;
		}
		for (int i = 0; i < kLanguageCount; i++) {
			if (strcmp(value, kLanguages[i].lcid) == 0) {
				return i;
			}
		}
		XLS_LOG_INFO("mods: language: registry value \"%s\" is not one we offer.", value);
		return -1;
	}
	return -1;
}

bool WriteRegistry(int i)
{
	HKEY key;
	if (RegCreateKeyExA(HKEY_CURRENT_USER, kKey, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
		return false;
	}
	char value[64] = {};
	DWORD type = 0, size = sizeof(value) - 1;
	bool same = RegQueryValueExA(key, "Language", nullptr, &type, (BYTE*)value, &size) == ERROR_SUCCESS && type == REG_SZ &&
	            strcmp(value, kLanguages[i].lcid) == 0;
	bool ok = same || RegSetValueExA(key, "Language", 0, REG_SZ, (const BYTE*)kLanguages[i].lcid, (DWORD)strlen(kLanguages[i].lcid) + 1) == ERROR_SUCCESS;
	RegCloseKey(key);
	return ok;
}

}

void LanguageStartup()
{
	ConfigEnsureLoaded();
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, MAX_PATH);
	std::wstring dir(path);
	dir = dir.substr(0, dir.find_last_of(L"\\/") + 1) + L"nativePC\\arcLp2Xml\\ID_CORE_";
	for (int i = 0; i < kLanguageCount; i++) {
		if (GetFileAttributesW((dir + kLanguages[i].arc + L".arc").c_str()) != INVALID_FILE_ATTRIBUTES) {
			g_installed.push_back(i);
		}
	}
	if (g_installed.empty()) {
		XLS_LOG_WARN("mods: language: no ID_CORE_xx.arc text archives found; offering every language.");
		for (int i = 0; i < kLanguageCount; i++) {
			g_installed.push_back(i);
		}
	}
	const std::string& setting = Cfg().gameLanguage;
	int want = ByCode(setting);
	const char* from = "the settings file";
	if (want < 0) {
		want = FromRegistry();
		from = "the registry (now saved to the settings file)";
		if (want < 0) {
			want = 0;
			from = "the default (no setting or registry value)";
		}
		if (!setting.empty()) {
			XLS_LOG_WARN("mods: language: game.language \"%s\" is not a language code (en fr de it es pl ru ja).", setting.c_str());
		}
	}
	if (!Installed(want)) {
		XLS_LOG_WARN("mods: language: %s isn't installed (no ID_CORE_%ls.arc); using %s.", kLanguages[want].english, kLanguages[want].arc,
			kLanguages[g_installed[0]].english);
		want = Installed(0) ? 0 : g_installed[0];
	}
	g_running = g_chosen = want;
	if (setting != kLanguages[want].code) {
		ConfigSetLanguage(kLanguages[want].code);
	}
	if (WriteRegistry(want)) {
		XLS_LOG_INFO("mods: language: %s (%s), from %s.", kLanguages[want].english, kLanguages[want].lcid, from);
	}
	else {
		XLS_LOG_WARN("mods: language: couldn't write HKCU\\%s Language; the game may start in another language.", kKey);
	}
}

const char* LanguageName()
{
	const Language& l = kLanguages[g_chosen];
	// the menu's fonts are the running language's: other scripts may lack glyphs
	return l.latin || g_chosen == g_running ? l.native : l.english;
}

void LanguageStep(int step)
{
	if (g_installed.empty()) {
		return;
	}
	int at = 0;
	for (int k = 0; k < (int)g_installed.size(); k++) {
		if (g_installed[k] == g_chosen) {
			at = k;
		}
	}
	int n = (int)g_installed.size();
	g_chosen = g_installed[(at + n + (step < 0 ? -1 : 1)) % n];
	ConfigSetLanguage(kLanguages[g_chosen].code);
	WriteRegistry(g_chosen);
	XLS_LOG_INFO("mods: language: %s chosen, from the next start.", kLanguages[g_chosen].english);
}

}
