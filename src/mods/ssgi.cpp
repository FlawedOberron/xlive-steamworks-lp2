#include "mods/lp2.h"
#include "mods/ssgi.h"
#include "mods/ssgi.hlsl.h"

#include "core/config.h"
#include "core/log.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcommon.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

// Screen-space ambient occlusion and bounce light (Options > our panel; DX11 only so far).
//
// The game has a filter for this (uAmbientOcclusionFilter, AO and an "indirect bounce") but nothing makes one and its
// shader (TSSSAO) is in no shader package, and the game can't compile shaders, so this is our own pass. It runs on the
// game's immediate context, on the thread that draws, between two of the game's passes:
//   - a "scene pass" is drawing into a colour target with a depth buffer of the same size, at least as large as the back
//     buffer's half; the target with the most draws in the last frame is the scene.
//   - the effect runs the first time the scene target is taken off after half of the last frame's draws into it: after
//     the solid world, before fog, depth of field, bloom and the HUD.
// Depth: the scene's own depth buffer (a copy when it can't be read). MSAA depth is read at sample 0; the scene colour is
// resolved to our own copy for the bounce light; the result is blended onto the scene target itself (every sample).
// Only RGB is written: fog and depth of field read the scene's alpha. Every bit of state touched is put back, the game
// keeps its own idea of what is bound. Nothing is hooked until it is first turned on, and any failure turns it off.

namespace xls::mods {

namespace {

// camera: sCamera pointer, as post.cpp (viewport 0 +0x30, camera +4); uCamera: +0x24 / +0x28 planes, +0x2c aspect, +0x30 fov
const uint32_t kCamera[kBuildCount] = {0x14d0cdc, 0x14c0c3c, 0x14d1cdc, 0x14c0c3c};
const int kOffFrames = 600; // frames without a scene before saying so

struct Settings {
	int ao; // 0 off, 1 low, 2 high
	bool gi;
};
std::atomic<int> g_ao{0};
std::atomic<bool> g_gi{false};

uint8_t* g_base = nullptr;
int g_build = -1;
bool g_hooked = false, g_failed = false;

ID3D11DeviceContext* g_ctx = nullptr; // the game's immediate context
ID3D11Device* g_dev = nullptr;
bool g_inside = false;                // our own calls aren't counted
UINT g_bbW = 0, g_bbH = 0;

typedef void(STDMETHODCALLTYPE* OmSetFn)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
typedef void(STDMETHODCALLTYPE* OmSetUavFn)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
                                            ID3D11UnorderedAccessView* const*, const UINT*);
typedef void(STDMETHODCALLTYPE* DrawIndexedFn)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* DrawFn)(ID3D11DeviceContext*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* DrawInstFn)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* ClearDsvFn)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
OmSetFn g_omSet = nullptr;
OmSetUavFn g_omSetUav = nullptr;
DrawIndexedFn g_drawIndexed = nullptr;
DrawFn g_draw = nullptr;
DrawInstFn g_drawInst = nullptr;
ClearDsvFn g_clearDsv = nullptr;

// what is bound now, and the frame so far (render thread)
struct Pass {
	ID3D11Resource *color = nullptr, *depth = nullptr; // identities only, not held
	uint32_t draws = 0;
	bool scene = false;
};
Pass g_pass;
ID3D11Resource* g_scene = nullptr;   // last frame's scene colour target
uint32_t g_sceneDraws = 0;           // its draws last frame
uint32_t g_soFar = 0;                // this frame, into g_scene
bool g_done = false;                 // the effect ran this frame
struct Count {
	ID3D11Resource* color;
	uint32_t draws;
};
std::vector<Count> g_counts;         // this frame, per scene-like target
float g_clear = 1.0f;                // the last clear of a scene-sized depth buffer: 0 = reversed
int g_missing = 0;
int g_trace = 0;                     // frames of pass lists still to log
std::string g_traceText;             // this frame's
bool g_saidRun = false;

