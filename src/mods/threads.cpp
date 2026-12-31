#include "mods/lp2.h"

#include "core/log.h"
#include "mods/parts.h"

#include <windows.h>

#include <stdint.h>
#include <string.h>

// Drawing thread limit. The game splits drawing over sMain's job threads (+0x8c) and gives each its own primitive
// buffer: sPrimitive (count +0x118, up to 12 pointers from +0x28), made once at start-up. Every frame sMain::vf6
// refreshes +0x8c from the setting (+0x90, config.ini's JobThread), which the game only limits to the PC's logical
// CPUs. With more threads than buffers, the last thread draws through a null buffer (read of 0x3c at DX11 0x673004):
// seen with a core-count fix making the game see 12 CPUs (11 buffers) and JobThread 12.
//
// Hooked at the start of vf6, on the main thread, between frames' jobs: the setting itself is lowered, so the game
// also saves the lower value.

namespace xls::mods {

namespace {

struct ThreadVas {
	uint32_t frame;     // sMain::vf6, thiscall, no arguments
	uint32_t primitive; // sPrimitive*
};
const ThreadVas kVas[kBuildCount] = {{0x45bd50, 0x18de81c}, {0x45bd20, 0x18ce744}, {0x45be70, 0x18df81c}, {0x45bea0, 0x18ce744}};

// the whole start of the function, through the copy of +0x90 to +0x8c, so an exe patched here is left alone
const uint8_t kFrame[] = {0x55, 0x8b, 0xec, 0x83, 0xe4, 0xf8, 0x83, 0xec, 0x20, 0x53, 0x55, 0x56, 0x8b, 0xf1, 0x80, 0x7e, 0x64, 0x00,
                          0x8b, 0x86, 0x90, 0x00, 0x00, 0x00, 0x57, 0x89, 0x86, 0x8c, 0x00, 0x00, 0x00};
const size_t kStolen = 6; // push ebp; mov ebp,esp; and esp,-8
const uint32_t kSlots = 12;

typedef void(__fastcall* FrameFn)(uint8_t*);
FrameFn volatile g_original = nullptr;
uint8_t** g_primitive = nullptr;

// how many threads have a buffer to draw into
uint32_t Buffers()
{
	const uint8_t* primitive = *g_primitive;
	if (!primitive || *(const uint32_t*)(primitive + 0x20) != 1) { // not made yet, or freed
		return kSlots;
	}
	uint32_t count = *(const uint32_t*)(primitive + 0x118), have = 0;
	while (have < kSlots && have < count && *(void* const*)(primitive + 0x28 + have * 4)) {
		have++;
	}
	return have ? have : 1;
}

void __fastcall Frame(uint8_t* main)
{
	auto* wanted = (uint32_t*)(main + 0x90);
	uint32_t limit = Buffers();
	if (*wanted > limit) {
		XLS_LOG_INFO("mods: threads: %u drawing threads set (JobThread in config.ini) but %u can draw; using %u.", *wanted, limit, limit);
		*wanted = limit;
	}
	while (!g_original) { // the hook is live a moment before ThreadsInstall has stored this
		Sleep(0);
	}
	g_original(main);
}

}

void ThreadsInstall(unsigned char* base)
{
	int build = GameBuild();
	if (build < 0) {
		return;
	}
	uint8_t* fn = base + (kVas[build].frame - 0x400000);
	if (memcmp(fn, kFrame, sizeof(kFrame)) != 0) {
		XLS_LOG_WARN("mods: threads: frame start not as expected; the drawing thread count is not limited.");
		return;
	}
	g_primitive = (uint8_t**)(base + (kVas[build].primitive - 0x400000));
	g_original = (FrameFn)Detour(fn, kFrame, kStolen, (void*)&Frame);
	XLS_LOG_INFO("mods: threads: drawing thread limit %s.", g_original ? "on" : "not installed");
}

}
