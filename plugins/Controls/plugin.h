// Controls plugin: hold to aim and split on-foot / VS controls (see controls.json).
#pragma once

#include "../../sdk/lp2mod.h"

#include <stddef.h>

#include <string>
#include <vector>

namespace controls {

extern const LP2ModHost* g_host;

#define LOG_ERROR(...) ::controls::g_host->log(LP2MOD_LOG_ERROR, __VA_ARGS__)
#define LOG_WARN(...) ::controls::g_host->log(LP2MOD_LOG_WARN, __VA_ARGS__)
#define LOG_INFO(...) ::controls::g_host->log(LP2MOD_LOG_INFO, __VA_ARGS__)

struct Remap {
	std::string context;
	std::string dest;
	std::string source;
};

struct Settings {
	bool holdToAim = true;      // zoom while the zoom button is held, instead of toggling
	bool log = false;           // log on-foot / VS context changes and the units seen
	std::vector<Remap> remaps;  // per context: action dest takes the input of action source
	std::vector<int> flyTypes;  // more VS types (unit id byte 2) that fly, besides the game's flying family (controls.cpp)
};
extern Settings g_settings;

// The game build, as the plugin's per-build tables list it: 0 LP2DX11, 1 LP2DX9 (Steam, 1.000), 2 / 3 the same for
// the disc exes (1.100). Hosts before SDK version 2 run the Steam exes only.
inline int GameBuild()
{
	bool known = g_host->size >= offsetof(LP2ModHost, game_version) + sizeof(void*) && g_host->game_version;
	int version = known ? g_host->game_version() : 100;
	return (version == 110 ? 2 : 0) + (g_host->game_exe == LP2MOD_EXE_DX11 ? 0 : 1);
}

// True when [base+rva, base+rva+size) lies inside the game image (so a known address can be read).
inline bool InImage(const unsigned char* base, unsigned rva, unsigned size)
{
	const unsigned char* nt = base + *(const int*)(base + 0x3c);
	unsigned sizeOfImage = *(const unsigned*)(nt + 0x50);
	return rva + size <= sizeOfImage;
}

// hold to aim (zoom.cpp): true once the zoom check is hooked.
bool HoldZoomTryInstall(unsigned char* base);
// The character's zoom level (0 = not zoomed, -1 = no zoomable weapon) and a zoom step request
// (+1 in, -1 out) that the zoom check carries out through the game's own step.
int ZoomLevelOf(unsigned char* character);
void ZoomRequest(int step);
// hold to aim is mouse / keyboard only for now (controls.cpp): whether the bound Zoom key is down.
bool ZoomKeyDown();
// Split controls (controls.cpp): true if any rule applies; true once the pad update is hooked.
bool ControlsLoadRules();
bool ControlsTryInstall(unsigned char* base);
// Key config menu (menu.cpp): true once done (or not mapped for this exe).
bool MenuTryInstall(unsigned char* base);
// For the pause menu reminder (menu.cpp): a Key Bindings header, and the key text of a rule row
// ("<KEY_..>" tag, the game's binding it borrows or falls back to, or "-").
const char* MenuHeader(int index);
std::string MenuRemapKey(const char* context, const char* dest);
// Pause menu key reminder lists (reminder.cpp): true once done.
bool ReminderTryInstall(unsigned char* base);
// Writes g_settings to controls.json (plugin.cpp).
void SaveSettings();
// For the menu (controls.cpp). Slot = key config slot of an action in a context (-1: none).
int ControlsActionSlot(const char* context, const char* name);
// The rule for dest in context: returns its key (> 0), 0 when it borrows an action (*sourceSlot =
// that action's slot), -1 when there is none.
int ControlsRuleFor(const char* context, const char* dest, int* sourceSlot);
// Puts dest on a key in context (0 removes the rule), saves and applies it.
void ControlsSetKey(const char* context, const char* dest, int vk);
std::string ControlsKeyName(int vk);
// The game's mouse code pressed this frame (12 / 13 = wheel up / down); false where unmapped.
bool ControlsMousePressed(int code);
// True when the last pad update found the player in a flying VS (false without the pad hook).
bool ControlsInFlyer();
// True when the last pad update found the player in any VS (false without the pad hook).
bool ControlsInVs();
// Prompts follow the rules (controls.cpp): true once the prompt refresh is hooked.
bool PromptsTryInstall(unsigned char* base);

}