// --- our own objects ---
struct Target {
	ID3D11Texture2D* tex = nullptr;
	ID3D11RenderTargetView* rtv = nullptr;
	ID3D11ShaderResourceView* srv = nullptr;
};
Target g_lin, g_aoT[2], g_color;
ID3D11Texture2D* g_depthCopy = nullptr;
ID3D11ShaderResourceView* g_depthSrv = nullptr;
ID3D11Resource* g_depthSrvOf = nullptr; // held
ID3D11RenderTargetView* g_sceneRtv = nullptr;
ID3D11Resource* g_sceneRtvOf = nullptr; // held
ID3D11VertexShader* g_vs = nullptr;
ID3D11PixelShader *g_psDepth = nullptr, *g_psAo = nullptr, *g_psBlur = nullptr, *g_psComp = nullptr;
int g_shadersMs = -1;
ID3D11Buffer* g_cb = nullptr;
ID3D11SamplerState *g_sPoint = nullptr, *g_sLinear = nullptr;
ID3D11BlendState *g_bNone = nullptr, *g_bMul = nullptr;
ID3D11DepthStencilState* g_ds = nullptr;
ID3D11RasterizerState* g_rs = nullptr;
D3D11_TEXTURE2D_DESC g_for = {};     // the colour and depth descriptions all this was made for
D3D11_TEXTURE2D_DESC g_forDepth = {};

struct Constants {
	float full[2], half[2];
	float tanHalf[2], nearZ, farZ;
	float reversed, radius, giRadius, strength;
	float gi, fadeStart, fadeEnd, dirs;
	float steps, blurDir[2], debugView;
};
static_assert(sizeof(Constants) == 80, "as ssgi.hlsl.h");

template <class T> void Drop(T*& p)
{
	if (p) {
		p->Release();
		p = nullptr;
	}
}

void DropTarget(Target& t)
{
	Drop(t.srv);
	Drop(t.rtv);
	Drop(t.tex);
}

void DropSized()
{
	DropTarget(g_lin);
	DropTarget(g_aoT[0]);
	DropTarget(g_aoT[1]);
	DropTarget(g_color);
	Drop(g_depthSrv);
	Drop(g_depthSrvOf);
	Drop(g_depthCopy);
	Drop(g_sceneRtv);
	Drop(g_sceneRtvOf);
	g_for = {};
	g_forDepth = {};
}

bool Fail(const char* what, HRESULT hr)
{
	g_failed = true;
	XLS_LOG_WARN("mods: ssgi: %s failed (0x%08lx), ambient occlusion off until the next start.", what, (unsigned long)hr);
	return false;
}

bool Make(Target* t, UINT w, UINT h, DXGI_FORMAT format, bool rtv)
{
	D3D11_TEXTURE2D_DESC d = {};
	d.Width = w;
	d.Height = h;
	d.MipLevels = d.ArraySize = 1;
	d.Format = format;
	d.SampleDesc.Count = 1;
	d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (rtv ? D3D11_BIND_RENDER_TARGET : 0);
	HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &t->tex);
	if (SUCCEEDED(hr) && rtv) {
		hr = g_dev->CreateRenderTargetView(t->tex, nullptr, &t->rtv);
	}
	if (SUCCEEDED(hr)) {
		hr = g_dev->CreateShaderResourceView(t->tex, nullptr, &t->srv);
	}
	return SUCCEEDED(hr) || Fail("a render target", hr);
}

typedef HRESULT(WINAPI* CompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

CompileFn Compiler()
{
	for (const char* dll : {"d3dcompiler_47.dll", "d3dcompiler_46.dll", "d3dcompiler_43.dll", "d3dcompiler_42.dll"}) {
		if (HMODULE m = LoadLibraryA(dll)) {
			if (auto fn = (CompileFn)(void*)GetProcAddress(m, "D3DCompile")) {
				return fn;
			}
		}
	}
	return nullptr;
}

ID3DBlob* Compile(const char* entry, const char* model, bool ms)
{
	static CompileFn compile = Compiler();
	if (!compile) {
		Fail("finding d3dcompiler", E_NOINTERFACE);
		return nullptr;
	}
	D3D_SHADER_MACRO macros[] = {{"MS", ms ? "1" : "0"}, {nullptr, nullptr}};
	ID3DBlob *code = nullptr, *errors = nullptr;
	HRESULT hr = compile(kSsgiHlsl, sizeof(kSsgiHlsl) - 1, "ssgi", macros, nullptr, entry, model, 0, 0, &code, &errors);
	if (FAILED(hr)) {
		XLS_LOG_WARN("mods: ssgi: %s: %s", entry, errors ? (const char*)errors->GetBufferPointer() : "no message");
		Fail("a shader", hr);
	}
	Drop(errors);
	return code;
}

bool Shader(ID3D11PixelShader** out, const char* entry, bool ms)
{
	Drop(*out);
	ID3DBlob* code = Compile(entry, "ps_5_0", ms);
	if (!code) {
		return false;
	}
	HRESULT hr = g_dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out);
	code->Release();
	return SUCCEEDED(hr) || Fail("CreatePixelShader", hr);
}

