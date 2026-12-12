#include "core/memtag.h"
#include "mods/lp2.h"

#include "core/log.h"
#include "core/utils.h"
#include "core/worker.h"

#include <windows.h>

#include <algorithm>
#include <string>
#include <vector>
#include <mutex>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <exception>
#include <malloc.h>
#include <new>
#include <typeinfo>

// Crash log: a vectored handler that writes faults (access violations and the like) to the log with
// the module + offset of the faulting instruction, the registers and the return addresses on the
// stack, in the exe's preferred-base terms (0x400000) so they match the disassembly. It sees
// first-chance exceptions, so a fault the game handles itself is logged too (rare); it never
// handles anything.

namespace xls::mods {

// What this DLL itself has allocated (its C++ allocations and ImGui's), so the memory lines can tell our share
// from the game's: counted by the operator new / delete at the end of this file.
std::atomic<long long> g_ownBytes{0};
std::atomic<long> g_ownBlocks{0};
std::atomic<long long> g_tagBytes[kMemTagCount];

} // namespace xls::mods

namespace xls {
thread_local uint8_t g_memTag = kMemOther;

const char* MemTagName(int tag)
{
	static const char* const kNames[kMemTagCount] = {"other", "overlay", "mod files", "parts", "map logic", "network"};
	return tag >= 0 && tag < kMemTagCount ? kNames[tag] : "?";
}
} // namespace xls

namespace xls::mods {

// Each block carries a 16-byte header (keeps malloc's alignment): its size and the tag it was counted under, so a
// free on another thread takes it off the right part.
const size_t kOwnHeader = 16;

void* CountedMalloc(size_t size)
{
	auto* raw = (uint8_t*)malloc(size + kOwnHeader);
	if (!raw) {
		return nullptr;
	}
	uint8_t tag = g_memTag < kMemTagCount ? g_memTag : kMemOther;
	*(uint32_t*)raw = (uint32_t)size;
	raw[4] = tag;
	g_ownBytes += (long long)size;
	g_tagBytes[tag] += (long long)size;
	g_ownBlocks++;
	return raw + kOwnHeader;
}

void CountedFree(void* p)
{
	if (p) {
		uint8_t* raw = (uint8_t*)p - kOwnHeader;
		long long size = *(uint32_t*)raw;
		g_ownBytes -= size;
		g_tagBytes[raw[4] < kMemTagCount ? raw[4] : kMemOther] -= size;
		g_ownBlocks--;
		free(raw);
	}
}

// "overlay 4.2 MB, mod files 3.1 MB, ..." biggest first
std::string OwnBreakdown()
{
	std::pair<long long, int> parts[kMemTagCount];
	for (int i = 0; i < kMemTagCount; i++) {
		parts[i] = {g_tagBytes[i].load(), i};
	}
	std::sort(parts, parts + kMemTagCount, [](const auto& a, const auto& b) { return a.first > b.first; });
	std::string out;
	for (const auto& [bytes, tag] : parts) {
		if (bytes >= 51 * 1024) {
			out += FormatA("%s%s %.1f MB", out.empty() ? "" : ", ", MemTagName(tag), (double)bytes / (1024.0 * 1024.0));
		}
	}
	return out;
}

namespace {

volatile LONG g_logged = 0;
const LONG kMaxLogged = 8;

// "LP2DX11.exe 0x8652c0" (exe: preferred-base address) or "steam_api.dll+0x1234"
void Describe(uintptr_t addr, char* out, size_t size)
{
	HMODULE mod = nullptr;
	char name[MAX_PATH] = "?";
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod) && mod) {
		char path[MAX_PATH];
		if (GetModuleFileNameA(mod, path, sizeof(path))) {
			const char* slash = strrchr(path, '\\');
			lstrcpynA(name, slash ? slash + 1 : path, sizeof(name));
		}
		uintptr_t rva = addr - (uintptr_t)mod;
		if (mod == GetModuleHandleW(nullptr)) {
			_snprintf(out, size, "%s 0x%x", name, (unsigned)(rva + 0x400000));
		}
		else {
			_snprintf(out, size, "%s+0x%x", name, (unsigned)rva);
		}
	}
	else {
		_snprintf(out, size, "0x%08x", (unsigned)addr);
	}
	out[size - 1] = 0;
}

