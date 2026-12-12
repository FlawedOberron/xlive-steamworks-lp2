// The shared memory between the game (core/worker.cpp) and xlive_relay.exe --worker <game pid> (relay/worker.cpp).
// Both are 32-bit. Named by the game's pid, with four auto-reset events: job, done, crash, dumped. Not pipes: those need
// inheritable handles, and a second helper started meanwhile would keep the network relay's pipe open.
#pragma once

#include <windows.h>

#include <stdint.h>

#include <string>

namespace xls::worker {

const uint32_t kMagic = 0x4b574c58; // "XLWK"
const uint32_t kVersion = 1;        // bump when Shared changes: another version's helper leaves, the game does the work
const size_t kPath = 600;

struct Shared {
	uint32_t magic, version;
	wchar_t dumpDir[kPath]; // with a trailing backslash
	wchar_t log[kPath];
	// job: unpack a map package
	wchar_t zip[kPath], dir[kPath];
	int32_t from, to;
	int32_t ok, files, refs;
	char notes[1024];
	// crash: write a minidump
	uint32_t thread, pointers; // EXCEPTION_POINTERS* in the game (0: none)
	int32_t dumped;
	wchar_t dumpName[kPath];
};

inline std::wstring Name(uint32_t pid, const wchar_t* what)
{
	return L"Local\\xls-worker-" + std::to_wstring(pid) + L"-" + what;
}

}
