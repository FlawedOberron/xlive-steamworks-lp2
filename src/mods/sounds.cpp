#include "mods/lp2.h"
#include "mods/packages.h"

#include "core/log.h"

#include <windows.h>

#include <stdint.h>
#include <string.h>

#include <string>
#include <vector>

// Map packages' sound emitters (map.json "sound_emitters"): a stock sound request entry played at a point.
//
// The game's own "play this request entry here" (DX9 FUN_00825aa0, 446 callers: akrid, objects, events):
// thiscall(sound manager *0x18427fc, rSoundRequest res, entry no, owner, const float pos[4], unit) -> bool; it checks
// the entry is audible from the listener (FUN_00824210, the entry's distance curve) and queues a play command
// (FUN_00574e30 -> FUN_0057b440, sSound's 0x400 command ring). Owner / unit may be 0 (FUN_0081cee0 only offsets the
// entry for a unit's variant). Stop (FUN_005754f0): thiscall(manager, res, entry no, owner, 0) queues command 2.
// The request is fetched like FUN_00825ca0 does ("Sound\se\<name>"): the resource manager's vf 0x2c(dti, path, 1),
// released with FUN_0049c070. The compiler copies each request (and the package / random files it names) into the
// map's area arc, so the fetch finds it resident.
// Looping entries (their wave loops) are started once in range and stopped out of range / at the next area load;
// the others repeat every interval (+ random jitter) while the listener (the camera) is within the radius.