bool IsCode(uintptr_t addr)
{
	MEMORY_BASIC_INFORMATION mbi;
	if (addr < 0x10000 || !VirtualQuery((void*)addr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || mbi.Type != MEM_IMAGE) {
		return false;
	}
	return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* info)
{
	DWORD code = info->ExceptionRecord->ExceptionCode;
	switch (code) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_STACK_OVERFLOW:
	case EXCEPTION_PRIV_INSTRUCTION:
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
	case 0xC0000409: // stack buffer overrun / fail fast
		break;
	default:
		return EXCEPTION_CONTINUE_SEARCH;
	}
	if (InterlockedIncrement(&g_logged) > kMaxLogged) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	char where[MAX_PATH + 32];
	Describe((uintptr_t)info->ExceptionRecord->ExceptionAddress, where, sizeof(where));
	const ULONG_PTR* p = info->ExceptionRecord->ExceptionInformation;
	if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
		XLS_LOG_ERROR("crash: access violation (%s 0x%08x) at %s, thread %u.", p[0] == 0 ? "read" : p[0] == 1 ? "write" : "execute",
		              (unsigned)p[1], where, (unsigned)GetCurrentThreadId());
	}
	else {
		XLS_LOG_ERROR("crash: exception 0x%08x at %s, thread %u.", (unsigned)code, where, (unsigned)GetCurrentThreadId());
	}
#if defined(_M_IX86) || defined(__i386__)
	const CONTEXT* c = info->ContextRecord;
	XLS_LOG_ERROR("crash: eax %08x ebx %08x ecx %08x edx %08x esi %08x edi %08x ebp %08x esp %08x", (unsigned)c->Eax, (unsigned)c->Ebx,
	              (unsigned)c->Ecx, (unsigned)c->Edx, (unsigned)c->Esi, (unsigned)c->Edi, (unsigned)c->Ebp, (unsigned)c->Esp);
	// return addresses: stack words that point into executable image memory (a call trail, with some noise)
	const uintptr_t* sp = (const uintptr_t*)c->Esp;
	int found = 0;
	for (int i = 0; i < 512 && found < 12; i++) {
		MEMORY_BASIC_INFORMATION mbi;
		if (!VirtualQuery(sp + i, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
			break;
		}
		if (IsCode(sp[i])) {
			Describe(sp[i], where, sizeof(where));
			XLS_LOG_ERROR("crash:   [esp+0x%03x] %s", i * 4, where);
			found++;
		}
	}
	// Raw memory, for crashes the trail can't explain (a jump through a bad pointer): the stack top, the code at eip and
	// what each register points at. A first word inside the exe's data is that object's vtable.
	auto dump = [](const char* name, uintptr_t at, int words) {
		if (at < 0x10000 || IsBadReadPtr((const void*)at, words * 4)) {
			return;
		}
		const uint32_t* p = (const uint32_t*)at;
		for (int i = 0; i < words; i += 8) {
			XLS_LOG_ERROR("crash: %s %08x: %08x %08x %08x %08x %08x %08x %08x %08x", name, (unsigned)(at + i * 4), p[i], p[i + 1], p[i + 2], p[i + 3], p[i + 4], p[i + 5], p[i + 6], p[i + 7]);
		}
	};
	dump("esp", c->Esp, 32);
	dump("eip", c->Eip - 16, 16);
	dump("ebx", c->Ebx, 16);
	dump("ecx", c->Ecx, 16);
	dump("edx", c->Edx, 16);
	dump("esi", c->Esi, 16);
	dump("edi", c->Edi, 16);
	dump("ebp", c->Ebp, 16);
#endif
	WorkerCrashDump(info);
	return EXCEPTION_CONTINUE_SEARCH;
}

}

// An uncaught C++ exception (out of memory, a bad container access) ends the game through std::terminate, which
// the exception handler doesn't see: say what it was before the process goes.
void Terminate()
{
	const char* what = "unknown";
	std::string type = "?";
	try {
		if (std::exception_ptr e = std::current_exception()) {
			std::rethrow_exception(e);
		}
		what = "no exception (std::terminate called directly)";
	}
	catch (const std::exception& e) {
		type = typeid(e).name();
		XLS_LOG_ERROR("crash: uncaught C++ exception %s (%s), thread %u.", type.c_str(), e.what(), (unsigned)GetCurrentThreadId());
		WorkerCrashDump(nullptr);
		abort();
	}
	catch (...) {
	}
	XLS_LOG_ERROR("crash: std::terminate: %s, thread %u.", what, (unsigned)GetCurrentThreadId());
	WorkerCrashDump(nullptr);
	abort();
}

