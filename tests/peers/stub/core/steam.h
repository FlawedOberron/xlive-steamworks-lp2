#pragma once
#include <stdint.h>
#include <map>
#include <vector>
typedef uint64_t uint64;
struct CSteamID { uint64 v; explicit CSteamID(uint64 x = 0) : v(x) {} uint64 ConvertToUint64() const { return v; } };
extern std::map<uint64, std::vector<uint64>> g_steam;   // what Steam would list
extern int g_queries;
struct ISteamMatchmaking { int GetNumLobbyMembers(CSteamID l) { g_queries++; return (int)g_steam[l.v].size(); } };
namespace xls {
inline bool SteamReady() { return true; }
inline ISteamMatchmaking* SteamMatchmaking() { static ISteamMatchmaking mm; return &mm; }
inline CSteamID LobbyMember(ISteamMatchmaking*, CSteamID l, int i) { return CSteamID(g_steam[l.v][i]); }
}