bool Objects(bool ms)
{
	if (!g_vs) {
		ID3DBlob* code = Compile("VsMain", "vs_5_0", ms);
		if (!code) {
			return false;
		}
		HRESULT hr = g_dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_vs);
		code->Release();
		if (FAILED(hr)) {
			return Fail("CreateVertexShader", hr);
		}
		D3D11_BUFFER_DESC b = {sizeof(Constants), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
		D3D11_SAMPLER_DESC s = {};
		s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		s.ComparisonFunc = D3D11_COMPARISON_NEVER;
		s.MaxLOD = D3D11_FLOAT32_MAX;
		s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		hr = g_dev->CreateBuffer(&b, nullptr, &g_cb);
		if (SUCCEEDED(hr)) {
			hr = g_dev->CreateSamplerState(&s, &g_sPoint);
		}
		s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		if (SUCCEEDED(hr)) {
			hr = g_dev->CreateSamplerState(&s, &g_sLinear);
		}
		D3D11_BLEND_DESC bd = {};
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (SUCCEEDED(hr)) {
			hr = g_dev->CreateBlendState(&bd, &g_bNone);
		}
		D3D11_RENDER_TARGET_BLEND_DESC& r = bd.RenderTarget[0];
		r.BlendEnable = TRUE;
		r.SrcBlend = D3D11_BLEND_ONE;
		r.DestBlend = D3D11_BLEND_SRC_ALPHA;
		r.BlendOp = D3D11_BLEND_OP_ADD;
		r.SrcBlendAlpha = D3D11_BLEND_ZERO;
		r.DestBlendAlpha = D3D11_BLEND_ONE;
		r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		r.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if (SUCCEEDED(hr)) {
			hr = g_dev->CreateBlendState(&bd, &g_bMul);
		}
		D3D11_DEPTH_STENCIL_DESC dd = {};
		dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
		dd.FrontFace = dd.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
		if (SUCCEEDED(hr)) {
			hr = g_dev->CreateDepthStencilState(&dd, &g_ds);
		}
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = TRUE;
		if (SUCCEEDED(hr)) {
			hr = g_dev->CreateRasterizerState(&rd, &g_rs);
		}
		if (FAILED(hr)) {
			return Fail("a state object", hr);
		}
	}
	if (g_shadersMs != (int)ms) {
		if (!Shader(&g_psDepth, "PsDepth", ms) || !Shader(&g_psAo, "PsAo", ms) || !Shader(&g_psBlur, "PsBlur", ms) || !Shader(&g_psComp, "PsComposite", ms)) {
			return false;
		}
		g_shadersMs = ms;
	}
	return true;
}

// the depth buffer's typeless family, and the format that reads its depth
bool DepthFormats(DXGI_FORMAT f, DXGI_FORMAT* typeless, DXGI_FORMAT* read)
{
	switch (f) {
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
		*typeless = DXGI_FORMAT_R24G8_TYPELESS, *read = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		return true;
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
		*typeless = DXGI_FORMAT_R32_TYPELESS, *read = DXGI_FORMAT_R32_FLOAT;
		return true;
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		*typeless = DXGI_FORMAT_R32G8X24_TYPELESS, *read = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		return true;
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_D16_UNORM:
		*typeless = DXGI_FORMAT_R16_TYPELESS, *read = DXGI_FORMAT_R16_UNORM;
		return true;
	default:
		return false;
	}
}

// the colour format our copy and views use (a typeless scene target is read and written as its usual type)
DXGI_FORMAT ColorFormat(DXGI_FORMAT f)
{
	switch (f) {
	case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
	case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
	default: return f;
	}
}