namespace {

// Address space: LP2 is 32-bit, 2 GB unless the exe is Large Address Aware (4 GB on a 64-bit system). The game's
// "ERR08 : Memory overrun" (a failed CreateTexture2D / allocation) is most likely that running out, so the log shows
// the limit at start, then free space and the largest free block (big textures need one piece) every 30 s while it
// moved by 64 MB or more, and at every game message box.
struct Space {
	uint64_t limitMb, freeMb, largestMb, reservedMb, committedMb;
	uint64_t imageMb, mappedMb, privateMb, above2gMb; // committed by kind; everything in use above 0x80000000
	uintptr_t bigBase[3];                              // the largest allocations (reserved + committed), biggest first
	uint64_t bigMb[3];
};

Space MeasureSpace()
{
	Space s{};
	MEMORYSTATUSEX ms{sizeof ms};
	if (GlobalMemoryStatusEx(&ms)) {
		s.limitMb = ms.ullTotalVirtual >> 20;
	}
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	uintptr_t at = (uintptr_t)si.lpMinimumApplicationAddress, end = (uintptr_t)si.lpMaximumApplicationAddress;
	uint64_t free = 0, largest = 0, reserved = 0, committed = 0, image = 0, mapped = 0, priv = 0, above = 0;
	uintptr_t allocBase = 0;
	uint64_t allocSize = 0;
	auto endAlloc = [&] {
		for (int i = 0; i < 3; i++) {
			if (allocSize > (s.bigMb[i] << 20)) {
				for (int j = 2; j > i; j--) {
					s.bigMb[j] = s.bigMb[j - 1];
					s.bigBase[j] = s.bigBase[j - 1];
				}
				s.bigMb[i] = allocSize >> 20;
				s.bigBase[i] = allocBase;
				break;
			}
		}
	};
	MEMORY_BASIC_INFORMATION mbi;
	while (at < end && VirtualQuery((void*)at, &mbi, sizeof mbi) == sizeof mbi) {
		if (mbi.State == MEM_FREE) {
			free += mbi.RegionSize;
			largest = mbi.RegionSize > largest ? mbi.RegionSize : largest;
		}
		else {
			if ((uintptr_t)mbi.AllocationBase != allocBase) {
				endAlloc();
				allocBase = (uintptr_t)mbi.AllocationBase;
				allocSize = 0;
			}
			allocSize += mbi.RegionSize;
			if ((uintptr_t)mbi.BaseAddress >= 0x80000000u) {
				above += mbi.RegionSize;
			}
			if (mbi.State == MEM_RESERVE) {
				reserved += mbi.RegionSize;
			}
			else {
				committed += mbi.RegionSize;
				(mbi.Type == MEM_IMAGE ? image : mbi.Type == MEM_MAPPED ? mapped : priv) += mbi.RegionSize;
			}
		}
		uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
		if (next <= at) {
			break;
		}
		at = next;
	}
	s.freeMb = free >> 20;
	s.largestMb = largest >> 20;
	s.reservedMb = reserved >> 20;
	s.committedMb = committed >> 20;
	endAlloc();
	s.imageMb = image >> 20;
	s.mappedMb = mapped >> 20;
	s.privateMb = priv >> 20;
	s.above2gMb = above >> 20;
	return s;
}

void LogSpace(const char* why, const Space& s)
{
	XLS_LOG_INFO("memory (%s): %llu MB free of %llu MB (largest free block %llu MB), %llu MB committed, %llu MB reserved.", why,
	             (unsigned long long)s.freeMb, (unsigned long long)s.limitMb, (unsigned long long)s.largestMb,
	             (unsigned long long)s.committedMb, (unsigned long long)s.reservedMb);
	char big[160] = "";
	for (int i = 0, n = 0; i < 3 && s.bigMb[i]; i++) {
		HMODULE owner = nullptr;
		char name[MAX_PATH] = "";
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       (LPCSTR)s.bigBase[i], &owner) && owner) {
			GetModuleFileNameA(owner, name, sizeof name);
		}
		const char* base = strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name;
		n += snprintf(big + n, sizeof big - n, "%s%llu MB at %08x%s%s", i ? ", " : "", (unsigned long long)s.bigMb[i],
		              (unsigned)s.bigBase[i], *base ? " " : "", base);
		if (n >= (int)sizeof big) {
			break;
		}
	}
	XLS_LOG_INFO("memory (%s): committed: %llu MB heap, %llu MB code, %llu MB files; %llu MB in use above 2 GB (none of that "
	             "fits without Large Address Aware); largest allocations: %s.", why, (unsigned long long)s.privateMb,
	             (unsigned long long)s.imageMb, (unsigned long long)s.mappedMb, (unsigned long long)s.above2gMb, big);
	XLS_LOG_INFO("memory (%s): this DLL's own allocations: %.1f MB in %ld blocks (%s; the rest is the game, the graphics "
	             "driver and other libraries).", why, (double)g_ownBytes.load() / (1024.0 * 1024.0), g_ownBlocks.load(),
	             OwnBreakdown().c_str());
}

