// mods/threads.cpp against the real game code: loads an unpacked exe's sections at its base and runs its own JobThread
// setter, frame function and "begin primitive" function, first as they are (must crash as reported), then hooked.
//   tests/threads/run.sh <folder with the unpacked exes>
#include "core/log.h"
#include "mods/lp2.h"
#include "mods/parts.h"

#include <windows.h>

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_build = 0, g_bad = 0, g_lines = 0;

namespace xls {
void LogWrite(LogLevel, const char* f, ...)
{
	va_list a;
	va_start(a, f);
	printf("      log: ");
	vprintf(f, a);
	printf("\n");
	va_end(a);
	g_lines++;
}
namespace mods {
int GameBuild() { return g_build; }
#include "detour.inc" // Detour as parts.cpp has it (run.sh)
}
}

void Check(bool ok, const char* what)
{
	printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
	g_bad += !ok;
}

struct Vas { uint32_t setter, frame, begin, primitive; };
const Vas kVas[4] = {{0x45b360, 0x45bd50, 0x672ff0, 0x18de81c}, {0x45b330, 0x45bd20, 0x6689d0, 0x18ce744},
                     {0x45b480, 0x45be70, 0x673170, 0x18df81c}, {0x45b4b0, 0x45bea0, 0x668bd0, 0x18ce744}};

jmp_buf g_back;
uintptr_t g_at, g_read;
LONG CALLBACK Fault(EXCEPTION_POINTERS* e)
{
	if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	g_at = e->ContextRecord->Eip;
	g_read = e->ExceptionRecord->ExceptionInformation[1];
	e->ContextRecord->Eip = (DWORD)(uintptr_t)+[]() { longjmp(g_back, 1); };
	e->ContextRecord->Esp = (e->ContextRecord->Esp - 256) & ~15u;
	return EXCEPTION_CONTINUE_EXECUTION;
}

const size_t kImageMax = 0x1800000;

