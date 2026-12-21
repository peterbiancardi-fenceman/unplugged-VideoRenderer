// Zion ML grade — unified ICtCp tone curve ("The Oracle v3").
// Three XGBoost models define a single tone curve on the I (intensity) channel:
//   Shadow toe  [0, 0.4]  — DV L2 offset pedestal lift, anchors the black point
//   Gamma       [0.5, 1.5] — DV L2 power midtone contrast, lifts/lowers midrange
//   Highlight   [-0.3, 0.5] — DV gold curve shoulder deviation, shapes the rolloff
// Operating in ICtCp preserves Ct/Cp (chrominance) — no skin tone or hue shift.
#include "../convert/st2084.hlsl"
#include "../convert/ictcp.hlsl"

Texture2D tex : register(t0);
SamplerState samp : register(s0);
Texture2D sky_mask : register(t2);   // 640x360 R8G8 semseg (R=sky, G=person)
SamplerState sampSky : register(s2);
Texture2D src_tex : register(t3);    // pre-grade source (convert output) for the skin tone leg
SamplerState sampSrc : register(s3);
Texture2D skin_gate : register(t4);  // 160x90 R8 Poisson-relaxed person×skin gate (C1 -> 0)
SamplerState sampGate : register(s4);
Texture2D skin_lut : register(t1);   // trained P(skin) LUT, sampled on gamma-2.2 Cr/Cb
SamplerState sampSkin : register(s1);

struct PS_INPUT
{
	float4 Pos : SV_POSITION;
	float2 Tex : TEXCOORD;
};

cbuffer MLParams : register(b0)
{
	float MLGamma;
	float MLShadowToe;
	float MLShadowKnee;
	float MLShadowDehaze;
	float MLHighlightRolloff;
	float MLHighlightKnee;
	float MLGuard;
	float MLHunt;
	float MLL1Max;
	float MLHiDesat;
	float IsPQ;
	float Padding;
	float MLChromaNeutral;
	float MLChromaFire;
	float MLChromaKnee;
	float MLChromaSkinProtect;
	float MLSkinLUTCR0;
	float MLSkinLUTCR1;
	float MLSkinLUTCB0;
	float MLSkinLUTCB1;
	float MLChromaGate;
	float MLHuntGate;
	float _reserved0;
	float _reserved1;
	float _reserved2;
	float _reserved3;
	float _reserved4;
	float _reserved5;
	float uBarTop;
	float uBarBottom;
	float uBarV0;
	float uBarSpan;
	float uBarFeather;
	float uBarBlack;
	float uBarHighlight;
	float _padBar;
	float MCStrength;
	float MCZoneLo;
	float MCSkinProtect;
	float MCRatioCap;
	float FaceProtect;
	float FaceFeather;
	float FaceExpand;
	float FaceDebugVis;
	int   NumFaces;
	float3 _padFace;
	float4 FaceBox[4];
	float4 FaceTrackId;
	// Sky tone leg (stage 3) — appended tail, offsets of prior fields unchanged
	float MLSkyStrength;
	float MLSkyGuard;
	float MLSkyLuma;
	float MLSkyUVOffX;
	float MLSkyUVOffY;
	float MLSkyUVScX;
	float MLSkyUVScY;
	float _padSky;
	// Person skin protection (stage 4) — appended tail, offsets above unchanged
	float MLSkinPersonStrength;  // 0..1 LUT-only-inside-people gate; 0 = legacy
	float MLSkinPersonDebugVis;  // 0/1 magenta person-mask overlay
	float _padPerson0;
	float _padPerson1;
	// Skin tone-preservation (stage 5) — appended tail
	float MLSkinAnchor;    // skin-set mean source luma (IIR, gamma-2.2)
	float MLSkinPreserve;  // 0..1 luma re-anchor toward source skin tone (Poisson-gated)
	float MLSkinPad0;
	float MLSkinPad1;
	// Appended tail (offsets above unchanged). Only this shader declares this far.
	// The user's signed offset on the model's gamma, kept SEPARATE from MLGamma so
	// it can be held back inside skin by the trained skin LUT below.
	float MLGammaTopUp;
	// Shadow PEDESTAL — a true offset, independent of x (see applyToneCurve). Takes a
	// padding slot at the tail, which only this shader declares, so the shared
	// MLParams_t grows by nothing and every existing offset is unchanged.
	float MLShadowPedestal;
	float MLGamutCap;
	float MLGamutMap709;
	// Shadow TOE SLOPE — the actuator that reveals shadow detail (stage 0 below).
	// 1.0 = off. Appended tail with its own padding so the 16-byte cbuffer rule holds
	// and no other ps_ml_* mirror shifts.
	float MLShadowSlope;
	float _padS0;
	float _padS1;
	float _padS2;
};

