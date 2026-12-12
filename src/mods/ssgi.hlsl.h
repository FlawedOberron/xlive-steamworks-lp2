// The shaders of ssgi.cpp (HLSL, shader model 5), compiled when the effect is first turned on. All ours.
#pragma once

namespace xls::mods {

// One source, compiled per entry point. MS = 1: the game's depth is multisampled.
static const char kSsgiHlsl[] = R"HLSL(
cbuffer C : register(b0)
{
	float2 fullSize;   // the scene, pixels
	float2 halfSize;   // the AO targets, pixels
	float2 tanHalf;    // tan(fov / 2), x and y
	float nearZ, farZ;
	float reversed;    // 1: the depth buffer is far = 0
	float radius;      // AO reach, cm
	float giRadius;    // bounce light reach, cm
	float strength;
	float gi;          // bounce light strength, 0 = off
	float fadeStart, fadeEnd; // cm
	float dirs;        // directions
	float steps;       // samples along each
	float2 blurDir;
	float debugView;
};

#if MS
Texture2DMS<float> tDepth : register(t0);
float RawDepth(int2 p) { return tDepth.Load(clamp(p, int2(0, 0), int2(fullSize) - 1), 0); }
#else
Texture2D<float> tDepth : register(t0);
float RawDepth(int2 p) { return tDepth.Load(int3(clamp(p, int2(0, 0), int2(fullSize) - 1), 0)); }
#endif
Texture2D<float4> tColor : register(t1);  // the scene so far, resolved
Texture2D<float> tLinear : register(t2);  // half size view depth, cm
Texture2D<float4> tAo : register(t3);     // rgb bounce light, a visibility
SamplerState sPoint : register(s0);
SamplerState sLinear : register(s1);

struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

V VsMain(uint id : SV_VertexID)
{
	V o;
	o.uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}

float Linear(float d)
{
	d = lerp(d, 1 - d, reversed);
	return nearZ * farZ / max(farZ - d * (farZ - nearZ), 1e-4);
}

float3 ViewPos(float2 uv, float z)
{
	return float3((uv * 2 - 1) * float2(1, -1) * tanHalf * z, z);
}

// the nearest of the 2x2, so thin things keep their edge
float PsDepth(V i) : SV_Target
{
	int2 p = int2(i.pos.xy) * 2;
	float a = min(Linear(RawDepth(p)), Linear(RawDepth(p + int2(1, 0))));
	float b = min(Linear(RawDepth(p + int2(0, 1))), Linear(RawDepth(p + int2(1, 1))));
	return min(a, b);
}

float Z(int2 p)
{
	return tLinear.Load(int3(clamp(p, int2(0, 0), int2(halfSize) - 1), 0));
}

float3 PosAt(int2 p)
{
	return ViewPos((float2(p) + 0.5) / halfSize, Z(p));
}

// from the smaller step each way, so an edge doesn't bend the normal
float3 NormalAt(int2 p, float3 c)
{
	float3 l = c - PosAt(p - int2(1, 0)), r = PosAt(p + int2(1, 0)) - c;
	float3 u = c - PosAt(p - int2(0, 1)), d = PosAt(p + int2(0, 1)) - c;
	float3 x = abs(l.z) < abs(r.z) ? l : r;
	float3 y = abs(u.z) < abs(d.z) ? u : d;
	float3 n = cross(x, y);
	float len = length(n);
	n = len > 1e-6 ? n / len : float3(0, 0, -1);
	return dot(n, c) > 0 ? -n : n;  // towards the camera
}

float Noise(float2 p)
{
	return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float4 PsAo(V i) : SV_Target
{
	int2 p = int2(i.pos.xy);
	float z = Z(p);
	float fade = 1 - saturate((z - fadeStart) / max(fadeEnd - fadeStart, 1));
	if (fade <= 0) {
		return float4(0, 0, 0, 1);
	}
	float3 c = PosAt(p);
	float3 n = NormalAt(p, c);
	float turn = Noise(i.pos.xy) * 6.2831853;
	float jitter = Noise(i.pos.xy + 37.5);
	// a reach in pixels, kept between a few pixels and a part of the screen
	float scale = halfSize.y * 0.5 / (z * tanHalf.y);
	float px = clamp(radius * scale, 3, halfSize.y * 0.2);
	float giPx = clamp(giRadius * scale, 6, halfSize.y * 0.4);
	float occ = 0;
	float3 light = 0;
	int nd = (int)dirs, ns = (int)steps;
	[loop] for (int d = 0; d < nd; d++) {
		float a = turn + d * 6.2831853 / nd;
		float2 dir = float2(cos(a), sin(a));
		[loop] for (int s = 0; s < ns; s++) {
			float t = (s + jitter + 0.15) / ns;
			int2 q = p + int2(round(dir * t * t * px + dir));
			if (all(q >= 0) && all(q < int2(halfSize))) {
				float3 v = PosAt(q) - c;
				float dist = max(length(v), 1e-3);
				occ += saturate(dot(n, v) / dist - 0.12) * saturate(1 - dist / radius);
			}
			if (gi > 0) {
				int2 g = p + int2(round(dir * t * giPx + dir));
				if (all(g >= 0) && all(g < int2(halfSize))) {
					float3 v = PosAt(g) - c;
					float dist = max(length(v), 1e-3);
					float f = saturate(1 - dist / giRadius);
					float3 col = tColor.SampleLevel(sLinear, (float2(g) + 0.5) / halfSize, 0).rgb;
					light += min(max(col, 0), 4) * saturate(dot(n, v) / dist - 0.05) * f;  // one very bright pixel mustn't flash
				}
			}
		}
	}
	float all_ = max(nd * ns, 1);
	float vis = saturate(1 - strength * 2.6 * occ / all_);
	light *= gi * 1.8 / all_;
	return float4(light * fade, lerp(1, vis, fade));
}

float4 PsBlur(V i) : SV_Target
{
	int2 p = int2(i.pos.xy);
	float z = Z(p);
	float4 sum = 0;
	float w = 0;
	[unroll] for (int k = -4; k <= 4; k++) {
		int2 q = clamp(p + int2(blurDir) * k, int2(0, 0), int2(halfSize) - 1);
		float f = exp(-k * k / 9.0) * saturate(1 - abs(Z(q) - z) / (z * 0.02 + 4));
		sum += tAo.Load(int3(q, 0)) * f;
		w += f;
	}
	return sum / max(w, 1e-4);
}

// out = added light, scene x a (blend: one, source alpha)
float4 PsComposite(V i) : SV_Target
{
	int2 p = int2(i.pos.xy);
	float raw = RawDepth(p);
	float z = Linear(raw);
	float2 h = (i.pos.xy) * 0.5 - 0.5;
	int2 b = int2(floor(h));
	float2 fr = h - b;
	float4 sum = 0;
	float w = 0;
	[unroll] for (int k = 0; k < 4; k++) {
		int2 o = int2(k & 1, k >> 1);
		int2 q = clamp(b + o, int2(0, 0), int2(halfSize) - 1);
		float f = (o.x ? fr.x : 1 - fr.x) * (o.y ? fr.y : 1 - fr.y) + 0.01;
		f *= 1 / (0.01 + abs(Z(q) - z) / z);
		sum += tAo.Load(int3(q, 0)) * f;
		w += f;
	}
	float4 ao = sum / max(w, 1e-6);
	if (z >= farZ * 0.98) {
		ao = float4(0, 0, 0, 1);  // sky
	}
	if (debugView > 0.5) {
		return float4(ao.rgb + ao.aaa * 0.5, 0);
	}
	// the surface's own colour isn't known: the lit colour's hue stands in for it
	float3 col = max(tColor.Load(int3(p, 0)).rgb, 0);
	float lum = dot(col, float3(0.299, 0.587, 0.114));
	float3 albedo = saturate(col / max(lum, 0.05) * 0.5);
	return float4(min(ao.rgb * albedo, 2), ao.a);
}
)HLSL";

}