namespace xls::mods {

namespace {

struct Build {
	uint32_t play, stop, release; // functions
	uint32_t manager, resources, dti; // globals / the rSoundRequest DTI
};
const Build kBuilds[kBuildCount] = {
	{0x434890, 0x177720, 0x09d2f0, 0x145289c, 0x14d0ccc, 0x14e19f0}, // LP2DX11.exe
	{0x425aa0, 0x1754f0, 0x09c070, 0x14427fc, 0x14c0c2c, 0x14cf910}, // LP2DX9.exe
	{0x434ac0, 0x177860, 0x09d440, 0x145389c, 0x14d1ccc, 0x14e29f0}, // LP2DX11.exe 1.1
	{0x425b50, 0x1756c0, 0x09c2f0, 0x14427fc, 0x14c0c2c, 0x14cf910}, // LP2DX9.exe 1.1
};
const uint8_t kPlayStart[] = {0x53, 0x8b, 0x5c, 0x24, 0x0c, 0x55, 0x56, 0x57};
const uint8_t kStopStart[] = {0x83, 0xec, 0x10, 0x33, 0xc0, 0x50, 0x50, 0x6a, 0x01, 0x6a};

typedef bool(__fastcall* PlayFn)(void* manager, void* edx, void* res, int no, void* owner, const float* pos, void* unit);
typedef void(__fastcall* StopFn)(void* manager, void* edx, void* res, int no, void* owner, int flag);
typedef void(__fastcall* ReleaseFn)(void* res, void* edx);
typedef void*(__fastcall* LoadFn)(void* resources, void* edx, void* dti, const char* path, int flags);

uint8_t* g_base = nullptr;
const Build* g_build = nullptr;

struct Live {
	SoundEmitter e;
	void* res = nullptr;
	bool tried = false;   // fetched (res may still be null: not found)
	bool playing = false; // a looping entry started by us
	DWORD next = 0;       // GetTickCount of the next try / repeat
};
// game thread only (area load and HudUpdate)
std::vector<Live> g_live;
bool g_logged = false;
uint32_t g_seed = 0x2545f491;

void* Global(uint32_t rva)
{
	return *(void**)(g_base + rva);
}

float Rand01()
{
	g_seed = g_seed * 1664525u + 1013904223u;
	return (float)(g_seed >> 8) / 16777216.0f;
}

void Fetch(Live& l)
{
	l.tried = true;
	void* resources = Global(g_build->resources);
	if (!resources) {
		return;
	}
	LoadFn load = *(LoadFn*)(*(uint8_t**)resources + 0x2c);
	l.res = load(resources, nullptr, g_base + g_build->dti, l.e.request.c_str(), 1);
	if (!l.res) {
		XLS_LOG_WARN("mods: sounds: request %s not found (not packed with the map?), emitter silent.", l.e.request.c_str());
	}
}

void Stop(Live& l)
{
	void* manager = Global(g_build->manager);
	if (l.playing && l.res && manager) {
		((StopFn)(g_base + g_build->stop))(manager, nullptr, l.res, l.e.no, nullptr, 0);
	}
	l.playing = false;
}

bool Play(Live& l)
{
	void* manager = Global(g_build->manager);
	if (!manager || !l.res) {
		return false;
	}
	float pos[4] = {l.e.pos[0], l.e.pos[1], l.e.pos[2], 0.0f};
	return ((PlayFn)(g_base + g_build->play))(manager, nullptr, l.res, l.e.no, nullptr, pos, nullptr);
}

void Clear()
{
	for (Live& l : g_live) {
		Stop(l);
		if (l.res) {
			((ReleaseFn)(g_base + g_build->release))(l.res, nullptr);
		}
	}
	g_live.clear();
}

}

void SoundsInstall(unsigned char* base)
{
	int b = GameBuild();
	if (b < 0 || b >= kBuildCount) {
		XLS_LOG_WARN("mods: sounds: unknown game build, sound emitters off.");
		return;
	}
	const Build& k = kBuilds[b];
	if (memcmp(base + k.play, kPlayStart, sizeof(kPlayStart)) != 0 || memcmp(base + k.stop, kStopStart, sizeof(kStopStart)) != 0 ||
		base[k.release] != 0xa1 || *(uint32_t*)(base + k.release + 1) != (uint32_t)(uintptr_t)(base + k.resources)) {
		XLS_LOG_WARN("mods: sounds: functions not recognised (%s), sound emitters off.", BuildName(b));
		return;
	}
	g_base = base;
	g_build = &k;
	XLS_LOG_INFO("mods: sounds: installed (%s).", BuildName(b));
}

void SoundsSetMap(const MapPhysics* physics)
{
	if (!g_build) {
		return;
	}
	Clear();
	g_logged = false;
	if (physics) {
		for (const SoundEmitter& e : physics->sounds) {
			Live l;
			l.e = e;
			l.next = GetTickCount() + (DWORD)(Rand01() * 500.0f);
			g_live.push_back(l);
		}
	}
	if (!g_live.empty()) {
		XLS_LOG_INFO("mods: sounds: %u sound emitter(s).", (unsigned)g_live.size());
	}
}

void SoundsFrame()
{
	if (g_live.empty()) {
		return;
	}
	float eye[3], target[3], up[3], fov;
	if (!RulesCamera(eye, target, up, &fov)) {
		return;
	}
	DWORD now = GetTickCount();
	for (Live& l : g_live) {
		if (!l.tried) {
			Fetch(l);
		}
		if (!l.res) {
			continue;
		}
		float dx = eye[0] - l.e.pos[0], dy = eye[1] - l.e.pos[1], dz = eye[2] - l.e.pos[2];
		float d2 = dx * dx + dy * dy + dz * dz;
		float r = l.e.radius;
		bool on = ScriptVolumeOn(l.e.sid);
		bool inside = r <= 0.0f || d2 <= r * r;
		bool outside = r > 0.0f && d2 > r * r * 1.21f;
		if (l.e.loop) {
			if (l.playing && (!on || outside)) {
				Stop(l);
				l.next = now + 500;
			}
			else if (!l.playing && on && inside && (LONG)(now - l.next) >= 0) {
				l.playing = Play(l);
				l.next = now + 1000;   // not audible yet: try again in a second
				if (l.playing && !g_logged) {
					g_logged = true;
					XLS_LOG_INFO("mods: sounds: started %s #%d at %.0f %.0f %.0f.", l.e.request.c_str(), l.e.no, l.e.pos[0], l.e.pos[1], l.e.pos[2]);
				}
			}
		}
		else if (on && inside && (LONG)(now - l.next) >= 0) {
			bool ok = Play(l);
			float wait = l.e.interval + l.e.jitter * Rand01();
			l.next = now + (DWORD)((wait < 0.1f ? 0.1f : wait) * 1000.0f);
			if (ok && !g_logged) {
				g_logged = true;
				XLS_LOG_INFO("mods: sounds: played %s #%d at %.0f %.0f %.0f.", l.e.request.c_str(), l.e.no, l.e.pos[0], l.e.pos[1], l.e.pos[2]);
			}
		}
	}
}

}