// Whether the upper 2 GB can be used: an LAA exe on 64-bit Windows, or Wine told to treat it as one
// (WINE_LARGE_ADDRESS_AWARE=1, which leaves the exe's flag alone). Wine reports 4095 MB either way and keeps the
// upper half as one reserved block when it can't be used.
bool UpperHalfUsable(uint64_t limitMb)
{
	if (limitMb < 3000) {
		return false;
	}
	MEMORY_BASIC_INFORMATION mbi;
	if (VirtualQuery((void*)0x80000000u, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_RESERVE &&
	    (uintptr_t)mbi.AllocationBase == 0x80000000u && mbi.RegionSize >= 0x70000000u) {
		return false;
	}
	return true;
}

// What the game loads, by kind: each .arc it opens (overlay.cpp's CreateFile hooks) is read for its table of contents
// and its files' unpacked sizes are added up by type, then logged once loading has been quiet for 3 s. These are sizes
// of what was loaded, not of what is held now (the game frees and reloads; textures also have a graphics driver copy).
// generated 2026-11-19 from the game's .arc files: class hash (~crc32(name) & 0x7fffffff) -> category
const char* const kFileCats[] = {"textures", "shaders", "sound", "navmesh + AI", "collision", "models", "animation", "effects", "menus", "layout + scripts", "other"};
const struct { uint32_t hash; uint8_t cat; } kFileTypes[] = {
	{0x241f5deb, 0}, // rTexture
	{0x02358e1a, 1}, // rShaderPackage
	{0x7e33a16c, 2}, // rSoundPackage
	{0x58a15856, 5}, // rModel
	{0x51fc779f, 4}, // rCollision
	{0x76820d81, 6}, // rMotionList
	{0x7d1530c2, 2}, // rSoundSourceMusic
	{0x6d5ae854, 7}, // rEffectList
	{0x36e29465, 4}, // rHkCollision
	{0x56cf93d4, 3}, // rAINavigationMeshList
	{0x1bcc4966, 2}, // rSoundRequest
	{0x3fda9b90, 8}, // rFlashMessage
	{0x20fa758c, 8}, // rFlash
	{0x12191ba1, 7}, // rEffectProvider
	{0x37b53731, 3}, // rIntelligenceBox
	{0x257d2f7c, 5}, // rSwingModel
	{0x711bd05e, 9}, // rObjSet
	{0x2739b57c, 5}, // rGrass
	{0x4c0db839, 9}, // rScheduler
	{0x1c775347, 9}, // rSceneBox2
	{0x4ca26828, 2}, // rSoundMotionSe
	{0x5af4e4fe, 6}, // rMotion
	{0x66b45610, 3}, // rAIFSM
	{0x39c52040, 9}, // rCameraList
	{0x69a5c538, 5}, // rDeformWeightMap
	{0x30fc745f, 2}, // rSoundSubMixer
	{0x02833703, 7}, // rEffectStrip
	{0x5f36b659, 3}, // rAIWayPoint
	{0x2d12e086, 2}, // rSoundRandom
	{0x67015ae5, 4}, // rWaterBoundary
	{0x2e590330, 9}, // rScrList
	{0x38f66fc3, 2}, // rSoundSeGenerator
	{0x167dbbff, 2}, // rSoundStreamRequest
	{0x2c14d261, 4}, // rAreaHitLayout
	{0x5cc5c1e2, 9}, // rInitPosSet
	{0x55ef9710, 4}, // rHavokLinkCollisionLayout
	{0x552e1b82, 9}, // rAreaSetLayout
	{0x276de8b7, 7}, // rEffect2D
	{0x2a9fbcec, 3}, // rHmGenerator
	{0x0de13237, 3}, // rThinkPlanAI
	{0x62a68441, 3}, // rThinkTable
	{0x018735a6, 4}, // rHkMaterial
	{0x20a81bf0, 3}, // rAIPositionEvaluationFuncList
	{0x0253f147, 4}, // rHit
	{0x50f3721f, 3}, // rThinkScript
	{0x7494f854, 4}, // rHavokConstraintLayout
	{0x4e397417, 7}, // rEffectAnim
	{0x4857fd94, 2}, // rPlanetReverb
	{0x0dadab62, 9}, // rObjAdj
	{0x6f62d575, 0}, // rTexDetailEdit
	{0x73850d05, 9}, // rArchive
	{0x271d08fe, 2}, // rSoundSequenceSe
	{0x75967ad6, 4}, // rDynamicSbc
	{0x6a5cdd23, 5}, // rOccluder
	{0x56cf8411, 4}, // rAreaBarrierEdit
	{0x2cc70a66, 8}, // rFlashDef
	{0x3e363245, 5}, // rChain
	{0x64bfe66d, 8}, // rBtnAct
	{0x2350e584, 4}, // rCollisionObj
	{0x5a7fea62, 9}, // rCnsIK
	{0x1ae50150, 9}, // rVertices
	{0x0437bcf2, 5}, // rGrassWind
	{0x1c635f38, 9}, // rMaterialSkipList
	{0x0ecd7df4, 2}, // rSoundCurveSet
	{0x27d81c81, 9}, // rFieldSet
	{0x7808ea10, 9}, // rRenderTargetTexture
	{0x753b3a8c, 4}, // rHavokVehicleData
	{0x31ac0b5c, 4}, // rScrCollisionArea
	{0x755bdd19, 9}, // rPlanetEQ
	{0x0026e7ff, 5}, // rChainCol
	{0x745dab77, 9}, // rPlanetVibration
	{0x4323d83a, 9}, // rSceneTexture
	{0x40d14033, 8}, // rFlashFontConfig
	{0x0315e81f, 2}, // rSoundDirectionalSet
	{0x358012e8, 9}, // rVibration
};

const int kFileCatCount = sizeof(kFileCats) / sizeof(kFileCats[0]);

struct FileTally {
	uint64_t bytes[kFileCatCount] = {};
	uint32_t files[kFileCatCount] = {};
	uint32_t arcs = 0;
	uint64_t disk = 0;
	DWORD first = 0, last = 0;
	std::vector<std::pair<uint64_t, std::string>> biggest; // unpacked size, file name (top 3)
};
std::mutex g_fileMutex;
FileTally g_files;

int FileCat(uint32_t hash)
{
	for (const auto& t : kFileTypes) {
		if (t.hash == hash) {
			return t.cat;
		}
	}
	return kFileCatCount - 1;
}

void LogFilesLoaded()
{
	FileTally t;
	{
		std::lock_guard<std::mutex> lock(g_fileMutex);
		if (!g_files.arcs || GetTickCount() - g_files.last < 3000) {
			return;
		}
		t = std::move(g_files);
		g_files = FileTally();
	}
	int order[kFileCatCount];
	for (int i = 0; i < kFileCatCount; i++) {
		order[i] = i;
	}
	std::sort(order, order + kFileCatCount, [&](int a, int b) { return t.bytes[a] > t.bytes[b]; });
	uint64_t total = 0;
	std::string kinds;
	for (int i : order) {
		total += t.bytes[i];
		if (t.files[i]) {
			kinds += FormatA("%s%s %.1f MB (%u)", kinds.empty() ? "" : ", ", kFileCats[i], t.bytes[i] / 1048576.0, t.files[i]);
		}
	}
	std::string big;
	for (const auto& [bytes, name] : t.biggest) {
		big += FormatA("%s%s %.1f MB", big.empty() ? "" : ", ", name.c_str(), bytes / 1048576.0);
	}
	XLS_LOG_INFO("memory: files loaded (%.1f s, %u archives, %.1f MB on disk, %.1f MB unpacked): %s; biggest archives: %s.",
	             (t.last - t.first) / 1000.0, t.arcs, t.disk / 1048576.0, total / 1048576.0, kinds.c_str(), big.c_str());
}

DWORD WINAPI SpaceThread(LPVOID)
{
	Sleep(3000); // the log opens after we're started
	{
		HMODULE exe = GetModuleHandleW(nullptr);
		bool laa = false;
		if (exe) {
			auto* dos = (IMAGE_DOS_HEADER*)exe;
			auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)exe + dos->e_lfanew);
			laa = (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
		}
		Space s = MeasureSpace();
		bool upper = UpperHalfUsable(s.limitMb);
		XLS_LOG_INFO("memory: the exe is %sLarge Address Aware; this process can use %s.", laa ? "" : "not ",
		             upper ? (laa ? "4 GB" : "4 GB (the system treats it as Large Address Aware)")
		                   : "2 GB: the game stops with ERR08 when that runs out, see the Large Address Aware section of LP2-MODS.md");
	}
	uint64_t lastFree = ~0ull, lowest = ~0ull;
	for (int tick = 0;; tick++, Sleep(1000)) {
		LogFilesLoaded();
		if (tick % 30) {
			continue;
		}
		Space s = MeasureSpace();
		lowest = s.freeMb < lowest ? s.freeMb : lowest;
		if (lastFree == ~0ull || s.freeMb + 64 <= lastFree || s.freeMb >= lastFree + 64) {
			LogSpace(s.freeMb == lowest ? "now, the lowest so far" : "now", s);
			lastFree = s.freeMb;
		}
	}
	return 0;
}

}

