// xlive_relay.exe --worker <game pid>: work for the game that needn't be in its 2 GB (core/worker.cpp starts it). No
// Steam here. It unpacks map packages (mods/unpack.cpp) and writes the game's crash dumps; it ends with the game.
#include "worker.h"

#include "core/redact.h"
#include "core/worker_proto.h"
#include "mods/unpack.h"

#include <windows.h>

#include <dbghelp.h>
#include <stdarg.h>
#include <stdio.h>

#include <algorithm>
#include <new>
#include <string>
#include <vector>

using namespace xls::worker;

namespace {

Shared* g_s = nullptr;
HANDLE g_game = nullptr, g_job = nullptr, g_done = nullptr, g_crash = nullptr, g_dumped = nullptr;
DWORD g_pid = 0;
CRITICAL_SECTION g_logLock;

void Log(const char* fmt, ...)
{
	EnterCriticalSection(&g_logLock);
	if (FILE* f = _wfopen(g_s->log, L"a")) {
		SYSTEMTIME t;
		GetLocalTime(&t);
		fprintf(f, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
		char message[2048];
		va_list a;
		va_start(a, fmt);
		vsnprintf(message, sizeof(message), fmt, a);
		va_end(a);
		// as the game's log (core/log.cpp): no user folder, ids or addresses, people post it publicly
		fprintf(f, "%s\n", xls::redact::Scrub(message).c_str());
		fclose(f);
	}
	LeaveCriticalSection(&g_logLock);
}

void Unpack()
{
	xls::mods::UnpackResult r;
	bool ok = false;
	DWORD t = GetTickCount();
	try {
		ok = xls::mods::UnpackPackage(g_s->zip, g_s->from, g_s->to, g_s->dir, &r);
	}
	catch (const std::bad_alloc&) {
		r.notes += "the helper ran out of memory; ";
	}
	g_s->files = r.files;
	g_s->refs = r.refs;
	snprintf(g_s->notes, sizeof g_s->notes, "%s", r.notes.c_str());
	g_s->ok = ok;
	Log("unpack %ls slot %d: %s, %d files, %lu ms %s", g_s->zip, g_s->to, ok ? "ok" : "FAILED", r.files, GetTickCount() - t, r.notes.c_str());
}

DWORD WINAPI Jobs(LPVOID)
{
	for (;;) {
		WaitForSingleObject(g_job, INFINITE);
		Unpack();
		SetEvent(g_done);
	}
}

// Keeps the newest `keep` dumps.
void Prune(const std::wstring& dir, size_t keep)
{
	std::vector<std::wstring> names; // crash-YYYYMMDD-HHMMSS-n.dmp: name order is time order
	WIN32_FIND_DATAW f;
	HANDLE h = FindFirstFileW((dir + L"crash-*.dmp").c_str(), &f);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	do {
		names.push_back(f.cFileName);
	} while (FindNextFileW(h, &f));
	FindClose(h);
	std::sort(names.begin(), names.end());
	for (size_t i = 0; i + keep < names.size(); i++) {
		DeleteFileW((dir + names[i]).c_str());
	}
}

typedef BOOL(WINAPI* WriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

void Dump()
{
	static int n = 0;
	std::wstring dir = g_s->dumpDir;
	for (size_t i = 3; i < dir.size(); i++) {
		if (dir[i] == L'\\') {
			CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
		}
	}
	Prune(dir, 4);
	SYSTEMTIME t;
	GetLocalTime(&t);
	wchar_t name[64];
	_snwprintf(name, 64, L"crash-%04d%02d%02d-%02d%02d%02d-%d.dmp", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, ++n);
	std::wstring path = dir + name;
	HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
	WriteDumpFn write = dbghelp ? (WriteDumpFn)(void*)GetProcAddress(dbghelp, "MiniDumpWriteDump") : nullptr;
	HANDLE file = write ? CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr) : INVALID_HANDLE_VALUE;
	if (file == INVALID_HANDLE_VALUE) {
		Log("dump: %s (%lu)", write ? "can't create the file" : "no MiniDumpWriteDump", GetLastError());
		return;
	}
	MINIDUMP_EXCEPTION_INFORMATION e{g_s->thread, (PEXCEPTION_POINTERS)(uintptr_t)g_s->pointers, TRUE};
	// stacks, what they point at, modules and threads: a few MB, not the game's memory
	MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
	BOOL ok = write(g_game, g_pid, file, type, g_s->pointers ? &e : nullptr, nullptr, nullptr);
	if (!ok) { // an older dbghelp: the plain kind
		SetFilePointer(file, 0, nullptr, FILE_BEGIN);
		SetEndOfFile(file);
		ok = write(g_game, g_pid, file, MiniDumpNormal, g_s->pointers ? &e : nullptr, nullptr, nullptr);
	}
	DWORD err = GetLastError(), size = GetFileSize(file, nullptr);
	CloseHandle(file);
	if (!ok) {
		Log("dump: MiniDumpWriteDump failed (0x%lx)", err);
		DeleteFileW(path.c_str());
		return;
	}
	Log("dump: %ls, %lu KB", path.c_str(), size / 1024);
	_snwprintf(g_s->dumpName, kPath - 1, L"%ls", path.c_str());
	g_s->dumped = 1;
}

}

int WorkerMain(unsigned pid)
{
	g_pid = pid;
	InitializeCriticalSection(&g_logLock);
	HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, Name(pid, L"map").c_str());
	g_s = map ? (Shared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)) : nullptr;
	if (!g_s || g_s->magic != kMagic || g_s->version != kVersion) {
		return 3;
	}
	g_job = OpenEventW(EVENT_ALL_ACCESS, FALSE, Name(pid, L"job").c_str());
	g_done = OpenEventW(EVENT_ALL_ACCESS, FALSE, Name(pid, L"done").c_str());
	g_crash = OpenEventW(EVENT_ALL_ACCESS, FALSE, Name(pid, L"crash").c_str());
	g_dumped = OpenEventW(EVENT_ALL_ACCESS, FALSE, Name(pid, L"dumped").c_str());
	g_game = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid);
	if (!g_job || !g_done || !g_crash || !g_dumped || !g_game) {
		return 4;
	}
	DeleteFileW(g_s->log);
	Log("worker for process %u", pid);
	if (!CreateThread(nullptr, 0, Jobs, nullptr, 0, nullptr)) {
		return 5;
	}
	HANDLE waits[] = {g_game, g_crash};
	while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
		Dump();
		SetEvent(g_dumped);
	}
	DWORD code = 0;
	GetExitCodeProcess(g_game, &code);
	Log("the game ended (code 0x%lx); leaving", code);
	ExitProcess(0);
}
