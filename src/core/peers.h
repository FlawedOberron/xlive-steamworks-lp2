// Who may send this machine anything beyond a QoS probe: the members of the lobbies it is in.
// Its own small lock, held across no other call, so any module may ask under its own lock
// (net.cpp's pump must not wait for the session lock: the session code takes net's under its own).
#pragma once

#include <stdint.h>

namespace xls {

// From the moment a join starts (the host may send before our join completes) or a lobby is created.
void PeersLobbyEntered(uint64_t lobby);
void PeersLobbyLeft(uint64_t lobby);
// A member left or was removed (not: lost their connection to Steam, see peers.cpp).
void PeersMemberLeft(uint64_t lobby, uint64_t steamId);
// Reads the member lists from Steam again.
void PeersRefresh();

// True for a member of a lobby we are in. An unknown sender has the lists read again first (at most
// every kRefreshMs), as a new member's first message can be here before Steam's news of them.
bool PeerInLobby(uint64_t steamId);
// The same, or anyone with "sessions": {"accept_any_peer": true}.
bool PeerAllowed(uint64_t steamId);
// Counts a dropped message and logs some of them (a flood must not fill the log).
void PeerDropped(uint64_t steamId, const char* what);

}