static const float3 luma_w = float3(0.2126, 0.7152, 0.0722);

// Source gamma-2.2 luma at a content uv (SDR-ized the same way as the seg preview).
float srcLumAt(float2 uv)
{
	float3 r = src_tex.Sample(sampSrc, saturate(uv)).rgb;
	if (IsPQ > 0.5) {
		float3 l = ST2084ToLinear(float4(r, 0.0), 10000.0).rgb;
		return dot(pow(saturate(l / 400.0f), 1.0f / 2.2f), luma_w);
	}
	return dot(max(r, 0.0), luma_w);
}

// Unified tone curve: shadow toe → gamma (sky-relaxed guard) → highlight rolloff →
// sky cloud-band lift. Operates on I_norm; returns graded I_norm. `sky` = S *
// MLSkyStrength (0 when sky features are off → exactly the global path).
float applyToneCurve(float x, float sky, float skinW)
{
	// (_reserved0 = 1): over full stays as it is (the curve ends at full)
	if (_reserved0 > 0.5 && x >= 1.0)
		return x;
	// 0. Shadow TOE SLOPE — the actuator that REVEALS shadow detail.
	//
	// A pedestal (additive, stage 1b in the reconstruction) lifts black to grey and
	// veils the picture: it adds the same amount to a pixel at 0 and to a pixel at
	// 0.01, so detail that was crushed stays crushed and everything below the knee
	// carries a milky floor. Seen on a dark tent interior as "a grey layer on top".
	//
	// A power below the knee does the opposite. 0 stays 0, the knee stays exactly put,
	// and everything between is expanded in log: the code span that dark detail
	// occupies moves up out of the display's invisible floor while its internal
	// contrast — the detail itself — is preserved. That is revealing shadows rather
	// than painting over them.
	//
	// 1.0 = identity, i.e. the previous picture exactly.
	if (MLShadowSlope < 0.999 && x > 0.0 && x < MLShadowKnee) {
		x = MLShadowKnee * pow(x / MLShadowKnee, MLShadowSlope);
	}

	// 1. Shadow toe: DV L2 offset pedestal lift — raises dark end toward knee
	//
	// MISLABELLED, and knowingly left alone: this is a GAIN (the lift is
	// proportional to x), so despite the name it cannot raise a pixel already at
	// code 0-4. MLShadowToe is the shadow model's output and its prediction is
	// calibrated to this form, so reshaping it would silently invalidate the model.
	// The real offset is MLShadowPedestal, applied after the reconstruction below.
	if (MLShadowToe > 0.005 && x < MLShadowKnee && x > 0.0) {
		float t = 1.0 - x / max(MLShadowKnee, 0.01);
		x += MLShadowToe * x * t * t;
		x = saturate(x);
	}

	// 2. Gamma with a sky-relaxed guard leg. Both legs use the SAME curve family
	// and differ only in the highlight guard, so they coincide below the guard band.
	// The user's top-up rides THIS block rather than a separate stage, so the
	// fade/hi_g guards bound it too — it stays a midtone move and cannot reach the
	// shadows or the highlights. It is held back inside skin so the lift lands on
	// the picture and not on faces; the model's own MLGamma is untouched either way.
	const float g = MLGamma + MLGammaTopUp * (1.0 - skinW);
	if (g != 1.0 && x > 0.001 && x < 0.999) {
		float fade = smoothstep(0.08, 0.45, x);
		float hi_g = smoothstep(MLGuard, 0.98, x);
		float hi_s = smoothstep(MLSkyGuard, 0.98, x);
		float p = pow(x, 1.0 / g);
		float I_g = lerp(x, p, fade * (1.0 - hi_g));
		float I_s = lerp(x, p, fade * (1.0 - hi_s));
		x = lerp(I_g, I_s, sky);
	}

	// 3. Highlight rolloff — softened inside sky so the shoulder keeps the sky's
	// luminance structure instead of crushing it.
	if (abs(MLHighlightRolloff) > 0.005 && x > MLHighlightKnee && x < (_reserved0 > 0.5 ? 1.0 : 0.995)) {   // up to the very end when what is above is kept: no step there
		float span = max(1.0 - MLHighlightKnee, 0.01);
		float t = (x - MLHighlightKnee) / span;
		float shoulder = MLHighlightRolloff * t * t * (1.0 - x);
		float skyScale = 1.0 - 0.5 * sky;
		x = saturate(x + shoulder * skyScale);
	}

	// 4. Sky cloud-band lift — range re-allocation inside sky.
	{
		float band = smoothstep(0.40f, 0.55f, x) * (1.0f - smoothstep(0.85f, 0.95f, x));
		x += sky * 0.06f * band;
		x = saturate(x);
	}
	return x;
}

