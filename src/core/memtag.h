#pragma once

#include <stdint.h>

// What part of this DLL an allocation belongs to, for the memory log's breakdown of our own memory: a thread's
// current tag (set by MemScope at the mod's entry points and thread starts) is stored with each block it allocates.
namespace xls {

enum MemTag : uint8_t {
	kMemOther = 0,   // anything not under a scope
	kMemOverlay,     // the ImGui overlay: fonts, panels
	kMemModFiles,    // mod files: the file index, map packages, generated game files, map pictures
	kMemParts,       // character part packages and sets
	kMemMapLogic,    // a map's navmesh, bot zones, volumes, spawn points
	kMemNetwork,     // transfers, relay, Discord, the updater, script / rules sync
	kMemTagCount
};

extern thread_local uint8_t g_memTag;

const char* MemTagName(int tag);

struct MemScope {
	uint8_t was;
	explicit MemScope(MemTag tag) : was(g_memTag) { g_memTag = tag; }
	~MemScope() { g_memTag = was; }
	MemScope(const MemScope&) = delete;
	MemScope& operator=(const MemScope&) = delete;
};

} // namespace xls