// Everything that depends on the scene's size and formats; true once ready.
bool Sized(ID3D11Texture2D* color, ID3D11Texture2D* depth)
{
	D3D11_TEXTURE2D_DESC c, d;
	color->GetDesc(&c);
	depth->GetDesc(&d);
	if (memcmp(&c, &g_for, sizeof c) != 0 || memcmp(&d, &g_forDepth, sizeof d) != 0) {
		DropSized();
		UINT hw = std::max<UINT>(1, c.Width / 2), hh = std::max<UINT>(1, c.Height / 2);
		if (!Make(&g_lin, hw, hh, DXGI_FORMAT_R32_FLOAT, true) || !Make(&g_aoT[0], hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
		    !Make(&g_aoT[1], hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, true) || !Make(&g_color, c.Width, c.Height, ColorFormat(c.Format), false)) {
			return false;
		}
		g_for = c;
		g_forDepth = d;
		XLS_LOG_INFO("mods: ssgi: scene %u x %u, colour format %u, depth format %u (%s), %u samples, depth %s.", c.Width, c.Height, (unsigned)c.Format,
		             (unsigned)d.Format, (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ? "readable" : "copied", c.SampleDesc.Count,
		             g_clear < 0.5f ? "reversed" : "normal");
	}
	if (g_sceneRtvOf != color) {
		Drop(g_sceneRtv);
		Drop(g_sceneRtvOf);
		D3D11_RENDER_TARGET_VIEW_DESC v = {};
		v.Format = ColorFormat(c.Format);
		v.ViewDimension = c.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
		HRESULT hr = g_dev->CreateRenderTargetView(color, &v, &g_sceneRtv);
		if (FAILED(hr)) {
			return Fail("the scene's view", hr);
		}
		g_sceneRtvOf = color;
		color->AddRef();
	}
	if (g_depthSrvOf != depth) {
		Drop(g_depthSrv);
		Drop(g_depthSrvOf);
		Drop(g_depthCopy);
		DXGI_FORMAT typeless, read;
		if (!DepthFormats(d.Format, &typeless, &read)) {
			return Fail("reading this depth format", E_INVALIDARG);
		}
		ID3D11Texture2D* from = depth;
		if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
			D3D11_TEXTURE2D_DESC k = d;
			k.Format = typeless;
			k.Usage = D3D11_USAGE_DEFAULT;
			k.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
			k.CPUAccessFlags = k.MiscFlags = 0;
			HRESULT hr = g_dev->CreateTexture2D(&k, nullptr, &g_depthCopy);
			if (FAILED(hr)) {
				return Fail("a depth copy", hr);
			}
			from = g_depthCopy;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC v = {};
		v.Format = read;
		v.ViewDimension = d.SampleDesc.Count > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
		v.Texture2D.MipLevels = 1;
		HRESULT hr = g_dev->CreateShaderResourceView(from, &v, &g_depthSrv);
		if (FAILED(hr)) {
			return Fail("the depth view", hr);
		}
		g_depthSrvOf = depth;
		depth->AddRef();
	}
	return true;
}

// tan(fov / 2) and the planes, from the first view's camera
bool Camera(float aspect, Constants* c)
{
	uint8_t* manager = *(uint8_t**)(g_base + kCamera[g_build]);
	uint8_t* cam = manager ? *(uint8_t**)(manager + 0x30 + 4) : nullptr;
	if (!cam) {
		return false;
	}
	float a = *(float*)(cam + 0x24), b = *(float*)(cam + 0x28), fov = *(float*)(cam + 0x30);
	c->nearZ = std::min(a, b);
	c->farZ = std::max(a, b);
	if (fov > 3.2f) {
		fov *= 3.14159265f / 180.0f; // degrees
	}
	if (!(c->nearZ > 0.01f) || !(c->farZ > c->nearZ * 2) || !(fov > 0.05f) || !(fov < 3.0f)) {
		static bool said = false;
		if (!said) {
			said = true;
			XLS_LOG_WARN("mods: ssgi: the camera's planes look wrong (%.3f, %.3f, fov %.3f).", a, b, fov);
		}
		return false;
	}
	c->tanHalf[1] = tanf(fov * 0.5f);
	c->tanHalf[0] = c->tanHalf[1] * aspect;
	return true;
}

// What we change on the context, put back on destruction (the game tracks what it bound itself).
struct SavedState {
	ID3D11DeviceContext* x;
	ID3D11RenderTargetView* rtv[8] = {};
	ID3D11DepthStencilView* dsv = nullptr;
	ID3D11BlendState* blend = nullptr;
	float factor[4];
	UINT mask;
	ID3D11DepthStencilState* ds = nullptr;
	UINT ref;
	ID3D11RasterizerState* rs = nullptr;
	D3D11_VIEWPORT vp[16];
	UINT nvp = 16;
	D3D11_RECT sc[16];
	UINT nsc = 16;
	ID3D11InputLayout* il = nullptr;
	D3D11_PRIMITIVE_TOPOLOGY topo;
	ID3D11VertexShader* vs = nullptr;
	ID3D11PixelShader* ps = nullptr;
	ID3D11GeometryShader* gs = nullptr;
	ID3D11HullShader* hs = nullptr;
	ID3D11DomainShader* dsh = nullptr;
	ID3D11ClassInstance *vsI[16], *psI[16], *gsI[16], *hsI[16], *dsI[16];
	UINT vsN = 16, psN = 16, gsN = 16, hsN = 16, dsN = 16;
	ID3D11ShaderResourceView* srv[4] = {};
	ID3D11SamplerState* smp[2] = {};
	ID3D11Buffer* cb = nullptr;
	ID3D11Predicate* pred = nullptr;
	BOOL predValue = FALSE;

	explicit SavedState(ID3D11DeviceContext* c) : x(c)
	{
		x->OMGetRenderTargets(8, rtv, &dsv);
		x->OMGetBlendState(&blend, factor, &mask);
		x->OMGetDepthStencilState(&ds, &ref);
		x->RSGetState(&rs);
		x->RSGetViewports(&nvp, vp);
		x->RSGetScissorRects(&nsc, sc);
		x->IAGetInputLayout(&il);
		x->IAGetPrimitiveTopology(&topo);
		x->VSGetShader(&vs, vsI, &vsN);
		x->PSGetShader(&ps, psI, &psN);
		x->GSGetShader(&gs, gsI, &gsN);
		x->HSGetShader(&hs, hsI, &hsN);
		x->DSGetShader(&dsh, dsI, &dsN);
		x->PSGetShaderResources(0, 4, srv);
		x->PSGetSamplers(0, 2, smp);
		x->PSGetConstantBuffers(0, 1, &cb);
		x->GetPredication(&pred, &predValue);
	}
	~SavedState()
	{
		ID3D11ShaderResourceView* none[4] = {};
		x->PSSetShaderResources(0, 4, none); // before the targets: a texture can't be both
		g_omSet(x, 8, rtv, dsv);
		x->OMSetBlendState(blend, factor, mask);
		x->OMSetDepthStencilState(ds, ref);
		x->RSSetState(rs);
		x->RSSetViewports(nvp, vp);
		x->RSSetScissorRects(nsc, sc);
		x->IASetInputLayout(il);
		x->IASetPrimitiveTopology(topo);
		x->VSSetShader(vs, vsI, vsN);
		x->PSSetShader(ps, psI, psN);
		x->GSSetShader(gs, gsI, gsN);
		x->HSSetShader(hs, hsI, hsN);
		x->DSSetShader(dsh, dsI, dsN);
		x->PSSetShaderResources(0, 4, srv);
		x->PSSetSamplers(0, 2, smp);
		x->PSSetConstantBuffers(0, 1, &cb);
		x->SetPredication(pred, predValue);
		for (auto& p : rtv) Drop(p);
		Drop(dsv), Drop(blend), Drop(ds), Drop(rs), Drop(il), Drop(vs), Drop(ps), Drop(gs), Drop(hs), Drop(dsh), Drop(cb), Drop(pred);
		for (auto& p : srv) Drop(p);
		for (auto& p : smp) Drop(p);
		for (UINT i = 0; i < vsN; i++) Drop(vsI[i]);
		for (UINT i = 0; i < psN; i++) Drop(psI[i]);
		for (UINT i = 0; i < gsN; i++) Drop(gsI[i]);
		for (UINT i = 0; i < hsN; i++) Drop(hsI[i]);
		for (UINT i = 0; i < dsN; i++) Drop(dsI[i]);
	}
};

bool Upload(const Constants& c)
{
	D3D11_MAPPED_SUBRESOURCE m;
	HRESULT hr = g_ctx->Map(g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
	if (FAILED(hr)) {
		return Fail("Map", hr);
	}
	memcpy(m.pData, &c, sizeof c);
	g_ctx->Unmap(g_cb, 0);
	return true;
}

void FullScreen(ID3D11RenderTargetView* to, float w, float h, ID3D11PixelShader* ps, ID3D11ShaderResourceView* const (&srv)[4])
{
	ID3D11ShaderResourceView* none[4] = {};
	g_ctx->PSSetShaderResources(0, 4, none);
	g_omSet(g_ctx, 1, &to, nullptr);
	D3D11_VIEWPORT vp = {0, 0, w, h, 0, 1};
	g_ctx->RSSetViewports(1, &vp);
	g_ctx->PSSetShaderResources(0, 4, srv);
	g_ctx->PSSetShader(ps, nullptr, 0);
	g_ctx->Draw(3, 0);
}

// The effect, onto the scene that is bound now.
void Run(ID3D11Texture2D* color, ID3D11Texture2D* depth)
{
	D3D11_TEXTURE2D_DESC cd, dd;
	color->GetDesc(&cd);
	depth->GetDesc(&dd);
	Constants c = {};
	if (!Camera((float)cd.Width / (float)cd.Height, &c) || !Objects(dd.SampleDesc.Count > 1) || !Sized(color, depth)) {
		return;
	}
	bool high = g_ao >= 2;
	c.full[0] = (float)cd.Width, c.full[1] = (float)cd.Height;
	c.half[0] = (float)std::max<UINT>(1, cd.Width / 2), c.half[1] = (float)std::max<UINT>(1, cd.Height / 2);
	c.reversed = g_clear < 0.5f ? 1.0f : 0.0f;
	c.radius = 120.0f;
	c.giRadius = 350.0f;
	c.strength = 1.0f;
	c.gi = g_gi ? 1.0f : 0.0f;
	c.fadeStart = 6000.0f;
	c.fadeEnd = 12000.0f;
	c.dirs = high ? 8.0f : 5.0f;
	c.steps = high ? 5.0f : 3.0f;
	SavedState saved(g_ctx);
	ID3D11RenderTargetView* noRtv = nullptr;
	g_omSet(g_ctx, 1, &noRtv, nullptr); // off, so the depth and colour can be read
	if (g_depthCopy) {
		g_ctx->CopyResource(g_depthCopy, depth);
	}
	if (cd.SampleDesc.Count > 1) {
		g_ctx->ResolveSubresource(g_color.tex, 0, color, 0, ColorFormat(cd.Format));
	}
	else {
		g_ctx->CopySubresourceRegion(g_color.tex, 0, 0, 0, 0, color, 0, nullptr);
	}
	g_ctx->SetPredication(nullptr, FALSE);
	g_ctx->IASetInputLayout(nullptr);
	g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	g_ctx->VSSetShader(g_vs, nullptr, 0);
	g_ctx->GSSetShader(nullptr, nullptr, 0);
	g_ctx->HSSetShader(nullptr, nullptr, 0);
	g_ctx->DSSetShader(nullptr, nullptr, 0);
	g_ctx->RSSetState(g_rs);
	g_ctx->OMSetDepthStencilState(g_ds, 0);
	g_ctx->OMSetBlendState(g_bNone, nullptr, 0xffffffff);
	ID3D11SamplerState* samplers[] = {g_sPoint, g_sLinear};
	g_ctx->PSSetSamplers(0, 2, samplers);
	g_ctx->PSSetConstantBuffers(0, 1, &g_cb);
	if (!Upload(c)) {
		return;
	}
	FullScreen(g_lin.rtv, c.half[0], c.half[1], g_psDepth, {g_depthSrv, nullptr, nullptr, nullptr});
	FullScreen(g_aoT[0].rtv, c.half[0], c.half[1], g_psAo, {nullptr, g_color.srv, g_lin.srv, nullptr});
	for (int k = 0; k < 2; k++) {
		c.blurDir[0] = k ? 0.0f : 1.0f, c.blurDir[1] = k ? 1.0f : 0.0f;
		if (!Upload(c)) {
			return;
		}
		FullScreen(g_aoT[1 - k].rtv, c.half[0], c.half[1], g_psBlur, {nullptr, nullptr, g_lin.srv, g_aoT[k].srv});
	}
	g_ctx->OMSetBlendState(g_bMul, nullptr, 0xffffffff);
	FullScreen(g_sceneRtv, c.full[0], c.full[1], g_psComp, {g_depthSrv, g_color.srv, g_lin.srv, g_aoT[0].srv});
	if (!g_saidRun) {
		g_saidRun = true;
		XLS_LOG_INFO("mods: ssgi: running (%s, bounce light %s; planes %.1f to %.0f, fov %.1f deg).", high ? "high" : "low", g_gi ? "on" : "off", c.nearZ, c.farZ,
		             atanf(c.tanHalf[1]) * 360.0f / 3.14159265f);
	}
}

// --- following the game's passes ---

// the texture behind a view, its identity only
ID3D11Resource* Of(ID3D11View* v)
{
	ID3D11Resource* r = nullptr;
	if (v) {
		v->GetResource(&r);
		if (r) {
			r->Release();
		}
	}
	return r;
}

bool Desc(ID3D11View* v, D3D11_TEXTURE2D_DESC* d)
{
	ID3D11Resource* r = Of(v);
	D3D11_RESOURCE_DIMENSION dim;
	if (!r) {
		return false;
	}
	r->GetType(&dim);
	if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
		return false;
	}
	((ID3D11Texture2D*)r)->GetDesc(d);
	return true;
}

void Trace(ID3D11RenderTargetView* rtv, ID3D11DepthStencilView* dsv)
{
	D3D11_TEXTURE2D_DESC c = {}, d = {};
	bool hc = Desc(rtv, &c), hd = Desc(dsv, &d);
	char line[200];
	snprintf(line, sizeof line, "  %u draws%s; then colour %p %ux%u f%u x%u, depth %p %ux%u f%u\n", g_pass.draws, g_pass.scene ? " (scene-like)" : "",
	             (void*)Of(rtv), hc ? c.Width : 0, hc ? c.Height : 0, hc ? (unsigned)c.Format : 0, hc ? c.SampleDesc.Count : 0, (void*)Of(dsv), hd ? d.Width : 0,
	             hd ? d.Height : 0, hd ? (unsigned)d.Format : 0);
	if (g_traceText.size() < 12000) {
		g_traceText += line;
	}
}

// the bound pass ends: run the effect when it was the scene's
void PassEnds(ID3D11DeviceContext* x, ID3D11Resource* nextColor)
{
	if (!g_pass.scene || !g_pass.draws) {
		return;
	}
	auto it = std::find_if(g_counts.begin(), g_counts.end(), [](const Count& n) { return n.color == g_pass.color; });
	if (it == g_counts.end()) {
		g_counts.push_back({g_pass.color, g_pass.draws});
	}
	else {
		it->draws += g_pass.draws;
	}
	if (g_pass.color != g_scene) {
		return;
	}
	g_soFar += g_pass.draws;
	if (g_done || g_failed || g_ao <= 0 || nextColor == g_scene || g_soFar * 2 < g_sceneDraws) {
		return;
	}
	g_done = true;
	ID3D11RenderTargetView* rtv = nullptr;
	ID3D11DepthStencilView* dsv = nullptr;
	x->OMGetRenderTargets(1, &rtv, &dsv);
	if (rtv && dsv && Of(rtv) == g_pass.color && Of(dsv) == g_pass.depth) {
		g_inside = true;
		Run((ID3D11Texture2D*)g_pass.color, (ID3D11Texture2D*)g_pass.depth);
		g_inside = false;
	}
	Drop(rtv);
	Drop(dsv);
}

void Follow(ID3D11DeviceContext* x, ID3D11RenderTargetView* rtv, ID3D11DepthStencilView* dsv)
{
	if (g_inside || x != g_ctx) {
		return;
	}
	ID3D11Resource *color = Of(rtv), *depth = Of(dsv);
	if (color == g_pass.color && depth == g_pass.depth) {
		return;
	}
	if (g_trace > 0) {
		Trace(rtv, dsv);
	}
	PassEnds(x, color);
	g_pass = Pass();
	g_pass.color = color;
	g_pass.depth = depth;
	D3D11_TEXTURE2D_DESC c, d;
	g_pass.scene = color && depth && Desc(rtv, &c) && Desc(dsv, &d) && c.Width == d.Width && c.Height == d.Height && c.SampleDesc.Count == d.SampleDesc.Count &&
	               c.ArraySize == 1 && c.Width * 2 >= g_bbW && c.Height * 2 >= g_bbH && c.Width * g_bbH == c.Height * g_bbW;
}

void STDMETHODCALLTYPE OmSet(ID3D11DeviceContext* x, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
	Follow(x, n && rtvs ? rtvs[0] : nullptr, dsv);
	g_omSet(x, n, rtvs, dsv);
}

void STDMETHODCALLTYPE OmSetUav(ID3D11DeviceContext* x, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, UINT start, UINT count,
                                ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
{
	if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
		Follow(x, n && rtvs ? rtvs[0] : nullptr, dsv);
	}
	g_omSetUav(x, n, rtvs, dsv, start, count, uavs, counts);
}

void Drew(ID3D11DeviceContext* x)
{
	if (!g_inside && x == g_ctx) {
		g_pass.draws++;
	}
}

void STDMETHODCALLTYPE DrawIndexed(ID3D11DeviceContext* x, UINT n, UINT start, INT base)
{
	Drew(x);
	g_drawIndexed(x, n, start, base);
}

void STDMETHODCALLTYPE Draw(ID3D11DeviceContext* x, UINT n, UINT start)
{
	Drew(x);
	g_draw(x, n, start);
}

void STDMETHODCALLTYPE DrawInst(ID3D11DeviceContext* x, UINT n, UINT inst, UINT start, INT base, UINT first)
{
	Drew(x);
	g_drawInst(x, n, inst, start, base, first);
}

void STDMETHODCALLTYPE ClearDsv(ID3D11DeviceContext* x, ID3D11DepthStencilView* v, UINT flags, FLOAT depth, UINT8 stencil)
{
	D3D11_TEXTURE2D_DESC d;
	if ((flags & D3D11_CLEAR_DEPTH) && x == g_ctx && !g_inside && Desc(v, &d) && d.Width * 2 >= g_bbW && d.Width * g_bbH == d.Height * g_bbW) {
		g_clear = depth;
	}
	g_clearDsv(x, v, flags, depth, stencil);
}

bool PatchSlot(void** slot, void* hook, void** original)
{
	DWORD old;
	if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
		return false;
	}
	*original = *slot;
	*slot = hook;
	VirtualProtect(slot, sizeof(void*), old, &old);
	return true;
}

void Hook()
{
	g_hooked = true;
	void** vt = *(void***)g_ctx;
	// originals first, the slots a running game may call this moment last
	bool ok = PatchSlot(&vt[12], (void*)&DrawIndexed, (void**)&g_drawIndexed) && PatchSlot(&vt[13], (void*)&Draw, (void**)&g_draw) &&
	          PatchSlot(&vt[20], (void*)&DrawInst, (void**)&g_drawInst) && PatchSlot(&vt[53], (void*)&ClearDsv, (void**)&g_clearDsv) &&
	          PatchSlot(&vt[34], (void*)&OmSetUav, (void**)&g_omSetUav) && PatchSlot(&vt[33], (void*)&OmSet, (void**)&g_omSet);
	if (!ok) {
		Fail("hooking the device context", E_FAIL);
		return;
	}
	g_trace = 1;
	XLS_LOG_INFO("mods: ssgi: following the game's passes (back buffer %u x %u).", g_bbW, g_bbH);
}

}

