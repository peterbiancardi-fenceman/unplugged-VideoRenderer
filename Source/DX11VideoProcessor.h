/*
* (C) 2018-2026 see Authors.txt
*
* This file is part of MPC-BE.
*
* MPC-BE is free software; you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation; either version 3 of the License, or
* (at your option) any later version.
*
* MPC-BE is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program.  If not, see <http://www.gnu.org/licenses/>.
*
*/

#pragma once

#include "RifeTrt.h"   // 2.141.0

#include <climits>   // 2.159.0
#include <DXGI1_2.h>
#include <dxva2api.h>
#include <dxgi1_5.h>
#include <strmif.h>
#include <map>
#include "IVideoRenderer.h"
#include "DX11Helper.h"
#include "D3D11VP.h"
#include "D3DUtil/D3D11Font.h"
#include "D3DUtil/D3D11Geometry.h"
#include "VideoProcessor.h"
#include "SubPic/DX11SubPic.h"
#include "ml_model.h"
#include "MlGen2.h"   // ClipGuard 2.256.0: the Gen 2 tone models
#include "ml_features.h"
#include "face_detect.h"
#include "sky_seg.h"
#include "person_seg.h"
#include "AiFaces.h"   // 2.244.21
#include "AiPeople.h"
#include "BYTETracker.h"
#include "ClipGuard.h"
#include "NeuralUpscale.h"
#include <thread>   // 2.136.0: frame lock
#include "SSimSuperRes.h"
#include "Ravu.h"       // 2.114.0
#include "SSimDown.h"   // 2.114.0
#include "FelRing.h"

#include <atomic>
#include <memory>

#define TEST_SHADER 0

class CVideoRendererInputPin;

