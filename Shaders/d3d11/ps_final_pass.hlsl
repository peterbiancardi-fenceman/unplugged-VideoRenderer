#ifndef QUANTIZATION
    // 255 or 1023 (Maximum quantized integer value)
    #define QUANTIZATION 255
#endif

Texture2D tex : register(t0);
Texture2D texDither : register(t1);
Texture3D cubeLut : register(t2);
SamplerState samp : register(s0);
SamplerState sampDither : register(s1);
SamplerState sampCube : register(s2);

cbuffer PS_CONSTANTS : register(b0)
{
    float2 ditherCoordScale;
    float  cubeLutEnabled;   // 1.0 when a display calibration LUT is loaded
    float  cubeLutSize;      // N of LUT_3D_SIZE N
    float  ditherEnabled;    // 0.0 when this pass runs only to apply the LUT
    float  cubeLutMode;      // 1 = gamma only, 2 = greyscale, 3 = full 3D
    float2 ditherOffset;     // ClipGuard 2.45.0: temporal dither, a new whole-texel offset each frame (0 = static)
    float  outGamma;         // ClipGuard 2.88.1: 0 = as is (gamma 2.2), 1 = re-encode for 2.4, 2 = for BT.1886
    float  outBlack;         // ClipGuard 2.88.1: BT.1886 black, relative to white
    float  hdrOut;           // ClipGuard 2.254.0: 1 = Output as HDR (test): the finished picture into HDR10 (2.255.0: 2 = the same, the picture BT.2020 already)
    float  hdrWhite;         // ClipGuard 2.254.0: the picture's white in the HDR10 signal, cd/m2
    // ClipGuard 2.154.0: gamut mapping to the projector's measured primaries, just before
    // a LUT built without its own edge fade. gmM: BT.2020 linear -> projector linear
    // (Bradford D65 -> the projector's white), gmI: back. gmY: the projector's luminance
    // weights. gmOn 0 = off.
    float  gmOn;
    float  gmGamma;          // the gamma the LUT reads its input with (2.4 / 2.2)
    float  gmKnee;           // where compression starts (fraction of the projector's edge)
    float  gmPad;            // ClipGuard 2.254.0: also the gamma the picture is decoded with for Output as HDR (test)
    float4 gmM0, gmM1, gmM2;
    float4 gmI0, gmI1, gmI2;
    float4 gmY;
};

// how far along gray + s*d the box [0,1]^3 reaches (s of the edge)
float BoxReach(float3 g, float3 d)
{
    float s = 1e6;
    [unroll] for (int i = 0; i < 3; i++) {
        if (d[i] > 1e-6) s = min(s, (1.0 - g[i]) / d[i]);
        else if (d[i] < -1e-6) s = min(s, g[i] / -d[i]);
    }
    return max(s, 0.0);
}

