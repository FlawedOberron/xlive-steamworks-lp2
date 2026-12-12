// The helper process for work that needn't use the game's 2 GB of address space: unpacking map packages, and crash
// dumps (a process that is out of memory or corrupt can't be relied on to write its own). xlive_relay.exe --worker,
// its own process beside the network relay, so unpacking never delays packets.
#pragma once

#include <string>

#include <stdint.h>

namespace xls {

void WorkerStart(); // config mods.helper_process (default on)

enum class WorkerUnpack { kUnavailable, kFailed, kDone }; // kUnavailable: no (working) helper, do it here
WorkerUnpack WorkerUnpackMap(const std::wstring& zip, int from, int to, const std::wstring& dir, int* files, int* refs, std::string* notes);

// From the crash handler: waits for the helper's dump (15 s at most), then its file name is in the log. pointers may
// be null. Allocates nothing before the dump is written.
void WorkerCrashDump(void* pointers);

}
