#include "core/steam.h"

#include "core/config.h"
#include "core/log.h"
#include "core/net.h"
#include "core/notify.h"
#include "core/overlapped.h"
#include "core/utils.h"

#include <mutex>

#if defined(__GNUC__) && defined(_WIN32)
// steam_api.dll is built with MSVC, which places overloaded virtuals in reverse declaration
// order: its CCallbackBase vtable is { Run(param, ioFailure, call), Run(param), size }, while GCC
// lays the SDK class out as { Run(param), Run(param, ioFailure, call), size }. A MinGW build
// therefore registers callback objects with a layout that matches what Steam calls into.
namespace xls {
class MsvcCallbackBase {
public:
	virtual void RunCallResult(void* param, bool ioFailure, SteamAPICall_t call) = 0;
	virtual void Run(void* param) = 0;
	virtual int GetCallbackSizeBytes() = 0;

protected:
	uint8 m_nCallbackFlags = 0; // same offsets as CCallbackBase; Steam writes the flags
	int m_iCallback = 0;
};

template <class T, class P>
class MsvcCallback final : public MsvcCallbackBase {
public:
	using Func = void (T::*)(P*);
	MsvcCallback(T* target, Func func) : m_target(target), m_func(func)
	{
		m_iCallback = P::k_iCallback;
		SteamAPI_RegisterCallback(reinterpret_cast<CCallbackBase*>(this), P::k_iCallback);
	}
	~MsvcCallback()
	{
		if (m_nCallbackFlags & 0x01) {
			SteamAPI_UnregisterCallback(reinterpret_cast<CCallbackBase*>(this));
		}
	}
	MsvcCallback(const MsvcCallback&) = delete;
	MsvcCallback& operator=(const MsvcCallback&) = delete;
	void RunCallResult(void* param, bool, SteamAPICall_t) override { (m_target->*m_func)(static_cast<P*>(param)); }
	void Run(void* param) override { (m_target->*m_func)(static_cast<P*>(param)); }
	int GetCallbackSizeBytes() override { return (int)sizeof(P); }

private:
	T* m_target;
	Func m_func;
};
}

#undef STEAM_CALLBACK
#define STEAM_CALLBACK(thisclass, func, param) \
	void func(param* pParam); \
	::xls::MsvcCallback<thisclass, param> m_steamcallback_##func{this, &thisclass::func}
#endif