void MemoryArcOpened(const wchar_t* path)
{
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	uint8_t head[8];
	DWORD got = 0;
	LARGE_INTEGER size{};
	GetFileSizeEx(h, &size);
	std::vector<uint8_t> toc;
	if (ReadFile(h, head, 8, &got, nullptr) && got == 8 && memcmp(head, "ARC\0", 4) == 0) {
		uint16_t count = *(uint16_t*)(head + 6);
		toc.resize(80 * (size_t)count);
		if (!ReadFile(h, toc.data(), (DWORD)toc.size(), &got, nullptr) || got != toc.size()) {
			toc.clear();
		}
	}
	CloseHandle(h);
	if (toc.empty()) {
		return;
	}
	uint64_t bytes[kFileCatCount] = {};
	uint32_t files[kFileCatCount] = {};
	uint64_t all = 0;
	for (size_t at = 0; at + 80 <= toc.size(); at += 80) {
		int cat = FileCat(*(uint32_t*)&toc[at + 64]);
		uint32_t unpacked = *(uint32_t*)&toc[at + 72] & 0x1fffffff;
		bytes[cat] += unpacked;
		files[cat]++;
		all += unpacked;
	}
	const wchar_t* slash = wcsrchr(path, L'\\');
	std::string name = WideToUtf8(slash ? slash + 1 : path);
	std::lock_guard<std::mutex> lock(g_fileMutex);
	DWORD now = GetTickCount();
	g_files.first = g_files.arcs ? g_files.first : now;
	g_files.last = now;
	g_files.arcs++;
	g_files.disk += (uint64_t)size.QuadPart;
	for (int i = 0; i < kFileCatCount; i++) {
		g_files.bytes[i] += bytes[i];
		g_files.files[i] += files[i];
	}
	auto& big = g_files.biggest;
	big.push_back({all, name});
	std::sort(big.begin(), big.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
	if (big.size() > 3) {
		big.resize(3);
	}
}

void MemoryLogNow(const char* why)
{
	LogSpace(why, MeasureSpace());
}

namespace {

void SpaceStart()
{
	if (HANDLE t = CreateThread(nullptr, 0, SpaceThread, nullptr, 0, nullptr)) {
		CloseHandle(t);
	}
}

}

void CrashLogInstall()
{
	AddVectoredExceptionHandler(0, Handler);
	std::set_terminate(Terminate);
	SpaceStart();
}

}

// Every C++ allocation of this DLL (libstdc++ is linked statically, so these replace its operators for our code
// only; the game has its own allocator).
void* operator new(size_t size)
{
	void* p = xls::mods::CountedMalloc(size);
	if (!p) {
		throw std::bad_alloc();
	}
	return p;
}
void* operator new[](size_t size) { return operator new(size); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return xls::mods::CountedMalloc(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return xls::mods::CountedMalloc(size); }
void operator delete(void* p) noexcept { xls::mods::CountedFree(p); }
void operator delete[](void* p) noexcept { xls::mods::CountedFree(p); }
void operator delete(void* p, size_t) noexcept { xls::mods::CountedFree(p); }
void operator delete[](void* p, size_t) noexcept { xls::mods::CountedFree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { xls::mods::CountedFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { xls::mods::CountedFree(p); }