// ClipGuard 2.154.0: BT.2020 colours the projector can't show are pulled in towards grey of
// the same luminance (the projector's own), along a straight line in linear light, so the
// hue holds. The BT.2020 edge in that direction lands on the projector's edge; colours
// inside up to gmKnee of the edge are untouched, the rest is compressed smoothly (slope 1
// at the knee).
// 2.158.0: near the edge the saturation is kept. A colour too bright for the projector's
// primaries (BT.2020 yellow needing 103% red) is first dimmed, by up to 15%, at the same
// chromaticity, instead of being desaturated towards a grey almost as bright as white. A
// colour only slightly outside the projector's colours (one channel a little below 0,
// up to 5% of the brightest) goes to the nearest edge; from 5% to 15% it blends into the
// roll-off towards grey, which is unchanged for colours well outside.
float3 GamutMap(float3 v)
{
    float3 c2 = pow(saturate(v), gmGamma);
    float3 c = float3(dot(gmM0.xyz, c2), dot(gmM1.xyz, c2), dot(gmM2.xyz, c2));
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
    if (mn >= 0.0 && mx <= 1.0) return v;   // inside: no change
    float k = mx > 1.0 ? max(1.0 / mx, 0.85) : 1.0;   // dimmed by up to 15%
    c *= k; mx *= k; mn *= k;
    float3 oA = saturate(c);
    float Y = saturate(dot(gmY.xyz, c));
    if (Y > 1e-6) {
        float3 g = Y.xxx;
        float3 d = c - g;
        float sP = BoxReach(g, d);        // projector's edge
        if (sP < 1.0) {
            float s2 = max(BoxReach(g, c2 * k - g), 1.0);   // BT.2020's edge (the same line)
            float r = 1.0 / max(sP, 1e-6);    // where the colour is, in units of the projector's edge
            float rmax = s2 * r;              // where BT.2020's edge is
            float t = gmKnee;
            float D = rmax - t, E = 1.0 - t;
            float r2;
            if (r <= t) r2 = r;
            else if (D <= E + 1e-5) r2 = min(r, 1.0);
            else {
                float a = D * E / (D - E);    // Reinhard knee: slope 1 at t, rmax -> 1
                float x = r - t;
                r2 = t + x / (1.0 + x / a);
            }
            r2 = min(r2, 1.0);
            oA = saturate(g + d * (r2 / r));
        }
    }
    float3 oB = saturate(c);                  // the nearest edge
    float nrel = max(-mn, 0.0) / max(mx, 1e-6);
    float w = (1.0 - smoothstep(0.05, 0.15, nrel)) * (1.0 - smoothstep(1.0, 1.05, mx));
    float3 o = lerp(oA, oB, w);
    float3 o2 = float3(dot(gmI0.xyz, o), dot(gmI1.xyz, o), dot(gmI2.xyz, o));
    return pow(saturate(o2), 1.0 / gmGamma);
}

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);

    // ClipGuard 2.88.1: output gamma. The picture is encoded for a gamma 2.2 display
    // (Unplugged's tone mapping and ClipGuard work in 2.2); for a projector set to 2.4
    // or BT.1886 it is re-encoded so that it shows the same light. Not with a
    // calibration LUT (the renderer sends 0 then: the LUT sets the gamma).
    if (outGamma > 0.5) {
        float3 L = pow(saturate(pixel.rgb), 2.2);
        if (outGamma < 1.5) {
            pixel.rgb = pow(L, 1.0 / 2.4);
        } else {
            // BT.1886 (white 1, black outBlack): L = a * max(V + b, 0)^2.4, solved for V
            float lb = pow(max(outBlack, 0.0), 1.0 / 2.4);
            float a = pow(1.0 - lb, 2.4);
            float b = lb / (1.0 - lb);
            pixel.rgb = saturate(pow(L / a, 1.0 / 2.4) - b);
        }
    }

    // Display calibration LUT (.cube). This pass is the last display-referred
    // stage — after tone mapping, after the ML grade, after scaling — which is
    // the only correct place for a correction that describes the PANEL rather
    // than the signal. Trilinear over a TEXTURE3D; the half-texel offset maps
    // 0.0 and 1.0 exactly onto the corner texels instead of half a texel short.
    if (cubeLutEnabled > 0.5 && cubeLutSize > 1.0 && cubeLutMode > 0.5) {
        float n = cubeLutSize;
        float s = (n - 1.0) / n;      // grid scale
        float o = 0.5 / n;            // half-texel so 0.0 and 1.0 hit the corners
        float3 rgb = pixel.rgb;
        if (gmOn > 0.5 && cubeLutMode > 2.5) rgb = GamutMap(rgb);   // 2.154.0

        if (cubeLutMode < 1.5) {
            float y = dot(rgb, float3(0.2126, 0.7152, 0.0722));
            float3 d = cubeLut.Sample(sampCube, float3(y, y, y) * s + o).rgb;
            float y2 = dot(d, float3(0.2126, 0.7152, 0.0722));
            pixel.rgb = (y > 0.0001) ? rgb * (y2 / y) : rgb;
        }
        else if (cubeLutMode < 2.5) {
            // GREYSCALE. Per-channel diagonal: tone response AND grey balance,
            // still with no cross-channel mixing, so gamut is untouched.
            float3 d;
            d.r = cubeLut.Sample(sampCube, float3(rgb.r, rgb.r, rgb.r) * s + o).r;
            d.g = cubeLut.Sample(sampCube, float3(rgb.g, rgb.g, rgb.g) * s + o).g;
            d.b = cubeLut.Sample(sampCube, float3(rgb.b, rgb.b, rgb.b) * s + o).b;
            pixel.rgb = d;
        }
        else {
            // FULL 3D. Tone, grey balance and colour/gamut together.
            pixel.rgb = cubeLut.Sample(sampCube, rgb * s + o).rgb;
        }
    }

    // ClipGuard 2.254.0: Output as HDR (test). The picture above is finished exactly as for SDR; here it is
    // decoded to light (with the gamma it was made for), moved from BT.709 to BT.2020 primaries and encoded
    // in PQ (ST 2084) with its white at hdrWhite nits. The NVIDIA driver sends it unchanged, flagged HDR10. 2.255.0: hdrOut 2 = Output gamut BT.2020: the picture is BT.2020 already, its primaries stay (it was converted a second time).
    if (hdrOut > 0.5) {
        float3 L = pow(saturate(pixel.rgb), gmPad > 1.5 ? gmPad : 2.2);
        if (hdrOut < 1.5) L = float3(dot(float3(0.6274, 0.3293, 0.0433), L),
                   dot(float3(0.0691, 0.9195, 0.0114), L),
                   dot(float3(0.0164, 0.0880, 0.8956), L));
        float3 Y = max(L, 0.0) * (hdrWhite / 10000.0);
        float3 p = pow(Y, 0.1593017578125);
        pixel.rgb = pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
    }

    if (ditherEnabled > 0.5) {
        float4 ditherValue = texDither.Sample(sampDither, input.Tex * ditherCoordScale + ditherOffset);
        pixel = floor(pixel * QUANTIZATION + ditherValue) / QUANTIZATION;
    }

    return pixel;
};