namespace xls {

namespace {

// Every Steam callback lands here and is forwarded to the module that owns the state, so the
// module files stay free of the Steamworks callback plumbing.
class SteamBridge {
public:
	STEAM_CALLBACK(SteamBridge, OnOverlayActivated, GameOverlayActivated_t);
	STEAM_CALLBACK(SteamBridge, OnPersonaStateChange, PersonaStateChange_t);
	STEAM_CALLBACK(SteamBridge, OnFriendRichPresenceUpdate, FriendRichPresenceUpdate_t);
	STEAM_CALLBACK(SteamBridge, OnLobbyJoinRequested, GameLobbyJoinRequested_t);
	STEAM_CALLBACK(SteamBridge, OnRichPresenceJoinRequested, GameRichPresenceJoinRequested_t);
	STEAM_CALLBACK(SteamBridge, OnLobbyChatUpdate, LobbyChatUpdate_t);
	STEAM_CALLBACK(SteamBridge, OnLobbyDataUpdate, LobbyDataUpdate_t);
	STEAM_CALLBACK(SteamBridge, OnLobbyKicked, LobbyKicked_t);
	STEAM_CALLBACK(SteamBridge, OnServersConnected, SteamServersConnected_t);
	STEAM_CALLBACK(SteamBridge, OnServersDisconnected, SteamServersDisconnected_t);
	STEAM_CALLBACK(SteamBridge, OnServerConnectFailure, SteamServerConnectFailure_t);
	STEAM_CALLBACK(SteamBridge, OnNewLaunchParameters, NewUrlLaunchParameters_t);
	STEAM_CALLBACK(SteamBridge, OnDlcInstalled, DlcInstalled_t);
	STEAM_CALLBACK(SteamBridge, OnNetSessionRequest, SteamNetworkingMessagesSessionRequest_t);
	STEAM_CALLBACK(SteamBridge, OnNetSessionFailed, SteamNetworkingMessagesSessionFailed_t);
	STEAM_CALLBACK(SteamBridge, OnNetConnectionStatusChanged, SteamNetConnectionStatusChangedCallback_t);
	STEAM_CALLBACK(SteamBridge, OnUserStatsReceived, UserStatsReceived_t);
	STEAM_CALLBACK(SteamBridge, OnGamepadTextDismissed, GamepadTextInputDismissed_t);
	STEAM_CALLBACK(SteamBridge, OnAvatarLoaded, AvatarImageLoaded_t);
	STEAM_CALLBACK(SteamBridge, OnSteamShutdown, SteamShutdown_t);
};

// The Steam overlay's "closed" callback doesn't always come (seen under Proton, 2026-11-29: opened, never closed), and the
// game keeps its menus paused while the system UI is up. So while the overlay is open, a new key, mouse button or pad
// press reaching the game (the open overlay takes the input itself) means it has closed.
bool g_overlayOpen = false;
DWORD g_overlayOpenedAt = 0, g_overlayCheckedAt = 0;
uint8_t g_overlayKeys[256];
WORD g_overlayPads[4];
typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, void*);

bool OverlayInput(bool snapshot)
{
	bool pressed = false;
	for (int vk = 1; vk < 255; vk++) {
		bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
		pressed = pressed || (down && !g_overlayKeys[vk]);
		g_overlayKeys[vk] = down;
	}
	static XInputGetStateFn getState = nullptr;
	static bool looked = false;
	if (!looked) {
		looked = true;
		for (const char* dll : {"xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll"}) {
			HMODULE m = GetModuleHandleA(dll);
			if (m && (getState = (XInputGetStateFn)(void*)GetProcAddress(m, "XInputGetState")) != nullptr) {
				break;
			}
		}
	}
	for (DWORD pad = 0; getState && pad < 4; pad++) {
		uint8_t state[16] = {}; // XINPUT_STATE: packet number, then wButtons
		WORD buttons = getState(pad, state) == ERROR_SUCCESS ? *(WORD*)(state + 4) : 0;
		pressed = pressed || (buttons & ~g_overlayPads[pad]) != 0;
		g_overlayPads[pad] = buttons;
	}
	return pressed && !snapshot;
}

void OverlayWatch()
{
	if (!g_overlayOpen) {
		return;
	}
	DWORD now = GetTickCount();
	if (now - g_overlayCheckedAt < 50) {
		return;
	}
	g_overlayCheckedAt = now;
	DWORD pid = 0;
	HWND front = GetForegroundWindow();
	if (front) {
		GetWindowThreadProcessId(front, &pid);
	}
	// the keys that opened it may still be down: only presses from a second in count
	bool settled = now - g_overlayOpenedAt >= 1000;
	if (OverlayInput(!settled || pid != GetCurrentProcessId())) {
		g_overlayOpen = false;
		XLS_LOG_INFO("steam: input reached the game while the overlay was open: Steam didn't say it closed, treating it as closed.");
		NotifySystemUi(false);
	}
}

void SteamBridge::OnOverlayActivated(GameOverlayActivated_t* p)
{
	g_overlayOpen = p->m_bActive != 0;
	g_overlayOpenedAt = g_overlayCheckedAt = GetTickCount();
	if (g_overlayOpen) {
		OverlayInput(true);
	}
	XLS_LOG_DEBUG("steam: overlay %s.", p->m_bActive ? "opened" : "closed");
	NotifySystemUi(p->m_bActive != 0);
}

void SteamBridge::OnPersonaStateChange(PersonaStateChange_t* p)
{
	events::OnPersonaStateChange(CSteamID(p->m_ulSteamID), p->m_nChangeFlags);
}

void SteamBridge::OnFriendRichPresenceUpdate(FriendRichPresenceUpdate_t* p)
{
	events::OnFriendRichPresenceUpdate(p->m_steamIDFriend);
}

void SteamBridge::OnLobbyJoinRequested(GameLobbyJoinRequested_t* p)
{
	events::OnLobbyJoinRequested(p->m_steamIDLobby, p->m_steamIDFriend);
}

void SteamBridge::OnRichPresenceJoinRequested(GameRichPresenceJoinRequested_t* p)
{
	events::OnRichPresenceJoinRequested(p->m_steamIDFriend, p->m_rgchConnect);
}

void SteamBridge::OnLobbyChatUpdate(LobbyChatUpdate_t* p)
{
	events::OnLobbyChatUpdate(*p);
}

void SteamBridge::OnLobbyDataUpdate(LobbyDataUpdate_t* p)
{
	events::OnLobbyDataUpdate(*p);
}

void SteamBridge::OnLobbyKicked(LobbyKicked_t* p)
{
	events::OnLobbyKicked(*p);
}

void SteamBridge::OnServersConnected(SteamServersConnected_t*)
{
	XLS_LOG_INFO("steam: connected to Steam servers.");
	NotifyPost(XN_LIVE_CONNECTIONCHANGED, (ULONG_PTR)XONLINE_S_LOGON_CONNECTION_ESTABLISHED);
}

void SteamBridge::OnServersDisconnected(SteamServersDisconnected_t* p)
{
	XLS_LOG_WARN("steam: disconnected from Steam servers (EResult %d).", (int)p->m_eResult);
	NotifyPost(XN_LIVE_CONNECTIONCHANGED, (ULONG_PTR)XONLINE_E_LOGON_CONNECTION_LOST);
}

void SteamBridge::OnServerConnectFailure(SteamServerConnectFailure_t* p)
{
	XLS_LOG_WARN("steam: connection to Steam servers failed (EResult %d, still retrying %d).", (int)p->m_eResult, (int)p->m_bStillRetrying);
	if (!p->m_bStillRetrying) {
		NotifyPost(XN_LIVE_CONNECTIONCHANGED, (ULONG_PTR)XONLINE_E_LOGON_CANNOT_ACCESS_SERVICE);
	}
}

void SteamBridge::OnNewLaunchParameters(NewUrlLaunchParameters_t*)
{
	events::OnNewLaunchParameters();
}

void SteamBridge::OnDlcInstalled(DlcInstalled_t* p)
{
	events::OnDlcInstalled(p->m_nAppID);
}

void SteamBridge::OnNetSessionRequest(SteamNetworkingMessagesSessionRequest_t* p)
{
	events::OnNetSessionRequest(p->m_identityRemote);
}

void SteamBridge::OnNetSessionFailed(SteamNetworkingMessagesSessionFailed_t* p)
{
	events::OnNetSessionFailed(p->m_info);
}

void SteamBridge::OnNetConnectionStatusChanged(SteamNetConnectionStatusChangedCallback_t* p)
{
	events::OnNetConnectionStatusChanged(*p);
}

void SteamBridge::OnUserStatsReceived(UserStatsReceived_t* p)
{
	events::OnUserStatsReceived(*p);
}

void SteamBridge::OnGamepadTextDismissed(GamepadTextInputDismissed_t* p)
{
	events::OnGamepadTextDismissed(p->m_bSubmitted, p->m_unSubmittedText);
}

void SteamBridge::OnAvatarLoaded(AvatarImageLoaded_t* p)
{
	events::OnAvatarLoaded(*p);
}

void SteamBridge::OnSteamShutdown(SteamShutdown_t*)
{
	XLS_LOG_WARN("steam: the Steam client is shutting down.");
	NotifyPost(XN_LIVE_CONNECTIONCHANGED, (ULONG_PTR)XONLINE_E_LOGON_CONNECTION_LOST);
}

SteamBridge* g_bridge = nullptr;
bool g_ready = false;
bool g_ownedByTitle = false;
bool g_runCallbacks = true;
std::recursive_mutex g_pumpMutex;
bool g_pumping = false;
DWORD g_lastPumpTick = 0;

extern "C" void __cdecl SteamWarningHook(int severity, const char* message)
{
	if (severity) {
		XLS_LOG_WARN("steam: %s", message);
	}
	else {
		XLS_LOG_INFO("steam: %s", message);
	}
}

}