float4 main(PS_INPUT input) : SV_Target
{
	float4 color = tex.Sample(samp, input.Tex);

	// Convert to linear nits → ICtCp
	float3 lin;
	if (IsPQ > 0.5) {
		lin = ST2084ToLinear(float4(color.rgb, 0.0), 10000.0).rgb;
	} else {
		lin = pow(max(color.rgb, 0.0), 2.2) * SDR_PEAK_NITS;
	}
	float3 ictcp = linear_to_ictcp(lin);

	// Skin weight from the trained P(skin) LUT — the SAME derivation the chroma
	// pass uses (gamma-2.2 Cr/Cb against the same grid bounds), so the two passes
	// agree on what counts as skin. Sampled here rather than inside applyToneCurve
	// because it needs `lin`, which only main() has.
	float3 g22 = (IsPQ > 0.5) ? pow(max(lin, 0.0), 1.0 / 2.2) : color.rgb;
	const float y_g22 = dot(g22, luma_w);
	const float cr = (g22.r - y_g22) / 1.5748;
	const float cb = (g22.b - y_g22) / 1.8556;
	const float2 skin_uv = saturate(float2(
		(cr - MLSkinLUTCR0) / (MLSkinLUTCR1 - MLSkinLUTCR0),
		(cb - MLSkinLUTCB0) / (MLSkinLUTCB1 - MLSkinLUTCB0)));
	const float skinW = skin_lut.Sample(sampSkin, skin_uv).r;

	float I = ictcp.x;
	float I_peak = (IsPQ > 0.5) ? max(MLL1Max, 0.01) : SDR_I_PEAK_PQ;
	float I_norm = I / I_peak;

	// Sky mask (t2, content-aligned 640x360) — sampled once at the CONTENT uv
	// (input.Tex spans the window; the content sits at uvOff..(uvOff+uvSc)),
	// used by the tone leg below and the debug overlay at the end.
	float2 cuv = (input.Tex - float2(MLSkyUVOffX, MLSkyUVOffY))
		/ max(float2(MLSkyUVScX, MLSkyUVScY), 0.001f);
	// In-content gate: window pixels OUTSIDE the content rect (letterbox/pillarbox
	// bars) must not read the clamped mask edge — S=0 kills both the tone leg and
	// the overlay there, so bars stay clean. (all() on a float2 is lane-wise.)
	const float inContent = (all(cuv >= 0.0) && all(cuv <= 1.0)) ? 1.0 : 0.0;
	const float2 maskRG = sky_mask.Sample(sampSky, saturate(cuv)).rg * inContent;
	const float rawS = maskRG.r;   // sky (class 10)
	const float rawP = maskRG.g;   // person | rider (class 11|12)
	float S = (MLSkyStrength > 0.001) ? rawS : 0.0f;

	// === UNIFIED TONE CURVE (shadow toe → gamma → highlight rolloff) ===
	// Global — applied to every pixel identically; S=0 reproduces the global path.
	const float skyT = S * MLSkyStrength;
	const float I_normIn = I_norm;   // pre-curve level: the pedestal's taper key
	I_norm = applyToneCurve(I_norm, skyT, skinW);

	// Skin tone-preservation (stage 5): steer the WHOLE person region's luma back
	// toward the source skin tone. The gate is a POISSON-RELAXED FIELD of the pure
	// person mask (t4, built CPU-side in UpdateSkinGate — NO skin LUT): 1 on a
	// safe plateau deep inside the person, 0 outside, and the harmonic tail
	// between is C1-smooth — no spatial step at the silhouette (seam gone at any
	// strength), interior keeps the full strength-scaled re-anchor (visible sweep).
	// OFF by default (MLSkinPreserve = 0 → bit-identical legacy); src_tex (t3)
	// still supplies the per-pixel source luma for the desired target.
	if (MLSkinPersonStrength > 0.001 && MLSkinPreserve > 0.001 && MLSkinAnchor > 0.01f && !(_reserved0 > 0.5 && I_norm > 1.0)) {
		const float u = skin_gate.Sample(sampGate, saturate(cuv)).r * inContent;
		if (u > 0.005) {
			// post-curve OUTPUT luma (reconstruct the grade result, not the input)
			float3 icOut = ictcp; icOut.x = I_norm * I_peak;
			float3 linOut = ictcp_to_linear(icOut);
			float outLum = (IsPQ > 0.5) ? pow(max(dot(linOut, luma_w), 0.0), 1.0f / 2.2f)
			                            : dot(pow(saturate(linOut / SDR_PEAK_NITS), 1.0f / 2.2f), luma_w);
			const float srcLum = srcLumAt(cuv);
			float desired = clamp(MLSkinAnchor + (srcLum - MLSkinAnchor) * MLSkinPreserve, 0.0, 1.0);
			float corr = clamp(desired - outLum, -0.10f, 0.10f);
			I_norm = saturate(I_norm + corr * u * MLSkinPersonStrength * 0.32f);
		}
	}
	// The curve's move on I, turned into a per-pixel GAIN on the whole colour.
	//
	// This used to be `ictcp.x = I_norm * I_peak;` with Ct/Cp handed back
	// untouched — which is NOT hue-preserving, it is saturation-changing: I moves,
	// the PQ-encoded chroma stays, so the colour slides whenever the curve moves.
	//
	// And the curve DOES move inside a single shot. The Auto gamma is IIR smoothed
	// (DX11VideoProcessor.cpp: 0.10/0.90, snapping only when the scene peak shifts
	// more than 0.15 PQ), so as a camera settles the gamma ramps over ~0.4 s. That
	// ramp was reaching the screen as colour: an indoor orange diffuse light fading
	// to pale yellow then white, green going pale, inside one scene.
	//
	// Scaling the whole colour instead makes a curve move a LUMINANCE move. A
	// linear scale of R, G and B leaves chromaticity exactly where it was, so the
	// grade may ramp as much as it likes and hue and relative saturation hold. The
	// header claim above — "preserves Ct/Cp, no skin tone or hue shift" — is only
	// true once the colour is carried along like this.
	const float I_new   = I_norm * I_peak;
	const float nitsOld = ST2084ToLinear(float4(I,     0.0, 0.0, 0.0), 10000.0).x;
	const float nitsNew = ST2084ToLinear(float4(I_new, 0.0, 0.0, 0.0), 10000.0).x;
	const float g       = nitsNew / max(nitsOld, 1e-6);

	// Inverse: ICtCp → linear nits, scaled by the curve's gain, → output encoding.
	// `ictcp` still holds the ORIGINAL I here (only the local I_norm was curved).
	float3 rgb_out = ictcp_to_linear(ictcp) * g;

	// Shadow PEDESTAL — added as LIGHT, after the reconstruction, because it cannot
	// be done anywhere above here.
	//
	// The curve's move reaches the screen as a GAIN on the original colour (g, and
	// rgb_out *= g) — that is what keeps hue and relative saturation locked while the
	// Auto gamma ramps. The consequence is that 0 * g == 0 for any g: no luma-only
	// term in this shader can raise a pixel that is already black. Measured, twice:
	// crushFrac was unchanged across the whole grade, and unchanged again when this
	// was first tried through I_norm like a second toe.
	//
	// So this is a neutral (equal on R,G,B — adds light, not chroma) amount, sized so
	// that an otherwise-black pixel ENCODES to MLShadowPedestal. Tapered to zero at
	// the shadow knee off the pre-curve level, so midtones and highlights are
	// untouched by construction, and gated on inContent because the letterbox matte
	// is black in the source and the bar repaint is off in practice — ungated, this
	// would turn it grey. 0 = the previous picture exactly.
	if (MLShadowPedestal > 0.0 && inContent > 0.5) {
		const float t = 1.0 - saturate(I_normIn / max(MLShadowKnee, 0.01));
		if (t > 0.0) {
			// encoded = pow(lin / peak, 1/2.2)  =>  lin = peak * encoded^2.2
			const float add = (IsPQ > 0.5)
				? ST2084ToLinear(float4(MLShadowPedestal, 0.0, 0.0, 0.0), 10000.0).x
				: SDR_PEAK_NITS * pow(MLShadowPedestal, 2.2);
			rgb_out += add * t * t;
		}
	}

	if (IsPQ > 0.5) {
		color.rgb = LinearToST2084(float4(rgb_out, 0.0), 10000.0).rgb;
	} else {
		color.rgb = pow(clamp(rgb_out / SDR_PEAK_NITS, 0.0, _reserved0 > 0.5 ? 1.6338 : 1.0), 1.0 / 2.2);
	}

	// Debug: sky-mask overlay (validation only — no tone effect yet). Cyan on
// the sky region from the t2 mask; rides _reserved5 (bMLSkyDebugVis).
	if (_reserved5 > 0.5) {
		// Full-res 640x360 mask at the CONTENT uv — same remap as the tone leg,
		// so the cyan overlay shows exactly which pixels the tone is affecting.
		// Uses rawS (not strength-gated S) so the mask is visible at any strength.
		float S2 = smoothstep(0.25, 0.75, rawS);
		color.rgb = lerp(color.rgb, float3(0.0, 1.0, 1.0) * 0.6, S2 * 0.5);
	}

	// Debug: person-mask overlay (stage 4, validation). Magenta on people from
	// the G channel, same content UV — gates only on the debug flag so it shows
	// at any person strength (rawP, not the strength-gated weight).
	if (MLSkinPersonDebugVis > 0.5) {
		float P2 = smoothstep(0.25, 0.75, rawP);
		color.rgb = lerp(color.rgb, float3(1.0, 0.0, 1.0) * 0.6, P2 * 0.5);
	}

	// Debug: track-colored ellipses — DISABLED (face detection removed; person
// instances replace it). FaceBox/FaceTrackId cbuffer decls stay for layout.
	if (0) {
		// face-track ellipse draw removed
	}

	return color;
}
