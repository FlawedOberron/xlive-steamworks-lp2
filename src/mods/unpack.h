// Unpacks a map package's files for an online map slot. No log, config or game access: xlive_relay.exe's worker mode
// (relay/worker.cpp) runs it outside the game's 2 GB, packages.cpp runs it in the game when the helper can't.
#pragma once

#include <string>

namespace xls::mods {

struct UnpackResult {
	int files = 0, refs = 0; // files written, map-number references renumbered
	std::string notes;       // what went wrong (also when it worked: a thumbnail that couldn't be written)
};

// A zip entry name we unpack: "nativePC/..." without "..", drive letters or empty parts.
bool SafeEntryName(const std::string& name);
// Throws std::bad_alloc when it finds no room.
bool UnpackPackage(const std::wstring& zip, int from, int to, const std::wstring& dir, UnpackResult* out);

}