// How much of the game's address space Steam takes: the in-use total around SteamAPI_Init, and Steam's own modules.
// Ones loaded before it (the overlay; steamclient by the exe's DRM wrapper) stay whoever does the Steam calls.
static void LogSteamModules(const char* when)
{
	uint64_t used = 0;
	MEMORY_BASIC_INFORMATION mbi;
	for (uintptr_t at = 0x10000; at < 0x7fff0000u && VirtualQuery((void*)at, &mbi, sizeof mbi) == sizeof mbi; at = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
		used += mbi.State == MEM_FREE ? 0 : mbi.RegionSize;
	}
	std::string modules;
	for (const char* name : {"steam_api.dll", "steamclient.dll", "lsteamclient.dll", "gameoverlayrenderer.dll", "tier0_s.dll", "vstdlib_s.dll"}) {
		if (HMODULE m = GetModuleHandleA(name)) {
			auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)m + ((IMAGE_DOS_HEADER*)m)->e_lfanew);
			modules += FormatA("%s%s %.1f MB", modules.empty() ? "" : ", ", name, nt->OptionalHeader.SizeOfImage / 1048576.0);
		}
	}
	XLS_LOG_INFO("memory (%s): %.1f MB in use or reserved below 2 GB; Steam modules loaded: %s.", when, used / 1048576.0, modules.empty() ? "none" : modules.c_str());
}