// The exes only run at 0x400000, which is often taken by the time main runs: start again with the range allocated first.
int Again()
{
	STARTUPINFOA si{sizeof si};
	PROCESS_INFORMATION pi;
	SetEnvironmentVariableA("THREADS_TEST", "1");
	if (!CreateProcessA(nullptr, GetCommandLineA(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) return 2;
	DWORD code = 2;
	if (VirtualAllocEx(pi.hProcess, (void*)0x400000, kImageMax, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
		ResumeThread(pi.hThread);
		WaitForSingleObject(pi.hProcess, 30000);
		GetExitCodeProcess(pi.hProcess, &code);
	}
	else {
		printf("0x400000 is taken\n");
	}
	TerminateProcess(pi.hProcess, code);
	return (int)code;
}

bool Load(const char* path)
{
	FILE* f = fopen(path, "rb");
	if (!f) return false;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	rewind(f);
	auto* b = (uint8_t*)malloc(n);
	bool read = fread(b, 1, n, f) == (size_t)n;
	fclose(f);
	auto* nt = (IMAGE_NT_HEADERS*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
	auto* mem = (uint8_t*)0x400000; // main's first run reserved it
	if (!read || nt->OptionalHeader.SizeOfImage > kImageMax) return false;
	auto* s = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
		DWORD k = s->SizeOfRawData < s->Misc.VirtualSize ? s->SizeOfRawData : s->Misc.VirtualSize;
		memcpy(mem + s->VirtualAddress, b + s->PointerToRawData, k);
	}
	free(b);
	return true;
}

alignas(16) uint8_t g_main[0x15000], g_prim[0x208], g_context[0x1000], g_buffers[12][0x220], g_matrix[0x100];

void Buffers(uint32_t count)
{
	*(uint32_t*)(g_prim + 0x118) = count;
	for (uint32_t i = 0; i < 12; i++) *(void**)(g_prim + 0x28 + i * 4) = i < count ? g_buffers[i] : nullptr;
}

// config.ini's JobThread through the game's setter, one frame, then every thread draws; true: no crash
bool Run(uint32_t jobThread, uint32_t* threads)
{
	const Vas& va = kVas[g_build];
	((void(__thiscall*)(void*, uint32_t))(uintptr_t)va.setter)(g_main, jobThread);
	((void(__thiscall*)(void*))(uintptr_t)va.frame)(g_main);
	*threads = *(uint32_t*)(g_main + 0x8c);
	static volatile uint32_t i; // survives the longjmp
	for (i = 0; i < *threads; i++) {
		*(uint32_t*)(g_context + 0x48) = i;
		if (setjmp(g_back)) return false;
		void* got = ((void*(__thiscall*)(void*, void*, uint32_t, uint32_t))(uintptr_t)va.begin)(*(void**)(uintptr_t)va.primitive, g_context, 0, 0);
		if (got != g_buffers[i]) { g_at = 0; return false; }
	}
	return true;
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 3) return 2;
	if (!GetEnvironmentVariableA("THREADS_TEST", nullptr, 0)) return Again();
	g_build = atoi(argv[2]);
	if (!Load(argv[1])) { printf("can't load %s\n", argv[1]); return 2; }
	const Vas& va = kVas[g_build];
	AddVectoredExceptionHandler(1, Fault);
	// the frame function ends after the part under test; what "begin" calls next (the draw state) is skipped
	static const uint8_t leave[] = {0x5f, 0x5e, 0x5d, 0x5b, 0x8b, 0xe5, 0x5d, 0xc3};
	memcpy((void*)(uintptr_t)(va.frame + 0x2e), leave, sizeof leave);
	auto* call = (uint8_t*)(uintptr_t)(va.begin + 0x69);
	if (*call != 0xe8) { printf("begin not as expected\n"); return 2; }
	*(call + 5 + *(int32_t*)(call + 1)) = 0xc3;
	*(void**)(g_context + 0xc14) = g_matrix;
	*(uint32_t*)(g_main + 0x143a8) = 12; // the logical CPUs the game sees
	*(void**)(uintptr_t)va.primitive = g_prim;
	*(uint32_t*)(g_prim + 0x20) = 1;

	uint32_t n = 0;
	Buffers(11);
	bool fine = Run(12, &n);
	Check(!fine && n == 12 && g_at == va.begin + 0x14 && g_read == 0x3c, "stock: 11 buffers, JobThread 12 crashes as reported (read 0x3c)");
	xls::mods::ThreadsInstall((unsigned char*)0x400000);
	g_lines = 0;
	Check(Run(12, &n) && n == 11, "hooked: the same runs, on 11 threads");
	Check(*(uint32_t*)(g_main + 0x90) == 11 && g_lines == 1, "the setting is lowered, logged once");
	Check(Run(11, &n) && n == 11 && g_lines == 1, "JobThread 11 is left alone");
	Check(Run(8, &n) && n == 8 && g_lines == 1, "JobThread 8 is left alone");
	Check(Run(1, &n) && n == 1, "JobThread 1 is left alone");
	Buffers(12);
	Check(Run(12, &n) && n == 12 && g_lines == 1, "12 buffers: 12 threads still allowed");
	*(uint32_t*)(g_main + 0x143a8) = 28;
	Check(Run(28, &n) && n == 12, "28 CPUs, JobThread 28: 12 threads");
	Buffers(5);
	*(uint32_t*)(g_prim + 0x118) = 11;
	Check(Run(11, &n) && n == 5, "a buffer missing part way: only those before it");
	*(void**)(uintptr_t)va.primitive = nullptr;
	((void(__thiscall*)(void*, uint32_t))(uintptr_t)va.setter)(g_main, 28);
	((void(__thiscall*)(void*))(uintptr_t)va.frame)(g_main);
	Check(*(uint32_t*)(g_main + 0x8c) == 12, "no draw system yet: at most 12");
	printf("  %s\n", g_bad ? "FAILED" : "all passed");
	return g_bad ? 1 : 0;
}