class CDX11VideoProcessor
	: public CVideoProcessor
{
private:
	friend class CVideoRendererInputPin;

	// Direct3D 11
	CComPtr<ID3D11Device1>        m_pDevice;
	CComPtr<ID3D11DeviceContext1> m_pDeviceContext;
	CComPtr<ID3D11SamplerState>   m_pSamplerPoint;
	CComPtr<ID3D11SamplerState>   m_pSamplerLinear;
	CComPtr<ID3D11SamplerState>   m_pSamplerDither;
	CComPtr<ID3D11BlendState>     m_pAlphaBlendState;
	CComPtr<ID3D11VertexShader>   m_pVS_Simple;
	CComPtr<ID3D11PixelShader>    m_pPS_Simple;
	CComPtr<ID3D11PixelShader>    m_pPS_BitmapToFrame;
	CComPtr<ID3D11InputLayout>    m_pVSimpleInputLayout;
	CComPtr<ID3D11Buffer>         m_pVertexBuffer;
	CComPtr<ID3D11Buffer>         m_pResizeShaderConstantBuffer;
	CComPtr<ID3D11Buffer>         m_pHalfOUtoInterlaceConstantBuffer;
	CComPtr<ID3D11Buffer>         m_pFinalPassConstantBuffer;

	DXGI_SWAP_EFFECT              m_UsedSwapEffect = DXGI_SWAP_EFFECT_DISCARD;

#if TEST_SHADER
	CComPtr<ID3D11PixelShader>    m_pPS_TEST;
#endif

	Tex11Video_t m_TexSrcVideo; // for copy of frame
	// 2.58.0: an HDR10 file labelled full range is checked against its own picture.
	// 0 nothing to check, 1 checking, 2 limited (the label was wrong), 3 full (the label is right)
	int   m_rangeCheck = 0;
	int   m_rangeBright = 0, m_rangeContent = 0;   // probes with picture and nothing outside 64-940
	bool  m_rangeApply = false;                     // re-initialise with the decision at the next frame
	bool  m_rangePending = false;                   // a copy is waiting in the staging texture
	DWORD m_rangeTick = 0;
	CComPtr<ID3D11Texture2D> m_pRangeStaging;
	void  RangeProbe(ID3D11Texture2D* pTex, UINT slice);
	// 2.58.0: the HDR10 information as the file sends it, for the banner only (the tone
	// mapping is not given it: it measures the picture itself).
	UINT  m_bnCll = 0, m_bnFall = 0, m_bnMmax = 0, m_bnMmin = 0;
	Tex2D_t m_TexConvertOutput;
	Tex2D_t m_TexResize;        // for intermediate result of two-pass resize
	CTex2DRing m_TexsPostScale;
	Tex2D_t m_TexDither;

	// for GetAlignmentSize()
	struct Alignment_t {
		Tex11Video_t texture;
		ColorFormat_t cformat = {};
		LONG cx = {};
	} m_Alignment;

	// D3D11 Video Processor
	CD3D11VP m_D3D11VP;

	// Display calibration 3D LUT (see LoadCubeLut). Bound to t2/s2 of the final pass.
	CComPtr<ID3D11Texture3D>          m_pCubeLut;
	CComPtr<ID3D11ShaderResourceView> m_pCubeLutSRV;
	CComPtr<ID3D11SamplerState>       m_pCubeLutSampler;
	int  m_iCubeLutSize    = 0;      // N of LUT_3D_SIZE N; 0 == no LUT loaded
	bool m_bCubeLutEnabled = false;
	int  m_iCubeLutMode    = 3;      // default full 3D (the historical behaviour)
	// ClipGuard 2.88.3: the LUT as the banner names it (any LUT, the player's too).
	std::wstring m_wsCubeLutName;    // the file's name, or its .txt description
	bool m_bCubeLutFailed = false;   // the last load failed
	bool m_bCubeLutHad    = false;   // one was loaded, then cleared (F5 or None)
	// The final pass is normally gated on dithering. A loaded LUT must run there
	// regardless (it is the only display-referred stage), so the pass is forced on
	// and the dither sample is skipped in the shader when it is not wanted.
	bool m_bDitherActive   = false;

	CComPtr<ID3D11Buffer> m_pCorrectionConstants;
	CComPtr<ID3D11PixelShader> m_pPSCorrection;
	const wchar_t* m_strCorrection = nullptr;

	// [CBPROBE] sdrNits live-re-push investigation. The [SHADER-CB] log proves the
	// CPU wrote new constants into m_pCorrectionConstants; the user says the picture
	// does not change. The only way those two facts coexist is if the ACTIVE
	// correction draw reads a DIFFERENT buffer than the one being updated (or the
	// draw does not run). So: on every settings push arm a few frames, and on those
	// frames read back what b0 the live draw actually had bound — pointer identity
	// plus the float values (via a staging copy; DEFAULT buffers cannot be Map'd).
	// No [CBPROBE] line after arming = the draw site never ran. That is also an answer.
	CComPtr<ID3D11Buffer> m_pCbProbeStaging;
	LONG m_iCbProbeTicks = 0;
	UINT64 m_uCorrectionDraws = 0; // liveness: [CBPROBE] alive line every 300 draws

	// Experimental tone mapping (libplacebo port — see namespace exptm in the .cpp).
	// A 1D tone curve built on the CPU from the same per-frame scene statistics the
	// Zion grade already extracts, sampled by the converter instead of evaluating a
	// fixed curve per pixel. Bound to t1/s1 of the correction pass; 1D because the
	// curve is applied per channel, matching the existing ToneMappingHable.
	//
	// Selecting none of these leaves the shipped tone mapping bit-identical: the
	// shader branches on toneLutEnable, and the constant is 0 unless a mapper is on.
	CComPtr<ID3D11Texture2D>          m_pToneLut;
	CComPtr<ID3D11ShaderResourceView> m_pToneLutSRV;
	CComPtr<ID3D11SamplerState>       m_pToneLutSampler;
	int   m_iExperimentalToneMapper = 0;    // 0 = off (shipped path), 1 = spline
	float m_fToneLutContrast = 0.50f;       // pl_tone_map_spline "Contrast", 0.00 .. 1.50
	float m_fToneLutPivotScale = 1.0f;      // scales the scene avg feeding the spline pivot

	// Everything the curve is built from. Keeping the whole input set in one place is
	// deliberate: the rebuild test used to name fields one at a time, which stops
	// rebuilding the day a field is added — and the symptom is a control that does
	// nothing. The comparison itself lives in UpdateToneLut() because the two
	// scene statistics get a deadband and the configuration fields do not.
	struct ToneLutKey {
		float pqMin = 0.0f;        // index axis, PQ code values
		float pqMax = 0.0f;
		float pqAvg = 0.0f;        // scene average, PQ — drives the pivot
		float contrast = -1.0f;
		float pivotScale = -1.0f;  // scene-avg scale into the pivot (1 = libplacebo)
		// Display white in NITS. Named for what it is because the obvious
		// alternative — 10000/this — is LuminanceScale, and swapping the two
		// silently scaled the whole curve by dispNits/(10000/dispNits).
		float dispNits = 0.0f;
		float blackNits = 0.0f;    // display black, nits
	};
	ToneLutKey m_ToneLutKey;
	float m_MLToneMaxSmooth = -1.0f;        // IIR state, PQ
	float m_MLToneAvgSmooth = -1.0f;
	bool  m_bToneLutReady = false;
	// How many times the curve has actually been regenerated. Reported in the ML
	// stats line: "the mapper is selected" and "the mapper is producing a curve"
	// are different claims, and the rebuild counter is what separates them.
	unsigned long long m_nToneLutBuilds = 0;
	unsigned long long m_nToneLutFrame = 0;   // rate-limit tick, see UpdateToneLut()

	// HDR tonemapping
	struct HDRParamsConstantBuffer_t {
		float MasteringMinLuminanceNits;
		float MasteringMaxLuminanceNits;
		float maxCLL;
		float maxFALL;
		float displayMaxNits;
		UINT selection; // 1 = ACES, 2 = Reinhard, 3 = Habel, 4 = Möbius, 5 = BT2390, 6 = ST 2094-10
		// Destination BLACK, nits. Consumes one of the two former padding floats,
		// so the cbuffer size is unchanged and the .cso layout still matches.
		// 0.0 = the mapping assumes an ideal black (previous behaviour).
		float displayMinNits;
		float padding[1];
	};
	struct DoViDynamicConstantsBuffer_t {
		float trim_chroma_weight;
		float trim_saturation_gain;
		float trim_slope;
		float trim_offset;
		float trim_power;
		UINT enabled;
		float padding[2];
	};
	HDRParamsConstantBuffer_t m_lastHDRParamsConstantBuffer = {};
	DoViDynamicConstantsBuffer_t m_lastDoViDynamicConstantsBuffer = {};
	CComPtr<ID3D11Buffer> m_pHDR10ToneMappingConstants;
	CComPtr<ID3D11Buffer> m_pDoViDynamicConstants;
	CComPtr<ID3D11PixelShader> m_pPSHDR10ToneMapping;

	// Zion ML grade (shared cbuffer layout for ps_ml_*.hlsl)
	struct MLParams_t {
		float MLGamma;            // [0.5, 1.5], 1.0 = neutral
		float MLShadowToe;        // [0.0, 0.4]
		float MLShadowKnee;       // 0.25
		float MLShadowStrength;   // DoG detail multiplier (0=off, from strength tier)
		float MLHighlightRolloff; // [-0.3, 0.4]
		float MLHighlightKnee;    // adaptive on gamma
		float MLGuard;            // highlight guard, 0.85 default
		float MLHunt;             // hunt compensation
		float MLL1Max;            // scene peak in PQ
		float MLHiDesat;          // highlight desaturation
		float IsPQ;               // 1 = PQ input, 0 = gamma-2.2 (HDR->SDR)
		float Padding;
		// Phase 1b — chroma vector tuning (Spectrum Shift)
		float MLChromaNeutral;     // chroma gain at/below the knee (1.0 == off)
		float MLChromaFire;        // chroma gain above the knee
		float MLChromaKnee;        // luma knee where the boost transitions
		float MLChromaSkinProtect; // 0..1 how strongly P(skin) pulls the boost to 1.0
		float MLSkinLUTCR0;        // skin LUT grid bounds
		float MLSkinLUTCR1;
		float MLSkinLUTCB0;
		float MLSkinLUTCB1;
		float MLChromaGate;        // 1.0 = chroma pass active
		float MLHuntGate;          // 1.0 = hunt active
		// NOT free, despite the name: these six carry the shadow/contrast/sky debug
		// flags and the zone parameters that ps_ml_shadow reads. A new field goes at
		// the END of the struct instead.
		float _reserved[6];
		// P0 — black bars repaint
		float uBarTop;
		float uBarBottom;
		float uBarV0;
		float uBarSpan;
		float uBarFeather;
		float uBarBlack;
		float uBarHighlight;
		float _padBar;             // align to 16-byte boundary (D3D11 cbuffer requirement)
		// Contrast recovery (dual-band detail enhancement)
		float MCStrength;          // contrast band gain (0 = off)
		float MCZoneLo;            // zone floor where contrast fades in
		float MCSkinProtect;       // skin protection for contrast band
		float MCRatioCap;          // ratio cap for contrast band
		// Face detection results
		float FaceProtect;         // protection strength (0 = off, 1 = full)
		float FaceFeather;         // feather width in UV space
		float FaceExpand;          // box expansion factor (1.5 = 50% larger)
		float FaceDebugVis;        // 1.0 = draw red debug rectangles
		int   NumFaces;            // 0-4
		float _padFace[3];         // align FaceBox to 16-byte boundary
		float FaceBox[16];         // 4 x (x, y, w, h) in UV [0,1]
		float FaceTrackId[4];      // ByteTrack persistent ID per face slot
		// Sky tone leg (stage 3) — appended tail, offsets of all prior fields unchanged
		float MLSkyStrength;       // 0..1 blend of the sky-relaxed curve leg
		float MLSkyGuard;          // higher guard used inside sky (gentler crush)
		float MLSkyLuma;           // sky-region mean luma (anchor, informational)
		float MLSkyUVOffX;         // mask-UV remap: content sits at uvOff..(uvOff+uvSc)
		float MLSkyUVOffY;         // within the window the shader samples
		float MLSkyUVScX;
		float MLSkyUVScY;
		float _padSky;             // keep sizeof multiple of 16 (D3D11 cbuffer rule)
		// Person skin protection (stage 4) — appended tail (offsets above unchanged).
		// Effective skin weight: LUT weight gated to people. Strength 0 = legacy.
		float MLSkinPersonStrength; // 0..1 gate; 0 = bit-identical legacy LUT path
		float MLSkinPersonDebugVis; // 0/1 magenta person-mask overlay
		float _padPerson0;          // keep the block 16-byte aligned
		float _padPerson1;
		// Skin tone-preservation (stage 5): source-anchored I remap on skin pixels.
		float MLSkinAnchor;   // skin-set mean source luma (IIR, normalized gamma-2.2)
		float MLSkinPreserve; // 0..1 keep-scale of the source's internal skin structure
		float _padSkin0;
		float _padSkin1;
		// Gamma top-up — the user's signed offset on the model's gamma, passed
		// SEPARATELY rather than folded into MLGamma on the CPU. The gamma shader
		// has to be able to gate it by the trained skin LUT, and it cannot do that
		// to a term it cannot see. Appended tail: every offset above is unchanged,
		// and only ps_ml_gamma.hlsl declares this far.
		float MLGammaTopUp;
		// Shadow PEDESTAL: a true offset in the toe, independent of x. Takes a
		// padding slot rather than growing the struct — the layout is shared by every
		// ps_ml_*.hlsl and its size is locked to a 16-byte boundary. Only ps_ml_gamma
		// declares this far, so no other shader's offsets move. 0 = off, and off is
		// byte-identical to the previous picture.
		float MLShadowPedestal;
		// Gamut capacity target, consumed by ps_ml_chroma — the LAST stage that can
		// change chroma, so the constraint has to be applied there rather than in the
		// correction shader, where the chroma boost undoes it.
		float MLGamutCap;
		// 1 when the output gamut is BT.709, i.e. when the capacity constraint has a
		// triangle to constrain to. The chroma pass gates on this; without it the
		// mapping ran on BT.2020 output too and washed the frame out there as well.
		float MLGamutMap709;
		// Shadow TOE SLOPE: a power below the shadow knee, 1.0 = identity. The
		// actuator that reveals shadow detail; the additive pedestal only greys it.
		// Appended with padding to keep the cbuffer a multiple of 16 bytes.
		float MLShadowSlope;
		float _padS0;
		float _padS1;
		float _padS2;
	};
	// 368 bytes = 92 floats = 23 float4 groups. Grew 352 -> 368 when MLShadowSlope and
	// its three pads were appended. Every ps_ml_* mirror must stay a PREFIX of this
	// layout: ending earlier is fine, ending later is not.
	static_assert(sizeof(MLParams_t) == 368, "MLParams_t cbuffer size drift");
	MLParams_t m_lastMLParams = {};
	CComPtr<ID3D11Buffer> m_pMLParams;
	CComPtr<ID3D11PixelShader> m_pPSMLGamma;
	CComPtr<ID3D11PixelShader> m_pPSMLShadow;
	CComPtr<ID3D11PixelShader> m_pPSMLHighlight;
	CComPtr<ID3D11PixelShader> m_pPSMLChroma;
	CComPtr<ID3D11PixelShader> m_pPSMLBars;
	// TASTE stage -- the user's dials, applied AFTER every automatic stage so the
	// grade cannot silently undo them. Created with the other post-scale shaders but
	// drawn unconditionally: a dial that only works while the ML grade happens to be
	// enabled is the "row does nothing" bug with extra steps.
	CComPtr<ID3D11PixelShader> m_pPSTaste;
	CComPtr<ID3D11Buffer>      m_pTasteParams;   // 8 floats: lift, punch, trimGain, active, dbg, pad x3

	// P0 black-bars temporal state
	bool m_bMLBarsEnabled = true;      // repaint bars to display black (registry: MLBars)
	bool m_bMLBarsHighlight = false;   // red debug fill (registry: MLBarsHighlight)
	MLBarBounds m_MLBarDetected = {};
	uint16_t m_MLCropTop = 0;
	uint16_t m_MLCropBot = ML_DOWNSAMPLE_H - 1;
	uint32_t m_MLCropAge = 0;
	float m_fMLBarTop = 0.0f;
	float m_fMLBarBot = 1.0f;

	// Zion ML feature extraction (Phase 1: AUTO gamma)
	CComPtr<ID3D11Texture2D> m_MLDownsample;   // 256x144 R16_UNORM luma cache
	CComPtr<ID3D11Texture2D> m_MLStaging;      // CPU-readable copy
	CComPtr<ID3D11Texture2D> m_MLStagingRing[3];   // 2.141.5: with RIFE, read-backs two frames old (never waiting)
	unsigned m_MLRingW = 0, m_MLRingN = 0;
	// 2.250.14: the measurement the ML grade has is this many frames old (2: read before this frame is drawn, of the one before;
	// 4 with the RIFE read-back ring). Each frame waits that long in m_mlq before the grade, so it is graded with its OWN numbers.
	UINT m_mlFeatLag = 2;
	Tex2D_t  m_mlq[5];   // 2.250.14: the frames waiting for their own measurement (up to 4 + the new one)
	UINT     m_mlqRing = 0, m_mlqN = 0, m_mlqPos = 0, m_mlqOut = 0, m_mlqUsed = 0;   // slots in use, kept, next write, last shown slot, frames held this frame
	REFERENCE_TIME m_mlqLastT = INVALID_TIME;   // the newest kept frame's time (a jump = seek or skip: started again)
	CComPtr<ID3D11PixelShader> m_pPSMLDownsample;

	// DELIVERED-frame instrument (debug-gated, see BuildRenderedLumaStats). The
	// models measure the SOURCE and act on the render without ever seeing it; these
	// two caches hold what the tone curve produced and what the grade produced,
	// downsampled at draw time and reduced at scene rate into [DELIVERED] lines.
	CComPtr<ID3D11Texture2D> m_MLDeliveredCurveOut;  // post-correction, pre-grade
	CComPtr<ID3D11Texture2D> m_MLDeliveredPostGrade; // post-grade, pre-cal/dither
	MLRenderedLumaStats m_DeliveredCurveOut;
	MLRenderedLumaStats m_DeliveredPostGrade;
	bool m_bDeliveredA = false;   // cache A holds this frame's correction output
	bool m_bDeliveredB = false;   // cache B holds this frame's post-grade frame
	// The instrument's OWN throttle — deliberately not the peak anchor's cut/lock
	// state. See ReadDeliveredStats' call site in Render().
	uint64_t m_uDeliveredLastFrame = 0;
	// A taste dial moved: measure the delivered frame on the NEXT frame rather than
	// waiting for the scene-rate throttle, and stamp the line with the dial values.
	// Without this, "did punch change the pixels" needs a human eyeball to answer --
	// the throttle can run 30 frames between lines and the values never appear on
	// the same line as the measurement, so the two cannot be correlated at all.
	bool m_bTasteProbePending = false;
	// The taste values the MEASURED frame was actually drawn with, stamped at
	// downsample time. Printing the live members instead is wrong by one push: the
	// caches hold a frame rendered before the settings push that armed the read, so
	// a sweep logs each dial value against the previous one's picture. Measured, that
	// showed up as pu=+1 and pu=-1 producing byte-identical statistics -- impossible
	// for two different operators, and the tell that the attribution was lagged.
	int m_DeliveredTrim   = 0;
	int m_DeliveredShadow = 0;
	int m_DeliveredPunch  = 0;
	static constexpr const wchar_t* kLookStamp = L"v8-residual-amplitude";
	// Content RECT in the DELIVERED (window-sized) caches — pillarbox columns from
	// m_videoRect plus the film's own letterbox rows mapped through it. Logged with
	// every line so the crop is auditable rather than assumed.
	int m_DeliveredTopRow = 0;
	int m_DeliveredBotRow = ML_DOWNSAMPLE_H - 1;
	int m_DeliveredLeftCol = 0;
	int m_DeliveredRightCol = ML_DOWNSAMPLE_W - 1;

	// Zion ML debug (registry: MLDebugLog / MLDebugPassthrough)
	bool m_bMLDebug = false;
	int   m_mlSessionId = 0;      // playback session counter (media-type changes) for log triage
	bool m_bMLDebugCopy = false; // bind ps_simple to the grade steps (bisect test)
	bool m_bMLPostWarpMC = false; // draw the MC step after the custom post-scale chain (NLS on)
	bool m_bMLShadowDebugVis = false;
	bool m_bMLContrastDebugVis = false;
	float m_fMLShadowZoneCeil = 0.20f;
	float m_fMLShadowSkinProtect = 0.65f;
	float m_fMLShadowRatioCap = 1.40f;
	float m_fMLShadowDehaze = 0.0f;   // 0..1 scale-down of the model's shadow-toe lift (haze control)
	float m_MLShadowDehazeApplied = 0.0f; // what was actually applied (telemetry)
	float m_fMLHighlightRolloffCtrl = 0.0f; // signed offset on the model's rolloff in Auto (rim soften)
	float m_MLRolloffCtrlApplied = 0.0f;   // what was actually applied (telemetry)
	float m_fMLGammaTopUp = 0.0f;          // signed offset ADDED to the model's gamma in Auto (midtone lift)
	// RELATIVE mid-tone target: the encoded (0..1) value the grade should leave the
	// scene's average at, regardless of what the tone curve did on the way here.
	// 0 = disabled, which leaves the manual top-up exactly as it always was.
	float m_fMLTargetMid = 0.0f;
	float m_MLAutoTopUp = 0.0f;      // what the target computed, for the readout
	float m_fCurvePeakNits = 0.0f;   // the peak the curve actually divides by
	// Shadow pedestal: a true OFFSET in the toe, independent of the pixel's value.
	// The toe (m_fMLShadow / MLShadowToe) is a gain — lift proportional to x — so it
	// cannot raise a crushed shadow at all (measured: crushFrac unchanged across the
	// whole grade). This is the term that can. 0 = off.
	float m_fMLShadowPedestal = 0.0f;
	bool  m_bMLContrastEnabled = true;
	float m_fMLContrast = 0.15f; // micro-contrast clarity strength (exponent) — overwritten by config
	float m_fMLContrastZoneLo = 0.15f;
	float m_fMLContrastSkinProtect = 0.65f;
	float m_fMLContrastRatioCap = 1.40f;
	// Face detection (YuNet via ONNX Runtime)
	std::unique_ptr<CFaceDetect> m_pFaceDetect;
	CComPtr<ID3D11Texture2D>     m_FaceDownsample;   // 480x288 BGRA8
	CComPtr<ID3D11Texture2D>     m_FaceStaging;      // CPU-readable copy
	CComPtr<ID3D11PixelShader>   m_pPSFaceDown;      // color downsample shader
	CComPtr<ID3D11Buffer>        m_pFaceDownParams;  // tiny cbuffer: IsPQ flag for PQ→SDR
	bool  m_bFaceProtectEnabled = true;
	float m_fFaceProtect = 0.8f;
	float m_fFaceFeather = 0.12f;
	float m_fFaceExpand = 2.0f;
	bool  m_bFaceDebugVis = false;
	// Sky semantic segmentation (yolo26n-sem via ONNX Runtime + DirectML)
	std::unique_ptr<CSkySeg>          m_pSkySeg;
	std::unique_ptr<CPersonSeg>       m_pPersonSeg;
	CComPtr<ID3D11Texture2D>          m_SkyMask;      // 640x360 R8G8_UNORM (R=sky, G=person)
	CComPtr<ID3D11ShaderResourceView> m_SkyMaskSRV;
	CComPtr<ID3D11SamplerState>       m_pSamplerSky;  // bilinear + clamp
	CComPtr<ID3D11Texture2D>          m_SkinGate;     // 320x180 R8_UNORM Poisson-relaxed person×skin gate (t4)
	CComPtr<ID3D11ShaderResourceView> m_SkinGateSRV;
	CComPtr<ID3D11SamplerState>       m_pSamplerGate; // bilinear + clamp
	CComPtr<ID3D11Texture2D>          m_SegDownsample; // 640x360 BGRA8 SDR-ized seg preview
	CComPtr<ID3D11Texture2D>          m_SegStaging;    // CPU-readable copy
	CComPtr<ID3D11Texture2D>          m_MaskProbe;     // CPU staging twin of m_SkyMask (diag readback)
	CComPtr<ID3D11Texture2D>          m_MetDown;       // 640x360 BGRA graded-output grab (skin metric)
	CComPtr<ID3D11Texture2D>          m_MetStaging;
	HRESULT CreateSkyMaskTexture();
	HRESULT CreateSkySegTextures();
	void    CreateSkinGateTexture();
	void    LogMaskProbe();
	void    LogSkinMetric(ID3D11Texture2D* pRT, const CRect& rect);
	void    UpdateSkinAnchor(const uint8_t* bgra, UINT stride);
	void    UpdateSkinGate(const uint8_t* bgra, UINT stride);   // Poisson-relaxed person×skin gate (t4)
	float   m_SkyFrac = 0.0f;      // last decode: fraction of valid pixels == sky
	float   m_PersonFrac = 0.0f;   // last decode: fraction of valid pixels == person/rider
	std::vector<uint8_t> m_LastSkyMap;     // CPU cache of last sky map (640x360) — R channel persists between refreshes
	std::vector<uint8_t> m_LastPersonMap;  // CPU cache of last person map (640x360) — refreshed every frame
	std::vector<uint8_t> m_PersonMaskSm;   // temporally smoothed twin (flicker-stable gate)
	float   m_SkyLuma = 0.0f;      // last decode: mean gamma-2.2 luma of sky pixels
	uint64_t m_nSkyFrame = 0;      // render-frame counter for cadence (incremented per frame)
	uint64_t m_nSkyLastFrame = 0;  // last frame a mask refresh was uploaded
	uint64_t m_nPersonLastFrame = 0; // last frame the person inference + gate ran (every 2)
	bool    m_bSkyEnabled = false; // sky segmentation + tone leg — default OFF
	bool    m_bSkyDebugVis = false; // cyan overlay of the sky mask (validation)
	float   m_fMLSkyStrength = 0.6f; // sky tone-leg blend amount [0, 1]
	// Person skin protection (stage 4) — class 11|12 of the same seg inference
	bool    m_bPersonEnabled = true;   // gate person skin protection (not the inference)
	float   m_fPersonStrength = 1.0f;  // LUT-only-inside-people gate [0,1]
	bool    m_bPersonDebugVis = false; // magenta person-mask overlay (validation)
	float   m_fMLSkinPreserve = 0.0f;  // stage-5 skin tone keep-scale (default OFF)
	double  m_skinAnchorSmooth = 0.0f; // IIR skin-set mean source luma (gamma-2.2)
	bool    m_skinAnchorValid = false;
	float   m_maskTrust = 1.0f;     // scene-confidence scalar (0..1): falls fast on mask
	                                // mismatch (cut/pan), recovers slowly on stability —
	                                // MLSkinPreserve *= env so the tone blend fades in with
	                                // a smooth curve after a scene change (Bay montage safe).
	float   m_maskEnv = 1.0f;       // = smoothstep(0.25, 0.80, m_maskTrust), applied to preserve
	int     m_framesSinceGood = 0;  // consecutive mismatch frames (whip-pan vs cut disambig)
	std::vector<uint8_t> m_LastInstMap; // per-pixel person-instance label (0=bg, else 1..8)
	float   m_instSkinSm[9] = {0};  // per-instance IIR of skin fraction σ_j (label-indexed)
	float   m_instAmp[9] = {0};     // per-instance amplitude = smoothstep(0.03,0.12,σ) skin gate
	bool    m_instSmInit = false;   // first-frame / cut force-reset of m_instSkinSm
	// ByteTrack multi-object tracker (Kalman + Hungarian)
	std::unique_ptr<BYTETracker> m_pByteTracker;
	static constexpr int FACE_DETECT_W = 480;
	static constexpr int FACE_DETECT_H = 288;
	CFaceDetect::FaceBox m_syncFaces[4] = {};
	int m_nSyncFaces = 0;
	static constexpr int SCENE_CUT_FEATS[] = {0, 1, 3, 5, 7}; // maxscl, avg, p25, p75, p99
	static constexpr int SCENE_CUT_N = 5;
	static constexpr float SCENE_CUT_THRESH = 0.12f;
	float m_fPrevSceneFeat[SCENE_CUT_N] = {-1, -1, -1, -1, -1};
	FILE* m_pMLDebugFile = nullptr;
	uint64_t m_MLDebugFrame = 0;
	uint64_t m_MLDebugStepCount = 0;
	uint16_t m_MLDebugLastMin = 0, m_MLDebugLastMax = 0;
	float m_MLDebugLastAvg = 0.0f, m_MLDebugLastClipF = 0.0f, m_MLDebugLastEdgeF = 0.0f;
	// Phase 1b feature-state placeholders (wired to Settings_t in task 5)
	bool  m_bMLToneCurveEnabled = true;
	bool  m_bMLGammaEnabled = true;
	bool  m_bMLShadowEnabled = true;
	bool  m_bMLHighlightEnabled = true;
	bool  m_bMLHuntEnabled = true;
	float m_fMLHunt = 0.80f;
	bool  m_bMLChromaEnabled = true;
	bool  m_bMLChromaNeutralEnabled = true;
	float m_fMLChromaNeutral = 1.20f;
	bool  m_bMLChromaFireEnabled = true;
	float m_fMLChromaFire = 1.35f;
	bool  m_bMLChromaKneeEnabled = true;
	float m_fMLChromaKnee = 0.55f;
	bool  m_bMLChromaSkinEnabled = true;
	float m_fMLChromaSkinProtect = 0.95f;
	// Post-curve highlight desaturation, fed to MLParams_t::MLHiDesat and read by
	// ps_ml_chroma. 0 = the pass behaves exactly as it did before this existed.
	// The slot itself is old — it used to receive a hardcoded 0.25 that no shader
	// read; the value was in the buffer, the behaviour was not.
	float m_fMLHiDesat = 0.0f;
	float m_fSkinLUTCR0 = -0.2009f, m_fSkinLUTCR1 = 0.3295f;
	float m_fSkinLUTCB0 = -0.2494f, m_fSkinLUTCB1 = 0.1967f;
	CComPtr<ID3D11Texture2D> m_SkinLUT;
	CComPtr<ID3D11ShaderResourceView> m_SkinLUTSRV;
	std::vector<unsigned char> m_SkinLutCpu; // 96x96 raster cache (skin-metric CPU sampling)
	int  m_SkinLutN = 0;
	CComPtr<ID3D11SamplerState> m_pSamplerSkin;
	HRESULT LoadSkinLUT();

	int m_MLDebugWinW = 0, m_MLDebugWinH = 0;
	int m_MLDebugFeatReady = 0;
	bool m_bMLGammaPredictOk = false;   // last auto-frame gamma Predict() result
	float m_MLGammaRawPred = 1.0f;      // raw model output before range clamping
	int m_MLDebugStale = 0, m_MLDebugConvertSeen = 0, m_MLDebugTexConv = 0;
	float m_MLDebugFeat0 = 0.0f, m_MLDebugFeat1 = 0.0f;
	float m_MLDebugPred = 0.0f;
	bool m_bMLActive = false;
	bool m_bMLFeaturesReady = false;
	bool m_bMLTransition = false;   // 2.137.0: one frame after an ML on/off change: the ML steps copy
	bool m_bMLFeaturesStale = false;
	bool m_bMLConvertSeen = false; // a previous frame's convert output exists
	bool m_bMLModelLoadTried = false;
	bool m_bMLResourcesReady = false;   // full ML compute set preloaded (no runtime load/unload)
	bool m_bMLGammaModelLoaded = false;
	bool m_bMLShadowModelLoaded = false;
	bool m_bMLHighlightModelLoaded = false;
	float m_MLFeatures[ML_FEATURE_DIM] = {};
	CMLModel m_MLGammaModel;
	CMLModel m_MLShadowModel;
	CMLModel m_MLHighlightModel;
	// ClipGuard 2.256.0: the Gen 2 tone models (MlGen2.h), used in place of the three above while the player's
	// "Tone models" row says Gen 2 (ViewShared.mlGen 1) and all twelve files loaded. And the once-a-second line in laser.log: for the three
	// numbers that go to the picture, the lowest, the highest and the biggest change from one frame to the next in that second.
	CMLGen2 m_mlGen2;
	bool m_mlGen2Told = false;
	ULONGLONG m_mlStatAt = 0;
	int m_mlStatN = 0, m_mlStatCuts = 0, m_mlStatGen = 0;
	float m_mlStatMin[3] = {}, m_mlStatMax[3] = {}, m_mlStatStep[3] = {}, m_mlStatPrev[3] = {};
	bool m_mlStatHasPrev = false;
	float m_MLIIRGamma = 1.0f;
	float m_MLPrevL1Max = -1.0f;
	float m_MLRawTexture = 0.0f;    // BuildMLFeatures out-param (high-freq edge fraction)
	float m_MLTextureSmooth = 0.0f; // IIR-filtered texture energy feeding the MC gate

	// Per-scene source peak for the Hable curve, in nits.
	//
	// Measured from m_MLFeatures[0] — the per-scene PQ peak of the PRE-tone-map
	// signal — then IIR-smoothed so the curve does not re-normalise every shot,
	// and snapped on a scene cut so it does not ramp across one. Negative means
	// "no reading yet"; the shader falls back to the static maxCLL until then.
	// The p99.995 peak from the last extraction, in PQ. This rather than
	// m_MLFeatures[0] is what the Hable per-scene normalisation uses: features[0]
	// is a MAX and a max is set by one bright speck, which makes the whole picture
	// shimmer. See BuildMLFeatures.
	float m_MLPeakPq995 = -1.0f;
	float m_MLActiveFrac = 1.0f;   // non-black CELL fraction (libplacebo's bias term); was a pixel fraction, which pinned the scene-change hysteresis at 0
	// libplacebo's peak-detect state (sh_color_map_obj.peak): the IIR- and
	// hysteresis-filtered average and peak, in PQ. These persist across frames —
	// the filter IS the state, and clearing them restarts the detection.
	float m_PeakAvgPq = 0.0f;
	float m_PeakMaxPq = 0.0f;
	// Mean luminance in NITS over the content rows, per frame and then filtered with
	// the same snap/settle/lock cadence as the peak. The exposure solver runs on this;
	// the PQ-coded average (m_PeakAvgPq) decodes to a fraction of a nit and cannot be
	// used for exposure at all.
	float m_MLMeanNitsRaw = 0.0f;
	float m_MeanNitsSmooth = -1.0f;
	// Running max of the smoothed scene mean over the title: the exposure is solved
	// from the brightest scene, which is how the per-title hand value was always
	// chosen. Reset with the anchor on a new title.
	float m_MeanNitsMax = 0.0f;
	// Scene-lock state (snap/settle/lock with asymmetric drift — see the block at
	// UpdatePeak). The anchor is locked within a scene so the Hable normaliser
	// cannot pump; it only drifts downward (slow brighten) once locked.
	bool m_SceneLocked = false;
	int  m_SceneFrames = 0;
	// The cut decision, published for the consumers that run EARLIER in the frame
	// than the anchor block (SetMLParams is called before the features are
	// extracted, so it reads the previous frame's decision — which is the frame the
	// controller's features came from too, so the two agree). Every temporal filter
	// in the exposure path smooths for a reason — grain, drifting snow, a lamp
	// swinging through frame — and a hard cut is none of those. Anything that
	// smooths must snap on this instead.
	bool m_bSceneCut = false;
	// ---- SCENE EXPOSURE MEMORY -----------------------------------------
	// Exposure is a property of a SCENE, and a scene is an ensemble of shots. A
	// matched reverse angle replaces the frame and moves every statistic without
	// changing the light — so adapting per cut strobes at the cutting rate. The
	// envelope is a VETO on adaptation, never a filter on the applied value: an
	// accepted change still snaps in one frame, so the memory costs no latency.
	//
	// Band is deliberately wide (one stop either side of the ensemble median). The
	// user's own clip measures shot means of 2.4 / 6.5 / 9.8 / 17.6 / 28.5 / 32.9 /
	// 43.0 / 120.1 nits across consecutive cuts — that is not matched coverage, it
	// is a montage spanning real lighting changes, and it MUST keep adapting. A veto
	// tuned tighter than that would suppress genuine changes and read as the picture
	// refusing to adapt, which is the failure being fixed, not a fix for it.
	enum { kShotHist = 8 };
	float m_ShotMeanNits[kShotHist] = {};   // converged demand of recent shots
	int   m_ShotHistIdx = 0;
	int   m_ShotHistN   = 0;
	float m_fSceneMeanRef = 0.0f;           // the exposure reference in force
	// A cut arriving before the previous shot reached its lock means that shot was
	// never measured to convergence. Rapid cutting is itself evidence of matched
	// coverage, so such shots are folded into one scene and represented by the
	// MEDIAN of the cluster — never by whichever angle happens to be on screen.
	float m_ClusterMean[kShotHist] = {};
	int   m_nCluster = 0;
	// Scene-locked band statistics — the band controller's inputs. They move exactly
	// when the anchor is allowed to move and not at all while it is locked, so a
	// locked shot cannot pump: there is no moving input left to chase. Until this
	// existed the controller solved on RAW per-frame percentiles while the anchor was
	// frozen — the one free-running statistic in the grade, and therefore the pump.
	float m_BandPq[3] = { -1.0f, -1.0f, -1.0f };   // p25, p50, p99
	float m_BandPeakPq = -1.0f;                     // p99.5
	bool  m_bSceneSame = false;                     // last cut held (logged verdict)

	// ---- DYNAMIC & AUTO CURVE (TONE_CURVE_DYNAMIC_AUTO) ----------------------
	// One monotone transfer function, SOLVED from the source distribution against
	// stated house targets, replacing the fourteen-scalar chain that currently
	// implements one implicitly. Validated offline in _gt7probe/curve_solve.cpp and
	// curve_render.cpp on real decoded frames before any of it reached here.
	//
	//     code(nits) = 1 - exp( -k * (nits/x0)^g )
	//
	// Monotone, C-infinity smooth, and asymptotic to 1.0 — it cannot clip, which is
	// why there is no clip control and no clip constraint. Three parameters, and all
	// three are determined: g by the scene's own dynamic range, k by the mean target,
	// x0 anchored at the highlight.
	//
	// The inputs are the content-row quantile table and the scene-locked statistics —
	// the SAME quantities the exposure memory already stabilises. That is the point:
	// the temporal problem was solved once, for the mean and the peak, and the curve
	// inherits it instead of needing its own guard. It is re-solved at scene lock,
	// not per frame, so a flare cannot walk the whole image.
	float m_MLQuantiles[ML_QUANT_N] = {};   // source PQ at 33 evenly spaced quantiles
	// ...and the LATCHED copy the curve is solved from. The solve integrates the mean
	// target over this table; feeding it the live table made g chase the frame's own
	// distribution to hold a target that was locked, which is a contrast pump wearing
	// a stable brightness as a disguise. Measured on a 60 s window at 2 fps: delMean
	// flat at 0.353 while g wandered 1.08..1.88 inside one shot.
	float m_MLQuantilesLocked[ML_QUANT_N] = {};
	float m_fDynG  = 0.0f;                  // shape, solved from the mean target
	float m_fDynK  = 0.0f;                  // placement, closed form from the highlight
	float m_fDynP  = 1.0f;                  // toe exponent, solved from the shadow anchor
	float m_fDynX0 = 0.0f;                  // highlight anchor, nits
	bool  m_bDynValid = false;              // a solve has completed with sane inputs

	// HOUSE TARGETS. Constants, deliberately not dials: the whole premise is that the
	// user states a LOOK once and the machine derives the curve. Each carries the
	// measurement that fixed it. They live here, next to the solver, so that what the
	// curve aims at is as visible as how it is solved.
	static constexpr float kDynMeanAtRef  = 0.30f;  // delivered mean code at a 20-nit source
	static constexpr float kDynRefNits    = 20.0f;
	static constexpr float kDynDamp       = 0.16f;  // mean target's response to scene level
	static constexpr float kDynHighTarget   = 0.90f;  // where the scene peak lands
	static constexpr float kDynShadowTarget = 0.118f; // where source p25 lands. Measured,
	                                                  // not chosen: GT7 Adapt's accepted
	                                                  // render of the same frame puts its
	                                                  // p25 at 30/255 = 0.118, and that
	                                                  // shadow mass is what "punch" is.

	// A black point was designed here on 2026-10-06 and deleted before shipping, and
	// the arithmetic that killed it is worth keeping visible. The claim was that the
	// curve spends its code range on visually-black nits and that lifting black would
	// restore mid-tone slope. Checked against a real scene (mean 1.9 nits, peak 684):
	// a black point at 0.25 of the mean moves the mean's elasticity from 0.066 to
	// 0.062 — nothing. The "18% of the normalised range" figure that justified it was
	// computed in LOG space while the curve's input is LINEAR nits, so it was a
	// quarter of one nit against a 360:1 span. The flatness is real, but it is the
	// mean TARGET sitting too high (0.206 vs GT7's measured 0.133 on the same frame),
	// not the family lacking a toe. Do not re-add a black point without measuring.
	// Spike test (2026-09-22): a cut is a DISCONTINUITY — the frame's delta
	// dominates its recent 4-frame baseline, so occlusion and camera reframes
	// (a ramp) cannot trip it, however far p99.5 wanders. (The slow re-anchor
	// "glide" that used to live here was deleted: it re-anchored on sustained
	// content — a character standing in frame for a second — and became the very
	// dimming/brightening it was meant to prevent. The anchor is now a constant
	// until the next cut, nothing else moves it.)
	float m_DeltaHistory[4] = {};
	int   m_DeltaIdx        = 0;
	// Zonal coherence (2026-09-22). A cut is SPATIALLY GLOBAL: it replaces the
	// frame, so most of the 5x5 zones' maxes (m_MLFeatures[52..76]) move. An
	// occlusion or reframe is local — only the zones it touches move. A cut must
	// ALSO clear the zone-majority test, not just the global peak spike.
	float m_PrevZoneMax[25] = {};
	bool  m_ZoneSeen        = false;
	float m_ZoneChangeFrac  = 0.0f;   // fraction of zones moved this frame (CSV)
	float m_HableScenePeakNits = -1.0f;
	// Running MAX of the measured scene peak within the current scene: fast attack, slow
	// release, reset only on an accepted cut. The anchor above is scene-STABLE, which is
	// what an exposure mean wants and what a highlight ceiling must not be — a scene that
	// opens dark (fade from black) has no peak to measure yet, and locking the normaliser
	// there under-estimates it for the whole scene, which is the destructive direction.
	float m_fScenePeakMaxNits = 0.0f;
	// The scene peak as the curve sees it: provisional at an accepted cut, frozen at
	// the lock, untouched until the next accepted cut. The running max above is a fast
	// quantity and must not reach a solved curve directly.
	float m_fScenePeakLockNits = 0.0f;
	// Debounce for the true-max ceiling guard: a candidate peak must be seen on three
	// consecutive frames before it raises the ceiling, so a grain spike cannot pin the
	// normaliser high while a real flare (which repeats) can.
	float m_fPeakMaxCand  = 0.0f;
	int   m_uPeakMaxStreak = 0;
	// Release is DISCRETE, not per-frame: one step every ~24 extractions. A normaliser
	// that slides every frame is visible as shimmer no matter how slow the slide is; one
	// that holds for a second and then steps is not.
	int   m_uPeakDecayTick = 0;
	float m_HablePrevPeakPq = -1.0f;        // previous raw PQ peak, for the cut test
	// Soft-plus pre-compressor: display-relative; knee <= 0 disables.
	float m_fSoftKnee      = 0.60f;
	float m_fSoftKneeRatio = 2.48f;
	float m_fSoftKneeWidth = 0.42f;
	float m_fHdrRefWhiteNits = 203.0f;   // the Hable curve's 1.0 in nits; 0 = sdrNits
	float m_fHdrHighlightNeutral = 0.9f; // highlight neutral roll, 0..1 (0 = off)
	// STAGE 1 (delivery only): configured chroma compensation exponent. Stored +
	// reported as clE= in the pipeline dump; NOT applied in any shader yet.
	float m_fHdrChromaExp = 1.35f;
	// GT7 operator (TONE_CURVE_GT7). Defaults are Polyphony's own; see
	// Shaders/convert/gt7_tonemap.hlsl for what each one does to the picture.
	float m_fHdrGt7Blend     = 0.6f;
	float m_fHdrGt7FadeStart = 0.98f;
	float m_fHdrGt7FadeEnd   = 1.16f;
	// GT7 Adapt (TONE_CURVE_GT7_ADAPT): weight of the measured scene peak in the
	// peak this curve maps FROM. 0 = plain GT7. cbuffer[24].
	float m_fHdrGt7Adapt     = 0.25f;
	// The weight actually sent to the shader, and actually used by the CPU mirror.
	// Equals the dial when the signal states its own content peak; forced to 1.0 when
	// it does not, because a metadata-less `cll` is the Title peak fallback and a
	// fallback deserves no vote against a measurement. cbuffer[24].
	float m_fGt7AdaptEff     = 0.25f;
	// GT7_ALPHA: how far the shoulder reaches before it lands on the ceiling
	// (1.47x at 0.25, 1.87x at 0.10). This is what limits how much exposure
	// fHdrRefWhiteNits can buy before the highlights clamp. cbuffer[25].
	float m_fHdrGt7Alpha     = 0.25f;
	// GT7 debug view: 0 off, 1 chromaScale, 2 fade ratio, 3 knee crossing,
	// 4 ceiling crossing. Renders that quantity as greyscale instead of the picture.
	float m_fHdrGt7Dbg       = 0.0f;
	int   m_iExposureTrim        = 0;      // thirds of a stop, -5..+5; input gain 2^(t/3)
	int   m_iShadowLift          = 0;      // -5..5, toe lift in code space
	int   m_iPunch               = 0;      // -5..5, S-curve blend in code space
	// Joint band controller (see Settings_t::bMLController). Solved values, smoothed.
	// S = shadow toe slope (1 = off), G = gamma, R = highlight rolloff.
	bool  m_bMLController = false;
	float m_ctlS = 1.0f, m_ctlG = 1.0f, m_ctlR = 0.0f;
	float m_ctlWA[3] = { -1.0f, -1.0f, -1.0f };   // smoothed anchors
	float m_ctlWT[3] = { -1.0f, -1.0f, -1.0f };   // smoothed targets
	// House white for the controller's scene-referred target law: the source nits
	// that approach display white. 203 = the HDR mastering convention; higher keeps
	// more highlight headroom (the cloud-safe taste measured ~335).
	float m_fCtlWhiteNits = 203.0f;
	// Auto exposure (see Settings_t::bHdrAutoRefWhite).
	bool  m_bAutoRefWhite    = true;
	float m_fRefWhiteTarget  = 0.42f;
	float m_fRefWhiteAuto    = 0.0f;   // solved per scene, 0 = not yet
	float m_fEffRefWhite     = 0.0f;   // what the gain actually divides by
	// The shoulder's own bound on refWhite, and the reason m_fEffRefWhite may not equal
	// whatever the dial asked for. Logged next to it so a saturating control reads as a
	// guard working rather than a setting that stopped responding.
	float m_fRefWhiteCeil    = 0.0f;
	// The highlight ceiling the Unplugged (Hable) curve divides by: the master's MaxCLL
	// when the signal carries one, else upstream's fixed 4.8 x sdrNits. Published because
	// the fallback chain leaves `cll` holding the Title-peak dial (floor 100) on a
	// metadata-free source while the shader uses 610 — six times apart, and the CPU model
	// has to use the number the shader used.
	float m_fHableCeilNits   = 0.0f;

	// The delivered level for a SOURCE luminance under the curve ACTUALLY RUNNING,
	// as a fraction of display white (linear), and the same encoded for gamma 2.2.
	// The band controller's relative anchors and the auto mid-tone solve consume
	// these. They used to call the GT7 model unconditionally, so on the Unplugged
	// curve the controller was predicting a shoulder that was never drawn.
	float PredictDeliveredRelLinear(float srcNits) const;
	float PredictDeliveredEncoded(float srcNits) const;
	// How much of the shoulder's luminance compression is passed on to chroma.
	// 0 = none (previous picture), 1 = chroma compresses as hard as luminance.
	// cbuffer[26].
	float m_fHdrGt7Desat     = 0.0f;
	// BT.709 capacity target used by the gamut MAPPING: colours are landed at this
	// fraction of their distance to the gamut edge instead of on the edge itself.
	// 1 = boundary behaviour (nothing in gamut is touched), ~0.55 = what madVR's sky
	// measures at. cbuffer[27].
	float m_fGamutCap        = 1.0f;
	float m_HableScenePeakApplied = -1.0f;  // value last pushed to the cbuffer

	// The gamma top-up actually added on top of the model's prediction this frame
	// (model-override in AUTO, mirrors m_MLRolloffCtrlApplied). Recorded so the
	// debug log can show what was applied rather than only what was asked for.
	float m_MLGammaTopUpApplied = 0.0f;

	// D3D11 Shader Video Processor
	CComPtr<ID3D11PixelShader> m_pPSConvertColor;
	CComPtr<ID3D11PixelShader> m_pPSConvertColorDeint;
	struct {
		bool bEnable = false;
		ID3D11Buffer* pVertexBuffer = nullptr;
		ID3D11Buffer* pConstants = nullptr;
		void Release() {
			bEnable = false;
			SAFE_RELEASE(pVertexBuffer);
			SAFE_RELEASE(pConstants);
		}
	} m_PSConvColorData;

	CComPtr<ID3D11Buffer> m_pDoviCurvesConstantBuffer;

	CComPtr<ID3D11PixelShader> m_pShaderUpscaleX;
	CComPtr<ID3D11PixelShader> m_pShaderUpscaleY;
	CComPtr<ID3D11PixelShader> m_pShaderDownscaleX;
	CComPtr<ID3D11PixelShader> m_pShaderDownscaleY;

	std::vector<ExternalPixelShader11_t> m_pPreScaleShaders;
	std::vector<ExternalPixelShader11_t> m_pPostScaleShaders;
	CComPtr<ID3D11Buffer> m_pPostScaleConstants;
	CComPtr<ID3D11PixelShader> m_pPSHalfOUtoInterlace;
	CComPtr<ID3D11PixelShader> m_pPSFinalPass;

	CComPtr<IDXGIFactory2>   m_pDXGIFactory2;
	CComPtr<IDXGISwapChain1> m_pDXGISwapChain1;
	CComPtr<IDXGISwapChain4> m_pDXGISwapChain4;
	CComPtr<IDXGIOutput>    m_pDXGIOutput;
	DXGI_COLOR_SPACE_TYPE m_currentSwapChainColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

	// Input parameters
	DXGI_FORMAT m_srcDXGIFormat = DXGI_FORMAT_UNKNOWN;

	// D3D11 VP texture format
	DXGI_FORMAT m_D3D11OutputFmt = DXGI_FORMAT_UNKNOWN;

	// intermediate texture format
	DXGI_FORMAT m_InternalTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;

	// swap chain format
	DXGI_FORMAT m_SwapChainFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
	UINT32 m_DisplayBitsPerChannel = 8;

	D3D11_VIDEO_FRAME_FORMAT m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;

	CComPtr<IDXGIFactory1> m_pDXGIFactory1;

	bool m_bSubPicWasRendered = false;

	// AlphaBitmap
	Tex2D_t m_TexAlphaBitmap;
	CComPtr<ID3D11Buffer> m_pAlphaBitmapVertex;

	// Statistics
	CD3D11Rectangle m_StatsBackground;
	CD3D11Font      m_Font3D;
	CD3D11Rectangle m_Rect3D;
	CD3D11Rectangle m_Underlay;

	// ClipGuard: highlight compensation, test views and on-screen overlay (ClipGuard.h).
	CClipGuard m_ClipGuard;
	void OnFrameTiming(double cap, double fwd, double wait, double draw) override { m_ClipGuard.AddTiming(cap, fwd, wait, draw); }   // 2.128.7
	// 2.43.0: Upscaler = FSRCNNX: neural 2x luma doubler on the shader scaling path
	CNeuralUpscale m_NeuralUps;
	CArtCnnUpscale m_ArtCnn;             // 2.85.0: Upscaler = ArtCNN C4F32
	CSsimSuperRes m_Ssr;                 // 2.85.0: SSimSuperRes after the upscale
	CRavuZoom m_Ravu;                    // 2.114.0: RAVU-Zoom-AR, upscales that are not about 2x
	CSsimDown m_SsimD;                   // 2.114.0: SSimDownscaler
	bool m_bSsimBusy = false;            // drawing the downscale SSimDownscaler then corrects
	CComPtr<ID3D11PixelShader> m_pShaderSsimBaseX, m_pShaderSsimBaseY;   // its base downscale: Catmull-Rom
	CComPtr<ID3D11PixelShader> m_pShaderLensLwX, m_pShaderLensLwY;       // 2.115.0: lens Lightweight: Lanczos3
	CComPtr<ID3D11PixelShader> m_pShaderLensLwDX, m_pShaderLensLwDY;     // 2.117.1: and Lanczos for a width that shrinks (2.00 / 2.10)
	bool m_lensSsim = false;             // the lens's neural 2x is being brought down to size
	int m_iRavuBanner = 0, m_iSsimdBanner = 0;   // 1 used, 2 loading, 3 failed
	std::vector<std::wstring> m_scaleSteps;   // 2.115.0: the scaling path of the last frame, for the banner
	int m_scaleW1 = 0, m_scaleH1 = 0, m_scaleW2 = 0, m_scaleH2 = 0;
	std::wstring ScalerName(ID3D11PixelShader* ps);
	bool m_bSsrBusy = false;             // drawing the upscale SSimSuperRes then corrects
	int  m_iSsrBanner = 0;               // banner: 0 not used, 1 running, 2 loading, 3 failed
	// 2.87.0 (Test only): Dolby Vision P7 FEL. The engine decodes the enhancement
	// layer into the FEL ring (FelRing.h); the frame's picture goes to m_felTex.
	HANDLE m_felMap = nullptr;
	fel::Ring* m_felRing = nullptr;
	DWORD m_felOpenTick = 0;
	DWORD m_felSeenTick = 0;             // last frame whose RPU said FEL (FEL stays chosen 10 s)
	CComPtr<ID3D11Texture2D> m_felTex[3];
	CComPtr<ID3D11ShaderResourceView> m_felSrv[3];
	// 2.133.0: the layer enlarged with the Annex B filters (FelFilter.h): vertical pass
	// into m_felV, horizontal into m_felUp; m_felUpOk when this frame's are ready.
	Tex2D_t m_felV[3], m_felUp[3];
	CComPtr<ID3D11PixelShader> m_pPSFelV[2], m_pPSFelH;   // V luma, V chroma, H
	bool m_felUpOk = false, m_felUpFailed = false;
	HRESULT FelUpscale();
	void FelUpRelease();
	// 2.136.0: frame lock (file playback). A thread notes when each refresh happens (DXGI
	// WaitForVBlank); every film frame is aimed at a refresh N refreshes after the previous
	// frame's (2 at 47.952 Hz) and presented just after the refresh before it, so jitter of a
	// millisecond no longer decides between two refreshes. When the film's clock and the display
	// drift a whole refresh apart, the aim moves by one refresh, once. Not for Video Processor
	// (Low latency times those frames). CLIPGUARD_FRAME_LOCK=1 (set by the player).
	std::thread m_flThread;
	std::atomic<bool> m_flRun{ false };
	std::atomic<LONGLONG> m_flVb{ 0 };       // the last refresh (QPC)
	std::atomic<LONGLONG> m_flPeriod{ 0 };   // the measured refresh period (QPC ticks)
	LONGLONG m_flTarget = 0;                 // the refresh the last frame was aimed at (QPC), 0 none
	unsigned m_flFrames = 0, m_flHolds = 0, m_flShifts = 0;
	bool m_flUsed = false;                   // the last frame went through the lock
	double m_flOff = 0.0;                    // 2.136.1: QPC minus stream time (QPC ticks), smoothed
	int m_flEvent = 0;                       // 2.136.2: this frame: 0 steady, 1 hold, 2 shift, 3 (re)start
	bool m_flOffValid = false;
	bool FrameLockOn() const;
	void FrameLockStart();
	void FrameLockStop();
	bool FrameLockWait(REFERENCE_TIME frameStartTime, int field);
	LONGLONG FrameLockAim(REFERENCE_TIME frameStartTime);   // 2.244.9: the refresh the frame being drawn will be aimed at
	void FrameTimingLog(LONGLONG aim, bool mid);            // 2.244.9: drawn to shown, for laser.log
	LONGLONG m_ftDrawn = 0, m_ftAim = 0, m_ftTgt[32] = {};  // this frame: drawn at, its refresh worked out then (QPC)
	UINT m_ftId[32] = {}, m_ftSeen = 0, m_ftN = 0, m_ftMiss = 0, m_ftMid = 0, m_ftUpN = 0;
	double m_ftSum = 0.0, m_ftLo = 1e9, m_ftHi = -1e9, m_ftUpSum = 0.0, m_ftUpLo = 1e9, m_ftUpHi = -1e9;
	ULONGLONG m_ftTick = 0;
	// 2.244.16: the last frame: m_flTwo its made picture was shown before it; for the skip log: drawing / waiting / showing (ms), RIFE
	// (0 off, 1 made, 2 left out, 3 none), the laser's share on it and on the one before
	bool m_flTwo = false;
	double m_skDraw = 0.0, m_skWait = 0.0, m_skShow = 0.0;
	int m_skRife = 0;
	unsigned m_skRun = 0;   // 2.244.17: frames dropped since the last one drawn
	float m_skShare0 = 1.0f, m_skShare1 = 1.0f;
	void OnFrameSkipped(REFERENCE_TIME film, double lateMs) override;
	void BeforeRunning() override { m_rife.PreloadWait(); }
	UINT m_felW = 0, m_felH = 0;
	CComPtr<ID3D11Buffer> m_pFelConstants;
	bool m_felHave = false;              // this frame's EL picture is in m_felTex
	UINT m_felHits = 0, m_felMiss = 0, m_felConsecMiss = 0;
	bool m_bOutGammaWas = false;         // 2.88.1
	bool OutGammaActive() const;
	// public 2.0.3: automatic look-ahead (see LaAutoDecide): the pick (48, 24, -1 can't, -2 no budget from Windows, 0 off), the picture it was made for
	int m_laAutoPick = 0, m_laAutoNeedMB = 0, m_laAutoFreeMB = 0;
	UINT m_laAutoW = 0, m_laAutoH = 0;
	DXGI_FORMAT m_laAutoFmt = DXGI_FORMAT_UNKNOWN;
	long long m_laAutoChk = 0;
	void LaAutoDecide(bool bBypass, const D3D11_TEXTURE2D_DESC& d);
	void LaAutoStep(const char* why);
	bool LaAutoMem(UINT64& budget, UINT64& usage);
	CRect m_bnVideo;                     // 2.88.0: banner: the video rect its top was worked out for
	float m_bnTopFrac = -1.0f;           // 2.88.0: the smallest top bar seen in this film (-1 none yet)
	float m_bnCand = 0.0f;               // 2.128.6: a bigger top bar waiting to hold for 10 s
	ULONGLONG m_bnCandSince = 0;         // 2.128.6: since when (0 none)
	int64_t m_felLastDelta = 0;          // closest EL time to a missed frame (100 ns), for the log
	int64_t m_felRingMin = 0, m_felRingMax = 0;   // 2.87.2: the EL times in the ring at the last lookup
	int64_t m_felOffset = 0;             // 2.87.2: learned EL time minus frame time (100 ns)
	int64_t m_felOffsetCand = 0;
	int m_felOffsetVotes = 0;
	int m_felMaxWait = -1;               // 2.87.3: longest wait for a lagging EL picture (2 ms steps)
	void FelLogLine(const char* text);
	void LaserLogLine(const char* text);   // 2.165.2: into the player's laser.log
	// 2.276.0: LaserLogLine only stamps the line and queues it; this thread writes the queue to the file, so the thread that
	// draws the frames never waits on the disk. Started at the first line, stopped (queue written out) by the destructor.
	std::mutex m_llM;
	std::condition_variable m_llCv;
	std::deque<std::string> m_llQ;
	std::thread m_llTh;
	bool m_llRun = false, m_llDone = false;
	void LaserLogWork();
	void LaserLogStop();
	void FelTick(IMediaSample* pSample, bool want);
	bool FelLookup(REFERENCE_TIME rt);
	bool FelTextures(UINT w, UINT h);
	void FelConstants();
	void FelClose();
	uint32_t m_DitherSeed = 12345u;      // 2.45.0: temporal dither offsets
	// 2.43.2: Output gamut BT.2020 with a BT.709 (SDR) picture: convert its colour
	// to BT.2020 as the last step before dither (the projector stays in BT.2020).
	CComPtr<ID3D11PixelShader> m_pPSGamut2020;
	bool Gamut2020Step();
	// 2.244.6: the signal's gamma from ClipGuard on (DBLE+'s lift and level), and the tone-mapped picture's step to it
	CComPtr<ID3D11PixelShader> m_pPSLutGamma;
	CComPtr<ID3D11Buffer> m_pCBLutGamma;
	float m_sigGamma = 2.2f;
	bool m_lutStep = false, m_bCorrToSdr = false;
	float m_cgSlotGam[49] = {};   // 2.244.7: the gamma each held tone-mapped frame's signal was prepared for
	Tex2D_t m_lgOut;              // a held frame corrected to the new LUT's
	void LutGammaUpdate();
	bool m_bNeuralBusy = false;          // inside the 2x resize (no second doubling)
	int  m_iNeuralBanner = 0;            // banner: 0 not used, 1 running, 2 loading, 3 failed
	CD3D11Rectangle     m_ClipGuardRect;   // ClipGuard overlay panel, bars and key caps
	CD3D11Quadrilateral m_ClipGuardQuad;   // ClipGuard overlay icon
	Tex2D_t  m_ClipGuardDelay[49];   // 2.240.3: up to 48 frames held (was 25)  // look-ahead: the last frames, shown 2-12 frames late (2.166.0: 24 with laser off on black)
	UINT     m_ClipGuardDelayN = 0;
	REFERENCE_TIME m_rtClipGuardShownDelay = 0;   // 2.68.0: how far the frame on screen is behind m_rtStart (look-ahead); subtitles follow it
	// Banner "Skipped": frames skipped in the first 10 s of playback, and in
	// the 10 s after a seek, don't count (the picture is still settling).
	unsigned m_LastFrames = 0;           // frame count on the last frame (a drop means a new file)
	unsigned m_SkipBase = 0;             // skipped frames not counted
	REFERENCE_TIME m_SkipGraceT = 0;     // played time since the start or seek, up to 10 s
	UINT     m_ClipGuardDelayPos = 0;
	// 2.261.0: the look-ahead keeps each frame once: the samples counted (ProcessSample), the one kept last and its field; a seek happened (Flush)
	unsigned long long m_cgSampleNo = 0, m_cgHoldSample = ~0ull;
	bool     m_cgHoldSecond = false, m_cgHoldFlush = false;
	long long m_cgSeq = 0, m_cgSlotSeq[49] = {}, m_laserShownSeq = -1;   // 2.240.5: 49, one per held frame (was 25: 48 look-ahead wrote past it)   // 2.165.3: frames counted into the look-ahead; each slot's number; the shown one's
	UINT     m_ClipGuardDelayRing = 0;  // slots in use (look-ahead + 1), 0 = off
	Tex2D_t  m_ClipGuardOut;        // copy of the picture as sent, measured for the readout
	// 2.93.0: Depth (Detail / Edges / Depth), see Depth.h
	CComPtr<ID3D11PixelShader> m_pPSDepthLuma, m_pPSDepthBlur, m_pPSDepthEnergy, m_pPSDepthMain;
	CComPtr<ID3D11Buffer> m_pCBDepthLuma, m_pCBDepthBlur, m_pCBDepthEnergy, m_pCBDepthMain;
	Tex2D_t m_dL0, m_dT0, m_dG1, m_dL1, m_dT1, m_dG2, m_dL2, m_dT2, m_dG3, m_dE, m_dTE, m_dEB, m_dOut;
	bool m_bDepthReady = false;
	HRESULT InitDepth();
	// 2.107.0: Detail and Grain for low-bitrate films, see Bitrate.h
	CComPtr<ID3D11PixelShader> m_pPSBitrate;
	CComPtr<ID3D11Buffer> m_pCBBitrate;
	Tex2D_t m_bOut;
	UINT m_bitrateSeed = 0;
	bool BitrateActive() const { return m_pPSBitrate && (m_view.detail > 0 || m_view.grain > 0); }
	HRESULT DrawBitrate(Tex2D_t* pInput, ID3D11Texture2D* pRenderTarget, const CRect& rect);
	void ReleaseDepth();
	bool DepthActive() const;   // any of the three above 0 and not switched off for comparing
	HRESULT DrawDepth(Tex2D_t* pInput, ID3D11Texture2D* pRenderTarget, const CRect& rect, bool bypass);
	float m_depthPeak = 0.0f;
	// 2.105.0: anamorphic lens and 12-point screen geometry, set by ClipGuard Media Player
	// through the shared block Local\ClipGuard_view_v1 (see ReadView).
	struct ViewShared { int32_t magic, seq, lens100, screen100, aspect1000, geoOn, geoEdit, pt[24], detail, grain, cbState, cbKbps, cbMode, lensUp, chromaCg, ravu, ssimDown, anaMem, themeOn, themeBg, themeCard, themeDim, themeGrey, themeHi, stereo, rife, rifeUp, gmOn; float gmM[9], gmI[9], gmY[3], gmGamma; int32_t advBanner, primOk; float prim[8], primCov[3]; int32_t gmSpace, primLOk; float primL[6]; int32_t caOn, ca[60]; int32_t rifeMove; int32_t laserMode, laserLead, laserMin, laserVp, laserShort, laserOffVp; int32_t dbleCut, dbleLead, dbleBack; int32_t dbleDark; int32_t irisDark, irisBelow, irisGain, irisDelay, irisOpen, irisNClose, irisNOpen; int32_t dpOn, dpWhy, dpTemp, dpCur; int32_t appPath, appMs10; int32_t dpLift; int32_t dpTest; int32_t dpDeep; int32_t dpProj; int32_t dpDark; int32_t dpSmooth; int32_t subIgn; int32_t hdrTest; int32_t mlGen; int32_t dpFix; int32_t ver; int32_t capOld; int32_t tablet; int32_t diag; int32_t laAuto; };   // 2.272.0: diag 1: the tablet app shows its Diagnostics page (offset 768)   // 2.266.0: tablet 1: the tablet app is connected to the player (the lift average is then measured without the banner too); capOld is the public edition's field, not used here   // 2.264.0: ver: the player's version, major x 1000000 + minor x 1000 + patch (0 = an older player)   // 2.262.0: dpFix: the laser colour corrections, bit 0 Color shift saved, 1 Deep dimming saved, 2 / 3 each taken by the laser program, 4 not taken (the banner's applied row)   // 2.256.0: mlGen: Tone models, 0 Gen 1, 1 Gen 2 (MlGen2.h)   // 2.254.0: hdrTest: Output as HDR (test), 1 = the driver flags HDR10, make the output HDR10 in the final pass   // 2.253.0: subIgn: Ignore subtitles, 0 Off, 1 On   // 2.252.0: dpSmooth: Smooth deep scenes, 0 Off, 1 Mild, 2 Strong   // 2.251.0: dpDark: Stay dark, 0 Off, 1 Mild, 2 Strong, 3 Max (DbleCollect)   // 2.244.17: dpProj 1 = the Valerion's EBL+ (same rules, its own names on the banner)   // 2.244.15: dpDeep: DBLE+'s deepest dimming, 5 / 8 / 10 / 12 times (0 = an older player: 8)   // 2.244.8: dpTest 1 = the grey laser test plays   // 2.244.2: dpLift: DBLE+'s lift, 0 the whole picture, 1 per area   // 2.244.0: DBLE+ always on: dpOn bits 0-3 0 not holding (stock DBLE), 1 holding, 2 holding with a menu up, 3 starting, bit 4 paused; dpWhy 0 off or fine, else why it doesn't hold (DpBanner); dpTemp = the laser's temperature x100 << 16 | the one the colours were corrected at x100; dpCur = the currents R << 20 | G << 10 | B (were dpBelow, dpStuck, dpMid; what follows about those is history)   // 2.240.3: dpMid bit 0 = DBLE+ mid-scene on, bits 8-15 = the ramp in frames (12 / 24 / 48); 2.241.2: bits 16-23 = the X key's count (DBLE+ takes over now); 2.241.3: bits 1-5 = the mid-scene give-back / 10 (0-20), bits 24-27 = the give-back at cuts / 10 (0-10) (2.242.0: unused; dpBelow = take | cut << 10 | mid << 20, average levels x10, 5-500)   // 2.240.2: dpStuck 1 = a hand-back was not made yet (keep the 8x lift); 2.240.0: dpOn 1 = DBLE+ allowed now (TITAN, laser app 2.5, playing), dpBelow = the DBLE level it takes over under (5-250); d2Knee / d2Lead unused   // 2.238.0: the TITAN's switches: appPath 0 none yet, 1 the laser app, 2 ADB (the app didn't answer), 3 ADB (no app); appMs10 the last one's time, 0.1 ms   // 2.233.0: DBLE 2.0 (d2On 1 = on; d2Deep 5 or 8 = deepest dimming x-times; d2Knee 50-95 = the roll-off's knee, % of what the laser can show; d2Lead = frames the laser level is sent before its frame)   // 2.180.0: irisNClose / irisNOpen: how often the player has closed / opened the iris in this film (for the banner)     // 2.178.0: irisOpen: the iris opens again at this DBLE level or more   // 2.177.0: iris in dark scenes: irisDark 0 off, 1 Darker picture, 2 Deeper blacks; irisBelow: the iris closes below this DBLE level; irisGain: the light F7.0 takes away, x100 (270 = 2.7 times); irisDelay: ms from the switch being wanted to the picture following it     // 2.171.0: dbleDark: DBLE only in dark scenes (0 = off, else dark below this level, 1-255)     // 2.169.0: DBLE off at cuts (dbleCut 1 = on), off dbleLead frames before the frame that needs the laser, back on dbleBack frames after it   // 2.168.4: laserOffVp = the Video Processor's off timing, frames (negative = late); laserLead is frames now   // 2.168.2: laserShort = the shortest black switched, ms (0 = Auto)   // 2.168.0: laserVp 1 = laser off on black for the Video Processor too   // 2.164.0: laser off on black (laserMode 1 = on), lead 0-5 frames, minimum black run 0-6   // 2.157.0: lens colour fringe (CA): 5 x 3 zones, each red x, y and blue x, y in 1/100 px at 4K   // 2.155.2: primL: R, G, B xy measured through the LUT   // 2.155.0: gmSpace: the LUT's target, 0 BT.709, 1 BT.2020   // 2.154.2: advBanner: the banner's second row (tone curve, primaries); prim: the LUT's measured R, G, B, white xy; primCov: BT.2020 / P3 / 709 coverage   // 2.154.0: gamut mapping to the projector's measured primaries (gmOn 1 = on; matrices row-major)   // 2.139.0: stereo: 3D films 0 Auto, 1 Off, 2 side-by-side, 3 top-and-bottom   // 2.120.0: the Media Player's theme (0x00RRGGBB), themeOn 1 = set   // 2.118.1: chromaCg 3 KrigBilateral (Video Processor with the lens)   // 2.117.0: anaMem: this film's shape remembered by the player (x1000, 0 none)   // 2.115.0: lensUp 0 Standard, 1 Neural 2x first, 2 Lightweight   // 2.114.0: ravu 1 RAVU-Zoom-AR for upscales, ssimDown 1 SSimDownscaler for downscales   // 2.111.0: chromaCg 0 Unplugged's choice, 1 JointBilateral, 2 CfL   // 2.109.0: ClipBit state (0 off, 1 on, 2 on for this film), bitrate, setting   // 2.107.0: detail, grain 0-100
	static_assert(offsetof(ViewShared, laAuto) == 772, "ViewShared: the player writes laAuto at 772 (automatic look-ahead, public 2.0.3)");
	static_assert(offsetof(ViewShared, dpDeep) == 724 && offsetof(ViewShared, dpDark) == 732 && offsetof(ViewShared, dpSmooth) == 736 && offsetof(ViewShared, subIgn) == 740 && offsetof(ViewShared, hdrTest) == 744 && offsetof(ViewShared, mlGen) == 748 && offsetof(ViewShared, dpFix) == 752 && offsetof(ViewShared, ver) == 756, "ViewShared: the player writes dpDeep at 724, dpDark at 732, dpSmooth at 736, subIgn at 740, hdrTest at 744, mlGen at 748");   // 2.251.0, 2.252.0, 2.253.0
	HANDLE m_hViewMap = nullptr;
	const volatile ViewShared* m_pView = nullptr;
	ULONGLONG m_viewRetry = 0;
	ViewShared m_view = {};
	bool CapOld() const { return LatencyLive() && m_view.capOld == 1; }   // public edition (public 1.14.0): capture with its own (older) settings
	bool m_bGamutMapOn = false, m_bGamutMapLogged = false;
	// 2.154.2: the advanced banner's tone curve, measured by running the tone mapping
	// shader (with this scene's constants) over a grey ramp of PQ codes.
	static constexpr int kTcN = 48;
	static constexpr float kTcPqMax = 0.9026f;   // PQ code of 4000 nits
	Tex2D_t m_tcIn, m_tcOut, m_tcStage;
	float m_tcNits[kTcN] = {};
	bool m_tcHave = false, m_tcPending = false, m_bCorrPqCodes = false;
	ULONGLONG m_tcNext = 0;
	void ToneCurveProbe(ID3D11Buffer* pCB);
	void ToneCurveRead();
	// 2.272.0: the tablet app's Diagnostics page. Measured only while that page is open (ViewShared.diag), about 4 times a second, read
	// back without waiting, and handed to the player in Local\ClipGuard_diag_v1 (DiagWrite has the layout).
	Tex2D_t m_dgTm, m_dgLut;
	CComPtr<ID3D11ComputeShader> m_pCSDgH, m_pCSDgL;
	CComPtr<ID3D11Buffer> m_dgHBuf, m_dgLBuf, m_dgCB, m_dgHStage[2], m_dgLStage[2];
	CComPtr<ID3D11UnorderedAccessView> m_dgHUav, m_dgLUav;
	bool m_dgTried = false, m_dgOk = false, m_dgHBusy[2] = {}, m_dgLBusy[2] = {}, m_dgHPq[2] = {}, m_dgHistPq = false;
	ULONGLONG m_dgHNext = 0, m_dgLNext = 0, m_dgHT = 0, m_dgLT = 0;
	UINT m_dgHist[129] = {};
	float m_dgGrp[56] = {};
	HANDLE m_hDiagMap = nullptr;
	volatile int32_t* m_pDiag = nullptr;
	bool DiagOn() const { return m_view.magic == 0x56574543 && m_view.diag == 1; }
	bool DiagSetup();
	void DiagRelease();
	void DiagTone(const Tex2D_t& in, const CRect& rect, ID3D11Buffer* pCB);
	void DiagLut(const Tex2D_t& in, const CRect& srcRect, ID3D11RenderTargetView* pBack, const D3D11_VIEWPORT& vpBack, const FLOAT* constants);
	void DiagWrite();   // 2.154.0: the final pass maps to the projector's primaries
	CRect m_videoRectOrig;   // the rect the player gave (before the lens)
	CRect m_srcRectAna;      // the source part shown (the letterbox cut off with the lens)
	int m_s3dFilm = -1;      // 2.139.0: the film the 3D check belongs to (the player's count)
	int m_s3dShown = 0;      // 2.139.0: the eye shown: 0 the whole frame, 1 left half (side-by-side), 2 top half (top-and-bottom)
	bool m_s3dFull = false;  // ... and the frame holds two full-size eyes (its shape halved / doubled)
	int StereoNow() const;   // 2.139.0: the setting, or what the picture showed (Auto)
	// 2.141.0 (test): RIFE 24p -> 48p on the finished picture (RifeTrt.h)
	RifeTrt m_rife;
	bool m_rifeTried = false;           // Init was tried for this size (m_rife.Why() says why not)
	UINT m_rifeW = 0, m_rifeH = 0;
	CComPtr<ID3D11Texture2D> m_rifeTex[2], m_rifeMid;   // the last two finished pictures, the one in between
	CComPtr<ID3D11ShaderResourceView> m_rifeSrv[2];
	CComPtr<ID3D11UnorderedAccessView> m_rifeMidUav;
	// 2.182.0: RIFE with an 8-bit output (Output bit depth 8-bit). The frames kept are the 8-bit back buffer's;
	// the picture in between is still made 10-bit (the same texture as with a 10-bit output) and reaches the
	// back buffer through a small pass that dithers it to 8-bit with the renderer's own dither texture, as the
	// final pass does for the real frames. A 10-bit output is copied straight across, as before.
	CComPtr<ID3D11ShaderResourceView> m_rifeMidSrv;
	CComPtr<ID3D11PixelShader> m_pPSRifeOut8;
	CComPtr<ID3D11Buffer> m_rifeOut8CB;
	bool m_rifeOut8 = false;
	DXGI_FORMAT m_rifeFmt = DXGI_FORMAT_UNKNOWN;   // the back buffer's format the textures were made for
	bool RifeOut8Init();
	void RifeOut8Draw(ID3D11Texture2D* pBackBuffer);
	int m_rifeCur = 0;                  // which of the two holds this frame's picture
	bool m_rifeHavePrev = false;        // the other one holds the frame before it
	REFERENCE_TIME m_rifeLastT = INVALID_TIME;
	bool m_rifeAim = false;             // the frame lock aims a refresh later (time for RIFE)
	unsigned m_rifeMade = 0, m_rifeNot = 0, m_rifeLeft = 0;   // 2.244.16: m_rifeLeft: left out when a refresh was taken back
	int m_flN = 0;                      // refreshes per frame (frame lock)
	UINT m_rifeLat = 0;                 // 2.141.7: the device's frame latency set with RIFE
	UINT m_rifeLatBefore = 0;           // 2.148.0: the frame latency before RIFE, put back when it's turned off
	static bool RifeSetUp();            // 2.148.0: rife.engine is there (the swap chain gets RIFE's buffers)
	unsigned m_geoFrame = 0;            // 2.151.0: the geometry dither pattern changes each frame
	bool RifeWanted() const;
	bool RifePrepare(ID3D11Texture2D* pBackBuffer, REFERENCE_TIME frameStartTime);
	void RifeReset() { m_rifeHavePrev = false; m_rifeLastT = INVALID_TIME; }
	// 2.159.0: RIFE when moving (Media Player): each new frame's motion against the one before is
	// measured as it enters the look-ahead (a 960 x 540 luma copy, 16 x 16 blocks searched +-6
	// pixels there); RIFE runs only for frames in or next to a moving stretch. The setting:
	// 0 off (always), 1, 2, 3 = at least 20% of the textured blocks moving 4, 10, 20 pixels a
	// frame (at 3840 wide); 2.159.1: the player calls these High, Medium, Low.
	struct MvRes { long long key = LLONG_MIN; unsigned valid = 0, m[3] = {}, sum = 0; };
	CComPtr<ID3D11ComputeShader> m_pCSMvDown, m_pCSMvMatch;
	CComPtr<ID3D11Texture2D> m_mvLuma[2];
	CComPtr<ID3D11ShaderResourceView> m_mvLumaSrv[2];
	CComPtr<ID3D11UnorderedAccessView> m_mvLumaUav[2];
	CComPtr<ID3D11Buffer> m_mvBuf, m_mvStage[4];
	CComPtr<ID3D11UnorderedAccessView> m_mvUav;
	CComPtr<ID3D11SamplerState> m_mvSmp;
	long long m_mvStageKey[4] = { LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN };
	int m_mvStageW = 0, m_mvCur = 0;
	bool m_mvTried = false, m_mvOk = false, m_mvHavePrev = false, m_rifeGateLast = false;
	long long m_mvLastKey = LLONG_MIN;
	MvRes m_mvRes[64];
	unsigned m_rifeGateOn = 0, m_rifeGateOff = 0, m_rifeGateSwitch = 0;
	double m_mvShareSum = 0.0; unsigned m_mvShareN = 0;
	void RifeMotionMeasure(const Tex2D_t* in, REFERENCE_TIME t);
	void RifeMotionCollect();
	bool RifeMotionGate(REFERENCE_TIME shownT);
	void RifeMotionRelease();
	// 2.164.0: laser off on black. Each frame's brightest 4 x 4 patch (max of R, G, B, x10000) is
	// measured as it enters the look-ahead; at each shown frame the wanted laser state (lead frames
	// ahead) goes to the player through Local\ClipGuard_laser_v1, and the player switches it.
	struct BlkRes { long long key = LLONG_MIN; int peak = -1; };
	BlkRes m_blk[64];
	CComPtr<ID3D11ComputeShader> m_pCSBlk;
	CComPtr<ID3D11Buffer> m_blkBuf, m_blkStage[16];   // 2.165.2: 16 readback slots (was 4)
	CComPtr<ID3D11UnorderedAccessView> m_blkUav;
	CComPtr<ID3D11SamplerState> m_blkSmp;
	long long m_blkStageKey[16] = { LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN };
	int m_blkStageW = 0;
	bool m_blkTried = false, m_blkOk = false;
	long long m_blkLastKey = LLONG_MIN, m_laserKey = LLONG_MIN;
	HANDLE m_hLaserMap = nullptr;
	volatile int32_t* m_pLaser = nullptr;
	int m_laserWant = 0;
	int m_laserT = 0, m_laserOnF = 0, m_laserOffF = 0;
	int m_holdMs = 0;   // 2.167.0: the look-ahead hold in ms, at the film's own frame length
	long long m_laserBlackFrom = 0, m_laserBlackFromNew = 0, m_laserNoOffUntil = -1;   // 2.168.2: the first picture frame after a black that was relit   // 2.166.1: the first black frame of the black the light is off for   // 2.166.0: the frames the picture is held back in all (24 with laser off on black)
	unsigned m_laserOffs = 0, m_laserOffFrames = 0, m_laserSeq = 0;
	bool m_dbleOffLast = false;
	// 2.192.0: how much of the film played so far DBLE was on (shown frames, as the player was told; pauses don't count;
	// a new graph, so each film, starts at 0)
	long long m_dbPctKey = LLONG_MIN;
	unsigned long long m_dbPctAll = 0, m_dbPctOn = 0;   // 2.169.0: DBLE off at cuts: the state last published (for laser.log)
	// 2.165.1: once a second while playing: how many shown frames had a peak, missing, lost readbacks, black, peak range
	unsigned m_lzFrames = 0, m_lzMissing = 0, m_lzBlack = 0, m_lzLost = 0, m_lzAheadSum = 0, m_lzColN = 0, m_lzColAgeSum = 0;
	int m_lzColAgeMax = -1;
	int m_lzMin = INT_MAX, m_lzMax = -1;
	float m_lzAvgMin = 2.0f, m_lzAvgMax = -1.0f;   // 2.241.1: the measured frames' average level this second (DBLE+'s hand-back study)
	DWORD m_lzTick = 0;
	void LaserMeasure(const Tex2D_t* in, long long key);   // 2.165.3: key = the look-ahead's frame count
	void LaserCollect();
	void LaserUpdate(REFERENCE_TIME frameStartTime);
	// 2.170.0: DBLE off at cuts, decided early: each frame's DBLE level (the level of its brightest 0.05%)
	// measured as it enters the hold, with its own compute shader, buffers and readback slots (the black
	// measure above is not touched). m_dbFlag: 0 DBLE on, 1 DBLE off (before the frame that needs the
	// laser), 2 DBLE off and the model takes the laser as full; by frame count, like m_blk.
	struct DbRes { long long key = LLONG_MIN; float p = 1.0f; float dbT = 1.0f, dbA = 0.0f, avg = 0.0f; float d2T = 1.0f, d2A = 0.0f, pk = 1.0f; float hh[256] = {}; float ho[64] = {}; };   // ho of those in hh[255], how many are at 255 + i (over full)
	   // hh 2.244.23: the frame's count of patches at each level (for the roll-off's start)   // 2.241.0: d2T / d2A DBLE 2.0's rule with the 8x floor (light share, area), pk the frame's true brightest pixel (0-1)   // 2.239.0: dbT the laser DBLE High aims for by area (light share), dbA the bright area that sets it (share of the screen), for DBLE off at cuts' early model; 2.240.0: avg the picture's average level (0-1, for DBLE+'s cuts)
	DbRes m_dbRes[64];
	long long m_dbFlagKey[64] = {};
	BYTE m_dbFlag[64] = {};
	CComPtr<ID3D11ComputeShader> m_pCSDbl;
	CComPtr<ID3D11Buffer> m_dblBuf, m_dblStage[8];
	CComPtr<ID3D11UnorderedAccessView> m_dblUav;
	CComPtr<ID3D11SamplerState> m_dblSmp;
	long long m_dblStageKey[8] = { LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN, LLONG_MIN };
	int m_dblStageW = 0;
	bool m_dbTried = false, m_dbOk = false, m_dbEarly = false;
	long long m_dbLastKey = LLONG_MIN, m_dbProc = LLONG_MIN;   // the newest frame measured; the newest one the early model has taken
	float m_dbLastP = 1.0f, m_dbLastT = 1.0f, m_dbLastA = 0.0f, m_dbLaserBefore = 1.0f;   // the early model's laser before the frame it is given (for laser.log)
	unsigned m_dbLost = 0;
	void DbleMeasure(const Tex2D_t* in, long long key, const CRect& rect);
	void DbleCollect();
	int  DbleFlag(long long key) const { return (key >= 0 && m_dbFlagKey[(size_t)(key & 63)] == key) ? (int)m_dbFlag[(size_t)(key & 63)] : 0; }
	// 2.177.0: iris in dark scenes (TITAN, test), on the same early measure (each frame's DBLE level, the level of
	// its brightest 0.05%, as it enters the hold). m_irFlag: 1 = iris closed (F7.0) while that frame shows; the
	// player switches the iris (Local\ClipGuard_laser_v1 word 9). Deeper blacks: the picture is multiplied by what
	// F7.0 takes away, irisDelay ms after the switch is wanted, over kIrisRampMs.
	// 2.178.0: conservative rules (the first ones followed every shot: four switches in 10 s on 6 Dec); 2.179.0:
	// - closes at once when kIrisCloseRun frames in a row under the close line are coming (the most the 23-frame
	//   look-ahead can confirm and still have the iris move as that scene starts): every frame still to be shown
	//   is marked closed, so the switch goes out about 3 frames before the scene shows (the call takes that long);
	// - black frames (the brightest 0.05% at kIrisBlack or less: every frame laser off on black acts on) are no
	//   scene: they never count towards closing, and kIrisBlackRun of them in a row start the count again, so
	//   after a black the scene that follows is judged on its own frames (a fade to black alone never closes it;
	//   when a dark scene follows, the iris closes during the black);
	// - never within 5 s of the last open;
	// - opens only when kIrisOpenRun frames in a row are at or over the open line (at least 10 over the close
	//   line), at once: the frames still to be shown are marked open, so the switch goes out before that scene
	//   shows. Anything between the two lines leaves it as it is.
	// 2.244.14: whatever the hold, it switches kIrisLead frames before the new scene's first frame; with 48 frames held it closes
	// only for kIrisCloseRunLong dark frames.
	static constexpr int kIrisCloseRun = 20, kIrisCloseRunLong = 40, kIrisOpenRun = 12, kIrisBlackRun = 8, kIrisRampMs = 300, kIrisLead = 3;
	static constexpr float kIrisBlack = 5.0f;   // level (2% of 255, the black of laser off on black)
	static constexpr float kIrisGamma = 2.4f;   // measured 6 Dec 2026: grey 128 = 18.9% of white
	BYTE m_irFlag[64] = {};
	// 2.244.0: DBLE+ (TITAN, private): the laser app holds the laser from the player's start to its end; the level of every
	// frame in the hold is worked out as it is measured (DbleCollect): DBLE 2.0's rule and speeds with the 8x floor.
	// 2.244.4: m_dpF what each measured frame asks for (t light share, a the bright area that sets it, fresh the first frame of a
	// film or after a seek); DpLevels gives each its level in turn (m_dpShareA, known when m_dpKey is the frame). m_dpL the level now
	// = m_dpAim, what the shot needs, less m_dpLag, what the laser is still behind. 2.244.5: noPic: brightest pixel at 2% or below;
	// m_dpStartTo the last frame seen ahead when the shot's first frame got its level (its start, about a second)
	static constexpr int kDpLead = 32;         // 2.244.14 (was 24): 48 held, 47 seen, less 3 to tell a cut and 12 to send the levels ahead
	static constexpr float kDpStep = 1.10f;   // 2.244.14: the most the level changes from one frame to the next
	// but up after a cut 50, 30 and 20% in its first three frames, and out of black on the first
	// picture frame at once to the least from which kDpStep still gets there in time. DBLE+ only (EBL+ as before). m_dpQuick: how many are left
	static constexpr float kDpQuick[3] = { 1.50f, 1.30f, 1.20f };
	int m_dpQuick = 0;
	int m_dpClimb = 0; float m_dpClimbR = 1.0f;   // 2.282.0: after a change of shot to one that asks for more: frames left of the half-second climb, and its step
	long long m_dpMarkAt = -1000;   // the last frame marked as a cut: marks within 3 frames of each other (flashes) are one cut
	static constexpr float kDpDeepest = 1.0f / 20.0f;   // 2.244.15: the deepest choice; a frame's own floor is already in what it asks for (m_dpF t)   // 2.257.0: 20x (was 1 / 12): the TITAN's 16x and 20x
	float DpFloor() const { const int d = m_view.magic == 0x56574543 ? m_view.dpDeep : 0; return 1.0f / (float)(d >= 5 && d <= 20 ? d : 8); }   // Deepest dimming, for the frames measured from now on   // 2.257.0: up to 20 (the player offers 16 and 20 for the TITAN only)
	int DpStayDark() const { const int s = m_view.magic == 0x56574543 ? m_view.dpDark : 0; return s >= 0 && s <= 3 ? s : 0; }   // 2.251.0: Stay dark 0 Off, 1 Mild, 2 Strong, 3 Max (an older player: 0)
	// 2.252.0: Smooth deep scenes (0 Off, 1 Mild, 2 Strong; an older player: 0): the dark areas' share of the lift per area s becomes
	// s + (1 - s) x F x t, F = 0.5 Mild / 0.75 Strong, t = 0 at 2x dimming up to 1 at 12x (log of the dimming), from the shown frame's laser.
	// Tested on the bench (450 films, ramp50 / ramp75): at 8-12x halos 18.9 -> 9.8 / 5.7, contrast -0.22 / -0.37 stop, grain +13 / +20%.
	float DpFlat() const {
		const int m = m_view.magic == 0x56574543 ? m_view.dpSmooth : 0;
		const float F = m == 1 ? 0.5f : m == 2 ? 0.75f : 0.0f;
		if (F <= 0.0f || m_dpShownShare >= 0.5f) return 0.0f;
		return F * std::clamp(std::log2(0.5f / std::max(m_dpShownShare, 1e-4f)) / std::log2(6.0f), 0.0f, 1.0f);
	}
	// 2.253.0: Ignore subtitles: the dimming's measurements leave out the bars and the bottom 14% of the picture (laser off on black doesn't)
	bool SubIgnore() const { return m_view.magic == 0x56574543 && m_view.subIgn == 1; }
	struct DpFrame { long long key = LLONG_MIN; float t = 1.0f, a = 0.0f; bool fresh = false, noPic = false; };
	DpFrame m_dpF[64];
	long long m_dpKey[64] = {}, m_dpProc = LLONG_MIN, m_dpSeen = LLONG_MIN;   // m_dpSeen: the furthest frame looked at in this shot
	float m_dpL = 1.0f, m_dpAim = 1.0f, m_dpLag = 0.0f, m_dpLagRate = 0.0f, m_dpFallL0 = 0.125f, m_dpFallTgt = 0.125f;
	bool m_dpRun = false, m_dpFall = false, m_dpLastNoPic = false;
	long long m_dpStartTo = LLONG_MIN;
	float m_dpShareA[64] = {}, m_dpAvgA[64] = {};
	float m_dpLastAvg = 0.0f, m_dpLastT = 1.0f, m_dpLastA = 0.0f;
	static float DpRiseTime(float A);
	int DpNewShot(long long g);
	void DpLevels();
	// 2.244.23: where the shown frame's roll-off starts, as a share of the ceiling (0.75-0.95; LALD-DESIGN 13): each frame's own (DpKneeFor, kept per
	// frame in m_dpKi) averaged over its shot as far as known (15 back, 12 ahead), never later than where more than 1% of the screen is over the ceiling allows
	float DpKnee(long long k, float gamE, long long& a, long long& b);
	long long m_dpKiKey[64] = {}; float m_dpKi[64] = {}, m_dpKiCap[64] = {}, m_dpKiSh[64] = {}, m_dpKiGam[64] = {};
	float m_dpShownKnee = 0.75f; ULONGLONG m_dpKneeLogT = 0;
	static float DpTestPlan(long long n);   // 2.244.8: the grey laser test
	long long m_dpTestAt = LLONG_MIN, m_dpTestLog = LLONG_MIN;   // its first frame; the last one logged
	bool m_dpOn = false, m_dpFresh = true;   // m_dpFresh: the next frame is the first of a run (start, seek)
	int m_dpState = 0;
	bool m_dpDim = false, m_dpPaused = false, m_dpFill = true;   // dimming allowed (no menu up, not starting); paused; the look-ahead filling
	struct DpEase { bool dim = false, down = true; long long at = LLONG_MIN; float from = 1.0f; };   // 2.244.14: from which frame on, from which level
	DpEase m_dpEase, m_dpEaseWas;
	void DpEaseTo(bool dim, long long at, float from);
	float m_dpShownShare = 1.0f, m_dpShownPk = 1.0f;
	void DpViewState(bool bypass);
	float DpShare(long long key) const;
	// 2.244.2: DBLE+'s lift per area (ViewShared.dpLift 1), from 2.230.2; m_dl each measured frame's range (log2 light: lo its
	// darkest real content, hi its average light) and what cuts are found by; m_dlMapKey the frames whose areas are in the ring
	struct DlFrame { long long key = LLONG_MIN; float lo = 0.0f, hi = 1.0f, lv = 0.1f, hist[16] = {}, blk[576] = {}; int chg = -1; };
	DlFrame m_dl[64];
	long long m_dlMapKey[64] = {};
	bool m_dlTried = false, m_dlOk = false, m_dlShown = false;
	ULONGLONG m_dlLogT = 0;
	float m_dlHiRaw = 1.0f;   // 2.280.0: DlMap's full-lift point before the step was widened
	CComPtr<ID3D11ComputeShader> m_pCSDl[5];
	CComPtr<ID3D11Buffer> m_dlBuf[5], m_dlCB, m_dlCBT, m_dblCB;
	CComPtr<ID3D11UnorderedAccessView> m_dlUav[5];
	CComPtr<ID3D11ShaderResourceView> m_dlSrv[5];
	bool DlWant() const { return m_dpOn && m_view.dpLift >= 1; }
	// 2.262.1: the banner's lift dial: the share of all of the lift the shown picture gets, averaged over it (LiftAvg; -1 none yet)
	CComPtr<ID3D11ComputeShader> m_pCSLa; CComPtr<ID3D11Buffer> m_laBuf, m_laCB, m_laStage[3]; CComPtr<ID3D11UnorderedAccessView> m_laUav;
	bool m_laTried = false, m_laOk = false, m_laBusy[3] = {}; float m_laAvg = -1.0f; ULONGLONG m_laT = 0; unsigned m_tabN = 0;   // 2.266.0: m_tabN counts frames for the tablet's lift average
	void LiftAvg(const Tex2D_t* show, const CRect& rect, bool ai, float lo, float hi);
	// 2.273.0: the tablet app's Diagnostics page: the shown frame made small (320 x 180) with each place's share of the
	// lift, about 4 times a second, only while that page is open; handed to the player in Local\ClipGuard_diagpic_v1 (DiagPic has the layout).
	CComPtr<ID3D11ComputeShader> m_pCSDgP; CComPtr<ID3D11Buffer> m_dgPBuf, m_dgPCB, m_dgPStage[2]; CComPtr<ID3D11UnorderedAccessView> m_dgPUav;
	bool m_dgPTried = false, m_dgPOk = false, m_dgPBusy[2] = {}; int m_dgPMode[2] = {}, m_dgPW[2] = {}, m_dgPH[2] = {}; float m_dgPFull[2] = {}; ULONGLONG m_dgPNext = 0;
	HANDLE m_hDiagPic = nullptr; volatile uint32_t* m_pDiagPic = nullptr;
	void DiagPic(const Tex2D_t* show, const CRect& rect, bool lifted, bool area, bool ai, float lo, float hi);
	// 2.244.21: AI per area (ViewShared.dpLift 2): per area, with the faces found in the look-ahead (AiFaces.h) given all of the lift and
	// the dark areas' detail made as visible as it is at full laser
	bool AiWant() const { return m_dpOn && m_view.dpLift == 2; }
	// the area filter's edge value (variance of log2 light): 1 with DBLE+'s AI per area (halos -25%, flicker -11% on 343 films; was 4)
	// 4 as before for Per area and for the Valerion's EBL+ (left alone: his words)
	// the roll-off shaped by the shot's own levels (DpRollTable): DBLE+'s AI per area only, as DpEdge
	// Whole picture and Per area too (343 films: flattened highlights -70%)
	bool DpRollShot() const { return true; }   // EBL+ too
	CComPtr<ID3D11Buffer> m_dpRollBuf; CComPtr<ID3D11ShaderResourceView> m_dpRollSrv;
	bool DpRollSet(long long a, long long b, float gamE, float C, float P);
	// what is over full is kept through the tone curve, the grade and the look-ahead, and bent in by DBLE+'s roll-off: needs the
	// 16-bit float texture format; the Unplugged curve (7); DBLE+ with AI per area (not EBL+). m_carry: as the running frame goes by it
	bool m_carry = false;
	bool CarryWant() const { return m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT && m_dpOn && m_dbMeasure && DpRollShot() && m_view.dpLift == 2 && m_iHdrLocalToneMappingType == 7 && m_pPSCorrection && m_bCorrToSdr && !m_bHDRPassthroughRaw; }
	// Per area too (343 films: halos -31%)
	// as a frame's own range (hi - lo, stops) gets small, as in fog, back to 4: 1 from 3 stops up, 4 at 1 stop and under
	// AI per area: that up to 1.25 stops, 0.3 from 1.75 stops up (fresh exam, 234 films: halos -10%, shimmer -5%)
	float DpEdge(float range) const { if (m_view.dpLift != 1 && m_view.dpLift != 2) return 4.0f; const float e = 1.0f - std::clamp((range - 1.0f) / 2.0f, 0.0f, 1.0f); return std::pow(4.0f, m_view.dpLift == 2 ? std::lerp(e, -0.868483f, std::clamp((range - 1.25f) / 0.5f, 0.0f, 1.0f)) : e); }
	CAiPeople m_aiPpl;   // whole people: DBLE+ only (EBL+ left alone)
	bool PplWant() const { return AiWant(); }   // EBL+ too
	bool m_pplSaid = false; std::vector<uint8_t> m_pplMap; CComPtr<ID3D11Texture2D> m_pplTex; CComPtr<ID3D11ShaderResourceView> m_pplSrv;
	CAiFaces m_ai;
	bool m_aiTried = false, m_aiOk = false, m_aiShown = false, m_aiSaid = false;
	CComPtr<ID3D11ComputeShader> m_pCSAi[5];
	CComPtr<ID3D11Buffer> m_aiBuf[5], m_aiCB, m_aiStage[8];   // [0] the shown frame's log light, squares, face; [1] [2] working; [3] its map; [4] the small picture
	CComPtr<ID3D11UnorderedAccessView> m_aiUav[5];
	CComPtr<ID3D11ShaderResourceView> m_aiSrv[5];
	long long m_aiStageKey[8] = {};
	int m_aiStageW[8] = {}, m_aiStageH[8] = {};
	ULONGLONG m_aiLogT = 0;
	bool AiSetup();
	void AiRelease();
	void AiPass(int cs, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, int out, UINT gx, UINT gy);
	void AiMeasure(const Tex2D_t* in, long long key, const CRect& rect);
	void AiCollect();
	bool AiMap(const Tex2D_t* show, long long s, const CRect& rect, float lo, float hi);
	// shape given back in the bright areas (ClipGuard.h Shape), with what is over full kept (m_carry) only
	bool m_shpTried = false, m_shpOk = false; float m_shpCeil = -1.0f, m_shpWhite = 0.0f, m_shpGam = 0.0f;
	CComPtr<ID3D11ComputeShader> m_pCSShp[5];
	CComPtr<ID3D11Buffer> m_shpBuf[5], m_shpCB;   // [0] to [3] working, [4] the map and the film's contrast table
	CComPtr<ID3D11UnorderedAccessView> m_shpUav[5];
	CComPtr<ID3D11ShaderResourceView> m_shpSrv[5];
	bool ShpSetup();
	void ShpRelease();
	bool ShpMap(const Tex2D_t* show, const CRect& rect, long long k);
	struct ShpGrade { long long key = LLONG_MIN; float g = 1.0f, toe = 0.0f, knee = 0.25f, guard = 0.85f, ro = 0.0f, hk = 0.7f; };   // the grade a held frame got (m_lastMLParams)
	ShpGrade m_shpGrade[64], m_shpGradeT;   // m_shpGradeT: the one in the table
	void ShpKeep(long long key);
	bool DlSetup();
	void DlRelease();
	void DlPass(int cs, ID3D11ShaderResourceView* in, int out, ID3D11Buffer* cb, UINT gx, UINT gy);
	void DlStats(const Tex2D_t* in, long long key, const CRect& rect);
	void DlHeld(const CRect& rect);
	void DlNumbers(const UINT* h, long long key);
	int  DlChange(long long g);
	bool DlMap(long long s, float& lo, float& hi);
	float DpAvg(long long key) const { return (key >= 0 && m_dbFlagKey[(size_t)(key & 63)] == key) ? m_dpAvgA[(size_t)(key & 63)] : -1.0f; }   // 2.242.0
	template <class I, class W> void DpBanner(I& items, W& wide) const;   // the banner's DBLE+ lines
	bool m_dbMeasure = false;   // the early measure runs (2.178.0: whenever the hold is over 12 frames with the Titan model: the banner's DBLE level is read from it)
	long long m_irDarkFrom = LLONG_MIN;   // 2.244.14: the dark run's first frame
	bool m_irOn = false, m_irClosedM = false, m_irWantLast = false, m_irShown = false, m_irWaitLogged = false;
	int  m_irDarkRun = 0, m_irBrightRun = 0, m_irBlackRun = 0;
	long long m_irOpenKey = LLONG_MIN;   // the frame the last open was decided at
	float m_irGain = 1.0f, m_irGainFrom = 1.0f, m_irGainTo = 1.0f, m_irGainOut = 1.0f;
	ULONGLONG m_irT0 = 0;
	unsigned m_irCloses = 0;
	bool  m_meterOk = false;    // 2.178.0: the banner's DBLE level comes from the early measure (the shown frame's)
	float m_meterLv = 0.0f;     // 0-1, lightly smoothed for reading
	int  IrisFlag(long long key) const { return (key >= 0 && m_dbFlagKey[(size_t)(key & 63)] == key) ? (int)m_irFlag[(size_t)(key & 63)] : 0; }
	bool DbleOffShown() const;
	CComPtr<ID3D11VertexShader> m_pVSGeo;
	CComPtr<ID3D11PixelShader> m_pPSGeo;
	// 2.157.0: lens colour fringe (lateral CA) correction, after the geometry
	CComPtr<ID3D11VertexShader> m_pVSCa;
	CComPtr<ID3D11PixelShader> m_pPSCa;
	CComPtr<ID3D11Buffer> m_pCBCa;
	CComPtr<ID3D11RasterizerState> m_pRSCa;
	CComPtr<ID3D11Texture2D> m_pCaCopy;
	CComPtr<ID3D11ShaderResourceView> m_pCaSRV;
	bool m_bCaTried = false;
	UINT m_caFrame = 0;
	bool m_bCaInGeo = false;   // 2.158.0: this frame's fringe was done in the geometry pass
	void DrawCA(ID3D11Texture2D* pBackBuffer);
	CComPtr<ID3D11Buffer> m_pCBGeo;
	CComPtr<ID3D11RasterizerState> m_pRSGeo;
	CComPtr<ID3D11Texture2D> m_pGeoCopy;
	CComPtr<ID3D11ShaderResourceView> m_pGeoSRV;
	bool m_bGeoTried = false;
	int m_anaFilm = -1;       // 2.105.2: the film the scope check belongs to (the player's count)
	int m_anaVotes = 0;       // bright frames with a scope letterbox
	bool m_anaScope = false;  // decided: scope (kept for the rest of the film)
	float m_anaWide = 0.0f;   // 2.116.0: decided: a film between 1.87 and 2.2 in a wider-letterboxed frame, its aspect
	bool m_anaStretch = false;   // 2.110.0: the lens is filling the height with a scope film now
	int m_lensNN = 0;            // 2.110.0: banner: 0 not used, 1 FSRCNNX, 2 ArtCNN, 3 not ready / failed
	Tex2D_t m_lensCrop;          // 2.110.0: the picture without its letterbox, for the neural 2x
	Tex2D_t m_mixTex;            // 2.117.0: taller but narrower (lens, 2.00 / 2.10): RAVU for the height first
	bool m_bMixBusy = false;
	bool m_anaLensOn = false;    // 2.117.0: the lens is fitting this film (scope or not)
	int m_anaSrc = 0;            // 2.117.0: how Auto decided: 0 the picture, 1 remembered, 2 Dolby Vision metadata
	int m_anaScopeVotes = 0;     // 2.117.0: a "wide" film still turns scope after 4 s of scope letterbox
	struct DvL5 { int l = 0, r = 0, t = 0, b = 0; ULONGLONG tick = 0; } m_dvL5;   // 2.117.0: Dolby Vision active area (L5)
	// 2.111.0: JointBilateral / CfL chroma upsampling (ChromaGuided.h), run before the converter
	CComPtr<ID3D11PixelShader> m_pPSCg[5];   // LR1, LR2, JB, CfL, smoothing
	int m_cgKey = -1;                        // planar | swap UV << 1, the shaders were built for
	Tex2D_t m_cgLR1, m_cgLR2, m_cgUp, m_cgOut;
	ID3D11ShaderResourceView* m_cgResult = nullptr;   // the finished chroma for t4, this frame
	bool m_cgFailed = false;   // the passes failed: fell back to Catmull-Rom (banner)
	bool m_chromaOver = false; // 2.118.1: the player's chroma choice is in force (Unplugged's kept in m_iChromaUnplugged)
	// 2.112.0: load on the banner: GPU % (NVIDIA driver), CPU % (whole PC), and the GPU time
	// each frame takes (D3D11 timestamps around the drawing, read a few frames later)
	struct LoadQ { CComPtr<ID3D11Query> dis, t0, t1; bool used = false; };
	LoadQ m_loadQ[4];
	int m_loadQi = 0;
	int m_loadGpu = -1, m_loadCpu = -1;
	int m_loadTempC = -1, m_loadFan = -1;   // 2.123.0: GPU temperature (C) and fan speed (%)
	float m_loadMs = -1.0f, m_loadMsAcc = 0.0f; int m_loadMsN = 0;
	uint64_t m_loadTick = 0, m_cpuIdle = 0, m_cpuTotal = 0;
	// 2.113.0: Lens upscale switches itself off for a film that keeps skipping frames with it
	bool m_lensNNOff = false; int m_lensBad = 0; unsigned m_dropLast = 0; int m_lensFilm = -1;
	int m_lensUpLast = -1; ULONGLONG m_lensRunSince = 0;   // 2.117.1: choosing Neural again turns it back on; only steady playback counts
	void LoadBegin();
	void LoadEnd();
	void LoadSample();
	float FrameLimitMs();
	void OutputDetail(std::vector<std::wstring>& v);
	int m_iChromaUnplugged = -1;   // Unplugged's own choice, kept while ClipGuard overrides it
	HRESULT ChromaGuidedPass();
	void ReleaseChromaGuided();
	float m_anaMeasured = 0.0f;   // 2.106.0: the film's aspect as measured from its letterbox (average of the scope votes)
	void ReadView();
	void ApplyAnamorphic();
	void DrawGeometry(ID3D11Texture2D* pBackBuffer);
	void ReleaseGeometry();
	CD3D11Lines     m_Lines;
	CD3D11Polyline  m_SyncLine;

	bool m_bExclusiveScreen = false;
	bool m_bFullScreen = false;

	int m_iVPSuperRes = SUPERRES_Disable;
	bool m_bVPUseSuperRes = false; // but it is not exactly

	bool m_bVPRTXVideoHDR = false;
	bool m_bVPUseRTXVideoHDR = false;

	bool m_bHdrPassthroughSupport             = false;
	std::atomic_bool m_bHdrDisplaySwitching   = false; // switching HDR display in progress
	bool m_bHdrDisplayModeEnabled             = false;
	bool m_bHdrAllowSwitchDisplay             = true;
	bool m_bACMEnabled                        = false;

	UINT m_srcVideoTransferFunction = 0; // need a description or rename

	// Forced input colour space for live HDMI capture (ICS_* enum in
	// IVideoRenderer.h). Auto = current behaviour (media type / resolution).
	int m_InputColorSpaceOverride = ICS_Auto;
	void ApplyInputColorSpaceOverride(); // post-SpecifyExtendedFormat override

	std::map<std::wstring, bool> m_hdrModeSavedState;
	std::map<std::wstring, bool, std::less<>> m_hdrModeStartState;

	struct HDRMetadata {
		DXGI_HDR_METADATA_HDR10 hdr10 = {};
		bool bValid = false;
	};
	HDRMetadata m_hdr10 = {};
	HDRMetadata m_lastHdr10 = {};

	UINT m_DoviMaxMasteringLuminance = 0;
	UINT m_DoviMinMasteringLuminance = 0;
	UINT m_DoviMaxContentLightLevel = 0;
	UINT m_DoviMaxFrameAverageLightLevel = 0;

	struct DoviExtensionMetadata_t {
		struct L1_t {
			uint16_t min_pq = 0;
			uint16_t max_pq = 0;
			uint16_t avg_pq = 0;
			bool present = false;

			bool operator==(const L1_t& other) const {
				return min_pq == other.min_pq && max_pq == other.max_pq && avg_pq == other.avg_pq;
			}
			bool operator!=(const L1_t& other) const {
				return !(*this == other);
			}
		};
		L1_t L1;
		L1_t L1Cached;

		struct L2_t {
			float trim_slope = 0.f;
			float trim_offset = 0.f;
			float trim_power = 0.f;
			float trim_saturation_gain = 0.f;
			float trim_chroma_weight = 0.f;
			bool present = false;
		};
		L2_t L2;
	} m_DoviExtensionMetadata;

	HMONITOR m_lastFullscreenHMonitor = nullptr;

	D3DCOLOR m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);

	// SubPic
	CComPtr<CDX11SubPicAllocator> m_pSubPicAllocator;
	bool m_bCallbackDeviceIsSet = false;
	void SetCallbackDevice();
	void UpdateSubPic();

	std::atomic_bool m_bDisplayModeChangeAfterHDRToggle = false;
	CCritSec m_HDRToggleLock;

	// Present-latency gauge (HTPC): how far the on-screen frame lags capture.
	// Anchored at the first presented frame: lag = (wallNow - wallFirst) -
	// (streamTimeNow - streamTimeFirst) — valid because the decklink stream
	// time advances 1:1 with real capture time.
	REFERENCE_TIME m_rtFirstPresent = -1;
	long long m_wallFirstPresent100ns = 0;   // GetPreciseTick() converted to 100 ns
	double m_presentLatencyMs = 0.0;

	bool m_bHDRModeChangeOutside = false;

	void FillDisplayParams();