bool SteamStart()
{
	if (g_ready) {
		return true;
	}

	const Config& config = Cfg();
	if (config.appId) {
		// Started outside Steam (the exe or the game's launcher run directly), SteamAPI_Init still tells Steam the
		// game is running, and Steam Input takes the controller for it, but only a Steam launch hands the game its
		// pad back: the controller goes dead. The stock game never talked to Steam, so its pad always worked
		// (reported 2026-11-21: fine when started from Steam). Steam sets these for what it launches (Proton passes
		// them through); the relaunch must come before we set SteamAppId ourselves.
		char existing[32] = {};
		bool launchedBySteam = GetEnvironmentVariableA("SteamGameId", existing, sizeof(existing)) ||
			GetEnvironmentVariableA("SteamClientLaunch", existing, sizeof(existing));
		if (!launchedBySteam) {
			if (config.restartAppIfNecessary && SteamAPI_RestartAppIfNecessary(config.appId)) {
				XLS_LOG_INFO("steam: started outside Steam, relaunching through Steam (keeps the controller working).");
				ExitProcess(0);
			}
			XLS_LOG_WARN("steam: started outside Steam: Steam Input may hold the controller; start the game from Steam if the pad doesn't respond.");
		}
		// steam_api reads the app id from the launcher, steam_appid.txt or this variable, in that
		// order of preference. Setting it here covers a title started outside Steam during
		// development.
		if (!GetEnvironmentVariableA("SteamAppId", existing, sizeof(existing))) {
			std::string appId = std::to_string(config.appId);
			SetEnvironmentVariableA("SteamAppId", appId.c_str());
			SetEnvironmentVariableA("SteamGameId", appId.c_str());
		}
	}

	SteamErrMsg error = {};
	ESteamAPIInitResult result = k_ESteamAPIInitResult_OK;
	LogSteamModules("before SteamAPI_Init");
	if (!g_ownedByTitle && SteamAPI_GetHSteamPipe() && SteamAPI_GetHSteamUser()) {
		// The exe already called SteamAPI_Init (a Steam build with DLC checks) so share it.
		g_ownedByTitle = true;
		XLS_LOG_INFO("steam: the title initialised the Steam API itself.");
	}
	if (g_ownedByTitle) {
		if (!SteamUser() || !SteamUtils()) {
			XLS_LOG_ERROR("steam: the title owns the Steam API but it is not initialised.");
			return false;
		}
	}
	else {
		result = SteamAPI_InitEx(&error);
	}
	if (result != k_ESteamAPIInitResult_OK) {
		XLS_LOG_ERROR("steam: SteamAPI_InitEx failed (%d): %s", (int)result, error);
		if (config.requireSteam) {
			std::wstring text = L"Steam must be running, logged in, and this account must own the game to play online.\n\nSteam said: " + Utf8ToWide(error) + L"\n\nThe game will continue in offline mode.";
			MessageBoxW(nullptr, text.c_str(), L"Steam not available", MB_OK | MB_ICONWARNING);
		}
		return false;
	}

	LogSteamModules("after SteamAPI_Init");
	SteamClient()->SetWarningMessageHook(&SteamWarningHook);
	g_bridge = new SteamBridge();
	g_ready = true;

	SteamNetworkingUtils()->InitRelayNetworkAccess();

	XLS_LOG_INFO("steam: initialised app %u as %llu.", SteamUtils()->GetAppID(), xls::SteamUserId(SteamUser()).ConvertToUint64());
	if (config.networkAppId && config.networkAppId != SteamUtils()->GetAppID()) {
		relay::Start(config.networkAppId);
	}
	return true;
}

