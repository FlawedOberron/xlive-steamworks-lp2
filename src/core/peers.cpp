#include "core/peers.h"

#include "core/config.h"
#include "core/log.h"
#include "core/steam.h"

#include <windows.h>

#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace xls {

namespace {

const DWORD kRefreshMs = 250;
const DWORD kLeftGraceMs = 5000;   // a leaver's last packets (their goodbye) may trail Steam's news
const size_t kMaxLogged = 32;

// A member stays one until Steam says they left. One who only vanished from the list (they, or we,
// lost the connection to the Steam servers) may well still be playing: peer traffic doesn't need it.
struct Member {
	bool left = false;
	DWORD leftAt = 0;
};

std::mutex g_mutex;
std::map<uint64_t, std::map<uint64_t, Member>> g_lobbies;
bool g_refreshed = false;
DWORD g_refreshedAt = 0;
std::set<uint64_t> g_logged;
uint64_t g_drops = 0;

// Under g_mutex.
bool Known(uint64_t steamId)
{
	for (const auto& lobby : g_lobbies) {
		auto it = lobby.second.find(steamId);
		if (it != lobby.second.end() && (!it->second.left || GetTickCount() - it->second.leftAt < kLeftGraceMs)) {
			return true;
		}
	}
	return false;
}

}

void PeersLobbyEntered(uint64_t lobby)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_lobbies[lobby];
	}
	PeersRefresh();
}

void PeersLobbyLeft(uint64_t lobby)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_lobbies.erase(lobby);
}

void PeersMemberLeft(uint64_t lobby, uint64_t steamId)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_lobbies.find(lobby);
	if (it == g_lobbies.end()) {
		return;
	}
	auto member = it->second.find(steamId);
	if (member != it->second.end() && !member->second.left) {
		member->second.left = true;
		member->second.leftAt = GetTickCount();
	}
}

void PeersRefresh()
{
	std::vector<uint64_t> lobbies;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_refreshed = true;
		g_refreshedAt = GetTickCount();
		for (const auto& lobby : g_lobbies) {
			lobbies.push_back(lobby.first);
		}
	}
	if (!SteamReady() || !SteamMatchmaking()) {
		return;
	}
	for (uint64_t lobby : lobbies) {
		CSteamID id((uint64)lobby);
		std::vector<uint64_t> members;   // asked without the lock: the relay's helper answers over a pipe
		int count = SteamMatchmaking()->GetNumLobbyMembers(id);
		for (int i = 0; i < count; i++) {
			members.push_back(LobbyMember(SteamMatchmaking(), id, i).ConvertToUint64());
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		auto it = g_lobbies.find(lobby);
		if (it == g_lobbies.end()) {
			continue;   // left meanwhile
		}
		for (uint64_t member : members) {
			if (member) {
				it->second[member] = Member();
			}
		}
	}
}

bool PeerInLobby(uint64_t steamId)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (Known(steamId)) {
			return true;
		}
		if (g_lobbies.empty() || (g_refreshed && GetTickCount() - g_refreshedAt < kRefreshMs)) {
			return false;
		}
	}
	PeersRefresh();
	std::lock_guard<std::mutex> lock(g_mutex);
	return Known(steamId);
}

bool PeerAllowed(uint64_t steamId)
{
	return Cfg().sessionsAcceptAnyPeer || PeerInLobby(steamId);
}

void PeerDropped(uint64_t steamId, const char* what)
{
	uint64_t drops;
	bool first;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		drops = ++g_drops;
		first = g_logged.size() < kMaxLogged && g_logged.insert(steamId).second;
	}
	if (first || drops % 10000 == 0) {
		XLS_LOG_INFO("peers: dropped %s from %llu (%llu dropped so far).", what, (unsigned long long)steamId, (unsigned long long)drops);
	}
}

}
