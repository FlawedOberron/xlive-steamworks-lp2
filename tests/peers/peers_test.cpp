// core/peers.cpp against a pretend Steam: who counts as a lobby member, and when. From the repository root:
//   g++ -std=c++17 -Itests/peers/stub -Isrc tests/peers/peers_test.cpp src/core/peers.cpp -o /tmp/peers_test && /tmp/peers_test
#include "core/peers.h"
#include "core/config.h"
#include "core/steam.h"
#include <windows.h>
#include <stdio.h>

DWORD g_tick = 0xFFFFFF00u;   // wraps during the test
int g_logLines = 0, g_queries = 0;
std::map<uint64, std::vector<uint64>> g_steam;
namespace xls { Config& Cfg() { static Config c; return c; } }
using namespace xls;

int g_bad = 0;
void Check(bool ok, const char* what) { printf("%s  %s\n", ok ? "ok  " : "FAIL", what); g_bad += !ok; }

int main()
{
	const uint64_t L = 100, host = 1, me = 2, late = 3, stranger = 9;
	Check(!PeerAllowed(stranger), "no lobby: nobody");
	PeersLobbyEntered(L);                        // joining, Steam lists nobody yet
	Check(!PeerAllowed(host), "joining: not listed yet");
	g_steam[L] = {host, me};
	g_tick += 300;
	Check(PeerAllowed(host), "host listed: found by asking again, before our join completes");
	Check(!PeerAllowed(stranger), "stranger");
	g_steam[L].push_back(late);
	Check(!PeerAllowed(late), "new member right after a refresh: not asked again yet");
	g_tick += 300;
	Check(PeerAllowed(late), "new member a moment later");
	g_queries = 0;
	for (int i = 0; i < 100000; i++) { if (i % 1000 == 0) g_tick += 10; PeerAllowed(stranger); PeerDropped(stranger, "x"); }
	Check(g_queries <= 5, "a 1 s flood asks Steam a few times only");
	Check(g_logLines <= 11, "and logs a few lines only");
	g_steam[L] = {host, me};                     // 'late' vanishes: lost their Steam connection
	PeersRefresh(); g_tick += 600000;
	Check(PeerAllowed(late), "lost connection to Steam: still a member");
	PeersMemberLeft(L, late); g_tick += 4000;
	Check(PeerAllowed(late), "left: last packets still pass");
	PeersMemberLeft(L, late); g_tick += 2000;
	Check(!PeerAllowed(late), "left: out after 5 s");
	g_steam[L].push_back(late); PeersRefresh();
	Check(PeerAllowed(late), "came back");
	g_steam[L].clear(); PeersRefresh();
	Check(PeerAllowed(host), "we lost the Steam lobby: the match goes on");
	PeersMemberLeft(L + 1, host);
	Check(PeerAllowed(host), "leaving another lobby changes nothing here");
	PeersLobbyLeft(L); g_tick += 300;
	Check(!PeerAllowed(host) && !PeerAllowed(late), "we left: nobody");
	Cfg().sessionsAcceptAnyPeer = true;
	Check(PeerAllowed(stranger) && !PeerInLobby(stranger), "accept_any_peer: game data yes, mod messages no");
	printf(g_bad ? "%d FAILED\n" : "all passed\n", g_bad);
	return g_bad != 0;
}
