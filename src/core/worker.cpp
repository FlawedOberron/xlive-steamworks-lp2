#include "core/worker.h"

#include "core/config.h"
#include "core/log.h"
#include "core/utils.h"
#include "core/worker_proto.h"

#include <mutex>

namespace xls {

using namespace worker;

namespace {

Shared* g_shared = nullptr;
HANDLE g_job = nullptr, g_done = nullptr, g_crash = nullptr, g_dumped = nullptr, g_process = nullptr;
std::mutex g_jobMutex;
volatile LONG g_dumps = 0;
const LONG kMaxDumps = 3; // the handler also sees faults the game deals with itself
const DWORD kJobMs = 5 * 60 * 1000;

bool CopyPath(wchar_t (&to)[kPath], const std::wstring& from)
{
	if (from.size() >= kPath) {
		return false;
	}
	wcscpy(to, from.c_str());
	return true;
}

bool Alive()
{
	return g_process && WaitForSingleObject(g_process, 0) == WAIT_TIMEOUT;
}

}

void WorkerStart()
{
	if (g_shared || !Cfg().helperProcess) {
		return;
	}
	DWORD pid = GetCurrentProcessId();
	HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), Name(pid, L"map").c_str());
	Shared* s = map ? (Shared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)) : nullptr;
	g_job = CreateEventW(nullptr, FALSE, FALSE, Name(pid, L"job").c_str());
	g_done = CreateEventW(nullptr, FALSE, FALSE, Name(pid, L"done").c_str());
	g_crash = CreateEventW(nullptr, FALSE, FALSE, Name(pid, L"crash").c_str());
	g_dumped = CreateEventW(nullptr, FALSE, FALSE, Name(pid, L"dumped").c_str());
	std::wstring dir = ModuleDirectory();
	if (!s || !g_job || !g_done || !g_crash || !g_dumped || !CopyPath(s->dumpDir, Cfg().modCacheDir + L"crash\\") ||
	    !CopyPath(s->log, dir + L"xlive_worker.log")) {
		XLS_LOG_WARN("worker: can't set up the helper (%lu); map packages unpack in the game.", GetLastError());
		return;
	}
	s->version = kVersion;
	s->magic = kMagic;
	std::wstring exe = dir + L"xlive_relay.exe";
	std::wstring cmd = L"\"" + exe + L"\" --worker " + std::to_wstring(pid);
	STARTUPINFOW si{};
	si.cb = sizeof si;
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
		XLS_LOG_WARN("worker: can't start %ls (%lu); map packages unpack in the game, no crash dumps.", exe.c_str(), GetLastError());
		return;
	}
	CloseHandle(pi.hThread);
	g_process = pi.hProcess;
	g_shared = s;
	XLS_LOG_INFO("worker: helper started (process %lu).", pi.dwProcessId);
}

WorkerUnpack WorkerUnpackMap(const std::wstring& zip, int from, int to, const std::wstring& dir, int* files, int* refs, std::string* notes)
{
	std::lock_guard<std::mutex> lock(g_jobMutex);
	if (!g_shared || !Alive() || !CopyPath(g_shared->zip, zip) || !CopyPath(g_shared->dir, dir)) {
		return WorkerUnpack::kUnavailable;
	}
	g_shared->from = from;
	g_shared->to = to;
	g_shared->ok = 0;
	ResetEvent(g_done);
	SetEvent(g_job);
	HANDLE both[] = {g_done, g_process};
	DWORD got = WaitForMultipleObjects(2, both, FALSE, kJobMs);
	if (got != WAIT_OBJECT_0) {
		// it must not still be writing these files when the game writes them
		TerminateProcess(g_process, 1);
		WaitForSingleObject(g_process, 5000);
		XLS_LOG_WARN("worker: the helper %s while unpacking; unpacking in the game.", got == WAIT_TIMEOUT ? "got stuck" : "ended");
		return WorkerUnpack::kUnavailable;
	}
	*files = g_shared->files;
	*refs = g_shared->refs;
	g_shared->notes[sizeof g_shared->notes - 1] = 0;
	*notes = g_shared->notes;
	return g_shared->ok ? WorkerUnpack::kDone : WorkerUnpack::kFailed;
}

void WorkerCrashDump(void* pointers)
{
	if (!g_shared || !Alive() || InterlockedIncrement(&g_dumps) > kMaxDumps) {
		return;
	}
	static volatile LONG busy = 0;
	if (InterlockedExchange(&busy, 1)) {
		return; // another thread's dump is being written: it has every thread in it
	}
	g_shared->thread = GetCurrentThreadId();
	g_shared->pointers = (uint32_t)(uintptr_t)pointers;
	g_shared->dumped = 0;
	ResetEvent(g_dumped);
	SetEvent(g_crash);
	HANDLE both[] = {g_dumped, g_process};
	DWORD got = WaitForMultipleObjects(2, both, FALSE, 15000);
	if (got == WAIT_OBJECT_0 && g_shared->dumped) {
		XLS_LOG_ERROR("crash: dump written to %ls.", g_shared->dumpName);
	}
	else {
		XLS_LOG_ERROR("crash: no dump (%s).", got == WAIT_OBJECT_0 ? "the helper couldn't write it, see xlive_worker.log" : "the helper didn't answer");
	}
	InterlockedExchange(&busy, 0);
}

}