void SteamDispatchCallback(int id, const void* data, size_t size)
{
	// the callbacks the relay forwards (relay/main.cpp Forwarded) that a module acts on
	switch (id) {
	case LobbyChatUpdate_t::k_iCallback:
		if (size >= sizeof(LobbyChatUpdate_t)) events::OnLobbyChatUpdate(*(const LobbyChatUpdate_t*)data);
		break;
	case LobbyDataUpdate_t::k_iCallback:
		if (size >= sizeof(LobbyDataUpdate_t)) events::OnLobbyDataUpdate(*(const LobbyDataUpdate_t*)data);
		break;
	case LobbyKicked_t::k_iCallback:
		if (size >= sizeof(LobbyKicked_t)) events::OnLobbyKicked(*(const LobbyKicked_t*)data);
		break;
	case GameLobbyJoinRequested_t::k_iCallback:
		if (size >= sizeof(GameLobbyJoinRequested_t)) {
			const GameLobbyJoinRequested_t* p = (const GameLobbyJoinRequested_t*)data;
			events::OnLobbyJoinRequested(p->m_steamIDLobby, p->m_steamIDFriend);
		}
		break;
	case SteamNetworkingMessagesSessionRequest_t::k_iCallback:
		if (size >= sizeof(SteamNetworkingMessagesSessionRequest_t)) {
			events::OnNetSessionRequest(((const SteamNetworkingMessagesSessionRequest_t*)data)->m_identityRemote);
		}
		break;
	case SteamNetworkingMessagesSessionFailed_t::k_iCallback:
		if (size >= sizeof(SteamNetworkingMessagesSessionFailed_t)) {
			events::OnNetSessionFailed(((const SteamNetworkingMessagesSessionFailed_t*)data)->m_info);
		}
		break;
	default:
		break;
	}
}

void SteamStop()
{
	if (!g_ready) {
		return;
	}
	g_ready = false;
	delete g_bridge;
	g_bridge = nullptr;
	if (g_ownedByTitle) {
		return;
	}
	// Closed peer connections keep handshaking on Steam's networking thread for a few seconds,
	// so SteamAPI_Shutdown races that thread and crashes. Process exit ends the thread first.
	if (!Cfg().steamShutdownApi || NetHadPeers()) {
		XLS_LOG_INFO("steam: the Steam API stays up until the process exits.");
		return;
	}
	SteamAPI_Shutdown();
}

