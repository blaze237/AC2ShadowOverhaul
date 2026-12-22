// What the plugin's rewrites add to the game's lit shaders (src/softshadows.cpp, src/litshader.cpp), as
// full-screen passes for gpu_bench.cpp to time: the shadow filter at width 4 and SSGI's lookup, each as
// it was (every read on every pixel) and as it is (the rest behind a branch). One layer of the scene;
// the game draws more than one where things overlap.

float4 c_Full   : register(c0);  // full-res width, height, 1/width, 1/height
float4 c_Proj   : register(c2);  // A, B, P00, P11
float4 c_Proj2  : register(c3);  // P02, P12
float4 c_Eye    : register(c4);
float4 c_Right  : register(c5);
float4 c_Up     : register(c6);
float4 c_Fwd    : register(c7);
float4 c_Light0 : register(c8);
float4 c_Light1 : register(c9);
float4 c_Light2 : register(c10);
float4 c_ShadowZ  : register(c11);
float4 c_RangeMin : register(c12);
float4 c_RangeMax : register(c13);
float4 c_ScaleX   : register(c14);
float4 c_ScaleY   : register(c15);
float4 c_OffsetX  : register(c16);
float4 c_OffsetY  : register(c17);
float4 c_Bias     : register(c18);
float4 c_Reproj0  : register(c33); // SSGI's reprojection rows (gi.h), the tolerance, the GI texture's size
float4 c_Reproj1  : register(c34);
float4 c_Reproj2  : register(c35);
float4 c_GiSize   : register(c36);

sampler2D s_Depth  : register(s0);
sampler2D s_Shadow : register(s1);
sampler2D s_Gi     : register(s2);

float4 ShadowPos(float2 p) // atlas uv, receiver depth, 1 inside a cascade
{
	float d = tex2Dlod(s_Depth, float4((p + 0.5) * c_Full.zw, 0, 0)).x;
	float z = c_Proj.y / (d - c_Proj.x);
	float2 ndc = float2(p.x * 2.0 * c_Full.z - 1.0, 1.0 - p.y * 2.0 * c_Full.w);
	float2 v = (ndc - c_Proj2.xy) / c_Proj.zw;
	float4 P = float4(c_Eye.xyz + (v.x * c_Right.xyz + v.y * c_Up.xyz + c_Fwd.xyz) * z, 1);
	float3 ls = float3(dot(c_Light0, P), dot(c_Light1, P), dot(c_Light2, P));
	float r = max(abs(ls.x), abs(ls.y));
	float4 s = step(r, c_RangeMax) * step(c_RangeMin, r);
	return float4(float2(dot(s, c_ScaleX), dot(s, c_ScaleY)) * ls.xy + float2(dot(s, c_OffsetX), dot(s, c_OffsetY)),
		ls.z * c_ShadowZ.x + c_ShadowZ.y + dot(s, c_Bias), dot(s, 1) * (d < 1));
}

static const float2 kSize = float2(4096, 1024);

float Lit(float2 base, int i, int j, float depth) { return tex2Dlod(s_Shadow, float4((base + float2(i, j)) / kSize, 0, 0)).x >= depth ? 1.0 : 0.0; }

float4 Filter(float2 p, bool shortcut)
{
	float4 s = ShadowPos(p);
	float2 x = s.xy * kSize - 1.5, f = frac(x), base = x - f + 0.5;
	float wx[5] = { 1 - f.x, 1, 1, 1, f.x }, wy[5] = { 1 - f.y, 1, 1, 1, f.y };
	float sum = 0, count = 0;
	int i, j;
	[unroll] for (j = 0; j < 5; j++)
		[unroll] for (i = 0; i < 5; i++)
			if (!shortcut || (i + j) % 2 == 0 || (i > 0 && i < 4 && j > 0 && j < 4))
			{
				float lit = Lit(base, i, j, s.z);
				sum += lit * wx[i] * wy[j];
				count += lit;
			}
	if (shortcut)
	{
		sum = count > 16.5 ? 16.0 : sum;
		[branch] if (abs(count - 8.5) < 8.0)
			[unroll] for (j = 0; j < 5; j++)
				[unroll] for (i = 0; i < 5; i++)
					if (!((i + j) % 2 == 0 || (i > 0 && i < 4 && j > 0 && j < 4)))
						sum += Lit(base, i, j, s.z) * wx[i] * wy[j];
	}
	return s.w > 0 ? sum / 16.0 : 1.0;
}

float4 PS_Shadow25(float2 p : VPOS) : COLOR0 { return Filter(p, false); }
float4 PS_Shadow17(float2 p : VPOS) : COLOR0 { return Filter(p, true); }

float4 Gi(float2 p, bool shortcut)
{
	float d = tex2Dlod(s_Depth, float4((p + 0.5) * c_Full.zw, 0, 0)).x;
	float z = c_Proj.y / (d - c_Proj.x);
	float4 q = float4(d, p, 1);
	float3 h = float3(dot(q, c_Reproj0), dot(q, c_Reproj1), dot(q, c_Reproj2));
	float2 uv = h.xy / h.z;
	float want = 1.0 / (h.z * z);
	float4 t = tex2Dlod(s_Gi, float4(uv, 0, 0));
	float miss = abs(t.a * want - 1.0) - 0.1;
	if (shortcut)
	{
		[branch] if (miss >= 0)
		{
			uv -= frac(uv * c_GiSize.xy - 0.5) * c_GiSize.zw;
			t = tex2Dlod(s_Gi, float4(uv, 0, 0));
			miss = abs(t.a * want - 1.0) - 0.1;
			uv = miss >= 0 ? uv + c_GiSize.zw : uv;
			t = tex2Dlod(s_Gi, float4(uv, 0, 0));
			miss = abs(t.a * want - 1.0) - 0.1;
			uv = miss >= 0 ? (floor(p * 0.5) + 0.5) * c_GiSize.zw : uv;
			t = tex2Dlod(s_Gi, float4(uv, 0, 0));
			miss = abs(t.a * want - 1.0) - 0.1;
			float4 last = tex2Dlod(s_Gi, float4(uv, 0, 3));
			t = miss >= 0 ? last : t;
		}
		return t;
	}
	uv = miss >= 0 ? uv - frac(uv * c_GiSize.xy - 0.5) * c_GiSize.zw : uv;
	t = tex2Dlod(s_Gi, float4(uv, 0, 0));
	miss = abs(t.a * want - 1.0) - 0.1;
	uv = miss >= 0 ? uv + c_GiSize.zw : uv;
	t = tex2Dlod(s_Gi, float4(uv, 0, 0));
	miss = abs(t.a * want - 1.0) - 0.1;
	uv = miss >= 0 ? (floor(p * 0.5) + 0.5) * c_GiSize.zw : uv;
	t = tex2Dlod(s_Gi, float4(uv, 0, 0));
	miss = abs(t.a * want - 1.0) - 0.1;
	float4 last = tex2Dlod(s_Gi, float4(uv, 0, 3));
	return miss >= 0 ? last : t;
}

float4 PS_Gi5(float2 p : VPOS) : COLOR0 { return Gi(p, false); }
float4 PS_Gi1(float2 p : VPOS) : COLOR0 { return Gi(p, true); }