public:
	CDX11VideoProcessor(CMpcVideoRenderer* pFilter, const Settings_t& config, HRESULT& hr);
	~CDX11VideoProcessor() override;

	int Type() override { return VP_DX11; }

	HRESULT Init(const HWND hwnd, const bool displayHdrChanged, bool* pChangeDevice = nullptr) override;
	bool Initialized();

private:
	void ReleaseVP();
	void ReleaseDevice();
	void ReleaseSwapChain();

	UINT GetPostScaleSteps();

	HRESULT CreatePShaderFromResource(ID3D11PixelShader** ppPixelShader, UINT resid);
	void SetShaderConvertColorParams();
	// perFramePush marks a re-send driven by a per-frame measurement (the auto
	// reference white, the Hable scene peak) rather than by a settings change. The
	// [SHADER-CB] readout follows it: a settings push is worth seeing in a user's
	// quiet trace, a push that fires every frame is debug-flag material.
	void SetShaderLuminanceParams(bool perFramePush = false);

	// Display calibration 3D LUT (.cube, ArgyllCMS/DisplayCAL/Resolve format).
	// Loaded into a TEXTURE3D and sampled in the final pass — the last stage
	// before quantization, which is the only correct place for a display
	// correction: after tone mapping, after the ML grade, after scaling.
	// An empty path unloads and returns S_OK; a missing/corrupt file returns E_FAIL
	// so the caller can tell "cleared" from "failed to load".
	HRESULT LoadCubeLut(const char* utf8Path) override;
	// 0 = off, 1 = gamma only, 2 = greyscale, 3 = full 3D. Separate from the load
	// so the user can A/B the modes without re-parsing the file.
	void SetCubeLutMode(int mode) override { m_iCubeLutMode = mode; }

	void SetHDR10ShaderParams(float, float, float, float, float, int);
	void SetDolbyVisionDynamicParams();

	// Picks and creates the correction (converter) shader from the CURRENT source
	// format and settings. Extracted from InitMediaType so a live settings change
	// can re-run just the selection: bConvertToSdr decides WHICH shader is built
	// rather than being a constant it feeds, so it cannot be pushed as a uniform.
	void UpdateCorrectionShader();

	// Rebuilds m_pToneLut from the current scene statistics. Cheap (1024 entries,
	// one 4 KB upload) and only runs when the statistics actually moved, so it is
	// safe to call every frame from SetMLParams().
	void UpdateToneLut();
	// True when the experimental mapper is selected AND has parameters ready, i.e.
	// the converter must take the LUT branch. Single source of truth for the
	// C++-side enable, so the cbuffer flag and the shader branch cannot disagree.
	// The correction this frame selects: PQ -> SDR. ONE predicate, because it now
	// decides the extractor's luma domain, the ML passes' input domain, and which
	// shader SetShaderLuminanceParams feeds.
	bool IsPqToSdrSelected() const;
	// 2.58.0: the picture reaching the correction pass is PQ (HDR10, or Dolby Vision rebuilt to PQ).
	bool SrcIsPq() const;

	// Which luma domain each consumer's texture is actually in. TWO predicates,
	// deliberately — they read DIFFERENT textures, and one flag cannot be right
	// for both.
	//
	//   MLFeatureDomainIsPq(): ExtractMLFeatures reads m_TexConvertOutput, the
	//     PRE-correction texture, so its domain depends only on the SOURCE. Keying
	//     it off m_bConvertToSdr was a bug: with Convert to SDR off the texture is
	//     still PQ but the flag said otherwise, and the extractor applied
	//     SdrGammaToPQ on top of values that were already PQ. Measured on a static
	//     frame it reported feat0 = 0.3161 where SdrGammaToPQ(0.3855) = 0.31575 —
	//     the double remap, to 0.1%. The Auto model then predicted gamma 1.4816
	//     against 1.4446 for the identical frame, so the grade ran wrong numbers.
	//
	//   MLInputIsPq(): the ML passes read pInputTexture, the POST-correction
	//     texture, so PQ survives only when the correction did not convert to SDR.
	bool MLFeatureDomainIsPq() const;
	bool MLInputIsPq() const;

	bool ToneLutActive() const {
		// The REFERENCE and GT7 curves outrank the experimental mapper in the shader,
		// so the LUT must not be built (or uploaded, or flagged in the cbuffer) while
		// either is selected — otherwise the shader and this predicate disagree about
		// which branch is live, and the "toneMap: active=" readout lies. GT7 was added
		// to this test for the same reason REFERENCE was: an explicit curve selection
		// must not be silently replaced by a different axis.
		return m_iHdrLocalToneMappingType != TONE_CURVE_REFERENCE
			&& m_iHdrLocalToneMappingType != TONE_CURVE_GT7
			&& m_iHdrLocalToneMappingType != TONE_CURVE_GT7_ADAPT
			&& m_iExperimentalToneMapper != 0 && m_bToneLutReady && m_pToneLutSRV != nullptr;
	}

	// True when the per-frame scene statistics are needed — by the Zion grade, by
	// AUTO mode warming up, or by the experimental tone mapper.
	//
	// This is deliberately ONE predicate rather than a condition repeated at each
	// site. It used to be three separate conditions that had to agree, and they
	// did not: the latch recording "a convert output exists" was gated on the Zion
	// grade alone, so selecting the tone mapper with the grade off left the
	// extractor never running, the features at zero, and the mapper permanently
	// inactive — a setting that is applied, reported back, and does nothing.
	// The per-frame scene statistics (maxscl / avg → the measured peak) are now
	// computed UNCONDITIONALLY, not only when the Zion grade or the spline wants
	// them. The measured peak/avg feed GT7 and any future consumer regardless of
	// which tone curve is selected; gating them on the consumer left them at 0
	// exactly when they were most needed (e.g. metadata-less DV, or GT7 with the
	// grade off). The CONSUMERS stay separately gated: the grade passes on
	// m_bMLActive, the spline LUT build on expTm (UpdateToneLut self-gates).
	// Cost: one GPU->CPU readback per frame, always.
	bool MLStatsNeeded() const {
		return true;
	}

	void UpdateMLActive();
	void SetMLParams();
	// Derive the Dynamic & Auto curve's three parameters from the scene-locked source
	// statistics and the house targets. Called from the anchor block, after the scene
	// state machine has decided — so it inherits the cut detection and the lock rather
	// than needing its own, which is the whole reason the curve does not pump.
	void SolveDynamicAutoCurve();
	void ExtractMLFeatures();
	void UpdateMLBarsFromDetected();
	void CreateMLTextures();
	void InitMLResources();
	std::wstring GetMLModelPath(const wchar_t* fileName);
	void InitMLDebug();
	void LogMLFrame();
	void LogMLFrameStats(const Tex2D_t& src, const wchar_t* tag);
	std::wstring GetMLModuleDir();

	HRESULT SetShaderDoviCurvesPoly();
	HRESULT SetShaderDoviCurves();

	void UpdateTexParams(int cdepth);
	void UpdateRenderRect();
	void UpdateScalingStrings();

	void CalcStatsParams() override;

	HRESULT MemCopyToTexSrcVideo(const BYTE* srcData, const int srcPitch);

	bool Preferred10BitOutput() {
		return m_DisplayBitsPerChannel >= 10 && (m_InternalTexFmt == DXGI_FORMAT_R10G10B10A2_UNORM || m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
	}

	bool HandleHDRToggle();
	bool ToggleHDR(const DisplayConfig_t& displayConfig, const bool bEnableAdvancedColor);

public:
	HRESULT SetDevice(ID3D11Device *pDevice, ID3D11DeviceContext *pContext);
	HRESULT InitSwapChain(bool bWindowChanged);

	BOOL VerifyMediaType(const CMediaType* pmt) override;
	BOOL InitMediaType(const CMediaType* pmt) override;

	HRESULT InitializeD3D11VP(const FmtConvParams_t& params, const UINT width, const UINT height, const CMediaType* pmt);
	HRESULT InitializeTexVP(const FmtConvParams_t& params, const UINT width, const UINT height);
	void UpdatFrameProperties(); // use this after receiving modified frame from hardware decoder

	BOOL GetAlignmentSize(const CMediaType& mt, SIZE& Size) override;

	HRESULT ProcessSample(IMediaSample* pSample) override;
	HRESULT CopySample(IMediaSample* pSample);
	// Render: 1 - render first fied or progressive frame, 2 - render second fied, 0 or other - forced repeat of render.
	HRESULT Render(int field, const REFERENCE_TIME frameStartTime) override;
	HRESULT FillBlack() override;

	void SetVideoRect(const CRect& videoRect)      override;
	HRESULT SetWindowRect(const CRect& windowRect) override;
	HRESULT Reset(bool bDisplayModeChange) override;
	bool IsInit() const override { return m_bHdrDisplaySwitching; }

	HRESULT GetCurentImage(long *pDIBImage) override;
	HRESULT GetDisplayedImage(BYTE **ppDib, unsigned* pSize) override;
	HRESULT GetVPInfo(std::wstring& str) override;

	// Settings
	void Configure(const Settings_t& config) override;

	void SetRotation(int value) override;
	void SetStereo3dTransform(int value) override;
	void GetMLStats(std::wstring& str) override;
	void GetRenderStats(::RenderStats_t& stats) override;

	void Flush() override;

	void ClearPreScaleShaders() override;
	void ClearPostScaleShaders() override;

	HRESULT AddPreScaleShader(const std::wstring& name, const std::string& srcCode) override;
	HRESULT AddPostScaleShader(const std::wstring& name, const std::string& srcCode) override;

	// Non-linear stretch (engine-owned custom pass) changes the geometry the
	// micro-contrast step should see. When this is on, MC is drawn AFTER the
	// custom post-scale chain instead of inside the grade block: its halo radius
	// then lives in final geometry instead of being magnified by the warp, and it
	// runs on the cropped picture (no black bands under the kernel). It is DRAWN
	// ONCE either way - this is a relocation, not a second pass, so the post-scale
	// ring step count is unchanged.
	void SetMLPostWarpMC(bool on) override { m_bMLPostWarpMC = on; }
	bool GetMLPostWarpMC() const { return m_bMLPostWarpMC; }

	ISubPicAllocator* GetSubPicAllocator() override;

	void SwitchFullScreen(bool set) override;

private:
	void UpdateTexures();
	void UpdatePostScaleTexures();
	void UpdateUpscalingShaders();
	void UpdateDownscalingShaders();
	HRESULT UpdateConvertColorShader();
	void UpdateBitmapShader();

	HRESULT D3D11VPPass(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second);
	HRESULT ConvertColorPass(ID3D11Texture2D* pRenderTarget);
	HRESULT ResizeShaderPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const int rotation);
	HRESULT FinalPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect);

	void DrawSubtitles(ID3D11Texture2D* pRenderTarget);
	HRESULT Process(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second);

	// One micro-contrast draw, with the skin LUT (t1) and semseg mask (t2) bound
	// for this pass only. Shared by the in-grade position and the post-warp
	// position so the two can never drift apart.
	HRESULT DrawMLMicroContrast(Tex2D_t* pInput, ID3D11Texture2D* pRenderTarget, const CRect& rect);

	HRESULT AlphaBlt(ID3D11ShaderResourceView* pShaderResource, ID3D11Texture2D* pRenderTarget,
					 ID3D11Buffer* pVertexBuffer, D3D11_VIEWPORT* pViewPort,
					 ID3D11SamplerState* pSampler);
	HRESULT TextureCopyRect(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
							const CRect& srcRect, const CRect& destRect,
							ID3D11PixelShader* pPixelShader, ID3D11Buffer* pConstantBuffer,
							const int iRotation, const bool bFlip,
							ID3D11SamplerState* pSampler = nullptr);   // null = point (bit-exact copy)

	// DELIVERED-frame instrument: downsample a frame boundary into its 256x144 cache
	// (draw time, debug-gated), and reduce both caches into [DELIVERED] log lines
	// (scene rate). See BuildRenderedLumaStats.
	void DownsampleDelivered(const Tex2D_t& src, ID3D11Texture2D* dst);
	void ReadDeliveredStats(unsigned long long frame);

	HRESULT TextureResizeShader(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
								const CRect& srcRect, const CRect& destRect,
								ID3D11PixelShader* pPixelShader,
								const int iRotation, const bool bFlip);

	void UpdateStatsPresent();
	void UpdateStatsStatic() override;
	//void UpdateStatsPostProc();
	HRESULT DrawStats(ID3D11Texture2D* pRenderTarget);
	void DrawClipGuardOverlay(ID3D11Texture2D* pRenderTarget);

public:
	// IMFVideoProcessor
	STDMETHODIMP SetProcAmpValues(DWORD dwFlags, DXVA2_ProcAmpValues *pValues) override;

	// IMFVideoMixerBitmap
	STDMETHODIMP SetAlphaBitmap(const MFVideoAlphaBitmap *pBmpParms) override;
	STDMETHODIMP UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams *pBmpParms) override;
};