void SteamSetOwnedByTitle(bool ownedByTitle)
{
	g_ownedByTitle = ownedByTitle;
}

void SteamSetRunCallbacks(bool run)
{
	g_runCallbacks = run;
}

bool SteamReady()
{
	return g_ready;
}

bool SteamOnline()
{
	return g_ready && SteamUser() && SteamUser()->BLoggedOn();
}

void SteamPumpForce()
{
	std::unique_lock<std::recursive_mutex> lock(g_pumpMutex, std::try_to_lock);
	if (!lock.owns_lock()) {
		return;
	}
	if (g_pumping) {
		// A completion routine or Steam callback re-entered an X* call, the outer pump continues.
		return;
	}
	g_pumping = true;
	g_lastPumpTick = GetTickCount();
	if (g_ready && g_runCallbacks) {
		SteamAPI_RunCallbacks();
	}
	if (relay::Active()) {
		relay::Pump();
	}
	NetPump();
	AsyncPump();
	OverlayWatch();
	g_pumping = false;
}

void SteamPump()
{
	DWORD now = GetTickCount();
	if (now == g_lastPumpTick) {
		return;
	}
	SteamPumpForce();
}

CSteamID SteamLocalId()
{
	if (!g_ready || !SteamUser()) {
		return k_steamIDNil;
	}
	return xls::SteamUserId(SteamUser());
}

uint32_t SteamAppId()
{
	if (!g_ready || !SteamUtils()) {
		return Cfg().appId;
	}
	return SteamUtils()->GetAppID();
}

uint8_t SteamLanguageAsXLanguage()
{
	if (!g_ready || !SteamApps()) {
		return XLANGUAGE_ENGLISH;
	}
	std::string language = SteamApps()->GetCurrentGameLanguage();
	if (language == "japanese") return XLANGUAGE_JAPANESE;
	if (language == "german") return XLANGUAGE_GERMAN;
	if (language == "french") return XLANGUAGE_FRENCH;
	if (language == "spanish" || language == "latam") return XLANGUAGE_SPANISH;
	if (language == "italian") return XLANGUAGE_ITALIAN;
	if (language == "koreana") return XLANGUAGE_KOREAN;
	if (language == "tchinese") return XLANGUAGE_TCHINESE;
	if (language == "portuguese" || language == "brazilian") return XLANGUAGE_PORTUGUESE;
	if (language == "schinese") return XLANGUAGE_SCHINESE;
	if (language == "polish") return XLANGUAGE_POLISH;
	if (language == "russian") return XLANGUAGE_RUSSIAN;
	return XLANGUAGE_ENGLISH;
}

XUID XuidFromSteamId(CSteamID steamId)
{
	if (!steamId.IsValid()) {
		return INVALID_XUID;
	}
	return XUID_LIVE_ENABLED_FLAG | (XUID)steamId.GetAccountID();
}

CSteamID SteamIdFromXuid(XUID xuid)
{
	if (!XuidIsSteamUser(xuid)) {
		return k_steamIDNil;
	}
	return CSteamID((uint32)(xuid & 0xFFFFFFFF), k_EUniversePublic, k_EAccountTypeIndividual);
}

bool XuidIsSteamUser(XUID xuid)
{
	return IsOnlineXUID(xuid) && (xuid & 0xFFFFFFFF) != 0 && !IsGuestXUID(xuid);
}

uint64_t MachineIdFromSteamId(CSteamID steamId)
{
	// GFWL machine ids carry 0xFA in the top byte, the account id keeps them unique per player.
	return 0xFA00000000000000ULL | (uint64_t)steamId.GetAccountID();
}

}