void SsgiInstall(unsigned char* base, int build)
{
	g_base = base;
	g_build = build;
	g_ao = Cfg().ambientOcclusion;
	g_gi = Cfg().bounceLight;
}

bool SsgiAvailable()
{
	return g_build >= 0 && g_build % 2 == 0;
}

void SsgiSet(int ao, bool gi)
{
	g_ao = ao;
	g_gi = gi;
	g_saidRun = false;
}

void SsgiPresent(IDXGISwapChain* sc)
{
	if (!SsgiAvailable() || g_failed || (!g_hooked && g_ao <= 0)) {
		return;
	}
	DXGI_SWAP_CHAIN_DESC desc = {};
	if (!g_ctx) {
		if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_dev)) || !g_dev) {
			Fail("the swap chain's device", E_FAIL);
			return;
		}
		g_dev->GetImmediateContext(&g_ctx);
		if (g_dev->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
			Fail("needing feature level 11", E_FAIL);
			return;
		}
	}
	sc->GetDesc(&desc);
	g_bbW = desc.BufferDesc.Width;
	g_bbH = desc.BufferDesc.Height;
	if (!g_hooked) {
		Hook();
		return;
	}
	// end of the frame: the most drawn scene-like target is the scene of the next one
	PassEnds(g_ctx, g_pass.color);
	g_pass.draws = 0;
	const Count* best = nullptr;
	for (const Count& n : g_counts) {
		if (!best || n.draws > best->draws) {
			best = &n;
		}
	}
	if (g_trace > 0 && best && best->draws >= 100) { // a real 3D frame was logged
		g_trace--;
		XLS_LOG_INFO("mods: ssgi: the frame's passes:");
		for (size_t at = 0; at < g_traceText.size();) {
			size_t end = g_traceText.find('\n', at);
			XLS_LOG_INFO("mods: ssgi: %s", g_traceText.substr(at, end - at).c_str());
			at = end + 1;
		}
		XLS_LOG_INFO("mods: ssgi: frame ends; scene %p, %u draws, effect %s.", (void*)best->color, best->draws, g_done ? "ran" : "did not run");
	}
	g_traceText.clear();
	g_missing = g_done || g_ao <= 0 ? 0 : g_missing + 1;
	if (g_missing == kOffFrames) {
		XLS_LOG_INFO("mods: ssgi: no effect for %d frames (%zu scene-like targets, most draws %u).", kOffFrames, g_counts.size(), best ? best->draws : 0);
	}
	g_scene = best && best->draws >= 30 ? best->color : nullptr;
	g_sceneDraws = best ? best->draws : 0;
	g_soFar = 0;
	g_done = false;
	g_counts.clear();
}

// the swap chain is resizing: hold nothing
void SsgiReset()
{
	DropSized();
	g_scene = nullptr;
	g_pass = Pass();
	g_counts.clear();
}

}
