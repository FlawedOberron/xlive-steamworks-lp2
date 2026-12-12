// Screen-space ambient occlusion and bounce light (ssgi.cpp), DX11 only so far.
#pragma once

struct IDXGISwapChain;

namespace xls::mods {

void SsgiInstall(unsigned char* base, int build);
bool SsgiAvailable();             // this exe can show it
void SsgiSet(int ao, bool gi);    // 0 off, 1 low, 2 high; takes effect at once
void SsgiPresent(IDXGISwapChain* sc); // each present, before the overlay
void SsgiReset();                 // before ResizeBuffers

}
