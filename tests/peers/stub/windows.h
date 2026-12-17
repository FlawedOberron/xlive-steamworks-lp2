#pragma once
#include <stdint.h>
typedef uint32_t DWORD;
extern DWORD g_tick;
inline DWORD GetTickCount() { return g_tick; }
