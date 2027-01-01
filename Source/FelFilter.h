// FelFilter.h -- ClipGuard 2.133.0: Dolby Vision FEL enhancement layer enlarged with the
// filters of ETSI GS CCM 001 V1.1.1 Annex B (informative), in exact integer arithmetic, as
// CB1 (CroqueMr/libreelec-CB1, GPL-2.0-or-later) does in its libplacebo FEL patch.
// Was: one bilinear sample of the half-size layer in the converter.
//
// Two passes per plane, each on the layer's 16-bit codes held in R16_UNORM (code / 65535,
// so every stored value is an exact integer code):
//   V: half height -> full height. Luma 4 taps per phase, /128; chroma 2 taps, /256.
//   H: half width -> full width. Even columns copy; odd columns 8 taps, /4096.
// Edges repeat the outermost sample; each pass rounds, shifts and clips to 0..65535.
// GPL-3.0, like the rest of the renderer.
#pragma once

static const char kFelCommon[] = R"HLSL(
Texture2D tIn : register(t0);
struct PS_INPUT { float4 Pos : SV_POSITION; float2 Tex : TEXCOORD; };
int C(int2 p)
{
	uint w, h; tIn.GetDimensions(w, h);
	p = clamp(p, int2(0, 0), int2((int)w, (int)h) - 1);
	return (int)round(tIn.Load(int3(p, 0)).r * 65535.0);
}
float4 Out(int s) { return float4((float)clamp(s, 0, 65535) / 65535.0, 0, 0, 1); }
)HLSL";

// Vertical: output (w, 2h). FEL_CHROMA 1 for the U and V planes.
static const char kFelV[] = R"HLSL(
float4 main(PS_INPUT input) : SV_Target
{
	const int x = (int)input.Pos.x, oy = (int)input.Pos.y, y = oy >> 1;
	int s;
#if FEL_CHROMA
	if ((oy & 1) == 0) s = 64 * C(int2(x, y - 1)) + 192 * C(int2(x, y));
	else               s = 192 * C(int2(x, y)) + 64 * C(int2(x, y + 1));
	s = (s + 128) >> 8;
#else
	if ((oy & 1) == 0) s = -3 * C(int2(x, y - 2)) + 29 * C(int2(x, y - 1)) + 111 * C(int2(x, y)) - 9 * C(int2(x, y + 1));
	else               s = -9 * C(int2(x, y - 1)) + 111 * C(int2(x, y)) + 29 * C(int2(x, y + 1)) - 3 * C(int2(x, y + 2));
	s = (s + 64) >> 7;
#endif
	return Out(s);
}
)HLSL";

// Horizontal: output (2w, h), from the vertical pass.
static const char kFelH[] = R"HLSL(
float4 main(PS_INPUT input) : SV_Target
{
	const int ox = (int)input.Pos.x, y = (int)input.Pos.y, x = ox >> 1;
	if ((ox & 1) == 0) return Out(C(int2(x, y)));
	int s = 22 * C(int2(x - 3, y)) + 94 * C(int2(x - 2, y)) - 524 * C(int2(x - 1, y)) + 2456 * C(int2(x, y))
	      + 2456 * C(int2(x + 1, y)) - 524 * C(int2(x + 2, y)) + 94 * C(int2(x + 3, y)) + 22 * C(int2(x + 4, y));
	return Out((s + 2048) >> 12);
}
)HLSL";
