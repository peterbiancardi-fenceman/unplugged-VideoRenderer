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

#include "stdafx.h"
#include <uuids.h>
#include <Mferror.h>
#include <Mfidl.h>
#include <optional>
#include <mmsystem.h>   // 2.136.0: timeBeginPeriod (frame lock)
#include <limits>
#include <algorithm>
#include "Helper.h"
#include "Times.h"
#include "resource.h"
#include "VideoRenderer.h"
#include "../Include/Version.h"
#include "CubeText.h"
#include "DX11VideoProcessor.h"
#include "../Include/ID3DVideoMemoryConfiguration.h"
#include "Shaders.h"
#include "Depth.h"
#include "Bitrate.h"   // 2.107.0
#include "ChromaGuided.h"   // 2.111.0
#include "FelFilter.h"      // 2.133.0
#include "Utils/CPUInfo.h"

#include <dxgi1_6.h>

#include "../external/minhook/include/MinHook.h"

bool g_bPresent = false;
bool g_bCreateSwapChain = false;
HWND g_hWnd = nullptr;

typedef BOOL(WINAPI* pSetWindowPos)(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags);

pSetWindowPos pOrigSetWindowPosDX11 = nullptr;
static BOOL WINAPI pNewSetWindowPosDX11(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags)
{
	if (g_bPresent && g_hWnd == hWnd) {
		DLog(L"call SetWindowPos() function during Present()");
		uFlags |= SWP_ASYNCWINDOWPOS;
	}
	return pOrigSetWindowPosDX11(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

typedef LONG(WINAPI* pSetWindowLongA)(
	_In_ HWND hWnd,
	_In_ int nIndex,
	_In_ LONG dwNewLong);

pSetWindowLongA pOrigSetWindowLongADX11 = nullptr;
static LONG WINAPI pNewSetWindowLongADX11(
	_In_ HWND hWnd,
	_In_ int nIndex,
	_In_ LONG dwNewLong)
{
	if (g_bCreateSwapChain && g_hWnd == hWnd) {
		DLog(L"Blocking call SetWindowLongA() function during create fullscreen swap chain");
		return 0L;
	}
	return pOrigSetWindowLongADX11(hWnd, nIndex, dwNewLong);
}

template <typename T>
inline bool HookFunc(T** ppSystemFunction, PVOID pHookFunction)
{
	return MH_CreateHook(*ppSystemFunction, pHookFunction, reinterpret_cast<LPVOID*>(ppSystemFunction)) == MH_OK;
}

static const ScalingShaderResId s_Upscaling11ResIDs[UPSCALE_COUNT] = {
	{0,                            0,                            L"Nearest-neighbor"  },
	{IDF_PS_11_INTERP_MITCHELL4_X, IDF_PS_11_INTERP_MITCHELL4_Y, L"Mitchell-Netravali"},
	{IDF_PS_11_INTERP_CATMULL4_X,  IDF_PS_11_INTERP_CATMULL4_Y,  L"Catmull-Rom"       },
	{IDF_PS_11_INTERP_LANCZOS2_X,  IDF_PS_11_INTERP_LANCZOS2_Y,  L"Lanczos2"          },
	{IDF_PS_11_INTERP_LANCZOS3_X,  IDF_PS_11_INTERP_LANCZOS3_Y,  L"Lanczos3"          },
	{IDF_PS_11_INTERP_JINC2,       IDF_PS_11_INTERP_JINC2,       L"Jinc2m"            },
};

static const ScalingShaderResId s_Downscaling11ResIDs[DOWNSCALE_COUNT] = {
	{IDF_PS_11_CONVOL_BOX_X,       IDF_PS_11_CONVOL_BOX_Y,       L"Box"          },
	{IDF_PS_11_CONVOL_BILINEAR_X,  IDF_PS_11_CONVOL_BILINEAR_Y,  L"Bilinear"     },
	{IDF_PS_11_CONVOL_HAMMING_X,   IDF_PS_11_CONVOL_HAMMING_Y,   L"Hamming"      },
	{IDF_PS_11_CONVOL_BICUBIC05_X, IDF_PS_11_CONVOL_BICUBIC05_Y, L"Bicubic"      },
	{IDF_PS_11_CONVOL_BICUBIC15_X, IDF_PS_11_CONVOL_BICUBIC15_Y, L"Bicubic sharp"},
	{IDF_PS_11_CONVOL_LANCZOS_X,   IDF_PS_11_CONVOL_LANCZOS_Y,   L"Lanczos"      }
};

const UINT dither_size = 32;

struct VERTEX {
	DirectX::XMFLOAT3 Pos;
	DirectX::XMFLOAT2 TexCoord;
};

struct PS_EXTSHADER_CONSTANTS {
	DirectX::XMFLOAT2 pxy; // pixel size in normalized coordinates
	DirectX::XMFLOAT2 wh;  // width and height of texture
	uint32_t counter;      // rendered frame counter
	float clock;           // some time in seconds
	float reserved1;
	float reserved2;
};

static_assert(sizeof(PS_EXTSHADER_CONSTANTS) % 16 == 0);

static void FillVertices(VERTEX (&Vertices)[4], const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	const float src_dx = 1.0f / srcW;
	const float src_dy = 1.0f / srcH;
	float src_l = src_dx * srcRect.left;
	float src_r = src_dx * srcRect.right;
	const float src_t = src_dy * srcRect.top;
	const float src_b = src_dy * srcRect.bottom;

	POINT points[4];
	switch (iRotation) {
	case 90:
		points[0] = { -1, +1 };
		points[1] = { +1, +1 };
		points[2] = { -1, -1 };
		points[3] = { +1, -1 };
		break;
	case 180:
		points[0] = { +1, +1 };
		points[1] = { +1, -1 };
		points[2] = { -1, +1 };
		points[3] = { -1, -1 };
		break;
	case 270:
		points[0] = { +1, -1 };
		points[1] = { -1, -1 };
		points[2] = { +1, +1 };
		points[3] = { -1, +1 };
		break;
	default:
		points[0] = { -1, -1 };
		points[1] = { -1, +1 };
		points[2] = { +1, -1 };
		points[3] = { +1, +1 };
	}

	if (bFlip) {
		std::swap(src_l, src_r);
	}

	// Vertices for drawing whole texture
	// 2 ___4
	//  |\ |
	// 1|_\|3
	Vertices[0] = { {(float)points[0].x, (float)points[0].y, 0}, {src_l, src_b} };
	Vertices[1] = { {(float)points[1].x, (float)points[1].y, 0}, {src_l, src_t} };
	Vertices[2] = { {(float)points[2].x, (float)points[2].y, 0}, {src_r, src_b} };
	Vertices[3] = { {(float)points[3].x, (float)points[3].y, 0}, {src_r, src_t} };
}

static HRESULT CreateVertexBuffer(ID3D11Device* pDevice, ID3D11Buffer** ppVertexBuffer,
	const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	ASSERT(ppVertexBuffer);
	ASSERT(*ppVertexBuffer == nullptr);

	VERTEX Vertices[4];
	FillVertices(Vertices, srcW, srcH, srcRect, iRotation, bFlip);

	D3D11_BUFFER_DESC BufferDesc = { sizeof(Vertices), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
	D3D11_SUBRESOURCE_DATA InitData = { Vertices, 0, 0 };

	HRESULT hr = pDevice->CreateBuffer(&BufferDesc, &InitData, ppVertexBuffer);
	DLogIf(FAILED(hr), L"CreateVertexBuffer() : CreateBuffer() failed with error {}", HR2Str(hr));

	return hr;
}

static HRESULT FillVertexBuffer(ID3D11DeviceContext* pDeviceContext, ID3D11Buffer* pVertexBuffer,
	const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	ASSERT(pVertexBuffer);

	VERTEX Vertices[4];
	FillVertices(Vertices, srcW, srcH, srcRect, iRotation, bFlip);

	D3D11_MAPPED_SUBRESOURCE mr;
	HRESULT hr = pDeviceContext->Map(pVertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"FillVertexBuffer() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &Vertices, sizeof(Vertices));
	pDeviceContext->Unmap(pVertexBuffer, 0);

	return hr;
}

static void TextureBlt11(
	ID3D11DeviceContext* pDeviceContext,
	ID3D11RenderTargetView* pRenderTargetView, D3D11_VIEWPORT& viewport,
	ID3D11InputLayout* pInputLayout,
	ID3D11VertexShader* pVertexShader,
	ID3D11PixelShader* pPixelShader,
	ID3D11ShaderResourceView* pShaderResourceViews,
	ID3D11SamplerState* pSampler,
	ID3D11Buffer* pConstantBuffer,
	ID3D11Buffer* pVertexBuffer)
{
	ASSERT(pDeviceContext);
	ASSERT(pRenderTargetView);
	ASSERT(pShaderResourceViews);

	const UINT Stride = sizeof(VERTEX);
	const UINT Offset = 0;

	// Set resources
	pDeviceContext->IASetInputLayout(pInputLayout);
	pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
	pDeviceContext->RSSetViewports(1, &viewport);
	pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
	pDeviceContext->VSSetShader(pVertexShader, nullptr, 0);
	pDeviceContext->PSSetShader(pPixelShader, nullptr, 0);
	pDeviceContext->PSSetShaderResources(0, 1, &pShaderResourceViews);
	pDeviceContext->PSSetSamplers(0, 1, &pSampler);
	pDeviceContext->PSSetConstantBuffers(0, 1, &pConstantBuffer);
	pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	pDeviceContext->IASetVertexBuffers(0, 1, &pVertexBuffer, &Stride, &Offset);

	// Draw textured quad onto render target
	pDeviceContext->Draw(4, 0);

	ID3D11ShaderResourceView* views[1] = {};
	pDeviceContext->PSSetShaderResources(0, 1, views);
}

//
// CDX11VideoProcessor
//

HRESULT CDX11VideoProcessor::AlphaBlt(
	ID3D11ShaderResourceView* pShaderResource,
	ID3D11Texture2D* pRenderTarget,
	ID3D11Buffer* pVertexBuffer,
	D3D11_VIEWPORT* pViewPort,
	ID3D11SamplerState* pSampler)
{
	ID3D11RenderTargetView* pRenderTargetView;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);

	if (S_OK == hr) {
		UINT Stride = sizeof(VERTEX);
		UINT Offset = 0;

		// Set resources
		m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
		m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
		m_pDeviceContext->RSSetViewports(1, pViewPort);
		m_pDeviceContext->OMSetBlendState(m_pAlphaBlendState, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
		m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
		m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
		m_pDeviceContext->PSSetShaderResources(0, 1, &pShaderResource);
		m_pDeviceContext->PSSetSamplers(0, 1, &pSampler);
		m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		m_pDeviceContext->IASetVertexBuffers(0, 1, &pVertexBuffer, &Stride, &Offset);

		// Draw textured quad onto render target
		m_pDeviceContext->Draw(4, 0);

		pRenderTargetView->Release();
	}
	DLogIf(FAILED(hr), L"AlphaBlt() : CreateRenderTargetView() failed with error {}", HR2Str(hr));

	return hr;
}

HRESULT CDX11VideoProcessor::TextureCopyRect(
	const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
	const CRect& srcRect, const CRect& destRect,
	ID3D11PixelShader* pPixelShader, ID3D11Buffer* pConstantBuffer,
	const int iRotation, const bool bFlip,
	ID3D11SamplerState* pSampler)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"TextureCopyRect() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, iRotation, bFlip);
	if (FAILED(hr)) {
		return hr;
	}

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)destRect.left;
	VP.TopLeftY = (FLOAT)destRect.top;
	VP.Width    = (FLOAT)destRect.Width();
	VP.Height   = (FLOAT)destRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, pPixelShader, Tex.pShaderResource, pSampler ? pSampler : m_pSamplerPoint.p, pConstantBuffer, m_pVertexBuffer);

	return hr;
}

HRESULT CDX11VideoProcessor::TextureResizeShader(
	const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
	const CRect& srcRect, const CRect& dstRect,
	ID3D11PixelShader* pPixelShader,
	const int iRotation, const bool bFlip)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::TextureResizeShader() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, iRotation, bFlip);
	if (FAILED(hr)) {
		return hr;
	}

	const FLOAT constants[][4] = {
		{(float)Tex.desc.Width, (float)Tex.desc.Height, 1.0f / Tex.desc.Width, 1.0f / Tex.desc.Height},
		{(float)srcRect.Width() / dstRect.Width(), (float)srcRect.Height() / dstRect.Height(), 0, 0}
	};

	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pResizeShaderConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::TextureResizeShader() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pResizeShaderConstantBuffer, 0);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)dstRect.left;
	VP.TopLeftY = (FLOAT)dstRect.top;
	VP.Width = (FLOAT)dstRect.Width();
	VP.Height = (FLOAT)dstRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, pPixelShader, Tex.pShaderResource, m_pSamplerPoint, m_pResizeShaderConstantBuffer, m_pVertexBuffer);

	return hr;
}

// CDX11VideoProcessor

CDX11VideoProcessor::CDX11VideoProcessor(CMpcVideoRenderer* pFilter, const Settings_t& config, HRESULT& hr)
	: CVideoProcessor(pFilter)
{
	m_bShowStats           = config.bShowStats;
	m_iResizeStats         = config.iResizeStats;
	m_iTexFormat           = config.iTexFormat;
	m_VPFormats            = config.VPFmts;
	m_iVPDeinterlacing     = config.iVPDeinterlacing;
	m_bDeintDouble         = config.bDeintDouble;
	m_bVPScaling           = config.bVPScaling;
	m_iVPSuperRes          = config.iVPSuperRes;
	m_bVPRTXVideoHDR       = config.bVPRTXVideoHDR;
	m_iChromaScaling       = config.iChromaScaling;
	m_iUpscaling           = config.iUpscaling;
	m_iDownscaling         = config.iDownscaling;
	m_bInterpolateAt50pct  = config.bInterpolateAt50pct;
	m_bUseDither           = config.bUseDither;
	m_bDeintBlend          = config.bDeintBlend;
	m_iSwapEffect          = config.iSwapEffect;
	m_bVBlankBeforePresent = config.bVBlankBeforePresent;
	m_bAdjustPresentTime   = config.bAdjustPresentTime;
	m_bHdrPreferDoVi       = config.bHdrPreferDoVi;
	m_bHdrPassthrough      = config.bHdrPassthrough;
	m_bHdrLocalToneMapping = config.bHdrLocalToneMapping;
	m_iHdrLocalToneMappingType = config.iHdrLocalToneMappingType;
	m_iHdrDisplayMaxNits   = config.iHdrDisplayMaxNits;
	m_bHDRPassthroughRaw   = config.bHDRPassthroughRaw;
	m_iHdrToggleDisplay    = config.iHdrToggleDisplay;
	m_iHdrOsdBrightness    = config.iHdrOsdBrightness;
	m_bConvertToSdr        = config.bConvertToSdr;
	m_iSDRDisplayNits      = config.iSDRDisplayNits;
	m_fHdrDisplayMinNits   = config.fHdrDisplayMinNits;
	m_fHdrTitlePeakNits    = config.fHdrTitlePeakNits;
	m_fHdrHableKnee        = config.fHdrHableKnee;

	m_bML                   = config.bMLEnabled;
	m_iMLMode               = config.iMLMode;
	m_fMLGamma              = config.fMLGamma;
	m_fMLShadow             = config.fMLShadow;
	m_fMLShadowDehaze       = config.fMLShadowDehaze;
	m_fMLHighlight          = config.fMLHighlight;
	m_fMLHighlightRolloffCtrl = config.fMLHighlightRolloffCtrl;
	m_fMLGammaTopUp         = config.fMLGammaTopUp;
	m_bMLDebugCopy          = config.bMLDebugCopy;
	m_bMLDebug              = config.bMLDebugLog;
	mpcvr::SetTraceVerbose(m_bMLDebug);   // ONE flag: the CSV and the per-frame trace
	if (m_pFaceDetect) m_pFaceDetect->SetLogEnabled(m_bMLDebug);   // per-frame face lines follow the flag
	if (m_pSkySeg)     m_pSkySeg->SetLogEnabled(m_bMLDebug);       // .. and sky seg
	m_bMLShadowDebugVis    = config.bMLShadowDebugVis;
	m_bMLContrastDebugVis  = config.bMLContrastDebugVis;
	m_bSkyEnabled          = config.bMLSkyEnabled;
	m_bSkyDebugVis         = config.bMLSkyDebugVis;
	m_fMLSkyStrength      = config.fMLSkyStrength;
	m_bPersonEnabled       = config.bMLPersonEnabled;
	m_fPersonStrength      = config.fMLPersonStrength;
	m_bPersonDebugVis      = config.bMLPersonDebugVis;
	m_fMLShadowZoneCeil    = config.fMLShadowZoneCeil;
	m_fMLShadowSkinProtect = config.fMLShadowSkinProtect;
	m_fMLShadowRatioCap    = config.fMLShadowRatioCap;
	m_bMLContrastEnabled   = config.bMLContrastEnabled;
	m_fMLContrast          = config.fMLContrast;
	m_fMLContrastZoneLo    = config.fMLContrastZoneLo;
	m_fMLContrastSkinProtect = config.fMLContrastSkinProtect;
	m_fMLContrastRatioCap  = config.fMLContrastRatioCap;
	m_bMLHuntEnabled        = config.bMLHuntEnabled;
	m_fMLHunt               = config.fMLHunt;
	m_bMLChromaEnabled      = config.bMLChromaEnabled;
	m_fMLChromaNeutral      = config.fMLChromaNeutral;
	m_fMLChromaFire         = config.fMLChromaFire;
	m_fMLChromaKnee         = config.fMLChromaKnee;
	m_fMLChromaSkinProtect  = config.fMLChromaSkinProtect;
	m_fMLHiDesat            = std::clamp(config.fMLHiDesat, 0.0f, 1.0f);
	m_bMLBarsEnabled        = config.bMLBars;
	m_bMLBarsHighlight      = config.bMLBarsHighlight;
	// {} not %d: printf specifiers are literal text to std::format, and the three values
	// this line exists to report (including sizeof(Settings_t), the ABI-parity check) were
	// never being printed. See Configure() for the same defect and why it matters.
	DLog(L"CDX11VideoProcessor() BARS init: bMLBars={} bMLBarsHighlight={} sizeof(Settings_t)={}",
		(int)config.bMLBars, (int)config.bMLBarsHighlight, sizeof(Settings_t));

	m_nCurrentAdapter = -1;

	hr = CreateDXGIFactory1(IID_IDXGIFactory1, (void**)&m_pDXGIFactory1);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CDX11VideoProcessor() : CreateDXGIFactory1() failed with error {}", HR2Str(hr));
		return;
	}

	// set default ProcAmp ranges and values
	SetDefaultDXVA2ProcAmpRanges(m_DXVA2ProcAmpRanges);
	SetDefaultDXVA2ProcAmpValues(m_DXVA2ProcAmpValues);

	pOrigSetWindowPosDX11 = SetWindowPos;
	auto ret = HookFunc(&pOrigSetWindowPosDX11, pNewSetWindowPosDX11);
	DLogIf(!ret, L"CDX11VideoProcessor::CDX11VideoProcessor() : hook for SetWindowPos() fail");

	pOrigSetWindowLongADX11 = SetWindowLongA;
	ret = HookFunc(&pOrigSetWindowLongADX11, pNewSetWindowLongADX11);
	DLogIf(!ret, L"CDX11VideoProcessor::CDX11VideoProcessor() : hook for SetWindowLongA() fail");

	MH_EnableHook(MH_ALL_HOOKS);

	if (RifeSetUp()) {   // the player has RIFE on: loaded from here, not at the first frame
		if (HANDLE hv = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\ClipGuard_view_v1")) {
			if (const void* p = MapViewOfFile(hv, FILE_MAP_READ, 0, 0, sizeof(ViewShared))) {
				ViewShared vs;
				memcpy(&vs, p, sizeof(vs));
				if (vs.magic == 0x56574543 && vs.rife >= 1) m_rife.Preload();
				UnmapViewOfFile(p);
			}
			CloseHandle(hv);
		}
	}

	// ML log file: always open at construction so every init step is captured.
	// The m_bMLDebug flag gates per-frame verbosity, not file existence.
	{
		wchar_t logPath[MAX_PATH] = {};
		swprintf_s(logPath, L"%s\\ml_debug.csv", GetMLModuleDir().c_str());
		if (_wfopen_s(&m_pMLDebugFile, logPath, L"a") != 0 || !m_pMLDebugFile) {
			wchar_t temp[MAX_PATH] = {};
			GetTempPathW(MAX_PATH, temp);
			swprintf_s(logPath, L"%smpcvr_ml_debug.csv", temp);
			_wfopen_s(&m_pMLDebugFile, logPath, L"a");
		}
		if (m_pMLDebugFile) {
			if (fseek(m_pMLDebugFile, 0, SEEK_END) == 0 && ftell(m_pMLDebugFile) == 0) {
				fwprintf(m_pMLDebugFile, L"# ml_debug.csv â€” MPCVR ML diagnostic log\n");
			}
			fwprintf(m_pMLDebugFile, L"# init (bMLEnabled=%d bMLDebug=%d)\n", (int)m_bML, (int)m_bMLDebug);
				fwprintf(m_pMLDebugFile, L"# BUILD ZION-PIPE tag=skyMC-decouple-v3 person=perFrame skyMaxCad=5 personModel=yolo26n-seg_op21\n");
				fflush(m_pMLDebugFile);
		}
	}

	// Deterministic ML init: load all models and face detection at construction
	// time. No lazy/deferred loading â€” the .ax pays the cost upfront so that
	// enabling ML grade or switching video processors incurs zero delay.
	m_bMLModelLoadTried = true;
	m_bMLGammaModelLoaded     = m_MLGammaModel.Load(GetMLModelPath(L"xgb_gamma_model.plxgb").c_str());
	m_bMLShadowModelLoaded    = m_MLShadowModel.Load(GetMLModelPath(L"xgb_shadow_recovery.plxgb").c_str());
	m_bMLHighlightModelLoaded = m_MLHighlightModel.Load(GetMLModelPath(L"xgb_highlight_rolloff.plxgb").c_str());
	// ClipGuard 2.256.0: the twelve Gen 2 files, from the same folder. Not there or not all loaded: Gen 1 stays in use whatever the
	// player's row says (told once in laser.log when Gen 2 is asked for).
	m_mlGen2.Load(GetMLModelPath(L""));
	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"INIT_MODELS gamma=%s shadow=%s highlight=%s\n",
			(m_bMLGammaModelLoaded ? L"ok" : L"missing"),
			(m_bMLShadowModelLoaded ? L"ok" : L"missing"),
			(m_bMLHighlightModelLoaded ? L"ok" : L"missing"));
		fflush(m_pMLDebugFile);
	}
	EXECUTE_ASSERT(m_bMLGammaModelLoaded);
	EXECUTE_ASSERT(m_bMLShadowModelLoaded);
	EXECUTE_ASSERT(m_bMLHighlightModelLoaded);

	// Face detection (YuNet) DISABLED â€” person instance masks replace it. The
	// member stays NULL so every guarded block is inert; re-enable by restoring
	// these lines and un-#if-0'ing the detect block in ExtractMLFeatures.
#if 0
	m_pFaceDetect = std::make_unique<CFaceDetect>();
	m_pFaceDetect->SetLogFile(m_pMLDebugFile);
	HRESULT hrFace = m_pFaceDetect->Init(GetMLModelPath(L"face_detection_yunet.onnx"));
	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"INIT_FACE hr=0x%08X ready=%d err=%s\n",
			(unsigned)hrFace, (int)m_pFaceDetect->IsReady(),
			m_pFaceDetect->GetLastError().c_str());
		fflush(m_pMLDebugFile);
	}
	EXECUTE_ASSERT(SUCCEEDED(hrFace) && m_pFaceDetect->IsReady());
#endif

	m_pSkySeg = std::make_unique<CSkySeg>();
	m_pSkySeg->SetLogFile(m_pMLDebugFile);
	m_pSkySeg->SetLogEnabled(m_bMLDebug);
	HRESULT hrSky = m_pSkySeg->Init(GetMLModelPath(L"yolo26n-sem.onnx"));
	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"INIT_SKY hr=0x%08X ready=%d err=%s\n",
			(unsigned)hrSky, (int)m_pSkySeg->IsReady(),
			m_pSkySeg->GetLastError().c_str());
		fflush(m_pMLDebugFile);
	}
	// Sky seg is optional â€” do not hard-fail the filter if the model is missing.
	if (FAILED(hrSky) && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"INIT_SKY disabled (model load failed)\n");
		fflush(m_pMLDebugFile);
	}

	// Person instance segmentation (yolo26n-seg, COCO class 0) â€” the continuity
	// layer for skin protection. Ships re-stamped to opset 21 (the raw export is
	// opset 22, rejected by the bundled ORT 1.21). Optional like sky.
	m_pPersonSeg = std::make_unique<CPersonSeg>();
	m_pPersonSeg->SetLogFile(m_pMLDebugFile);
	m_pPersonSeg->SetLogEnabled(m_bMLDebug);
	HRESULT hrPerson = m_pPersonSeg->Init(GetMLModelPath(L"yolo26n-seg_op21.onnx"));
	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"INIT_PERSON hr=0x%08X ready=%d err=%s\n",
			(unsigned)hrPerson, (int)m_pPersonSeg->IsReady(),
			m_pPersonSeg->GetLastError().c_str());
		fflush(m_pMLDebugFile);
	}
	if (FAILED(hrPerson) && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"INIT_PERSON disabled (model load failed)\n");
		fflush(m_pMLDebugFile);
	}

	CComPtr<IDXGIAdapter> pDXGIAdapter;
	for (UINT adapter = 0; m_pDXGIFactory1->EnumAdapters(adapter, &pDXGIAdapter) != DXGI_ERROR_NOT_FOUND; ++adapter) {
		CComPtr<IDXGIOutput> pDXGIOutput;
		for (UINT output = 0; pDXGIAdapter->EnumOutputs(output, &pDXGIOutput) != DXGI_ERROR_NOT_FOUND; ++output) {
			DXGI_OUTPUT_DESC desc{};
			if (SUCCEEDED(pDXGIOutput->GetDesc(&desc))) {
				DisplayConfig_t displayConfig = {};
				if (GetDisplayConfig(desc.DeviceName, displayConfig)) {
					m_hdrModeStartState[desc.DeviceName] = displayConfig.HDREnabled();
				}
			}

			pDXGIOutput.Release();
		}

		pDXGIAdapter.Release();
	}
}

CDX11VideoProcessor::~CDX11VideoProcessor()
{
	FrameLockStop();   // 2.136.0
	FelClose();   // 2.87.0
	for (const auto& [displayName, state] : m_hdrModeSavedState) {
		DisplayConfig_t displayConfig = {};
		if (GetDisplayConfig(displayName.c_str(), displayConfig)) {
			if (displayConfig.HDRSupported() && displayConfig.HDREnabled() != state) {
				const auto ret = ToggleHDR(displayConfig, state);
				DLogIf(!ret, L"CDX11VideoProcessor::~CDX11VideoProcessor() : Toggle HDR {} for '{}' failed", state ? L"ON" : L"OFF", displayName);
			}
		}
	}

	m_pFilter->m_pSubPicQueue.Release();
	m_pSubPicAllocator.Release();

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();

	ReleaseDevice();

	if (m_pFaceDetect) m_pFaceDetect->Shutdown();
	m_pFaceDetect.reset();

	if (m_pMLDebugFile) {
		fclose(m_pMLDebugFile);
		m_pMLDebugFile = nullptr;
	}

	m_pDXGIFactory1.Release();

	MH_RemoveHook(SetWindowPos);
	MH_RemoveHook(SetWindowLongA);
	LaserLogStop();   // 2.276.0: the last queued log lines are written, then the writer ends
}

void CDX11VideoProcessor::FillDisplayParams()
{
	m_bHdrPassthroughSupport = false;
	m_bHdrDisplayModeEnabled = false;
	m_DisplayBitsPerChannel = 8;

	m_bACMEnabled = false;

	MONITORINFOEXW mi = { sizeof(mi) };
	GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), reinterpret_cast<LPMONITORINFO>(&mi));
	DisplayConfig_t displayConfig = {};

	if (GetDisplayConfig(mi.szDevice, displayConfig)) {
		m_bHdrDisplayModeEnabled = displayConfig.HDREnabled();
		m_bHdrPassthroughSupport = displayConfig.HDRSupported() && m_bHdrDisplayModeEnabled;
		m_DisplayBitsPerChannel = displayConfig.bitsPerChannel;

		m_bACMEnabled = !m_bHdrDisplayModeEnabled && displayConfig.ACMEnabled();

#ifdef _DEBUG
		auto displayDesc = std::format(L"\nDisplay: {} {}", mi.szDevice, DisplayConfigToString(displayConfig));
		if (displayConfig.bitsPerChannel) {
			auto colenc = ColorEncodingToString(displayConfig.colorEncoding);
			if (colenc) {
				displayDesc.append(std::format(L"\n  Color: {} {}-bit", colenc, displayConfig.bitsPerChannel));
				if (displayConfig.HDRSupported()) {
					displayDesc.append(L", HDR10: ");
					displayDesc.append(displayConfig.HDREnabled() ? L"on" : L"off");

					if (IsWindows11_24H2OrGreater()) {
						auto ColorModeToStr = [](DISPLAYCONFIG_ADVANCED_COLOR_MODE ColorMode) {
							std::wstring str;
#define UNPACK_VALUE(VALUE) case VALUE: str = L"" #VALUE; break;
							switch (ColorMode) {
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_SDR);
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG);
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR);
								default:
									str = std::to_wstring(static_cast<int>(ColorMode));
							};
#undef UNPACK_VALUE

							return str;
						};

						const auto& colors = displayConfig.windows1124H2Colors;
						displayDesc.append(std::format(L"\n         Advanced Color: Supported: {}, Active: {}, Limited by OS policy: {}, HDR is supported: {}",
													   colors.advancedColorSupported, colors.advancedColorActive,
													   colors.advancedColorLimitedByPolicy, colors.highDynamicRangeSupported));
						displayDesc.append(std::format(L"\n                         HDR enabled: {}, Wide supported: {}, Wide enabled: {}",
													   colors.highDynamicRangeUserEnabled, colors.wideColorSupported,
													   colors.wideColorUserEnabled));
						displayDesc.append(std::format(L"\n                         Display color mode: {}", ColorModeToStr(colors.activeColorMode)));
					} else {
						const auto& colors = displayConfig.advancedColor;
						displayDesc.append(std::format(L"\n         Advanced Color: Supported: {}, Enabled: {}, Wide forced: {}, Force disabled: {}",
													   colors.advancedColorSupported, colors.advancedColorEnabled,
													   colors.wideColorEnforced, colors.advancedColorForceDisabled));
					}
				}
			}
		}

		DLog(L"CDX11VideoProcessor::FillDisplayParams():{}", displayDesc);
#endif
	}
}

HRESULT CDX11VideoProcessor::Init(const HWND hwnd, const bool displayHdrChanged, bool* pChangeDevice/* = nullptr*/)
{
	DLog(L"CDX11VideoProcessor::Init()");

	const bool bWindowChanged = displayHdrChanged || (m_hWnd != hwnd);
	g_hWnd = m_hWnd = hwnd;

	FillDisplayParams();

	if (m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen) {
		m_srcVideoTransferFunction = 0;
	}

	IDXGIAdapter* pDXGIAdapter = nullptr;
	const UINT currentAdapter = GetAdapter(hwnd, m_pDXGIFactory1, &pDXGIAdapter);
	CheckPointer(pDXGIAdapter, E_FAIL);
	if (m_nCurrentAdapter == currentAdapter) {
		SAFE_RELEASE(pDXGIAdapter);

		SetCallbackDevice();

		if (!m_pDXGISwapChain1 || m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen || bWindowChanged) {
			InitSwapChain(bWindowChanged);
			UpdateStatsStatic();
			m_pFilter->OnDisplayModeChange();
		}

		return S_OK;
	}
	m_nCurrentAdapter = currentAdapter;

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();
	ReleaseDevice();

	D3D_FEATURE_LEVEL featureLevels[] = {
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
	};
	D3D_FEATURE_LEVEL featurelevel;

	ID3D11Device *pDevice = nullptr;

	HRESULT hr = D3D11CreateDevice(
		pDXGIAdapter,
		D3D_DRIVER_TYPE_UNKNOWN,
		nullptr,
#ifdef _DEBUG
		D3D11_CREATE_DEVICE_DEBUG,
#else
		0,
#endif
		featureLevels,
		std::size(featureLevels),
		D3D11_SDK_VERSION,
		&pDevice,
		&featurelevel,
		nullptr);
#ifdef _DEBUG
	if (hr == DXGI_ERROR_SDK_COMPONENT_MISSING || (hr == E_FAIL && !IsWindows8OrGreater())) {
		DLog(L"WARNING: D3D11 debugging messages will not be displayed");
		hr = D3D11CreateDevice(
			pDXGIAdapter,
			D3D_DRIVER_TYPE_UNKNOWN,
			nullptr,
			0,
			featureLevels,
			std::size(featureLevels),
			D3D11_SDK_VERSION,
			&pDevice,
			&featurelevel,
			nullptr);
	}
#endif
	SAFE_RELEASE(pDXGIAdapter);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::Init() : D3D11CreateDevice() failed with error {}", HR2Str(hr));
		return hr;
	}

	DLog(L"CDX11VideoProcessor::Init() : D3D11CreateDevice() successfully with feature level {}.{}", (featurelevel >> 12), (featurelevel >> 8) & 0xF);

	hr = SetDevice(pDevice, nullptr);
	pDevice->Release();

	if (S_OK == hr) {
		if (pChangeDevice) {
			*pChangeDevice = true;
		}
	}

	if (m_VendorId == PCIV_INTEL && CPUInfo::HaveSSE41()) {
		m_pCopyGpuFn = CopyGpuFrame_SSE41;
	} else {
		m_pCopyGpuFn = CopyPlaneAsIs;
	}

	return hr;
}

bool CDX11VideoProcessor::Initialized()
{
	return (m_pDevice.p != nullptr && m_pDeviceContext.p != nullptr);
}

void CDX11VideoProcessor::ReleaseVP()
{
	DLog(L"CDX11VideoProcessor::ReleaseVP()");

	m_pFilter->ResetStreamingTimes2();
	m_RenderStats.Reset();
	m_SkipBase = 0;
	m_SkipGraceT = 0;
	m_LastFrames = 0;
	m_ClipGuard.AreaReset();   // a new file or format: forget the last picture shape

	if (m_pDeviceContext) {
		m_pDeviceContext->ClearState();
	}

	m_TexSrcVideo.Release();
	m_TexConvertOutput.Release();
	m_TexResize.Release();
	m_TexsPostScale.Release();

	m_PSConvColorData.Release();
	m_pDoviCurvesConstantBuffer.Release();

	m_D3D11VP.ReleaseVideoProcessor();
	m_strCorrection = nullptr;

	m_srcParams      = {};
	m_srcDXGIFormat  = DXGI_FORMAT_UNKNOWN;
	m_pCopyPlaneFn   = CopyPlaneAsIs;
	m_srcWidth       = 0;
	m_srcHeight      = 0;
}

void CDX11VideoProcessor::ReleaseDevice()
{
	// 2.164.0: the black measure's device objects (made again on the next frame)
	m_pCSBlk.Release(); m_blkBuf.Release(); m_blkUav.Release(); m_blkSmp.Release();
	for (int i = 0; i < 16; i++) { m_blkStage[i].Release(); m_blkStageKey[i] = LLONG_MIN; }   // 2.167.1: all 16 (was 4 since 2.165.2)
	m_blkTried = m_blkOk = false;
	m_blkLastKey = LLONG_MIN;
	// 2.170.0: the DBLE level measure's device objects (made again on the next frame)
	m_pCSDbl.Release(); m_dpRollSrv.Release(); m_dpRollBuf.Release(); m_dblBuf.Release(); m_dblUav.Release(); m_dblSmp.Release();
	m_dblCB.Release(); DlRelease(); AiRelease(); ShpRelease(); DiagRelease();   // 2.244.2, 2.244.21
	// 2.182.0: RIFE's 8-bit output pass (its textures are made again on the next frame; a 10-bit output is left as it was)
	if (m_rifeOut8) m_rifeFmt = DXGI_FORMAT_UNKNOWN;
	m_pPSRifeOut8.Release(); m_rifeOut8CB.Release(); m_rifeMidSrv.Release(); m_rifeOut8 = false;
	for (int i = 0; i < 8; i++) { m_dblStage[i].Release(); m_dblStageKey[i] = LLONG_MIN; }
	m_dbTried = m_dbOk = false;
	m_dbLastKey = LLONG_MIN;
	DLog(L"CDX11VideoProcessor::ReleaseDevice()");

	ReleaseVP();
	m_D3D11VP.ReleaseVideoDevice();

	m_ClipGuard.ReleaseDevice();
	ReleaseDepth();   // 2.93.0
	ReleaseGeometry();   // 2.105.0
	m_lensCrop.Release();
	m_mixTex.Release();   // 2.117.0
	ReleaseChromaGuided();   // 2.111.0
	for (auto& q : m_loadQ) { q.dis.Release(); q.t0.Release(); q.t1.Release(); q.used = false; }   // 2.112.0
	m_NeuralUps.ReleaseDevice();
	m_ArtCnn.ReleaseDevice();
	m_Ssr.ReleaseDevice();
	m_Ravu.ReleaseDevice();   // 2.114.0
	m_pShaderSsimBaseX.Release(); m_pShaderSsimBaseY.Release();
	m_pShaderLensLwX.Release(); m_pShaderLensLwY.Release();
	m_pShaderLensLwDX.Release(); m_pShaderLensLwDY.Release();
	m_SsimD.ReleaseDevice();
	for (auto& t : m_felTex) t.Release();   // 2.87.0
	for (auto& v : m_felSrv) v.Release();
	FelUpRelease();   // 2.133.0
	m_pFelConstants.Release();
	m_felW = m_felH = 0;
	m_pPSGamut2020.Release();
	m_pPSLutGamma.Release(); m_pCBLutGamma.Release(); m_lgOut.Release();   // 2.244.6
	for (auto& t : m_ClipGuardDelay) t.Release();
	m_ClipGuardDelayN = 0;
	m_ClipGuardDelayRing = 0;
	for (auto& t : m_mlq) t.Release();   // 2.250.14
	m_mlqRing = m_mlqN = m_mlqPos = m_mlqOut = m_mlqUsed = 0;
	m_mlqLastT = INVALID_TIME;
	m_ClipGuardOut.Release();
	m_StatsBackground.InvalidateDeviceObjects();
	m_ClipGuardRect.InvalidateDeviceObjects();
	m_ClipGuardQuad.InvalidateDeviceObjects();
	m_Font3D.InvalidateDeviceObjects();
	m_Rect3D.InvalidateDeviceObjects();

	m_Underlay.InvalidateDeviceObjects();
	m_Lines.InvalidateDeviceObjects();
	m_SyncLine.InvalidateDeviceObjects();

	m_TexDither.Release();
	m_bAlphaBitmapEnable = false;
	m_pAlphaBitmapVertex.Release();
	m_TexAlphaBitmap.Release();

	ClearPreScaleShaders();
	ClearPostScaleShaders();
	m_pPSCorrection.Release();
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();

	m_pPSHDR10ToneMapping.Release();

	m_pShaderUpscaleX.Release();
	m_pShaderUpscaleY.Release();
	m_pShaderDownscaleX.Release();
	m_pShaderDownscaleY.Release();
	m_strShaderX = nullptr;
	m_strShaderY = nullptr;
	m_pPSFinalPass.Release();

	m_pCorrectionConstants.Release();
	m_pPostScaleConstants.Release();

	m_pCubeLutSRV.Release();
	m_pCubeLut.Release();
	m_pCubeLutSampler.Release();
	m_iCubeLutSize    = 0;
	m_bCubeLutEnabled = false;

	// The experimental tone curve belongs to the device too: these are D3D11
	// objects, and leaving them alive across a device reset would hand the new
	// device textures it never created. Rebuilt on the next frame from the
	// statistics, so nothing is lost by releasing them here.
	m_pToneLutSRV.Release();
	m_pToneLut.Release();
	m_pToneLutSampler.Release();
	m_bToneLutReady = false;
	m_MLToneMaxSmooth = -1.0f;

	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();

	m_pPSMLGamma.Release();
	m_pPSMLShadow.Release();
	m_pPSMLHighlight.Release();
	m_pPSMLChroma.Release();
	m_pPSMLBars.Release();
	m_pPSTaste.Release();
	m_pTasteParams.Release();
	m_SkinLUT.Release();
	m_SkinLUTSRV.Release();
	m_pSamplerSkin.Release();
	m_SkyMask.Release();
	m_SkyMaskSRV.Release();
	m_pSamplerSky.Release();
	m_SkinGate.Release();
	m_SkinGateSRV.Release();
	m_pSamplerGate.Release();
	m_SegDownsample.Release();
	m_SegStaging.Release();
	m_MaskProbe.Release();
	m_pPSMLDownsample.Release();
	m_pPSFaceDown.Release();
	m_pFaceDownParams.Release();
	m_MLDownsample.Release();
	m_MLStaging.Release();
	for (auto& t : m_MLStagingRing) t.Release();   // 2.141.5
	m_MLDeliveredCurveOut.Release();
	m_MLDeliveredPostGrade.Release();
	m_FaceDownsample.Release();
	m_FaceStaging.Release();
	m_pMLParams.Release();
	m_lastMLParams = {};
	m_bMLActive = false;
	m_bMLResourcesReady = false;
	m_bMLFeaturesReady = false;
	m_bMLFeaturesStale = false;
	m_bMLConvertSeen = false;
	m_MLIIRGamma = 1.0f;
	m_MLPrevL1Max = -1.0f;
	m_MLRawTexture = 0.0f;
	m_MLTextureSmooth = 0.0f;

#if TEST_SHADER
	m_pPS_TEST.Release();
#endif

	m_pVSimpleInputLayout.Release();
	m_pVS_Simple.Release();
	m_pPS_Simple.Release();
	m_pPS_BitmapToFrame.Release();
	m_pSamplerPoint.Release();
	m_pSamplerLinear.Release();
	m_pSamplerDither.Release();
	m_pAlphaBlendState.Release();

	m_Alignment.texture.Release();
	m_Alignment.cformat = {};
	m_Alignment.cx = {};

	m_pVertexBuffer.Release();
	m_pResizeShaderConstantBuffer.Release();
	m_pHalfOUtoInterlaceConstantBuffer.Release();
	m_pFinalPassConstantBuffer.Release();
	m_tcIn.Release(); m_tcOut.Release(); m_tcStage.Release(); m_tcPending = false; m_tcHave = false;   // 2.154.2

	if (m_pDeviceContext) {
		// need ClearState() (see ReleaseVP()) and Flush() for ID3D11DeviceContext when using DXGI_SWAP_EFFECT_DISCARD in Windows 8/8.1
		m_pDeviceContext->Flush();
	}
	m_pDeviceContext.Release();
	m_bCallbackDeviceIsSet = false;

#if (1 && _DEBUG)
	if (m_pDevice) {
		ID3D11Debug* pDebugDevice = nullptr;
		HRESULT hr2 = m_pDevice->QueryInterface(IID_PPV_ARGS(&pDebugDevice));
		if (S_OK == hr2) {
			hr2 = pDebugDevice->ReportLiveDeviceObjects(D3D11_RLDO_DETAIL | D3D11_RLDO_IGNORE_INTERNAL);
			ASSERT(S_OK == hr2);
		}
		SAFE_RELEASE(pDebugDevice);
	}
#endif

	m_pDevice.Release();
}

void CDX11VideoProcessor::ReleaseSwapChain()
{
	m_pFilter->LogLine("renderer: ReleaseSwapChain â€” tearing the swap chain down%s",
		m_pDXGISwapChain1 ? "" : " (nothing to release)");
	if (m_pDXGISwapChain1) {
		m_pDXGISwapChain1->SetFullscreenState(FALSE, nullptr);
	}
	FrameLockStop();   // 2.136.0: its output goes with the swap chain
	m_pDXGIOutput.Release();
	m_pDXGISwapChain4.Release();
	m_pDXGISwapChain1.Release();

	m_MaxDisplayLuminance = 0;
}

UINT CDX11VideoProcessor::GetPostScaleSteps()
{
	UINT nSteps = m_pPostScaleShaders.size();
	if (m_pPSCorrection) {
		nSteps++;
	}
	if (m_pPSHDR10ToneMapping) {
		nSteps++;
	}
	if (m_bMLActive && m_pPSMLGamma) {
		nSteps += 3; // shadow -> highlight -> gamma
	}
	if (m_bMLActive && m_pPSMLChroma) {
		nSteps++; // chroma vector tuning (skin-guarded)
	}
	// The taste stage draws AFTER the grade block, unconditionally -- it is user
	// settings, not a grade feature -- so it is counted here outside the m_bMLActive
	// guards. The ring is sized from this function, so an uncounted step does not
	// fail loudly: it reuses a texture that is still being sampled.
	if (m_pPSTaste && m_pTasteParams) {
		nSteps++;
	}
	if (m_bMLActive && m_pPSMLBars && m_bMLBarsEnabled && !m_bMLDebugCopy && !m_bMLTransition && !m_bHDRPassthroughRaw) {
		nSteps++; // P0 bar repaint
	}
	if (m_lutStep) {   // 2.244.6: a tone-mapped picture to the LUT's gamma
		nSteps++;
	}
	// ClipGuard pass: counted whenever it is ready, so the ring is sized for it.
	// When the fix is off it draws an exact copy.
	if (m_ClipGuard.Ready()) {
		nSteps++;
	}
	if (m_pPSHalfOUtoInterlace) {
		nSteps++;
	}
	if (Gamut2020Step()) {
		nSteps++;
	}
	if (m_bFinalPass) {
		nSteps++;
	}
	return nSteps;
}

// 2.244.6: the gamma the picture's signal is shown with from ClipGuard on. With a calibration LUT: the gamma the LUT reads its
// input with (the player sends it from the LUT's .txt). Without one: 2.2, as the final pass turns 2.2 into the projector's gamma.
// The tone mapping (HDR10, Dolby Vision, HLG) always writes 2.2, so with a LUT made for another gamma its picture is converted
// first (m_lutStep), before ClipGuard, so everything after works on the signal the LUT gets. SDR films are never converted.
// Called once per frame, before Process: the number of steps must not change inside it.
void CDX11VideoProcessor::LutGammaUpdate()
{
	if (const bool cw = CarryWant(); cw != m_carry) {
		m_carry = cw;
		SetShaderLuminanceParams();
		LaserLogLine(cw ? "DBLE+: highlights over full are kept and bent in at the end (16-bit float)" : "DBLE+: highlights over full are cut as before");
	}
	const bool known = m_bCubeLutEnabled && m_view.magic == 0x56574543 && m_view.gmGamma > 1.5f && m_view.gmGamma < 3.0f;
	const float g = !m_bCubeLutEnabled ? 2.2f : known ? m_view.gmGamma : m_ClipGuard.OutGamma() == 0 ? 2.2f : 2.4f;
	const bool step = known && std::fabs(g - 2.2f) > 0.005f && m_pPSLutGamma && m_pCBLutGamma && m_pPSCorrection && m_bCorrToSdr
		&& m_currentSwapChainColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && !m_bHDRPassthroughRaw;
	if (g == m_sigGamma && step == m_lutStep) return;
	m_sigGamma = g;
	if (step != m_lutStep) {
		m_lutStep = step;
		UpdatePostScaleTexures();
	}
	// 2.244.7: the frames already held were prepared for the one before: each is corrected as it is shown (m_cgSlotGam)
	char t[160];
	sprintf_s(t, "signal gamma %.2f (%s), tone-mapped picture converted from 2.2: %s", g, known ? "the LUT's" : m_bCubeLutEnabled ? "LUT without a gamma: the setting" : "no LUT", step ? "yes" : "no");
	LaserLogLine(t);
}
// 2.43.2: the picture is still BT.709 at the end of the chain and Output gamut
// is BT.2020 (SDR output; HDR sources are BT.2020 already and are never
// converted, nor is anything when Output gamut is BT.709).
bool CDX11VideoProcessor::Gamut2020Step()
{
	return m_pPSGamut2020 && m_iOutputGamut == 1
		&& m_srcExFmt.VideoPrimaries != MFVideoPrimaries_BT2020
		&& !SourceIsHDR()
		&& m_currentSwapChainColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
		&& !m_bHDRPassthroughRaw;
}

HRESULT CDX11VideoProcessor::CreatePShaderFromResource(ID3D11PixelShader** ppPixelShader, UINT resid)
{
	if (!m_pDevice || !ppPixelShader) {
		return E_POINTER;
	}

	LPVOID data;
	DWORD size;
	HRESULT hr = GetDataFromResource(data, size, resid);
	if (FAILED(hr)) {
		return hr;
	}

	return m_pDevice->CreatePixelShader(data, size, nullptr, ppPixelShader);
}

void CDX11VideoProcessor::SetShaderConvertColorParams()
{
	mp_cmat cmatrix;

	if (m_Dovi.bValid) {
		const float brightness = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Brightness) / 255;
		const float contrast   = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Contrast);

		for (int i = 0; i < 3; i++) {
			cmatrix.m[i][0] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 0] * contrast;
			cmatrix.m[i][1] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 1] * contrast;
			cmatrix.m[i][2] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 2] * contrast;
		}

		for (int i = 0; i < 3; i++) {
			cmatrix.c[i] = brightness;
			for (int j = 0; j < 3; j++) {
				cmatrix.c[i] -= cmatrix.m[i][j] * m_Dovi.msd.ColorMetadata.ycc_to_rgb_offset[j];
			}
		}

		m_PSConvColorData.bEnable = true;
	}
	else {
		mp_csp_params csp_params;
		set_colorspace(m_srcExFmt, csp_params.color);
		csp_params.brightness = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Brightness) / 255;
		csp_params.contrast   = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Contrast);
		csp_params.hue        = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Hue) / 180 * acos(-1);
		csp_params.saturation = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation);
		csp_params.gray       = m_srcParams.CSType == CS_GRAY;

		csp_params.input_bits = csp_params.texture_bits = m_srcParams.CDepth;

		mp_get_csp_matrix(&csp_params, &cmatrix);

		m_PSConvColorData.bEnable =
			m_srcParams.CSType == CS_YUV ||
			m_srcParams.cformat == CF_GBRP8 || m_srcParams.cformat == CF_GBRP10 || m_srcParams.cformat == CF_GBRP16 ||
			csp_params.gray ||
			fabs(csp_params.brightness) > 1e-4f || fabs(csp_params.contrast - 1.0f) > 1e-4f;
	}

	PS_COLOR_TRANSFORM cbuffer = {
		{cmatrix.m[0][0], cmatrix.m[0][1], cmatrix.m[0][2], 0},
		{cmatrix.m[1][0], cmatrix.m[1][1], cmatrix.m[1][2], 0},
		{cmatrix.m[2][0], cmatrix.m[2][1], cmatrix.m[2][2], 0},
		{cmatrix.c[0],    cmatrix.c[1],    cmatrix.c[2],    0},
	};

	if (m_srcParams.cformat == CF_GBRP8 || m_srcParams.cformat == CF_GBRP10 || m_srcParams.cformat == CF_GBRP16) {
		std::swap(cbuffer.cm_r.x, cbuffer.cm_r.y); std::swap(cbuffer.cm_r.y, cbuffer.cm_r.z);
		std::swap(cbuffer.cm_g.x, cbuffer.cm_g.y); std::swap(cbuffer.cm_g.y, cbuffer.cm_g.z);
		std::swap(cbuffer.cm_b.x, cbuffer.cm_b.y); std::swap(cbuffer.cm_b.y, cbuffer.cm_b.z);
	}
	else if (m_srcParams.CSType == CS_GRAY) {
		cbuffer.cm_g.x = cbuffer.cm_g.y;
		cbuffer.cm_g.y = 0;
		cbuffer.cm_b.x = cbuffer.cm_b.z;
		cbuffer.cm_b.z = 0;
	}

	if (m_PSConvColorData.pConstants) {
		m_pDeviceContext->UpdateSubresource(m_PSConvColorData.pConstants, 0, nullptr, &cbuffer, 0, 0);
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_PSConvColorData.pConstants));
	}
}

// ---------------------------------------------------------------------------
// Experimental tone mapping â€” ported from libplacebo src/tone_mapping.c
//
// libplacebo builds a 1D tone-curve LUT on the CPU and the shader SAMPLES it,
// instead of evaluating a curve per pixel. That is both cheaper and better:
// complex curves (splines, ST.2094) become practical, and each curve carries a
// tunable parameter rather than being one fixed shape.
//
// Only what this port needs is here, and it lives entirely apart from the
// shipped tone mapping â€” selecting none of these leaves that path bit-identical.
// Where this and upstream disagree, UPSTREAM IS RIGHT: it is the reference.
//
// The scene statistics it needs are already computed per frame for the Zion
// grade (ml_features.cpp, itself a port of libplacebo's extract_features_cpu):
// features[0] = maxscl, features[1] = average. No new readback, no second
// statistics path to keep in step.
// ---------------------------------------------------------------------------
// Entries in the experimental tone curve. libplacebo defaults to 256 and allows
// up to 4096; 1024 keeps the 4 KB upload trivial while leaving the interpolated
// curve indistinguishable from the closed form. Must match TONE_LUT_SIZE in the
// converter shaders â€” the shader takes it from the constant buffer so the two
// cannot silently disagree.
static constexpr int kToneLutSize = 1024;

namespace exptm {

// PL_MIX / fclampf / pl_smoothstep, verbatim from libplacebo src/common.h. The
// smoothstep matters: pl_smoothstep returns x >= edge0 (not a clamped ramp) when
// the edges coincide, and st2094_pick_knee can hand it equal edges.
static inline float mixf(float a, float b, float t) { return t * b + (1.0f - t) * a; }
static inline float clampf(float x, float lo, float hi) {
	return x < lo ? lo : (x > hi ? hi : x);
}
static inline float smoothstepf(float e0, float e1, float x) {
	if (e0 == e1) {
		return x >= e0 ? 1.0f : 0.0f;
	}
	x = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
	return x * x * (3.0f - 2.0f * x);
}

// ST.2084, matching pl_hdr_rescale() against PL_HDR_NITS (libplacebo
// src/colorspace.c). Used only at the EDGES of this block: the params and the
// table are PQ, because that is the domain libplacebo runs the spline in.
static float PqToLinearNits(float x) {
	const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
	const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
	x = powf(fmaxf(x, 0.0f), 1.0f / m2);
	x = fmaxf(x - c1, 0.0f) / (c2 - c3 * x);
	return powf(fmaxf(x, 0.0f), 1.0f / m1) * 10000.0f;
}
static float LinearNitsToPq(float y) {
	const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
	const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
	y = powf(fmaxf(y / 10000.0f, 0.0f), m1);
	return powf((c1 + c2 * y) / (1.0f + c3 * y), m2);
}

// PL_HDR_PQ code values â€” NOT nits. This is load-bearing: the spline's
// `scaling` is PL_HDR_PQ and libplacebo's own colour-mapping shader sets
// `input_scaling`/`output_scaling` to PL_HDR_PQ too (src/shaders/colorspace.c),
// so the table's index axis, its values, and every param below live in PQ.
// Its ML feature extractor does the same (src/ml_render.c feeds the spline
// `features[0]`/`features[1]` â€” the same two numbers this renderer's extractor
// produces â€” with no rescale at all).
//
// Running the same math in nits instead looks equivalent and is not: the pivot
// and the knee are picked by interpolation along the index axis, so the axis
// domain decides where the knee actually lands.
struct Params {
	// Defaults are PQ code values for the HDR10 reference case: 0.05 .. 1000
	// nits input, 0 .. 203 nits output (PL_COLOR_SDR_WHITE).
	float input_min = 0.0000f, input_max = 0.7518f, input_avg = 0.5081f;
	float output_min = 0.0000f, output_max = 0.5806f;
	// PL_TONE_MAP_CONSTANTS defaults (libplacebo tone_mapping.h), NOT guessed.
	// slope_tuning/slope_offset are the two that shape the spline's knee slope.
	float knee_minimum = 0.1f, knee_maximum = 0.8f, knee_default = 0.4f, knee_adaptation = 0.4f;
	float slope_tuning = 1.5f, slope_offset = 0.2f;
	// pl_tone_map_spline "Contrast", 0.00 .. 1.50, default 0.50
	float spline_contrast = 0.50f;
};

// fix_constants() + the params_infer clamp, from pl_tone_map_params_infer().
// The clamp is not cosmetic: without it a dark scene (20-nit peak) builds a
// curve whose entire input range sits below the display's own white, so the
// spline's pivot lands outside the data and the result is a near-linear ramp.
static void InferParams(Params& p) {
	const float eps = 1e-6f;
	p.knee_adaptation = clampf(p.knee_adaptation, 0.0f, 1.0f);
	p.knee_minimum    = clampf(p.knee_minimum, eps, 0.5f - eps);
	p.knee_maximum    = clampf(p.knee_maximum, 0.5f + eps, 1.0f - eps);
	p.knee_default    = clampf(p.knee_default, p.knee_minimum, p.knee_maximum);
	p.slope_tuning    = clampf(p.slope_tuning, 0.0f, 10.0f);
	p.slope_offset    = clampf(p.slope_offset, 0.0f, 1.0f);
	p.spline_contrast = clampf(p.spline_contrast, 0.0f, 1.5f);

	// Constrain the input peak to be no less than min(output_max, 100 nits).
	// input_scaling == output_scaling here, so libplacebo's rescale of output_max
	// between them is the identity and only the 100-nit floor does any work.
	const float sdr = fminf(p.output_max, LinearNitsToPq(100.0f));
	p.input_max = fmaxf(p.input_max, sdr);
}

// libplacebo st2094_pick_knee(): the pivot is chosen from SOURCE SCENE
// BRIGHTNESS, which is exactly features[1] from the ML extractor.
static void St2094PickKnee(float* out_src, float* out_dst, const Params& p) {
	const float src_min = p.input_min;
	const float src_max = p.input_max;
	const float src_avg = p.input_avg;
	const float dst_min = p.output_min;
	const float dst_max = p.output_max;

	const float src_knee_min = mixf(src_min, src_max, p.knee_minimum);
	const float src_knee_max = mixf(src_min, src_max, p.knee_maximum);
	const float dst_knee_min = mixf(dst_min, dst_max, p.knee_minimum);
	const float dst_knee_max = mixf(dst_min, dst_max, p.knee_maximum);

	// PL_DEF: fall back to the default knee when there is no average.
	float src_knee = src_avg > 0.0f ? src_avg : mixf(src_min, src_max, p.knee_default);
	src_knee = clampf(src_knee, src_knee_min, src_knee_max);

	const float target = (src_knee - src_min) / fmaxf(src_max - src_min, 1e-6f);
	const float adapted = mixf(dst_min, dst_max, target);

	const float tuning = 1.0f - smoothstepf(p.knee_maximum, p.knee_default, target) *
	                             smoothstepf(p.knee_minimum, p.knee_default, target);
	const float adaptation = mixf(p.knee_adaptation, 1.0f, tuning);
	float dst_knee = mixf(src_knee, adapted, adaptation);
	dst_knee = clampf(dst_knee, dst_knee_min, dst_knee_max);

	*out_src = src_knee;
	*out_dst = dst_knee;
}

// libplacebo spline(): the function's `map`, operating IN PLACE on a table of PQ
// values. Single-pivot polynomial â€” quadratic below the pivot, cubic above,
// solved so the slope matches through the knee. Do not "simplify" the PQ away:
// it is the domain libplacebo solves in, and the curve shape depends on it.
static void SplineMap(float* lut, int n, const Params& p) {
	float src_pivot = 0.0f, dst_pivot = 0.0f;
	St2094PickKnee(&src_pivot, &dst_pivot, p);

	// Solve for the linear knee (Pa = 0)
	float slope = (dst_pivot - p.output_min) / fmaxf(src_pivot - p.input_min, 1e-6f);

	// Tune the slope at the knee point slightly: raise it to a user-provided
	// gamma exponent, multiplied by an extra tuning coefficient designed to make
	// the slope closer to 1.0 when the difference in peaks is low, and closer to
	// linear when the difference between peaks is high.
	// libplacebo computes this peak RATIO in LINEAR NITS (input_max/output_max of the
	// actual luminance range). Here input_max/output_max are PQ CODES (the index axis),
	// and PQ is perceptual: 1000/85 nits is a ratio of ~11.8 but their PQ codes ratio to
	// ~0.24. Feeding the PQ ratio collapsed slope_tuning's exponent to ~0.08, so
	// slope = pow(linear_slope, ~0.08) â‰ˆ 1 â€” a near-1:1 PQ map that LIFTS the shadows
	// (the high black floor), and left both `contrast` and the pivot dial with almost no
	// leverage (their effect rides on that exponent). Convert to nits for the ratio only;
	// the index axis stays PQ (that is what the knee interpolation needs).
	const float ratio_raw = PqToLinearNits(p.input_max)
	                      / fmaxf(PqToLinearNits(p.output_max), 1e-6f) - 1.0f;
	const float ratio = clampf(p.slope_tuning * ratio_raw, p.slope_offset, 1.0f + p.slope_offset);
	slope = powf(fmaxf(slope, 1e-6f), (1.0f - p.spline_contrast) * ratio);

	// Normalise everything to the pivot to make the math easier
	const float in_min  = p.input_min - src_pivot;
	const float in_max  = p.input_max - src_pivot;
	const float out_min = p.output_min - dst_pivot;
	const float out_max = p.output_max - dst_pivot;

	// Solve P of order 2 for: P(in_min) = out_min, P'(0) = slope, P(0) = 0
	const float Pa = (out_min - slope * in_min) / fmaxf(in_min * in_min, 1e-9f);
	const float Pb = slope;

	// Solve Q of order 3 for: Q(in_max) = out_max, Q''(in_max) = 0, Q(0) = 0, Q'(0) = slope
	const float t = 2.0f * in_max * in_max;
	const float Qa = (slope * in_max - out_max) / fmaxf(in_max * t, 1e-9f);
	const float Qb = -3.0f * (slope * in_max - out_max) / fmaxf(t, 1e-9f);
	const float Qc = slope;

	for (int i = 0; i < n; ++i) {
		float x = lut[i] - src_pivot;
		x = x > 0.0f ? ((Qa * x + Qb) * x + Qc) * x : (Pa * x + Pb) * x;
		lut[i] = x + dst_pivot;
	}
}

// pl_tone_map_generate() for the spline. The index axis is uniform in PQ over
// [input_min, input_max] and each entry is the output in PQ â€” exactly what
// libplacebo builds when input_scaling/output_scaling are PL_HDR_PQ, which is
// how both its colour-mapping shader and its ML extractor call it.
//
// `out` is filled with the output in DISPLAY-RELATIVE linear light: 0.0 is the
// display's measured black, 1.0 its measured white. That is the domain the
// shader's plain `pow(v, 1/2.2)` encodes, and it has to be this rather than
// absolute light for a panel that has a black offset.
//
// A projector's response is L = Lb + (Lw - Lb)*v^gamma â€” the offset is IN the
// panel, which is what "black output offset 100%" in a calibration report means.
// Handing the shader absolute light (nits/Lw) makes the encode add that offset a
// second time: source black came out at code 15 instead of code 0, i.e. exactly
// 2*Lb, which is visible as blacks sitting at grey. Normalising by the display's
// own RANGE instead of its white is what removes the double count.
//
// The PQ decode back to linear happens here, once per entry, rather than per
// pixel per channel.
static void SplineLut(float* out, int n, Params p) {
	InferParams(p);

	for (int i = 0; i < n; ++i) {
		out[i] = mixf(p.input_min, p.input_max, (float)i / (float)(n - 1));
	}

	SplineMap(out, n, p);

	// Sanitize outputs, adapt back out of the function's scaling, and convert to
	// display-relative. The subtraction uses the SAME clamp bounds the sanitize
	// does, so entry 0 lands on exactly 0.0 and the last entry on exactly 1.0 â€”
	// the two codes that must be right for black and white to land where the
	// calibration measured them.
	const float outMinNits = PqToLinearNits(p.output_min);
	const float outMaxNits = PqToLinearNits(p.output_max);
	const float range = fmaxf(outMaxNits - outMinNits, 1e-6f);
	for (int i = 0; i < n; ++i) {
		out[i] = (PqToLinearNits(clampf(out[i], p.output_min, p.output_max)) - outMinNits) / range;
	}
}

} // namespace exptm

// 2.58.0: Dolby Vision counts as PQ: the converter rebuilds it to BT.2020 PQ and leaves
// the tone mapping to the correction pass (Unplugged's curve and dials, Output Gamut),
// exactly like HDR10. Profile 5 files say SDR / BT.709 in their media type, which kept
// them on upstream's fixed Hable + BT.709 conversion.
bool CDX11VideoProcessor::SrcIsPq() const
{
	return m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 || m_Dovi.bValid;
}

bool CDX11VideoProcessor::IsPqToSdrSelected() const
{
	return SrcIsPq()
		&& !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping))
		&& m_bConvertToSdr;
}

bool CDX11VideoProcessor::MLFeatureDomainIsPq() const
{
	// The extractor reads the PRE-correction texture (m_TexConvertOutput), so the
	// domain follows the SOURCE. m_bConvertToSdr has no business here, and having
	// it here is what produced the double remap documented in the header.
	return (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
		|| SrcIsPq();
}

bool CDX11VideoProcessor::MLInputIsPq() const
{
	// The ML passes read the POST-correction texture (pInputTexture), so PQ
	// survives only if the correction left it alone. On the DeckLink path with
	// Convert to SDR OFF that correction is "Fix BT.2020", which passes PQ
	// through while the swap chain stays SDR â€” so the old swap-chain test said
	// "gamma 2.2" and ps_ml_gamma decoded PQ with pow(x, 2.2).
	return (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
		|| (SrcIsPq() && !IsPqToSdrSelected());
}

void CDX11VideoProcessor::UpdateCorrectionShader()
{
	m_pCorrectionConstants.Release();
	{
		const bool bHdrSrc = SrcIsPq()
			|| m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG;
		const bool bToSdrIntent = m_bConvertToSdr
			&& !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping));
		const bool bTexVpToneMaps = !m_D3D11VP.IsReady() && bHdrSrc && bToSdrIntent;
		if (!m_D3D11VP.IsReady() && !bTexVpToneMaps) {
			// The Tex VP path converts the HDR transfer itself (passthrough
			// cases), or the source is SDR: no correction pass. When the Tex VP
			// path defers tone mapping to us (convertType forced to NONE in
			// UpdateConvertColorShader), the correction shader MUST exist or
			// every tone dial is inert.
			m_pPSCorrection.Release();
			m_strCorrection = nullptr;
			return;
		}
	}

	UINT resId = 0;
	const bool bTransFunc22 = m_srcExFmt.VideoTransferFunction == DXVA2_VideoTransFunc_22
							|| m_srcExFmt.VideoTransferFunction == DXVA2_VideoTransFunc_709
							|| m_srcExFmt.VideoTransferFunction == DXVA2_VideoTransFunc_240M;

	if (SrcIsPq() && !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) && m_bConvertToSdr) {
		// IsPqSupported() asks whether the HARDWARE VP can emit PQ â€” which decides
		// the correction shader's INPUT on the VP path. On the TexVP path (no VP:
		// P210 and friends) the converter override in UpdateConvertColorShader
		// hands over raw PQ codes regardless, so the full fork converter (curve
		// selection, exposure trim, GT7 â€” everything the fixconvert variant lacks)
		// is the matching shader; picking fixconvert there left sdrNits working
		// and every other dial inert (measured 2026-10-24).
		const bool bInputIsPqCodes = !m_D3D11VP.IsReady() || m_D3D11VP.IsPqSupported();
		resId = bInputIsPqCodes ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_PQ_TO_SDR;
		m_strCorrection = L"PQ to SDR";
	}
	else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
		if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
			resId = IDF_PS_11_CONVERT_HLG_TO_PQ;
			m_strCorrection = L"HLG to PQ";
		}
		else if (m_bConvertToSdr) {
			resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
			m_strCorrection = L"HLG to SDR";
		}
		else if (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) {
			// HLG compatible with SDR
			resId = IDF_PS_11_FIX_BT2020;
			m_strCorrection = L"Fix BT.2020";
		}
	}
	else if ((bTransFunc22 || !m_bHdrPassthroughSupport) && m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) {
		resId = IDF_PS_11_FIX_BT2020;
		m_strCorrection = L"Fix BT.2020";
	}

	// A change of selection must drop the old shader, or turning Convert to SDR off
	// would leave the PQ->SDR converter bound and the control would appear dead.
	m_pPSCorrection.Release();
	if (resId) {
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
		m_bCorrPqCodes = (resId == IDF_PS_11_CONVERT_PQ_TO_SDR);   // 2.154.2: the tone curve probe feeds PQ codes
		m_bCorrToSdr = resId == IDF_PS_11_CONVERT_PQ_TO_SDR || resId == IDF_PS_11_FIXCONVERT_PQ_TO_SDR || resId == IDF_PS_11_FIXCONVERT_HLG_TO_SDR;   // 2.244.6
		DLogIf(m_pPSCorrection, L"CDX11VideoProcessor::UpdateCorrectionShader() m_pPSCorrection('{}') created", m_strCorrection);
		SetShaderLuminanceParams();
	} else {
		m_strCorrection = nullptr;
	}
}

// The exposure trim as one quantity, defined once: cbuffer[36] (what the shader divides
// its placement by), the GT7 fade reference, and PredictGt7* (the CPU model that must
// "stay in step with the shader") are all the same 2^(trim/3), thirds of a stop over
// -3..+3. A copy that drifts is exactly how the fade reference came to model a curve that
// was not the one running â€” and the visible result was the chroma fade eating the
// highlight cores.
static float Gt7TrimGain(int trimSteps)
{
	return powf(2.0f, (float)trimSteps / 3.0f);
}

// Defined with the CPU curve model below; needed here because the shoulder ceiling now
// bounds the MANUAL refWhite too, not only the solved one.
static float Gt7Reach(float alpha);

void CDX11VideoProcessor::SetShaderLuminanceParams(bool perFramePush)
{
	// [0] LuminanceScale â€” PQ decode scale, 10000/sdrNits, so 1.0 == sdrNits nits
	// [1] displayMinNits â€” the display's measured black. Was an unused zero; the
	//     PQ->SDR converter now builds its curve over [floor, 1] and puts the
	//     floor back on the output, so the shadow end lands in the range the
	//     panel can actually show instead of inside a band it renders as one black.
	// [2] outputGamut â€” 0 converts BT.2020->BT.709, 1 keeps BT.2020 so a wider-than-
	//     Rec.709 display can show the source's real colour. Read only by the
	//     PQ/HLG->SDR converters; the other correction shaders ignore the slot.
	// [3] toneLutEnable â€” 0 = the shipped tone mapping, 1 = sample the experimental
	//     1D curve. Read only by the PQ/HLG->SDR converters.
	// [4] toneLutPqMin â€” the curve's index axis, in PQ code values
	// [5] toneLutPqMax
	// [6] toneLutSize â€” entries in m_pToneLut. The shader samples texel CENTRES,
	//     so it needs N to map [0,1] onto them; passing it keeps the two sides
	//     from drifting if the texture size is ever changed.
	// [7] 1 = not from the video processor (HLG; )
	//
	// Slots 3..6 are new. The other correction shaders declare only three floats,
	// so their reads are unaffected by the larger buffer.
	//
	// [8] toneCurveSelection â€” the "Tone curve" choice (iHdrLocalToneMappingType,
	//     1..6). This is the value the panel has always set; the converter used to
	//     ignore it and call ToneMappingHable unconditionally, so the row changed
	//     nothing on an SDR display. 0 and 3 both mean the legacy Hable.
	// [9..12] HDR10 static metadata for the curves that derive a knee from it.
	//     Same fallbacks SetHDR10ShaderParams applies, so the HDR-output path and
	//     the SDR path see the same numbers for the same content. All zero on the
	//     DeckLink capture path â€” the card's ST.2086 frame metadata is unsupported
	//     on HDMI â€” so in practice the fallback peak (1000 nits) is what is used.
	// [13] per-scene Hable peak   [14] Hable knee   [15] spare
	// [16..18] mobius coefficients for the curve that takes over above the knee
	// [19] padding â€” cbuffers must stay 16-byte aligned
	// [19] the Hable curve's 1.0 in nits (decoupled reference white).
		// [20] the nonlinear chroma compensation exponent (hableChromaExp).
		// [21..23] the GT7 operator's blend + chroma-fade window (selection 8).
		// [24]     the GT7 Adapt scene-peak weight (selection 10).
		// cbuffer ByteWidth MUST stay a multiple of 16 bytes (84 vs 96 is the
		// difference between a valid and a FAILED CreateBuffer â€” observed as a black
		// picture whenever the buffer grew to 21 floats). The array has grown 24 -> 28
		// -> 32 floats (96 -> 112 -> 128 bytes), each time landing exactly on a 16-byte
		// multiple as the old comment prescribed â€” never on 25/26/27 or 29/30/31.
		// 40 floats / 160 bytes. Grown from 36 for the identity transfer's configured
		// peak; the 16-byte multiple rule is what keeps D3D11 from rejecting the buffer.
		FLOAT cbuffer[40] = { 10000.0f / m_iSDRDisplayNits, m_fHdrDisplayMinNits,
	                     (float)m_iOutputGamut,
	                     ToneLutActive() ? 1.0f : 0.0f,
	                     m_ToneLutKey.pqMin, m_ToneLutKey.pqMax,
	                     (float)kToneLutSize, 0,
	                     // 7 = REFERENCE, 8 = GT7, 9 = SPLINE, 10 = GT7 ADAPT,
	                     // 11 = DYNAMIC & AUTO. Upper bound must cover ALL of them or
	                     // discard() quietly rewrites the selection to 3 (Hable), i.e.
	                     // the row would do nothing and the picture would look like the
	                     // curve was ignored. This has bitten on every curve added so far.
	                     (float)discard<int>(m_iHdrLocalToneMappingType, TONE_CURVE_HABLE, 0, TONE_CURVE_DYNAMIC_AUTO),
	                     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		cbuffer[7] = m_D3D11VP.IsReady() ? 0.0f : 1.0f;   // 1 = the picture didn't come from the video processor: no repair of its BT.2020 matrix (HLG)

	// The metadata, guarded exactly as SetHDR10ShaderParams guards it.
	{
		// The content peak comes from real metadata when there is any, and from the
		// user's Title peak otherwise. On the DeckLink capture path there never is:
		// the card's ST.2086 frame metadata is unsupported on HDMI and the values
		// arrive as media SIDE data, which a captured frame does not carry â€” so
		// m_lastHdr10 stays zeroed and the control is what the curves actually get.
		//
		// FILE content has the opposite problem, measured 2026-09-26: on an SDR
		// display m_lastHdr10 is NEVER written (it only lands when an HDR10 swapchain
		// is live â€” see the side-data snapshot comment ~line 5025), yet the sample's
		// metadata DOES arrive and is snapshotted into the display-independent
		// m_hdr10Cll/Fall/Mmax/Mmin (the very numbers the pipeline echo prints as
		// rcll=991 etc). The code below used to fall straight to
		// m_lastHdr10(=0) -> titlePeak(=100), so GT7's adapted gain divided by 100
		// instead of 991 and "every source pixel above ~101 nits hit the clamp" â€”
		// the blown picture persisted no matter what the dials said.
		const float titlePeak = std::clamp(m_fHdrTitlePeakNits, 100.0f, 4000.0f);
		// Display-independent snapshots first; m_lastHdr10 next (an HDR10 swapchain
		// that is actually live); titlePeak last. m_hdr10Cll etc are only written
		// when the sample carries the field, so zero means "absent" unambiguously.
		const UINT cll_  = m_hdr10Cll  ? m_hdr10Cll  : m_lastHdr10.hdr10.MaxContentLightLevel;
		const UINT fall_ = m_hdr10Fall ? m_hdr10Fall : m_lastHdr10.hdr10.MaxFrameAverageLightLevel;
		const UINT mmax_ = m_hdr10Mmax ? m_hdr10Mmax : m_lastHdr10.hdr10.MaxMasteringLuminance;
		const UINT mmin_ = m_hdr10Mmin ? m_hdr10Mmin : m_lastHdr10.hdr10.MinMasteringLuminance;
		float mMin = (float)mmin_;
		float mMax = (float)mmax_;
		float cll  = (float)cll_;
		float fall = (float)fall_;
		if (mMin <= 0.0f)  mMin = 0.0f;
		if (mMax <= 10.0f) mMax = titlePeak;
		if (cll <= 10.0f)  cll = mMax;
		if (fall <= 1.0f)  fall = cll;
		// IS cll METADATA OR THE DIAL IN DISGUISE? The raw snapshots are written only
		// when the sample carries the field (see above), so zero means absent
		// unambiguously. After the fallback chain that distinction is GONE from cll,
		// and a ceiling derived from the Title-peak dial would clip a live DV signal
		// at 100 nits. Publish the ceiling only when it is a mastered claim; the
		// shader falls back to upstream's fixed 4.8 otherwise, i.e. today's picture
		// exactly, on every source without metadata.
		const bool cllIsMetadata = (m_hdr10Cll != 0)
			|| (m_lastHdr10.hdr10.MaxContentLightLevel != 0);

		// IS THE CONTENT PEAK ACTUALLY KNOWN?
		//
		// GT7 Adapt blends two estimates of ONE quantity: the metadata's MaxCLL and the
		// extractor's measured scene peak. The user's dial sets how much the measurement
		// gets â€” but that question only has a meaning when there IS a second estimate to
		// weigh it against. When the signal carries no static metadata at all, `cll` above
		// is not an estimate of anything: it is the Title peak dial (default 1000, floor
		// 100) wearing the metadata's clothes.
		//
		// Measured on Dolby Vision P7 from an Oppo (Gladiator 2 language menu):
		// `sdata=0 cll=0 mmax=0` with the dial at 100, so the shader computed
		//     lerp(100, ~1000, 0.25) = 325
		// and the top two thirds of the highlight range slammed into the clamp â€” the exact
		// failure this blend's own comment warns about ("a peak too LOW slams the top into
		// the clamp"). A fallback default is not a measurement, and it must not receive
		// confidence weight against one.
		//
		// REVERTED 2026-10-04 (option B): the weight is no longer forced to 1.0 when the
		// signal carries no metadata. Forcing it made the gain divisor the fast peak ALONE,
		// which maximised the sensitivity of a whole-image quantity to the noisiest statistic
		// in the system â€” every flare, every fade, every grain excursion became a global
		// brightness move. That is what "the adapt jumps crazily" was.
		//
		// The stability now comes from the FLOOR below instead: the metadata/dial peak is a
		// minimum for the placement, and the measured peak may only raise it. So the
		// placement cannot be dragged down by a dark frame (no blowout) and does not chase
		// the fast peak at all while content sits below the stated peak (no movement).
		m_fGt7AdaptEff = m_fHdrGt7Adapt;

		// The peak the curve ACTUALLY divides by. cbuffer[9] stays the raw metadata value,
		// because BT.2390 and ST.2094-10 derive their knee from it and must not inherit an
		// adapted number. But every CPU-side prediction has to use the number the shader
		// used: publishing the un-adapted cll here made auto-exposure's refWhite and the
		// band controller's anchor prediction solve against a peak that no longer exists
		// the moment the blend is non-zero â€” which is why the two could disagree with the
		// picture on screen while each of them was individually self-consistent.
		// The placement peak, and it must match the shader's expression EXACTLY â€” this is
		// the number auto-exposure and the band controller solve against, and any drift
		// between the two is the disagreement that previously showed up as the picture and
		// the model each being self-consistent but not each other.
		//
		//     placement = max( cll,  lerp(cll, measured, w) )
		//
		// which is cll whenever the content sits at or below the stated peak, and rises
		// toward the measured peak only when the content exceeds it. Two consequences, both
		// deliberate:
		//
		//   - a dark frame can never pull the divisor down, so the gain can never run away
		//     upward. That was the fade-from-black blowout (measured placement of 127 nits
		//     on a scene containing a sun), and it is now structurally impossible while the
		//     stated peak is sane.
		//   - ordinary fluctuation below the stated peak moves NOTHING at all. The step the
		//     user objected to needed the placement to chase the fast peak; below the floor
		//     there is nothing to chase.
		float effPeak = cll;
		if (m_iHdrLocalToneMappingType == TONE_CURVE_GT7_ADAPT
		    && m_HableScenePeakNits > 10.0f && m_fGt7AdaptEff > 0.0f) {
			effPeak = fmaxf(cll, (1.0f - m_fGt7AdaptEff) * cll
			                    + m_fGt7AdaptEff * m_HableScenePeakNits);
		}
		cbuffer[9]  = cll;
		// The same number the curve divides by, published for the CPU-side
		// prediction that drives the relative mid-tone target.
		m_fCurvePeakNits = effPeak;
		cbuffer[10] = fall;
		cbuffer[11] = mMax;
		cbuffer[12] = mMin;

		// cbuffer[13]: the IIR-smoothed per-scene source peak the Hable branch
		// normalises by. Negative until the extractor has a reading, in which case
		// the shader falls back to maxCLL.
		//
		// Deliberately NOT folded into cbuffer[9] (maxCLL): that is what BT.2390
		// and ST.2094-10 derive their knee from, and this change needs to be
		// attributable to Hable alone. Promoting it is a separate decision.
		cbuffer[13] = m_HableScenePeakNits;

		// cbuffer[14]: the Hable knee, in display-relative light (1.0 = the
		// display's white). cbuffer[16..18]: the mobius coefficients for the curve
		// that takes over ABOVE it.
		//
		// With the knee OFF (0) Hable applies unchanged â€” exactly the behaviour it
		// has always had, and the reason the curve is worth keeping: it protects
		// highlights. With the knee ON, the curve above it is a SOLVED rational:
		//
		//   M(x) = s*(x + a)/(x + b),  with M(j) = j, M(peak) = 1, M'(j) = 1
		//
		// so the joint at the knee is smooth BY CONSTRUCTION rather than by a blend
		// band. That matters because a blend band shows its mismatch, and it would
		// show it most when the knee MOVES â€” which is the whole point of a knee.
		//
		// Hable itself cannot be joined this way. It is concave everywhere, so
		// identity (slope 1) meets it only at the origin and no positive knee can be
		// both value- and slope-continuous. A rational with a free (a, b) can, which
		// is why libplacebo solves mobius this way and why its spline family is
		// joinable while Hable is not. (Solve from libplacebo tone_mapping.c.)
		//
		// Three divides, run when the knee or the measured peak moves â€” never per
		// pixel.
		// cbuffer[14]: the Hable reserved knee slot (kept, unused since the mobius
		// knee was removed). cbuffer[15..17]: the soft-plus pre-compressor.
		const float kJ = std::clamp(m_fHdrHableKnee, 0.0f, 0.90f);
		cbuffer[14] = kJ;
		cbuffer[15] = m_fSoftKnee;           // <= 0 disables
		cbuffer[16] = m_fSoftKneeRatio;      // 1.0 = identity above the knee
		cbuffer[17] = m_fSoftKneeWidth;      // softplus transition width
		cbuffer[18] = m_fHdrHighlightNeutral;   // highlight neutral roll, 0..1 (0 = off)
		// cbuffer[19]: the curve's 1.0 in nits (decoupled reference white). With auto
		// exposure on and a GT7-family curve selected, this is the SOLVED value, not
		// the dial: the dial becomes the override. Hable keeps the dial, because its
		// normalisation is different and inheriting a per-scene exposure would make it
		// breathe.
		const bool bGt7Family = (m_iHdrLocalToneMappingType == TONE_CURVE_GT7 ||
		                         m_iHdrLocalToneMappingType == TONE_CURVE_GT7_ADAPT);
		m_fEffRefWhite = (m_bAutoRefWhite && m_fRefWhiteAuto > 0.0f && bGt7Family)
		               ? m_fRefWhiteAuto : m_fHdrRefWhiteNits;

		// THE SHOULDER CEILING, APPLIED TO BOTH PATHS.
		//
		// refWhite is the shoulder workload: 2.2*refWhite of source nits is where the
		// master's peak is PLACED on the curve (peak cancels out of 2.2*refWhite/peak x
		// peak, so that top is a property of the dial, not of the content). GT7's
		// shoulder reaches Gt7Reach(alpha) x the ceiling and then min(blended, ceiling)
		// flattens everything above â€” so a refWhite past the reach does not brighten the
		// picture, it deletes the highlights. Measured at the user's settings
		// (refWhite 203.8, sdrNits 127, alpha 0.10): placement top 448 adapted nits
		// against a wall at 237, which is why only explosions show it â€” they are the only
		// content that lives where the curve has stopped.
		//
		// The auto solver already refused to demand more than the reach allows (see the
		// maxRef at the ref-white solve). The MANUAL dial bypassed that entirely, so the
		// one setting a user is most likely to move by mistake was the one with no guard.
		// Same bound, both paths, divided by the trim too: exposure is multiplied into
		// the same placement gain, so a trim of +2 stops +1 from being safe.
		//
		// Deliberately NOT relaxed by the pre-compressor's authority, even though at
		// softKnee 0.21 / ratio 2.0 it pulls that 448 down to ~240. The compressor is a
		// dial (softKnee <= 0 disables it â€” a trap this project has already documented),
		// so a bound that relies on it is not a bound.
		if (bGt7Family) {
			m_fRefWhiteCeil = Gt7Reach(m_fHdrGt7Alpha) * (float)m_iSDRDisplayNits
			                  / (2.2f * Gt7TrimGain(m_iExposureTrim));
			if (m_fEffRefWhite > m_fRefWhiteCeil) {
				m_fEffRefWhite = m_fRefWhiteCeil;
			}
		} else {
			m_fRefWhiteCeil = 0.0f;   // Hable/Unplugged normalise by the MaxCLL ceiling, not by refWhite
		}
		cbuffer[19] = m_fEffRefWhite;
		// [20] the nonlinear chroma compensation exponent (1.0 = none).
		cbuffer[20] = m_fHdrChromaExp;

		// [21..23] the GT7 operator's two knobs (selection 8). These were the three
		// pad slots, so the buffer is STILL 24 floats / 96 bytes â€” no growth, and no
		// repeat of the 21-float (84-byte) CreateBuffer failure that produced a black
		// picture with nothing on screen to explain it. The NEXT field added here has
		// to take the array to 28, never 25/26/27 â€” which is what happened here.
		cbuffer[21] = m_fHdrGt7Blend;
		cbuffer[22] = m_fHdrGt7FadeStart;
		cbuffer[23] = m_fHdrGt7FadeEnd;
		// [24] GT7 Adapt (selection 10): weight of the measured scene peak in the
		// peak the curve maps FROM. Harmless for every other selection â€” only the
		// GT7 branch reads it, and only when the selection is 10.
		// The EFFECTIVE weight, not the dial: with no metadata to weigh against, the
		// measurement takes the whole vote (see bPeakFromMeta above).
		cbuffer[24] = m_fGt7AdaptEff;
		// [25] the shoulder's reach (GT7_ALPHA). Takes a padding slot, so the buffer
		// stays 28 floats / 112 bytes â€” no alignment risk.
		cbuffer[25] = m_fHdrGt7Alpha;
		cbuffer[26] = m_fHdrGt7Desat;   // luminance-linked chroma compression
		cbuffer[27] = m_fGamutCap;      // 709 capacity target for the gamut mapping
		// [28] who applies the mapping. The chroma pass is the last stage that can
		// change chroma, so when it runs the constraint belongs there; when the grade
		// is down, nothing downstream touches chroma and this shader is the right
		// place. Applying it in both would double-compress.
		cbuffer[28] = (m_bMLActive && m_pPSMLChroma) ? 0.0f : 1.0f;
		// [29..31] the Dynamic & Auto curve. Three floats that fully specify one
		// monotone transfer function, in three former padding slots. The buffer is
		// 40 floats / 160 bytes (see the declaration above); no existing offset moves.
		// (A GT7 placement/
		// protection split briefly occupied 29/30 and was reverted; see the guard note
		// in Render. These are unrelated values that happen to reuse the same padding.)
		// Until the first solve completes, x0 is sent as 0 and the shader falls through
		// to the plain curve rather than rendering a curve it has not been given.
		cbuffer[29] = m_fDynG;
		cbuffer[30] = m_fDynK;
		cbuffer[31] = m_bDynValid ? m_fDynX0 : 0.0f;
		cbuffer[33] = m_bDynValid ? m_fDynP : 1.0f;   // toe exponent, slot 33's padding

		// (The DV identity transfer and its cbuffer slots 34/35 were removed here: DV is
		// one case now â€” Hable plus the taste controls â€” whether it arrives from an
		// external player or from a file. The user's A/B across DV content settled it;
		// d96afab retains the transfer if it is ever wanted back.)
		// Precomputed 2^(trim/3) so the shader does one multiply, not a pow per pixel.
		cbuffer[36] = Gt7TrimGain(m_iExposureTrim);
		// S-curve taste, normalised to -1..1; the shader shapes in sRGB code space.
		cbuffer[37] = (float)m_iShadowLift / 5.0f;
		cbuffer[38] = (float)m_iPunch / 5.0f;
		// [39] the highlight CEILING in nits, from the master's own MaxCLL, or 0 when
		// the signal carries no static metadata (DV over HDMI, capture). The shader
		// turns 0 into upstream's fixed 4.8 x sdrNits, so metadata-free sources keep
		// today's picture exactly. Was padding; the buffer stays 40 floats / 160 B.
		cbuffer[39] = cllIsMetadata ? cll : 0.0f;
		// The ceiling the Unplugged curve will ACTUALLY divide by, published for every
		// CPU-side prediction. The shader's expression is
		//     ceilNits = (hableCeilNits > 10.0) ? hableCeilNits : (4.8 * sdrNits)
		// and on a metadata-free source those two differ by 6x: cll has already fallen
		// back through mMax to the Title-peak dial (floor 100), while the shader uses
		// 4.8 x sdrNits â€” 610 at a 127-nit target. Feeding the fallback to the model made
		// the band controller normalise its relative anchors by 100 nits while the curve
		// spread the range across 610, which is the disagreement the GT7 peak publish
		// above exists to prevent, arriving on the other curve.
		m_fHableCeilNits = (cbuffer[39] > 10.0f) ? cbuffer[39]
		                                         : 4.8f * (float)m_iSDRDisplayNits;
		// [32] GT7 debug view (0 = off). Slots 34, 35 and 39 are padding; the array is
		// FLOAT[40] and every CreateBuffer below sizes itself from sizeof(cbuffer), so
		// there is no second copy of this layout to keep in step. The shader's cbuffer
		// declares the same 40 in the same order -- that, not a comment, is the
		// contract.
		cbuffer[34] = m_carry ? 1.0f : 0.0f;
		cbuffer[32] = m_fHdrGt7Dbg;
	}

	if (m_pCorrectionConstants) {
		// Live proof the ACTIVE converter's constants are being rewritten: the
		// constant buffer contents follow every settings push (not per-frame).
		// curve= and gtB= are here so "I selected GT7 and nothing changed" is
		// answerable from one line: the clamped selection that reached the buffer,
		// not the one the UI asked for.
		// ad= is GT7 Adapt's scene-peak weight and sPk= the measured peak it blends
		// toward, so the anchor the shader actually used is one line's arithmetic:
		// peak = cll*(1-ad) + sPk*ad.
		// refW is the EFFECTIVE reference white (the solved value when auto exposure
		// is on) and avgN the scene mean in nits it was solved from, so "is auto
		// exposure doing anything" is answerable from one log line.
		// look= is a BUILD STAMP, not decoration: the .ax carries this C++ and the
		// shader compiled beside it, so a line that prints the stamp proves the
		// running filter is the build that has the windowed shadow operator and the
		// mid-pivot punch. A line WITHOUT it means an older .ax is loaded, which is
		// indistinguishable on screen from "the operator is weak" and has already
		// cost a debugging session. tr/sh/pu print the raw dial and the normalised
		// value the shader receives, so "the value never arrived" is separable from
		// "the value arrived and did nothing".
		TLog(perFramePush, L"renderer: [SHADER-CB] push buf=0x{:x} LuminanceScale={:.4f} sdrNits={} hlN={:.2f} clE={:.2f} curve={} gtB={:.2f} ad={:.2f} refW={:.1f} refCap={:.1f} sPk={:.1f} avgN={:.1f} dyn={} g={:.3f} k={:.3f} x0={:.1f} p={:.3f} look={} tr={} gain={:.3f} sh={} shN={:.2f} pu={} puN={:.2f} dbg={:.0f} ceil={:.0f}",
			(uintptr_t)m_pCorrectionConstants.p, 10000.0f / m_iSDRDisplayNits, m_iSDRDisplayNits,
			m_fHdrHighlightNeutral, m_fHdrChromaExp,
			discard<int>(m_iHdrLocalToneMappingType, TONE_CURVE_HABLE, 0, TONE_CURVE_DYNAMIC_AUTO),
			m_fHdrGt7Blend, m_fHdrGt7Adapt,
			m_fEffRefWhite, m_fRefWhiteCeil, m_HableScenePeakNits, m_MeanNitsSmooth,
			// The solved curve, so "did the solver run and with what" is one field
			// rather than an inference from the picture.
			(int)m_bDynValid, m_fDynG, m_fDynK, m_fDynX0, m_fDynP,
			kLookStamp, m_iExposureTrim, cbuffer[36], m_iShadowLift, cbuffer[37],
			m_iPunch, cbuffer[38], m_fHdrGt7Dbg, cbuffer[39]);
		m_pDeviceContext->UpdateSubresource(m_pCorrectionConstants, 0, nullptr, &cbuffer, 0, 0);
		// Arm the read-back: the next few correction draws report the buffer they
		// ACTUALLY had bound at b0 and its float values. [CBPROBE] absent after this
		// line = the correction draw is not running at all.
		// Not armed for a per-frame push with the debug flag closed: the auto
		// reference white and the Hable scene peak can re-push every frame, and each
		// arm is five trace lines plus a GPU sync -- that is 80 MB of "useful" log and
		// a self-inflicted stall. Settings pushes always arm it.
		if (!(perFramePush && !mpcvr::TraceVerbose())) {
			InterlockedExchange(&m_iCbProbeTicks, 5);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pCorrectionConstants));
	}
}

// Display calibration LUT. Text format per the .cube spec (Adobe/Resolve/Argyll):
//   LUT_3D_SIZE N            N^3 entries, red varying fastest
//   DOMAIN_MIN / DOMAIN_MAX  (assumed 0..1 â€” the only range DisplayCAL emits)
//   then N^3 "r g b" float rows
// A 1D shaper (LUT_1D_SIZE) is ignored in v1; DisplayCAL's 3D-only exports have none.
HRESULT CDX11VideoProcessor::LoadCubeLut(const char* utf8Path)
{
	// Unload first: a failed load must never leave a half-applied LUT on screen.
	m_bCubeLutEnabled = false;
	m_pCubeLutSRV.Release();
	m_pCubeLut.Release();
	m_iCubeLutSize = 0;

	m_bCubeLutFailed = false;   // ClipGuard 2.88.3
	if (!utf8Path || !utf8Path[0]) {
		if (!m_wsCubeLutName.empty()) m_bCubeLutHad = true;
		DLog(L"CDX11VideoProcessor::LoadCubeLut() : cleared (no path)");
		// S_OK: the requested end state â€” no LUT â€” is exactly what we now have.
		// S_FALSE here would be indistinguishable from a bad file to the caller.
		return S_OK;
	}
	if (!m_pDevice) {
		return E_FAIL;
	}

	wchar_t wpath[MAX_PATH] = {};
	MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, wpath, MAX_PATH);
	m_bCubeLutFailed = true;   // ClipGuard 2.88.3: until it loads
	m_bCubeLutHad = false;
	{
		// the name for the banner: <file>.txt's first line (the calibration writes it), else the file's name
		std::wstring wp(wpath);
		const size_t sl = wp.find_last_of(L"\\/");
		std::wstring nm = sl == std::wstring::npos ? wp : wp.substr(sl + 1);
		const size_t dot = nm.find_last_of(L'.');
		if (dot != std::wstring::npos) nm.resize(dot);
		m_wsCubeLutName = nm;
		const size_t pd = wp.find_last_of(L'.');
		if (pd != std::wstring::npos && (sl == std::wstring::npos || pd > sl)) {
			FILE* tf = nullptr;
			if (_wfopen_s(&tf, (wp.substr(0, pd) + L".txt").c_str(), L"rt, ccs=UTF-8") == 0 && tf) {
				wchar_t line[200] = {};
				if (fgetws(line, 200, tf)) {
					std::wstring d(line);
					while (!d.empty() && (d.back() == L'\n' || d.back() == L'\r' || d.back() == L' ')) d.pop_back();
					if (!d.empty()) m_wsCubeLutName = d;
				}
				fclose(tf);
			}
		}
	}

	int  size = 0;
	std::vector<float> lut;
	if (!cubetext::ReadKept(wpath, size, lut)) {
		DLog(L"CDX11VideoProcessor::LoadCubeLut() : cannot open the file");
		return E_FAIL;
	}

	const size_t want = (size_t)size * size * size;
	if (size < 2 || size > 128 || lut.size() != want * 3) {
		DLog(L"CDX11VideoProcessor::LoadCubeLut() : bad LUT (size={}, floats={})", size, lut.size());
		return E_FAIL;
	}

	// R32G32B32A32 avoids a float->half pass; 65^3 is 4.4 MB, uploaded once.
	std::vector<float> rgba(want * 4);
	for (size_t i = 0; i < want; ++i) {
		rgba[i * 4 + 0] = lut[i * 3 + 0];
		rgba[i * 4 + 1] = lut[i * 3 + 1];
		rgba[i * 4 + 2] = lut[i * 3 + 2];
		rgba[i * 4 + 3] = 1.0f;
	}

	D3D11_TEXTURE3D_DESC desc = {};
	desc.Width      = (UINT)size;
	desc.Height     = (UINT)size;
	desc.Depth      = (UINT)size;
	desc.MipLevels  = 1;
	desc.Format     = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.Usage      = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags  = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init = {};
	init.pSysMem          = rgba.data();
	init.SysMemPitch      = (UINT)size * 4 * sizeof(float);
	init.SysMemSlicePitch = (UINT)size * (UINT)size * 4 * sizeof(float);

	HRESULT hr = m_pDevice->CreateTexture3D(&desc, &init, &m_pCubeLut);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::LoadCubeLut() : CreateTexture3D failed {:#x}", hr);
		return hr;
	}
	hr = m_pDevice->CreateShaderResourceView(m_pCubeLut, nullptr, &m_pCubeLutSRV);
	if (FAILED(hr)) {
		m_pCubeLut.Release();
		return hr;
	}

	if (!m_pCubeLutSampler) {
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;   // hardware trilinear over the cube
		sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MaxLOD         = D3D11_FLOAT32_MAX;
		hr = m_pDevice->CreateSamplerState(&sd, &m_pCubeLutSampler);
		if (FAILED(hr)) {
			m_pCubeLutSRV.Release();
			m_pCubeLut.Release();
			return hr;
		}
	}

	m_iCubeLutSize    = size;
	m_bCubeLutEnabled = true;
	m_bCubeLutFailed  = false;   // ClipGuard 2.88.3
	DLog(L"CDX11VideoProcessor::LoadCubeLut() : loaded {}^3 LUT", size);
	return S_OK;
}

// The experimental tone curve. libplacebo builds its tone LUT on the CPU once
// per parameter change and lets the shader sample it â€” complex curves become
// practical, and each curve carries a tunable parameter instead of being one
// fixed shape. The scene statistics that drive it (features[0] = maxscl,
// features[1] = average, both in PQ) are the ones the Zion grade already
// extracts every frame, so this adds no readback of its own.
//
// The two IIR-smoothed inputs are the curve's dynamic part: the spline picks its
// pivot from the scene average, so an unsmoothed average makes the curve flicker
// on noise. The smoothing anchor is the same scene-jump test the gamma filter
// uses (a change in maxscl beyond 0.15 PQ is a cut, not a drift) â€” one policy
// for "has the scene changed", not two that can disagree.
void CDX11VideoProcessor::UpdateToneLut()
{
	if (m_iExperimentalToneMapper == 0 || !m_pDevice || !m_bMLFeaturesReady) {
		return;
	}

	const float featMax = m_MLFeatures[0];
	const float featAvg = m_MLFeatures[1];

	// The published cut flag first, the maxscl jump as a backstop. The old test alone
	// was 0.15 in PQ CODES â€” about two stops where film peaks live â€” so an ordinary
	// cut never tripped it and the spline's pivot glided to the new scene over ~10
	// frames. Read one frame late here (this runs before the anchor block restates the
	// flag), which costs a single frame of a half-second ramp: nothing.
	const bool sceneJumped = m_MLToneMaxSmooth < 0.0f || m_bSceneCut ||
	                         fabsf(featMax - m_MLToneMaxSmooth) > 0.15f;
	if (sceneJumped) {
		m_MLToneMaxSmooth = featMax;
		m_MLToneAvgSmooth = featAvg;
	} else {
		m_MLToneMaxSmooth = 0.10f * featMax + 0.90f * m_MLToneMaxSmooth;
		m_MLToneAvgSmooth = 0.10f * featAvg + 0.90f * m_MLToneAvgSmooth;
	}

	// The display's measured range. This IS the curve's output range â€” that is the
	// whole point of feeding the mapper display black and white.
	//
	// `iSDRDisplayNits` is the white in NITS. Do not compute 10000/sdrNits here:
	// that is LuminanceScale, the PQ decode scale the shader uses, and it is a
	// different quantity. Conflating them is what made this curve render 28% dark
	// at an 85-nit target (the table came out normalised to 117.6 instead of 85),
	// and it is invisible except by reading the output range back.
	const float displayNits = fmaxf((float)m_iSDRDisplayNits, 1.0f);

	ToneLutKey key;
	key.pqMin     = 0.0f;   // source nominal black: PQ code 0. DeckLink HDR10 carries
	                        // no usable min-luminance, so this is the honest default.
	// input_max is the SIGNAL's nominal peak, not the current frame's measured peak.
	//
	// This is the one place where following the measured statistics would be
	// wrong, and it is worth being explicit about why. libplacebo takes input_max
	// from the source colour space's nominal luma â€” the declared peak (MaxCLL, or
	// the mastering display peak) â€” and takes only input_avg from dynamic
	// per-scene metadata. Feeding the MEASURED peak in instead stretches every
	// scene to fill the display: a 40-nit night scene and a 1000-nit daylight
	// scene would come out the same brightness, which is auto-gain, not tone
	// mapping. It would also fight the Zion grade and the calibration LUT, both of
	// which assume the signal's own levels are preserved.
	//
	// 1000 nits is libplacebo's own fallback for HDR10 with no usable metadata
	// (see pl_color_space_nominal_luma and the SetHDR10ShaderParams guard below,
	// which substitutes 1000 for anything <= 10). The Title peak control replaces
	// it when the user knows better â€” and on this capture path they may be the only
	// source of the value, since the card cannot supply MaxCLL.
	key.pqMax     = exptm::LinearNitsToPq(std::clamp(m_fHdrTitlePeakNits, 100.0f, 4000.0f));
	key.pqAvg     = m_MLToneAvgSmooth;   // measured: this is the pivot's input
	key.contrast  = m_fToneLutContrast;
	key.pivotScale = std::clamp(m_fToneLutPivotScale, 0.0f, 1.0f);
	key.dispNits  = displayNits;
	key.blackNits = m_fHdrDisplayMinNits;

	// Rebuild only when something the curve is built from actually moved.
	//
	// The configuration fields are compared EXACTLY: a change to those is a user
	// action and must take effect on the next frame, not when the scene drifts.
	//
	// The rate limit has to be on TIME rather than on the size of the change: the
	// IIR steps ~2/1000 PQ per frame, so any deadband small enough to be invisible
	// is also small enough to be cleared every frame â€” measured at 24 rebuilds/s
	// with a 2/1000 deadband, i.e. no throttling at all. One rebuild every 6th
	// frame, plus an immediate one on a cut or a config change, keeps the curve
	// responsive for a quarter of the cost.
	//
	// Only pqAvg can move at runtime; pqMax is a configuration value now (the Title
	// peak), so it is compared with the configuration fields rather than deadbanded.
	const bool statsMoved = fabsf(key.pqAvg - m_ToneLutKey.pqAvg) > 2e-3f;
	const bool configChanged = key.pqMin != m_ToneLutKey.pqMin ||
	                           key.pqMax != m_ToneLutKey.pqMax ||
	                           key.contrast != m_ToneLutKey.contrast ||
	                           key.pivotScale != m_ToneLutKey.pivotScale ||
	                           key.dispNits != m_ToneLutKey.dispNits ||
	                           key.blackNits != m_ToneLutKey.blackNits;
	m_nToneLutFrame++;
	const bool rateOk = sceneJumped || (m_nToneLutFrame % 6 == 0);
	if (m_bToneLutReady) {
		if (!statsMoved && !configChanged) return;  // nothing to do
		if (!configChanged && !rateOk) return;      // moved, but rate-limited
	}

	exptm::Params p;
	p.input_min  = exptm::LinearNitsToPq(key.pqMin);
	p.input_max  = key.pqMax;
	// The scene average drives ONLY the spline's knee/pivot (St2094PickKnee), and a
	// bright average is what lifts the shadow band into a high black floor. Scaling
	// it here is the litmus dial: lower = pivot sits lower = deeper blacks, with the
	// highlight shoulder untouched. 1.0 = libplacebo as-is.
	p.input_avg  = key.pqAvg * key.pivotScale;
	p.output_min = exptm::LinearNitsToPq(key.blackNits);
	p.output_max = exptm::LinearNitsToPq(key.dispNits);
	p.spline_contrast = key.contrast;

	exptm::InferParams(p);
	// InferParams can lift input_max, so publish the INFERRED axis â€” the shader
	// indexes with these, and an axis that disagrees with the table mis-maps the
	// whole curve while still looking like a plausible picture.
	key.pqMax = p.input_max;

	std::vector<float> table(kToneLutSize);
	// Display-relative (0 = the display's black, 1 = its white), which is what the
	// shader's plain pow(v, 1/2.2) encodes â€” see SplineLut().
	exptm::SplineLut(table.data(), kToneLutSize, p);

	if (!m_pToneLut) {
		// R32_FLOAT, 1D as a 1024x1 2D texture: D3D11 has no 1D textures, and a
		// 2D one with height 1 is what every other 1D LUT here does too.
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width      = (UINT)kToneLutSize;
		desc.Height     = 1;
		desc.MipLevels  = 1;
		desc.ArraySize  = 1;
		desc.Format     = DXGI_FORMAT_R32_FLOAT;
		desc.SampleDesc = { 1, 0 };
		desc.Usage      = D3D11_USAGE_DEFAULT;   // updated per scene
		desc.BindFlags  = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SUBRESOURCE_DATA init = {};
		init.pSysMem     = table.data();
		init.SysMemPitch = (UINT)kToneLutSize * sizeof(float);

		HRESULT hr = m_pDevice->CreateTexture2D(&desc, &init, &m_pToneLut);
		if (FAILED(hr)) {
			DLog(L"CDX11VideoProcessor::UpdateToneLut() : CreateTexture2D failed {:#x}", hr);
			m_bToneLutReady = false;
			return;
		}
		hr = m_pDevice->CreateShaderResourceView(m_pToneLut, nullptr, &m_pToneLutSRV);
		if (FAILED(hr)) {
			m_pToneLut.Release();
			m_bToneLutReady = false;
			return;
		}
		if (!m_pToneLutSampler) {
			D3D11_SAMPLER_DESC sd = {};
			sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;   // linear between entries
			sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;       // above the peak -> display white
			sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
			sd.MaxLOD         = D3D11_FLOAT32_MAX;
			if (FAILED(m_pDevice->CreateSamplerState(&sd, &m_pToneLutSampler))) {
				m_pToneLutSRV.Release();
				m_pToneLut.Release();
				m_bToneLutReady = false;
				return;
			}
		}
	} else {
		m_pDeviceContext->UpdateSubresource(m_pToneLut, 0, nullptr, table.data(),
		                                           (UINT)kToneLutSize * sizeof(float), 0);
	}

	m_bToneLutReady = true;
	m_ToneLutKey = key;
	m_nToneLutBuilds++;
	// The curve's axis lives in the correction cbuffer, which is only re-uploaded
	// by SetShaderLuminanceParams â€” push it so a scene change takes effect on this
	// frame rather than at the next unrelated settings change.
	SetShaderLuminanceParams();

	DLog(L"CDX11VideoProcessor::UpdateToneLut() : mapper {} rebuilt, PQ {:.4f}..{:.4f} avg {:.4f} contrast {:.2f}",
	     m_iExperimentalToneMapper, key.pqMin, key.pqMax, key.pqAvg, key.contrast);
}

void CDX11VideoProcessor::SetHDR10ShaderParams(float masteringMinLuminanceNits, float masteringMaxLuminanceNits,
											   float maxCLL, float maxFALL,
											   float displayMaxNits, int toneMappingType)
{
	if (masteringMinLuminanceNits <= 0.f) masteringMinLuminanceNits = 0.f;
	if (masteringMaxLuminanceNits <= 10.f) masteringMaxLuminanceNits = 1000.f;
	if (maxCLL <= 10.f) maxCLL = masteringMaxLuminanceNits;
	if (maxFALL <= 1.f) maxFALL = maxCLL;
	if (displayMaxNits < 100.f || displayMaxNits > 10000.f) displayMaxNits = 1000.f;
	if (toneMappingType < 1 || toneMappingType > 6) toneMappingType = 1;

	const HDRParamsConstantBuffer_t cbuffer = {
		masteringMinLuminanceNits, masteringMaxLuminanceNits,
		maxCLL, maxFALL,
		displayMaxNits, static_cast<UINT>(toneMappingType),
		m_fHdrDisplayMinNits
	};

	if (!m_pPSHDR10ToneMapping) {
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSHDR10ToneMapping, IDF_PS_11_HDR10_TONEMAP));
		DLogIf(m_pPSHDR10ToneMapping, L"CDX11VideoProcessor::SetHDR10ShaderParams() : m_pPSHDR10ToneMapping({}) created", m_iHdrLocalToneMappingType);

		UpdatePostScaleTexures();
	}

	if (m_pHDR10ToneMappingConstants) {
		if (memcmp(&m_lastHDRParamsConstantBuffer, &cbuffer, sizeof(cbuffer)) == 0) {
			return;
		}

		m_pDeviceContext->UpdateSubresource(m_pHDR10ToneMappingConstants, 0, nullptr, &cbuffer, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pHDR10ToneMappingConstants);
		if (FAILED(result)) {
			DLog(L"SetHDR10ShaderLuminanceParams() failed to create m_pHDR10ToneMappingConstants. Error: {}", result);
		}
		EXECUTE_ASSERT(S_OK == result);
	}

	m_lastHDRParamsConstantBuffer = cbuffer;
}

void CDX11VideoProcessor::SetDolbyVisionDynamicParams()
{
	const DoViDynamicConstantsBuffer_t cbuffer = {
		m_DoviExtensionMetadata.L2.trim_chroma_weight - 0.5f, m_DoviExtensionMetadata.L2.trim_saturation_gain - 0.5f,
		m_DoviExtensionMetadata.L2.trim_slope + 0.5f, m_DoviExtensionMetadata.L2.trim_offset - 0.5f, m_DoviExtensionMetadata.L2.trim_power + 0.5f,
		static_cast<UINT>(m_DoviExtensionMetadata.L2.present)
	};

	if (m_pDoViDynamicConstants) {
		if (memcmp(&m_lastDoViDynamicConstantsBuffer, &cbuffer, sizeof(cbuffer)) == 0) {
			return;
		}

		m_pDeviceContext->UpdateSubresource(m_pDoViDynamicConstants, 0, nullptr, &cbuffer, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoViDynamicConstants);
		if (FAILED(result))
		{
			DLog(L"SetDolbyVisionDynamicParams() failed to create m_pDoViDynamicConstants. Error: {}", result);
		}
		EXECUTE_ASSERT(S_OK == result);
	}

	m_lastDoViDynamicConstantsBuffer = cbuffer;

#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

void CDX11VideoProcessor::InitMLResources()
{
	if (m_bMLResourcesReady || !m_pDevice) return;

	DLog(L"CDX11VideoProcessor::InitMLResources() creating shaders...");
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSMLGamma, IDF_PS_11_ML_GAMMA));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSMLShadow, IDF_PS_11_ML_SHADOW));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSMLHighlight, IDF_PS_11_ML_HIGHLIGHT));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSMLDownsample, IDF_PS_11_ML_DOWNSAMPLE));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSMLBars, IDF_PS_11_ML_BARS));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSFaceDown, IDF_PS_11_ML_FACE_DOWN));
	// The taste stage is NOT part of the grade: it must exist (and draw) whether or
	// not the ML grade is enabled, because the dials are the user's own settings.
	// A failed create leaves m_pPSTaste null, GetPostScaleSteps() then stops counting
	// it, and the dials do nothing visibly -- which is why the failure is logged.
	if (FAILED(CreatePShaderFromResource(&m_pPSTaste, IDF_PS_11_ML_TASTE))) {
		DLog(L"InitMLResources() TASTE shader failed -- exposure/shadow/punch will NOT apply");
		m_pPSTaste.Release();
	}
	{
		struct { float lift, punch, gain, active, dbg, p0, p1, p2; } tasteInit = { 0.f, 0.f, 1.f, 0.f, 0.f };
		D3D11_BUFFER_DESC bt = { sizeof(tasteInit), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
		D3D11_SUBRESOURCE_DATA st = { &tasteInit };
		if (FAILED(m_pDevice->CreateBuffer(&bt, &st, &m_pTasteParams))) {
			DLog(L"InitMLResources() taste cbuffer failed -- exposure/shadow/punch will NOT apply");
			m_pTasteParams.Release();
		}
	}
	{
		struct { float IsPQ; float pad[3]; } faceDownInit = {};
		D3D11_BUFFER_DESC bd = { sizeof(faceDownInit), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
		D3D11_SUBRESOURCE_DATA sd = { &faceDownInit };
		m_pDevice->CreateBuffer(&bd, &sd, &m_pFaceDownParams);
	}
	DLog(L"CDX11VideoProcessor::InitMLResources() shaders OK");

	if (SUCCEEDED(LoadSkinLUT())) {
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSMLChroma, IDF_PS_11_ML_CHROMA));
	} else {
		DLog(L"CDX11VideoProcessor::InitMLResources() skin LUT missing; chroma tuning disabled");
	}

	DLog(L"CDX11VideoProcessor::InitMLResources() creating textures...");
	CreateMLTextures();
	if (FAILED(CreateSkyMaskTexture())) {
		DLog(L"CDX11VideoProcessor::InitMLResources() sky mask texture failed; overlay disabled");
	}
	CreateSkinGateTexture();   // Poisson skin gate (t4); created fresh even on device reset
	if (FAILED(CreateSkySegTextures())) {
		DLog(L"CDX11VideoProcessor::InitMLResources() sky seg preview textures failed; seg disabled");
	}

	if (!m_pMLParams) {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(MLParams_t),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pMLParams));
	}

	m_bMLResourcesReady = true;
	DLog(L"CDX11VideoProcessor::InitMLResources() all ML GPU resources ready");
}

void CDX11VideoProcessor::UpdateMLActive()
{
	// Models and GPU resources are loaded at construction / SetDevice time.
	// This method only toggles the active flag based on source and settings.
	InitMLDebug();

	const bool bAutoReady = (m_iMLMode == ML_Auto) && m_bMLGammaModelLoaded;
	// ML grade applies to both HDR and SDR sources: the grade shaders already
	// select IsPQ=1/0 from the swapchain (never from SourceIsHDR), so native SDR
	// (Blu-ray Rec.709/BT.1886) takes the gamma-2.2 SDR path identically to an
	// HDR file after tone-mapping. Gate on enable + mode only.
	// ClipGuard 2.44.3: SDR sources are already graded for SDR; the ML grade
	// re-graded them (brighter, colour boosted, strong blues clipped flat), so it
	// runs on HDR sources only. The ML setting is kept and applies to HDR.
	const bool bActive = m_bML && (m_iMLMode == ML_Manual || bAutoReady) && SourceIsHDR();

	// Only the ACTIVE flag toggles; the preloaded resources persist.
	if (bActive == m_bMLActive) {
		return;
	}
	m_bMLActive = bActive;
	// 2.137.0 (from Unplugged 2.3.0): the first frame of the new state runs the ML steps as a
	// copy: the params and the feature textures were just reset and the step count changed, so
	// that frame was drawn with reset parameters (a visible flash).
	m_bMLTransition = true;

	// Transition: reset per-activation state, not resources.
	m_lastMLParams = {};
	m_bMLFeaturesReady = false;
	m_bMLFeaturesStale = false;
	m_bMLConvertSeen = false;
	m_MLIIRGamma = 1.0f;
	m_MLPrevL1Max = -1.0f;
	m_MLRawTexture = 0.0f;
	m_MLTextureSmooth = 0.0f;
	m_MLBarDetected = {};
	m_MLCropTop = 0;
	m_MLCropBot = ML_DOWNSAMPLE_H - 1;
	m_MLCropAge = 0;
	m_fMLBarTop = 0.0f;
	m_fMLBarBot = 1.0f;
	DLogIf(m_bMLActive, L"CDX11VideoProcessor::UpdateMLActive() ML grade active (mode {})", m_iMLMode);
	UpdatePostScaleTexures();
}

// CPU-side equivalents of the HLSL intrinsics the mirrored chain uses. Named to match
// the shader so the two implementations read side by side and stay in step.
static inline float satf(float v) { return fminf(1.0f, fmaxf(0.0f, v)); }
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }
static inline float smoothstepf2(float e0, float e1, float x)
{
	const float t = satf((x - e0) / fmaxf(e1 - e0, 1e-6f));
	return t * t * (3.0f - 2.0f * t);
}

// The grade chain in I_norm space, mirrored from ps_ml_gamma.hlsl applyToneCurve with
// sky = 0 (the global path) and the legacy multiplicative toe removed (the controller
// owns the shadow band through the additive pedestal instead, because a gain cannot
// lift a pixel that is already at zero).
//   w  = linear fraction of white delivered by the tone curve
//   x  = PQ(I) / 0.5893       (I_norm: the grade's ACTUAL domain â€” a normalised PQ
//                              code, NOT a linear fraction. ps_ml_gamma divides
//                              ictcp.x by SDR_I_PEAK_PQ = 0.5893, the PQ code of 203
//                              nits. Mirroring this in linear space made the solver
//                              invert a curve the shader does not implement, and it
//                              DARKENED a dark scene instead of lifting it.)
//   0. toe slope: x  = knee * (x/knee)^S          (S<1 expands shadows, 0 and knee fixed)
//   1. gamma:     x  = lerp(x, x^(1/G), fade(x) * (1 - hi_g(x)))
//   2. rolloff:   x += R * t^2 * (1-x), t = (x - kneeHi) / (1 - kneeHi)
// Returns the delivered linear fraction of white for one source anchor.
//
// The shadow actuator is the SLOPE, not a pedestal: an additive offset lifts black to
// grey and veils the picture (measured by eye as "a grey layer on top" of a dark tent
// interior), because it adds the same amount to a pixel at 0 and to one at 0.01 and so
// cannot reveal detail that sits near the floor. A power below the knee keeps 0 at 0
// and the knee fixed while expanding everything between in log â€” the code span dark
// detail occupies moves up out of the invisible floor with its contrast intact.
// baseG/baseR are the model grade's own gamma and rolloff. The controller solves for
// CORRECTIONS on top of them, not replacements: on a dark scene every anchor sits
// inside the gamma stage's fade-gate blind zone, so a solver that replaces gamma
// returns ~1.0 there and silently deletes the lift the model was providing (face
// luma halved, measured). Parameterising the solve as base + correction keeps the
// model's judgement as the prior and makes the controller the closed loop on top.
static float GradeChainDelivered(float w, float S, float G, float R,
                                 float kneeShadow, float guard, float kneeHi, float sdrNits,
                                 float baseG, float baseR)
{
	const float kIPeak = 0.5893f;                 // SDR_I_PEAK_PQ, ictcp.hlsl
	float x = exptm::LinearNitsToPq(w * sdrNits) / kIPeak;

	if (S < 0.999f && x > 0.0f && x < kneeShadow) {
		x = kneeShadow * powf(x / kneeShadow, S);
	}

	const float gEff = baseG + (G - 1.0f);
	const float rEff = baseR + R;
	if (gEff != 1.0f && x > 0.001f && x < 0.999f) {
		const float fade = smoothstepf2(0.08f, 0.45f, x);
		const float hi_g = smoothstepf2(guard, 0.98f, x);
		x = lerpf(x, powf(x, 1.0f / gEff), fade * (1.0f - hi_g));
	}

	if (fabsf(rEff) > 0.005f && x > kneeHi && x < 0.995f) {
		const float span = fmaxf(1.0f - kneeHi, 0.01f);
		const float t = (x - kneeHi) / span;
		x = satf(x + rEff * t * t * (1.0f - x));
	}

	return exptm::PqToLinearNits(x * kIPeak) / sdrNits;
}

// Joint solve: three band targets (delivered linear fractions of white) in, the three
// actuator values out. Coordinate-descent Newton on the analytic chain â€” each actuator
// is monotone in its own band, so per-anchor secant steps converge in a handful of
// iterations.
//
// This is the point of the controller. The three grade stages compose sequentially in
// the shader, but every model behind them was trained as if it acted ALONE on the
// source. Stacking three solo-trained corrections is not the sum of their intents:
// a power applied after an additive lift rescales that lift, and neither knows.
// Solving the composition jointly means the gamma the solver returns already accounts
// for the pedestal it is also returning.
static void SolveGrade(const float wAnchor[3], const float wTarget[3],
                       float kneeShadow, float guard, float kneeHi, float sdrNits,
                       float baseG, float baseR,
                       float& outS, float& outG, float& outR)
{
	// Gauss-Newton on the full 3x3 Jacobian, damped, with a trust region.
	//
	// Two earlier versions assigned each actuator to one band (slope->p25,
	// gamma->p50, rolloff->p95) and took a secant step per axis. Both failed
	// silently, and the CTL log is what showed how: on a dark scene every anchor
	// sits below x=0.08 in the grade's PQ-normalised space, where the gamma stage's
	// fade gate is exactly zero, while the rolloff only acts above x~0.7. So the mid
	// band's error was invisible to gamma, the shadow band's target was ~0 so slope
	// saw no error, every secant derivative came back zero, and the solver returned
	// IDENTITY against residuals of 20x (wA 0.0002 vs wT 0.0042). Axis assignment is
	// whack-a-mole on a chain whose stages switch on and off with level; the Jacobian
	// asks, per iteration, which actuator CAN move which band, and uses whatever can.
	const float lo[3] = { 0.50f, 0.60f, -0.30f };
	const float hi[3] = { 1.00f, 1.60f,  0.40f };
	const float eps[3] = { 0.02f, 0.05f, 0.02f };
	float p[3] = { outS, outG, outR };

	auto delivered = [&](int a, const float q[3]) {
		return GradeChainDelivered(wAnchor[a], q[0], q[1], q[2], kneeShadow, guard, kneeHi,
		                           sdrNits, baseG, baseR);
	};

	for (int iter = 0; iter < 8; iter++) {
		float f[3], J[3][3];
		for (int a = 0; a < 3; a++) {
			f[a] = delivered(a, p) - wTarget[a];
		}
		for (int j = 0; j < 3; j++) {
			float q[3] = { p[0], p[1], p[2] };
			// Probe in a direction that has ROOM. At a bound, a forward probe clamps
			// back onto the current value, the step is zero, the Jacobian column is
			// zero, and that actuator becomes invisible to the solve -- observed live
			// as S frozen at 1.000 while G and R pinned at their bounds trying to do
			// slope's job. Same bug as the secant version, one level deeper.
			const float dir = (q[j] + eps[j] <= hi[j]) ? eps[j] : -eps[j];
			const float bumped = fminf(fmaxf(q[j] + dir, lo[j]), hi[j]);
			const float step = bumped - q[j];
			if (fabsf(step) < 1e-9f) {
				J[0][j] = J[1][j] = J[2][j] = 0.0f;
				continue;
			}
			q[j] = bumped;
			for (int a = 0; a < 3; a++) {
				J[a][j] = (delivered(a, q) - wTarget[a] - f[a]) / step;
			}
		}

		// Freeze axes the anchors cannot see. On a dark scene every anchor sits below
		// the rolloff knee, so R's Jacobian column is zero and the axis is
		// unconstrained -- observed live drifting to +0.4 and staying there, lifting
		// highlights nobody asked for while G was spent correcting p95 instead of the
		// mid. An actuator with no observable effect must hold neutral, not wander.
		const float neutral[3] = { 1.0f, 1.0f, 0.0f };
		bool fixed[3] = { false, false, false };
		for (int j = 0; j < 3; j++) {
			const float colNorm = fabsf(J[0][j]) + fabsf(J[1][j]) + fabsf(J[2][j]);
			if (colNorm < 1e-5f) {
				fixed[j] = true;
				p[j] = neutral[j];
			}
		}

		// Band weights. The highlight band is already protected by the curve's soft
		// ceiling and the gamut capacity map; letting it compete equally with shadow
		// and mid for a shared gamma made the solver trade the face for the sky on
		// dark scenes (measured: face luma halved). Shadow and mid lead.
		const float W[3] = { 1.0f, 1.0f, 0.30f };

		// Weighted normal equations with Levenberg damping: (J'WJ + lI) d = -J'Wf.
		float A[3][3], b[3];
		for (int i = 0; i < 3; i++) {
			b[i] = 0.0f;
			for (int j = 0; j < 3; j++) {
				A[i][j] = 0.0f;
				if (fixed[i] || fixed[j]) continue;
				for (int a = 0; a < 3; a++) {
					A[i][j] += W[a] * J[a][i] * J[a][j];
				}
			}
			if (fixed[i]) continue;
			for (int a = 0; a < 3; a++) {
				b[i] -= W[a] * J[a][i] * f[a];
			}
		}
		const float scale = fmaxf(fmaxf(fabsf(A[0][0]), fabsf(A[1][1])), fabsf(A[2][2]));
		for (int i = 0; i < 3; i++) {
			A[i][i] += 1e-4f * fmaxf(scale, 1e-8f);
		}

		// 3x3 solve, Gauss-Jordan with partial pivoting.
		float d[3] = { 0.0f, 0.0f, 0.0f };
		float M[3][4];
		for (int i = 0; i < 3; i++) {
			M[i][0] = A[i][0]; M[i][1] = A[i][1]; M[i][2] = A[i][2]; M[i][3] = b[i];
		}
		bool ok = true;
		for (int c = 0; c < 3 && ok; c++) {
			int piv = c;
			for (int r = c + 1; r < 3; r++) {
				if (fabsf(M[r][c]) > fabsf(M[piv][c])) piv = r;
			}
			if (fabsf(M[piv][c]) < 1e-12f) { ok = false; break; }
			for (int j = c; j < 4; j++) { std::swap(M[c][j], M[piv][j]); }
			for (int r = 0; r < 3; r++) {
				if (r == c) continue;
				const float fct = M[r][c] / M[c][c];
				for (int j = c; j < 4; j++) M[r][j] -= fct * M[c][j];
			}
		}
		if (!ok) {
			break;                       // singular: hold the current point
		}
		for (int i = 0; i < 3; i++) {
			d[i] = M[i][3] / M[i][i];
		}

		float maxStep = 0.0f;
		for (int j = 0; j < 3; j++) {
			const float step = fminf(fmaxf(d[j], -0.5f), 0.5f);
			p[j] = fminf(fmaxf(p[j] + step, lo[j]), hi[j]);
			maxStep = fmaxf(maxStep, fabsf(step));
		}
		if (maxStep < 1e-4f) {
			break;
		}
	}

	outS = p[0]; outG = p[1]; outR = p[2];
}

// CPU mirror of the GT7 path in ps_convert_pq_to_sdr.hlsl / convert/gt7_tonemap.hlsl:
// for one SOURCE luminance in nits, return the ENCODED (gamma-2.2, 0..1) value the
// correction pass will hand to the grade. This is what lets the grade know what the
// curve is about to deliver without measuring anything â€” the curve is closed-form
// and every input to it is already on this side of the API.
//
// The constants MUST stay in step with the shader. If GT7_ALPHA, GT7_LINEAR_SECTION
// or kGT7RangeFit changes there, this stops predicting and the mid-tone target goes
// quietly wrong, so they are named here rather than folded into one expression.
static float PredictGt7RelLinear(float srcNits, float refWhiteNits, float peakNits, float ceilingNits,
                                 float alpha, float trimGain = 1.0f)
{
	if (srcNits <= 0.0f || peakNits <= 0.0f || ceilingNits <= 0.0f) {
		return 0.0f;
	}
	const float kGT7RangeFit   = 2.2f;    // ps_convert_pq_to_sdr.hlsl
	const float kGT7LinearSec  = 0.444f;  // GT7_LINEAR_SECTION, gt7_tonemap.hlsl
	// The user's reach, with the shader's own "0 means unset" fallback applied
	// identically. This MUST track gt7Alpha: the mid-tone target solves against this
	// prediction, so a prediction that ignores the curve's actual alpha computes a
	// gamma for a curve that is not running.
	const float kGT7Alpha      = (alpha > 0.001f) ? alpha : 0.25f;

	// trimGain is the exposure trim, and it belongs in the gain for the same reason it
	// belongs in the shader's: the placement IS the gain. Left out, this model would
	// predict the curve without the lift the curve is actually applying, and the
	// mid-tone solve that consumes it would push gamma to correct an error that is not
	// on screen â€” fighting the user's exposure dial by a factor that scales with trim.
	// The comment above ("the constants MUST stay in step with the shader") is the same
	// rule, and the fade reference in the shader is the first casualty of ignoring it.
	const float gain = kGT7RangeFit * refWhiteNits / peakNits * trimGain;
	const float x    = srcNits * gain;                 // the operator's own units

	const float k    = (kGT7LinearSec - 1.0f) / (kGT7Alpha - 1.0f);
	const float kA   = ceilingNits * kGT7LinearSec + ceilingNits * k;
	const float kB   = -ceilingNits * k * expf(kGT7LinearSec / k);
	const float kC   = -1.0f / (k * ceilingNits);
	const float knee = kGT7LinearSec * ceilingNits;

	float out;
	if (x >= knee) {
		out = kA + kB * expf(x * kC);                  // the exponential shoulder
	} else {
		out = x;      // GT7_TOE_STRENGTH is 1.0 in this port, so the toe branch IS
		              // identity â€” which is why this prediction is simple.
	}
	out = fminf(out, ceilingNits);                     // min(blended, ceiling), as GT does
	return fmaxf(out / ceilingNits, 0.0f);             // linear fraction of white
}

// CPU mirror of hable() / ToneMappingHablePeak (Shaders/convert/hdr_tone_mapping.hlsl).
// The constants are copied rather than re-derived: this is the
// Unplugged curve, and a model that disagrees with the shader is the exact failure the
// GT7 peak publish above was introduced to prevent.
static float HableCurve(float x)
{
	const float A = 0.15f, B = 0.50f, C = 0.10f, D = 0.20f, E = 0.02f, F = 0.30f;
	return ((x * (A * x + (C * B)) + (D * E)) / (x * (A * x + B) + (D * F))) - E / F;
}

float CDX11VideoProcessor::PredictDeliveredRelLinear(float srcNits) const
{
	if (srcNits <= 0.0f || m_iSDRDisplayNits <= 0) {
		return 0.0f;
	}
	const float sdrN  = (float)m_iSDRDisplayNits;
	const float trimG = Gt7TrimGain(m_iExposureTrim);

	switch (m_iHdrLocalToneMappingType) {
	case TONE_CURVE_REFERENCE:
		// Exactly the shader's order: the trim multiplies the input BEFORE the curve
		// (a display-referred Hable absorbs it in the shoulder), and the divisor is the
		// ceiling the shader will use â€” m_fHableCeilNits, not the raw metadata value.
		// Clamped to 1.0 because that is what the shader's own headroom fit plus
		// saturate() do to anything above the ceiling.
		{
			const float div = fmaxf(HableCurve(fmaxf(m_fHableCeilNits, 1.0f) / sdrN), 1e-4f);
			return std::clamp(HableCurve((srcNits / sdrN) * trimG) / div, 0.0f, 1.0f);
		}
	case TONE_CURVE_GT7:
	case TONE_CURVE_GT7_ADAPT:
		return PredictGt7RelLinear(srcNits, m_fEffRefWhite, m_fCurvePeakNits, sdrN,
		                           m_fHdrGt7Alpha, trimG);
	default:
		// ACES / Reinhard / Mobius / BT.2390 / ST.2094 / spline / dynamic have no CPU
		// model. Returning 0 would pin every band target to white and hand the controller
		// full authority over a picture it cannot see, so the GT7 shape is used as the
		// reference model on those curves. They are not supported shipping surfaces â€”
		// the rail offers Unplugged and GT7 Adapt â€” and this is where to look first if
		// one of them ever starts behaving oddly with the grade on.
		return PredictGt7RelLinear(srcNits, m_fEffRefWhite, m_fCurvePeakNits, sdrN,
		                           m_fHdrGt7Alpha, trimG);
	}
}

float CDX11VideoProcessor::PredictDeliveredEncoded(float srcNits) const
{
	return powf(PredictDeliveredRelLinear(srcNits), 1.0f / 2.2f);
}


// Where GT7's shoulder lands on the ceiling, as a multiple of it â€” the CPU mirror of
// the algebra in gt7_tonemap.hlsl (solve shoulder(x) = peak for x/peak). 1.47 at
// alpha 0.25, 1.87 at 0.10, 2.67 at 0.02. This is the most exposure the curve can
// carry before highlights flatten, so it is the only honest upper bound on refWhite.
static float Gt7Reach(float alpha)
{
	const float LS = 0.444f;                       // GT7_LINEAR_SECTION
	const float a  = (alpha > 0.001f && alpha < 0.999f) ? alpha : 0.25f;
	const float k  = (LS - 1.0f) / (a - 1.0f);
	return LS + k * logf(k / (LS + k - 1.0f));
}

// Median of a small window, by insertion sort into a local copy. kShotHist is 8, so
// this is a handful of compares per cut â€” never per pixel, never per frame.
//
// A median and not a mean BECAUSE of what a shot ensemble contains: a montage of
// matched coverage will include the odd insert or lens flare that is nothing like
// the rest of the scene, and a mean lets that outlier move the scene's level. The
// median of eight shots cannot be moved by one of them.
static float MedianOf(const float* v, int n)
{
	if (n <= 0) return 0.0f;
	float t[16];
	const int m = (n > 16) ? 16 : n;
	for (int i = 0; i < m; ++i) t[i] = v[i];
	for (int i = 1; i < m; ++i) {
		const float x = t[i];
		int j = i - 1;
		while (j >= 0 && t[j] > x) { t[j + 1] = t[j]; --j; }
		t[j + 1] = x;
	}
	return (m & 1) ? t[m >> 1] : 0.5f * (t[m / 2 - 1] + t[m / 2]);
}

// -----------------------------------------------------------------------------
// THE DYNAMIC & AUTO CURVE â€” one solved transfer function instead of a chain of
// scalars that each secretly implement part of one.
//
//     code(nits) = 1 - exp( -k * (nits / x0)^g )
//
// Monotone, smooth, asymptotic to 1.0. It cannot clip, so there is nothing to dial
// and nothing to constrain against clipping.
//
// All three parameters are DETERMINED, none is chosen:
//
//   g   from the scene's own dynamic range. Asking "where should p50 and p99.5 land"
//       of this shape and dividing the two equations leaves
//           g = ln( ln(1/(1-M995)) / ln(1/(1-M50)) ) / ln( p99.5 / p50 )
//       so a narrow-range interior gets g near 1 and a night scene with a lamp gets a
//       low g that opens the shadows. That is not a tuned behaviour â€” it falls out of
//       the two placement targets.
//   k   from the mean target, by bisection over the source quantile table.
//   x0  anchored at the scene's own p99.5.
//
// And because x0 IS p99.5, the delivered value AT the highlight is exactly 1-exp(-k),
// so the highlight placement window is a clamp on one number rather than a second
// search. That is the whole reason this is cheap enough to run per scene.
//
// THE WINDOW IS THE PRIORITY, AND IT IS A HOUSE DECISION (option A, 2026-10-05).
// On the real frames measured in _gt7probe, the mean target and the highlight floor
// are jointly infeasible about 2 times in 12: a scene with a 2.6-nit mean and a 226-nit
// lamp cannot put its average at 0.216 of white AND keep its highlights at 0.85 â€” that
// asks for more separation than the panel has. Something must yield, and the answer
// chosen is that the highlights do not. Clamping k to the window implements exactly
// that: the mean lands wherever it can, and the ceiling also stops the opposite
// failure, where a bright scene pushes p99.5 against the asymptote and crushes the top
// percentile into white (measured at 00:36:55, delivered p99.5 = 0.990).
// -----------------------------------------------------------------------------
void CDX11VideoProcessor::SolveDynamicAutoCurve()
{
	if (!m_bMLFeaturesReady) return;

	// Source distribution, in nits. The quantile table is measured over the CONTENT
	// rows for the same reason the anchor peak is: player chrome and subtitles in the
	// letterbox bars must not be allowed to move a quantity that places the whole
	// image. It is also why the six model percentiles in features[] cannot be used
	// here â€” they deliberately report the full frame, and they exclude the lower half
	// where the delivered mean is actually made.
	// The LATCHED table. See m_MLQuantilesLocked: the solve must integrate over the
	// scene's distribution, not this frame's, or g chases content movement inside a
	// shot while holding a target that is locked â€” a contrast pump with stable
	// brightness, which is exactly what the 60 s trace showed.
	const float* qsrc = (m_MLQuantilesLocked[ML_QUANT_N - 1] > 0.0f)
	                    ? m_MLQuantilesLocked : m_MLQuantiles;
	float q[ML_QUANT_N];
	for (int i = 0; i < ML_QUANT_N; ++i) q[i] = exptm::PqToLinearNits(qsrc[i]);

	// The highlight anchor is the GUARDED peak, not the locked anchor.
	//
	// m_PeakMaxPq / m_BandPeakPq are scene-locked, which is what an exposure MEAN
	// wants and what makes the curve not pump â€” but the peak is the one statistic
	// where being scene-locked is a defect rather than a feature: a scene that opens
	// dark (fade from black, night interior) locks the anchor at a value the scene
	// outgrows minutes later, and the running-max guard exists precisely to correct
	// it. Measured 2026-10-06: anchor 43.4 nits against a true peak of 459.6, so the
	// curve placed a 43-nit pixel at 0.85 of white and the whole image washed out
	// (delivered p50 = 155 of 255, against a house target of 0.24).
	//
	// m_HableScenePeakNits already IS that corrected quantity â€” it is what the GT7
	// Adapt branch divides by, so reading it here also keeps the two curves honest
	// about the same scene. Reading the raw anchor instead discarded a correction
	// that had taken three rounds to build.
	// The LATCHED peak, not the live guarded one â€” see the latch in Render. Feeding
	// the fast quantity here is what made the picture re-solve once a second.
	const float peakNits = (m_fScenePeakLockNits > 1.0f)
		? m_fScenePeakLockNits
		: exptm::PqToLinearNits((m_BandPeakPq > 0.0f) ? m_BandPeakPq
		                                              : m_MLQuantiles[ML_QUANT_N - 1]);

	// Prefer the SCENE-LOCKED mid for the shape ratio: unlike the peak, the median is
	// genuinely stable within a scene, and using a live value here would put a
	// per-frame statistic back into the curve's shape.
	const float p50pq = (m_BandPq[1] > 0.0f) ? m_BandPq[1]
	                                         : m_MLQuantiles[(ML_QUANT_N - 1) / 2];
	// The mid cannot be allowed below a fraction of the scene's own level. p50 is the
	// right idea for a normal frame and a disaster on a black-dominant one: a night
	// scene is mostly near-zero pixels, so its MEDIAN is ~0.02 nits even though its
	// mean is 1.9, and the shape law below divides by it.
	//
	// Measured 2026-10-06: p50 hit its floor, p995/p50 became 34,000, g fell to 0.204,
	// the curve became a near-vertical log ramp that lifted a 1.9-nit pixel to code
	// 0.435 (111 of 255), and the highlight floor pinned k at 1.897 so the mean
	// bisection never got to object. The image was white and the target system was
	// silently dead.
	const double p50  = fmax((double)exptm::PqToLinearNits(p50pq),
	                         (double)m_MLMeanNitsRaw * 0.05);
	const double p995 = fmax((double)peakNits, p50 * 1.2);
	const double srcMean = (m_fSceneMeanRef > 0.0f) ? (double)m_fSceneMeanRef
	                                                : (double)m_MLMeanNitsRaw;
	if (srcMean <= 0.01 || p995 <= 0.05) return;

	// THE TOE, AND WHAT IT REPLACED.
	//
	// Measured on the same frame, GT7 Adapt against this curve:
	//     quartile spread   GT7: 1.58 / 2.33 / 1.59 / 1.50 / 1.22  <- peaks in the MID
	//                       us : 1.21 / 1.09 / 1.21 / 1.14 / 1.05  <- flat, decelerating
	//     pixels < code 16  GT7: 6.56%     us: 0.00%
	//     p10               GT7: 19        us: 126
	// 1 - exp(-k u^g) is concave everywhere, so it compresses from the first nit: no
	// toe, no S, blacks lifted off the floor. That is the missing punch, and it is
	// structural â€” no value of g produces an S. Raising the output to a power p > 1
	// does, because it crushes the low end and leaves the asymptote alone:
	//
	//     code(Y) = ( 1 - exp(-k (Y/x0)^g) )^p
	//
	// With x0 pinned at the guarded scene peak, the highlight condition fixes k as a
	// closed form of p, and x0 cancels out of every other evaluation. So the three
	// house conditions map onto exactly three unknowns:
	//     g  <- the mean target       (replaces the p99.5/p50 shape law)
	//     p  <- the shadow anchor     (GT7's measured p25, 0.118)
	//     k  <- the highlight anchor  (0.90)
	// Replacing the shape law with the mean target also deletes the black-dominant
	// collapse at its root: p50 is no longer an input at all, so a frame whose median
	// sits on the 0.02-nit floor can no longer flatten the curve.
	const double p25 = fmax((double)exptm::PqToLinearNits(
	                    (m_BandPq[0] > 0.0f) ? m_BandPq[0] : m_MLQuantiles[8]), 0.01);
	const double tMean = kDynMeanAtRef * std::pow(srcMean / kDynRefNits, kDynDamp);

	// k is a closed form of p once the highlight anchor is imposed at x0 = p995.
	auto codeAt = [&](double gg, double pp, double Y) {
		const double kk = -std::log(1.0 - std::pow(kDynHighTarget, 1.0 / pp));
		const double b = 1.0 - std::exp(-kk * std::pow(fmax(Y, 0.0) / p995, gg));
		return std::pow(fmax(b, 0.0), pp);
	};
	auto meanAt = [&](double gg, double pp) {
		double acc = 0.0;
		for (int i = 0; i < ML_QUANT_N; ++i) acc += codeAt(gg, pp, q[i]);
		return acc / ML_QUANT_N;
	};
	// p from the shadow anchor for a given g. Monotone: a larger p crushes the low end
	// harder, so if p25 lands above its target, p must rise. The range spans below 1
	// because on wide-range content the base curve puts p25 BELOW the measured target
	// and reaching it needs a shadow LIFT, not a toe; measured 2026-10-06 on a 60 s
	// window where p sat pinned at a 1.0 floor and the toe silently did nothing.
	auto solveP = [&](double gg) {
		double lo = 0.25, hi = 8.0;
		for (int it = 0; it < 34; ++it) {
			const double mid = std::sqrt(lo * hi);
			if (codeAt(gg, mid, p25) > kDynShadowTarget) lo = mid; else hi = mid;
		}
		return std::sqrt(lo * hi);
	};
	// g from the mean target. Monotone: a larger g pulls every sub-peak value down.
	double glo = 0.20, ghi = 2.5;
	for (int it = 0; it < 40; ++it) {
		const double gm = std::sqrt(glo * ghi);
		if (meanAt(gm, solveP(gm)) > tMean) glo = gm; else ghi = gm;
	}
	const double g = std::sqrt(glo * ghi);
	const double p = solveP(g);
	const double k = -std::log(1.0 - std::pow(kDynHighTarget, 1.0 / p));

	m_fDynG  = (float)g;
	m_fDynK  = (float)k;
	m_fDynX0 = (float)p995;
	m_fDynP  = (float)p;
	m_bDynValid = true;
}

void CDX11VideoProcessor::SetMLParams()
{
	float gamma   = 1.0f;
	float shadow  = 0.0f;
	float rolloff = 0.0f;
	float l1max   = 0.5f;
	float gammaTopUp = 0.0f;   // user offset, passed to the shader SEPARATELY (see below)

	// ONE CUT SIGNAL FOR EVERY SMOOTHER IN THIS FUNCTION.
	//
	// Owned by the anchor block in Render(), which runs AFTER this function in the
	// same call â€” so what is read on frame N+1 is the decision made on frame N, whose
	// features are exactly the ones still sitting in m_MLFeatures. Cut and
	// measurement belong to the same frame; the one-frame latency is the render
	// pipeline's, not this flag's.
	//
	// Read, NOT cleared. The anchor block owns this flag and restates it â€” false, then
	// true on a cut â€” on every extraction, so it is a LEVEL ("the scene we are holding
	// was a cut"), not a pulse, and every reader sees the same answer. It used to be
	// cleared here, and that made the read in UpdateToneLut() structurally dead: that
	// runs AFTER this function in the same Render() call, so it would only ever see the
	// value this line had just erased. A flag with two readers cannot be consumed by
	// one of them.
	//
	// Every temporal filter below has a snap exemption of its own, and every one of
	// them is keyed to a statistic that does not move the way its author assumed.
	// The 0.15-maxscl test under this comment is 0.15 in PQ CODES â€” about TWO STOPS
	// where film peaks actually live (0.50..0.65 is 92 nits..391). A cut that moves
	// the scene a stop and a half measures 0.10 and does not trip it, so the gamma
	// filter eased to the new scene at 10%/frame: a 0.4 s time constant, ~1.2 s to be
	// 90% there. On screen the cut lands, the picture is dim, and the exposure walks
	// up under it. A cut is a frame being REPLACED â€” it is the one event none of the
	// smoothing rules below was written to survive.
	const bool cutNow = m_bSceneCut;

	// Micro-contrast texture gate: IIR-filter the raw texture energy, snapping
	// on the same scene-jump anchor as the gamma filter (features[0] = maxscl).
	// Placed BEFORE the gamma branch so m_MLPrevL1Max still holds last frame.
	if (m_bMLFeaturesReady) {
		const float f0now = m_MLFeatures[0];
		if (m_MLPrevL1Max < 0.0f || cutNow || fabsf(f0now - m_MLPrevL1Max) > 0.15f) {
			m_MLTextureSmooth = m_MLRawTexture;
		} else {
			m_MLTextureSmooth = 0.10f * m_MLRawTexture + 0.90f * m_MLTextureSmooth;
		}
	}

	// ClipGuard 2.256.0: the player's "Tone models" row. Gen 2: the three
	// numbers below come from the Gen 2 models (MlGen2.h) in place of the Gen 1 ones; the same 88 values go in, the same limits, offsets and
	// smoothing follow. Nothing else in the grade is changed. Its files not loaded: Gen 1, told once.
	const bool mlGen2Asked = m_view.mlGen == 1;
	const bool mlGen2 = mlGen2Asked && m_mlGen2.Ready();
	if (mlGen2Asked && !mlGen2 && !m_mlGen2Told) {
		m_mlGen2Told = true;
		LaserLogLine("ML grade: Gen 2 is selected but its twelve model files did not load: Gen 1 stays in use");
	}

	if (m_iMLMode == ML_Manual) {
		gamma   = (m_bMLToneCurveEnabled && m_bMLGammaEnabled) ? discard<float>(m_fMLGamma, 1.0f, 0.5f, 1.5f) : 1.0f;
		shadow  = (m_bMLToneCurveEnabled && m_bMLShadowEnabled) ? discard<float>(m_fMLShadow, 0.0f, 0.0f, 0.4f) : 0.0f;
		rolloff = (m_bMLToneCurveEnabled && m_bMLHighlightEnabled) ? discard<float>(m_fMLHighlight, 0.0f, -0.3f, 0.4f) : 0.0f;
	}
	else if (m_iMLMode == ML_Auto && m_bMLFeaturesReady && m_bMLGammaModelLoaded) {
		float pred = 1.0f;
		m_bMLGammaPredictOk = (m_bMLToneCurveEnabled && m_bMLGammaEnabled)
			&& (mlGen2 ? m_mlGen2.Gamma(m_MLFeatures, pred) : m_MLGammaModel.Predict(m_MLFeatures, ML_FEATURE_DIM, pred));   // 2.256.0
		if (m_bMLGammaPredictOk) {
			m_MLGammaRawPred = pred;
			pred = fminf(1.5f, fmaxf(0.5f, pred));

			const float l1now = m_MLFeatures[0];
			if (m_MLPrevL1Max < 0.0f || cutNow || fabsf(l1now - m_MLPrevL1Max) > 0.15f) {
				m_MLIIRGamma = pred;
			} else {
				m_MLIIRGamma = 0.10f * pred + 0.90f * m_MLIIRGamma;
			}
			m_MLPrevL1Max = l1now;
			gamma = m_MLIIRGamma;

			// Gamma top-up (model-override, mirrors the highlight shoulder below):
			// a signed offset the user ADDS to the model's prediction IN AUTO. The
			// model keeps shaping the per-scene gamma; this moves it up or down
			// without freezing the scene adaptation.
			//
			// Additive on the EXPONENT, not multiplicative: a multiplier cannot lift
			// a scene the model judged neutral â€” predicted 1.0 is a fixed point â€”
			// which is precisely the case a top-up exists to cover.
			//
			// Clamped wider than the model's own 0.5-1.5 because an offset can leave
			// it, but bounded: the shader's gamma block guards BOTH ends itself
			// (fade over the shadows, hi_g over the highlights), so this stays a
			// midtone move and cannot reintroduce the highlight push the curve gain
			// had at 1.6.
			//
			// Signed, and added to the exponent â€” see fMLGammaTopUp in IVideoRenderer.h
			// for why it is additive rather than a multiplier.
			//
			// NOT folded into `gamma`. It is passed to the shader SEPARATELY as
			// MLGammaTopUp so the gamma pass can hold it back inside skin using the
			// trained skin LUT. Folded in, it would be inseparable from the model's
			// own judgement and there would be nothing to gate.
			// ---- RELATIVE MID-TONE TARGET -------------------------------------
			// The models read SOURCE statistics and emit an absolute value, so they
			// cannot see what the tone curve already did to the picture: change
			// refWhite or sdrNits and the input vector is identical while the delivered
			// mid-tone moves a long way. That is why the top-up has to be ridden by
			// hand â€” it has been absorbing a delivery error the model is blind to.
			//
			// The curve is closed-form, so its effect on the source's average can be
			// COMPUTED rather than measured. Solve for the exponent that lands the
			// delivered mid-tone on the user's target and the grade becomes insensitive
			// to the delivery: refWhite is then free to do its real job (setting how
			// hard the shoulder works, i.e. highlight safety) while luminosity is set
			// independently. Those two have been fighting all day because they were
			// the same control.
			//
			// pow(x, 1/g) = target  =>  g = ln(x) / ln(target), and the shader applies
			// g = MLGamma + MLGammaTopUp, so the top-up is the difference.
			//
			// m_fMLTargetMid == 0 disables all of this and leaves the manual top-up
			// exactly as it was, so it cannot change anyone's picture by surprise.
			float autoTopUp = 0.0f;
			if (m_fMLTargetMid > 0.001f && MLFeatureDomainIsPq() &&
			    (m_iHdrLocalToneMappingType == TONE_CURVE_GT7 ||
			     m_iHdrLocalToneMappingType == TONE_CURVE_GT7_ADAPT) &&
			    m_iSDRDisplayNits > 0 && m_fCurvePeakNits > 10.0f) {
				const float srcAvgNits = exptm::PqToLinearNits(m_MLFeatures[1]);
				// The curve AS RUN, including the exposure trim: omit it and the solver
				// compensates for a lift it cannot see, i.e. pushes gamma against the
				// user's own exposure dial.
				const float cur = PredictDeliveredEncoded(srcAvgNits);
				if (cur > 0.001f && cur < 0.999f) {
					autoTopUp = logf(cur) / logf(m_fMLTargetMid) - gamma;
				}
			}
			m_MLAutoTopUp = autoTopUp;
			gammaTopUp = fminf(0.50f, fmaxf(-0.50f, autoTopUp + m_fMLGammaTopUp));
			m_MLGammaTopUpApplied = gammaTopUp;
		}
		float highlightPred = 0.0f;
		if (m_bMLHighlightModelLoaded && (mlGen2 ? m_mlGen2.Highlight(m_MLFeatures, highlightPred) : m_MLHighlightModel.Predict(m_MLFeatures, ML_FEATURE_DIM, highlightPred))) {   // 2.256.0
			highlightPred = fmaxf(-0.30f, fminf(0.40f, highlightPred));
			// Highlight shoulder override (model-override, mirrors dehaze): a signed
			// offset the user adds to the model's rolloff IN AUTO â€” the model keeps
			// shaping the per-scene shoulder, the slider just pulls the rim highlight
			// back (negative = softer/earlier shoulder) without freezing per scene.
			const float ctrl = fminf(0.20f, fmaxf(-0.20f, m_fMLHighlightRolloffCtrl));
			highlightPred = fmaxf(-0.30f, fminf(0.40f, highlightPred + ctrl));
			m_MLRolloffCtrlApplied = ctrl;
		} else {
			m_MLRolloffCtrlApplied = 0.0f;
		}
		rolloff = (m_bMLToneCurveEnabled && m_bMLHighlightEnabled) ? highlightPred : 0.0f;

		m_MLDebugFeat0 = m_MLFeatures[0];
		m_MLDebugFeat1 = m_MLFeatures[1];
		m_MLDebugPred = gamma;
		l1max = fmaxf(0.05f, fminf(0.90f, m_MLFeatures[0]));
	}

	// Shadow model: feeds both the unified tone curve toe (MLShadowToe) and the
	// DoG detail gate. Runs when either the tone curve or DoG shadow is active.
	const bool bNeedShadowPred = (m_iMLMode == ML_Auto && m_bMLToneCurveEnabled)
	                           || m_bMLShadowEnabled;
	if (bNeedShadowPred && m_bMLShadowModelLoaded && m_bMLFeaturesReady) {
		float shadowPred = 0.0f;
		if (mlGen2 ? m_mlGen2.Shadow(m_MLFeatures, shadowPred) : m_MLShadowModel.Predict(m_MLFeatures, ML_FEATURE_DIM, shadowPred)) {   // 2.256.0
			shadow = fmaxf(0.0f, fminf(0.5f, shadowPred));
			// Shadow dehaze: 0..1 scale DOWN the model's shadow-toe lift. The model
			// predicts a toe that lifts the dark end (x += toeÂ·xÂ·tÂ²) â€” at high values
			// this reads as lifted-black haze. dehaze multiplies the toe target by
			// (1âˆ’dehaze): 0 = model as-is; 1 = model fully suppressed (toeâ†’0, the
			// shader's >0.005 gate then skips the whole step â†’ bit-identical no-lift).
			const float dehaze = fminf(1.0f, fmaxf(0.0f, m_fMLShadowDehaze));
			shadow *= (1.0f - dehaze);
			m_MLShadowDehazeApplied = dehaze;
		}
	} else if (m_bMLShadowEnabled) {
		m_MLShadowDehazeApplied = 0.0f;
	}

	// ClipGuard 2.256.0: once a second in laser.log while the grade runs in Auto: which models, and for gamma (after its smoothing), highlight
	// and shadow (after the dehaze setting), as they go to the picture: the lowest, the highest and the biggest change from one frame to the
	// next in that second, and how many cuts the renderer saw in it. To tell from the logs whether a number steps inside a shot.
	if (m_iMLMode == ML_Auto && m_bMLFeaturesReady && m_bMLActive) {
		const float mlV[3] = { gamma, rolloff, shadow };
		const int mlGenNow = mlGen2 ? 2 : 1;
		if (mlGenNow != m_mlStatGen) { m_mlStatN = 0; m_mlStatHasPrev = false; m_mlStatGen = mlGenNow; }   // switched: the change between the two sets is not a step
		const ULONGLONG mlNow = GetTickCount64();
		if (m_mlStatN == 0) {
			m_mlStatAt = mlNow;
			m_mlStatCuts = 0;
			for (int i = 0; i < 3; i++) { m_mlStatMin[i] = m_mlStatMax[i] = mlV[i]; m_mlStatStep[i] = 0.0f; }
		}
		for (int i = 0; i < 3; i++) {
			m_mlStatMin[i] = fminf(m_mlStatMin[i], mlV[i]);
			m_mlStatMax[i] = fmaxf(m_mlStatMax[i], mlV[i]);
			if (m_mlStatHasPrev) m_mlStatStep[i] = fmaxf(m_mlStatStep[i], fabsf(mlV[i] - m_mlStatPrev[i]));
			m_mlStatPrev[i] = mlV[i];
		}
		m_mlStatHasPrev = true;
		if (cutNow) m_mlStatCuts++;
		m_mlStatN++;
		if (mlNow - m_mlStatAt >= 1000) {
			char t[300];
			sprintf_s(t, "ML grade Gen %d: gamma %.3f-%.3f step %.3f, highlight %.3f-%.3f step %.3f, shadow %.3f-%.3f step %.3f, cuts %d, frames %d",
				mlGenNow, m_mlStatMin[0], m_mlStatMax[0], m_mlStatStep[0], m_mlStatMin[1], m_mlStatMax[1], m_mlStatStep[1],
				m_mlStatMin[2], m_mlStatMax[2], m_mlStatStep[2], m_mlStatCuts, m_mlStatN);
			LaserLogLine(t);
			m_mlStatN = 0;
		}
	} else {
		m_mlStatN = 0;
		m_mlStatHasPrev = false;
	}

	// Adaptive highlight guard from the scene peak (same formula as ml_render.c).
	const float guard = (l1max > 0.6f) ? fmaxf(0.50f, 0.85f - (l1max - 0.6f) * 0.75f) : 0.85f;

	const float hunt = m_bMLHuntEnabled
		? discard<float>(m_fMLHunt, 0.80f, 0.0f, 1.0f) : 0.0f;
	// all Zion features apply regardless of DoVi/HDR10 source (user decision)
	const bool bChromaActive = m_bMLChromaEnabled;

	const float shadowStrength = 0.0f;
	// Micro-contrast strength = user slider (clarity exponent, cap 0.5) Ã— the
	// automatic per-scene texture gate. The gate NORMALIZES the raw texture
	// energy into [0,1]: the raw fraction is ~0.006 on box-averaged luma and
	// crushed strength below the shader's 0.001 fast-path. Textured scenes
	// (raw â‰¥ kMCGateRef) get the full slider; flat scenes stay ~0.
	const float kMCGateRef = 0.02f;
	const float mcGate = m_bMLFeaturesReady
		? fminf(1.0f, m_MLTextureSmooth / kMCGateRef)
		: 0.0f;
	const float contrastStrength = m_bMLContrastEnabled
		? fmaxf(0.0f, fminf(m_fMLContrast, 0.50f) * mcGate)
		: 0.0f;
	if (m_bMLDebug && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"MC_TRACE frame=%llu featsReady=%d enabled=%d cf=%.4f raw=%.4f smooth=%.4f strength=%.4f zoneLo=%.3f ratioCap=%.3f maxscl=%.4f debugVis=%d\n",
			(unsigned long long)m_MLDebugFrame, (int)m_bMLFeaturesReady, (int)m_bMLContrastEnabled,
			(double)m_fMLContrast, (double)m_MLRawTexture, (double)m_MLTextureSmooth,
			(double)contrastStrength, (double)m_fMLContrastZoneLo, (double)m_fMLContrastRatioCap,
			(double)m_MLFeatures[0], (int)m_bMLContrastDebugVis);
		fflush(m_pMLDebugFile);
	} else if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 120 == 0) {
		// Throttled MC summary (frame-log on; keeps the file small at 2/sec).
		fwprintf(m_pMLDebugFile, L"MC_SUM frame=%llu featsReady=%d enabled=%d cf=%.4f raw=%.4f smooth=%.4f strength=%.4f zoneLo=%.3f ratioCap=%.3f\n",
			(unsigned long long)m_MLDebugFrame, (int)m_bMLFeaturesReady, (int)m_bMLContrastEnabled,
			(double)m_fMLContrast, (double)m_MLRawTexture, (double)m_MLTextureSmooth,
			(double)contrastStrength, (double)m_fMLContrastZoneLo, (double)m_fMLContrastRatioCap);
		fflush(m_pMLDebugFile);
	}

	// Face detection (YuNet + ByteTrack) DISABLED â€” person masks replace it.
#if 0
	float sceneDelta2 = 0.0f;
	bool hasPrev = m_fPrevSceneFeat[0] >= 0.0f;
	for (int i = 0; i < SCENE_CUT_N; i++) {
		const float cur = m_MLFeatures[SCENE_CUT_FEATS[i]];
		if (hasPrev) {
			const float d = cur - m_fPrevSceneFeat[i];
			sceneDelta2 += d * d;
		}
		m_fPrevSceneFeat[i] = cur;
	}
	if (hasPrev && sqrtf(sceneDelta2) > SCENE_CUT_THRESH) {
		m_pByteTracker = std::make_unique<BYTETracker>(0.5f, 30, 0.8f, 24);
		if (m_bMLDebug && m_pMLDebugFile) {
			fwprintf(m_pMLDebugFile, L"FACE_SCENE_CUT l2=%.4f thresh=%.4f feats=%.4f,%.4f,%.4f,%.4f,%.4f\n",
				(double)sqrtf(sceneDelta2), (double)SCENE_CUT_THRESH,
				(double)m_MLFeatures[0], (double)m_MLFeatures[1],
				(double)m_MLFeatures[3], (double)m_MLFeatures[5], (double)m_MLFeatures[7]);
			fflush(m_pMLDebugFile);
		}
	}

	// Feed synchronous face detections into ByteTracker (Kalman + Hungarian)
	if (!m_pByteTracker)
		m_pByteTracker = std::make_unique<BYTETracker>(0.5f, 30, 0.8f, 24);

	const int nRaw = m_nSyncFaces;
	Eigen::MatrixXf detMatrix(nRaw > 0 ? nRaw : 1, 5);
	if (nRaw > 0) {
		for (int i = 0; i < nRaw; i++) {
			detMatrix(i, 0) = m_syncFaces[i].x * FACE_DETECT_W;
			detMatrix(i, 1) = m_syncFaces[i].y * FACE_DETECT_H;
			detMatrix(i, 2) = m_syncFaces[i].w * FACE_DETECT_W;
			detMatrix(i, 3) = m_syncFaces[i].h * FACE_DETECT_H;
			detMatrix(i, 4) = m_syncFaces[i].score;
		}
	} else {
		detMatrix.setZero();
	}
	auto trackedTracks = m_pByteTracker->process_frame_detections(detMatrix);
	// Include recently-lost tracks (Kalman-predicted positions bridge detection gaps)
	auto lostTracks = m_pByteTracker->get_recent_lost_tracks(8);
	trackedTracks.insert(trackedTracks.end(), lostTracks.begin(), lostTracks.end());

	// Convert tracked results back to UV [0,1] for the shader
	CFaceDetect::FaceBox faceBoxes[4] = {};
	float faceTrackIds[4] = {};
	int numFaces = 0;
	const float invW = 1.0f / FACE_DETECT_W;
	const float invH = 1.0f / FACE_DETECT_H;
	for (const auto& trk : trackedTracks) {
		if (numFaces >= 4) break;
		auto box = trk.tlwh();
		faceTrackIds[numFaces] = (float)trk.get_track_id();
		faceBoxes[numFaces++] = {
			(float)(box[0] * invW), (float)(box[1] * invH),
			(float)(box[2] * invW), (float)(box[3] * invH),
			trk.get_score()
		};
	}
#endif   // end of face-detection disable
	// Face cbuffer stays zeroed (layout stable) â€” face path is inert.
	int numFaces = 0;
	CFaceDetect::FaceBox faceBoxes[4] = {};
	float faceTrackIds[4] = {};

	// ---- JOINT BAND CONTROLLER ---------------------------------------------
	// Solve pedestal/gamma/rolloff together so the delivered p25/p50/p95 land on the
	// house targets, inverting the grade's closed-form chain. Per frame while armed:
	// the inputs are this frame's source percentiles, so it tracks scenes with no
	// settle window and no per-title ritual; temporal smoothing below is noise
	// control, not convergence.
	float ctlS = 1.0f, ctlG = 1.0f, ctlR = 0.0f;
	// Gate bookkeeping, OUTSIDE the gate: a line inside `if (ctl)` cannot explain its
	// own absence. Four conditions, and three consecutive sessions in which the
	// controller appeared to do nothing.
	if (m_bMLDebug && m_pMLDebugFile && (m_MLDebugFrame % 30 == 0)) {
		fwprintf(m_pMLDebugFile,
			L"CTLSTATE on=%d feat=%d curve=%d peak=%.0f sdr=%d effRefW=%.1f\n",
			m_bMLController ? 1 : 0, m_bMLFeaturesReady ? 1 : 0,
			m_iHdrLocalToneMappingType, (double)m_fCurvePeakNits,
			m_iSDRDisplayNits, (double)m_fEffRefWhite);
		fflush(m_pMLDebugFile);
	}
	const bool ctl = m_bMLController && m_bMLFeaturesReady &&
	                 (m_iHdrLocalToneMappingType == TONE_CURVE_GT7 ||
	                  m_iHdrLocalToneMappingType == TONE_CURVE_GT7_ADAPT) &&
	                 m_iSDRDisplayNits > 0 && m_fCurvePeakNits > 10.0f;
	if (ctl) {
		// A CUT IS NOT DRIFT. Everything below smooths, and every one of those
		// smoothing rules was written against a real pumping artifact â€” but the
		// percentiles the controller solves on (features[3/4/7] and the p99.5) are
		// RAW PER-FRAME readings; nothing about them is locked to the scene. So at a
		// camera cut the controller is asked for a different correction and walks to
		// it at 10%/frame: a 0.4 s time constant, ~2 s to converge. On screen that is
		// the picture landing DIM at the cut and brightening under it â€” the exposure
		// arriving late, in a shot boundary's face, every single cut. The anchor block
		// already knows a cut happened; the fix is to let it say so here.
		// (cutNow, NOT m_bSceneCut â€” the flag was consumed and cleared at the top of
		// this function; reading the member here would silently always be false.)
		const bool cutSnap = cutNow;
		const float sdrN = (float)m_iSDRDisplayNits;
		// SCENE-LOCKED BANDS, not the raw per-frame percentiles.
		//
		// This is the pump. The controller solved on features[3/4/7] and the live
		// p99.5 â€” statistics that move every frame with the CONTENT of the shot: a
		// coat entering frame, snow drifting, a slow pan across a lit wall. The peak
		// anchor beside them was correctly frozen, so the grade had one locked half and
		// one free-running half, and the free-running one was the half that sets
		// brightness. Nothing about that is fixable by tuning the smoothing: the input
		// itself is the wrong quantity to chase, because a global percentile cannot tell
		// "the light changed" from "something moved in the light".
		//
		// m_BandPq moves exactly when the scene state machine allows the anchor to move,
		// and not at all while a scene is held â€” so a held shot has no moving input left
		// to pump on. Falls back to the live percentiles only until the bands have a
		// first reading, so the controller cannot be starved at startup.
		// features[3..8] = p25 p50 p75 p90 p95 p99, in source PQ.
		const int idx[3] = { 3, 4, 7 };
		float bandPq[3];
		for (int i = 0; i < 3; i++) {
			bandPq[i] = (m_BandPq[i] > 0.0f) ? m_BandPq[i] : m_MLFeatures[idx[i]];
		}
		// p99.5, NOT maxscl. maxscl is a MAX: one lamp, one specular, one grain spike
		// sets it, and because the law normalises every band by it, a bright object
		// entering frame dropped every target and dimmed the whole picture. A
		// percentile is a statistic; a max is an anecdote. (The codebase learned this
		// once already for the Hable normaliser.)
		const float peakPq = (m_BandPeakPq > 0.0f) ? m_BandPeakPq
		                   : ((m_MLPeakPq995 > 0.0f) ? m_MLPeakPq995 : m_MLFeatures[0]);
		const float peakNits = fmaxf(exptm::PqToLinearNits(peakPq), 1e-3f);
		float wA[3], wT[3];
		for (int i = 0; i < 3; i++) {
			const float nits = exptm::PqToLinearNits(bandPq[i]);
			// Same term as above: these are anchors measured on the DELIVERED picture, so
			// the prediction must be the curve that is actually drawing it. This call was
			// the GT7 model unconditionally â€” inside `if (ctl)`, which runs on every curve
			// â€” so on the Unplugged curve the controller solved its targets against a
			// shoulder (and a refWhite, and a reach) that was never applied, and then
			// lifted or held the grade to chase a level the picture already had.
			wA[i] = PredictDeliveredRelLinear(nits);
			// RELATIVE to the scene's own range, not absolute nits and not a constant.
			//
			// An absolute law (1 - exp(-nits/W)) told a 0.25-nit source to deliver
			// 0.13 nits on a 127-nit display -- invisible. That is scene-referred in the
			// wrong sense: right for a display that can show the source's dynamic
			// range, wrong for compressing 1000 nits into 127. A constant delivered
			// level is the opposite error (auto-gain: night into noon).
			//
			// r = the anchor's position within THIS scene's range, and the house curve
			// r^k says where that relative position should land as a fraction of white.
			// k < 1 lifts shadows in proportion to the scene's own contrast, so a night
			// scene stays a night scene but its detail sits above the invisible floor.
			// House white then scales the whole thing as the overall level.
			const float r = fminf(1.0f, nits / peakNits);
			const float level = fminf(2.0f, fmaxf(0.5f, 203.0f / fmaxf(m_fCtlWhiteNits, 10.0f)));
			// LIFT ONLY. The law's highlight target sat BELOW what the curve already
			// delivers on bright scenes, so the controller spent its whole authority
			// darkening them (R pinned at -0.3 on every bright frame, and bright
			// scenes reading less luminous with the controller on than off). The
			// grade's job here is to undo crush, not to re-grade highlights; clipping
			// stays the job of the curve's soft ceiling and the gamut cap.
			wT[i] = fmaxf(fminf(1.0f, level * powf(r, 0.75f)), wA[i]);
		}

		// Temporal stability. The solve runs on smoothed anchors and its outputs are
		// smoothed too: per-frame solves on 256x144 percentiles breathe with grain and
		// with moving snow, and that read as pumping (S flipping 0.5<->1.0 between
		// adjacent frames in the CTL log). Snap on a large relative jump -- a cut --
		// and IIR otherwise.
		for (int i = 0; i < 3; i++) {
			auto track = [](float& held, float now, bool cut) {
				if (held < 0.0f || cut || fabsf(now - held) > 0.5f * held + 0.02f) {
					held = now;
				} else {
					held += 0.10f * (now - held);
				}
			};
			track(m_ctlWA[i], wA[i], cutSnap);
			track(m_ctlWT[i], wT[i], cutSnap);
			wA[i] = m_ctlWA[i];
			wT[i] = m_ctlWT[i];
		}
		// The lift-only invariant must hold AFTER smoothing: the two IIRs converge at
		// different rates, and a smoothed target dipping below the smoothed anchor is
		// exactly the darkening the clamp exists to prevent. Observed live: wT 0.1878
		// against wA 0.1973 on a dark frame, with G driven to its LOWER bound (0.600)
		// to comply with a target below what the curve already delivers.
		for (int i = 0; i < 3; i++) {
			wT[i] = fmaxf(wT[i], wA[i]);
		}

		// The highlight knee is derived from gamma, and gamma is what we are solving
		// for: one extra pass with the solved value keeps the two consistent.
		ctlS = m_ctlS; ctlG = m_ctlG; ctlR = m_ctlR;
		const float baseG = gamma + gammaTopUp;   // what the shader would apply without us
		for (int pass = 0; pass < 2; pass++) {
			const float kneeHi = fmaxf(0.65f, fminf(0.85f, 0.90f - (1.0f / fmaxf(baseG + ctlG - 1.0f, 0.5f)) * 0.20f));
			SolveGrade(wA, wT, 0.25f, guard, kneeHi, sdrN, baseG, rolloff, ctlS, ctlG, ctlR);
		}

		// Smooth, but snap on a large move: that is a cut, and a cut should arrive in
		// one frame rather than trail the picture.
		// Output smoothing, deliberately slower than the input smoothing: the actuators
		// are visible as a whole-image change, so a half-second time constant reads as
		// a settle after a cut rather than as breathing. The snap thresholds are wide
		// enough that grain cannot trip them but a cut still arrives in one frame.
		// Snapping the inputs alone is only half of it: the solved actuator can move
		// by less than the jump thresholds (S 1.00 -> 1.20 clears nothing) and then
		// crawls for ten frames, which is the same late exposure with a shorter tail.
		// On a cut the frame is replaced wholesale, so a one-frame actuator step is
		// masked by the cut itself â€” there is nothing here to hide.
		auto settle = [](float& held, float now, float jump, bool cut) {
			if (cut || fabsf(now - held) > jump) { held = now; }
			else { held += 0.10f * (now - held); }
		};
		settle(m_ctlS, ctlS, 0.25f, cutSnap);
		settle(m_ctlG, ctlG, 0.50f, cutSnap);
		settle(m_ctlR, ctlR, 0.25f, cutSnap);
		ctlS = m_ctlS; ctlG = m_ctlG; ctlR = m_ctlR;

		// The solver's own bookkeeping, because three consecutive iterations were
		// diagnosed from symptoms and each diagnosis was wrong. This prints the
		// anchors, the targets, the solved actuators and what the mirror says those
		// actuators deliver -- so "the controller does nothing" becomes a line that
		// says WHICH of the four stages (measure, target, solve, apply) is lying.
		// Every 6 frames, not 30: at 24 fps a 30-frame cadence samples a one-second
		// ramp ONCE, which cannot distinguish "snapped" from "crept" â€” and that is the
		// exact question under test. 6 frames is 4 lines/sec, and this line only exists
		// while the frame log is on.
		if (m_bMLDebug && m_pMLDebugFile && (m_MLDebugFrame % 6 == 0)) {
			const float kneeHi = fmaxf(0.65f, fminf(0.85f, 0.90f - (1.0f / fmaxf(ctlG, 0.5f)) * 0.20f));
			fwprintf(m_pMLDebugFile,
				L"CTL frame=%llu cut=%d wA=%.4f/%.4f/%.4f wT=%.4f/%.4f/%.4f S=%.3f G=%.3f R=%.3f "
				L"dA=%.4f/%.4f/%.4f refW=%.1f peak=%.0f sdr=%d\n",
				(unsigned long long)m_MLDebugFrame, (int)cutSnap,
				(double)wA[0], (double)wA[1], (double)wA[2],
				(double)wT[0], (double)wT[1], (double)wT[2],
				(double)ctlS, (double)ctlG, (double)ctlR,
				(double)GradeChainDelivered(wA[0], ctlS, ctlG, ctlR, 0.25f, guard, kneeHi, sdrN, baseG, rolloff),
				(double)GradeChainDelivered(wA[1], ctlS, ctlG, ctlR, 0.25f, guard, kneeHi, sdrN, baseG, rolloff),
				(double)GradeChainDelivered(wA[2], ctlS, ctlG, ctlR, 0.25f, guard, kneeHi, sdrN, baseG, rolloff),
				(double)m_fEffRefWhite, (double)m_fCurvePeakNits, m_iSDRDisplayNits);
			fflush(m_pMLDebugFile);
		}
	}

	MLParams_t params = {
		// base + correction: the model's judgement is the prior, the solve is the
		// closed loop on top. Replacing the model gamma outright deleted its lift on
		// dark scenes, where every anchor sits in the gamma stage's blind zone and the
		// solver therefore returns ~1.0 (face luma halved, measured).
		ctl ? std::clamp(gamma + gammaTopUp + (ctlG - 1.0f), 0.50f, 1.80f) : gamma,
		ctl ? 0.0f : shadow,        // controller owns the shadow band; legacy toe stands down
		0.25f,                                            // shadow knee
		shadowStrength,                                   // DoG detail multiplier
		ctl ? std::clamp(rolloff + ctlR, -0.30f, 0.40f) : rolloff,
		fmaxf(0.65f, fminf(0.85f, 0.90f - (1.0f / fmaxf(gamma, 0.5f)) * 0.20f)), // highlight knee
		guard,
		hunt,                                             // hunt compensation
		l1max,
		// Highlight desaturation, delivered-level referenced. This slot used to carry a
		// hardcoded 0.25 that no shader read -- the value was in the buffer for months
		// while the behaviour was nowhere. Now it is the hdr.hiDesat dial (see
		// ps_ml_chroma.hlsl for why the term lives in that pass and not in the curve).
		std::clamp(m_fMLHiDesat, 0.0f, 1.0f),
		// The domain of the texture the ML passes actually read â€” NOT the swap
		// chain's. On an SDR display the swap chain is G22 whether or not the
		// correction ran, so the old test told ps_ml_gamma to decode PQ with
		// pow(x, 2.2) whenever Convert to SDR was off. See MLInputIsPq().
		MLInputIsPq() ? 1.0f : 0.0f,
		0.0f,
		// Phase 1b â€” chroma vector tuning (per-row enables)
		(bChromaActive && m_bMLChromaNeutralEnabled) ? discard<float>(m_fMLChromaNeutral, 1.08f, 1.0f, 1.3f) : 1.0f,
		(bChromaActive && m_bMLChromaFireEnabled) ? discard<float>(m_fMLChromaFire, 1.15f, 1.0f, 1.3f) : 1.0f,
		(bChromaActive && m_bMLChromaKneeEnabled) ? discard<float>(m_fMLChromaKnee, 0.45f, 0.1f, 0.9f) : 0.45f,
		(bChromaActive && m_bMLChromaSkinEnabled) ? discard<float>(m_fMLChromaSkinProtect, 0.95f, 0.5f, 1.0f) : 0.95f,
		m_fSkinLUTCR0, m_fSkinLUTCR1, m_fSkinLUTCB0, m_fSkinLUTCB1,
		bChromaActive ? 1.0f : 0.0f,
		m_bMLHuntEnabled ? 1.0f : 0.0f,
		m_bMLShadowDebugVis ? 1.0f : 0.0f, m_fMLShadowZoneCeil, m_fMLShadowSkinProtect, m_fMLShadowRatioCap, m_bMLContrastDebugVis ? 1.0f : 0.0f, m_bSkyDebugVis ? 1.0f : 0.0f,
		// P0 â€” black bars repaint
		(m_bMLFeaturesReady ? m_fMLBarTop : 0.0f),
		(m_bMLFeaturesReady ? m_fMLBarBot : 1.0f),
		(m_bMLFeaturesReady ? (float)m_videoRect.top / std::max((int)m_windowRect.Height(), 1) : 0.0f),
		(m_bMLFeaturesReady ? (float)m_videoRect.Height() / std::max((int)m_windowRect.Height(), 1) : 1.0f),
		0.0f,
		0.0f,                                     // uBarBlack (P4 display-model constant)
		(m_bMLFeaturesReady && m_bMLBarsHighlight) ? 1.0f : 0.0f,
		0.0f, // _padBar
		// Contrast recovery
		contrastStrength,
		m_fMLContrastZoneLo,
		m_fMLContrastSkinProtect,
		m_fMLContrastRatioCap,
		// Face detection
		m_bFaceProtectEnabled ? m_fFaceProtect : 0.0f,
		m_fFaceFeather,
		m_fFaceExpand,
		m_bFaceDebugVis ? 1.0f : 0.0f,
		numFaces,
		{}, // _padFace[3]
	};
	for (int i = 0; i < numFaces; i++) {
		params.FaceBox[i * 4 + 0] = faceBoxes[i].x;
		params.FaceBox[i * 4 + 1] = faceBoxes[i].y;
		params.FaceBox[i * 4 + 2] = faceBoxes[i].w;
		params.FaceBox[i * 4 + 3] = faceBoxes[i].h;
		params.FaceTrackId[i] = faceTrackIds[i];
	}

	if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 60 == 0 && numFaces > 0) {
		fwprintf(m_pMLDebugFile, L"FACE_CBUF numFaces=%d protect=%.2f debugVis=%.0f feather=%.3f expand=%.2f srcTex=%ux%u\n",
			numFaces, (double)params.FaceProtect, (double)params.FaceDebugVis,
			(double)params.FaceFeather, (double)params.FaceExpand,
			m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height);
		for (int i = 0; i < numFaces; i++) {
			fwprintf(m_pMLDebugFile, L"  face[%d] tid=%d x=%.4f y=%.4f w=%.4f h=%.4f score=%.3f px=(%d,%d,%d,%d)\n",
				i, (int)faceTrackIds[i], (double)faceBoxes[i].x, (double)faceBoxes[i].y,
				(double)faceBoxes[i].w, (double)faceBoxes[i].h, (double)faceBoxes[i].score,
				(int)(faceBoxes[i].x * m_TexConvertOutput.desc.Width),
				(int)(faceBoxes[i].y * m_TexConvertOutput.desc.Height),
				(int)(faceBoxes[i].w * m_TexConvertOutput.desc.Width),
				(int)(faceBoxes[i].h * m_TexConvertOutput.desc.Height));
		}
		fflush(m_pMLDebugFile);
	}

	if (m_bMLDebug && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile,
			L"BARS_CBUF uBarTop=%.4f uBarBot=%.4f uBarV0=%.4f uBarSpan=%.4f uBarFeather=%.1f uBarBlack=%.4f uBarHL=%.0f  m_bMLBarsEnabled=%d m_bMLBarsHighlight=%d m_bMLFeaturesReady=%d\n",
			(double)params.uBarTop, (double)params.uBarBottom,
			(double)params.uBarV0, (double)params.uBarSpan,
			(double)params.uBarFeather, (double)params.uBarBlack,
			(double)params.uBarHighlight,
			(int)m_bMLBarsEnabled, (int)m_bMLBarsHighlight, (int)m_bMLFeaturesReady);
		fflush(m_pMLDebugFile);
	}

	// Sky tone leg (stage 3): relaxed-guard leg blended inside sky by the mask.
	params.MLSkyStrength = (m_bMLFeaturesReady && m_bSkyEnabled)
		? fminf(1.0f, fmaxf(0.0f, m_fMLSkyStrength)) : 0.0f;
	params.MLSkyGuard = m_bMLFeaturesReady
		? fminf(0.97f, fmaxf(guard + 0.08f, 0.88f))
		: guard - 1.0f; // effectively disabled before features are ready
	params.MLSkyLuma = m_SkyLuma;

	// Gamma top-up (see fMLGammaTopUp): carried SEPARATELY from MLGamma so the
	// gamma pass can gate it by the trained skin LUT. Stays 0 when the model did
	// not predict, which is also the "no top-up" default.
	// The controller solves gamma itself; a top-up on top would double-act on the
	// same band. Zeroed here rather than at the solve site because `ctl` is not in
	// scope there.
	params.MLGammaTopUp = ctl ? 0.0f : gammaTopUp;
	// Shadow pedestal â€” the offset the toe's gain cannot be. Bounded to 8% of white:
	// it is a fraction of I_norm, and a value large enough to matter for crushed
	// shadows is also large enough to grey out the letterbox matte if the shader's
	// in-content gate ever fails. 0 = the previous picture exactly.
	// The controller does NOT use the pedestal: an additive offset lifts black to grey
	// and veils the picture instead of revealing detail (measured by eye). It solves
	// the toe SLOPE instead, and leaves the pedestal at zero. The manual dial stays
	// available when the controller is off, one-sided as before.
	params.MLShadowPedestal = ctl ? 0.0f
	                              : std::clamp(m_fMLShadowPedestal, 0.0f, 0.08f);
	params.MLShadowSlope = ctl ? std::clamp(ctlS, 0.50f, 1.00f) : 1.0f;
	params._padS0 = 0.0f;
	params._padS1 = 0.0f;
	params._padS2 = 0.0f;
	params.MLGamutCap = m_fGamutCap;
	params.MLGamutMap709 = (m_iOutputGamut == 0) ? 1.0f : 0.0f;

	// Person skin protection (stage 4): LUT-only-inside-people gate. Strength 0
	// -> shaders branch to the plain legacy LUT/MC path (bit-identical).
	params._reserved[0] = m_carry ? 1.0f : 0.0f;
	params.MLSkinPersonStrength = (m_bMLFeaturesReady && m_bPersonEnabled)
		? fminf(1.0f, fmaxf(0.0f, m_fPersonStrength)) : 0.0f;
	params.MLSkinPersonDebugVis = m_bPersonDebugVis ? 1.0f : 0.0f;
	// Skin tone-preservation (stage 5): CPU IIR skin-set mean source luma (from the
	// SKINMET readback cadence) anchors the shader's skin remap; strength 0 = inert.
	params.MLSkinAnchor   = m_skinAnchorValid ? (float)m_skinAnchorSmooth : 0.0f;
	params.MLSkinPreserve = fminf(1.0f, fmaxf(0.0f, m_fMLSkinPreserve)) * m_maskEnv;

	// Snapshot the FULL struct AFTER the appended tails (sky/person) are set.
	// Process() re-uploads m_lastMLParams every frame for the UV remap, so the
	// mirror must carry the tails or they hit the shader as zeros.
	m_lastMLParams = params;
	if (DepthActive()) params.MCStrength = 0.0f;   // 2.93.0: Depth replaces micro contrast

	// Always upload: a zero-filled buffer (from a missed update) made the
	// gamma shader run at MLGamma=0 -> pow(y, g<1) -> washed-out image.
	if (m_pMLParams) {
		m_pDeviceContext->UpdateSubresource(m_pMLParams, 0, nullptr, &params, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(params),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &params, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pMLParams);
		EXECUTE_ASSERT(S_OK == result);
	}
}

static void DumpSegPreviewBmp(const uint8_t* bgra, int w, int h, int stride, const wchar_t* path);

void CDX11VideoProcessor::ExtractMLFeatures()
{
	if (!m_pPSMLDownsample || !m_MLDownsample || !m_MLStaging || !m_TexConvertOutput.pTexture) {
		if (m_bMLDebug && m_pMLDebugFile) {
			fwprintf(m_pMLDebugFile, L"EXTRACT skip (ps=%d ds=%d stag=%d tex=%d)\n",
				(m_pPSMLDownsample ? 1 : 0), (m_MLDownsample ? 1 : 0),
				(m_MLStaging ? 1 : 0), (m_TexConvertOutput.pTexture ? 1 : 0));
			fflush(m_pMLDebugFile);
		}
		return;
	}

	// 1) downsample the convert output into the 256x144 luma cache.
	// Use the actual texture dimensions â€” m_srcRect can exceed the texture
	// when the convert output is display-sized, pushing UVs past 1.0.
	const CRect fullRect(0, 0, ML_DOWNSAMPLE_W, ML_DOWNSAMPLE_H);
	const CRect texRect(0, 0, m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height);
	HRESULT hr = TextureCopyRect(m_TexConvertOutput, m_MLDownsample, texRect, fullRect, m_pPSMLDownsample, nullptr, 0, false);
	if (FAILED(hr)) {
		return;
	}

	// 2) read back
	// 2.141.5: with RIFE on, this Map waited for all the GPU's queued work (RIFE and two presents),
	// 45 ms a frame (2.141.4 log), so every second frame missed its refresh. Then the copy goes
	// into a ring of three and the one made two frames ago is read without waiting; not ready:
	// the features stay as they were. Without RIFE: unchanged.
	ID3D11Texture2D* stag = m_MLStaging;
	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (m_rifeAim && m_rife.Ready()) {
		if (!m_MLStagingRing[0]) {
			D3D11_TEXTURE2D_DESC sd;
			m_MLStaging->GetDesc(&sd);
			for (auto& t : m_MLStagingRing) if (FAILED(m_pDevice->CreateTexture2D(&sd, nullptr, &t))) { for (auto& r : m_MLStagingRing) r.Release(); break; }
			m_MLRingW = 0; m_MLRingN = 0;
		}
		if (m_MLStagingRing[0]) {
			m_pDeviceContext->CopyResource(m_MLStagingRing[m_MLRingW], m_MLDownsample);
			m_MLRingW = (m_MLRingW + 1) % 3;
			if (m_MLRingN < 3) m_MLRingN++;
			if (m_MLRingN < 3) return;   // nothing two frames old yet
			stag = m_MLStagingRing[m_MLRingW];   // the oldest: copied two frames ago
			if (FAILED(m_pDeviceContext->Map(stag, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mr))) return;   // not ready: keep the last
			m_mlFeatLag = 4;   // 2.250.14: these numbers are of the frame 4 before the one they grade
		}
	}
	if (stag == m_MLStaging) {
		m_mlFeatLag = 2;   // 2.250.14: of the frame 2 before the one they grade (this frame is drawn after this read)
		m_MLRingN = 0;
		m_pDeviceContext->CopyResource(m_MLStaging, m_MLDownsample);
		if (FAILED(m_pDeviceContext->Map(m_MLStaging, 0, D3D11_MAP_READ, 0, &mr))) {
			return;
		}
	}

	// WHICH COLOUR SPACE IS THE SAMPLED TEXTURE IN?
	//
	// Not the swap chain's. m_TexConvertOutput is written by the D3D11 video
	// processor, and for a 2084 source the VP emits PQ
	// (DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, D3D11VP.cpp:609-615): the tone
	// mapping happens later, inside the correction shader. On an SDR display the
	// swap chain stays G22, so keying the domain off the swap chain selected
	// SDRGamma22 and applied SdrGammaToPQ to values that were ALREADY PQ â€” a
	// double remap that corrupted every feature on exactly the path the tone
	// curve and the Zion grade run on.
	//
	// Key it off the correction actually selected instead: MLFeatureDomainIsPq().
	// The swap-chain test is kept as well, for the HDR-passthrough path where it is
	// the correct signal.
	//
	// The predicate itself was still wrong, and this frame is where it showed: it
	// ANDed in m_bConvertToSdr, so turning Convert to SDR OFF flipped the domain to
	// SDRGamma22 for a texture that is still PQ, and the identical double remap
	// came back on that path only. Caught from the log â€” feat0 read 0.3161 on the
	// no-conversion path against 0.3855 on the tone-mapped one for a static frame,
	// and SdrGammaToPQ(0.3855) = 0.31575. The extractor's texture is written by the
	// VP, so only the SOURCE decides its domain; the correction is downstream of it.
	const MLLumaDomain domain =
		MLFeatureDomainIsPq() ? MLLumaDomain::PQ : MLLumaDomain::SDRGamma22;
	// m_MLQuantiles is the source distribution the Dynamic & Auto curve is solved
	// against â€” 33 content-row quantiles, the same table the offline probe integrates
	// over in _gt7probe/curve_solve.cpp. Passing it here rather than reconstructing the
	// distribution from features[3..8] is deliberate: those six percentiles exclude the
	// lower half, which is where the delivered mean is actually made.
	BuildMLFeatures((const uint16_t*)mr.pData, (int)(mr.RowPitch / sizeof(uint16_t)), m_MLFeatures, domain, &m_MLBarDetected, &m_MLRawTexture, &m_MLPeakPq995, &m_MLActiveFrac, &m_MLMeanNitsRaw, m_MLQuantiles);
	m_pDeviceContext->Unmap(stag, 0);   // 2.141.5

	if (m_bMLDebug && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"EXTRACT frame=%llu raw_tex=%.4f avg=%.4f maxscl=%.4f\n",
			(unsigned long long)m_MLDebugFrame, (double)m_MLRawTexture,
			(double)m_MLFeatures[1], (double)m_MLFeatures[0]);
		fflush(m_pMLDebugFile);
	}

	m_bMLFeaturesReady = true;
	m_MLDebugFeat0 = m_MLFeatures[0];
	m_MLDebugFeat1 = m_MLFeatures[1];
	m_MLDebugFeatReady = 1;

	// Face detection DISABLED â€” person instance masks (yolo26n-seg) replace YuNet +
// ByteTrack. The face_down shader + its IsPQ cbuffer STAY (the sky/person seg
// preview uses them). Kept behind #if 0 for easy re-enable.
	{
		// Update IsPQ flag so face_down applies PQâ†’SDR for the seg preview.
		if (m_pPSFaceDown && m_pFaceDownParams) {
			D3D11_MAPPED_SUBRESOURCE mr2 = {};
			if (SUCCEEDED(m_pDeviceContext->Map(m_pFaceDownParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr2))) {
				struct { float IsPQ; float pad[3]; } fd = {
					MLInputIsPq() ? 1.0f : 0.0f
				};
				memcpy(mr2.pData, &fd, sizeof(fd));
				m_pDeviceContext->Unmap(m_pFaceDownParams, 0);
			}
		}
#if 0
		if (m_FaceDownsample && m_FaceStaging && m_pFaceDetect && m_pPSFaceDown) {
			const CRect faceRect(0, 0, 480, 288);
			hr = TextureCopyRect(m_TexConvertOutput, m_FaceDownsample, texRect, faceRect, m_pPSFaceDown, m_pFaceDownParams, 0, false);
			if (SUCCEEDED(hr)) {
				m_pDeviceContext->CopyResource(m_FaceStaging, m_FaceDownsample);
				D3D11_MAPPED_SUBRESOURCE faceMr = {};
				HRESULT hrMap = m_pDeviceContext->Map(m_FaceStaging, 0, D3D11_MAP_READ, 0, &faceMr);
				if (SUCCEEDED(hrMap)) {
					CFaceDetect::FaceBox syncOut[4] = {};
					m_nSyncFaces = m_pFaceDetect->DetectSync((const uint8_t*)faceMr.pData, 480, 288, faceMr.RowPitch, syncOut, 4);
					for (int i = 0; i < m_nSyncFaces; i++) m_syncFaces[i] = syncOut[i];
					m_pDeviceContext->Unmap(m_FaceStaging, 0);
				}
			}
		}
#endif
	}

	// Sky/person segmentation â€” throttled (~10 fps). Renders its OWN 640x360
	// SDR-ized preview: higher fidelity than the 480x288 face texture, so
	// building/sky boundaries survive the downscale. Pushes a 640x360 R8G8 mask
	// (R=sky, G=person) to the shader. Runs when either feature (or an overlay
	// that needs the mask) is wanted; cadence uses the render-thread frame
	// counter â€” m_MLDebugFrame is NOT a safe throttle (pinned at 0 without the
	// frame log, which made this run EVERY frame in normal playback).
	const bool wantPerson = m_bPersonEnabled || m_bPersonDebugVis;
	const bool wantSky    = m_bSkyEnabled || m_bSkyDebugVis;
	const bool wantMask   = wantPerson || wantSky;
	// Cadence (render-thread frame counter m_nSkyFrame; NOT m_MLDebugFrame which is
	// pinned at 0 without the frame log):
	//   - Person: every 2 frames (mask updates are EMA/snap-stabilized and the Ï„
	//     envelope riders out a couple stale frames; every-frame DirectML + a GPU
	//     readback per frame was the stutter â€” the mask does not need 60 fps).
	//   - Sky: every 5 frames.
	const bool doPerson = wantPerson && (m_nSkyFrame - m_nPersonLastFrame >= 2);
	const bool doSky    = wantSky && (m_nSkyFrame - m_nSkyLastFrame >= 5);
	if (wantMask && (m_pPersonSeg && m_pPersonSeg->IsReady() || m_pSkySeg && m_pSkySeg->IsReady()) &&
		m_SkyMaskSRV && m_SegDownsample && m_SegStaging && (doPerson || doSky)) {
		// Preview is rendered from the PRESENTED content rect in Process (the mask is
		// keyed to the presentation, so it stays aligned even under player crop /
		// zoom / pillarbox on any display aspect). Stage + detect here, 1 frame latent.
		m_pDeviceContext->CopyResource(m_SegStaging, m_SegDownsample);
			D3D11_MAPPED_SUBRESOURCE segMr = {};
			if (SUCCEEDED(m_pDeviceContext->Map(m_SegStaging, 0, D3D11_MAP_READ, 0, &segMr))) {
				// Diagnostic: save the staged preview every ~120 refreshes (frame log
				// on) so a mask-vs-screen offset can be eyeballed (esp. ultrawide /
				// DV-P5) â€” is the preview the correct presented region?
				if (m_bMLDebug && m_pMLDebugFile && segMr.pData && (m_nSkyFrame % 120 == 0)) {
					wchar_t dumpPath[MAX_PATH];
					swprintf_s(dumpPath, L"%s\\seg_preview_%04llu.bmp", GetMLModuleDir().c_str(),
						(unsigned long long)(m_nSkyFrame / 120));
					DumpSegPreviewBmp((const uint8_t*)segMr.pData, 640, 360, segMr.RowPitch, dumpPath);
					fwprintf(m_pMLDebugFile, L"SEGDUMP wrote %s\n", dumpPath);
					fflush(m_pMLDebugFile);
				}
				CSkySeg::Result sky;
				if (doSky) {
					if (m_pSkySeg->DetectSky((const uint8_t*)segMr.pData, 640, 360, segMr.RowPitch, sky)) {
						m_SkyFrac = sky.skyFrac;
						m_SkyLuma = sky.skyLuma;
						if (!sky.map.empty()) m_LastSkyMap = sky.map;
					}
					m_nSkyLastFrame = m_nSkyFrame;
				}
				// Person instance masks (yolo26n-seg, class 0) â€” every frame.
				CPersonSeg::Result person;
				if (wantPerson && m_pPersonSeg && m_pPersonSeg->IsReady() &&
					m_pPersonSeg->DetectPersons((const uint8_t*)segMr.pData, 640, 360, segMr.RowPitch, person)) {
					m_PersonFrac = person.personFrac;
					// Camera-cut detector: the new frame's person mask vs the previous
					// raw â€” a cut has ~zero overlap (different scene, unrelated people).
					// On a cut SNAP the smoothed mask to the new raw (no blend â†’ the old
					// scene's silhouette cannot linger as a shadow). No tracker needed:
					// instance IDs exist in yolo26n-seg but a cut is a mismatch, not a
					// continuity failure â€” the mask itself is the discontinuity signal.
					float overlap = 1.0f;
					if (!m_LastPersonMap.empty() && m_LastPersonMap.size() == person.map.size()) {
						long long inter = 0, uni = 0;
						for (size_t _i = 0; _i < person.map.size(); _i++) {
							const bool a = person.map[_i] > 0, b = m_LastPersonMap[_i] > 0;
							if (a && b) inter++;
							if (a || b) uni++;
						}
						overlap = uni ? (float)inter / (float)uni : 1.0f;
					}
					const bool bCut = overlap < 0.20f;
					// Scene-confidence scalar (Ï„): falls fast on SUSTAINED mismatch
					// (a real cut / montage), recovers slowly on stability. A whip pan
					// dips for 1-3 frames then recovers â†’ Ï„ blips but the tone blend
					// barely moves; a real cut keeps Ï„ low for a while â†’ preserve fades
					// out and re-fades in smoothly after masks+anchor settle.
					// Decay on bad: -0.35/frame (reaches ~0 in ~3 bad frames).
					// Recover on good: +0.08/frame (~13 frames back to full).
					if (bCut) {
						m_maskTrust = fmaxf(0.0f, m_maskTrust - 0.35f);
						m_framesSinceGood = 0;
						// Labels are NOT consistent across a cut â€” reset the per-instance
						// skin-fraction IIR so re-emerging people start from a clean Ïƒ
						// (4ms of stale Ïƒ on a face would dip its gate for ~5 frames).
						m_instSmInit = false;
						for (int ji = 1; ji <= 8; ji++) m_instSkinSm[ji] = 0.0f;
					} else {
						// recovery only after the scene has been good for a couple frames
						// (a 1-frame dip = noise; don't chase it)
						if (m_framesSinceGood >= 2)
							m_maskTrust = fminf(1.0f, m_maskTrust + 0.08f);
						m_framesSinceGood++;
					}
					// env = smoothstep passes through ~0 below 0.25 trust, ~1 above 0.80
					const float t = (m_maskTrust - 0.25f) / (0.80f - 0.25f);
					m_maskEnv = t <= 0.0f ? 0.0f : (t >= 1.0f ? 1.0f : t * t * (3.0f - 2.0f * t));
					// Update the raw FIRST so the blend below always targets the current
					// frame (the old ordering blended against the previous frame's raw â€”
					// a permanent 1-frame-late mask).
					if (!person.map.empty()) m_LastPersonMap = person.map;
					if (!person.instMap.empty()) m_LastInstMap = person.instMap;
					if (m_PersonMaskSm.size() != 640 * 360 || bCut) {
						m_PersonMaskSm = m_LastPersonMap;          // snap (first frame / cut)
					} else {
						// Temporal stability: 62% old / 38% new â€” damps detection flicker
						// (mirrors, weak silhouettes) within a shot without ghost/trail.
						for (size_t _i = 0; _i < m_LastPersonMap.size(); _i++)
							m_PersonMaskSm[_i] = (uint8_t)((5 * (int)m_PersonMaskSm[_i] + 3 * (int)m_LastPersonMap[_i]) >> 3);
					}
					if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 30 == 0) {
						fwprintf(m_pMLDebugFile, L"MASK_WATCH overlap=%.3f cut=%d trust=%.3f env=%.3f pfrac=%.4f\n",
							(double)overlap, (int)bCut, (double)m_maskTrust, (double)m_maskEnv, (double)m_PersonFrac);
						fflush(m_pMLDebugFile);
					}
				} else {
					// No person this frame (e.g. camera cut to a person-less scene): the
					// masks MUST clear â€” leaving them made the old scene's silhouette
					// persist as a shadow on the new scene indefinitely. Ï„ also decays
					// (scene changed); masks cleared â†’ gate is zero â†’ preserve can't act
					// anyway, but the fade-in state should reset for the next scene.
					m_PersonFrac = 0.0f;
					m_maskTrust = fmaxf(0.0f, m_maskTrust - 0.35f);
					m_framesSinceGood = 0;
					const float t = (m_maskTrust - 0.25f) / (0.80f - 0.25f);
					m_maskEnv = t <= 0.0f ? 0.0f : (t >= 1.0f ? 1.0f : t * t * (3.0f - 2.0f * t));
					m_instSmInit = false;
					for (int ji = 1; ji <= 8; ji++) m_instSkinSm[ji] = 0.0f;
					if (!m_LastPersonMap.empty()) std::fill(m_LastPersonMap.begin(), m_LastPersonMap.end(), 0);
					if (!m_PersonMaskSm.empty())  std::fill(m_PersonMaskSm.begin(), m_PersonMaskSm.end(), 0);
					if (!m_LastInstMap.empty())   std::fill(m_LastInstMap.begin(), m_LastInstMap.end(), 0);
				}
				if (doPerson) m_nPersonLastFrame = m_nSkyFrame;   // cadence reset after the attempt
				// R=sky (persists between refreshes), G=person (fresh every frame).
				// Independent channels: zero-fill whichever model is unavailable.
				const bool haveSky = !m_LastSkyMap.empty();
				const std::vector<uint8_t>& gmap = m_PersonMaskSm.empty() ? m_LastPersonMap : m_PersonMaskSm;
				const bool haveP = !gmap.empty();
				if (haveSky || haveP) {
					const size_t nPix = 640 * 360;
					std::vector<uint8_t> packed(nPix * 2, 0);
					for (size_t i = 0; i < nPix; i++) {
						if (haveSky) packed[i * 2 + 0] = m_LastSkyMap[i];
						if (haveP)   packed[i * 2 + 1] = gmap[i];
					}
					m_pDeviceContext->UpdateSubresource(m_SkyMask, 0, nullptr, packed.data(), (UINT)640 * 2, 0);
					if (m_bMLDebug && m_pMLDebugFile && doSky) {
						fwprintf(m_pMLDebugFile,
							L"SKY_REFRESH frame=%llu srcW=%ux%u sfrac=%.4f pfrac=%.4f luma=%.3f skyOK=%d personOK=%d stagingPitch=%u\n",
							(unsigned long long)m_MLDebugFrame,
							m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height,
							(double)m_SkyFrac, (double)m_PersonFrac, (double)m_SkyLuma,
							(int)haveSky, (int)haveP, (unsigned)segMr.RowPitch);
						fflush(m_pMLDebugFile);
					}
				}
				// Skin-tone anchor + Poisson gate (production â€” no frame log needed):
		// anchor = source skin-set mean luma; gate = relaxed personÃ—skin field (gamma t4).
		// The gate (t4) is ONLY consumed by the shader's skin leg, which is gated on
		// MLSkinPreserve â€” so with preserve=0 the whole 160x90 build (luma, Sobel,
		// per-instance Ïƒ, 100-iter Jacobi, upload) is PURE WASTE and was the
		// per-frame stutter. Skip both when the leg is off: bit-identical result,
		// the gate texture simply keeps its last nonzero value (irrelevant at 0).
		if (wantPerson && segMr.pData && m_bMLFeaturesReady && m_fMLSkinPreserve > 0.001f) {
			UpdateSkinAnchor((const uint8_t*)segMr.pData, segMr.RowPitch);
			UpdateSkinGate((const uint8_t*)segMr.pData, segMr.RowPitch);
		}
		m_pDeviceContext->Unmap(m_SegStaging, 0);
			}
	}

	// Mask auto-diagnostic: read back the ACTUAL R8G8 GPU texture and compare
	// the G (person) channel against the CPU personFrac. If gpuG stays ~0 while
	// cpu pfrac is live, the upload/pack is broken â€” log catches it in the field.
	if (m_bMLDebug && m_pMLDebugFile && (m_nSkyFrame % 36 == 0)) {
		LogMaskProbe();
	}

	UpdateMLBarsFromDetected();

	if (m_bMLDebug && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"EXTRACT ok feat0=%.4f feat1=%.4f crop=[%d,%d] -> fTop=%.4f fBot=%.4f\n",
			(double)m_MLFeatures[0], (double)m_MLFeatures[1],
			m_MLBarDetected.contentTop, m_MLBarDetected.contentBottom,
			(double)m_fMLBarTop, (double)m_fMLBarBot);
		fflush(m_pMLDebugFile);
	}
}

void CDX11VideoProcessor::UpdateMLBarsFromDetected()
{
	constexpr uint32_t kCropWindow = 90;
	constexpr int kArmRows = 2;
	const int h = ML_DOWNSAMPLE_H;
	const int cTop = m_MLBarDetected.contentTop;
	const int cBot = m_MLBarDetected.contentBottom;
	const bool blank = (cBot < 0);

	if (!blank) {
		if (m_MLCropAge == 0) {
			m_MLCropTop = (uint16_t)cTop;
			m_MLCropBot = (uint16_t)cBot;
		} else {
			m_MLCropTop = std::min(m_MLCropTop, (uint16_t)cTop);
			m_MLCropBot = std::max(m_MLCropBot, (uint16_t)cBot);
		}
	}

	m_MLCropAge++;
	if (m_MLCropAge >= kCropWindow)
		m_MLCropAge = 0;

	const int barTop = (int)m_MLCropTop;
	const int barBot = (h - 1) - (int)m_MLCropBot;
	const bool armed = (barTop >= kArmRows || barBot >= kArmRows);

	if (armed) {
		m_fMLBarTop = (float)barTop / h;
		m_fMLBarBot = 1.0f - (float)std::max(barBot, 0) / h;
	} else {
		m_fMLBarTop = 0.0f;
		m_fMLBarBot = 1.0f;
	}

	if (m_bMLDebug && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile,
			L"BARS_UNION frame=[cTop=%d cBot=%d blank=%d] union=[cropTop=%d cropBot=%d] age=%u/%u barTop=%d barBot=%d armed=%d -> fTop=%.4f fBot=%.4f\n",
			cTop, cBot, (int)blank,
			(int)m_MLCropTop, (int)m_MLCropBot, m_MLCropAge, kCropWindow,
			barTop, barBot, (int)armed,
			(double)m_fMLBarTop, (double)m_fMLBarBot);
		fflush(m_pMLDebugFile);
	}
}

void CDX11VideoProcessor::GetMLStats(std::wstring& str)
{
	const wchar_t* mode = (m_iMLMode == ML_Auto) ? L"Auto" : (m_iMLMode == ML_Manual ? L"Manual" : L"Off");
	const wchar_t* domain = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ? L"PQ" : L"SDR-remap";
	// input colour space (RENDERER IN / LIVE panel): what we're grading the
	// signal as. ICS_Auto is derived from the media type + resolution; an
	// explicit override is pushed by the DeckLink monitor.
	const wchar_t* icsName = L"auto";
	switch (m_InputColorSpaceOverride) {
	case ICS_BT601:      icsName = L"601"; break;
	case ICS_BT709:      icsName = L"709"; break;
	case ICS_BT2020_SDR: icsName = L"2020-SDR"; break;
	case ICS_BT2020_PQ:  icsName = L"2020-PQ"; break;
	case ICS_BT2020_HLG: icsName = L"2020-HLG"; break;
	default: break;
	}
	const wchar_t* inFmt = m_srcParams.str ? m_srcParams.str : L"-";
	str = std::format(
		L"mode: {}   domain: {}   active: {}\n"
		L"gamma={:.4f}   shadow={:.3f}   highlight={:.3f}\n"
		L"gates: tone={} gammaEnable={} gammaModel={} features={} gammaPredict={}\n"
		L"scene: peak={:.4f} avg={:.4f}   pred={:.4f} raw={:.4f}   feat={}\n"
		L"hunt={:.3f}{}   chroma={:.2f}/{:.2f} knee={:.2f} skin={:.2f}{}\n"
		L"mask: sky={:.3f} person={:.3f}  pDbg={} pStr={:.3f} cad={}/{}\n"
		L"bars: top={} bot={}{}\n"
		// Per-frame detected band, as FRACTIONS of the frame height. The union
		// above is a 90-frame min/max, which is right for "is this title
		// letterboxed" but accumulates dark-scene false positives that grow the
		// band until the window rolls over (seen live: 688/598 of 1436 on a night
		// scene). A consumer that has to act on the band per frame - NLS - needs
		// the unsettled value plus its own persistence gate.
		L"barsNow: top={:.4f} bot={:.4f} left={:.4f} right={:.4f}\n"
		// Fraction of cells that contain anything above the crop level. A picture
		// fills its active rows (â‰ˆ hA); a black title card is nearly all cells off
		// even though it is the same "band" shape. Consumers that must not mistake
		// art for letterbox read this and skip frames that are mostly black.
		L"activeFrac: {:.4f}\n"
		L"toneMap: mapper={} active={} builds={} axis={:.4f}..{:.4f} avg={:.4f} contrast={:.2f} out={:.4f}..{:.4f} outNits={:.3f}..{:.1f}\n"
		// WHICH converter is live, and the flags that decide it. `m_strCorrection`
		// is the name chosen in InitMediaType ("PQ to SDR", "Fix BT.2020", ...), so
		// this line answers "did the control change the pipeline" directly instead
		// of by inference. The four flags next to it are the ones that could make
		// Convert to SDR inert on their own, so a reader can tell WHICH reason
		// applies: no HDR display support, passthrough armed, DV suppressing the
		// re-init, or the VP not ready.
		L"pipeline: correction={} convertSdr={} passthrough={} passthroughSupport={} localToneMap={} dovi={} vpReady={} hdrRaw={} tf={} prim={} texVP={} cfmt={} rtxHdr={} toneCurve={} titlePeak={:.0f} cll={} fall={} mmax={} mmin={} sdata={} rcll={} rfall={} cllsz={} hlN={:.2f} clE={:.2f}\n"
		L"rendererIn: fmt={} {}x{}  ics={}",
		mode, domain, (m_bMLActive ? L"yes" : L"no"),
		m_lastMLParams.MLGamma, m_lastMLParams.MLShadowToe, m_lastMLParams.MLHighlightRolloff,
		(m_bMLToneCurveEnabled ? L"1" : L"0"), (m_bMLGammaEnabled ? L"1" : L"0"),
		(m_bMLGammaModelLoaded ? L"ok" : L"no"), (m_bMLFeaturesReady ? L"ready" : L"n/a"),
		(m_bMLGammaPredictOk ? L"ok" : L"FAIL"),
		m_MLFeatures[0], m_MLFeatures[1], m_lastMLParams.MLGamma, m_MLGammaRawPred,
		(m_bMLFeaturesReady ? L"ready" : L"n/a"),
		m_lastMLParams.MLHunt, (m_lastMLParams.MLHuntGate > 0.5f ? L"" : L"(off)"),
		m_lastMLParams.MLChromaNeutral, m_lastMLParams.MLChromaFire,
		m_lastMLParams.MLChromaKnee, m_lastMLParams.MLChromaSkinProtect,
		(m_lastMLParams.MLChromaGate > 0.5f ? L"" : L"(off)"),
		m_SkyFrac, m_PersonFrac,
		(m_bPersonDebugVis ? L"1" : L"0"),
		(double)m_lastMLParams.MLSkinPersonStrength,
		(unsigned long long)m_nSkyFrame, (unsigned long long)m_nSkyLastFrame,
		(int)std::lround(m_fMLBarTop * m_windowRect.Height()),
		(int)std::lround((1.0f - m_fMLBarBot) * m_windowRect.Height()),
		(m_bMLBarsHighlight ? L" (hl)" : L""),
		// barsNow arguments (see the format line). contentBottom < 0 means the
		// per-frame detector found no band, which is 0/0 here, not the union.
		(double)((m_MLBarDetected.contentBottom >= m_MLBarDetected.contentTop)
			? (float)m_MLBarDetected.contentTop / (float)ML_DOWNSAMPLE_H : 0.0f),
		(double)((m_MLBarDetected.contentBottom >= m_MLBarDetected.contentTop)
			? (float)(ML_DOWNSAMPLE_H - 1 - m_MLBarDetected.contentBottom) / (float)ML_DOWNSAMPLE_H : 0.0f),
		(double)((m_MLBarDetected.contentRight >= m_MLBarDetected.contentLeft)
			? (float)m_MLBarDetected.contentLeft / (float)ML_DOWNSAMPLE_W : 0.0f),
		(double)((m_MLBarDetected.contentRight >= m_MLBarDetected.contentLeft)
			? (float)(ML_DOWNSAMPLE_W - 1 - m_MLBarDetected.contentRight) / (float)ML_DOWNSAMPLE_W : 0.0f),
		// activeFrac argument (see the format line).
		(double)m_MLActiveFrac,
		m_iExperimentalToneMapper, (ToneLutActive() ? L"yes" : L"no"),
		(unsigned long long)m_nToneLutBuilds,
		m_ToneLutKey.pqMin, m_ToneLutKey.pqMax, m_ToneLutKey.pqAvg, m_fToneLutContrast,
		// The curve's OUTPUT range, in PQ and in nits. During calibration this is
		// the number that matters: it is the measured display range the mapper was
		// given, and seeing it here is what separates "I typed 85 and 0.17" from
		// "the curve is built over 85 and 0.17".
		exptm::LinearNitsToPq(m_ToneLutKey.blackNits), exptm::LinearNitsToPq(m_ToneLutKey.dispNits),
		m_ToneLutKey.blackNits, m_ToneLutKey.dispNits,
		(m_strCorrection ? m_strCorrection : L"-"),
		(m_bConvertToSdr ? 1 : 0), (m_bHdrPassthrough ? 1 : 0),
		(m_bHdrPassthroughSupport ? 1 : 0), (m_bHdrLocalToneMapping ? 1 : 0),
		(m_Dovi.bValid ? 1 : 0), (m_D3D11VP.IsReady() ? 1 : 0),
		(m_bHDRPassthroughRaw ? 1 : 0),
		// The source format the selection above actually saw, plus which converter
		// path is live. `m_strCorrection` being "-" is only meaningful alongside
		// these: it can be "-" because the transfer function is not PQ/HLG at all,
		// or because the D3D11 VP is unavailable and the Tex VP path is building its
		// converter instead (texVP), and those need opposite fixes.
		(int)m_srcExFmt.VideoTransferFunction, (int)m_srcExFmt.VideoPrimaries,
		(m_PSConvColorData.bEnable ? 1 : 0), (int)m_srcParams.cformat,
		(m_bVPUseRTXVideoHDR ? 1 : 0),
		// The curve the PQ->SDR converter is actually applying. 0/3 = the legacy
		// ToneMappingHable; 1/2/4/5/6 = the standard curves. This is the field that
		// answers "does the Tone curve row do anything" without reading the shader.
		m_iHdrLocalToneMappingType,
		// The content peak the curves are normalised by. Distinct from the display
		// peak: this is the top of the range being mapped FROM.
		m_fHdrTitlePeakNits,
		// The file's own ST 2086 as the renderer read it from the decoded side
		// data (m_lastHdr10.hdr10). MaxCLL/MaxFALL are in cd/mÂ², MaxMasteringLuminance
		// in cd/mÂ², MinMasteringLuminance scaled by 10000 (0.0001 cd/mÂ²) â€” the
		// DXGI_HDR_METADATA_HDR10 layout. The engine parses these to feed the
		// panel's MaxCLL / MaxFALL / Mastering max / Mastering min rows on the
		// file path (the DeckLink card path feeds those same rows from dl.*).
		// Content-side ST 2086 (m_hdr10Cllâ€¦ â€” display-independent copy of what
		// the decoded side data carried; m_lastHdr10 is display-applied and
		// stays zero on SDR swapchains).
		m_hdr10Cll,
		m_hdr10Fall,
		m_hdr10Mmax,
		m_hdr10Mmin,
		m_sideData,
		m_rawCll, m_rawFall, m_rawCllSize,
		m_fHdrHighlightNeutral,
		m_fHdrChromaExp,
		inFmt, (int)m_srcRectWidth, (int)m_srcRectHeight, icsName);
}

void CDX11VideoProcessor::GetRenderStats(::RenderStats_t& stats)
{
	stats = ::RenderStats_t{};
	stats.framesReceived = m_pFilter ? m_pFilter->m_FrameStats.GetFrames() : 0;
	stats.framesDrawn   = m_pFilter ? m_pFilter->m_DrawStats.GetFrames() : 0;
	stats.dropped       = m_pFilter ? m_pFilter->m_DrawStats.m_dropped : 0;
	stats.skipped       = m_RenderStats.dropped2;
	stats.failed        = m_RenderStats.failed;
	stats.presentLatencyMs = m_presentLatencyMs;
	if (m_pFilter) stats.drawFps = m_pFilter->m_DrawStats.GetAverageFps();
}

HRESULT CDX11VideoProcessor::CreateSkyMaskTexture()
{
	if (!m_pDevice) return E_FAIL;
	if (m_SkyMaskSRV) return S_OK; // already created

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = 640;           // content-res mask (pad-cropped), matches shader UV
	desc.Height = 360;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8_UNORM;   // R = sky, G = person (single semseg mask)
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	std::vector<uint8_t> zero(640 * 360 * 2, 0);
	D3D11_SUBRESOURCE_DATA init = { zero.data(), (UINT)1280, 0 };
	HRESULT hr = m_pDevice->CreateTexture2D(&desc, &init, &m_SkyMask);
	if (FAILED(hr)) return hr;
	hr = m_pDevice->CreateShaderResourceView(m_SkyMask, nullptr, &m_SkyMaskSRV);
	if (FAILED(hr)) return hr;

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	hr = m_pDevice->CreateSamplerState(&sd, &m_pSamplerSky);
	if (FAILED(hr)) return hr;

	// CPU-readable twin for the mask auto-diagnostic (LogMaskProbe).
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = m_pDevice->CreateTexture2D(&desc, nullptr, &m_MaskProbe);
	return hr;
}

void CDX11VideoProcessor::CreateSkinGateTexture()
{
	// 160x90 R8_UNORM â€” the quarter-res Poisson-relaxed person gate consumed on
	// gamma t4. CPU-written every person-cadence update; released + recreated on
	// device reset. Kept small: the field is smooth and bilinearly sampled, so
	// half-resolution of the old 320x180 grid is visually identical but ~4x
	// cheaper per solve iteration (kills per-frame stutter).
	if (!m_pDevice) return;
	m_SkinGate.Release();
	m_SkinGateSRV.Release();
	m_pSamplerGate.Release();

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = 160;
	desc.Height = 90;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	std::vector<uint8_t> zero(160 * 90, 0);
	D3D11_SUBRESOURCE_DATA init = { zero.data(), (UINT)160, 0 };
	if (FAILED(m_pDevice->CreateTexture2D(&desc, &init, &m_SkinGate))) return;
	if (FAILED(m_pDevice->CreateShaderResourceView(m_SkinGate, nullptr, &m_SkinGateSRV))) return;

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	m_pDevice->CreateSamplerState(&sd, &m_pSamplerGate);
}

HRESULT CDX11VideoProcessor::CreateSkySegTextures()
{
	// 640x360 BGRA8 SDR-ized preview â€” higher fidelity than the 480x288 face
	// texture so building/sky boundaries survive the downscale for the model.
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = 640;
	desc.Height = 360;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET;
	HRESULT hr = m_pDevice->CreateTexture2D(&desc, nullptr, &m_SegDownsample);
	if (FAILED(hr)) return hr;

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = m_pDevice->CreateTexture2D(&desc, nullptr, &m_SegStaging);
	if (FAILED(hr)) return hr;

	// Skin-metric grab pair: 640x360 BGRA downsampled copy of the graded output.
	desc = {};
	desc.Width = 640; desc.Height = 360; desc.MipLevels = 1; desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
	hr = m_pDevice->CreateTexture2D(&desc, nullptr, &m_MetDown);
	if (FAILED(hr)) return hr;
	desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = m_pDevice->CreateTexture2D(&desc, nullptr, &m_MetStaging);
	return hr;
}

void CDX11VideoProcessor::LogSkinMetric(ID3D11Texture2D* pRT, const CRect& rect)
{
	// Real-video skin-retention check: on a cadence, grab the GRADED output
	// (pRT content rect -> 640x360) and the SOURCE preview (m_SegStaging, the
	// SDR-ized PQ this frame) and log the source->output displacement in the skin
	// LUT's own space (gamma-2.2 luma + Cr/Cb), averaged over PERSON pixels and
	// the skin sub-set (person âˆ§ LUT>0.5). Small deltas = retained skin tone.
	if (!pRT || !m_MetDown || !m_MetStaging || !m_pDeviceContext || !m_pMLDebugFile) return;
	if (m_LastPersonMap.size() != 640 * 360) return;

	Tex2D_t pRTt = {}; pRTt.pTexture = pRT;
	D3D11_TEXTURE2D_DESC d{}; pRT->GetDesc(&d);
	pRTt.desc.Width = d.Width; pRTt.desc.Height = d.Height;
	HRESULT hr = TextureCopyRect(pRTt, m_MetDown, rect, CRect(0, 0, 640, 360), m_pPS_Simple.p, nullptr, 0, false);
	if (FAILED(hr)) return;
	m_pDeviceContext->CopyResource(m_MetStaging, m_MetDown);
	D3D11_MAPPED_SUBRESOURCE omr = {};
	if (FAILED(m_pDeviceContext->Map(m_MetStaging, 0, D3D11_MAP_READ, 0, &omr))) return;
	D3D11_MAPPED_SUBRESOURCE smr = {};
	if (FAILED(m_pDeviceContext->Map(m_SegStaging, 0, D3D11_MAP_READ, 0, &smr))) {
		m_pDeviceContext->Unmap(m_MetStaging, 0);
		return;
	}
	const uint8_t* outBgr = (const uint8_t*)omr.pData;
	const uint8_t* srcBgr = (const uint8_t*)smr.pData;
	const UINT op = omr.RowPitch, sp = smr.RowPitch;

	const float cr0 = m_fSkinLUTCR0, cr1 = m_fSkinLUTCR1, cb0 = m_fSkinLUTCB0, cb1 = m_fSkinLUTCB1;
	struct Acc { double y = 0, cr = 0, cb = 0; long long n = 0; } srcP, outP, srcS, outS;
	for (int y0 = 0; y0 < 360; y0 += 3) {
		for (int x0 = 0; x0 < 640; x0 += 3) {
			if (m_LastPersonMap[(size_t)y0 * 640 + x0] == 0) continue;
			auto rd = [](const uint8_t* p, size_t ox) {
				return (float)p[ox] / 255.0f;
			};
			auto ycb = [](float r, float g, float b, float& y, float& cr, float& cb) {
				y = 0.2126f * r + 0.7152f * g + 0.0722f * b;
				cr = (r - y) / 1.5748f; cb = (b - y) / 1.8556f;
			};
			// source preview is gamma-2.2 SDR-ized (face_down); output may be PQ.
			float sr = rd(srcBgr, (size_t)y0 * sp + (size_t)x0 * 4 + 2);
			float sg = rd(srcBgr, (size_t)y0 * sp + (size_t)x0 * 4 + 1);
			float sb = rd(srcBgr, (size_t)y0 * sp + (size_t)x0 * 4 + 0);
			float orr = rd(outBgr, (size_t)y0 * op + (size_t)x0 * 4 + 2);
			float og = rd(outBgr, (size_t)y0 * op + (size_t)x0 * 4 + 1);
			float ob = rd(outBgr, (size_t)y0 * op + (size_t)x0 * 4 + 0);
			float sy, scr, scb, oy, ocr, ocb;
			ycb(sr, sg, sb, sy, scr, scb);
			ycb(orr, og, ob, oy, ocr, ocb);
			srcP.y += sy; srcP.cr += scr; srcP.cb += scb; srcP.n++;
			outP.y += oy; outP.cr += ocr; outP.cb += ocb;
			// skin selector: person âˆ§ skinLUT(source cr/cb) > 0.5 (bilinear, like the shader)
			const float u = (scr - cr0) / (cr1 - cr0);
			const float v = (scb - cb0) / (cb1 - cb0);
			float lutW = 0.0f;
			if (m_SkinLutN > 0 && u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
				const float fu = u * (m_SkinLutN - 1), fv = v * (m_SkinLutN - 1);
				const int iu = (int)fu, iv = (int)fv;
				const int iu1 = std::min(m_SkinLutN - 1, iu + 1), iv1 = std::min(m_SkinLutN - 1, iv + 1);
				const float wu = fu - iu, wv = fv - iv;
				const auto L = [&](int ci, int ri) {
					return (float)m_SkinLutCpu[(size_t)ri * m_SkinLutN + ci] / 255.0f;
				};
				lutW = L(iu, iv) * (1 - wu) * (1 - wv) + L(iu1, iv) * wu * (1 - wv)
					 + L(iu, iv1) * (1 - wu) * wv + L(iu1, iv1) * wu * wv;
			}
			if (lutW > 0.5f) {
				srcS.y += sy; srcS.cr += scr; srcS.cb += scb; srcS.n++;
				outS.y += oy; outS.cr += ocr; outS.cb += ocb;
			}
		}
	}
	m_pDeviceContext->Unmap(m_SegStaging, 0);
	m_pDeviceContext->Unmap(m_MetStaging, 0);

	// Log source->output deltas over person + skin sub-sets (gamma-2.2 Y/Cr/Cb).
	// (The stage-5 anchor is updated by UpdateSkinAnchor in the seg block, not here.)
	auto avg = [](const Acc& a) { return a.n ? (double)(a.y / a.n) : 0.0; };
	auto avgc = [](const Acc& a) { return a.n ? a.cr / a.n : 0.0; };
	auto avgq = [](const Acc& a) { return a.n ? a.cb / a.n : 0.0; };
	fwprintf(m_pMLDebugFile,
		L"SKINMET frame=%llu nP=%lld nS=%lld  dYp=%.4f dCrp=%.4f dCbp=%.4f  dYs=%.4f dCrs=%.4f dCbs=%.4f anch=%.4f\n",
		(unsigned long long)m_MLDebugFrame, srcP.n, srcS.n,
		(double)fabs(avg(outP) - avg(srcP)), (double)fabs(avgc(outP) - avgc(srcP)), (double)fabs(avgq(outP) - avgq(srcP)),
		(double)fabs(avg(outS) - avg(srcS)), (double)fabs(avgc(outS) - avgc(srcS)), (double)fabs(avgq(outS) - avgq(srcS)),
		(double)(m_skinAnchorValid ? m_skinAnchorSmooth : -1.0));
	fflush(m_pMLDebugFile);
}

void CDX11VideoProcessor::UpdateSkinAnchor(const uint8_t* bgra, UINT stride)
{
	// Skin-tone anchor: IIR of the skin-set mean SOURCE luma (gamma-2.2, in the
	// same SDR-ized space the shader samples via t3) â€” runs in the seg block so
	// it's live in production (no frame log needed). MLSkinAnchor for stage 5.
	if (!bgra || m_SkinLutN <= 0) return;
	const std::vector<uint8_t>& pm = m_PersonMaskSm.empty() ? m_LastPersonMap : m_PersonMaskSm;
	if (pm.size() != 640 * 360) return;
	const int N = m_SkinLutN;
	const float cr0 = m_fSkinLUTCR0, cr1 = m_fSkinLUTCR1, cb0 = m_fSkinLUTCB0, cb1 = m_fSkinLUTCB1;
	long long n = 0; double sy = 0;
	for (int y = 0; y < 360; y += 3)
		for (int x = 0; x < 640; x += 3) {
			if (pm[(size_t)y * 640 + x] == 0) continue;
			const uint8_t* p = bgra + (size_t)y * stride + (size_t)x * 4;
			const float r = p[2] / 255.0f, g = p[1] / 255.0f, b = p[0] / 255.0f;
			const float Y = 0.2126f * r + 0.7152f * g + 0.0722f * b;
			const float cr = (r - Y) / 1.5748f, cb = (b - Y) / 1.8556f;
			const float u = (cr - cr0) / (cr1 - cr0), v = (cb - cb0) / (cb1 - cb0);
			if (u < 0 || u > 1 || v < 0 || v > 1) continue;
			const float fu = u * (N - 1), fv = v * (N - 1);
			const int iu = (int)fu, iv = (int)fv;
			const int iu1 = std::min(N - 1, iu + 1), iv1 = std::min(N - 1, iv + 1);
			const float wu = fu - iu, wv = fv - iv;
			const auto L = [&](int ci, int ri) { return (float)m_SkinLutCpu[(size_t)ri * N + ci] / 255.0f; };
			const float w = L(iu, iv) * (1 - wu) * (1 - wv) + L(iu1, iv) * wu * (1 - wv)
				+ L(iu, iv1) * (1 - wu) * wv + L(iu1, iv1) * wu * wv;
			if (w > 0.5f) { sy += Y; n++; }
		}
	if (n > 8) {
		const double m = sy / (double)n;
		if (!m_skinAnchorValid) { m_skinAnchorSmooth = m; m_skinAnchorValid = true; }
		else                     { m_skinAnchorSmooth = 0.88 * m_skinAnchorSmooth + 0.12 * m; }
	}
}

void CDX11VideoProcessor::UpdateSkinGate(const uint8_t* bgra, UINT stride)
{
	// Edge-pinned Poisson gate for the gamma skin-tone leg (t4) â€” the boundary is
	// attached to the CURRENT-FRAME source luma, not to the (late under motion)
	// semantic mask. This fixes both residual artifacts at once:
	//   - under-coverage shimmer: when two hugging people separate, the mask edge
	//     lands INSIDE the face (mask = late). No mask erode/smooth can fix that;
	//     the source luma edge of the CURRENT frame is always right â€” so the tail
	//     is held by anisotropic diffusion that BLOCKS on strong luma contours:
	//     u stays â‰ˆ1 across the face up to the real silhouette, then falls. The
	//     edge map is per-frame â†’ no temporal wobble (no shimmer).
	//   - rim glow on flat background: the plateau is eroded deep inside, the
	//     zero-pin sits beyond a DILATED mask (+3 texels, so it is safely outside
	//     the true boundary even when the mask lags), and conductivity is ~0
	//     across strong edges â†’ the whole brightness turn happens exactly at the
	//     person's real contour, not on the background.
	//
	// Pins: u=1 where eroded-mask solid (erâ‰¥0.80); u=0 where dilated-mask clear
	// (gDilâ‰¤0.05). Annulus between: ANISOTROPIC Jacobi, weights c=1/(1+(E/Îº)Â²)
	// where E = smoothed Sobel gradient of the source luma at gate resolution.
	// Runs every frame for person (bgra = the 640x360 SDR-ized seg preview).
	if (!m_SkinGate || !bgra) return;
	const std::vector<uint8_t>& pm = m_LastPersonMap.empty() ? m_PersonMaskSm : m_LastPersonMap;
	if (pm.size() != 640 * 360) return;

	constexpr int GW = 160, GH = 90;   // quarter-res gate grid (4x fewer cells than
									// 320x180 â€” the gate is a smooth field sampled
									// bilinearly, so this is visually identical but
									// ~4x cheaper per Jacobi iteration)
	constexpr float lw_r = 0.2126f, lw_g = 0.7152f, lw_b = 0.0722f;
	static UINT64 s_gateCalls = 0;      // timing cadence
	const bool bTiming = (++s_gateCalls % 3 == 0);   // time every 3rd call
	const auto gqpc = []() -> double {
		static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
		LARGE_INTEGER c; QueryPerformanceCounter(&c);
		return 1000.0 * (double)c.QuadPart / (double)f.QuadPart;
	};
	double tkA = bTiming ? gqpc() : 0.0;   // frame start
	double tkB = 0, tkC = 0;

	// 1a) Source luma at gate resolution (4x4 average of the BGRA preview).
	std::vector<float> lum(GW * GH, 0.0f);
	for (int y = 0; y < 360; y += 4) {
		const int gy = y / 4;
		const uint8_t* p = bgra + (size_t)y * stride;
		for (int x = 0; x < 640; x += 4) {
			float s = 0; const int gx = x / 4;
			for (int dy = 0; dy < 4; dy++) {
				const uint8_t* q = p + (size_t)dy * stride;
				for (int dx = 0; dx < 4; dx++) {
					const uint8_t* c = q + (size_t)(x + dx) * 4;
					s += lw_r * (c[2] / 255.0f) + lw_g * (c[1] / 255.0f) + lw_b * (c[0] / 255.0f);
				}
			}
			lum[(size_t)gy * GW + gx] = s * (1.0f / 16.0f);
		}
	}
	// 1b) Smoothed Sobel gradient magnitude -> edge conductivity.
	std::vector<float> E(GW * GH, 0.0f);
	for (int y = 1; y < GH - 1; y++)
		for (int x = 1; x < GW - 1; x++) {
			const size_t o = (size_t)y * GW + x;
			const float gx = (lum[o - GW - 1] + 2 * lum[o - 1] + lum[o + GW - 1])
			               - (lum[o - GW + 1] + 2 * lum[o + 1] + lum[o + GW + 1]);
			const float gy = (lum[o - GW - 1] + 2 * lum[o - GW] + lum[o - GW + 1])
			               - (lum[o + GW - 1] + 2 * lum[o + GW] + lum[o + GW + 1]);
			E[o] = sqrtf(gx * gx + gy * gy);
		}
	{                                           // 3x3 box smooth of E to de-speckle
		std::vector<float> Es = E;
		for (int y = 1; y < GH - 1; y++)
			for (int x = 1; x < GW - 1; x++) {
				const size_t o = (size_t)y * GW + x;
				E[o] = (Es[o - GW - 1] + Es[o - GW] + Es[o - GW + 1]
				      + Es[o - 1]      + Es[o]      + Es[o + 1]
				      + Es[o + GW - 1] + Es[o + GW] + Es[o + GW + 1]) * (1.0f / 9.0f);
			}
	}
	if (bTiming) tkB = gqpc();    // â† luma/edge phase end

	// 1) Half-res gate seed = 4x4 max of the RAW per-frame person mask.
	std::vector<float> g(GW * GH, 0.0f);
	std::vector<float> instAmpAt(GW * GH, 1.0f);  // plateau amplitude per cell (skin-presence gate)
	bool anyPerson = false;
	// Per-instance skin fraction Ïƒ_j = (person âˆ© skin-LUT) / (person) per label,
	// sampled at 640x360 (stride 3 to bound cost). IIR'd per label (memory) and
	// shaped through smoothstep(0.03, 0.12, Ïƒ) â†’ a per-instance amplitude A_j:
	//   person A (face, Ïƒâ‰ˆ1)  â†’ Aâ‰ˆ1  â†’ full tone preservation
	//   person B (waist, Ïƒâ‰ˆ0) â†’ Aâ‰ˆ0  â†’ gate off for that person only
	// NO global pooling â€” each person self-gates, so A can't be penalized by B.
	{
		const int N = m_SkinLutN;
		const float cr0 = m_fSkinLUTCR0, cr1 = m_fSkinLUTCR1, cb0 = m_fSkinLUTCB0, cb1 = m_fSkinLUTCB1;
		long long pTot[9] = {}, sTot[9] = {};    // [0..8], label 0 unused
		for (int y = 0; y < 360; y += 3)
			for (int x = 0; x < 640; x += 3) {
				const size_t o = (size_t)y * 640 + x;
				const uint8_t lab = (m_LastInstMap.size() == 640 * 360) ? m_LastInstMap[o] : 1;
				if (lab < 1 || lab > 8) continue;      // background
				if (pm[o] == 0) continue;              // inside its instance?
				pTot[lab]++;
				const uint8_t* p = bgra + (size_t)y * stride + (size_t)x * 4;
				const float r = p[2] / 255.0f, gr = p[1] / 255.0f, b = p[0] / 255.0f;
				const float Y = 0.2126f * r + 0.7152f * gr + 0.0722f * b;
				const float cr = (r - Y) / 1.5748f, cb = (b - Y) / 1.8556f;
				const float uu = (cr - cr0) / (cr1 - cr0), vv = (cb - cb0) / (cb1 - cb0);
				float lutW = 0.0f;
				if (uu >= 0.0f && uu <= 1.0f && vv >= 0.0f && vv <= 1.0f && N > 0) {
					const float fu = uu * (N - 1), fv = vv * (N - 1);
					const int iu = (int)fu, iv = (int)fv, iu1 = std::min(N - 1, iu + 1), iv1 = std::min(N - 1, iv + 1);
					const float wu = fu - iu, wv = fv - iv;
					const auto L = [&](int ci, int ri) { return (float)m_SkinLutCpu[(size_t)ri * N + ci] / 255.0f; };
					lutW = L(iu, iv) * (1 - wu) * (1 - wv) + L(iu1, iv) * wu * (1 - wv)
						 + L(iu, iv1) * (1 - wu) * wv + L(iu1, iv1) * wu * wv;
				}
				if (lutW > 0.5f) sTot[lab]++;
			}
		for (int j = 1; j <= 8; j++) {
			const float sig = (pTot[j] > 0) ? (float)sTot[j] / (float)pTot[j] : 0.0f;
			// IIR per label; on cut/no-person the seg block resets m_instSmInit
			// so re-emerging people start clean.
			if (!m_instSmInit) m_instSkinSm[j] = sig;
			else               m_instSkinSm[j] = 0.85f * m_instSkinSm[j] + 0.15f * sig;
			// shaped amplitude: needs a decisive skin share to engage
			const float t = (m_instSkinSm[j] - 0.03f) / (0.12f - 0.03f);
			m_instAmp[j] = t <= 0.0f ? 0.0f : (t >= 1.0f ? 1.0f : t * t * (3.0f - 2.0f * t));
		}
		m_instSmInit = true;
	}
	if (bTiming) tkC = gqpc();    // â† Ïƒ/inst phase end
	for (int y = 0; y < 360; y += 4) {
		for (int x = 0; x < 640; x += 4) {
			float mx = 0.0f;
			uint8_t labBest = 0;
			for (int dy = 0; dy < 4 && (y + dy) < 360; dy++)
				for (int dx = 0; dx < 4 && (x + dx) < 640; dx++) {
					const size_t o = (size_t)(y + dy) * 640 + (x + dx);
					const float v = pm[o] / 255.0f;
					if (v > mx) { mx = v; labBest = (m_LastInstMap.size() == 640 * 360) ? m_LastInstMap[o] : 1; }
				}
			g[(size_t)(y / 4) * GW + (x / 4)] = mx;
			instAmpAt[(size_t)(y / 4) * GW + (x / 4)] = m_instAmp[labBest > 0 && labBest <= 8 ? labBest : 1];
			if (mx > 0.01f) anyPerson = true;
		}
	}

	// 1z) No person on screen (empty scene / cut-to-no-one): skip the solve, leave
	//     a zero gate â€” nothing to blend and no stutter spent solving it.
	if (!anyPerson) {
		std::vector<uint8_t> out(GW * GH, 0);
		D3D11_BOX box = { 0, 0, 0, GW, GH, 1 };
		m_pDeviceContext->UpdateSubresource(m_SkinGate, 0, &box, out.data(), GW, 0);
		return;
	}

	// 2) Eroded plateau pin: 3x3-min x ER â€” u=1 lives DEEP INSIDE the silhouette, so
	//    the brightness tail spends itself on the face interior. ER=3 at 160x90
	//    (= 12 src px, matching the 320x180 ER=5 footprint of ~10 px, so the visual
	//    behavior is preserved at the coarser grid).
	std::vector<float> er = g, er2 = g;
	constexpr int ER = 3;
	for (int it = 0; it < ER; it++) {
		for (int y = 1; y < GH - 1; y++)
			for (int x = 1; x < GW - 1; x++) {
				const size_t o = (size_t)y * GW + x;
				er2[o] = std::min(std::min(er[o - GW], er[o + GW]),
				                  std::min(std::min(er[o - 1], er[o + 1]), er[o]));
			}
		er.swap(er2);
	}
	// 2b) Dilated zero-pin: 3x3-max x DIL â€” u=0 sits BEYOND the true boundary, so
	//     under motion the gate covers the whole face instead of the stale mask.
	std::vector<float> gDil = g, gD2 = g;
	constexpr int DIL = 2;
	for (int it = 0; it < DIL; it++) {
		for (int y = 1; y < GH - 1; y++)
			for (int x = 1; x < GW - 1; x++) {
				const size_t o = (size_t)y * GW + x;
				gD2[o] = std::max(std::max(gDil[o - GW], gDil[o + GW]),
				                  std::max(std::max(gDil[o - 1], gDil[o + 1]), gDil[o]));
			}
		gDil.swap(gD2);
	}

	// 2c) Edge-conductivity at the 4 neighbor faces (c = 1/(1+(E/Îº)Â²); blocked
	//     across strong luma contours â†’ the tail CLAMPS to the person boundary).
	//     Cells are 4 src px wide now (was 2), so a soft edge's Sobel reading is
	//     ~2x â€” Îº scaled 0.45â†’0.90 to keep the SAME physical clamping (the "good"
	//     behavior verified at 320x180) at the coarser grid. Clamps tightest where
	//     the person's real contour is; softer contours in shadow still block.
	const float kappa = 0.90f;
	constexpr int cmin = 6;             // low-conductivity clamp (Ã—1/6) â€” prevents
	const float cLow = 1.0f / (float)cmin;   // numerically dead neighbors
	auto cond = [&](size_t a, size_t b) {
		float e = std::max(E[a], E[b]);
		float c = 1.0f / (1.0f + (e / kappa) * (e / kappa));
		return std::max(c, cLow);
	};

	// 3) Anisotropic Jacobi solve (100 iters at 160x90 = the same physical tail reach
//    as 200 at 320x180 â€” each coarse cell diffuses 2x the distance, so half the
//    iterations dissolve the same residual mask-edge pattern). Pins read the FIXED
//    seeds (er/gDil at the cell), never the live field â†’ interior magnitude stays
//    raw-mask-driven.
	std::vector<float> u = g;
	const int TW = GW + 2, TH = GH + 2;
	std::vector<float> pad(TW * TH, 0.0f), pad2(TW * TH, 0.0f);
	for (int i = 0; i < GW * GH; i++) pad[(size_t)(i / GW + 1) * TW + (i % GW) + 1] = u[i];
	for (int it = 0; it < 100; it++) {
		pad2 = pad;
		for (int y = 1; y <= GH; y++) {
			for (int x = 1; x <= GW; x++) {
				const size_t o = (size_t)y * TW + x;
				const size_t gix = (size_t)(y - 1) * GW + (x - 1);
				// Interior pin = per-instance skin-presence amplitude (person A face
				// ~1, person B waist ~0 â†’ that plateau collapses) so the harmonic tail
				// falls from A_j to 0 exactly as it did from 1.0 â€” indistinguishable
				// for full-face people, fully off for clothes-only people.
				if (er[gix] >= 0.80f) { pad2[o] = instAmpAt[gix]; continue; }   // solid interior
				if (gDil[gix] <= 0.05f) { pad2[o] = 0.0f; continue; } // clear exterior
				const float cn = cond(gix, gix - GW), cs = cond(gix, gix + GW);
				const float ce = cond(gix, gix + 1),  cw = cond(gix, gix - 1);
				const float den = cn + cs + ce + cw;
				pad2[o] = (cn * pad[o - TW] + cs * pad[o + TW]
				         + ce * pad[o + 1] + cw * pad[o - 1]) / den;
			}
		}
		pad.swap(pad2);
	}
	for (int i = 0; i < GW * GH; i++) u[i] = pad[(size_t)(i / GW + 1) * TW + (i % GW) + 1];

	// 4) Upload R8 to m_SkinGate (gamma t4): u in [0,1].
	std::vector<uint8_t> out(GW * GH);
	for (int i = 0; i < GW * GH; i++) {
		float uv = u[i] * 255.0f;
		out[i] = (uint8_t)(uv < 0.0f ? 0 : (uv > 255.0f ? 255 : (unsigned)uv));
	}
	D3D11_BOX box = { 0, 0, 0, GW, GH, 1 };
	m_pDeviceContext->UpdateSubresource(m_SkinGate, 0, &box, out.data(), GW, 0);

	if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 30 == 0) {
		float sum = 0; long long cnt = 0, eCnt = 0; float eSum = 0;
		for (int i = 0; i < GW * GH; i++) { sum += u[i]; if (u[i] > 0.01f) cnt++; eSum += E[i]; if (E[i] > kappa) eCnt++; }
		// per-instance amplitudes: Aâ‰ˆ1 (face) / Aâ‰ˆ0 (clothes-only) is the gate's
		// decision â€” person B cannot penalize person A when both are on screen.
		fwprintf(m_pMLDebugFile, L"GATE u_mean=%.4f u_posFrac=%.4f e_mean=%.4f e_strFrac=%.4f  amp1=%.3f amp2=%.3f amp3=%.3f sig1=%.3f sig2=%.3f",
			(float)(sum / (GW * GH)), (float)((double)cnt / (GW * GH)),
			(float)(eSum / (GW * GH)), (float)((double)eCnt / (GW * GH)),
			(double)m_instAmp[1], (double)m_instAmp[2], (double)m_instAmp[3],
			(double)m_instSkinSm[1], (double)m_instSkinSm[2]);
		if (bTiming && tkC > 0) {   // per-phase ms split: luma+edge / Ïƒ+inst / solve+upload
			const double e2 = gqpc();
			fwprintf(m_pMLDebugFile, L"  [lum=%.2fms Ïƒ=%.2fms solve=%.2fms totâ‰ˆ%.2fms]",
				tkB - tkA, tkC - tkB, e2 - tkC, e2 - tkA);
		}
		fwprintf(m_pMLDebugFile, L"\n");
		fflush(m_pMLDebugFile);
	}
}

// Diagnostic: dump the staged BGRA seg preview to an 8-bit BMP next to the log
// (frame-log gated) so mask-vs-screen alignment can be eyeballed (esp. non-16:9
// windows / DV-P5 where the ring layout can diverge from the nominal rect).
static void DumpSegPreviewBmp(const uint8_t* bgra, int w, int h, int stride, const wchar_t* path)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return;
    const int rowSize = w * 3 + ((4 - (w * 3) % 4) % 4);
    const int dataSize = rowSize * h;
    BITMAPFILEHEADER bf = {}; bf.bfType = 0x4D42; bf.bfSize = 54 + dataSize; bf.bfOffBits = 54;
    BITMAPINFOHEADER bi = {}; bi.biSize = 40; bi.biWidth = w; bi.biHeight = h;
    bi.biPlanes = 1; bi.biBitCount = 24; bi.biSizeImage = dataSize;
    fwrite(&bf, 1, 14, f); fwrite(&bi, 1, 40, f);
    std::vector<uint8_t> row(rowSize, 0);
    for (int y = h - 1; y >= 0; y--) {            // BMP is bottom-up
        const uint8_t* src = bgra + (size_t)y * stride;
        for (int x = 0; x < w; x++) {              // BGRA -> BGR
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        fwrite(row.data(), 1, rowSize, f);
    }
    fclose(f);
}

void CDX11VideoProcessor::LogMaskProbe()
{
	if (!m_MaskProbe || !m_SkyMask || !m_pDeviceContext || !m_pMLDebugFile) return;
	m_pDeviceContext->CopyResource(m_MaskProbe, m_SkyMask);
	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (FAILED(m_pDeviceContext->Map(m_MaskProbe, 0, D3D11_MAP_READ, 0, &mr))) return;
	const uint8_t* p = (const uint8_t*)mr.pData;
	const uint32_t pitch = mr.RowPitch;
	long long nR = 0, nG = 0, n = 0;
	for (int y = 0; y < 360; y += 6)
		for (int x = 0; x < 640; x += 6) {
			const uint8_t* t = p + (size_t)y * pitch + (size_t)x * 2;
			if (t[0] > 128) nR++;
			if (t[1] > 128) nG++;
			n++;
		}
	const uint8_t* cp = p + 180 * (size_t)pitch + 320 * 2;
	fwprintf(m_pMLDebugFile,
		L"MASKPROBE cpuP=%.4f gpuR=%.3f gpuG=%.3f centerRG=(%u,%u) dbg=%.0f str=%.3f\n",
		(double)m_PersonFrac, (double)((double)nR / n), (double)((double)nG / n),
		(unsigned)cp[0], (unsigned)cp[1],
		(double)m_lastMLParams.MLSkinPersonDebugVis, (double)m_lastMLParams.MLSkinPersonStrength);
	fflush(m_pMLDebugFile);
	m_pDeviceContext->Unmap(m_MaskProbe, 0);
}

HRESULT CDX11VideoProcessor::LoadSkinLUT()
{
	LPVOID data = nullptr;
	DWORD size = 0;
	HRESULT hr = GetDataFromResource(data, size, IDF_SKIN_LUT);
	if (FAILED(hr) || !data || size < 20) {
		return E_FAIL;
	}

	// header: 4x float cr0,cr1,cb0,cb1 + 2x u16 N,N, then N*N u8 P(skin)
	const float* f = (const float*)data;
	const uint16_t* n = (const uint16_t*)((const BYTE*)data + 16);
	const UINT N = n[0];
	if (N == 0 || n[1] != N || (size_t)(size - 20) < (size_t)N * N) {
		return E_FAIL;
	}

	m_fSkinLUTCR0 = f[0]; m_fSkinLUTCR1 = f[1];
	m_fSkinLUTCB0 = f[2]; m_fSkinLUTCB1 = f[3];

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = N;
	desc.Height = N;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init = { (const BYTE*)data + 20, (UINT)N, 0 };
	hr = m_pDevice->CreateTexture2D(&desc, &init, &m_SkinLUT);
	if (FAILED(hr)) {
		return hr;
	}
	// CPU rast dense cache for the skin-metric (spatial-delta) logging.
	m_SkinLutN = (int)N;
	m_SkinLutCpu.assign((const BYTE*)data + 20, (const BYTE*)data + 20 + (size_t)N * N);
	hr = m_pDevice->CreateShaderResourceView(m_SkinLUT, nullptr, &m_SkinLUTSRV);
	if (FAILED(hr)) {
		return hr;
	}

	if (!m_pSamplerSkin) {
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		hr = m_pDevice->CreateSamplerState(&sd, &m_pSamplerSkin);
	}

	DLog(L"CDX11VideoProcessor::LoadSkinLUT() {0}x{0} cr[{1:.4f},{2:.4f}] cb[{3:.4f},{4:.4f}]",
		N, m_fSkinLUTCR0, m_fSkinLUTCR1, m_fSkinLUTCB0, m_fSkinLUTCB1);
	return hr;
}

// DELIVERED-frame instrument ---------------------------------------------------
//
// The Zion models consume SOURCE-PQ statistics and act on the rendered frame
// without ever seeing it (the extractor reads the pre-correction texture, the
// grade passes read the post-correction one). So a change to the tone curve, to
// refWhite or to the calibration LUT silently invalidates every prediction the
// models make, and the only thing that notices is the viewer. These two caches
// are the missing measurement: what the tone curve produced, and what the grade
// produced, in the delivered frame's own encoded codes (0..255, comparable to a
// screen grab).
//
// Both downsamples run at DRAW time into caches this class owns, so neither
// depends on a post-scale chain texture outliving the frame. Both are
// debug-gated: with the instrument off this is exactly zero extra work.
void CDX11VideoProcessor::DownsampleDelivered(const Tex2D_t& src, ID3D11Texture2D* dst)
{
	if (!m_pPSMLDownsample || !dst || !src.pShaderResource) {
		return;
	}
	const CRect fullRect(0, 0, ML_DOWNSAMPLE_W, ML_DOWNSAMPLE_H);
	const CRect texRect(0, 0, src.desc.Width, src.desc.Height);
	TextureCopyRect(src, dst, texRect, fullRect, m_pPSMLDownsample, nullptr, 0, false);
}

void CDX11VideoProcessor::ReadDeliveredStats(unsigned long long frame)
{
	if (!m_bMLDebug || !m_pMLDebugFile || !m_MLStaging) {
		return;
	}

	// The content RECT in the delivered frame's own space, in readback pixels.
	//
	// Two mattes stack here and both have to come out:
	//   1. the PILLARBOX the player adds â€” m_videoRect is the destination rect, so
	//      everything outside it is black. On an ultrawide display this is the big
	//      one: 3840x2160 fitted into a 3440x1440 window is 2560x1440, i.e. 25.6% of
	//      the frame is black COLUMNS, which no row crop can touch.
	//   2. the film's own LETTERBOX, which lives INSIDE m_videoRect. The bar detector
	//      finds it on the source readback (rows of ML_DOWNSAMPLE_H), so it has to be
	//      mapped through the video rect before it means anything in window space.
	// Cropping only (2) left the pillarbox in; cropping only (1) threw the film's
	// matte away and kept its rows. Both produced a crushFrac that looked like
	// content and was geometry.
	m_DeliveredTopRow = 0;
	m_DeliveredBotRow = ML_DOWNSAMPLE_H - 1;
	m_DeliveredLeftCol = 0;
	m_DeliveredRightCol = ML_DOWNSAMPLE_W - 1;
	{
		const int winW = (int)m_windowRect.Width();
		const int winH = (int)m_windowRect.Height();
		const int vidW = (int)m_videoRect.Width();
		const int vidH = (int)m_videoRect.Height();
		if (winW > 0 && winH > 0 && vidW > 0 && vidH > 0) {
			// Pillarbox: the video rect's own horizontal extent.
			m_DeliveredLeftCol  = (int)floorf((float)m_videoRect.left / winW * ML_DOWNSAMPLE_W);
			m_DeliveredRightCol = (int)ceilf((float)(m_videoRect.left + vidW) / winW * ML_DOWNSAMPLE_W) - 1;

			// Letterbox inside the video rect, mapped from source-readback rows.
			// contentBottom < 0 means the detector has not produced a band yet â€”
			// fall back to the full video rect rather than a zero-height crop.
			const bool haveBars = (m_MLBarDetected.contentBottom >= m_MLBarDetected.contentTop);
			const float barTop = haveBars ? (float)m_MLBarDetected.contentTop / ML_DOWNSAMPLE_H : 0.0f;
			const float barBot = haveBars ? (float)(m_MLBarDetected.contentBottom + 1) / ML_DOWNSAMPLE_H : 1.0f;
			m_DeliveredTopRow = (int)floorf(((float)m_videoRect.top + barTop * vidH) / winH * ML_DOWNSAMPLE_H);
			m_DeliveredBotRow = (int)ceilf (((float)m_videoRect.top + barBot * vidH) / winH * ML_DOWNSAMPLE_H) - 1;
		}
	}

	// One Map per boundary, sequentially, into the shared staging. Scene rate only:
	// a read-back is the one genuinely expensive thing here, and a scene is the
	// unit the statistics mean anything at.
	auto readOne = [&](ID3D11Texture2D* cache, bool have, MLRenderedLumaStats& out) {
		out = MLRenderedLumaStats();
		if (!cache || !have) {
			return;
		}
		m_pDeviceContext->CopyResource(m_MLStaging, cache);
		D3D11_MAPPED_SUBRESOURCE mr = {};
		if (FAILED(m_pDeviceContext->Map(m_MLStaging, 0, D3D11_MAP_READ, 0, &mr))) {
			return;
		}
		// Content rows, mapped into the space THIS cache was captured in.
		//
		// Not m_MLBarDetected: those rows are measured on the convert output, which
		// is VIDEO-sized, while these caches come off the post-scale chain, which is
		// WINDOW-sized. Reusing them crops the wrong rows â€” a 2.39:1 film has the same
		// bar FRACTION in both spaces, so the result looks plausible and is still
		// wrong, which is why crush sat at a constant 0.258 on every scene no matter
		// what was playing. Map the content rect through m_videoRect/m_windowRect,
		// exactly as the bar cbuffer's uBarV0/uBarSpan do.
		BuildRenderedLumaStats((const uint16_t*)mr.pData,
		                       (int)(mr.RowPitch / sizeof(uint16_t)), out,
		                       m_DeliveredTopRow, m_DeliveredBotRow,
		                       m_DeliveredLeftCol, m_DeliveredRightCol);
		m_pDeviceContext->Unmap(m_MLStaging, 0);
	};
	readOne(m_MLDeliveredCurveOut.p,  m_bDeliveredA, m_DeliveredCurveOut);
	readOne(m_MLDeliveredPostGrade.p, m_bDeliveredB, m_DeliveredPostGrade);
	m_bDeliveredA = m_bDeliveredB = false;

	auto fmt = [](const MLRenderedLumaStats& s) -> std::wstring {
		if (!s.valid) {
			return L"n/a";
		}
		wchar_t b[192];
		swprintf_s(b, L"p01=%.0f p05=%.0f p25=%.0f p50=%.0f p75=%.0f p95=%.0f p99=%.0f mean=%.1f crush=%.3f shMean=%.0f shN=%d",
		           (double)s.p01, (double)s.p05, (double)s.p25, (double)s.p50,
		           (double)s.p75, (double)s.p95, (double)s.p99, (double)s.mean,
		           (double)s.crushFrac, (double)s.shadowMean, s.shadowCount);
		return b;
	};
	// crop= is printed so every number on the line is auditable: if the band is wrong
	// (or the source's own bars differ from the window's), that shows here instead of
	// silently becoming "shadow crush".
	//
	// look=/tr=/sh=/pu=/dbg= are here so ONE line answers "what did the user ask for,
	// what did the shader get, and what did the frame become". curveOut is measured
	// AFTER the tone curve and the taste operators, postGrade AFTER the grade chain --
	// so a dial that moves curveOut but not postGrade is being overwritten downstream,
	// and a dial that moves neither never reached ApplyLook at all. Before this,
	// deciding between those two needed a human watching the screen, which is not
	// instrumentation. dbg= is the debug-view selector, because a DELIVERED line that
	// says the picture is a greyscale delta map is a line nobody can interpret.
	// tr/sh/pu are the values the measured frame was DRAWN with (stamped at
	// downsample time), not the values live at log time -- those differ by one push
	// during a sweep, and the lag is printed explicitly when it exists so a line can
	// never be read as measuring a setting it was not drawn with.
	wchar_t lag[80] = L"";
	if (m_DeliveredTrim != m_iExposureTrim || m_DeliveredShadow != m_iShadowLift
	    || m_DeliveredPunch != m_iPunch) {
		swprintf_s(lag, L" lag[live tr=%+d sh=%+d pu=%+d]",
		           m_iExposureTrim, m_iShadowLift, m_iPunch);
	}
	fwprintf(m_pMLDebugFile,
		L"DELIVERED frame=%llu look=%s tr=%+d sh=%+d pu=%+d dbg=%.0f%s | crop=[%d..%d]x[%d..%d] of %dx%d win=%dx%d vid=%dx%d (%.1f%% of frame) | curveOut: %s | postGrade: %s\n",
		frame, kLookStamp, m_DeliveredTrim, m_DeliveredShadow, m_DeliveredPunch,
		(double)m_fHdrGt7Dbg, lag,
		m_DeliveredTopRow, m_DeliveredBotRow, m_DeliveredLeftCol, m_DeliveredRightCol,
		ML_DOWNSAMPLE_H, ML_DOWNSAMPLE_W,
		(int)m_windowRect.Width(), (int)m_windowRect.Height(),
		(int)m_videoRect.Width(), (int)m_videoRect.Height(),
		100.0 * (m_DeliveredBotRow - m_DeliveredTopRow + 1) * (m_DeliveredRightCol - m_DeliveredLeftCol + 1)
		      / (ML_DOWNSAMPLE_H * ML_DOWNSAMPLE_W),
		fmt(m_DeliveredCurveOut).c_str(), fmt(m_DeliveredPostGrade).c_str());
	fflush(m_pMLDebugFile);
}

void CDX11VideoProcessor::CreateMLTextures()
{
	if (m_MLDownsample || !m_pDevice) {
		return;
	}

	D3D11_TEXTURE2D_DESC cache = {};
	cache.Width = ML_DOWNSAMPLE_W;
	cache.Height = ML_DOWNSAMPLE_H;
	cache.MipLevels = 1;
	cache.ArraySize = 1;
	cache.Format = DXGI_FORMAT_R16_UNORM;
	cache.SampleDesc.Count = 1;
	cache.Usage = D3D11_USAGE_DEFAULT;
	cache.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	HRESULT hr = m_pDevice->CreateTexture2D(&cache, nullptr, &m_MLDownsample);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CreateMLTextures() failed to create the luma cache: {}", hr);
		return;
	}

	D3D11_TEXTURE2D_DESC staging = cache;
	staging.Usage = D3D11_USAGE_STAGING;
	staging.BindFlags = 0;
	staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = m_pDevice->CreateTexture2D(&staging, nullptr, &m_MLStaging);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CreateMLTextures() failed to create the staging texture: {}", hr);
		m_MLDownsample.Release();
	}

	// DELIVERED-frame instrument: two more caches of the SAME shape. They share
	// m_MLStaging at read-back time (one Map each, scene rate, sequential â€” the same
	// thread owns both), so this costs two textures and no extra staging. A failed
	// create just disables that boundary's measurement; the log says so.
	hr = m_pDevice->CreateTexture2D(&cache, nullptr, &m_MLDeliveredCurveOut);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CreateMLTextures(): delivered cache A unavailable ({})", hr);
		m_MLDeliveredCurveOut.Release();
	}
	hr = m_pDevice->CreateTexture2D(&cache, nullptr, &m_MLDeliveredPostGrade);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CreateMLTextures(): delivered cache B unavailable ({})", hr);
		m_MLDeliveredPostGrade.Release();
	}

	// Face detection: 480x288 BGRA8 downsample + staging
	D3D11_TEXTURE2D_DESC faceDesc = {};
	faceDesc.Width = 480;
	faceDesc.Height = 288;
	faceDesc.MipLevels = 1;
	faceDesc.ArraySize = 1;
	faceDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	faceDesc.SampleDesc.Count = 1;
	faceDesc.Usage = D3D11_USAGE_DEFAULT;
	faceDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
	hr = m_pDevice->CreateTexture2D(&faceDesc, nullptr, &m_FaceDownsample);
	if (SUCCEEDED(hr)) {
		D3D11_TEXTURE2D_DESC faceStg = faceDesc;
		faceStg.Usage = D3D11_USAGE_STAGING;
		faceStg.BindFlags = 0;
		faceStg.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		hr = m_pDevice->CreateTexture2D(&faceStg, nullptr, &m_FaceStaging);
		if (FAILED(hr)) {
			m_FaceDownsample.Release();
		}
	}
}

// Anchor used by GetModuleHandleExW to resolve this DLL's own module handle
// (model files ship next to the filter, like the install cmds).
static void MLModulePathAnchor() {}

std::wstring CDX11VideoProcessor::GetMLModuleDir()
{
	wchar_t filename[MAX_PATH] = {};
	HMODULE hModule = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&MLModulePathAnchor, &hModule) && hModule
		&& GetModuleFileNameW(hModule, filename, MAX_PATH) != 0 && filename[0]) {
		wchar_t* p = wcsrchr(filename, L'\\');
		if (p) {
			*p = 0;
		}
		return filename;
	}
	return L".";
}

std::wstring CDX11VideoProcessor::GetMLModelPath(const wchar_t* fileName)
{
	return GetMLModuleDir() + L"\\" + fileName;
}

void CDX11VideoProcessor::InitMLDebug()
{
	// The log file is opened unconditionally in the constructor.
	// This method only writes the per-frame CSV header when debug is toggled on.
	if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame == 0) {
		fwprintf(m_pMLDebugFile,
			L"frame,time_100ns,active,mode,gamma,shadow,highlight,"
			L"ispq,swapcs,swfmt,steps,tmactive,winW,winH,srcW,srcH,vidL,vidT,vidR,vidB,"
			L"mlmin,mlmax,mlavg,clipfrac,edgefrac,logCOPY,"
			L"featReady,stale,convSeen,texConv,feat0,feat1,pred,dehaze,rolloffCtl,"
			// Appended 2026-09-20. The swap chain cannot identify the pipeline â€”
			// it is G22P709 in BOTH "tone mapped" and "not tone mapped" on an SDR
			// display â€” so a capture with the two could not be told apart, and the
			// comparison that mattered was unreadable. `correction` names the
			// converter actually selected and `mlIsPQ` is the domain the Zion grade
			// was TOLD its input is; those two must agree.
			L"convertSdr,correction,sdrNits,mlIsPQ,"
			// Which CURVE the converter is applying, and whether the experimental
			// mapper is armed. Added with the four above for the same reason: without
			// them a capture cannot be attributed to a setting, and "the row did
			// nothing" cannot be told apart from "the row was never read".
			L"toneCurve,expTm,toneLutActive\n");
		fwprintf(m_pMLDebugFile, L"# debug on (ML enabled=%d, copy=%d)\n", (m_bML ? 1 : 0), (m_bMLDebugCopy ? 1 : 0));
		fflush(m_pMLDebugFile);
	}
}

void CDX11VideoProcessor::LogMLFrame()
{
	if (!m_bMLDebug || !m_pMLDebugFile) {
		return;
	}
	m_MLDebugFrame++;
	m_MLDebugFeatReady = m_bMLFeaturesReady ? 1 : 0;

	const float gamma = m_lastMLParams.MLGamma;
	const float shadow = m_lastMLParams.MLShadowToe;
	const float rolloff = m_lastMLParams.MLHighlightRolloff;
	const bool bIsPQ = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
	const wchar_t* pColor = L"?";
	switch (m_currentSwapChainColorSpace) {
	case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: pColor = L"G22P709"; break;
	case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: pColor = L"G2084P2020"; break;
	case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: pColor = L"G10P709"; break;
	default: break;
	}

	fwprintf(m_pMLDebugFile,
		L"%llu,%lld,%d,%d,%.4f,%.4f,%.4f,%d,%s,%d,%u,%d,%d,%d,%u,%u,%d,%d,%d,%d,"
		L"%u,%u,%.4f,%.4f,%.4f,%d,%d,%d,%d,%d,%.4f,%.4f,%.4f,%.4f,%.4f,"
		L"%d,%s,%d,%d,%d,%d,%d\n",
		m_MLDebugFrame,
		(long long)m_rtStart,
		(m_bMLActive ? 1 : 0),
		m_iMLMode,
		(double)gamma, (double)shadow, (double)rolloff,
		(bIsPQ ? 1 : 0),
		pColor,
		(int)m_SwapChainFmt,
		(unsigned)m_MLDebugStepCount,
		(m_pPSHDR10ToneMapping ? 1 : 0),
		m_MLDebugWinW, m_MLDebugWinH,
		(UINT)m_srcRectWidth, (UINT)m_srcRectHeight,
		m_videoRect.left, m_videoRect.top, m_videoRect.right, m_videoRect.bottom,
		m_MLDebugLastMin, m_MLDebugLastMax,
		(double)m_MLDebugLastAvg, (double)m_MLDebugLastClipF, (double)m_MLDebugLastEdgeF,
		(m_bMLDebugCopy ? 1 : 0),
		m_MLDebugFeatReady, m_MLDebugStale, m_MLDebugConvertSeen, m_MLDebugTexConv,
		(double)m_MLDebugFeat0, (double)m_MLDebugFeat1, (double)m_MLDebugPred, (double)m_MLShadowDehazeApplied, (double)m_MLRolloffCtrlApplied,
		// Four specifiers, four arguments â€” keep them in step. A specifier added
		// without its argument corrupts the file this log exists to be read from.
		(int)m_bConvertToSdr,
		(m_strCorrection ? m_strCorrection : L"-"),
		m_iSDRDisplayNits,
		(m_lastMLParams.IsPQ > 0.5f ? 1 : 0),
		m_iHdrLocalToneMappingType,
		m_iExperimentalToneMapper,
		(ToneLutActive() ? 1 : 0));
	fflush(m_pMLDebugFile);
}

// Downscales the given ML-output stage into the 256x144 cache and logs luma
// stats (min/max/avg, fraction clipped >0.98, mean-abs-gradient edge metric)
// so a corrupted frame can be diagnosed from the log alone. ~every 8 frames.
void CDX11VideoProcessor::LogMLFrameStats(const Tex2D_t& src, const wchar_t* tag)
{
	if (!m_bMLDebug || !m_pMLDebugFile || !m_pPSMLDownsample || !m_MLDownsample || !m_MLStaging) {
		return;
	}

	const CRect full(0, 0, ML_DOWNSAMPLE_W, ML_DOWNSAMPLE_H);
	const CRect srcRect(0, 0, (int)src.desc.Width, (int)src.desc.Height);
	if (FAILED(TextureCopyRect(src, m_MLDownsample, srcRect, full, m_pPSMLDownsample, nullptr, 0, false))) {
		return;
	}
	m_pDeviceContext->CopyResource(m_MLStaging, m_MLDownsample);

	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (FAILED(m_pDeviceContext->Map(m_MLStaging, 0, D3D11_MAP_READ, 0, &mr))) {
		return;
	}
	const uint16_t* p = (const uint16_t*)mr.pData;
	const int rowPitch = (int)(mr.RowPitch / 2);
	const int w = ML_DOWNSAMPLE_W, h = ML_DOWNSAMPLE_H;
	uint64_t sum = 0, over = 0, edge = 0;
	uint32_t mn = 65535, mx = 0;
	for (int y = 0; y < h; y++) {
		const uint16_t* row = p + (size_t)y * rowPitch;
		for (int x = 0; x < w; x++) {
			const uint32_t v = row[x];
			sum += v;
			if (v < mn) mn = v;
			if (v > mx) mx = v;
			if (v > 65535u * 98 / 100) over++;
			if (x > 0) {
				const uint32_t d = (v > row[x - 1]) ? (v - row[x - 1]) : (row[x - 1] - v);
				if (d > 3276) edge++; // ~>5% step between neighbours
			}
		}
	}
	m_pDeviceContext->Unmap(m_MLStaging, 0);

	m_MLDebugLastMin = (uint16_t)mn;
	m_MLDebugLastMax = (uint16_t)mx;
	m_MLDebugLastAvg = (float)((double)sum / (w * h * 65535.0));
	m_MLDebugLastClipF = (float)((double)over / (w * h));
	m_MLDebugLastEdgeF = (float)((double)edge / (w * (h - 1) + (h - 1) * (w - 1)));

	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"STATS,%s,%u,%u,%.4f,%.4f,%.4f\n",
			tag, (unsigned)mn, (unsigned)mx, (double)m_MLDebugLastAvg,
			(double)m_MLDebugLastClipF, (double)m_MLDebugLastEdgeF);
		fflush(m_pMLDebugFile);
	}
}

HRESULT CDX11VideoProcessor::SetShaderDoviCurvesPoly()
{
	ASSERT(m_Dovi.bValid);

	PS_DOVI_POLY_CURVE polyCurves[3] = {};

	const float scale = 1.0f / ((1 << m_Dovi.msd.Header.bl_bit_depth) - 1);
	const float scale_coef = 1.0f / (1u << m_Dovi.msd.Header.coef_log2_denom);

	for (int c = 0; c < 3; c++) {
		const auto& curve = m_Dovi.msd.Mapping.curves[c];
		auto& out = polyCurves[c];

		const int num_coef = curve.num_pivots - 1;
		bool has_poly = false;
		bool has_mmr = false;

		for (int i = 0; i < num_coef; i++) {
			switch (curve.mapping_idc[i]) {
			case 0: // polynomial
				has_poly = true;
				out.coeffs_data[i].x = scale_coef * curve.poly_coef[i][0];
				out.coeffs_data[i].y = (curve.poly_order[i] >= 1) ? scale_coef * curve.poly_coef[i][1] : 0.0f;
				out.coeffs_data[i].z = (curve.poly_order[i] >= 2) ? scale_coef * curve.poly_coef[i][2] : 0.0f;
				out.coeffs_data[i].w = 0.0f; // order=0 signals polynomial
				break;
			case 1: // mmr
				has_mmr = true;
				// not supported, leave as is
				out.coeffs_data[i].x = 0.0f;
				out.coeffs_data[i].y = 1.0f;
				out.coeffs_data[i].z = 0.0f;
				out.coeffs_data[i].w = 0.0f;
				break;
			}
		}

		const int n = curve.num_pivots - 2;
		for (int i = 0; i < n; i++) {
			out.pivots_data[i].x = scale * curve.pivots[i + 1];
		}
		for (int i = n; i < 7; i++) {
			out.pivots_data[i].x = 1e9f;
		}
	}

	HRESULT hr;

	if (m_pDoviCurvesConstantBuffer) {
		D3D11_MAPPED_SUBRESOURCE mr;
		hr = m_pDeviceContext->Map(m_pDoviCurvesConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
		if (SUCCEEDED(hr)) {
			memcpy(mr.pData, &polyCurves, sizeof(polyCurves));
			m_pDeviceContext->Unmap(m_pDoviCurvesConstantBuffer, 0);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = { sizeof(polyCurves), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
		D3D11_SUBRESOURCE_DATA InitData = { &polyCurves, 0, 0 };
		hr = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoviCurvesConstantBuffer);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::SetShaderDoviCurves()
{
	ASSERT(m_Dovi.bValid);

	PS_DOVI_CURVE cbuffer[3] = {};

	for (int c = 0; c < 3; c++) {
		const auto& curve = m_Dovi.msd.Mapping.curves[c];
		auto& out = cbuffer[c];

		bool has_poly = false, has_mmr = false, mmr_single = true;
		uint32_t mmr_idx = 0, min_order = 3, max_order = 1;

		const float scale_coef = 1.0f / (1 << m_Dovi.msd.Header.coef_log2_denom);
		const int num_coef = curve.num_pivots - 1;
		for (int i = 0; i < num_coef; i++) {
			switch (curve.mapping_idc[i]) {
			case 0: // polynomial
				has_poly = true;
				out.coeffs_data[i].x = scale_coef * curve.poly_coef[i][0];
				out.coeffs_data[i].y = (curve.poly_order[i] >= 1) ? scale_coef * curve.poly_coef[i][1] : 0.0f;
				out.coeffs_data[i].z = (curve.poly_order[i] >= 2) ? scale_coef * curve.poly_coef[i][2] : 0.0f;
				out.coeffs_data[i].w = 0.0f; // order=0 signals polynomial
				break;
			case 1: // mmr
				min_order = std::min<int>(min_order, curve.mmr_order[i]);
				max_order = std::max<int>(max_order, curve.mmr_order[i]);
				mmr_single = !has_mmr;
				has_mmr = true;
				out.coeffs_data[i].x = scale_coef * curve.mmr_constant[i];
				out.coeffs_data[i].y = static_cast<float>(mmr_idx);
				out.coeffs_data[i].w = static_cast<float>(curve.mmr_order[i]);
				for (int j = 0; j < curve.mmr_order[i]; j++) {
					// store weights per order as two packed float4s
					out.mmr_data[mmr_idx].x = scale_coef * curve.mmr_coef[i][j][0];
					out.mmr_data[mmr_idx].y = scale_coef * curve.mmr_coef[i][j][1];
					out.mmr_data[mmr_idx].z = scale_coef * curve.mmr_coef[i][j][2];
					out.mmr_data[mmr_idx].w = 0.0f; // unused
					mmr_idx++;
					out.mmr_data[mmr_idx].x = scale_coef * curve.mmr_coef[i][j][3];
					out.mmr_data[mmr_idx].y = scale_coef * curve.mmr_coef[i][j][4];
					out.mmr_data[mmr_idx].z = scale_coef * curve.mmr_coef[i][j][5];
					out.mmr_data[mmr_idx].w = scale_coef * curve.mmr_coef[i][j][6];
					mmr_idx++;
				}
				break;
			}
		}

		const float scale = 1.0f / ((1 << m_Dovi.msd.Header.bl_bit_depth) - 1);
		const int n = curve.num_pivots - 2;
		for (int i = 0; i < n; i++) {
			out.pivots_data[i].x = scale * curve.pivots[i + 1];
		}
		for (int i = n; i < 7; i++) {
			out.pivots_data[i].x = 1e9f;
		}

		if (has_poly) {
			out.params.methods = PS_RESHAPE_POLY;
		}
		if (has_mmr) {
			out.params.methods |= PS_RESHAPE_MMR;
			out.params.mmr_single = mmr_single;
			out.params.min_order = min_order;
			out.params.max_order = max_order;
		}
	}

	HRESULT hr;

	if (m_pDoviCurvesConstantBuffer) {
		D3D11_MAPPED_SUBRESOURCE mr;
		hr = m_pDeviceContext->Map(m_pDoviCurvesConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
		if (SUCCEEDED(hr)) {
			memcpy(mr.pData, &cbuffer, sizeof(cbuffer));
			m_pDeviceContext->Unmap(m_pDoviCurvesConstantBuffer, 0);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = { sizeof(cbuffer), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		hr = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoviCurvesConstantBuffer);
	}

	return hr;
}

void CDX11VideoProcessor::UpdateTexParams(int cdepth)
{
	switch (m_iTexFormat) {
	case TEXFMT_AUTOINT:
		// 2.137.0 (from Unplugged 2.3.0): 10-bit also when the display link is 10-bit, so an 8-bit
		// SDR source on a 10-bit display is processed and sent at 10-bit (was 8-bit throughout)
		m_InternalTexFmt = (cdepth > 8 || m_bVPUseRTXVideoHDR || m_DisplayBitsPerChannel >= 10) ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
		break;
	case TEXFMT_8INT:    m_InternalTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;     break;
	case TEXFMT_10INT:   m_InternalTexFmt = DXGI_FORMAT_R10G10B10A2_UNORM;  break;
	case TEXFMT_16FLOAT: m_InternalTexFmt = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
	default:
		ASSERT(FALSE);
	}
}

void CDX11VideoProcessor::UpdateRenderRect()
{
	m_renderRect.IntersectRect(m_videoRect, m_windowRect);
	UpdateScalingStrings();
}

void CDX11VideoProcessor::UpdateScalingStrings()
{
	const int w2 = m_videoRect.Width();
	const int h2 = m_videoRect.Height();
	int w1, h1;
	if (m_iRotation == 90 || m_iRotation == 270) {
		w1 = m_srcRectHeight;
		h1 = m_srcRectWidth;
	} else {
		w1 = m_srcRectWidth;
		h1 = m_srcRectHeight;
	}
	m_strShaderX = (w1 == w2) ? nullptr
		: (w1 > w2)
		? s_Downscaling11ResIDs[m_iDownscaling].description
		: s_Upscaling11ResIDs[m_iUpscaling].description;
	m_strShaderY = (h1 == h2) ? nullptr
		: (h1 > h2)
		? s_Downscaling11ResIDs[m_iDownscaling].description
		: s_Upscaling11ResIDs[m_iUpscaling].description;
}

void CDX11VideoProcessor::CalcStatsParams()
{
	if (m_pDeviceContext && !m_windowRect.IsRectEmpty()) {
		SIZE rtSize = m_windowRect.Size();

		if (S_OK == m_Font3D.CreateFontBitmap(L"Consolas", m_StatsFontH, 0)) {
			SIZE charSize = m_Font3D.GetMaxCharMetric();
			m_StatsRect.right  = m_StatsRect.left + 61 * charSize.cx + 5 + 3;
			m_StatsRect.bottom = m_StatsRect.top + 19 * charSize.cy + 5 + 3;
		}
		m_StatsBackground.Set(m_StatsRect, rtSize, D3DCOLOR_ARGB(80, 0, 0, 0));

		CalcGraphParams();
		m_Underlay.Set(m_GraphRect, rtSize, D3DCOLOR_ARGB(80, 0, 0, 0));

		m_Lines.ClearPoints(rtSize);
		POINT points[2];
		const int linestep = 20 * m_Yscale;
		for (int y = m_GraphRect.top + (m_Yaxis - m_GraphRect.top) % (linestep); y < m_GraphRect.bottom; y += linestep) {
			points[0] = { m_GraphRect.left,  y };
			points[1] = { m_GraphRect.right, y };
			m_Lines.AddPoints(points, std::size(points), (y == m_Yaxis) ? D3DCOLOR_XRGB(150, 150, 255) : D3DCOLOR_XRGB(100, 100, 255));
		}
		m_Lines.UpdateVertexBuffer();
	}
}

HRESULT CDX11VideoProcessor::MemCopyToTexSrcVideo(const BYTE* srcData, const int srcPitch)
{
	HRESULT hr = S_FALSE;
	D3D11_MAPPED_SUBRESOURCE mappedResource = {};

	if (m_TexSrcVideo.pTexture2) {
		hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			m_pCopyPlaneFn(m_srcHeight, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, srcPitch);
			m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture, 0);

			hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture2, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
			if (SUCCEEDED(hr)) {
				const UINT cromaH = m_srcHeight / m_srcParams.pDX11Planes->div_chroma_h;
				const int cromaPitch = (m_TexSrcVideo.pTexture3) ? srcPitch / m_srcParams.pDX11Planes->div_chroma_w : srcPitch;
				srcData += srcPitch * m_srcHeight;
				m_pCopyPlaneFn(cromaH, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, cromaPitch);
				m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture2, 0);

				if (m_TexSrcVideo.pTexture3) {
					hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture3, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
					if (SUCCEEDED(hr)) {
						srcData += cromaPitch * cromaH;
						m_pCopyPlaneFn(cromaH, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, cromaPitch);
						m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture3, 0);
					}
				}
			}
		}
	} else {
		hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			const BYTE* src = (srcPitch < 0) ? srcData + srcPitch * (1 - (int)m_srcLines) : srcData;
			m_pCopyPlaneFn(m_srcLines, (BYTE*)mappedResource.pData, mappedResource.RowPitch, src, srcPitch);
			m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture, 0);
		}
	}

	return hr;
}

HRESULT CDX11VideoProcessor::SetDevice(ID3D11Device *pDevice, ID3D11DeviceContext *pContext)
{
	DLog(L"CDX11VideoProcessor::SetDevice()");

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();
	ReleaseDevice();

	CheckPointer(pDevice, E_POINTER);

	HRESULT hr = pDevice->QueryInterface(IID_PPV_ARGS(&m_pDevice));
	if (FAILED(hr)) {
		return hr;
	}
	if (pContext) {
		hr = pContext->QueryInterface(IID_PPV_ARGS(&m_pDeviceContext));
		if (FAILED(hr)) {
			return hr;
		}
	} else {
		m_pDevice->GetImmediateContext1(&m_pDeviceContext);
	}

	// for d3d11 subtitles
	CComQIPtr<ID3D10Multithread> pMultithread(m_pDeviceContext);
	pMultithread->SetMultithreadProtected(TRUE);

	CComPtr<IDXGIDevice> pDXGIDevice;
	hr = m_pDevice->QueryInterface(IID_PPV_ARGS(&pDXGIDevice));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : QueryInterface(IDXGIDevice) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	CComPtr<IDXGIAdapter> pDXGIAdapter;
	hr = pDXGIDevice->GetAdapter(&pDXGIAdapter);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : GetAdapter(IDXGIAdapter) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	DXGI_ADAPTER_DESC dxgiAdapterDesc = {};
	hr = pDXGIAdapter->GetDesc(&dxgiAdapterDesc);
	if (SUCCEEDED(hr)) {
		m_VendorId = dxgiAdapterDesc.VendorId;
		m_strAdapterDescription = std::format(L"{} ({:04X}:{:04X})", dxgiAdapterDesc.Description, dxgiAdapterDesc.VendorId, dxgiAdapterDesc.DeviceId);
		DLog(L"Graphics DXGI adapter: {}", m_strAdapterDescription);
	}

	HRESULT hr2 = m_D3D11VP.InitVideoDevice(m_pDevice, m_pDeviceContext, m_VendorId);
	DLogIf(FAILED(hr2), L"CDX11VideoProcessor::SetDevice() : InitVideoDevice failed with error {}", HR2Str(hr2));

	D3D11_SAMPLER_DESC SampDesc = {};
	SampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	SampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	SampDesc.MinLOD = 0;
	SampDesc.MaxLOD = D3D11_FLOAT32_MAX;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerPoint));

	SampDesc.Filter = D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT; // linear interpolation for magnification
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerLinear));

	SampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	SampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	SampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerDither));

	D3D11_BLEND_DESC bdesc = {};
	bdesc.RenderTarget[0].BlendEnable = TRUE;
	bdesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	bdesc.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA;
	bdesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	bdesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	bdesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
	bdesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	bdesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBlendState(&bdesc, &m_pAlphaBlendState));

	LPVOID data;
	DWORD size;
	EXECUTE_ASSERT(S_OK == GetDataFromResource(data, size, IDF_VS_11_SIMPLE));
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateVertexShader(data, size, nullptr, &m_pVS_Simple));

	D3D11_INPUT_ELEMENT_DESC Layout[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}
	};
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateInputLayout(Layout, std::size(Layout), data, size, &m_pVSimpleInputLayout));

	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_Simple, IDF_PS_11_SIMPLE));

#if TEST_SHADER
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_TEST, IDF_PS_11_TEST));
#endif

	D3D11_BUFFER_DESC BufferDesc = { sizeof(VERTEX) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pVertexBuffer));

	BufferDesc = { sizeof(FLOAT) * 4 * 2, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pResizeShaderConstantBuffer));

	BufferDesc = { sizeof(FLOAT) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pHalfOUtoInterlaceConstantBuffer));

	// 8 floats: [0..1] dither coord scale, [2] cube LUT enabled, [3] cube LUT size,
	// [4] dither active. Grew from 4 when the display LUT moved into this pass.
	// 2.88.1: 12 floats: [8] output gamma (0 = as is, 1 = 2.4, 2 = BT.1886), [9] BT.1886 black.
	// 2.154.0: 44 floats: [12..15] gamut mapping on, gamma, knee, pad; [16..27] the matrix to the
	// projector's primaries (3 float4 rows), [28..39] back, [40..43] the projector's luminance weights.
	BufferDesc = { sizeof(FLOAT) * 44, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pFinalPassConstantBuffer));

	BufferDesc = { sizeof(PS_EXTSHADER_CONSTANTS), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pPostScaleConstants));

	CComPtr<IDXGIFactory1> pDXGIFactory1;
	hr = pDXGIAdapter->GetParent(IID_PPV_ARGS(&pDXGIFactory1));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : GetParent(IDXGIFactory1) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	hr = pDXGIFactory1->QueryInterface(IID_PPV_ARGS(&m_pDXGIFactory2));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : QueryInterface(IDXGIFactory2) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	HRESULT hr3 = m_Font3D.InitDeviceObjects(m_pDevice, m_pDeviceContext);
	DLogIf(FAILED(hr3), L"m_Font3D.InitDeviceObjects() failed with error {}", HR2Str(hr3));
	if (SUCCEEDED(hr3)) {
		hr3 = m_StatsBackground.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_ClipGuardRect.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_ClipGuardQuad.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Rect3D.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Underlay.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Lines.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_SyncLine.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		DLogIf(FAILED(hr3), L"Geometric primitives InitDeviceObjects() failed with error {}", HR2Str(hr3));
	}
	ASSERT(S_OK == hr3);

	// ClipGuard: shaders compiled here, before any ring sizing, so the extra
	// post-scale step is counted from the first frame.
	{
		const HRESULT hrClipGuard = m_ClipGuard.InitDevice(m_pDevice, m_pDeviceContext, GetMLModuleDir());
		DLogIf(FAILED(hrClipGuard), L"ClipGuard: InitDevice failed with error {}", HR2Str(hrClipGuard));
		// 2.93.0: Depth, here too, so its step is counted from the first frame
		const HRESULT hrDepth = InitDepth();
		DLogIf(FAILED(hrDepth), L"Depth: init failed with error {}", HR2Str(hrDepth));
	}
	// 2.43.2: BT.709 -> BT.2020 for a projector kept in BT.2020. In linear light
	// (BT.1886, gamma 2.4 both ways, so greys are unchanged), BT.2087 matrix.
	{
		static const char kGamut2020[] =
			"Texture2D tex : register(t0);\n"
			"SamplerState samp : register(s0);\n"
			"struct PS_INPUT { float4 Pos : SV_POSITION; float2 Tex : TEXCOORD; };\n"
			"float4 main(PS_INPUT input) : SV_Target\n"
			"{\n"
			"	const float4 p = tex.Sample(samp, input.Tex);\n"
			"	const float3 l = pow(max(p.rgb, 0.0), 2.4);\n"
			"	const float3 o = float3(dot(l, float3(0.6274, 0.3293, 0.0433)),\n"
			"	                        dot(l, float3(0.0691, 0.9195, 0.0114)),\n"
			"	                        dot(l, float3(0.0164, 0.0880, 0.8956)));\n"
			"	return float4(pow(max(o, 0.0), 1.0 / 2.4), p.a);\n"
			"}\n";
		m_pPSGamut2020.Release();
		ID3DBlob* pBlob = nullptr;
		if (SUCCEEDED(CompileShader(std::string(kGamut2020), nullptr, "ps_4_0", &pBlob)) && pBlob) {
			m_pDevice->CreatePixelShader(pBlob->GetBufferPointer(), pBlob->GetBufferSize(), nullptr, &m_pPSGamut2020);
		}
		if (pBlob) pBlob->Release();
		DLogIf(!m_pPSGamut2020, L"Gamut BT.709 -> BT.2020 shader failed");
	}
	// 2.244.6: a tone-mapped picture (gamma 2.2) to the calibration LUT's gamma: the same light. Rounded with a fixed half-step
	// pattern, as the working textures have 10 bits; black and white stay exact.
	{
		static const char kLutGamma[] =
			"Texture2D tex : register(t0);\n"
			"SamplerState samp : register(s0);\n"
			"cbuffer C : register(b0) { float e; float q; float over; float pad; };\n"
			"struct PS_INPUT { float4 Pos : SV_POSITION; float2 Tex : TEXCOORD; };\n"
			"float4 main(PS_INPUT input) : SV_Target\n"
			"{\n"
			"	const float4 p = tex.Sample(samp, input.Tex);\n"
			"	const float n = frac(52.9829189 * frac(dot(floor(input.Pos.xy), float2(0.06711056, 0.00583715)))) - 0.5;\n"
			"	if (over > 0.5) return float4(pow(max(p.rgb, 0.0), e), p.a);\n"
			"	return float4(saturate(pow(saturate(p.rgb), e) + n * 0.98 * q), p.a);\n"
			"}\n";
		m_pPSLutGamma.Release(); m_pCBLutGamma.Release();
		ID3DBlob* pBlob = nullptr;
		if (SUCCEEDED(CompileShader(std::string(kLutGamma), nullptr, "ps_4_0", &pBlob)) && pBlob) {
			m_pDevice->CreatePixelShader(pBlob->GetBufferPointer(), pBlob->GetBufferSize(), nullptr, &m_pPSLutGamma);
		}
		if (pBlob) pBlob->Release();
		const D3D11_BUFFER_DESC bd = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		m_pDevice->CreateBuffer(&bd, nullptr, &m_pCBLutGamma);
		DLogIf(!m_pPSLutGamma, L"LUT gamma shader failed");
	}

	if (m_pFilter->m_inputMT.IsValid()) {
		if (!InitMediaType(&m_pFilter->m_inputMT)) {
			ReleaseDevice();
			return E_FAIL;
		}
	}

	if (m_hWnd) {
		hr = InitSwapChain(false);
		if (FAILED(hr)) {
			ReleaseDevice();
			return hr;
		}
	}

	SetCallbackDevice();
	UpdateSubPic();

	SetStereo3dTransform(m_iStereo3dTransform);

	HRESULT hr4 = m_TexDither.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, dither_size, dither_size, Tex2D_DynamicShaderWrite);
	if (S_OK == hr4) {
		hr4 = GetDataFromResource(data, size, IDF_DITHER_32X32_FLOAT16);
		if (S_OK == hr4) {
			D3D11_MAPPED_SUBRESOURCE mappedResource;
			hr4 = m_pDeviceContext->Map(m_TexDither.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
			if (S_OK == hr4) {
				uint16_t* src = (uint16_t*)data;
				BYTE* dst = (BYTE*)mappedResource.pData;
				for (UINT y = 0; y < dither_size; y++) {
					uint16_t* pUInt16 = reinterpret_cast<uint16_t*>(dst);
					for (UINT x = 0; x < dither_size; x++) {
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
					}
					src += dither_size;
					dst += mappedResource.RowPitch;
				}
				m_pDeviceContext->Unmap(m_TexDither.pTexture, 0);
			}
		}
		if (FAILED(hr4)) {
			m_TexDither.Release();
		}
	}

	m_pFilter->OnDisplayModeChange();
	UpdateStatsStatic();
	UpdateStatsByWindow();
	UpdateStatsByDisplay();

	InitMLResources();

	return hr;
}

HRESULT CDX11VideoProcessor::InitSwapChain(bool bWindowChanged)
{
	DLog(L"CDX11VideoProcessor::InitSwapChain() - {}", m_pFilter->m_bExclusiveScreen ? L"fullscreen" : L"window");
	m_pFilter->LogLine("renderer: InitSwapChain ENTER %s windowChanged=%d",
		m_pFilter->m_bExclusiveScreen ? "fullscreen" : "window", bWindowChanged ? 1 : 0);
	CheckPointer(m_pDXGIFactory2, E_FAIL);

	ReleaseSwapChain();

	auto bFullscreenChange = m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen;
	m_bExclusiveScreen = m_pFilter->m_bExclusiveScreen;

	if (bFullscreenChange || bWindowChanged) {
		HandleHDRToggle();
		UpdateBitmapShader();

		if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR10orHLG()) {
			m_bHdrAllowSwitchDisplay = false;
			InitMediaType(&m_pFilter->m_inputMT);
			m_bHdrAllowSwitchDisplay = true;

			if (m_pDXGISwapChain1) {
				DLog(L"CDX11VideoProcessor::InitSwapChain() - SwapChain was created during the call to InitMediaType(), exit");
				return S_OK;
			}
		}
	}

	const auto bHdrOutput = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && (SourceIsHDR() || m_bVPUseRTXVideoHDR);
	const auto b10BitOutput = bHdrOutput || Preferred10BitOutput();
	m_SwapChainFmt = b10BitOutput ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

	HRESULT hr = S_OK;
	DXGI_SWAP_CHAIN_DESC1 desc1 = {};

	if (m_bExclusiveScreen) {
		MONITORINFOEXW mi = { sizeof(mi) };
		GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &mi);
		const CRect rc(mi.rcMonitor);

		desc1.Width = rc.Width();
		desc1.Height = rc.Height();
		desc1.Format = m_SwapChainFmt;
		desc1.SampleDesc.Count = 1;
		desc1.SampleDesc.Quality = 0;
		desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		if ((m_iSwapEffect == SWAPEFFECT_Flip && IsWindows8OrGreater()) || bHdrOutput) {
			desc1.BufferCount = (bHdrOutput || (m_view.magic == 0x56574543 && m_view.rife >= 1) || RifeSetUp()) ? 6 : 2;   // 2.148.0: also when RIFE is set up, so turning it on mid-film has them   // 2.141.3: 6 with RIFE (two presents per frame; 3 in 2.141.2 still waited)
			desc1.Scaling = DXGI_SCALING_NONE;
			desc1.SwapEffect = IsWindows10OrGreater() ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		} else { // SWAPEFFECT_Discard or Windows 7
			desc1.BufferCount = 1;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		}
		desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

		DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc = {};
		fullscreenDesc.RefreshRate.Numerator = 0;
		fullscreenDesc.RefreshRate.Denominator = 1;
		fullscreenDesc.Windowed = FALSE;

		g_bCreateSwapChain = true;
		hr = m_pDXGIFactory2->CreateSwapChainForHwnd(m_pDevice, m_hWnd, &desc1, &fullscreenDesc, nullptr, &m_pDXGISwapChain1);
		g_bCreateSwapChain = false;
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::InitSwapChain() : CreateSwapChainForHwnd(fullscreen) failed with error {}", HR2Str(hr));

		m_lastFullscreenHMonitor = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY);
	}
	else {
		desc1.Width = std::max(8, m_windowRect.Width());
		desc1.Height = std::max(8, m_windowRect.Height());
		desc1.Format = m_SwapChainFmt;
		desc1.SampleDesc.Count = 1;
		desc1.SampleDesc.Quality = 0;
		desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		if ((m_iSwapEffect == SWAPEFFECT_Flip && IsWindows8OrGreater()) || bHdrOutput) {
			desc1.BufferCount = (bHdrOutput || (m_view.magic == 0x56574543 && m_view.rife >= 1) || RifeSetUp()) ? 6 : 2;   // 2.148.0: also when RIFE is set up, so turning it on mid-film has them   // 2.141.3: 6 with RIFE (two presents per frame; 3 in 2.141.2 still waited)
			desc1.Scaling = DXGI_SCALING_NONE;
			desc1.SwapEffect = IsWindows10OrGreater() ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		} else { // SWAPEFFECT_Discard or Windows 7
			desc1.BufferCount = 1;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		}
		desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

		DLogIf(m_windowRect.Width() < 8 || m_windowRect.Height() < 8,
			L"CDX11VideoProcessor::InitSwapChain() : Invalid window size {}x{}, use {}x{}",
			m_windowRect.Width(), m_windowRect.Height(), desc1.Width, desc1.Height);

		hr = m_pDXGIFactory2->CreateSwapChainForHwnd(m_pDevice, m_hWnd, &desc1, nullptr, nullptr, &m_pDXGISwapChain1);
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::InitSwapChain() : CreateSwapChainForHwnd() failed with error {}", HR2Str(hr));
		DLog(L"[VP-DBG] InitSwapChain created windowed chain {}x{} fmt {}",
			desc1.Width, desc1.Height, (int)desc1.Format);

		m_lastFullscreenHMonitor = nullptr;
	}

	if (m_pDXGISwapChain1) {
		m_UsedSwapEffect = desc1.SwapEffect;

		HRESULT hr2 = m_pDXGISwapChain1->GetContainingOutput(&m_pDXGIOutput);

		m_currentSwapChainColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		if (bHdrOutput) {
			hr2 = m_pDXGISwapChain1->QueryInterface(IID_PPV_ARGS(&m_pDXGISwapChain4));

			if (m_pDXGIOutput) {
				CComPtr<IDXGIOutput6> pDXGIOutput6;
				if (SUCCEEDED(m_pDXGIOutput->QueryInterface(IID_PPV_ARGS(&pDXGIOutput6)))) {
					DXGI_OUTPUT_DESC1 desc;
					if (SUCCEEDED(pDXGIOutput6->GetDesc1(&desc))) {
						m_MaxDisplayLuminance = static_cast<UINT>(desc.MaxLuminance);

						m_pFilter->UpdateDisplayInfo();
					}
				}
			}
		}
	}

	return hr;
}

BOOL CDX11VideoProcessor::VerifyMediaType(const CMediaType* pmt)
{
	const auto& FmtParams = GetFmtConvParams(pmt);
	if (FmtParams.VP11Format == DXGI_FORMAT_UNKNOWN && FmtParams.DX11Format == DXGI_FORMAT_UNKNOWN) {
		return FALSE;
	}

	const BITMAPINFOHEADER* pBIH = GetBIHfromVIHs(pmt);
	if (!pBIH) {
		return FALSE;
	}

	if (pBIH->biWidth <= 0 || !pBIH->biHeight) {
		return FALSE;
	}

	return TRUE;
}

bool CDX11VideoProcessor::HandleHDRToggle()
{
	CAutoLock cRendererLock(&m_HDRToggleLock);

	m_bHdrDisplaySwitching = true;
	bool bRet = false;
	bool bEnableHDR = false;

	if (!m_bHDRModeChangeOutside) {
		if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR()) {
			MONITORINFOEXW mi = { sizeof(mi) };
			GetMonitorInfoW(m_lastFullscreenHMonitor ? m_lastFullscreenHMonitor : MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
			DisplayConfig_t displayConfig = {};

			if (GetDisplayConfig(mi.szDevice, displayConfig)) {
				if (displayConfig.HDRSupported() && m_iHdrToggleDisplay) {
					bool bHDREnabled = false;
					std::wstring deviceName(mi.szDevice);
					if (auto it = m_hdrModeStartState.find(deviceName); it != m_hdrModeStartState.end()) {
						bHDREnabled = it->second;
					}

					const bool bNeedToggleOn = !displayConfig.HDREnabled() &&
											   (m_iHdrToggleDisplay == HDRTD_On || m_iHdrToggleDisplay == HDRTD_OnOff
											   || m_bExclusiveScreen || m_bFullScreen && (m_iHdrToggleDisplay == HDRTD_On_Fullscreen || m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen));
					const bool bNeedToggleOff = displayConfig.HDREnabled() &&
												!bHDREnabled && (!m_bExclusiveScreen || !m_bFullScreen) && m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen;
					DLog(L"HandleHDRToggle() : {}, {}", bNeedToggleOn, bNeedToggleOff);
					if (bNeedToggleOn) {
						bRet = ToggleHDR(displayConfig, true);
						DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR ON failed");

						if (bRet) {
							bEnableHDR = true;
							m_hdrModeSavedState.try_emplace(std::move(deviceName), false);
						}
					} else if (bNeedToggleOff) {
						bRet = ToggleHDR(displayConfig, false);
						DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR OFF failed");

						if (bRet) {
							m_hdrModeSavedState.try_emplace(std::move(deviceName), true);
						}
					}
				}
			}
		} else if (m_iHdrToggleDisplay) {
			MONITORINFOEXW mi = { sizeof(mi) };
			GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
			DisplayConfig_t displayConfig = {};

			if (GetDisplayConfig(mi.szDevice, displayConfig)) {
				// check if HDR was already enabled in Windows before starting
				bool bWindowsHDREnabled = false;
				std::wstring deviceName(mi.szDevice);
				if (auto it = m_hdrModeStartState.find(deviceName); it != m_hdrModeStartState.end()) {
					bWindowsHDREnabled = it->second;
				}

				if (displayConfig.HDRSupported() && displayConfig.HDREnabled() &&
						(!bWindowsHDREnabled || m_iHdrToggleDisplay == HDRTD_OnOff || (m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen && m_bExclusiveScreen))) {
					bRet = ToggleHDR(displayConfig, false);
					DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR OFF failed");

					if (bRet) {
						m_hdrModeSavedState.try_emplace(std::move(deviceName), true);
					}
				}
			}
		}
	}

	if (bRet) {
		Sleep(100);
		FillDisplayParams();

		for (int i = 0; i < 5 && bEnableHDR && !m_bHdrDisplayModeEnabled; i++) {
			Sleep(100);
			FillDisplayParams();
		}
	}

	m_bHdrDisplaySwitching = false;

	return bRet;
}

bool CDX11VideoProcessor::ToggleHDR(const DisplayConfig_t& displayConfig, const bool bEnableAdvancedColor)
{
	DLog(L"ToggleHDR() : {} for '{}'", bEnableAdvancedColor, displayConfig.displayName);

	auto GetCurrentDisplayMode = [](LPCWSTR lpszDeviceName) -> std::optional<DEVMODEW> {
		DEVMODEW devmode = {};
		devmode.dmSize = sizeof(DEVMODEW);
		auto ret = EnumDisplaySettingsW(lpszDeviceName, ENUM_CURRENT_SETTINGS, &devmode);
		if (ret) {
			return devmode;
		}

		return {};
	};

	auto beforeModeOpt = GetCurrentDisplayMode(displayConfig.displayName);

	LONG ret = 1;

	if (IsWindows11_24H2OrGreater()) {
		DISPLAYCONFIG_SET_HDR_STATE setHdrState = {};
		setHdrState.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(DISPLAYCONFIG_DEVICE_INFO_SET_HDR_STATE);
		setHdrState.header.size = sizeof(setHdrState);
		setHdrState.header.adapterId = displayConfig.modeTarget.adapterId;
		setHdrState.header.id = displayConfig.modeTarget.id;
		setHdrState.enableHdr = bEnableAdvancedColor ? 1 : 0;

		ret = DisplayConfigSetDeviceInfo(&setHdrState.header);
		DLogIf(ERROR_SUCCESS != ret, L"ToggleHDR() : DisplayConfigSetDeviceInfo(DISPLAYCONFIG_SET_HDR_STATE) with '{}' failed with error {}", bEnableAdvancedColor, HR2Str(HRESULT_FROM_WIN32(ret)));
	} else {
		DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE setColorState = {};
		setColorState.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
		setColorState.header.size = sizeof(setColorState);
		setColorState.header.adapterId = displayConfig.modeTarget.adapterId;
		setColorState.header.id = displayConfig.modeTarget.id;
		setColorState.enableAdvancedColor = bEnableAdvancedColor ? 1 : 0;

		ret = DisplayConfigSetDeviceInfo(&setColorState.header);
		DLogIf(ERROR_SUCCESS != ret, L"ToggleHDR() : DisplayConfigSetDeviceInfo(DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE) with '{}' failed with error {}", bEnableAdvancedColor, HR2Str(HRESULT_FROM_WIN32(ret)));
	}

	if (ret == ERROR_SUCCESS) {
		m_bDisplayModeChangeAfterHDRToggle = true;

		if (beforeModeOpt.has_value()) {
			auto afterModeOpt = GetCurrentDisplayMode(displayConfig.displayName);
			if (afterModeOpt.has_value()) {
				auto& beforeMode = *beforeModeOpt;
				auto& afterMode = *afterModeOpt;
				if (beforeMode.dmPelsWidth != afterMode.dmPelsWidth || beforeMode.dmPelsHeight != afterMode.dmPelsHeight
						|| beforeMode.dmBitsPerPel != afterMode.dmBitsPerPel || beforeMode.dmDisplayFrequency != afterMode.dmDisplayFrequency) {
					DLog(L"ToggleHDR() : Display mode changed from {}x{}@{} to {}x{}@{}, restoring",
						 beforeMode.dmPelsWidth, beforeMode.dmPelsHeight, beforeMode.dmDisplayFrequency,
						 afterMode.dmPelsWidth, afterMode.dmPelsHeight, afterMode.dmDisplayFrequency);

					auto ret = ChangeDisplaySettingsExW(displayConfig.displayName, &beforeMode, nullptr, CDS_FULLSCREEN, nullptr);
					DLogIf(DISP_CHANGE_SUCCESSFUL != ret, L"ToggleHDR() : ChangeDisplaySettingsExW() failed with error {}", HR2Str(HRESULT_FROM_WIN32(ret)));

					m_bDisplayModeChangeAfterHDRToggle = true;
				}
			}
		}
	}

	return ret == ERROR_SUCCESS;
}

void CDX11VideoProcessor::ApplyInputColorSpaceOverride()
{
	// Always-on trace (ml_debug.csv, opened at construction in release) so the
	// HTPC decklink run shows exactly which ICS value was applied per media
	// type / settings push.
	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"ICS override=%d (mt w=%u h=%u fmt=%d)\n",
			m_InputColorSpaceOverride, (unsigned)m_srcRectWidth, (unsigned)m_srcRectHeight, (int)m_srcParams.cformat);
		fflush(m_pMLDebugFile);
	}

	if (m_InputColorSpaceOverride == ICS_Auto) {
		return;
	}

	// Override BOTH formats: m_srcExFmt drives the D3D11 VP / shader
	// conversion matrices, m_decExFmt drives SourceIsHDR10orHLG() (and the
	// PQ/HLG tone-map + swapchain decisions keyed off it). NominalRange is
	// left to auto-detection (16-235 fallback in SpecifyExtendedFormat) â€”
	// only the matrix / primaries / transfer are forced to the signal.
	DXVA2_ExtendedFormat& x = m_srcExFmt;
	switch (m_InputColorSpaceOverride) {
	case ICS_BT601:      x.VideoTransferMatrix = DXVA2_VideoTransferMatrix_BT601; break;
	case ICS_BT709:      x.VideoTransferMatrix = DXVA2_VideoTransferMatrix_BT709; break;
	case ICS_BT2020_SDR:
	case ICS_BT2020_PQ:
	case ICS_BT2020_HLG: x.VideoTransferMatrix = MFVideoTransferMatrix_BT2020_10; break;
	default:             break;
	}
	switch (m_InputColorSpaceOverride) {
	case ICS_BT2020_SDR: x.VideoPrimaries = MFVideoPrimaries_BT2020;
	                     x.VideoTransferFunction = DXVA2_VideoTransFunc_709; break;
	case ICS_BT2020_PQ:  x.VideoPrimaries = MFVideoPrimaries_BT2020;
	                     x.VideoTransferFunction = MFVideoTransFunc_2084; break;
	case ICS_BT2020_HLG: x.VideoPrimaries = MFVideoPrimaries_BT2020;
	                     x.VideoTransferFunction = MFVideoTransFunc_HLG; break;
	case ICS_BT601:
	case ICS_BT709:      x.VideoPrimaries = DXVA2_VideoPrimaries_BT709;
	                     x.VideoTransferFunction = DXVA2_VideoTransFunc_709; break;
	default:             break;
	}
	m_decExFmt.VideoTransferMatrix   = x.VideoTransferMatrix;
	m_decExFmt.VideoPrimaries        = x.VideoPrimaries;
	m_decExFmt.VideoTransferFunction = x.VideoTransferFunction;
}

BOOL CDX11VideoProcessor::InitMediaType(const CMediaType* pmt)
{
	if (m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"InitMediaType enter (override=%d pmtFmt=%d cformat=%d)\n",
			m_InputColorSpaceOverride,
			(pmt && pmt->formattype == FORMAT_VideoInfo2) ? 2 : (pmt && pmt->formattype == FORMAT_VideoInfo) ? 1 : 0,
			(pmt ? (int)GetFmtConvParams(pmt).cformat : -1));
		// Session geometry probe (diagnostic): mt dims, rcSource, aspect, DV flag.
		// Correlates the seg-mask UV remap against per-title presentation geometry
		// (e.g. Dolby Vision profile 5 crop windows).
		++m_mlSessionId;
		int mtw = 0, mth = 0;
		RECT src = {};
		if (pmt && pmt->formattype == FORMAT_VideoInfo2) {
			const VIDEOINFOHEADER2* v = (const VIDEOINFOHEADER2*)pmt->pbFormat;
			mtw = (int)v->bmiHeader.biWidth; mth = (int)v->bmiHeader.biHeight;
			if (mth < 0) mth = -mth;
			src = v->rcSource;
		} else if (pmt && pmt->formattype == FORMAT_VideoInfo) {
			const VIDEOINFOHEADER* v = (const VIDEOINFOHEADER*)pmt->pbFormat;
			mtw = (int)v->bmiHeader.biWidth; mth = (int)v->bmiHeader.biHeight;
			if (mth < 0) mth = -mth;
			src = v->rcSource;
		}
		fwprintf(m_pMLDebugFile,
			L"SESSION#%u doVi=%d mt=%dx%d srcRect=(%d,%d,%d,%d) aspect=%d:%d convert=%ux%u\n",
			(unsigned)m_mlSessionId, (int)m_Dovi.bValid,
			mtw, mth, (int)src.left, (int)src.top, (int)src.right, (int)src.bottom,
			(int)m_srcAspectRatioX, (int)m_srcAspectRatioY,
			(unsigned)m_TexConvertOutput.desc.Width, (unsigned)m_TexConvertOutput.desc.Height);
		fflush(m_pMLDebugFile);
	}
	DLog(L"CDX11VideoProcessor::InitMediaType()");

	// High-level: signal/format change arriving at the renderer. Paired with the
	// DONE line at the end of this function, so a renegotiation is bracketed and
	// a fault inside it is attributable. (The ml_debug.csv frame log is untouched
	// â€” that one is for image-quality work.)
	m_pFilter->LogLine("renderer: InitMediaType ENTER (media type change; dims reported on the DONE line)");

	if (!VerifyMediaType(pmt)) {
		m_pFilter->LogLine("renderer: InitMediaType REJECTED by VerifyMediaType");
		return FALSE;
	}

	ReleaseVP();

	auto FmtParams = GetFmtConvParams(pmt);

	const BITMAPINFOHEADER* pBIH = nullptr;
	m_decExFmt.value = 0;

	if (pmt->formattype == FORMAT_VideoInfo2) {
		const VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)pmt->pbFormat;
		pBIH = &vih2->bmiHeader;
		m_srcRect = vih2->rcSource;
		m_srcAspectRatioX = vih2->dwPictAspectRatioX;
		m_srcAspectRatioY = vih2->dwPictAspectRatioY;
		if (FmtParams.CSType == CS_YUV && (vih2->dwControlFlags & (AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT))) {
			m_decExFmt.value = vih2->dwControlFlags;
			m_decExFmt.SampleFormat = AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT; // ignore other flags
			if (m_pMLDebugFile) { // TEMP-DEBUG: does the media type carry HDR transfer?
				fwprintf(m_pMLDebugFile, L"MT_XFMT transfer=%lu matrix=%lu prim=%lu flags=0x%08lx\n",
					(unsigned long)m_decExFmt.VideoTransferFunction,
					(unsigned long)m_decExFmt.VideoTransferMatrix,
					(unsigned long)m_decExFmt.VideoPrimaries,
					(unsigned long)vih2->dwControlFlags);
				fflush(m_pMLDebugFile);
			}
		}
		m_bInterlaced = (vih2->dwInterlaceFlags & AMINTERLACE_IsInterlaced);
		m_rtAvgTimePerFrame = vih2->AvgTimePerFrame;
	}
	else if (pmt->formattype == FORMAT_VideoInfo) {
		const VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)pmt->pbFormat;
		pBIH = &vih->bmiHeader;
		m_srcRect = vih->rcSource;
		m_srcAspectRatioX = 0;
		m_srcAspectRatioY = 0;
		m_bInterlaced = 0;
		m_rtAvgTimePerFrame = vih->AvgTimePerFrame;
	}
	else {
		return FALSE;
	}

	m_pFilter->m_FrameStats.SetStartFrameDuration(m_rtAvgTimePerFrame);
	m_pFilter->m_bValidBuffer = false;

	UINT biWidth  = pBIH->biWidth;
	UINT biHeight = labs(pBIH->biHeight);

	m_srcLines = biHeight * FmtParams.PitchCoeff / 2;
	m_srcPitch = biWidth * FmtParams.Packsize;
	switch (FmtParams.cformat) {
	case CF_Y8:
	case CF_NV12:
	case CF_RGB24:
	case CF_BGR48:
		m_srcPitch = ALIGN(m_srcPitch, 4);
		break;
	case CF_V210:
		m_srcPitch = ALIGN((biWidth + 5) / 6 * 16, 128);
	}
	if (pBIH->biCompression == BI_RGB && pBIH->biHeight > 0) {
		m_srcPitch = -m_srcPitch;
	}

	UINT origW = biWidth;
	UINT origH = biHeight;
	if (pmt->FormatLength() == VR_EXRADATA_POS + sizeof(VR_Extradata)) {
		const VR_Extradata* vrextra = reinterpret_cast<VR_Extradata*>(pmt->pbFormat + VR_EXRADATA_POS);
		if (vrextra->QueryWidth == pBIH->biWidth && vrextra->QueryHeight == pBIH->biHeight && vrextra->Compression == pBIH->biCompression) {
			origW  = vrextra->FrameWidth;
			origH = abs(vrextra->FrameHeight);
		}
	}

	if (m_srcRect.IsRectNull()) {
		m_srcRect.SetRect(0, 0, origW, origH);
	}
	m_srcRectWidth  = m_srcRect.Width();
	m_srcRectHeight = m_srcRect.Height();

	m_srcExFmt = SpecifyExtendedFormat(m_decExFmt, FmtParams, m_srcRectWidth, m_srcRectHeight);
	ApplyInputColorSpaceOverride(); // forced ICS_* for live HDMI capture (no-op when Auto)
	// 2.58.0: an HDR10 file (P010) labelled full range: checked against the picture
	// (see RangeProbe); once found to be limited, it is converted as limited.
	if (m_rangeCheck == 2) {
		m_srcExFmt.NominalRange = DXVA2_NominalRange_16_235;
	} else if (m_rangeCheck == 0 && m_srcExFmt.NominalRange == DXVA2_NominalRange_0_255
			&& m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 && !m_Dovi.bValid
			&& FmtParams.CSType == CS_YUV && (FmtParams.cformat == CF_P010 || FmtParams.cformat == CF_P016)) {
		m_rangeCheck = 1;
		m_rangeBright = m_rangeContent = 0;
		m_rangePending = false;
	}

	bool disableD3D11VP = false;
	switch (FmtParams.cformat) {
	case CF_NV12: disableD3D11VP = !m_VPFormats.bNV12; break;
	case CF_P010:
	case CF_P016: disableD3D11VP = !m_VPFormats.bP01x;  break;
	case CF_YUY2: disableD3D11VP = !m_VPFormats.bYUY2;  break;
	default:      disableD3D11VP = !m_VPFormats.bOther; break;
	}
	if (m_srcExFmt.VideoTransferMatrix == VIDEOTRANSFERMATRIX_YCgCo || m_Dovi.bValid) {
		disableD3D11VP = true;
	}
	if (FmtParams.CSType == CS_RGB && m_VendorId == PCIV_NVIDIA) {
		// D3D11 VP does not work correctly if RGB32 with odd frame width (source or target) on Nvidia adapters
		disableD3D11VP = true;
	}
	if (disableD3D11VP) {
		FmtParams.VP11Format = DXGI_FORMAT_UNKNOWN;
	}

	const auto frm_gcd = std::gcd(m_srcRectWidth, m_srcRectHeight);
	const auto srcFrameARX = m_srcRectWidth / frm_gcd;
	const auto srcFrameARY = m_srcRectHeight / frm_gcd;

	if (!m_srcAspectRatioX || !m_srcAspectRatioY) {
		m_srcAspectRatioX = srcFrameARX;
		m_srcAspectRatioY = srcFrameARY;
		m_srcAnamorphic = false;
	}
	else {
		const auto ar_gcd = std::gcd(m_srcAspectRatioX, m_srcAspectRatioY);
		m_srcAspectRatioX /= ar_gcd;
		m_srcAspectRatioY /= ar_gcd;
		// 2.59.0: a label within 1% of the frame's own shape is a rounded one (3840 x 2080
		// labelled 1.85:1 drew it at 3840 x 2076, resampling every frame for 4 rows):
		// the pixels are square, so the picture is shown 1:1. Real anamorphic is far off.
		{
			const double lab = (double)m_srcAspectRatioX / (double)m_srcAspectRatioY;
			const double frm = (double)m_srcRectWidth / (double)m_srcRectHeight;
			if (frm > 0.0 && fabs(lab / frm - 1.0) < 0.01) {
				m_srcAspectRatioX = srcFrameARX;
				m_srcAspectRatioY = srcFrameARY;
			}
		}
		m_srcAnamorphic = (srcFrameARX != m_srcAspectRatioX || srcFrameARY != m_srcAspectRatioY);
	}

	UpdateUpscalingShaders();
	UpdateDownscalingShaders();

	m_pPSCorrection.Release();
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();
	m_PSConvColorData.bEnable = false;

	m_pPSHDR10ToneMapping.Release();
	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();

	UpdateTexParams(FmtParams.CDepth);

	if (m_bHdrAllowSwitchDisplay && m_srcVideoTransferFunction != m_srcExFmt.VideoTransferFunction) {
		auto ret = HandleHDRToggle();
		if (!ret && ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && m_bHdrPassthroughSupport && SourceIsHDR10orHLG() && !m_pDXGISwapChain4)) {
			ret = true;
		}
		if (ret) {
			ReleaseSwapChain();
			Init(m_hWnd, false);
		}
	}

	if (Preferred10BitOutput() && m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
		ReleaseSwapChain();
		Init(m_hWnd, false);
	}

	m_srcVideoTransferFunction = m_srcExFmt.VideoTransferFunction;

	HRESULT hr = E_NOT_VALID_STATE;

	// D3D11 Video Processor
	if (FmtParams.VP11Format != DXGI_FORMAT_UNKNOWN) {
		hr = InitializeD3D11VP(FmtParams, origW, origH, pmt);
		if (SUCCEEDED(hr)) {
			UpdateCorrectionShader();
		}
		else {
			ReleaseVP();
		}
	}

	// Tex Video Processor
	if (FAILED(hr) && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN) {
		m_bVPUseRTXVideoHDR = false;
		hr = InitializeTexVP(FmtParams, origW, origH);
		if (SUCCEEDED(hr)) {
			// The VP branch above creates the correction shader on VP success;
			// the Tex VP branch needs the same call or the tone-map stack never
			// exists on formats without a hardware-VP input (P210).
			UpdateCorrectionShader();
			SetShaderConvertColorParams();
			SetShaderLuminanceParams();
		}
	}

	if (SUCCEEDED(hr)) {
		UpdateBitmapShader();
		UpdateTexures();
		UpdatePostScaleTexures();
		UpdateStatsStatic();

		m_pFilter->m_inputMT = *pmt;
		UpdateMLActive();

		// High-level: the renderer's own account of the signal it just accepted.
		// This is the line that says WHICH format it rebuilt for, and it is what
		// makes a media-type change visible on the host's timeline rather than
		// inferred from the absence of frames.
		m_pFilter->LogLine("renderer: InitMediaType DONE %ux%u tf=%u prim=%u mtx=%u decFmt=0x%08X interlaced=%d rtAvg=%lld",
			(unsigned)m_srcWidth, (unsigned)m_srcHeight,
			(unsigned)m_srcVideoTransferFunction,
			(unsigned)m_decExFmt.VideoPrimaries, (unsigned)m_decExFmt.VideoTransferMatrix,
			(unsigned)m_decExFmt.value, m_bInterlaced ? 1 : 0, (long long)m_rtAvgTimePerFrame);

		return TRUE;
	}

	return FALSE;
}

HRESULT CDX11VideoProcessor::InitializeD3D11VP(const FmtConvParams_t& params, const UINT width, const UINT height, const CMediaType* pmt)
{
	if (!m_D3D11VP.IsVideoDeviceOk()) {
		return E_ABORT;
	}

	const auto& dxgiFormat = params.VP11Format;

	DLog(L"CDX11VideoProcessor::InitializeD3D11VP() started with input surface: {}, {} x {}", DXGIFormatToString(dxgiFormat), width, height);

	m_TexSrcVideo.Release();

	const bool bHdrPassthrough = m_bHdrDisplayModeEnabled && (SourceIsHDR10orHLG() || (m_bVPUseRTXVideoHDR && params.CDepth == 8));
	m_D3D11OutputFmt = m_InternalTexFmt;
	const int deinterlacing = m_bInterlaced ? m_iVPDeinterlacing : DEINT_Disable;
	HRESULT hr = m_D3D11VP.InitVideoProcessor(dxgiFormat, width, height, m_srcExFmt, deinterlacing, bHdrPassthrough, m_D3D11OutputFmt);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : InitVideoProcessor() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = m_D3D11VP.InitInputTextures(m_pDevice);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : InitInputTextures() failed with error {}", HR2Str(hr));
		return hr;
	}

	auto rtxHDR = m_bVPRTXVideoHDR && m_bHdrPassthroughSupport && m_bHdrPassthrough && m_iTexFormat != TEXFMT_8INT && !SourceIsHDR();
	m_bVPUseRTXVideoHDR = (m_D3D11VP.SetRTXVideoHDR(rtxHDR) == S_OK);

	auto superRes = (m_bVPScaling && (m_InternalTexFmt == DXGI_FORMAT_B8G8R8A8_UNORM || m_bVPUseRTXVideoHDR) && (params.CDepth == 8 || !m_bACMEnabled)) ? m_iVPSuperRes : SUPERRES_Disable;
	m_bVPUseSuperRes = (m_D3D11VP.SetSuperRes(superRes) == S_OK);

	if ((m_bVPUseRTXVideoHDR && !m_pDXGISwapChain4)
			|| (!m_bVPUseRTXVideoHDR && m_pDXGISwapChain4 && !SourceIsHDR())) {
		InitSwapChain(false);
		InitMediaType(pmt);
		return S_OK;
	}

	hr = m_TexSrcVideo.Create(m_pDevice, dxgiFormat, width, height, Tex2D_DynamicShaderWriteNoSRV);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : m_TexSrcVideo.Create() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_srcWidth       = width;
	m_srcHeight      = height;
	m_srcParams      = params;
	m_srcDXGIFormat  = dxgiFormat;
	m_pCopyPlaneFn   = GetCopyPlaneFunction(params, VP_D3D11);

	DLog(L"CDX11VideoProcessor::InitializeD3D11VP() completed successfully");

	return S_OK;
}

HRESULT CDX11VideoProcessor::InitializeTexVP(const FmtConvParams_t& params, const UINT width, const UINT height)
{
	const auto& srcDXGIFormat = params.DX11Format;

	DLog(L"CDX11VideoProcessor::InitializeTexVP() started with input surface: {}, {} x {}", DXGIFormatToString(srcDXGIFormat), width, height);

	HRESULT hr = m_TexSrcVideo.CreateEx(m_pDevice, srcDXGIFormat, params.pDX11Planes, width, height, Tex2D_DynamicShaderWrite);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeTexVP() : m_TexSrcVideo.CreateEx() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_srcWidth       = width;
	m_srcHeight      = height;
	m_srcParams      = params;
	m_srcDXGIFormat  = srcDXGIFormat;
	m_pCopyPlaneFn   = GetCopyPlaneFunction(params, VP_D3D11_SHADER);

	// set default ProcAmp ranges
	SetDefaultDXVA2ProcAmpRanges(m_DXVA2ProcAmpRanges);

	hr = UpdateConvertColorShader();

	SAFE_RELEASE(m_PSConvColorData.pVertexBuffer);
	EXECUTE_ASSERT(S_OK == CreateVertexBuffer(m_pDevice, &m_PSConvColorData.pVertexBuffer, m_srcWidth, m_srcHeight, m_srcRect, 0, false));

	DLog(L"CDX11VideoProcessor::InitializeTexVP() completed successfully");

	return S_OK;
}

void CDX11VideoProcessor::UpdatFrameProperties()
{
	m_srcPitch = m_srcWidth * m_srcParams.Packsize;
	m_srcLines = m_srcHeight * m_srcParams.PitchCoeff / 2;
}

BOOL CDX11VideoProcessor::GetAlignmentSize(const CMediaType& mt, SIZE& Size)
{
	if (VerifyMediaType(&mt)) {
		const auto& FmtParams = GetFmtConvParams(&mt);

		if (FmtParams.cformat == CF_RGB24) {
			Size.cx = ALIGN(Size.cx, 4);
		}
		else if (FmtParams.cformat == CF_RGB48 || FmtParams.cformat == CF_BGR48) {
			Size.cx = ALIGN(Size.cx, 2);
		}
		else if (FmtParams.cformat == CF_BGRA64 || FmtParams.cformat == CF_B64A) {
			// nothing
		}
		else {
			auto pBIH = GetBIHfromVIHs(&mt);
			if (!pBIH) {
				return FALSE;
			}

			auto biWidth = pBIH->biWidth;
			auto biHeight = labs(pBIH->biHeight);

			if (!m_Alignment.cx || m_Alignment.cformat != FmtParams.cformat
					|| m_Alignment.texture.desc.Width != biWidth || m_Alignment.texture.desc.Height != biHeight) {
				m_Alignment.texture.Release();
				m_Alignment.cformat = {};
				m_Alignment.cx = {};
			}

			if (!m_Alignment.texture.pTexture) {
				auto VP11Format = FmtParams.VP11Format;
				if (VP11Format != DXGI_FORMAT_UNKNOWN) {
					bool disableD3D11VP = false;
					switch (FmtParams.cformat) {
						case CF_NV12: disableD3D11VP = !m_VPFormats.bNV12;  break;
						case CF_P010:
						case CF_P016: disableD3D11VP = !m_VPFormats.bP01x;  break;
						case CF_YUY2: disableD3D11VP = !m_VPFormats.bYUY2;  break;
						default:      disableD3D11VP = !m_VPFormats.bOther; break;
					}
					if (disableD3D11VP) {
						VP11Format = DXGI_FORMAT_UNKNOWN;
					}
				}

				HRESULT hr = E_FAIL;
				if (VP11Format != DXGI_FORMAT_UNKNOWN) {
					hr = m_Alignment.texture.Create(m_pDevice, VP11Format, biWidth, biHeight, Tex2D_DynamicShaderWriteNoSRV);
				}
				if (FAILED(hr) && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN) {
					hr = m_Alignment.texture.CreateEx(m_pDevice, FmtParams.DX11Format, FmtParams.pDX11Planes, biWidth, biHeight, Tex2D_DynamicShaderWrite);
				}
				if (FAILED(hr)) {
					return FALSE;
				}

				UINT RowPitch = 0;
				D3D11_MAPPED_SUBRESOURCE mappedResource = {};
				if (SUCCEEDED(m_pDeviceContext->Map(m_Alignment.texture.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource))) {
					RowPitch = mappedResource.RowPitch;
					m_pDeviceContext->Unmap(m_Alignment.texture.pTexture, 0);
				}

				if (!RowPitch) {
					return FALSE;
				}

				m_Alignment.cformat = FmtParams.cformat;
				m_Alignment.cx = RowPitch / FmtParams.Packsize;
			}

			Size.cx = m_Alignment.cx;
		}

		if (FmtParams.cformat == CF_RGB24 || FmtParams.cformat == CF_XRGB32 || FmtParams.cformat == CF_ARGB32) {
			Size.cy = -abs(Size.cy); // only for biCompression == BI_RGB
		} else {
			Size.cy = abs(Size.cy);
		}

		return TRUE;

	}

	return FALSE;
}

HRESULT CDX11VideoProcessor::ProcessSample(IMediaSample* pSample)
{
	// â”€ Per-frame trace, always on. The faults land inside the render path with
	// no engine-side marker, so every frame is bracketed here and along the way â€”
	// a crash then shows exactly which sub-step died, on which frame.
	static unsigned long long s_traceFrames = 0;
	const unsigned long long seq = ++s_traceFrames;

	REFERENCE_TIME rtStart, rtEnd;
	if (FAILED(pSample->GetTime(&rtStart, &rtEnd))) {
		rtStart = m_pFilter->m_FrameStats.GeTimestamp();
	}
	const REFERENCE_TIME rtFrameDur = m_pFilter->m_FrameStats.GetAverageFrameDuration();
	rtEnd = rtStart + rtFrameDur;

	// These four [RT] lines are the whole frame path in the trace and they are the
	// bulk of its size: 4 lines x 24 fps = 96 lines a second. They exist for the
	// hang/AV hunts, so they follow the debug flag (VLog) instead of running always:
	// off = a user can send a readable trace; on = the frame-by-frame account is
	// still there, timestamped on the same clock as ml_debug.csv.
	VLog(L"[RT] ProcessSample #{} ENTER (rtStart={})", seq, (long long)rtStart);

	if (m_bMLDebug && m_pMLDebugFile) {
		fwprintf(m_pMLDebugFile, L"PS,%lld,%d\n", (long long)rtStart, (m_bMLActive ? 1 : 0));
		fflush(m_pMLDebugFile);
	}

	m_rtStart = rtStart;
	if (m_bSampleAgain) m_bSampleAgain = false;   // 2.0.2: the held sample again (settings while paused): the same frame
	else ++m_cgSampleNo;   // 2.261.0: a new frame (the look-ahead tells it from the same frame drawn again)
	m_rtClipGuardShownDelay = 0;   // set again by the look-ahead in Render when it holds a frame back
	m_holdMs = 0;   // 2.167.0
	CRefTime rtClock(rtStart);

	VLog(L"[RT] ProcessSample #{} CopySample ENTER (rtStart={})", seq, (long long)rtStart);
	HRESULT hr = CopySample(pSample);
	if (FAILED(hr)) {
		DLog(L"[RT] ProcessSample #{} CopySample FAILED hr=0x{:08X}", seq, (unsigned)hr);
		m_RenderStats.failed++;
		return hr;
	}
	VLog(L"[RT] ProcessSample #{} CopySample done â€” Render ENTER", seq);

	// The experimental tone mapper is driven by the same per-frame statistics, so it
	// keeps them fresh on its own â€” see the extraction gate in Process().
	if (MLStatsNeeded()) {
		m_bMLFeaturesStale = true; // re-analyze on the next render
	}

	// always Render(1) a frame after CopySample()
	hr = Render(1, rtStart);
	VLog(L"[RT] ProcessSample #{} Render returned hr=0x{:08X} â€” draw stats", seq, (unsigned)hr);

	// [VP-DBG] present-path census: proves the full chain ran â€” sample copied,
	// shader pass executed, rect geometry at draw time. First 3, then every 300th.
	if (seq <= 3 || seq % 300 == 0) {
		UINT chainW = 0, chainH = 0;
		DXGI_SWAP_CHAIN_DESC sd{};
		if (m_pDXGISwapChain1 && SUCCEEDED(m_pDXGISwapChain1->GetDesc(&sd))) {
			chainW = sd.BufferDesc.Width;
			chainH = sd.BufferDesc.Height;
		}
		const bool bVidCoversWnd = m_videoRect.PtInRect(CPoint(m_windowRect.Width() / 2, m_windowRect.Height() / 2));
		DLog(L"[VP-DBG] ProcessSample #{} Render hr=0x{:08X} | wnd {}x{} vidCoversWnd={} chain {}x{} | vidRect ({},{})-({},{}) renderRect {}x{}",
			seq, (unsigned)hr, m_windowRect.Width(), m_windowRect.Height(),
			(int)bVidCoversWnd, chainW, chainH,
			m_videoRect.left, m_videoRect.top, m_videoRect.right, m_videoRect.bottom,
			m_renderRect.Width(), m_renderRect.Height());
	}
	m_pFilter->m_DrawStats.Add(GetPreciseTick());
	if (m_pFilter->m_filterState == State_Running) {
		m_pFilter->StreamTime(rtClock);
	}

	// HTPC present-latency gauge: (wall clock since first present) - (stream
	// time since first present). Valid while decklink stream time advances 1:1
	// with real capture time.
	{
		const long long wall100 = (long long)((uint64_t)GetPreciseTick() * 10000000ULL / GetPreciseTicksPerSecondI());
		if (m_rtFirstPresent < 0) {
			m_rtFirstPresent = rtStart;
			m_wallFirstPresent100ns = wall100;
			m_presentLatencyMs = 0.0;
		} else {
			const long long lag100 = (wall100 - m_wallFirstPresent100ns) - (rtStart - m_rtFirstPresent);
			m_presentLatencyMs = lag100 > 0 ? (double)lag100 / 10000.0 : 0.0;
		}
	}

	m_RenderStats.syncoffset = rtClock - rtStart;

	int so = (int)std::clamp(m_RenderStats.syncoffset, -UNITS, UNITS);
#if SYNC_OFFSET_EX
	m_SyncDevs.Add(so - m_Syncs.Last());
#endif
	m_Syncs.Add(so);

	if (m_bDoubleFrames) {
		if (rtEnd < rtClock) {
			m_RenderStats.dropped2++;
			return S_FALSE; // skip frame
		}

		rtStart += rtFrameDur / 2;

		hr = Render(2, rtStart);
		m_pFilter->m_DrawStats.Add(GetPreciseTick());
		if (m_pFilter->m_filterState == State_Running) {
			m_pFilter->StreamTime(rtClock);
		}

		m_RenderStats.syncoffset = rtClock - rtStart;

		so = (int)std::clamp(m_RenderStats.syncoffset, -UNITS, UNITS);
#if SYNC_OFFSET_EX
		m_SyncDevs.Add(so - m_Syncs.Last());
#endif
		m_Syncs.Add(so);
	}

	return hr;
}

// 2.58.0: is an HDR10 file labelled full range really full range? Once a second (every
// 5 s after deciding) a frame is copied to a small CPU-readable texture and read a second
// later (so nothing waits on the GPU). Limited range keeps its codes in 64-940 (10-bit);
// a real full-range picture has many below 40 (its black, and its bars, are 0) or above
// 980. Small overshoots of a limited picture (grain, filtering) don't count: it takes
// 0.2% of the pixels. "Limited" needs 10 checks with picture in them, 3 of them bright,
// and nothing outside; it is undone (once) if a real full-range picture turns up later.
void CDX11VideoProcessor::RangeProbe(ID3D11Texture2D* pTex, UINT sub)
{
	if (!pTex) return;
	const DWORD now = GetTickCount();
	const DWORD every = (m_rangeCheck == 2) ? 5000 : 1000;
	if (m_rangePending) {
		if (now - m_rangeTick < 1000 || !m_pRangeStaging) return;
		D3D11_MAPPED_SUBRESOURCE mr = {};
		const HRESULT hrMap = m_pDeviceContext->Map(m_pRangeStaging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mr);
		if (hrMap == DXGI_ERROR_WAS_STILL_DRAWING) return;
		m_rangePending = false;
		if (FAILED(hrMap)) return;
		D3D11_TEXTURE2D_DESC sd = {};
		m_pRangeStaging->GetDesc(&sd);
		UINT total = 0, out = 0, bright = 0, content = 0;
		// The picture only: a decoder's texture can be taller than the picture (padding rows).
		const UINT ph = std::min<UINT>(sd.Height, m_srcHeight), pw = std::min<UINT>(sd.Width, m_srcWidth);
		// 2.59.0: and not its black bars. A limited-range encode can still have its bars at
		// code 0, which alone looked like full range: rows and columns with nothing above
		// a dark level in them are bars (or an all-black frame) and are left out.
		const UINT nr = ph > 4 ? (ph - 4 + 7) / 8 : 0, nc = pw > 4 ? (pw - 4 + 7) / 8 : 0;
		std::vector<uint16_t> grid((size_t)nr * nc);
		for (UINT r = 0; r < nr; r++) {
			const uint16_t* row = (const uint16_t*)((const BYTE*)mr.pData + (size_t)(4 + r * 8) * mr.RowPitch);
			for (UINT c = 0; c < nc; c++) grid[(size_t)r * nc + c] = (uint16_t)(row[4 + c * 8] >> 6);
		}
		m_pDeviceContext->Unmap(m_pRangeStaging, 0);
		std::vector<char> rowBar(nr, 1), colBar(nc, 1);
		for (UINT r = 0; r < nr; r++)
			for (UINT c = 0; c < nc; c++)
				if (grid[(size_t)r * nc + c] > 120) { rowBar[r] = 0; break; }
		for (UINT c = 0; c < nc; c++)
			for (UINT r = 0; r < nr; r++)
				if (!rowBar[r] && grid[(size_t)r * nc + c] > 120) { colBar[c] = 0; break; }
		for (UINT r = 0; r < nr; r++) {
			if (rowBar[r]) continue;
			for (UINT c = 0; c < nc; c++) {
				if (colBar[c]) continue;
				const UINT v = grid[(size_t)r * nc + c];
				total++;
				if (v < 40 || v > 980) out++;
				if (v > 600) bright++;
				if (v > 150) content++;
			}
		}
		if (!total) return;
		const bool full = out * 500 > total;
		if (m_rangeCheck == 1) {
			if (full) {
				m_rangeCheck = 3;   // the label is right: nothing changes
				DLog(L"Range check: full range confirmed ({} of {} samples outside 64-940)", out, total);
			} else if (content * 2 > total) {
				m_rangeContent++;
				if (bright * 100 > total) m_rangeBright++;
				if (m_rangeContent >= 10 && m_rangeBright >= 3) {
					m_rangeCheck = 2;   // limited: re-initialise with 16-235
					m_rangeApply = true;
					DLog(L"Range check: limited range (file said full)");
				}
			}
		} else if (m_rangeCheck == 2 && out * 100 > total) {
			m_rangeCheck = 3;   // a real full-range picture after all: back to the label
			m_rangeApply = true;
			DLog(L"Range check: full range after all, back to the file's label");
		}
		m_rangeTick = now;
		return;
	}
	if (now - m_rangeTick < every) return;
	D3D11_TEXTURE2D_DESC d = {};
	pTex->GetDesc(&d);
	if (d.Format != DXGI_FORMAT_P010 && d.Format != DXGI_FORMAT_P016) { m_rangeCheck = 0; return; }
	D3D11_TEXTURE2D_DESC sd = {};
	if (m_pRangeStaging) m_pRangeStaging->GetDesc(&sd);
	if (!m_pRangeStaging || sd.Width != d.Width || sd.Height != d.Height || sd.Format != d.Format) {
		m_pRangeStaging.Release();
		D3D11_TEXTURE2D_DESC nd = {};
		nd.Width = d.Width; nd.Height = d.Height; nd.MipLevels = 1; nd.ArraySize = 1;
		nd.Format = d.Format; nd.SampleDesc.Count = 1;
		nd.Usage = D3D11_USAGE_STAGING; nd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(m_pDevice->CreateTexture2D(&nd, nullptr, &m_pRangeStaging))) { m_rangeCheck = 0; return; }
	}
	m_pDeviceContext->CopySubresourceRegion(m_pRangeStaging, 0, 0, 0, 0, pTex, sub, nullptr);
	m_rangePending = true;
	m_rangeTick = now;
}

HRESULT CDX11VideoProcessor::CopySample(IMediaSample* pSample)
{
	CheckPointer(m_pDXGISwapChain1, E_FAIL);

	// 2.58.0: the range check decided: convert with it from this frame on.
	if (m_rangeApply) {
		m_rangeApply = false;
		InitMediaType(&m_pFilter->m_inputMT);
	}

	uint64_t tick = GetPreciseTick();

	// Get frame type
	m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; // Progressive
	m_bDoubleFrames = false;
	if (m_bInterlaced) {
		if (CComQIPtr<IMediaSample2> pMS2 = pSample) {
			AM_SAMPLE2_PROPERTIES props;
			if (SUCCEEDED(pMS2->GetProperties(sizeof(props), (BYTE*)&props))) {
				if ((props.dwTypeSpecificFlags & AM_VIDEO_FLAG_WEAVE) == 0) {
					if (props.dwTypeSpecificFlags & AM_VIDEO_FLAG_FIELD1FIRST) {
						m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST; // Top-field first
					} else {
						m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST; // Bottom-field first
					}
					m_bDoubleFrames = m_iVPDeinterlacing && m_bDeintDouble && m_D3D11VP.IsReady();
				}
			}
		}
	}

	HRESULT hr = S_OK;
	m_FieldDrawn = 0;
	bool updateStats = false;

	m_hdr10 = {};
	m_dvTunnel = false;   // 2.122.0
	if (CComQIPtr<IMediaSideData> pMediaSideData = pSample) {
		// Side-data presence probe: which LAV side-data GUIDs actually arrived
		// on this sample (HW-decode delivery can't be reasoned about blind).
		{
			static const GUID kH10p = { 0x6ff47d98, 0x3ef9, 0x4335,
				{ 0xa6, 0x5e, 0xe7, 0x18, 0x80, 0xc1, 0x5b, 0xd9 } };
			const BYTE* q = nullptr; size_t z = 0;
			m_sideData =
				(SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataHDR, &q, &z)) ? 1 : 0)
				| (SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataHDRContentLightLevel, &q, &z)) ? 2 : 0)
				| (SUCCEEDED(pMediaSideData->GetSideData(kH10p, &q, &z)) ? 4 : 0)
				| (SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataDOVIMetadataV2, &q, &z)) ? 8 : 0);
			// 2.58.0: the file's HDR10 information, for the banner only (the tone mapping
			// reads it only for HDR output; read into m_hdr10 it would change the picture).
			{
				const MediaSideDataHDR* bh = nullptr; size_t bz = 0;
				if (SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataHDR, (const BYTE**)&bh, &bz)) && bh && bz == sizeof(MediaSideDataHDR)
						&& bh->max_display_mastering_luminance > 0.) {
					m_bnMmax = (UINT)std::lround(bh->max_display_mastering_luminance);
					m_bnMmin = (UINT)std::lround(bh->min_display_mastering_luminance * 10000.0);
				}
				const MediaSideDataHDRContentLightLevel* bc = nullptr; bz = 0;
				if (SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataHDRContentLightLevel, (const BYTE**)&bc, &bz)) && bc && bz == sizeof(MediaSideDataHDRContentLightLevel)) {
					if (bc->MaxCLL) m_bnCll = bc->MaxCLL;
					if (bc->MaxFALL) m_bnFall = bc->MaxFALL;
				}
			}
			// 2.122.0: the capture's Dolby Vision tunnel mark
			{
				static const GUID kCgDvTunnel = { 0x5c1f0e2a, 0x8d3b, 0x4f71, { 0x9a, 0x64, 0x2e, 0x7b, 0x41, 0xc0, 0x93, 0xd5 } };
				const BYTE* tq = nullptr; size_t tz = 0;
				m_dvTunnel = SUCCEEDED(pMediaSideData->GetSideData(kCgDvTunnel, &tq, &tz)) && tq && tz == sizeof(DWORD);
			}
			// 2.57.0: which Dolby Vision this is, for the banner (whether used or not).
			m_doviSeenProfile = 0;
			m_doviSeenFel = false;
			const MediaSideDataDOVIMetadata* dv = nullptr;
			size_t dz = 0;
			if (SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataDOVIMetadataV2, (const BYTE**)&dv, &dz))
					&& dv && dz == sizeof(MediaSideDataDOVIMetadata)) {
				const auto& h = dv->Header;
				if (h.vdr_rpu_profile == 0) m_doviSeenProfile = 5;
				else if (h.el_spatial_resampling_filter_flag && !h.disable_residual_flag && h.vdr_bit_depth != 12) m_doviSeenProfile = 4;
				else if (!h.disable_residual_flag) m_doviSeenProfile = 7;
				else m_doviSeenProfile = 8;
				m_doviSeenFel = SourceIsDoviFel(dv);
			}
		}
		if (SourceIsHDR10orHLG() && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
			MediaSideDataHDR* hdr = nullptr;
			size_t size = 0;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataHDR, (const BYTE**)&hdr, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDR)) {
				const auto& primaries_x = hdr->display_primaries_x;
				const auto& primaries_y = hdr->display_primaries_y;
				if (primaries_x[0] > 0. && primaries_x[1] > 0. && primaries_x[2] > 0.
						&& primaries_y[0] > 0. && primaries_y[1] > 0. && primaries_y[2] > 0.
						&& hdr->white_point_x > 0. && hdr->white_point_y > 0.
						&& hdr->max_display_mastering_luminance > 0. && hdr->min_display_mastering_luminance > 0.) {
					m_hdr10.bValid = true;

					m_hdr10.hdr10.RedPrimary[0]   = static_cast<UINT16>(std::lround(primaries_x[2] * 50000.0));
					m_hdr10.hdr10.RedPrimary[1]   = static_cast<UINT16>(std::lround(primaries_y[2] * 50000.0));
					m_hdr10.hdr10.GreenPrimary[0] = static_cast<UINT16>(std::lround(primaries_x[0] * 50000.0));
					m_hdr10.hdr10.GreenPrimary[1] = static_cast<UINT16>(std::lround(primaries_y[0] * 50000.0));
					m_hdr10.hdr10.BluePrimary[0]  = static_cast<UINT16>(std::lround(primaries_x[1] * 50000.0));
					m_hdr10.hdr10.BluePrimary[1]  = static_cast<UINT16>(std::lround(primaries_y[1] * 50000.0));
					m_hdr10.hdr10.WhitePoint[0]   = static_cast<UINT16>(std::lround(hdr->white_point_x * 50000.0));
					m_hdr10.hdr10.WhitePoint[1]   = static_cast<UINT16>(std::lround(hdr->white_point_y * 50000.0));

					m_hdr10.hdr10.MaxMasteringLuminance = static_cast<UINT>(std::lround(hdr->max_display_mastering_luminance));
					m_hdr10.hdr10.MinMasteringLuminance = static_cast<UINT>(std::lround(hdr->min_display_mastering_luminance * 10000.0));
				}
			}

			MediaSideDataHDRContentLightLevel* hdrCLL = nullptr;
			size = 0;
			m_rawCll = m_rawFall = -1; m_rawCllSize = -1;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataHDRContentLightLevel, (const BYTE**)&hdrCLL, &size);
			m_rawCllSize = (int)size;
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDRContentLightLevel) && hdrCLL) {
				m_hdr10.hdr10.MaxContentLightLevel      = hdrCLL->MaxCLL;
				m_hdr10.hdr10.MaxFrameAverageLightLevel = hdrCLL->MaxFALL;
				m_rawCll  = (int)hdrCLL->MaxCLL;
				m_rawFall = (int)hdrCLL->MaxFALL;
			}
		}

		// Content-side ST 2086 snapshot (see m_hdr10Cllâ€¦ docs): keep the last
		// values the SAMPLE carried. m_lastHdr10 is only written on an HDR10
		// swapchain (SDR displays skip it and it stays zero) â€” the panel's
		// MaxCLL/MaxFALL/Mastering rows must read this display-independent copy.
		if (m_hdr10.hdr10.MaxContentLightLevel)
			m_hdr10Cll = m_hdr10.hdr10.MaxContentLightLevel;
		if (m_hdr10.hdr10.MaxFrameAverageLightLevel)
			m_hdr10Fall = m_hdr10.hdr10.MaxFrameAverageLightLevel;
		if (m_hdr10.hdr10.MaxMasteringLuminance)
			m_hdr10Mmax = m_hdr10.hdr10.MaxMasteringLuminance;
		if (m_hdr10.hdr10.MinMasteringLuminance)
			m_hdr10Mmin = m_hdr10.hdr10.MinMasteringLuminance;

		size_t size = 0;
		MediaSideData3DOffset* offset = nullptr;
		hr = pMediaSideData->GetSideData(IID_MediaSideData3DOffset, (const BYTE**)&offset, &size);
		if (SUCCEEDED(hr) && size == sizeof(MediaSideData3DOffset) && offset->offset_count > 0 && offset->offset[0]) {
			m_nStereoSubtitlesOffsetInPixels = offset->offset[0];
		}

		// 2.87.0 (Test only): Dolby Vision P7 FEL. Composed while the engine decodes
		// the enhancement layer for these frames; otherwise the HDR10 base plays.
		{
			const DWORD felNow = GetTickCount();
			if (m_doviSeenFel) m_felSeenTick = felNow ? felNow : 1;
			const bool felStream = m_felSeenTick && felNow - m_felSeenTick < 10000;
			const bool felWant = m_ClipGuard.Fel() && felStream && m_srcParams.CSType == CS_YUV;
			m_felHave = false;
			if (felWant || m_felRing) FelTick(pSample, felWant);
			m_bFelAccept = felWant && m_felRing && m_felHits > 0 && m_felConsecMiss < 48;
			if (m_Dovi.bValid && m_Dovi.bFel && !m_bFelAccept) {
				// switched off, or the enhancement layer stopped: back to the HDR10 base
				m_Dovi = {};
				m_DoviExtensionMetadata = {};
				InitMediaType(&m_pFilter->m_inputMT);
			}
		}

		// 2.89.0: whether a Dolby Vision file's enhancement layer is full (FEL) or minimal
		// (MEL), from its RPU, for the player's cover tag (read whatever plays)
		{
			MediaSideDataDOVIMetadata* pRpu = nullptr;
			size_t rsz = 0;
			if (SUCCEEDED(pMediaSideData->GetSideData(IID_MediaSideDataDOVIMetadataV2, (const BYTE**)&pRpu, &rsz)) && rsz == sizeof(MediaSideDataDOVIMetadata) && pRpu) {
				if (SourceIsDoviFel(pRpu)) m_ClipGuard.SetDoviEl(2);
				else if (pRpu->Header.el_spatial_resampling_filter_flag) m_ClipGuard.SetDoviEl(1);
			}
		}
		// 2.122.0: tunnel frames from the capture lost their mark for 24 frames: back to the plain signal
		if (m_dvTunnel) m_dvTunnelMiss = 0;
		else if (m_doviFromTunnel && ++m_dvTunnelMiss >= 24) {
			m_doviFromTunnel = false;
			m_dvTunnelMiss = 0;
			if (m_Dovi.bValid) {
				m_Dovi = {};
				m_DoviExtensionMetadata = {};
				InitMediaType(&m_pFilter->m_inputMT);
			}
		}
		if (m_srcParams.CSType == CS_YUV && (m_bHdrPreferDoVi || !SourceIsHDR10orHLG() || m_bFelAccept || m_dvTunnel)) {
			MediaSideDataDOVIMetadata* pDOVIMetadata = nullptr;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataDOVIMetadataV2, (const BYTE**)&pDOVIMetadata, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataDOVIMetadata) && CheckDoviMetadata(pDOVIMetadata, 1)) {
				const bool bYCCtoRGBChanged = !m_PSConvColorData.bEnable ||
					(memcmp(
						&m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix,
						&pDOVIMetadata->ColorMetadata.ycc_to_rgb_matrix,
						sizeof(MediaSideDataDOVIMetadata::ColorMetadata.ycc_to_rgb_matrix) + sizeof(MediaSideDataDOVIMetadata::ColorMetadata.ycc_to_rgb_offset)
					) != 0);
				const bool bRGBtoLMSChanged =
					(memcmp(
						&m_Dovi.msd.ColorMetadata.rgb_to_lms_matrix,
						&pDOVIMetadata->ColorMetadata.rgb_to_lms_matrix,
						sizeof(MediaSideDataDOVIMetadata::ColorMetadata.rgb_to_lms_matrix)
					) != 0);
				const bool bMappingCurvesChanged = !m_pDoviCurvesConstantBuffer ||
					(memcmp(
						&m_Dovi.msd.Mapping.curves,
						&pDOVIMetadata->Mapping.curves,
						sizeof(MediaSideDataDOVIMetadata::Mapping.curves)
					) != 0);

				const bool bMasteringLuminanceChanged = m_Dovi.msd.ColorMetadata.source_max_pq != pDOVIMetadata->ColorMetadata.source_max_pq
					|| m_Dovi.msd.ColorMetadata.source_min_pq != pDOVIMetadata->ColorMetadata.source_min_pq;

				bool bMMRChanged = false;
				if (bMappingCurvesChanged) {
					bool has_mmr = false;
					for (const auto& curve : pDOVIMetadata->Mapping.curves) {
						for (uint8_t i = 0; i < (curve.num_pivots - 1); i++) {
							if (curve.mapping_idc[i] == 1) {
								has_mmr = true;
								break;
							}
						}
					}
					if (m_Dovi.bHasMMR != has_mmr) {
						m_Dovi.bHasMMR = has_mmr;
						m_pDoviCurvesConstantBuffer.Release();
						bMMRChanged = true;
					}
				}

				memcpy(&m_Dovi.msd, pDOVIMetadata, size);
				const bool doviStateChanged = !m_Dovi.bValid;
				m_Dovi.bValid = true;
				if (m_dvTunnel) m_doviFromTunnel = true;   // 2.122.0
				const bool felChanged = m_Dovi.bFel != m_bFelAccept;   // 2.87.0
				m_Dovi.bFel = m_bFelAccept;

				// based on libplacebo source code
				constexpr float
					PQ_M1 = 2610.f / (4096.f * 4.f),
					PQ_M2 = 2523.f / 4096.f * 128.f,
					PQ_C1 = 3424.f / 4096.f,
					PQ_C2 = 2413.f / 4096.f * 32.f,
					PQ_C3 = 2392.f / 4096.f * 32.f;

				auto PqToLinearNits = [](float x) {
					x = powf(x, 1.0f / PQ_M2);
					x = fmaxf(x - PQ_C1, 0.0f) / (PQ_C2 - PQ_C3 * x);
					x = powf(x, 1.0f / PQ_M1);
					return x * 10000.0f;
				};
				auto LinearNitsToPq = [](float y) {
					y /= 10000.0f;
					y = fmaxf(y, 0.0f);
					y = powf(y, PQ_M1);
					y = (PQ_C1 + PQ_C2 * y) / (1.0f + PQ_C3 * y);
					return powf(y, PQ_M2);
				};

				// 2.117.0: Level 5, the active area (the letterbox), for the lens
				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 5) {
						const auto& L5 = pDOVIMetadata->Extensions[i].Level5;
						m_dvL5.l = L5.left_offset; m_dvL5.r = L5.right_offset; m_dvL5.t = L5.top_offset; m_dvL5.b = L5.bottom_offset;
						m_dvL5.tick = GetTickCount64();
						break;
					}
				}

				// Level 1 + 3
				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 1) {
						auto& Level1 = pDOVIMetadata->Extensions[i].Level1;

						m_DoviExtensionMetadata.L1.present = true;
						m_DoviExtensionMetadata.L1.min_pq = Level1.min_pq;
						m_DoviExtensionMetadata.L1.max_pq = Level1.max_pq;
						m_DoviExtensionMetadata.L1.avg_pq = Level1.avg_pq;

						for (uint32_t k = 0; k < LAV_DOVI_MAX_EXTENSIONS; ++k) {
							if (pDOVIMetadata->Extensions[k].level == 3) {
								auto& Level3 = pDOVIMetadata->Extensions[k].Level3;

								m_DoviExtensionMetadata.L1.min_pq = m_DoviExtensionMetadata.L1.min_pq + Level3.min_pq_offset - 2048;
								m_DoviExtensionMetadata.L1.max_pq = m_DoviExtensionMetadata.L1.max_pq + Level3.max_pq_offset - 2048;
								m_DoviExtensionMetadata.L1.avg_pq = m_DoviExtensionMetadata.L1.avg_pq + Level3.avg_pq_offset - 2048;

								break;
							}
						}

						m_DoviExtensionMetadata.L1.min_pq = static_cast<UINT>(PqToLinearNits(m_DoviExtensionMetadata.L1.min_pq / 4095.f));
						m_DoviExtensionMetadata.L1.max_pq = static_cast<UINT>(PqToLinearNits(m_DoviExtensionMetadata.L1.max_pq / 4095.f));
						m_DoviExtensionMetadata.L1.avg_pq = static_cast<UINT>(PqToLinearNits(m_DoviExtensionMetadata.L1.avg_pq / 4095.f));

						if (m_bHdrPassthroughSupport && m_bHdrLocalToneMapping) {
							if (m_DoviExtensionMetadata.L1 != m_DoviExtensionMetadata.L1Cached) {
								m_DoviExtensionMetadata.L1Cached = m_DoviExtensionMetadata.L1;
								UpdateStatsStatic();
							}
						}

						break;
					}
				}

				// Level 2
				float display_pq = LinearNitsToPq(m_iHdrDisplayMaxNits);
				int lower_index = -1, upper_index = -1;
				float closest_lower_dist = 1.0f, closest_upper_dist = 1.0f;
				bool level2Present = false;
				uint16_t max_target_max_pq = std::numeric_limits<uint16_t>::max();

				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 2) {
						level2Present = true;

						auto& Level2 = pDOVIMetadata->Extensions[i].Level2;

						if (!m_bHdrPassthroughSupport) {
							if (Level2.target_max_pq < max_target_max_pq) {
								max_target_max_pq = Level2.target_max_pq;
								upper_index = i;
							}
						} else {
							float target_pq = Level2.target_max_pq / 4095.0f;
							if (target_pq <= display_pq) {
								float dist = display_pq - target_pq;
								if (dist < closest_lower_dist) {
									closest_lower_dist = dist;
									lower_index = i;
								}
							} else {
								float dist = target_pq - display_pq;
								if (dist < closest_upper_dist) {
									closest_upper_dist = dist;
									upper_index = i;
								}
							}
						}
					}
				}

				if (level2Present) {
					float t_slope = 1.0f, t_offset = 0.0f, t_power = 1.0f;
					float t_chroma = 0.0f, t_sat = 0.0f;

					// SCENARIO A: Display is BETWEEN two targets
					if (lower_index != -1 && upper_index != -1) {
						float lower_pq = pDOVIMetadata->Extensions[lower_index].Level2.target_max_pq / 4095.0f;
						float upper_pq = pDOVIMetadata->Extensions[upper_index].Level2.target_max_pq / 4095.0f;

						float weight = (upper_pq != lower_pq) ? (display_pq - lower_pq) / (upper_pq - lower_pq) : 0.0f;
						weight = std::clamp(weight, 0.0f, 1.0f);

						t_slope = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_slope),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_slope),
											weight);
						t_offset = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_offset),
												static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_offset),
												weight);
						t_power = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_power),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_power),
											weight);
						t_chroma = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_chroma_weight),
												static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_chroma_weight),
												weight);
						t_sat = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_saturation_gain),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_saturation_gain),
											weight);
					}
					// SCENARIO B: Display is BRIGHTER than all targets (Interpolate towards Master/Neutral)
					else if (lower_index != -1 && upper_index == -1) {
						float master_pq = pDOVIMetadata->ColorMetadata.source_max_pq / 4095.0f;

						float lower_pq = pDOVIMetadata->Extensions[lower_index].Level2.target_max_pq / 4095.0f;
						float weight = (master_pq > lower_pq) ? (display_pq - lower_pq) / (master_pq - lower_pq) : 0.0f;
						weight = std::clamp(weight, 0.0f, 1.0f);

						t_slope = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_slope), 2048.0f, weight);
						t_offset = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_offset), 2048.0f, weight);
						t_power = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_power), 2048.0f, weight);
						t_chroma = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_chroma_weight), 2048.0f, weight);
						t_sat = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_saturation_gain), 2048.0f, weight);
					}
					// SCENARIO C: Display is DIMMER than all targets (Clamp to the lowest available target)
					else if (lower_index == -1 && upper_index != -1) {
						t_slope = pDOVIMetadata->Extensions[upper_index].Level2.trim_slope;
						t_offset = pDOVIMetadata->Extensions[upper_index].Level2.trim_offset;
						t_power = pDOVIMetadata->Extensions[upper_index].Level2.trim_power;
						t_chroma = pDOVIMetadata->Extensions[upper_index].Level2.trim_chroma_weight;
						t_sat = pDOVIMetadata->Extensions[upper_index].Level2.trim_saturation_gain;
					}

					// Final normalization to floating point coefficients
					m_DoviExtensionMetadata.L2.present = true;
					m_DoviExtensionMetadata.L2.trim_slope = t_slope / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_offset = t_offset / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_power = t_power / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_saturation_gain = t_sat / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_chroma_weight = t_chroma / 4096.0f;
				}

				SetDolbyVisionDynamicParams();

				if (bMasteringLuminanceChanged) {
					m_DoviMaxMasteringLuminance = static_cast<UINT>(PqToLinearNits(m_Dovi.msd.ColorMetadata.source_max_pq / 4095.f));
					m_DoviMinMasteringLuminance = static_cast<UINT>(PqToLinearNits(m_Dovi.msd.ColorMetadata.source_min_pq / 4095.f) * 10000.0f);

					if (size == sizeof(MediaSideDataDOVIMetadata)) {
						for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
							if (pDOVIMetadata->Extensions[i].level == 6) {
								auto& Level6 = pDOVIMetadata->Extensions[i].Level6;

								m_DoviMaxMasteringLuminance = Level6.max_luminance;
								m_DoviMinMasteringLuminance = Level6.min_luminance;
								m_DoviMaxContentLightLevel = Level6.max_cll;
								m_DoviMaxFrameAverageLightLevel = Level6.max_fall;

								break;
							}
						}
					}
				}

				if (m_D3D11VP.IsReady()) {
					InitMediaType(&m_pFilter->m_inputMT);
				}
				else if (doviStateChanged) {
					UpdateStatsStatic();
				}

				if (bYCCtoRGBChanged) {
					DLog(L"CDX11VideoProcessor::CopySample() : DoVi ycc_to_rgb_matrix is changed");
					SetShaderConvertColorParams();
				}
				if (bRGBtoLMSChanged || bMMRChanged || felChanged) {
					DLogIf(bRGBtoLMSChanged, L"CDX11VideoProcessor::CopySample() : DoVi rgb_to_lms_matrix is changed");
					DLogIf(bMMRChanged, L"CDX11VideoProcessor::CopySample() : DoVi has_mmr is changed");
					UpdateConvertColorShader();
				}
				if (bMappingCurvesChanged) {
					if (m_Dovi.bHasMMR) {
						hr = SetShaderDoviCurves();
					} else {
						hr = SetShaderDoviCurvesPoly();
					}
				}

				if (doviStateChanged && !SourceIsHDR10orHLG()) {
					ReleaseSwapChain();
					Init(m_hWnd, false);

					m_srcVideoTransferFunction = 0;
					InitMediaType(&m_pFilter->m_inputMT);
				}
			}
		}
		if (m_Dovi.bValid && m_Dovi.bFel) {
			FelConstants();   // 2.87.0: this frame's inverse NLQ, and whether its EL is here
		}
	}

	if (CComQIPtr<IMediaSampleD3D11> pMSD3D11 = pSample) {
		if (m_iSrcFromGPU != 11) {
			m_iSrcFromGPU = 11;
			updateStats = true;
		}

		CComQIPtr<ID3D11Texture2D> pD3D11Texture2D;
		UINT ArraySlice = 0;
		hr = pMSD3D11->GetD3D11Texture(0, &pD3D11Texture2D, &ArraySlice);
		if (FAILED(hr)) {
			DLog(L"CDX11VideoProcessor::CopySample() : GetD3D11Texture() failed with error {}", HR2Str(hr));
			return hr;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		pD3D11Texture2D->GetDesc(&desc);
		if (desc.Format != m_srcDXGIFormat) {
			return E_UNEXPECTED;
		}

#if 0 // fix for issue #16. disable reinitialization code.
		if (desc.Width != m_srcWidth || desc.Height != m_srcHeight) {
			if (m_D3D11VP.IsReady()) {
				hr = InitializeD3D11VP(m_srcParams, desc.Width, desc.Height);
			} else {
				hr = InitializeTexVP(m_srcParams, desc.Width, desc.Height);
			}
			if (FAILED(hr)) {
				return hr;
			}
			UpdatFrameProperties();
			updateStats = true;
		}
#endif

		if (m_D3D11VP.IsReady()) {
			m_D3D11VP.SetInputVideoData(pD3D11Texture2D, pSample, ArraySlice, m_SampleFormat);
		} else {
			// here should be used CopySubresourceRegion instead of CopyResource
			D3D11_BOX srcBox = { 0, 0, 0, m_srcWidth, m_srcHeight, 1 };
			m_pDeviceContext->CopySubresourceRegion(m_TexSrcVideo.pTexture, 0, 0, 0, 0, pD3D11Texture2D, ArraySlice, &srcBox);
		}
		if (m_rangeCheck == 1 || m_rangeCheck == 2) RangeProbe(pD3D11Texture2D, D3D11CalcSubresource(0, ArraySlice, desc.MipLevels));
	}
	else {
		if (m_iSrcFromGPU != 0) {
			m_iSrcFromGPU = 0;
			updateStats = true;
		}

		BYTE* data = nullptr;
		const int size = pSample->GetActualDataLength();
		if (size >= abs(m_srcPitch) * (int)m_srcLines && S_OK == pSample->GetPointer(&data)) {
			// do not use UpdateSubresource for D3D11 VP here
			// because it can cause green screens and freezes on some configurations
			hr = MemCopyToTexSrcVideo(data, m_srcPitch);
			if (m_rangeCheck == 1 || m_rangeCheck == 2) RangeProbe(m_TexSrcVideo.pTexture, 0);
			if (m_D3D11VP.IsReady()) {
				// ID3D11VideoProcessor does not use textures with D3D11_CPU_ACCESS_WRITE flag
				m_pDeviceContext->CopyResource(m_D3D11VP.GetNextInputTexture(m_SampleFormat), m_TexSrcVideo.pTexture);
			}
		}
	}

	if (updateStats) {
		UpdateStatsStatic();
	}

	m_RenderStats.copyticks = GetPreciseTick() - tick;

	return hr;
}

// ---- 2.136.0: frame lock (see the header) ---------------------------------------------------
bool CDX11VideoProcessor::FrameLockOn() const
{
	char v[4] = {};
	const DWORD n = GetEnvironmentVariableA("CLIPGUARD_FRAME_LOCK", v, (DWORD)sizeof(v));
	return n > 0 && n < sizeof(v) && v[0] == '1';
}

void CDX11VideoProcessor::FrameLockStart()
{
	if (m_flRun || !m_pDXGIOutput) return;
	CComPtr<IDXGIOutput> out = m_pDXGIOutput;
	m_flVb = 0; m_flPeriod = 0; m_flTarget = 0;
	m_flRun = true;
	timeBeginPeriod(1);   // 1 ms sleeps for the wait before each present
	m_flThread = std::thread([this, out]() {
		LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
		LONGLONG prev = 0;
		while (m_flRun) {
			if (FAILED(out->WaitForVBlank())) { Sleep(10); prev = 0; continue; }
			LARGE_INTEGER q; QueryPerformanceCounter(&q);
			if (prev) {
				const LONGLONG d = q.QuadPart - prev, p = m_flPeriod;
				if (p == 0) { if (d > fq.QuadPart / 250 && d < fq.QuadPart / 20) m_flPeriod = d; }   // 4-50 ms
				else if (d > p * 3 / 4 && d < p * 5 / 4) m_flPeriod = (p * 63 + d) / 64;           // a missed one is left out
				else if (d > fq.QuadPart / 250 && d < fq.QuadPart / 20) {
					// 2.254.2 (fix by greg1999, GitHub issue #2 on the public player): a real change of refresh rate (60 -> 24 Hz) lies
					// outside the window above for good, so the old rate stayed. Taken over only when Windows' own rate agrees with this
					// interval and not with the old one (a single missed refresh is still left out). Windows gives whole Hz (23 for 23.976).
					DXGI_OUTPUT_DESC desc = {};
					DEVMODEW mode = {}; mode.dmSize = sizeof(mode);
					if (SUCCEEDED(out->GetDesc(&desc)) && EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) {
						const double selected = (double)mode.dmDisplayFrequency;
						const double observed = (double)fq.QuadPart / (double)d;
						const double previous = (double)fq.QuadPart / (double)p;
						if (std::abs(observed - selected) < 1.1 && std::abs(previous - selected) > 2.0)
							m_flPeriod = d;
					}
				}
			}
			prev = q.QuadPart;
			m_flVb = q.QuadPart;
		}
	});
	m_pFilter->LogLine("renderer: frame lock started");
}

void CDX11VideoProcessor::FrameLockStop()
{
	if (!m_flThread.joinable()) return;
	m_flRun = false;
	m_flThread.join();
	timeEndPeriod(1);
	m_flTarget = 0;
	m_flUsed = false;
	m_flOffValid = false;
}

// 2.244.16: the refresh after the steady rhythm's (tgt): ev 1 = a refresh later (can't make it), 2 = one earlier (behind more than most).
static LONGLONG FlStep(LONGLONG tgt, LONGLONG T, LONGLONG P, LONGLONG most, LONGLONG kMin, int& ev)
{
	ev = 0;
	if (tgt < kMin) { ev = 1; return kMin; }
	if (tgt - T > most && tgt - P >= kMin) { ev = 2; return tgt - P; }
	return tgt;
}
// How far behind its time a frame may be shown before the rhythm is taken one refresh earlier. A film with RIFE: 3.25 refreshes, so it comes before the renderer drops a whole film frame, at about 3.6 (a 24.000 film at 47.952 Hz lost one every
// 41 s). Capture with RIFE: 4.5 as before; without RIFE: 2.5 as before.
static LONGLONG FlMost(LONGLONG P, bool rife, bool capture) { return rife ? (capture ? P * 9 / 2 : P * 13 / 4) : P * 5 / 2; }

// 2.244.9: the refresh the frame being drawn will be aimed at (QPC), worked out before its wait by FrameLockWait's own rules;
// 0 = not known (no frame lock, no refresh timing yet). For DBLE+'s levels, which are sent up to 22 frames ahead.
LONGLONG CDX11VideoProcessor::FrameLockAim(REFERENCE_TIME frameStartTime)
{
	const bool rifeOn = m_view.magic == 0x56574543 && m_view.rife >= 1;
	if (!FrameLockOn() || (LatencyLive() && !rifeOn) || m_bDoubleFrames || frameStartTime == INVALID_TIME
		|| m_pFilter->m_filterState != State_Running || m_rtAvgTimePerFrame <= 0 || !m_flRun) return 0;
	LARGE_INTEGER fq, now; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&now);
	const LONGLONG f = fq.QuadPart, P = m_flPeriod, V = m_flVb;
	if (P <= 0 || V <= 0 || now.QuadPart - V > 4 * P) return 0;
	CRefTime st;
	if (FAILED(m_pFilter->StreamTime(st))) return 0;
	const LONGLONG durQ = (LONGLONG)((double)m_rtAvgTimePerFrame * (double)f / 10000000.0);
	const LONGLONG N = (durQ + P / 2) / P;
	if (N < 1 || N > 4) return 0;
	const double offRaw = (double)now.QuadPart - (double)(REFERENCE_TIME)st * (double)f / 10000000.0;
	const bool steady = m_flUsed && m_flTarget != 0 && m_flOffValid && std::abs(offRaw - m_flOff) <= (double)f * 0.05;
	const LONGLONG T = (LONGLONG)((double)frameStartTime * (double)f / 10000000.0 + (steady ? m_flOff : offRaw));
	auto snap = [&](LONGLONG x) -> LONGLONG { return V + (LONGLONG)(std::floor((double)(x - V) / (double)P + 0.5) * (double)P); };
	const LONGLONG kMin = V + ((now.QuadPart + f * 3 / 2000 - V + P - 1) / P) * P;
	const LONGLONG extra = RifeWanted() ? 2 * P : 0;
	if (!steady || T - m_flTarget > 8 * P || m_flTarget - T > 8 * P) return std::max(snap(T + P + extra), kMin);
	int ev = 0;
	return FlStep(snap(m_flTarget + N * P), T, P, FlMost(P, extra > 0, LatencyLive()), kMin, ev);   // 2.244.16
}

// 2.244.9: every 10 s with DBLE+ on, into laser.log: how long the frames waited from drawn to their refresh, how often the refresh
// worked out beforehand was another one, and (where Windows tells) how far from it they really came up. aim: the refresh the
// film's own frame was aimed at (one later when RIFE showed a picture in between first).
void CDX11VideoProcessor::FrameTimingLog(LONGLONG aim, bool mid)
{
	LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
	const double toMs = 1000.0 / (double)fq.QuadPart;
	const LONGLONG P = m_flPeriod;
	if (m_ftDrawn && m_flTarget) {
		const double w = (double)(m_flTarget - m_ftDrawn) * toMs;
		m_ftN++; m_ftSum += w; m_ftLo = std::min(m_ftLo, w); m_ftHi = std::max(m_ftHi, w);
		if (mid) m_ftMid++;
		if (m_ftAim && std::abs(m_ftAim - m_flTarget) > P / 2) m_ftMiss++;
	}
	UINT id = 0;
	if (SUCCEEDED(m_pDXGISwapChain1->GetLastPresentCount(&id))) { m_ftId[id & 31] = id; m_ftTgt[id & 31] = aim; }
	DXGI_FRAME_STATISTICS fs = {};
	if (SUCCEEDED(m_pDXGISwapChain1->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart > 0 && fs.PresentCount != m_ftSeen) {
		m_ftSeen = fs.PresentCount;
		const size_t i = fs.PresentCount & 31;
		if (m_ftId[i] == fs.PresentCount && m_ftTgt[i]) {
			const LONGLONG up = fs.SyncQPCTime.QuadPart - (LONGLONG)(fs.SyncRefreshCount - fs.PresentRefreshCount) * P;
			const double d = (double)(up - m_ftTgt[i]) * toMs;
			m_ftUpN++; m_ftUpSum += d; m_ftUpLo = std::min(m_ftUpLo, d); m_ftUpHi = std::max(m_ftUpHi, d);
		}
	}
	const ULONGLONG now = GetTickCount64();
	if (m_ftTick == 0) m_ftTick = now;
	if (now - m_ftTick < 10000) return;
	if (m_ftN > 0) {
		char up[120];
		if (m_ftUpN > 0) sprintf_s(up, "really up %+.1f ms from it (%+.1f to %+.1f, %u frames)", m_ftUpSum / m_ftUpN, m_ftUpLo, m_ftUpHi, m_ftUpN);
		else sprintf_s(up, "when they really came up isn't known");
		char t[360];
		sprintf_s(t, "DBLE+ timing: %u frames, drawn to their refresh %.1f ms on average (%.1f to %.1f), another refresh than worked out %u times, RIFE's picture first on %u, %s",
			m_ftN, m_ftSum / m_ftN, m_ftLo, m_ftHi, m_ftMiss, m_ftMid, up);
		LaserLogLine(t);
	}
	m_ftTick = now; m_ftN = m_ftMiss = m_ftMid = m_ftUpN = 0; m_ftSum = m_ftUpSum = 0.0; m_ftLo = m_ftUpLo = 1e9; m_ftHi = m_ftUpHi = -1e9;
}
// 2.244.16: the renderer dropped a film frame because it came too late (CMpcVideoRenderer::Receive): one line in
// laser.log with its place in the film, how late it was and what ran. Only written down: which frames are dropped isn't changed here.
void CDX11VideoProcessor::OnFrameSkipped(REFERENCE_TIME film, double lateMs)
{
	if (m_skRun++ > 0) return;   // 2.244.17: more in a row, with no frame drawn between: counted, said once (Render)
	const long long ms = film > 0 ? film / 10000 : 0;
	LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
	const LONGLONG P = m_flPeriod;
	const double hz = P > 0 ? (double)fq.QuadPart / (double)P : 0.0, fps = m_rtAvgTimePerFrame > 0 ? 10000000.0 / (double)m_rtAvgTimePerFrame : 0.0;
	static const char* kRife[] = { "RIFE off", "RIFE made a picture", "RIFE's picture left out", "RIFE made none" };
	char dp[120] = "DBLE+ doesn't hold", t[520];
	if (m_dpOn) sprintf_s(dp, "DBLE+ laser %.1f%% -> %.1f%%, lift%s %.2fx", m_skShare0 * 100.0f, m_skShare1 * 100.0f, m_dlShown ? (m_aiShown ? " AI per area" : " per area") : "", std::pow(std::max(m_skShare1, 0.01f), -1.0f / m_sigGamma));
	_snprintf_s(t, _TRUNCATE, "FRAME SKIPPED: film %lld:%02lld:%02lld.%03lld, %.1f ms late, missing on screen %.1f s from now%s; the frame before it took %.1f ms: drawing %.1f, waiting %.1f, showing %.1f; %s; %s; GPU %d%%, render %.1f ms; film %.3f fps at %.3f Hz, %u holds, %u shifts",
		ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000, lateMs, m_holdMs / 1000.0, m_SkipGraceT < 100000000 ? " (first 10 s, not in F6)" : "",
		m_skDraw + m_skWait + m_skShow, m_skDraw, m_skWait, m_skShow, kRife[std::clamp(m_skRife, 0, 3)], dp, m_loadGpu, m_loadMs, fps, hz, m_flHolds, m_flShifts);
	LaserLogLine(t);
}

// Called after drawing, just before Present. True when the frame was timed here (the old
// SyncFrameToStreamTime is skipped then).
bool CDX11VideoProcessor::FrameLockWait(REFERENCE_TIME frameStartTime, int field)
{
	// 2.147.0: with RIFE on, also while capturing (the Video Processor's latency is measured then)
	const bool rifeOn = m_view.magic == 0x56574543 && m_view.rife >= 1;
	const bool latBlock = LatencyLive() && !rifeOn;
	const bool want = FrameLockOn() && !latBlock && field == 1 && !m_bDoubleFrames && frameStartTime != INVALID_TIME
		&& m_pFilter->m_filterState == State_Running && m_rtAvgTimePerFrame > 0;
	if (!want) {
		if (m_flUsed) { m_flUsed = false; m_flTarget = 0; m_flOffValid = false; }
		if (!FrameLockOn() || latBlock) FrameLockStop();
		if (rifeOn && field == 1) {   // 2.147.0: why not, for the log (RIFE needs frame lock)
			const wchar_t* why = !FrameLockOn() ? L"Frame lock setting off" : m_bDoubleFrames ? L"double frames" : frameStartTime == INVALID_TIME ? L"frames have no time"
				: m_pFilter->m_filterState != State_Running ? L"not running" : m_rtAvgTimePerFrame <= 0 ? L"frame rate not known" : L"?";
			m_ClipGuard.SetFrameLockLine(std::format(L"off with RIFE on: {}{}", why, LatencyLive() ? L" (capture)" : L""));
		}
		return false;
	}
	FrameLockStart();
	LARGE_INTEGER fq, now; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&now);
	const LONGLONG f = fq.QuadPart, P = m_flPeriod, V = m_flVb;
	if (P <= 0 || V <= 0 || now.QuadPart - V > 4 * P) return false;   // no refresh timing yet
	CRefTime st;
	if (FAILED(m_pFilter->StreamTime(st))) return false;
	// 2.136.1: the due time from the frame's own time stamp plus a smoothed link between the
	// playback clock and QPC. Read frame by frame the clock jumped by several ms (2.136.0: a hold
	// or a shift about every second), and the lock followed every jump.
	const double offRaw = (double)now.QuadPart - (double)(REFERENCE_TIME)st * (double)f / 10000000.0;
	if (!m_flOffValid || std::abs(offRaw - m_flOff) > (double)f * 0.05) { m_flOff = offRaw; m_flOffValid = true; m_flTarget = 0; }   // start, seek, pause
	else m_flOff += (offRaw - m_flOff) / 64.0;   // about 2.7 s at 24 fps
	const LONGLONG T = (LONGLONG)((double)frameStartTime * (double)f / 10000000.0 + m_flOff);   // due (QPC)
	const LONGLONG durQ = (LONGLONG)((double)m_rtAvgTimePerFrame * (double)f / 10000000.0);
	const LONGLONG N = (durQ + P / 2) / P;   // refreshes per frame
	if (N < 1 || N > 4) return false;
	m_flN = (int)N;   // 2.141.0
	auto snap = [&](LONGLONG x) -> LONGLONG {
		const double k = std::floor((double)(x - V) / (double)P + 0.5);
		return V + (LONGLONG)(k * (double)P);
	};
	// the first refresh this frame can still make: presented at least 1.5 ms before it
	const LONGLONG safety = f * 3 / 2000;
	const LONGLONG kMin = V + ((now.QuadPart + safety - V + P - 1) / P) * P;
	// 2.136.2: aimed one refresh after the frame's time. Files are released up to about 15 ms
	// late by the playback clock; aimed at the nearest refresh (2.136.1) such a frame missed it,
	// was held, then shifted back: about one correction a second.
	LONGLONG tgt;
	m_flEvent = 0;
	// 2.141.1: with RIFE the frame is ready about 17 ms later (the renderer waits for CUDA), so
	// it's aimed two refreshes later (2.141.0: one, and most frames missed it: a hold, then a shift)
	const LONGLONG extra = m_rifeAim ? 2 * P : 0;
	if (!m_flUsed || m_flTarget == 0 || T - m_flTarget > 8 * P || m_flTarget - T > 8 * P) {
		tgt = std::max(snap(T + P + extra), kMin);   // (re)start: the refresh one after the frame's time (2.141.1: three with RIFE)
		m_flEvent = 3;
	} else {
		tgt = FlStep(snap(m_flTarget + N * P), T, P, FlMost(P, extra > 0, LatencyLive()), kMin, m_flEvent);   // the steady rhythm, 2.244.16: FlStep
		if (m_flEvent == 1) m_flHolds++;         // can't make it: one frame stays up a refresh longer
		else if (m_flEvent == 2) m_flShifts++;   // drifted far behind: one frame a refresh shorter
	}
	m_flTarget = tgt;
	m_flUsed = true;
	m_flFrames++;
	// wait until just after the refresh before the target, then present (it shows at the target)
	const LONGLONG wake = tgt - P + f / 1000;
	if (wake - now.QuadPart < 3 * P) {
		for (;;) {
			LARGE_INTEGER q; QueryPerformanceCounter(&q);
			const LONGLONG left = wake - q.QuadPart;
			if (left <= 0) break;
			const LONGLONG ms = left * 1000 / f;
			if (ms >= 2) Sleep((DWORD)(ms - 1)); else YieldProcessor();
		}
	}
	if ((m_flFrames % 24) == 0) {
		m_ClipGuard.SetFrameLockLine(std::format(L"on{}, refresh {:.3f} ms, {} refreshes per frame, frames={} holds={} shifts={}{}",
			LatencyLive() ? L" (capture)" : L"", (double)P * 1000.0 / (double)f, N, m_flFrames, m_flHolds, m_flShifts,   // 2.147.0: (capture)
			(m_view.magic == 0x56574543 && m_view.rife >= 1)   // 2.141.0
				? (m_rife.Ready() ? std::format(L", RIFE {}% made={} notshown={} left={} cuts={} quick={} near={} still={:.1f}% gpu={:.1f}ms after={:.1f}ms up={} engine={}x{}{}", std::min(m_view.rife, 100), m_rifeMade, m_rifeNot, m_rifeLeft, m_rife.Cuts(), m_rife.Quick(), m_rife.Near(), m_rife.StillPct(), m_rife.LastMs(), m_rife.PostMs(), m_rife.UpName(), m_rife.Width(), m_rife.Height(),
					m_view.rifeMove >= 1 ? std::format(L" moving={} ({}) on={} off={} switches={} avgMovingShare={:.1f}%", m_view.rifeMove == 1 ? L"4px (High)" : (m_view.rifeMove == 2 ? L"10px (Medium)" : L"20px (Low)"), m_mvOk ? L"measured" : L"not measured", m_rifeGateOn, m_rifeGateOff, m_rifeGateSwitch, m_mvShareN ? m_mvShareSum / m_mvShareN : -1.0) : std::wstring()) : std::wstring(L", RIFE not ready"))
				: std::wstring()) + ((m_view.magic == 0x56574543 && (m_view.laserMode >= 1 || m_view.laserVp == 1))   // 2.164.0 (2.168.4: or Video Processor)
				? std::format(L", laser off on black: {} lead={} min={} offs={} offFrames={}", m_blkOk ? L"measured" : L"not measured", m_view.laserLead, m_view.laserMin, m_laserOffs, m_laserOffFrames)
				: std::wstring()));
	}
	return true;
}

HRESULT CDX11VideoProcessor::Render(int field, const REFERENCE_TIME frameStartTime)
{
	// Frame canary + params row (kept at the very top so nothing can gate it out)
	if (m_bMLDebug && m_pMLDebugFile) {
		m_MLDebugWinW = (int)m_windowRect.Width();
		m_MLDebugWinH = (int)m_windowRect.Height();
		LogMLFrame();
	}
	m_nSkyFrame++;   // render-frame counter for the seg cadence (always)

	// ClipGuard 2.48.0: the calibration LUT for the selected projector (titan.cube /
	// valerion.cube from ClipGuard Meter's auto-cal). Done here, before the frame
	// is drawn, because loading switches the final pass on or off.
	if (m_ClipGuard.Ready()) {
		if (m_ClipGuard.LutState() == 1 && !m_bCubeLutEnabled) m_ClipGuard.LutForget();   // lost with a device reset
		std::wstring lutPath;
		if (m_ClipGuard.LutWanted(lutPath)) {
			if (lutPath.empty()) {
				LoadCubeLut("");
				m_ClipGuard.LutLoaded(true, true);
			} else {
				char u8[1024] = {};
				WideCharToMultiByte(CP_UTF8, 0, lutPath.c_str(), -1, u8, (int)sizeof(u8), nullptr, nullptr);
				const HRESULT hrLut = LoadCubeLut(u8);
				if (SUCCEEDED(hrLut)) m_iCubeLutMode = 3;   // full 3D
				m_ClipGuard.LutLoaded(SUCCEEDED(hrLut), false);
			}
			UpdatePostScaleTexures();
		}
	}

	// ML params must be refreshed before this frame is processed; keep this
	// unconditional (only gated by active state) so a stale or zero-filled
	// constant buffer can never reach the grade shaders.
	if (m_bMLActive && m_pPSMLGamma) {
		SetMLParams();
	}

	// Feature extraction also lives here (NOT inside the swap-chain4/HDR
	// metadata block): playback can render through a path where that block is
	// bypassed, which silently stalled AUTO mode for a whole session.
	// Feature extraction runs while ML is armed â€” active OR auto-pending â€” so the
// AUTO path warms from the preloaded pipeline instead of waiting on activation.
	//
	// The experimental tone mapper feeds on the same statistics, so it arms the
	// extractor on its own: a user who selects it with the Zion grade off must
	// still get a curve, and the alternative â€” quietly reusing whatever stale
	// statistics were left over â€” reads to the user as "the control does nothing".
	// MLStatsNeeded() is the one predicate for "these statistics are wanted"; the
	// staleness flag and the convert-seen latch below use it too, so the three
	// cannot drift apart again.
	if (m_pPSMLGamma && m_pPSMLDownsample && MLStatsNeeded()) {
		m_MLDebugStale = m_bMLFeaturesStale ? 1 : 0;
		m_MLDebugConvertSeen = m_bMLConvertSeen ? 1 : 0;
		m_MLDebugTexConv = m_TexConvertOutput.pTexture ? 1 : 0;
		if (m_bMLFeaturesStale && m_bMLConvertSeen && m_TexConvertOutput.pTexture) {
			ExtractMLFeatures();
			m_bMLFeaturesStale = false;
			UpdateToneLut();

			// DELIVERED instrument. Placed HERE â€” beside the extraction, which is
			// known to run â€” and throttled on its own frame counter rather than on the
			// peak anchor's cut/lock state machine. Two earlier placements rode on that
			// machine and both failed silently: nested inside its "applied peak moved"
			// branch it never ran, and keyed on `m_SceneFrames == kSceneSettleFrames` it
			// ran EVERY frame, because m_SceneFrames freezes at that value once the
			// anchor locks. An instrument that logs nothing and an instrument that logs
			// 2001 lines a minute are the same bug: a trigger borrowed from someone
			// else's state.
			//
			// 30 render frames is ~0.5 s at 60, ~1.25 s at 24 â€” fine for a scene-level
			// number, and the read-back (2 Maps) is the only real cost.
			// m_bTasteProbePending makes a dial move produce a measurement on the next
			// frame instead of up to 30 frames later: the pending flag is set where the
			// taste values are clamped, so the DELIVERED line lands in the same instant
			// the picture changed and the two can be compared. Note the caches hold the
			// frame that was just drawn, so this reads the effect of the NEW values.
			if (m_bMLDebug && (m_bTasteProbePending || m_MLDebugFrame - m_uDeliveredLastFrame >= 30)) {
				m_uDeliveredLastFrame = m_MLDebugFrame;
				m_bTasteProbePending = false;
				ReadDeliveredStats(m_MLDebugFrame);
			}

			// --- Per-scene peak for the Hable curve --------------------------
			// m_MLFeatures[0] is the per-scene peak of the signal the tone curve is
			// about to consume, in PQ. Measured on the PRE-tone-map texture, and
			// correctly domained since the extractor stopped keying its luma domain
			// off the SWAP CHAIN (which is SDR on this path) instead of the source
			// actually selected.
			//
			// *** THE COMMENT THAT USED TO SIT HERE WAS WRONG, AND IS GONE. ***
			// It said the smoothing had been "TAKEN INSTANTANEOUSLY, deliberately",
			// and that the earlier ~12-frame IIR had been removed because "a
			// brightness change that trails the picture reads as a fault". The code
			// immediately below it has done the opposite ever since the libplacebo
			// peak detection was ported: it filters, and the same stale paragraph was
			// left standing over it. Anyone reading top-down would have concluded the
			// lag was fixed.
			//
			// It is not fixed. Measured 2026-09-20 on a static scene, filt_pq ramped
			// 0.3202 -> 0.3785 across frames 172-252 â€” about 80 frames, over three
			// seconds â€” with mix = 0.000 on every line. The hysteresis never fires,
			// so nothing snaps and the IIR always wins.
			//
			// The cause was the bias term, and it was a real departure from
			// libplacebo. libplacebo scales the deviation by a WORKGROUP-active
			// fraction (frame_wg_active / frame_wg_count, colorspace.c:1231), which
			// stays near 1.0 on any normally-exposed frame because a workgroup counts
			// as active if ANY of its pixels is. m_MLActiveFrac was a PIXEL fraction,
			// a small number on a sparse dark frame, so it scaled delta below
			// thresh_low (0.01) and mix pinned to 0.
			//
			// FIXED 2026-09-20: BuildMLFeatures now reports a 16x16 CELL-active
			// fraction, the workgroup analogue. The consequence of the old behaviour
			// was not only lag â€” it was CLIPPING. peakSdrUnits = max(peak/sdrNits, 1)
			// means a stale LOW peak keeps the divisor at hable(1.0), i.e. "85 nits is
			// white"; cut to a bright scene and everything above 85 nits overflows and
			// is flattened by the closing saturate(). The normalisation stayed anchored
			// to the previous dark scene for ~3 seconds, which is what a hard-edged
			// blotch in the highlights of a bright shot actually is.
			//
			// Historical note, still true and still the reason to be careful here:
			// within a scene maxscl is a MAX, so it is set by the brightest object
			// and is very
			// the response time was the whole cost.
			// --- libplacebo peak detection, ported ---------------------------------
			// This is the code the mpv stack ran (shaders/colorspace.c,
			// sh_color_map_obj.peak) with its own constants: percentile 99.995, an
			// IIR of smoothing_period 20, scene hysteresis at 1.0/3.0.
			//
			// The ORDER is libplacebo's and it matters:
			//   1. measure avg_pq and max_pq (both PQ)
			//   2. ignore deviations below rounding error
			//   3. IIR low-pass                          <- the filter
			//   4. hysteresis: mix toward the measurement by how far it moved,
			//      smoothstepped between the two thresholds
			//
			// Step 4 is why this cannot lag. The IIR only wins for deviations BELOW
			// the low threshold (1 dB); above the high threshold (3 dB) the mix
			// coefficient reaches 1 and the value JUMPS in a single frame. The filter
			// is left doing what it is for â€” sub-1 dB drift, which is where noise
			// lives â€” and a real scene change goes straight through.
			//
			// An earlier version here used ONE hard threshold at 0.12 PQ, roughly 4x
			// libplacebo's high threshold. Ordinary scene changes fell into the
			// filter's bucket and ramped, and that was read as the filter being slow.
			// The filter was innocent; the threshold was the fault.
			constexpr float kPqMax        = 16383.0f;  // libplacebo PQ_MAX = (1<<14)-1
			constexpr float kSmoothPeriod = 20.0f;     // PL_PEAK_DETECT_HQ_DEFAULTS / --hdr-peak-decay-rate
						constexpr float kThreshLow    = 1.0f;      // PL_PEAK_DETECT_HQ_DEFAULTS
			constexpr float kThreshHigh   = 3.0f;
			constexpr float kLog10Pq      = 1e-2f;     // libplacebo's own "experimentally determined" constant

			float avgPq = m_MLFeatures[1];
			float maxPq = (m_MLPeakPq995 > 0.0f) ? m_MLPeakPq995 : m_MLFeatures[0];

			// Plausibility gate â€” NOT libplacebo's, and the one place this departs
			// from it. PQ 1.0 decodes to 10000 nits and is what the extractor
			// reports when it saturates (observed live: raw_pq=1.0000 /
			// raw_nits=10000.0). Fed to the filter it would poison the state for
			// many frames, so a read outside a sane band is treated as a failed read
			// and skipped outright â€” the filter simply holds.
			const float maxNits = exptm::PqToLinearNits(maxPq);
			if (maxNits > 10.0f && maxNits < 4000.0f) {
				// Published every frame, not only on a cut: SetMLParams consumes it and
				// clears it, and a flag that is only ever SET would leave the smoothers
				// frozen-open on the frame after the cut.
				m_bSceneCut = false;

				if (m_PeakAvgPq == 0.0f) {
					// No state yet â€” take the first reading outright
					// (libplacebo: "if (!obj->peak.avg_pq)"), as a fresh scene.
					m_PeakAvgPq = avgPq;
					m_PeakMaxPq = maxPq;
					m_SceneLocked = false;
					m_SceneFrames = 0;
					m_bSceneCut = true;     // and let the grade land on it in one frame
					// A fresh anchor means a fresh title or session: the exposure
					// ratchet must not carry across it.
					m_fRefWhiteAuto = 0.0f;
					m_MeanNitsSmooth = m_MLMeanNitsRaw;
					m_MeanNitsMax = 0.0f;
					// A fresh anchor is a fresh scene AND a fresh title: the exposure
					// memory must not carry across it, or the next film inherits the last
					// one's ensemble median.
					m_fSceneMeanRef = m_MLMeanNitsRaw;
					m_fScenePeakMaxNits = 0.0f;
					m_fScenePeakLockNits = 0.0f;
					m_ShotHistIdx = 0;
					m_ShotHistN = 0;
					m_nCluster = 0;
					m_bSceneSame = false;
					m_BandPeakPq = maxPq;
					for (int ci = 0; ci < 3; ci++) {
						m_ctlWA[ci] = -1.0f; m_ctlWT[ci] = -1.0f;
						m_BandPq[ci] = m_MLFeatures[(ci == 2) ? 7 : 3 + ci];   // p25 p50 p99
					}
					m_ZoneSeen = false;
					m_ZoneChangeFrac = 0.0f;
					for (int i = 0; i < 25; ++i) m_PrevZoneMax[i] = 0.0f;
					for (int i = 0; i < 4; ++i) m_DeltaHistory[i] = 0.0f;
				} else {
					const float eps = 1.0f / kPqMax;
					if (fabsf(avgPq - m_PeakAvgPq) < eps) avgPq = m_PeakAvgPq;
					if (fabsf(maxPq - m_PeakMaxPq) < eps) maxPq = m_PeakMaxPq;
				}

				// 3. Snap / settle / LOCK, with asymmetric drift (2026-09-22).
				//
				// The IIR-20 under this comment used to do BOTH jobs â€” snap on a cut
				// and smooth within a scene â€” and the two need opposite behaviour:
				// cuts must arrive instantly, within a scene the anchor should not
				// move at all. Because the IIR always TRACKS, a bright element that
				// left frame (a lamp pans off, the sky shrinks) pulled the anchor
				// down at ~5%/frame and the whole picture LIFTED over ~0.8 s â€” the
				// "room breathing" that reads as the picture responding to nothing.
				//
				// Three speeds now:
				//   cut                        -> snap in one frame (mixc > 0.95)
				//   settle (~12 frames / 0.5s) -> fast IIR (period 5) converges on
				//                                the new scene's true level
				//   locked                     -> the anchor does NOT follow content;
				//                                only a slow DOWNWARD leak (period ~200,
				//                                â‰ˆ8 s) when the peak actually drops,
				//                                so the picture may brighten gently but
				//                                can never DIM within a scene. Dimming
				//                                pumps are visible; slow brightening is
				//                                not, and the cut detector still sees
				//                                live-vs-anchor on the next frame.
				constexpr int kSceneSettleFrames = 12;   // ~0.5 s at 24 fps
				// The LIGHTING-CHANGE gate (2026-09-22): a camera cut within one
				// physical scene is exposure-matched by the DOP â€” the global mean
				// stays in a tight band â€” whereas a true SCENE change (new light)
				// moves it. A frame can snap the anchor only if the mean shifted by
				// more than this band, so abrupt zone-global changes that carry the
				// same exposure (camera cuts, whip-pans back into the same light)
				// are correctly treated as light-invariant and the anchor holds.
				// Absolute in the feature domain; tune from the meanD CSV column.
				constexpr float kSceneMeanBand = 0.02f;
				//
				// (delta / mixc are computed below, after the histogram block.)

				// 4. Scene-change hysteresis. bias = the non-black CELL fraction, so a
				// letterboxed or mostly-black frame cannot register a change on its own.
				// Fixed 2026-09-20: this used to be a PIXEL fraction, which on a sparse
				// frame scaled delta below thresh_low and pinned mix at 0 â€” the snap
				// never fired and the IIR ramp alone set the peak, so a cut to a bright
				// scene kept the previous scene's normalisation for ~3 seconds and the
				// highlights clipped against it. See BuildMLFeatures.
				// libplacebo measures the deviation from the AVERAGE alone, and that misses
				// precisely the cuts that matter here. Two scenes either side of a cut can
				// have almost identical average brightness and very different PEAKS (one
				// has light sources, the other does not), so delta stays under thresh_low,
				// the hysteresis never fires, and the IIR glides the anchor from the old
				// scene's value to the new one's over ~0.8 s. The glide is visible in
				// whichever direction it runs â€” bright settling dim, or dim brightening â€”
				// and both of those were reported, in that order.
				//
				// Including the peak catches it: a peak jump IS a scene change. This was
				// safe to add only after the anchor's statistic became p99.5 measured over
				// the content rows, which is stable within a shot (a max spanning 0.003 PQ
				// across 4198 frames), so it cannot fire spuriously on ordinary frames.
				// The gate keys on the PEAK deviation alone, deliberately NOT the average
				// (2026-09-22). A character in dark clothing walking into the frame is
				// a large AVERAGE change but leaves the p99.5-percentile â€” the top of
				// the histogram is still the same bright lights/sky â€” essentially
				// untouched. Including |avg - avg_a| in delta made a dark object a
				// false scene cut: the anchor snapped to the darker reading and the
				// whole picture reacted. The percentile is the scene-stable statistic
				// (0.003 PQ across a shot), and it is also exactly what catches the
				// earlier missed-cut case (identical averages, different peaks).
				// Spike test, not level test: a real cut is a DISCONTINUITY â€” this frame's
				// delta dominates its recent baseline. Occlusion (dark clothing
				// walking past the lamp) and camera reframes move the peak as a RAMP,
				// where every frame's delta is comparable to its own recent past â€” so
				// the spike test never fires on them, however far p99.5 wanders.
				// Measured 2026-09-22: filt_pq swung 0.4496..0.5953 inside one scene
				// because the peak-only level test snapped on every ramp.
				const float delta = m_MLActiveFrac *
					fabsf(maxPq - m_PeakMaxPq);

				// BASELINE FIRST, from the PREVIOUS frames only, then insert this one.
				//
				// The order this sat in â€” insert, then read the max of a window that now
				// contains `delta` itself â€” made the spike test read
				//     delta > 3 * max(delta, recent)
				// which is `delta > 3*delta`, false for any positive delta. The spike test
				// could therefore NEVER fire. Measured 2026-10-02 on the user's own clip:
				// 7638 frames had two or more gates passing, and `base` was 0 on EVERY
				// one â€” the real cut at frame 102 (zones 0.76, mean shifted 0.357->0.215,
				// peak +0.10 PQ) was rejected by base=0. sceneCut fired ZERO times in 5.5
				// minutes.
				//
				// The consequence is worse than a missed snap. With no cut ever announced,
				// the anchor LOCKED on a stale peak (held=0.5023 while raw sat at 0.56+),
				// so `delta` was ~0.06 on EVERY frame â€” the baseline is now honestly ~0.06,
				// and a cut's step ON TOP of that offset is only ~1.7x the baseline, not 3x.
				// The stale anchor locks itself in: it persists precisely because the gate
				// that would refresh it is the one the self-reference killed. Fix the order
				// and the first cold-start cut refreshes the anchor, the baseline returns to
				// the true within-shot scatter (~0.003 PQ), and every later cut stands out
				// at ~10x baseline with room to spare.
				float deltaBase = 0.0f;
				for (int i = 0; i < 4; ++i) deltaBase = std::max(deltaBase, m_DeltaHistory[i]);
				m_DeltaHistory[m_DeltaIdx++] = delta;
				m_DeltaIdx &= 3;

				// Zonal coherence â€” the SPATIAL half of the cut test. A cut is
				// globally simultaneous: most of the 5x5 zone maxes move together.
				// Occlusion (a character walking past the lamp) moves only the
				// zones they touch â€” local, never majority. So this frame is a cut
				// only if it ALSO clears the zone-majority gate.
				if (m_ZoneSeen) {
					int zonesMoved = 0;
					for (int z = 0; z < 25; ++z) {
						const float a = m_MLFeatures[52 + z];
						const float b = m_PrevZoneMax[z];
						if (fabsf(a - b) > 0.1f * std::max(a, b) + 0.002f) ++zonesMoved;
					}
					m_ZoneChangeFrac = (float)zonesMoved / 25.0f;
				}
				for (int z = 0; z < 25; ++z) m_PrevZoneMax[z] = m_MLFeatures[52 + z];
				m_ZoneSeen = true;

				const float meanD = fabsf(avgPq - m_PeakAvgPq);
				const bool gSpike = delta > kThreshHigh * kLog10Pq;
				const bool gBase  = delta > 3.0f * deltaBase + 1e-5f;
				const bool gZone  = m_ZoneChangeFrac > 0.50f;
				const bool gMean  = meanD > kSceneMeanBand;
				const bool sceneCut = gSpike && gBase && gZone && gMean;

				// CUTCAND â€” the instrument this whole bug needs, and the one the
				// HABLE_PEAK line below cannot be: it only fires when the applied peak
				// actually MOVED, so a cut the detector MISSES emits no line at all. The
				// failure is invisible by construction, and "still not fixed" with no log
				// is a guess about which of four gates closed. So: emit any frame that a
				// majority of the gates thought was a cut, with all four verdicts. A
				// missed cut then shows up as a line saying WHICH test rejected it.
				//
				// Costs ~one line per scene change (a real frame has to move three of
				// four independent statistics to get here), so it is safe to leave on
				// while a clip is played straight through.
				if (m_bMLDebug && m_pMLDebugFile && (gSpike + gBase + gZone + gMean) >= 2) {
					fwprintf(m_pMLDebugFile,
						L"CUTCAND frame=%llu cut=%d spike=%d base=%d zone=%d mean=%d "
						L"delta=%.4f base4=%.4f zones=%.2f meanD=%.4f raw=%.4f avg=%.4f held=%.4f "
						L"| grade S=%.3f G=%.3f R=%.3f gIIR=%.3f refW=%.1f mnit=%.1f lk=%d\n",
						(unsigned long long)m_MLDebugFrame, (int)sceneCut,
						(int)gSpike, (int)gBase, (int)gZone, (int)gMean,
						(double)delta, (double)deltaBase, (double)m_ZoneChangeFrac,
						(double)meanD, (double)maxPq, (double)avgPq, (double)m_PeakMaxPq,
						(double)m_ctlS, (double)m_ctlG, (double)m_ctlR, (double)m_MLIIRGamma,
						(double)m_fEffRefWhite, (double)m_MeanNitsSmooth, (int)m_SceneLocked);
					fflush(m_pMLDebugFile);
				}

				// Raise the flag for SetMLParams (see cutNow there). Cleared at the top
				// of this block, so it is one frame wide; OR'd here rather than assigned
				// because the "no state yet" branch above also raises it, and by the time
				// control reaches here the anchor has already been set to this frame's
				// reading, so `sceneCut` itself recomputes to false.
				const float bandRaw[3] = { m_MLFeatures[3], m_MLFeatures[4], m_MLFeatures[7] };
				bool justLocked = false;

				// THE SCENE DECISION. `demand` is a shot's mean-nits; the reference is what
				// the exposure solve is allowed to divide by. Two rules, both aimed at the
				// same failure â€” adapting once per cut is adapting once per LINE OF
				// DIALOGUE, and a matched reverse angle changes every statistic without
				// changing the light.
				//
				//   demand inside the ensemble's band -> another angle on the same light.
				//       Adopt the MEDIAN of the ensemble, not this angle's value: a set of
				//       matched shots has a stable median, so the reference cannot strobe
				//       at the cutting rate no matter which way the current angle reads.
				//   demand outside it -> new light. Snap to it, SAME FRAME.
				//
				// The veto only ever declines to MOVE; it never delays a move it approves.
				// That is the difference between this and the IIR smoothing it replaces, and
				// it is why a genuine scene change still lands in one frame.
				auto decideScene = [&](float demand) {
					const float med = MedianOf(m_ShotMeanNits, m_ShotHistN);
					const bool same = (m_ShotHistN >= 2) &&
					                  (demand > med * 0.5f) && (demand < med * 2.0f);
					m_bSceneSame = same;
					if (same) {
						m_fSceneMeanRef = med;
					} else {
						m_fSceneMeanRef = demand;
						m_nCluster = 0;          // a real change ends any cluster
					}
				};

				if (sceneCut) {
					m_bSceneCut = true;
					// SNAP â€” a real scene change arrives in ONE frame.
					//
					// The CURVE PEAK always follows the cut, whatever the scene decision
					// says. It is the highlight-safety quantity and it is per-shot by
					// nature: hold it across a cut to a brighter angle and that angle's own
					// highlights are normalised against a level they overshoot, which clips
					// them. A pump is ugly; destroyed speculars are worse.
					m_PeakAvgPq = avgPq;
					m_PeakMaxPq = maxPq;
					m_MeanNitsSmooth = m_MLMeanNitsRaw;

					// A cut that lands BEFORE the previous shot reached its lock means that
					// shot was never measured to convergence â€” which, at dialogue pacing,
					// means the previous "scene" is still being measured. Rapid cutting is
					// itself the evidence: a DOP does not re-light between angles 0.7 s
					// apart. Fold the shots into one cluster and let its median speak.
					if (!m_SceneLocked && m_nCluster < CDX11VideoProcessor::kShotHist) {
						m_ClusterMean[m_nCluster++] = m_MLMeanNitsRaw;
					}
					if (m_nCluster >= 2) {
						m_fSceneMeanRef = MedianOf(m_ClusterMean, m_nCluster);
						m_bSceneSame = true;
					} else {
						decideScene(m_MLMeanNitsRaw);   // provisional: refined at lock
					}

					// The bands follow the SCENE, not the cut â€” see m_BandPq. This is the
					// single change that removes the pump: while the scene holds, the
					// controller's inputs do not move, so its solve cannot move, so the
					// grade cannot breathe with the content of a locked shot.
					if (m_bSceneSame) {
						for (int i = 0; i < 3; ++i) m_BandPq[i] = m_BandPq[i] < 0.0f ? bandRaw[i] : m_BandPq[i];
					} else {
						for (int i = 0; i < 3; ++i) m_BandPq[i] = bandRaw[i];
						m_BandPeakPq = maxPq;
					}

					m_SceneLocked = false;
					m_SceneFrames = 0;
					for (int i = 0; i < 4; ++i) m_DeltaHistory[i] = 0.0f;
				} else if (!m_SceneLocked) {
					// SETTLE (first ~0.5 s of a scene): bounded IIR converges the
					// anchor onto the scene's true level, then locks it absolutely.
					++m_SceneFrames;
					const float settleCoeff = 1.0f - expf(-1.0f / 5.0f);
					m_PeakAvgPq += settleCoeff * (avgPq - m_PeakAvgPq);
					m_PeakMaxPq += settleCoeff * (maxPq - m_PeakMaxPq);
					if (m_MeanNitsSmooth < 0.0f) {
						m_MeanNitsSmooth = m_MLMeanNitsRaw;
					} else {
						m_MeanNitsSmooth += settleCoeff * (m_MLMeanNitsRaw - m_MeanNitsSmooth);
					}
					// Bands converge with the anchor, but only while the scene is allowed
					// to move â€” a held scene's bands stay held through the settle too.
					if (!m_bSceneSame) {
						for (int i = 0; i < 3; ++i) {
							if (m_BandPq[i] < 0.0f) m_BandPq[i] = bandRaw[i];
							else m_BandPq[i] += settleCoeff * (bandRaw[i] - m_BandPq[i]);
						}
						if (m_BandPeakPq < 0.0f) m_BandPeakPq = maxPq;
						else m_BandPeakPq += settleCoeff * (maxPq - m_BandPeakPq);
					}
					if (m_SceneFrames >= kSceneSettleFrames) {
						m_SceneLocked = true;
						justLocked = true;
						// LOCK is where a shot's demand becomes trustworthy â€” measured over
						// the whole settle, not on the single (often transitional) frame the
						// cut landed on. Record it, and refine the provisional decision the
						// cut made from that one frame. Locking onto frame one is how a
						// wipe or a flare poisons a scene for its entire duration.
						m_ShotMeanNits[m_ShotHistIdx] = m_MeanNitsSmooth;
						m_ShotHistIdx = (m_ShotHistIdx + 1) % (int)kShotHist;
						if (m_ShotHistN < (int)kShotHist) ++m_ShotHistN;
						decideScene(m_MeanNitsSmooth);
						m_nCluster = 0;
					}
				}
				// LOCKED â€” nothing else moves the anchor, the mean, or the bands. A
				// detected cut is the only way back to motion. That is also the honest
				// limit of this design: a long take whose lighting changes WITHOUT a cut
				// (a lamp switched on, a dolly into sunlight) is held at the scene's
				// established level until something cuts. The sustained-drift path that
				// would catch it is the next piece, not this one.

				// SCENE â€” the verdict, not the measurement. Whether the veto engaged is the
				// only way to tell "the scene held, correctly" from "the exposure is stuck",
				// and the two look identical on screen. Printed on a cut and on the lock
				// that follows it, so a dialogue exchange reads as a handful of lines and a
				// strobe reads as exactly that.
				if (m_bMLDebug && m_pMLDebugFile && (sceneCut || justLocked)) {
					fwprintf(m_pMLDebugFile,
						L"SCENE frame=%llu ev=%s same=%d shot=%.1f ref=%.1f med=%.1f hist=%d "
						L"clus=%d anchorPk=%.0f maxPk=%.0f trueMax=%.0f usePk=%.0f band=%d/%d/%d\n",
						(unsigned long long)m_MLDebugFrame, sceneCut ? "cut" : "lock",
						(int)m_bSceneSame, (double)m_MLMeanNitsRaw, (double)m_fSceneMeanRef,
						(double)MedianOf(m_ShotMeanNits, m_ShotHistN), m_ShotHistN, m_nCluster,
						(double)exptm::PqToLinearNits(m_PeakMaxPq), (double)m_fScenePeakMaxNits,
						(double)exptm::PqToLinearNits(m_MLFeatures[0]), (double)m_HableScenePeakNits,
						m_BandPq[0] > 0.0f, m_BandPq[1] > 0.0f, m_BandPq[2] > 0.0f);
					fflush(m_pMLDebugFile);
				}

				// THE PEAK IS A MAXIMUM, NOT A LOCKED AVERAGE.
				//
				// The snap/settle/LOCK discipline is right for the exposure mean â€” a mean
				// that follows content is a pump â€” and it is WRONG for the peak, for two
				// reasons that compound. A scene's peak is not known at its start; it is
				// discovered as the scene plays. And the error is asymmetric: under-estimating
				// the peak slams the top of the range into the clamp, over-estimating costs a
				// little exposure. A locked opening value guarantees the destructive direction
				// whenever the scene opens dark.
				//
				// Measured 2026-10-04: Gladiator II's Paramount logo fades in from black, the
				// anchor locked at 127 nits, the sky arrived seconds later, and the curve went
				// on normalising by a peak that scene had outgrown eight seconds earlier â€” full
				// blowout, every cloud floor gone.
				//
				// So: fast attack, slow release, reset only when a NEW scene is accepted (a
				// held matched angle keeps its predecessor's ceiling, which is exactly the
				// protection that is wanted). Fast attack because a highlight appearing is a
				// clipping emergency; slow release because a single lens flare must not pin
				// the normaliser high for a scene that has moved on.
				const float measPeakNits = exptm::PqToLinearNits(maxPq);
				// AND THE CEILING MUST SEE THE TRUE MAX, NOT THE PERCENTILE.
				//
				// p99.5 is the right statistic for EXPOSURE â€” stable, immune to one lamp â€”
				// and structurally the WRONG one for a highlight ceiling, because excluding
				// the brightest 0.5% excludes exactly the sun, the flare, the specular that
				// defines where the scene actually tops out. Measured 2026-10-04 on the
				// Gladiator II ship scene: usePk=130..289 from p99.5 while the flare sat far
				// above it, so the whole cloud mass was lifted an extra stop into the
				// shoulder's flattest region and the internal detail flattened out â€” the
				// "missing highlight detail" report, and the capture proved it was a LIFT,
				// not a clip (nothing reached 250).
				//
				// The true max is noisy â€” a grain spike is an anecdote â€” so it is debounced:
				// a candidate must be seen on three consecutive frames before it raises the
				// ceiling. A flare repeats; grain does not.
				const float rawMaxNits  = exptm::PqToLinearNits(m_MLFeatures[0]);
				const float measMaxNits = (rawMaxNits > 10.0f && rawMaxNits < 4000.0f)
				                          ? rawMaxNits : measPeakNits;
				const float target = fmaxf(measPeakNits, measMaxNits);

				// THREE GATES, because the first version of this shimmered.
				//
				// This quantity rescales the ENTIRE image, so the rule is different from the
				// one that governs the exposure mean: it may move RARELY and it may move in
				// STEPS, but it may never move continuously. The first cut violated exactly
				// that â€” it decayed every single frame and snapped up whenever grain happened
				// to line up for three frames. A continuous slide punctuated by jumps, on the
				// one number that re-weights every pixel, is precisely "visible shimmer".
				//
				//   margin      a rise must clear 10%. Below that it is not distinguishable
				//               from film grain on a bright sky, which is the noise source
				//               here â€” maxscl is a MAX, so grain shows up in it directly.
				//   persistence five consecutive frames. A flare sustains; a dither spike
				//               does not.
				//   release     once per second, and only then. 4% per tick gives a ~25 s
				//               time constant, which is what lets a long take come back down
				//               after one flare. The point is not the rate, it is that the
				//               other 23 frames of that second change NOTHING â€” between ticks
				//               the curve is bit-identical, so there is nothing to shimmer.
				//
				// Net: the ceiling moves in deliberate >=10% steps, at most a few times a
				// minute, and each step corresponds to a real content change.
				if (sceneCut && !m_bSceneSame) {
					m_fScenePeakMaxNits = target;
					m_fPeakMaxCand = 0.0f;
					m_uPeakMaxStreak = 0;
					m_uPeakDecayTick = 0;
				} else if (target > m_fScenePeakMaxNits * 1.10f) {
					if (target > m_fPeakMaxCand) { m_fPeakMaxCand = target; m_uPeakMaxStreak = 1; }
					else if (++m_uPeakMaxStreak >= 5) {
						m_fScenePeakMaxNits = m_fPeakMaxCand;
						m_fPeakMaxCand = 0.0f;
						m_uPeakMaxStreak = 0;
						m_uPeakDecayTick = 0;
					}
				} else {
					m_fPeakMaxCand = 0.0f;
					m_uPeakMaxStreak = 0;
					// Discrete release: one 4% step per ~24 extractions, nothing between.
					if (++m_uPeakDecayTick >= 24) {
						m_uPeakDecayTick = 0;
						m_fScenePeakMaxNits *= 0.96f;
					}
				}
				// Never below the anchor: the anchor is the scene-stable estimate, the max is
				// the guard against that estimate having been taken too early.
				//
				// The guard MUST be in the gain divisor. Reverted 2026-10-04: moving it out
				// and giving it only the pre-compressor knee blew the highlights completely,
				// because a knee can re-spread content that lands NEAR the ceiling â€” it cannot
				// rescue content aimed FAR above it. The gain error from a flare-excluded peak
				// was ~3.5x; the knee's whole authority is a fraction of the ceiling. There is
				// no local mechanism that substitutes for the global one here.
				m_HableScenePeakNits = fmaxf(exptm::PqToLinearNits(m_PeakMaxPq),
				                             m_fScenePeakMaxNits);

				// LATCH the scene peak.
				//
				// m_HableScenePeakNits is deliberately a fast quantity â€” the running max
				// rises for a flare and decays 4% every second. That is correct for a
				// curve that only divides by it, and catastrophic for one that is SOLVED
				// from it: every tick re-solves g, p and k, and the picture breathes once
				// a second forever. Measured immediately after the toe shipped â€” the toe
				// removed the clamp on k that had been accidentally absorbing those moves,
				// and the constant adjustment appeared the same build.
				//
				// So the peak gets the same treatment the mean and the bands already have:
				// provisional at an accepted cut, then frozen at the lock, which is the
				// first moment it represents the scene rather than its opening frame.
				// Nothing moves it until the next accepted cut.
				if (sceneCut && !m_bSceneSame) {
					m_fScenePeakLockNits = fmaxf(exptm::PqToLinearNits(maxPq),
					                             m_fScenePeakMaxNits);
					memcpy(m_MLQuantilesLocked, m_MLQuantiles, sizeof(m_MLQuantilesLocked));
				} else if (justLocked) {
					m_fScenePeakLockNits = m_HableScenePeakNits;
					// The lock is the first moment the table represents the scene rather
					// than its opening frame, so this is where it is latched too.
					memcpy(m_MLQuantilesLocked, m_MLQuantiles, sizeof(m_MLQuantilesLocked));
				}
				if (m_fScenePeakLockNits <= 0.0f) m_fScenePeakLockNits = m_HableScenePeakNits;

				// DEADBAND RE-LOCK.
				//
				// A scene lock is what stops the curve pumping, but a lock taken at a cut
				// describes the shot's OPENING, and shots evolve: measured on the same
				// frame, GT7 (which tracks) delivered mean 114 while this curve (locked at
				// the cut) delivered 133 â€” brighter than its own target, because the target
				// was solved against a darker moment of the same shot.
				//
				// So a locked scene may re-latch when its level has genuinely departed â€”
				// more than 35% from the locked mean. That is rare and deliberate, a snap
				// rather than a creep; creeping toward the live mean is exactly the pump
				// the lock exists to prevent, and 35% is far outside anything content
				// movement inside a fixed lighting setup produces.
				if (m_SceneLocked && m_fSceneMeanRef > 0.0f) {
					const float dev = fabsf(m_MLMeanNitsRaw - m_fSceneMeanRef) / m_fSceneMeanRef;
					if (dev > 0.35f) {
						m_fSceneMeanRef = m_MLMeanNitsRaw;
						m_fScenePeakLockNits = m_HableScenePeakNits;
						memcpy(m_MLQuantilesLocked, m_MLQuantiles, sizeof(m_MLQuantilesLocked));
					}
				}

				// Solve AFTER the guarded peak exists and BEFORE anything reads the
				// parameters. The ordering is the whole design: the solver consumes
				// m_HableScenePeakNits, m_BandPq and m_fSceneMeanRef â€” quantities only
				// this block may move â€” so the curve cannot respond to anything the cut
				// detector and the scene lock have not already approved. Solving earlier
				// made it read the previous frame's peak; solving anywhere else would
				// hand a per-frame statistic to a function that rescales every pixel.
				SolveDynamicAutoCurve();

				// AUTO EXPOSURE. Solved here because m_PeakAvgPq snaps at cuts, settles
				// briefly and then LOCKS â€” exactly the cadence at which an exposure
				// change is tolerable. Per-frame it would be auto-gain; per-title it
				// would need a hand dial, which is what this replaces.
				//
				// gain = 2.2*refWhite/peak, and below the shoulder the curve is
				// identity, so the delivered average is gain*srcAvg/sdrNits in linear.
				// Solving "delivered average encodes to T" for refWhite gives the form
				// below. Validated before writing it: T=0.42 predicts ~200 for a 33-nit
				// indoor scene average (the title that needed 200 by hand) and ~66 for a
				// 100-nit outdoor one (Everest, tuned to 80 by hand).
				// m_MeanNits*, NOT PqToLinearNits(m_PeakAvgPq): the mean of PQ codes
				// decodes to a fraction of a nit, so the solver built on it never passed
				// its own >1 nit guard and silently did nothing. The extractor now
				// averages in nits over the content rows.
				if (m_bAutoRefWhite && m_fCurvePeakNits > 10.0f && m_iSDRDisplayNits > 0) {
					// THE CURRENT SCENE, not the title's brightest. This used to divide by
					// a running MAX of the scene mean over the title. That is monotone â€” it
					// only ever grows and never resets mid-title â€” so every brighter scene
					// ticked srcAvg up and every later scene ticked refWhite DOWN to match
					// the title's single brightest moment. Measured 2026-10-02 on the user's
					// clip: refWhite marched 107.7 -> 90 -> 40 (its floor) while the scene
					// means swung 2.4..43 nits, and the picture "just stayed dim altogether"
					// and got dimmer as the title ran. The ratchet was added to stop
					// night->noon pumping, but it did that by making exposure scene-blind â€”
					// the exact opposite of the relative behaviour asked for.
					//
					// Now that the cut detector fires and the whole exposure chain SNAPS on
					// the cut (see m_bSceneCut), a per-scene mean changes exposure only at
					// shot boundaries, instantly, and LOCKS within a shot (m_MeanNitsSmooth
					// does not move while m_SceneLocked) â€” so there is nothing left to pump.
					// The night->noon case the max was protecting against is now handled
					// correctly: the dark shot snaps to the dark shot's exposure. The
					// shoulder ceiling below still bounds how far a dark scene may climb, so
					// the "dark interior loses its highlights" regression the max was
					// originally dodging stays dodged â€” by the ceiling, which is the right
					// tool for it, not by blinding the solver to the scene.
					if (m_MeanNitsSmooth > m_MeanNitsMax) {
						m_MeanNitsMax = m_MeanNitsSmooth;   // kept for the log/fallback only
					}
					// The SCENE REFERENCE, not this shot's measurement. m_fSceneMeanRef is
					// the output of decideScene(): it snaps when the light genuinely changes
					// and holds at the ensemble median when the cut is another angle on the
					// light it already knows. Reading m_MeanNitsSmooth here instead would
					// re-expose on every cut â€” which at the 0.7 s shot lengths measured in
					// this clip is a strobe, not an adaptation.
					const float srcAvg = (m_fSceneMeanRef > 0.0f) ? m_fSceneMeanRef
					                                              : m_MeanNitsSmooth;
					if (srcAvg > 1.0f) {
						float want = powf(m_fRefWhiteTarget, 2.2f) * (float)m_iSDRDisplayNits
						             * m_fCurvePeakNits / (2.2f * srcAvg);
						// HARD CEILING FROM THE SHOULDER, not an arbitrary number.
						// refWhite IS the shoulder workload (2.2*refWhite/sdrNits), and the
						// shoulder only reaches Gt7Reach(alpha) x the ceiling before the
						// soft clamp flattens everything above. A solver free to demand
						// 240 on a dark scene therefore guarantees blown highlights --
						// observed, on Everest, as refW=240 and pure-white peaks. The
						// ceiling is whatever the current reach can actually carry.
						const float maxRef = Gt7Reach(m_fHdrGt7Alpha) * (float)m_iSDRDisplayNits / 2.2f;
						want = fminf(want, maxRef);
						// And a floor/ceiling for the pathological cases (black leader,
						// bogus metadata) that no formula should be allowed to answer.
						want = std::clamp(want, 40.0f, 240.0f);
						// Slew-limit the steady state, NEVER an accepted scene change. The
						// Â±33%/frame band exists so exposure cannot hunt between adjacent
						// frames; when the scene decision says the LIGHT changed, every
						// input has already jumped in one step and a limit there does not
						// stop hunting â€” it just delays the correct answer by two or three
						// frames, which is a visible climb. A held cut needs no bypass: the
						// reference did not move, so `want` barely moves either.
						if (m_fRefWhiteAuto > 0.0f && !(sceneCut && !m_bSceneSame)) {
							want = std::clamp(want, 0.75f * m_fRefWhiteAuto, 1.333f * m_fRefWhiteAuto);
						}
						if (fabsf(want - m_fRefWhiteAuto) > 0.5f) {
							m_fRefWhiteAuto = want;
							SetShaderLuminanceParams(true);   // driven by a per-frame measurement
						}
					}
				}

				const float chg = m_HableScenePeakNits - m_HableScenePeakApplied;
				if (m_HableScenePeakApplied < 0.0f || chg > 1.0f || chg < -1.0f) {
					m_HableScenePeakApplied = m_HableScenePeakNits;
					SetShaderLuminanceParams(true);   // per-frame push; the cbuffer is
					                              // otherwise only sent on settings changes
					// Logged on PUSH so the filter can be watched: filt_pq is what the
					// curve normalises by, raw is the frame's own measurement, and mix
					// is the hysteresis coefficient â€” 0 = filtered, 1 = jumped.
					if (m_bMLDebug && m_pMLDebugFile) {
						fwprintf(m_pMLDebugFile,
							L"HABLE_PEAK frame=%llu raw_pq=%.4f avg_pq=%.4f filt_pq=%.4f applied_nits=%.1f delta=%.4f zones=%.2f meanD=%.4f\n",
							(unsigned long long)m_MLDebugFrame, (double)maxPq, (double)avgPq,
							(double)m_PeakMaxPq, (double)m_HableScenePeakNits, (double)delta,
							(double)m_ZoneChangeFrac, (double)meanD);
						fflush(m_pMLDebugFile);
					}
				}

			}
		}
	}

	CheckPointer(m_TexSrcVideo.pTexture, E_FAIL);
	CheckPointer(m_pDXGISwapChain1, E_FAIL);

	if (field) {
		m_FieldDrawn = field;
	}

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::Render() : GetBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}

	uint64_t tick1 = GetPreciseTick();
	LoadBegin();   // 2.112.0

	if (!m_windowRect.IsRectEmpty()) {
		// fill the BackBuffer with black
		ID3D11RenderTargetView* pRenderTargetView;
		if (S_OK == m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView)) {
			const FLOAT ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			m_pDeviceContext->ClearRenderTargetView(pRenderTargetView, ClearColor);
			pRenderTargetView->Release();
		}
	}

	if (m_pDXGISwapChain4) {
		if (m_Dovi.bValid) {
			if (!m_hdr10.bValid && m_lastHdr10.bValid) {
				m_hdr10.bValid = true;
				m_hdr10.hdr10 = m_lastHdr10.hdr10;
			}

			if (m_hdr10.bValid) {
				if (m_DoviMaxMasteringLuminance > m_hdr10.hdr10.MaxMasteringLuminance) {
					m_hdr10.hdr10.MaxMasteringLuminance = m_DoviMaxMasteringLuminance;
				}
				if (m_DoviMinMasteringLuminance && m_DoviMinMasteringLuminance != m_hdr10.hdr10.MinMasteringLuminance) {
					m_hdr10.hdr10.MinMasteringLuminance = m_DoviMinMasteringLuminance;
				}
				if (m_DoviMaxContentLightLevel && m_DoviMaxContentLightLevel != m_hdr10.hdr10.MaxContentLightLevel) {
					m_hdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
				}
				if (m_DoviMaxFrameAverageLightLevel && m_DoviMaxFrameAverageLightLevel != m_hdr10.hdr10.MaxFrameAverageLightLevel) {
					m_hdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
				}
			}
		}

		const DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
		if (m_currentSwapChainColorSpace != colorSpace) {
			UINT colorSpaceSupport = 0;
			if (SUCCEEDED(m_pDXGISwapChain4->CheckColorSpaceSupport(colorSpace, &colorSpaceSupport))
					&& (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
				hr = m_pDXGISwapChain4->SetColorSpace1(colorSpace);
				DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetColorSpace1() failed with error {}", HR2Str(hr));
				if (SUCCEEDED(hr)) {
					m_currentSwapChainColorSpace = colorSpace;

					if (!m_bVPUseRTXVideoHDR) {
						if (m_hdr10.bValid) {
							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_hdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(hdr) failed with error {}", HR2Str(hr));
							}

							m_lastHdr10 = m_hdr10;
							UpdateStatsStatic();
						} else if (m_lastHdr10.bValid) {
							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_lastHdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(lastHdr) failed with error {}", HR2Str(hr));
							}
						} else {
							m_lastHdr10.bValid = true;

							m_lastHdr10.hdr10.RedPrimary[0] = 34000; // Display P3 primaries
							m_lastHdr10.hdr10.RedPrimary[1] = 16000;
							m_lastHdr10.hdr10.GreenPrimary[0] = 13250;
							m_lastHdr10.hdr10.GreenPrimary[1] = 34500;
							m_lastHdr10.hdr10.BluePrimary[0] = 7500;
							m_lastHdr10.hdr10.BluePrimary[1] = 3000;
							m_lastHdr10.hdr10.WhitePoint[0] = 15635;
							m_lastHdr10.hdr10.WhitePoint[1] = 16450;
							m_lastHdr10.hdr10.MaxMasteringLuminance = m_DoviMaxMasteringLuminance ? m_DoviMaxMasteringLuminance : 1000; // 1000 nits
							m_lastHdr10.hdr10.MinMasteringLuminance = m_DoviMinMasteringLuminance ? m_DoviMinMasteringLuminance : 50;   // 0.005 nits
							if (m_DoviMaxContentLightLevel) {
								m_hdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
							}
							if (m_DoviMaxFrameAverageLightLevel) {
								m_hdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
							}

							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_lastHdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(Display P3 standard) failed with error {}", HR2Str(hr));
							}

							UpdateStatsStatic();
						}
					}
				}
			}
		} else if (m_currentSwapChainColorSpace == colorSpace && m_hdr10.bValid) {
			if (memcmp(&m_hdr10.hdr10, &m_lastHdr10.hdr10, sizeof(m_hdr10.hdr10)) != 0) {
				if (m_bHdrPassthrough) {
					hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_hdr10.hdr10);
					DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(hdr) failed with error {}", HR2Str(hr));
				}

				m_lastHdr10 = m_hdr10;
				UpdateStatsStatic();
			}
		}

		if (m_bHdrLocalToneMapping && m_currentSwapChainColorSpace == colorSpace) {
			if (m_DoviExtensionMetadata.L1.present) {
				SetHDR10ShaderParams(m_DoviExtensionMetadata.L1.min_pq, m_DoviExtensionMetadata.L1.max_pq,
									 m_DoviExtensionMetadata.L1.max_pq, m_DoviExtensionMetadata.L1.avg_pq,
									 m_iHdrDisplayMaxNits, m_iHdrLocalToneMappingType == 5 ? 6 : m_iHdrLocalToneMappingType);
			} else if (m_lastHdr10.bValid) {
				SetHDR10ShaderParams(m_lastHdr10.hdr10.MinMasteringLuminance, m_lastHdr10.hdr10.MaxMasteringLuminance,
									 m_lastHdr10.hdr10.MaxContentLightLevel, m_lastHdr10.hdr10.MaxFrameAverageLightLevel,
									 m_iHdrDisplayMaxNits, m_iHdrLocalToneMappingType);
			}
		}

		}

	ReadView();          // 2.105.0
	LutGammaUpdate();    // 2.244.6
	m_ClipGuard.SetDbleCut(m_view.magic == 0x56574543 && (m_view.dbleCut == 1 || m_view.dbleCut == 2) && !CapOld(), m_view.dbleLead, m_view.dbleBack);   // 2.169.0: DBLE off at cuts (files only)
	if (m_view.dbleDark >= 2000) m_ClipGuard.SetDbleDarkAvg(m_view.magic == 0x56574543 && !CapOld(), m_view.dbleDark - 2000);   // 2.242.0: the TITAN by the average (2000 + average x10)
	else m_ClipGuard.SetDbleDark(m_view.magic == 0x56574543 && m_view.dbleDark > 0 && !CapOld(), m_view.dbleDark % 1000);   // 2.171.0: DBLE only in dark scenes (files only)
	m_ClipGuard.SetEbl(m_view.magic == 0x56574543 && (m_view.dbleCut == 2 || m_view.dbleDark >= 1000));   // 2.201.0: the Valerion's EBL (dbleCut 2, dbleDark 1000 + level)
	m_ClipGuard.SetSubIgnore(SubIgnore());   // 2.253.0: Ignore subtitles
	ApplyAnamorphic();
	if (!m_renderRect.IsRectEmpty()) {
		hr = Process(pBackBuffer, (m_view.lens100 > 101 || m_s3dShown != 0) ? m_srcRectAna : m_srcRect, m_videoRect, m_FieldDrawn == 2);   // 2.139.0: or one eye of a 3D film
	}

	if (!m_pPSHalfOUtoInterlace) {
		DrawSubtitles(pBackBuffer);
	}

	if (m_bShowStats) {
		hr = DrawStats(pBackBuffer);
	}

	if (m_ClipGuard.Ready() && (m_ClipGuard.OverlayVisible() || m_ClipGuard.InfoVisible() || m_ClipGuard.ShowViewNote() || m_ClipGuard.HasLogNote())) {
		DrawClipGuardOverlay(pBackBuffer);
	}

	// F11 in ClipGuard.exe: save the log and a screenshot of this frame.
	if (m_ClipGuard.Ready() && m_ClipGuard.LogPending()) {
		m_ClipGuard.SaveLog(pBackBuffer);
	}

	if (m_bAlphaBitmapEnable) {
		D3D11_TEXTURE2D_DESC desc;
		pBackBuffer->GetDesc(&desc);
		D3D11_VIEWPORT VP = {
			m_AlphaBitmapNRectDest.left * desc.Width,
			m_AlphaBitmapNRectDest.top * desc.Height,
			(m_AlphaBitmapNRectDest.right - m_AlphaBitmapNRectDest.left) * desc.Width,
			(m_AlphaBitmapNRectDest.bottom - m_AlphaBitmapNRectDest.top) * desc.Height,
			0.0f,
			1.0f
		};
		hr = AlphaBlt(m_TexAlphaBitmap.pShaderResource, pBackBuffer,
			m_pAlphaBitmapVertex, &VP,
			m_pSamplerLinear);
	}

#if 0
	{ // Tearing test (very non-optimal implementation, use only for tests)
		static int nTearingPos = 0;

		ID3D11RenderTargetView* pRenderTargetView;
		if (S_OK == m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView)) {
			CD3D11Rectangle d3d11rect;
			HRESULT hr2 = d3d11rect.InitDeviceObjects(m_pDevice, m_pDeviceContext);

			const SIZE szWindow = m_windowRect.Size();
			RECT rcTearing;

			rcTearing.left = nTearingPos;
			rcTearing.top = 0;
			rcTearing.right = rcTearing.left + 4;
			rcTearing.bottom = szWindow.cy;
			hr2 = d3d11rect.Set(rcTearing, szWindow, D3DCOLOR_XRGB(255, 0, 0));
			hr2 = d3d11rect.Draw(pRenderTargetView, szWindow);

			rcTearing.left = (rcTearing.right + 15) % szWindow.cx;
			rcTearing.right = rcTearing.left + 4;
			hr2 = d3d11rect.Set(rcTearing, szWindow, D3DCOLOR_XRGB(255, 0, 0));
			hr2 = d3d11rect.Draw(pRenderTargetView, szWindow);

			pRenderTargetView->Release();
			d3d11rect.InvalidateDeviceObjects();

			nTearingPos = (nTearingPos + 7) % szWindow.cx;
		}
	}
#endif

	DrawGeometry(pBackBuffer);   // 2.105.0: the screen's 12-point geometry, last (everything on it is fitted)
	DrawCA(pBackBuffer);   // 2.157.0: the lens's colour fringe, on the finished screen

	LoadEnd();   // 2.112.0
	LaserUpdate(frameStartTime);   // 2.164.0
	uint64_t tick3 = GetPreciseTick();
	m_RenderStats.paintticks = tick3 - tick1;

	// 2.141.0 (test): RIFE 24p -> 48p. The picture in between the last frame and this one is shown
	// on this frame's first refresh, this frame on its second (the frame lock aims a refresh later
	// to leave RIFE its time).
	bool rifeMid = false;
	m_rifeAim = field == 1 && RifeWanted();
	if (m_rifeAim) {
		rifeMid = RifePrepare(pBackBuffer, frameStartTime);
	}
	else {
		RifeReset();
		// 2.148.0: RIFE turned off: the frame latency back to what it was
		if (m_rifeLat != 0 && !(m_view.magic == 0x56574543 && m_view.rife >= 1)) {
			CComQIPtr<IDXGIDevice1> dxgi1(m_pDevice);
			if (dxgi1) dxgi1->SetMaximumFrameLatency(m_rifeLatBefore);
			m_pFilter->LogLine("renderer: RIFE off: frame latency back to %u", m_rifeLatBefore);
			m_rifeLat = 0;
		}
	}

	if (m_bVBlankBeforePresent && m_pDXGIOutput) {
		hr = m_pDXGIOutput->WaitForVBlank();
		DLogIf(FAILED(hr), L"WaitForVBlank failed with error {}", HR2Str(hr));
	}

	// 2.136.0: frame lock (file playback), else the old timing
	const uint64_t tickW = GetPreciseTick();
	const bool locked = FrameLockWait(frameStartTime, field);
	const uint64_t tickP = GetPreciseTick();
	if (!locked && m_bAdjustPresentTime) {
		SyncFrameToStreamTime(frameStartTime);
	}

	g_bPresent = true;
	// 2.244.16: a refresh taken back while the frame before still has its second one to come: this frame's made picture is left out and the
	// frame itself shown there. Before, both queued up behind it and everything after came a refresh late (not for capture: as before).
	const bool noRoom = rifeMid && locked && m_flEvent == 2 && m_flTwo && !LatencyLive();
	const bool showMid = rifeMid && locked && m_flN == 2 && !noRoom;
	if (showMid) {
		if (m_rifeOut8) RifeOut8Draw(pBackBuffer);   // 2.182.0: 8-bit output: dithered across
		else m_pDeviceContext->CopyResource(pBackBuffer, m_rifeMid);
		hr = m_pDXGISwapChain1->Present(1, 0);   // the picture in between: this refresh
		CComPtr<ID3D11Texture2D> pNext;
		if (SUCCEEDED(hr) && SUCCEEDED(m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pNext)))) {
			m_pDeviceContext->CopyResource(pNext, m_rifeTex[m_rifeCur]);
			hr = m_pDXGISwapChain1->Present(1, 0);   // this frame: the next refresh
		}
		m_rifeMade++;
	} else {
		if (noRoom) m_rifeLeft++;   // 2.244.16: on purpose, not counted as "not shown"
		else if (rifeMid) m_rifeNot++;
		hr = m_pDXGISwapChain1->Present(1, 0);
	}
	g_bPresent = false;
	DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : Present() failed with error {}", HR2Str(hr));
	if (m_flUsed && field == 1 && m_flTarget) {   // 2.136.2: the frame lock's record of this frame
		LARGE_INTEGER qp; QueryPerformanceCounter(&qp);
		m_ClipGuard.AddPresent(qp.QuadPart, m_flTarget, m_flEvent);
		if (m_dpOn && locked) FrameTimingLog(m_flTarget + (showMid || noRoom ? (LONGLONG)m_flPeriod : 0), showMid);   // 2.244.9
	}

	m_RenderStats.presentticks = GetPreciseTick() - tick3;
	if (field == 1 && m_skRun) {   // 2.244.17
		if (m_skRun > 1) { char t[100]; sprintf_s(t, "FRAME SKIPPED: and the %u right after it", m_skRun - 1); LaserLogLine(t); }
		m_skRun = 0;
	}
	if (field == 1) {   // 2.244.16: this frame, for the skip log's "the frame before it"
		const double k = 1000.0 / (double)GetPreciseTicksPerSecondI();
		const uint64_t end = GetPreciseTick();
		m_flTwo = showMid;
		m_skDraw = (double)(m_RenderStats.copyticks + (tickW - tick1)) * k;
		m_skWait = (double)(tickP - tickW) * k;
		m_skShow = (double)(end - tickP) * k;
		m_skRife = !m_rifeAim ? 0 : showMid ? 1 : noRoom ? 2 : 3;
		m_skShare0 = m_skShare1; m_skShare1 = m_dpOn ? m_dpShownShare : 1.0f;
	}

	if (hr == DXGI_ERROR_INVALID_CALL && m_pFilter->m_bIsD3DFullscreen) {
		InitSwapChain(false);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::FillBlack()
{
	CheckPointer(m_pDXGISwapChain1, E_ABORT);

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FillBlack() : GetBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}

	ID3D11RenderTargetView* pRenderTargetView;
	hr = m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FillBlack() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	const FLOAT ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	m_pDeviceContext->ClearRenderTargetView(pRenderTargetView, ClearColor);
	pRenderTargetView->Release();

	if (m_bShowStats) {
		hr = DrawStats(pBackBuffer);
	}

	if (m_bAlphaBitmapEnable) {
		D3D11_TEXTURE2D_DESC desc;
		pBackBuffer->GetDesc(&desc);
		D3D11_VIEWPORT VP = {
			m_AlphaBitmapNRectDest.left * desc.Width,
			m_AlphaBitmapNRectDest.top * desc.Height,
			(m_AlphaBitmapNRectDest.right - m_AlphaBitmapNRectDest.left) * desc.Width,
			(m_AlphaBitmapNRectDest.bottom - m_AlphaBitmapNRectDest.top) * desc.Height,
			0.0f,
			1.0f
		};
		hr = AlphaBlt(m_TexAlphaBitmap.pShaderResource, pBackBuffer,
			m_pAlphaBitmapVertex, &VP,
			m_pSamplerLinear);
	}

	g_bPresent = true;
	hr = m_pDXGISwapChain1->Present(1, 0);
	g_bPresent = false;
	DLogIf(FAILED(hr), L"CDX11VideoProcessor::FillBlack() : Present() failed with error {}", HR2Str(hr));

	if (hr == DXGI_ERROR_INVALID_CALL && m_pFilter->m_bIsD3DFullscreen) {
		InitSwapChain(false);
	}

	return hr;
}

void CDX11VideoProcessor::UpdateTexures()
{
	if (!m_srcWidth || !m_srcHeight) {
		return;
	}

	// TODO: try making w and h a multiple of 128.
	HRESULT hr = S_OK;

	if (m_D3D11VP.IsReady()) {
		if (m_bVPScaling) {
			CSize texsize = m_videoRect.Size();
			hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, texsize.cx, texsize.cy, Tex2D_DefaultShaderRTarget);
			if (FAILED(hr)) {
				hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
			}
		} else {
			hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
		}
	}
	else {
		hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_InternalTexFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
	}
}

void CDX11VideoProcessor::UpdatePostScaleTexures()
{
	const bool needDither =
		(m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM && m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM
		|| m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM && m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);

	m_bDitherActive = (m_bUseDither && needDither && m_TexDither.pTexture);
	// A loaded calibration LUT forces the final pass even with dithering off â€”
	// it is the last display-referred stage and nothing else can host it.
	m_bFinalPass = m_bDitherActive || m_bCubeLutEnabled || OutGammaActive();   // 2.88.1: or an output gamma; 2.254.0: or Output as HDR (test)
	if (m_bFinalPass) {
		m_pPSFinalPass.Release();
		m_bFinalPass = SUCCEEDED(CreatePShaderFromResource(
			&m_pPSFinalPass,
			(m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? IDF_PS_11_FINAL_PASS_10 : IDF_PS_11_FINAL_PASS
		));
	}

	const UINT numPostScaleSteps = GetPostScaleSteps();
	HRESULT hr = m_TexsPostScale.CheckCreate(m_pDevice, m_InternalTexFmt, m_windowRect.Width(), m_windowRect.Height(), numPostScaleSteps);
	//UpdateStatsPostProc();
}

void CDX11VideoProcessor::UpdateUpscalingShaders()
{
	m_pShaderUpscaleX.Release();
	m_pShaderUpscaleY.Release();

	if (m_iUpscaling != UPSCALE_Nearest) {
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleX, s_Upscaling11ResIDs[m_iUpscaling].shaderX));
		if (m_iUpscaling == UPSCALE_Jinc2) {
			m_pShaderUpscaleY = m_pShaderUpscaleX;
		} else {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleY, s_Upscaling11ResIDs[m_iUpscaling].shaderY));
		}
	}

	UpdateScalingStrings();
}

void CDX11VideoProcessor::UpdateDownscalingShaders()
{
	m_pShaderDownscaleX.Release();
	m_pShaderDownscaleY.Release();

	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderDownscaleX, s_Downscaling11ResIDs[m_iDownscaling].shaderX));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderDownscaleY, s_Downscaling11ResIDs[m_iDownscaling].shaderY));

	UpdateScalingStrings();
}

HRESULT CDX11VideoProcessor::UpdateConvertColorShader()
{
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();
	ID3DBlob* pShaderCode = nullptr;

	int convertType = (m_bConvertToSdr && !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping))) ? SHADER_CONVERT_TO_SDR
		: (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) ? SHADER_CONVERT_TO_PQ
		: SHADER_CONVERT_NONE;

	// On the shader-conversion path (no hardware VP â€” e.g. P210 10-bit 4:2:2,
	// which has no D3D11 VP input format) the generated TO_SDR converter runs
	// upstream's fixed curve and NONE of the fork's dials reach it: measured
	// 2026-10-24, every [SHADER-CB] push landed in a buffer nothing sampled.
	// Leave the HDR transfer in the converter output and let the correction
	// pass â€” the fork's curve stack, same constant buffer the VP path uses â€”
	// do the tone mapping. Chroma upsampling (KrigBilateral 4:2:2) stays in the
	// converter, where it belongs.
	{
		const bool bHdrSrc = SrcIsPq()
			|| m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG;
		const bool bToSdrIntent = m_bConvertToSdr
			&& !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping));
		if (!m_D3D11VP.IsReady() && bHdrSrc && bToSdrIntent) {
			convertType = SHADER_CONVERT_NONE;
		}
	}

	MediaSideDataDOVIMetadata* pDOVIMetadata = m_Dovi.bValid ? &m_Dovi.msd : nullptr;

	// a BT.2020 picture that isn't tone mapped here keeps its colours when Output gamut is BT.2020 (the converter turned it into
	// BT.709, and Gamut2020Step, seeing a BT.2020 source, didn't turn it back: BT.709 numbers went into the BT.2020 LUT, skin 1.6 x too colourful).
	// HLG left for the correction pass (above) stays untouched whatever the gamut: that pass reads BT.2020 HLG and converts by itself. The converter
	// only changes primaries it is told are BT.2020. PQ and Dolby Vision never took that step.
	DXVA2_ExtendedFormat convExFmt = m_srcExFmt;
	if (convExFmt.VideoPrimaries == MFVideoPrimaries_BT2020 && !pDOVIMetadata && convertType == SHADER_CONVERT_NONE && !SrcIsPq()) {
		const bool hlgLater = m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG && m_bConvertToSdr;
		if (hlgLater || m_iOutputGamut == 1) convExFmt.VideoPrimaries = MFVideoPrimaries_BT709;
	}

	HRESULT hr = GetShaderConvertColor(true,
		m_srcWidth,
		m_TexSrcVideo.desc.Width, m_TexSrcVideo.desc.Height,
		m_srcRect, m_srcParams, convExFmt, pDOVIMetadata,
		m_iChromaScaling, convertType, false,
		&pShaderCode, m_Dovi.bValid && m_Dovi.bFel);
	if (S_OK == hr) {
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPSConvertColor);
		pShaderCode->Release();
	}

	if (m_bInterlaced && m_srcParams.Subsampling == 420 && m_srcParams.pDX11Planes) {
		hr = GetShaderConvertColor(true,
			m_srcWidth,
			m_TexSrcVideo.desc.Width, m_TexSrcVideo.desc.Height,
			m_srcRect, m_srcParams, convExFmt, pDOVIMetadata,
			m_iChromaScaling, convertType, true,
			&pShaderCode, m_Dovi.bValid && m_Dovi.bFel);
		if (S_OK == hr) {
			hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPSConvertColorDeint);
			pShaderCode->Release();
		}
	}

	if (FAILED(hr)) {
		ASSERT(0);
		UINT resid = 0;
		if (m_srcParams.cformat == CF_YUY2) {
			resid = IDF_PS_11_CONVERT_YUY2;
		}
		else if (m_srcParams.pDX11Planes) {
			if (m_srcParams.pDX11Planes->FmtPlane3) {
				if (m_srcParams.cformat == CF_YV12 || m_srcParams.cformat == CF_YV16 || m_srcParams.cformat == CF_YV24) {
					resid = IDF_PS_11_CONVERT_PLANAR_YV;
				} else {
					resid = IDF_PS_11_CONVERT_PLANAR;
				}
			} else {
				resid = IDF_PS_11_CONVERT_BIPLANAR;
			}
		}
		else {
			resid = IDF_PS_11_CONVERT_COLOR;
		}
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSConvertColor, resid));

		return S_FALSE;
	}

	return hr;
}

void CDX11VideoProcessor::UpdateBitmapShader()
{
	if (m_bHdrDisplayModeEnabled
			&& (SourceIsHDR() || m_bVPUseRTXVideoHDR)) {
		UINT resid;
		float SDR_peak_lum;
		switch (m_iHdrOsdBrightness) {
		default:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ;
			SDR_peak_lum = 100;
			break;
		case 1:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ1;
			SDR_peak_lum = 50;
			break;
		case 2:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ2;
			SDR_peak_lum = 30;
			break;
		}
		m_pPS_BitmapToFrame.Release();
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_BitmapToFrame, resid));
		m_dwStatsTextColor = TransferPQ(D3DCOLOR_XRGB(255, 255, 255), SDR_peak_lum);
	}
	else {
		m_pPS_BitmapToFrame = m_pPS_Simple;
		m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);
	}
}

HRESULT CDX11VideoProcessor::D3D11VPPass(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second)
{
	HRESULT hr = m_D3D11VP.SetRectangles(srcRect, dstRect);

	hr = m_D3D11VP.Process(pRenderTarget, m_SampleFormat, second);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::ProcessD3D11() : m_D3D11VP.Process() failed with error {}", HR2Str(hr));
	}

	return hr;
}

// 2.111.0: JointBilateral / CfL chroma upsampling. The chroma is upscaled to the luma's size
// here, guided by the luma; the converter (Shaders.cpp, texCG at t4) then reads it 1:1.
void CDX11VideoProcessor::ReleaseChromaGuided()
{
	for (auto& p : m_pPSCg) p.Release();
	m_cgKey = -1;
	m_cgLR1.Release(); m_cgLR2.Release(); m_cgUp.Release(); m_cgOut.Release();
	m_cgResult = nullptr;
}

HRESULT CDX11VideoProcessor::ChromaGuidedPass()
{
	m_cgResult = nullptr;
	const int cs = m_iChromaScaling;
	const int sub = m_srcParams.Subsampling;
	if ((cs != CHROMA_JointBilateral && cs != CHROMA_CfL) || (sub != 420 && sub != 422) || !m_srcParams.pDX11Planes) return S_FALSE;
	const bool planar = m_srcParams.pDX11Planes->FmtPlane3 != DXGI_FORMAT_UNKNOWN;
	if (!planar && m_srcParams.pDX11Planes->FmtPlane2 == DXGI_FORMAT_UNKNOWN) return S_FALSE;
	const bool swap = planar && (m_srcParams.cformat == CF_YV12 || m_srcParams.cformat == CF_YV16 || m_srcParams.cformat == CF_YV24);
	const int key = (planar ? 1 : 0) | (swap ? 2 : 0);
	if (key != m_cgKey || !m_pPSCg[0]) {
		for (auto& p : m_pPSCg) p.Release();
		m_cgKey = key;
		const D3D_SHADER_MACRO defs[] = { { "CG_PLANAR", planar ? "1" : "0" }, { "CG_SWAPUV", swap ? "1" : "0" }, { nullptr, nullptr } };
		const char* srcs[5] = { kCgLR1, kCgLR2, kCgJB, kCgCfL, kCgSmooth };
		for (int i = 0; i < 5; i++) {
			CComPtr<ID3DBlob> b;
			if (FAILED(CompileShader(std::string(kCgCommon) + srcs[i], defs, "ps_4_0", &b)) || !b
				|| FAILED(m_pDevice->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pPSCg[i]))) {
				DLog(L"ChromaGuidedPass(): shader {} failed", i);
				for (auto& p : m_pPSCg) p.Release();
				return E_FAIL;
			}
		}
	}
	const UINT lw = m_TexSrcVideo.desc.Width, lh = m_TexSrcVideo.desc.Height;
	const UINT cw = (lw + 1) / 2, ch = sub == 420 ? (lh + 1) / 2 : lh;
	// 2.247.0: the colour in whole numbers (was 16-bit float): a card may round down when it writes float, so Cb and Cr came out a sliver low,
	// once per pass: red and blue about 1% low, green high. UNORM rounds to the nearest.
	if (FAILED(m_cgLR1.CheckCreate(m_pDevice, DXGI_FORMAT_R16_FLOAT, cw, lh, Tex2D_DefaultShaderRTarget))
		|| FAILED(m_cgLR2.CheckCreate(m_pDevice, DXGI_FORMAT_R16_FLOAT, cw, ch, Tex2D_DefaultShaderRTarget))
		|| FAILED(m_cgUp.CheckCreate(m_pDevice, DXGI_FORMAT_R16G16_UNORM, lw, lh, Tex2D_DefaultShaderRTarget))
		|| (cs == CHROMA_CfL && FAILED(m_cgOut.CheckCreate(m_pDevice, DXGI_FORMAT_R16G16_UNORM, lw, lh, Tex2D_DefaultShaderRTarget)))) {
		return E_FAIL;
	}
	ID3D11ShaderResourceView* planes[3] = { m_TexSrcVideo.pShaderResource, m_TexSrcVideo.pShaderResource2, m_TexSrcVideo.pShaderResource3 };
	const UINT Stride = sizeof(VERTEX), Offset = 0;
	auto run = [&](ID3D11PixelShader* ps, Tex2D_t& rt, ID3D11ShaderResourceView* in) -> HRESULT {
		CComPtr<ID3D11RenderTargetView> rtv;
		HRESULT hr = m_pDevice->CreateRenderTargetView(rt.pTexture, nullptr, &rtv);
		if (FAILED(hr)) return hr;
		D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)rt.desc.Width, (FLOAT)rt.desc.Height, 0.0f, 1.0f };
		ID3D11ShaderResourceView* none[4] = {};
		m_pDeviceContext->PSSetShaderResources(0, 4, none);
		m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
		m_pDeviceContext->OMSetRenderTargets(1, &rtv.p, nullptr);
		m_pDeviceContext->RSSetViewports(1, &vp);
		m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
		m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
		m_pDeviceContext->PSSetShader(ps, nullptr, 0);
		m_pDeviceContext->PSSetShaderResources(0, 3, planes);
		m_pDeviceContext->PSSetShaderResources(3, 1, &in);
		m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		m_pDeviceContext->IASetVertexBuffers(0, 1, &m_PSConvColorData.pVertexBuffer, &Stride, &Offset);
		m_pDeviceContext->Draw(4, 0);
		m_pDeviceContext->PSSetShaderResources(0, 4, none);
		m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
		return S_OK;
	};
	HRESULT hr = run(m_pPSCg[0], m_cgLR1, nullptr);
	if (SUCCEEDED(hr)) hr = run(m_pPSCg[1], m_cgLR2, m_cgLR1.pShaderResource);
	if (cs == CHROMA_JointBilateral) {
		if (SUCCEEDED(hr)) hr = run(m_pPSCg[2], m_cgUp, m_cgLR2.pShaderResource);
		if (SUCCEEDED(hr)) m_cgResult = m_cgUp.pShaderResource;
	} else {
		if (SUCCEEDED(hr)) hr = run(m_pPSCg[3], m_cgUp, m_cgLR2.pShaderResource);
		if (SUCCEEDED(hr)) hr = run(m_pPSCg[4], m_cgOut, m_cgUp.pShaderResource);
		if (SUCCEEDED(hr)) m_cgResult = m_cgOut.pShaderResource;
	}
	return hr;
}

HRESULT CDX11VideoProcessor::ConvertColorPass(ID3D11Texture2D* pRenderTarget)
{
	// 2.111.0: JointBilateral / CfL chroma first (no-op otherwise). If its passes fail, fall
	// back to Catmull-Rom (the converter was built to read their result, so it is rebuilt).
	if (FAILED(ChromaGuidedPass())) {
		m_cgFailed = true;
		m_iChromaScaling = CHROMA_CatmullRom;
		UpdateConvertColorShader();
	}

	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"ConvertColorPass() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	D3D11_VIEWPORT VP;
	VP.TopLeftX = 0;
	VP.TopLeftY = 0;
	VP.Width = (FLOAT)m_TexConvertOutput.desc.Width;
	VP.Height = (FLOAT)m_TexConvertOutput.desc.Height;
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	const UINT Stride = sizeof(VERTEX);
	const UINT Offset = 0;

	// Set resources
	m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
	m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView.p, nullptr);
	m_pDeviceContext->RSSetViewports(1, &VP);
	m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
	m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
	if (m_bDeintBlend && m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE && m_pPSConvertColorDeint) {
		m_pDeviceContext->PSSetShader(m_pPSConvertColorDeint, nullptr, 0);
	} else {
		m_pDeviceContext->PSSetShader(m_pPSConvertColor, nullptr, 0);
	}
	m_pDeviceContext->PSSetShaderResources(0, 1, &m_TexSrcVideo.pShaderResource.p);
	m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexSrcVideo.pShaderResource2.p);
	m_pDeviceContext->PSSetShaderResources(2, 1, &m_TexSrcVideo.pShaderResource3.p);
	if (m_cgResult) m_pDeviceContext->PSSetShaderResources(4, 1, &m_cgResult);   // 2.111.0
	m_pDeviceContext->PSSetSamplers(0, 1, &m_pSamplerPoint.p);
	m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerLinear.p);
	m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_PSConvColorData.pConstants);
	m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pCorrectionConstants.p);
	m_pDeviceContext->PSSetConstantBuffers(2, 1, &m_pDoviCurvesConstantBuffer.p);
	if (m_pDoViDynamicConstants) {
		m_pDeviceContext->PSSetConstantBuffers(3, 1, &m_pDoViDynamicConstants.p);
	}
	const bool felBound = m_Dovi.bValid && m_Dovi.bFel && m_pFelConstants && m_felSrv[0];   // 2.87.0
	if (felBound) {
		m_pDeviceContext->PSSetConstantBuffers(4, 1, &m_pFelConstants.p);
		ID3D11ShaderResourceView* fv[3] = { m_felSrv[0], m_felSrv[1], m_felSrv[2] };
		if (m_felUpOk) for (int p = 0; p < 3; p++) fv[p] = m_felUp[p].pShaderResource;   // 2.133.0
		m_pDeviceContext->PSSetShaderResources(5, 3, fv);
	}
	m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	m_pDeviceContext->IASetVertexBuffers(0, 1, &m_PSConvColorData.pVertexBuffer, &Stride, &Offset);

	// Draw textured quad onto render target
	m_pDeviceContext->Draw(4, 0);

	ID3D11ShaderResourceView* views[3] = {};
	m_pDeviceContext->PSSetShaderResources(0, 3, views);
	if (m_cgResult) m_pDeviceContext->PSSetShaderResources(4, 1, views);   // 2.111.0
	if (felBound) {
		m_pDeviceContext->PSSetShaderResources(5, 3, views);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::ResizeShaderPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const int rotation)
{
	HRESULT hr = S_OK;
	const int w2 = dstRect.Width();
	const int h2 = dstRect.Height();

	int w1, h1;
	ID3D11PixelShader* resizerX;
	ID3D11PixelShader* resizerY;
	if (rotation == 90 || rotation == 270) {
		w1 = srcRect.Height();
		h1 = srcRect.Width();
		resizerX = (w1 == w2) ? nullptr : (w1 > w2) ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p; // use Y scaling here
		if (resizerX) {
			resizerY = (h1 == h2) ? nullptr : (h1 > h2) ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p;
		} else {
			resizerY = (h1 == h2) ? nullptr : (h1 > h2) ? m_pShaderDownscaleX.p : m_pShaderUpscaleX.p; // use X scaling here
		}
	} else {
		w1 = srcRect.Width();
		h1 = srcRect.Height();
		resizerX = (w1 == w2) ? nullptr : (w1 > w2) ? m_pShaderDownscaleX.p : m_pShaderUpscaleX.p;
		resizerY = (h1 == h2) ? nullptr : (h1 > h2) ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p;
	}
	if (!m_bSsrBusy && !m_bNeuralBusy && !m_bSsimBusy && !m_bMixBusy) {   // 2.114.0
		m_iRavuBanner = 0; m_iSsimdBanner = 0;
		m_scaleSteps.clear(); m_scaleW1 = w1; m_scaleH1 = h1; m_scaleW2 = w2; m_scaleH2 = h2;   // 2.115.0
	}
	// 2.115.0: lens Lightweight: the lens stretch is always Lanczos3 (whatever the Upscaling setting)
	if (rotation == 0 && m_view.magic == 0x56574543 && m_view.lensUp == 2 && m_view.lens100 > 101 && m_anaLensOn && !m_bSsimBusy) {   // 2.117.0: any lens fit
		if (!m_pShaderLensLwX) {
			CreatePShaderFromResource(&m_pShaderLensLwX, s_Upscaling11ResIDs[UPSCALE_Lanczos3].shaderX);
			CreatePShaderFromResource(&m_pShaderLensLwY, s_Upscaling11ResIDs[UPSCALE_Lanczos3].shaderY);
		}
		if (m_pShaderLensLwX && m_pShaderLensLwY) {
			if (resizerX == m_pShaderUpscaleX.p) resizerX = m_pShaderLensLwX.p;
			if (resizerY == m_pShaderUpscaleY.p) resizerY = m_pShaderLensLwY.p;
		}
		// 2.117.1: a 2.00 / 2.10 film's width shrinks: Lanczos there too (not the Downscaling setting)
		if (!m_pShaderLensLwDX) {
			CreatePShaderFromResource(&m_pShaderLensLwDX, s_Downscaling11ResIDs[DOWNSCALE_Lanczos].shaderX);
			CreatePShaderFromResource(&m_pShaderLensLwDY, s_Downscaling11ResIDs[DOWNSCALE_Lanczos].shaderY);
		}
		if (m_pShaderLensLwDX && m_pShaderLensLwDY) {
			if (resizerX == m_pShaderDownscaleX.p) resizerX = m_pShaderLensLwDX.p;
			if (resizerY == m_pShaderDownscaleY.p) resizerY = m_pShaderLensLwDY.p;
		}
	}
	// 2.114.0: SSimDownscaler's base downscale is Catmull-Rom (its own L2 kernel)
	if (m_bSsimBusy && rotation == 0) {
		if (!m_pShaderSsimBaseX) {
			CreatePShaderFromResource(&m_pShaderSsimBaseX, s_Downscaling11ResIDs[DOWNSCALE_Bicubic].shaderX);
			CreatePShaderFromResource(&m_pShaderSsimBaseY, s_Downscaling11ResIDs[DOWNSCALE_Bicubic].shaderY);
		}
		if (m_pShaderSsimBaseX && m_pShaderSsimBaseY) {
			if (resizerX == m_pShaderDownscaleX.p) resizerX = m_pShaderSsimBaseX.p;
			if (resizerY == m_pShaderDownscaleY.p) resizerY = m_pShaderSsimBaseY.p;
		}
	}

	// 2.85.0: SSimSuperRes. The upscale (any upscaler, the neural ones included) is
	// drawn into a texture of the output size, then corrected into the target.
	{
		const bool want = !m_bSsrBusy && !m_bNeuralBusy && rotation == 0 && !m_bFlip && m_ClipGuard.Ssr()
			&& w1 > 0 && h1 > 0 && w2 > w1 + 16 && h2 > h1 + 16;
		if (!m_bSsrBusy) m_iSsrBanner = 0;
		if (want) {
			m_Ssr.Request();
			if (m_Ssr.Ready(m_pDevice) && SUCCEEDED(m_Ssr.CheckTextures(m_pDevice, w1, h1, w2, h2))) {
				CComPtr<ID3D11RenderTargetView> rtvTarget;
				HRESULT hr2 = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &rtvTarget);
				if (SUCCEEDED(hr2)) {
					m_bSsrBusy = true;
					hr2 = ResizeShaderPass(Tex, m_Ssr.Hooked(), srcRect, CRect(0, 0, w2, h2), 0);
					m_bSsrBusy = false;
				}
				if (SUCCEEDED(hr2)) {
					hr2 = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height,
						CRect(0, 0, Tex.desc.Width, Tex.desc.Height), 0, false);
				}
				if (SUCCEEDED(hr2)) {
					auto draw = [&](ID3D11RenderTargetView* rtv, const D3D11_VIEWPORT& vp, ID3D11PixelShader* ps,
						ID3D11ShaderResourceView* const* srvs, UINT nSrv, ID3D11Buffer* cb) {
						const UINT stride = sizeof(VERTEX), offset = 0;
						m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
						m_pDeviceContext->OMSetRenderTargets(1, &rtv, nullptr);
						m_pDeviceContext->RSSetViewports(1, &vp);
						m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
						m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
						m_pDeviceContext->PSSetShader(ps, nullptr, 0);
						m_pDeviceContext->PSSetShaderResources(0, nSrv, srvs);
						m_pDeviceContext->PSSetSamplers(0, 1, &m_pSamplerLinear.p);
						m_pDeviceContext->PSSetConstantBuffers(0, 1, &cb);
						m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
						m_pDeviceContext->IASetVertexBuffers(0, 1, &m_pVertexBuffer.p, &stride, &offset);
						m_pDeviceContext->Draw(4, 0);
						ID3D11ShaderResourceView* none[4] = {};
						m_pDeviceContext->PSSetShaderResources(0, 4, none);
						m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
					};
					hr2 = m_Ssr.Run(m_pDeviceContext, Tex.pShaderResource, srcRect, rtvTarget, dstRect, draw);
				}
				if (SUCCEEDED(hr2)) { m_iSsrBanner = 1; m_scaleSteps.push_back(L"SSimSuperRes"); return hr2; }
			}
			m_iSsrBanner = (m_Ssr.GetState() == CSsimSuperRes::kFailed) ? 3 : 2;
		}
	}

	// 2.43.0: Upscaler = FSRCNNX (2.85.0: or ArtCNN C4F32). At about 2x (1080p on a
	// 4K screen) the neural network doubles the luma first; the 2x picture then goes
	// through this function again to the exact size (downscaler for the last few %).
	{
		int nn = m_ClipGuard.Upscaler();
		// 2.110.0: Lens upscale = Neural 2x first: the anamorphic lens's scope stretch (taller only,
		// any size, 4K included) goes through the neural network at 2x, then down to the exact
		// size. The letterbox is cut off first, so only the picture is doubled. FSRCNNX, or
		// ArtCNN when that is the Upscaling choice.
		const bool lensNN = !m_bNeuralBusy && !m_lensNNOff && m_view.magic == 0x56574543 && m_view.lensUp == 1 && m_view.lens100 > 101
			&& m_anaStretch && rotation == 0 && !m_bFlip && w1 > 0 && h1 > 0 && h2 > h1 * 21 / 20;
		if (lensNN) nn = 1;   // 2.113.0: always FSRCNNX (ArtCNN is too heavy, and breaks, at this size)
		if (!m_bNeuralBusy) m_lensNN = 0;
		const bool want = !m_bNeuralBusy && rotation == 0 && !m_bFlip && (nn == 1 || nn == 2)
			&& w1 > 0 && h1 > 0
			&& (lensNN || (w2 >= w1 * 16 / 10 && w2 <= w1 * 24 / 10 && h2 >= h1 * 16 / 10 && h2 <= h1 * 24 / 10));
		if (!m_bNeuralBusy) m_iNeuralBanner = 0;
		// the network's input: the whole frame, or (lens) just the picture
		const Tex2D_t* pNNIn = &Tex;
		CRect nnSrc = srcRect;
		if (want && lensNN) {
			m_lensNN = 3;   // until it runs
			const CRect cr = srcRect & CRect(0, 0, (int)Tex.desc.Width, (int)Tex.desc.Height);
			if (cr.Width() > 8 && cr.Height() > 8
				&& SUCCEEDED(m_lensCrop.CheckCreate(m_pDevice, Tex.desc.Format, cr.Width(), cr.Height(), Tex2D_DefaultShaderRTarget))) {
				const D3D11_BOX box = { (UINT)cr.left, (UINT)cr.top, 0, (UINT)cr.right, (UINT)cr.bottom, 1 };
				m_pDeviceContext->CopySubresourceRegion(m_lensCrop.pTexture, 0, 0, 0, 0, Tex.pTexture, 0, &box);
				pNNIn = &m_lensCrop;
				nnSrc = CRect(srcRect.left - cr.left, srcRect.top - cr.top, srcRect.right - cr.left, srcRect.bottom - cr.top);
			}
		}
		if (want && nn == 2) {
			m_ArtCnn.Request();
			if (m_ArtCnn.Ready(m_pDevice)) {
				auto draw = [&](ID3D11RenderTargetView* rtv, UINT w, UINT h, ID3D11PixelShader* ps,
					ID3D11ShaderResourceView* const* srvs, UINT nSrv) {
					D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)w, (FLOAT)h, 0.0f, 1.0f };
					const UINT stride = sizeof(VERTEX), offset = 0;
					m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
					m_pDeviceContext->OMSetRenderTargets(1, &rtv, nullptr);
					m_pDeviceContext->RSSetViewports(1, &vp);
					m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
					m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
					m_pDeviceContext->PSSetShader(ps, nullptr, 0);
					m_pDeviceContext->PSSetShaderResources(0, nSrv, srvs);
					m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
					m_pDeviceContext->IASetVertexBuffers(0, 1, &m_pVertexBuffer.p, &stride, &offset);
					m_pDeviceContext->Draw(4, 0);
					ID3D11ShaderResourceView* none[5] = {};
					m_pDeviceContext->PSSetShaderResources(0, 5, none);
				};
				hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, pNNIn->desc.Width, pNNIn->desc.Height,
					CRect(0, 0, pNNIn->desc.Width, pNNIn->desc.Height), 0, false);
				if (SUCCEEDED(hr)) {
					hr = m_ArtCnn.Run(m_pDevice, m_pDeviceContext, pNNIn->pShaderResource, pNNIn->desc.Width, pNNIn->desc.Height, draw);
				}
				if (SUCCEEDED(hr)) {
					m_bNeuralBusy = true;
					m_scaleSteps.push_back(lensNN ? L"Picture only, ArtCNN 2x" : L"ArtCNN 2x");   // 2.115.0
					const CRect src2(nnSrc.left * 2, nnSrc.top * 2, nnSrc.right * 2, nnSrc.bottom * 2);
					hr = ResizeShaderPass(m_ArtCnn.Out(), pRenderTarget, src2, dstRect, 0);
					m_bNeuralBusy = false;
					m_iNeuralBanner = 11;
					if (lensNN) m_lensNN = 2;
					return hr;
				}
				hr = S_OK;
			}
			m_iNeuralBanner = (m_ArtCnn.GetState() == CArtCnnUpscale::kFailed) ? 13 : 12;
		}
		else if (want) {
			m_NeuralUps.Request();
			if (m_NeuralUps.Ready(m_pDevice)) {
				auto draw = [&](ID3D11RenderTargetView* rtv, UINT w, UINT h, ID3D11PixelShader* ps,
					ID3D11ShaderResourceView* const* srvs, UINT nSrv) {
					D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)w, (FLOAT)h, 0.0f, 1.0f };
					const UINT stride = sizeof(VERTEX), offset = 0;
					m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
					m_pDeviceContext->OMSetRenderTargets(1, &rtv, nullptr);
					m_pDeviceContext->RSSetViewports(1, &vp);
					m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
					m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
					m_pDeviceContext->PSSetShader(ps, nullptr, 0);
					m_pDeviceContext->PSSetShaderResources(0, nSrv, srvs);
					m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
					m_pDeviceContext->IASetVertexBuffers(0, 1, &m_pVertexBuffer.p, &stride, &offset);
					m_pDeviceContext->Draw(4, 0);
					ID3D11ShaderResourceView* none[5] = {};
					m_pDeviceContext->PSSetShaderResources(0, 5, none);
				};
				hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, pNNIn->desc.Width, pNNIn->desc.Height,
					CRect(0, 0, pNNIn->desc.Width, pNNIn->desc.Height), 0, false);
				if (SUCCEEDED(hr)) {
					hr = m_NeuralUps.Run(m_pDevice, m_pDeviceContext, pNNIn->pShaderResource, pNNIn->desc.Width, pNNIn->desc.Height, draw);
				}
				if (SUCCEEDED(hr)) {
					m_bNeuralBusy = true;
					m_scaleSteps.push_back(lensNN ? L"Picture only, FSRCNNX 2x" : L"FSRCNNX 2x");   // 2.115.0
					m_lensSsim = lensNN;   // 2.114.0: the lens's 2x comes down to size by SSimDownscaler
					const CRect src2(nnSrc.left * 2, nnSrc.top * 2, nnSrc.right * 2, nnSrc.bottom * 2);
					hr = ResizeShaderPass(m_NeuralUps.Out(), pRenderTarget, src2, dstRect, 0);
					m_lensSsim = false;
					m_bNeuralBusy = false;
					m_iNeuralBanner = 1;
					if (lensNN) m_lensNN = 1;
					return hr;
				}
				hr = S_OK;
			}
			m_iNeuralBanner = (m_NeuralUps.GetState() == CNeuralUpscale::kFailed) ? 3 : 2;
		}
	}

	// NEAR-1:1 â€” do NOT run a ringing kernel. The renderer's window is often a
	// few pixels smaller than the source (measured 31 Oct: 3840x2160 source into
	// a 3834x2154 window), so the 4:2:2 (P210) shader path resampled by 0.16 %
	// through Jinc/Lanczos. On high-contrast text those kernels ring and the
	// fractional phase shifts them frame to frame: the Apple TV UI read as
	// ragged, while the same source on the hardware-VP path (P010) was smooth.
	// A bilinear blit across such a small ratio is visually identical and free
	// of ringing. The hardware VP path never reaches this function.
	if ((w1 != w2 || h1 != h2) && abs(w1 - w2) <= 16 && abs(h1 - h2) <= 16) {
		TextureCopyRect(Tex, pRenderTarget, srcRect, dstRect, m_pPS_Simple, nullptr,
			rotation, m_bFlip, m_pSamplerLinear.p);
		m_scaleSteps.push_back(L"Bilinear (near 1:1)");   // 2.115.0
		return S_OK;
	}

	// 2.114.0: RAVU-Zoom-AR (bjin/mpv-prescalers, LGPL-3.0) for upscales the neural network
	// did not take (any ratio; the lens's taller-only stretch included), and SSimDownscaler
	// (igv, LGPL-3.0) for downscales: the setting, or the lens's neural 2x coming down to size.
	if (rotation == 0 && !m_bFlip && w1 > 0 && h1 > 0 && w2 > 0 && h2 > 0) {
		auto drawPass = [&](ID3D11RenderTargetView* rtv, const D3D11_VIEWPORT& vp, ID3D11PixelShader* ps,
			ID3D11ShaderResourceView* const* srvs, UINT nSrv, ID3D11Buffer* cb, ID3D11SamplerState* samp) {
			const UINT stride = sizeof(VERTEX), offset = 0;
			m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
			m_pDeviceContext->OMSetRenderTargets(1, &rtv, nullptr);
			m_pDeviceContext->RSSetViewports(1, &vp);
			m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
			m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
			m_pDeviceContext->PSSetShader(ps, nullptr, 0);
			m_pDeviceContext->PSSetShaderResources(0, nSrv, srvs);
			ID3D11SamplerState* sm = samp ? samp : m_pSamplerLinear.p;
			m_pDeviceContext->PSSetSamplers(0, 1, &sm);
			m_pDeviceContext->PSSetConstantBuffers(0, 1, &cb);
			m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
			m_pDeviceContext->IASetVertexBuffers(0, 1, &m_pVertexBuffer.p, &stride, &offset);
			m_pDeviceContext->Draw(4, 0);
			ID3D11ShaderResourceView* none[4] = {};
			m_pDeviceContext->PSSetShaderResources(0, 4, none);
			m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
		};
		const bool viewOk = m_view.magic == 0x56574543;
		const bool ravuOn = viewOk && m_view.ravu != 0 && !(m_view.lensUp == 2 && m_anaLensOn);   // 2.115.0: lens Lightweight: Lanczos3
		const bool ssimOn = m_lensSsim || (viewOk && m_view.ssimDown != 0);
		// 2.117.0: the lens on a 2.00 / 2.10 film: taller but narrower. RAVU-Zoom-AR for the
		// height first, then SSimDownscaler for the width (the same quality as a scope film).
		if (!m_bSsimBusy && !m_bMixBusy && ravuOn && m_anaLensOn && w2 < w1 && h2 > h1) {
			m_Ravu.Request();
			if (m_Ravu.Ready(m_pDevice) && SUCCEEDED(m_mixTex.CheckCreate(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, w1, h2, Tex2D_DefaultShaderRTarget))) {
				CComPtr<ID3D11RenderTargetView> rtvMid;
				HRESULT hr2 = m_pDevice->CreateRenderTargetView(m_mixTex.pTexture, nullptr, &rtvMid);
				if (SUCCEEDED(hr2)) hr2 = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height,
					CRect(0, 0, Tex.desc.Width, Tex.desc.Height), 0, false);
				if (SUCCEEDED(hr2)) hr2 = m_Ravu.Run(m_pDeviceContext, Tex.pShaderResource, srcRect, rtvMid, CRect(0, 0, w1, h2), drawPass);
				if (SUCCEEDED(hr2)) {
					m_iRavuBanner = 1;
					m_scaleSteps.push_back(L"RAVU-Zoom-AR (height)");
					m_bMixBusy = true;
					m_lensSsim = true;
					hr2 = ResizeShaderPass(m_mixTex, pRenderTarget, CRect(0, 0, w1, h2), dstRect, 0);
					m_lensSsim = false;
					m_bMixBusy = false;
					return hr2;
				}
			}
			else m_iRavuBanner = (m_Ravu.GetState() == CRavuZoom::kFailed) ? 3 : 2;
		}
		if (!m_bSsimBusy && ravuOn && w2 >= w1 && h2 >= h1 && (w2 > w1 || h2 > h1)) {
			m_Ravu.Request();
			if (m_Ravu.Ready(m_pDevice)) {
				CComPtr<ID3D11RenderTargetView> rtv;
				HRESULT hr2 = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &rtv);
				if (SUCCEEDED(hr2)) hr2 = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height,
					CRect(0, 0, Tex.desc.Width, Tex.desc.Height), 0, false);
				if (SUCCEEDED(hr2)) hr2 = m_Ravu.Run(m_pDeviceContext, Tex.pShaderResource, srcRect, rtv, dstRect, drawPass);
				if (SUCCEEDED(hr2)) { m_iRavuBanner = 1; m_scaleSteps.push_back(L"RAVU-Zoom-AR"); return hr2; }
			}
			m_iRavuBanner = (m_Ravu.GetState() == CRavuZoom::kFailed) ? 3 : 2;
		}
		else if (!m_bSsimBusy && ssimOn && w2 <= w1 && h2 <= h1 && (w2 < w1 || h2 < h1)) {
			m_SsimD.Request();
			if (m_SsimD.Ready(m_pDevice) && SUCCEEDED(m_SsimD.CheckTextures(m_pDevice, w1, h1, w2, h2))) {
				CComPtr<ID3D11RenderTargetView> rtv;
				HRESULT hr2 = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &rtv);
				const size_t nSteps = m_scaleSteps.size();
				if (SUCCEEDED(hr2)) {
					m_bSsimBusy = true;
					hr2 = ResizeShaderPass(Tex, m_SsimD.Hooked(), srcRect, CRect(0, 0, w2, h2), 0);
					m_bSsimBusy = false;
				}
				m_scaleSteps.resize(nSteps);   // 2.115.0: its Catmull-Rom base is part of it
				if (SUCCEEDED(hr2)) hr2 = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height,
					CRect(0, 0, Tex.desc.Width, Tex.desc.Height), 0, false);
				if (SUCCEEDED(hr2)) {
					auto draw = [&](ID3D11RenderTargetView* r, const D3D11_VIEWPORT& vp, ID3D11PixelShader* ps,
						ID3D11ShaderResourceView* const* srvs, UINT nSrv, ID3D11Buffer* cb) { drawPass(r, vp, ps, srvs, nSrv, cb, nullptr); };
					hr2 = m_SsimD.Run(m_pDeviceContext, Tex.pShaderResource, srcRect, rtv, dstRect, draw);
				}
				if (SUCCEEDED(hr2)) { m_iSsimdBanner = 1; m_scaleSteps.push_back(L"SSimDownscaler"); return hr2; }
			}
			m_iSsimdBanner = (m_SsimD.GetState() == CSsimDown::kFailed) ? 3 : 2;
		}
	}

	// 2.115.0: the kernel(s), for the banner
	{
		const std::wstring nx = resizerX ? ScalerName(resizerX) : std::wstring();
		const std::wstring ny = resizerY ? ScalerName(resizerY) : std::wstring();
		if (nx.empty() && ny.empty()) m_scaleSteps.push_back(L"none (1:1)");
		else if (nx.empty() || ny.empty() || nx == ny) m_scaleSteps.push_back(nx.empty() ? ny : nx);
		else m_scaleSteps.push_back(nx + L" width, " + ny + L" height");   // 2.117.1: was "across / down"
	}

	if (resizerX && resizerY) {
		// two pass resize

		D3D11_TEXTURE2D_DESC desc;
		pRenderTarget->GetDesc(&desc);

		if (resizerX == resizerY) {
			// one pass resize
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerX, rotation, m_bFlip);
			DLogIf(FAILED(hr), L"CDX11VideoProcessor::ResizeShaderPass() : failed with error {}", HR2Str(hr));

			return hr;
		}

		// check intermediate texture
		const UINT texWidth  = desc.Width;
		const UINT texHeight = h1;

		if (m_TexResize.pTexture) {
			if (texWidth != m_TexResize.desc.Width || texHeight != m_TexResize.desc.Height) {
				m_TexResize.Release(); // need new texture
			}
		}

		if (!m_TexResize.pTexture) {
			// use only float textures here
			hr = m_TexResize.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, texWidth, texHeight, Tex2D_DefaultShaderRTarget);
			if (FAILED(hr)) {
				DLog(L"CDX11VideoProcessor::ResizeShaderPass() : m_TexResize.Create() failed with error {}", HR2Str(hr));
				return hr;
			}
		}

		CRect resizeRect(dstRect.left, 0, dstRect.right, texHeight);

		// First resize pass
		hr = TextureResizeShader(Tex, m_TexResize.pTexture, srcRect, resizeRect, resizerX, rotation, m_bFlip);
		// Second resize pass
		hr = TextureResizeShader(m_TexResize, pRenderTarget, resizeRect, dstRect, resizerY, 0, false);
	}
	else {
		if (resizerX) {
			// one pass resize for width
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerX, rotation, m_bFlip);
		}
		else if (resizerY) {
			// one pass resize for height
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerY, rotation, m_bFlip);
		}
		else {
			// no resize
			hr = TextureCopyRect(Tex, pRenderTarget, srcRect, dstRect, m_pPS_Simple, nullptr, rotation, m_bFlip);
		}
	}

	DLogIf(FAILED(hr), L"CDX11VideoProcessor::ResizeShaderPass() : failed with error {}", HR2Str(hr));

	return hr;
}

// 2.115.0: a kernel shader's name, for the banner's scaling path
std::wstring CDX11VideoProcessor::ScalerName(ID3D11PixelShader* ps)
{
	if (ps == m_pShaderSsimBaseX.p || ps == m_pShaderSsimBaseY.p) return L"Catmull-Rom";
	if (ps == m_pShaderLensLwX.p || ps == m_pShaderLensLwY.p) return L"Lanczos3";
	if (ps == m_pShaderLensLwDX.p || ps == m_pShaderLensLwDY.p) return L"Lanczos";
	if (ps == m_pShaderUpscaleX.p || ps == m_pShaderUpscaleY.p) return s_Upscaling11ResIDs[m_iUpscaling].description;
	if (ps == m_pShaderDownscaleX.p || ps == m_pShaderDownscaleY.p) return s_Downscaling11ResIDs[m_iDownscaling].description;
	return L"?";
}

HRESULT CDX11VideoProcessor::FinalPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect)
{
	// DELIVERED instrument, boundary B: `Tex` is the post-grade frame â€” after the
	// Zion shadow/highlight/gamma steps, after the custom post-scale chain, and
	// after micro contrast in its post-warp position (NLS active), before the
	// calibration LUT and the dither this pass adds. Sampled FIRST, before
	// anything here binds its own resources, so the downsample cannot disturb the
	// final blit's slot layout.
	if (m_bMLDebug) {
		DownsampleDelivered(Tex, m_MLDeliveredPostGrade.p);
		m_bDeliveredB = true;
	}

	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FinalPass() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, 0, false);
	if (FAILED(hr)) {
		return hr;
	}

	// ClipGuard 2.45.0: Dither Temporal moves the dither pattern to a new random
	// whole-texel position every frame, so it averages out instead of sitting
	// still. Static (0, 0) is the original behaviour.
	FLOAT ditherOff[2] = { 0.0f, 0.0f };
	if (m_ClipGuard.TemporalDither()) {
		m_DitherSeed = m_DitherSeed * 1664525u + 1013904223u;
		ditherOff[0] = (float)((m_DitherSeed >> 8) % dither_size) / dither_size;
		ditherOff[1] = (float)((m_DitherSeed >> 20) % dither_size) / dither_size;
	}
	FLOAT constants[44] = {
		(float)Tex.desc.Width / dither_size, (float)Tex.desc.Height / dither_size,
		m_bCubeLutEnabled ? 1.0f : 0.0f, (float)m_iCubeLutSize,
		m_bDitherActive ? 1.0f : 0.0f,
		(float)m_iCubeLutMode,
		ditherOff[0], ditherOff[1],
		OutGammaActive() ? (float)m_ClipGuard.OutGamma() : 0.0f,   // 2.88.1
		1.0f / 2000.0f,                                             // BT.1886 black: 2000:1
		0.0f /* public 2.0.3: Output as HDR (test) is gone: always off */, 100.0f   // 2.254.0: Output as HDR (test), the picture's white in nits; 2.255.0: 2 = the picture is BT.2020 already (Output gamut BT.2020)
	};
	// 2.254.0: the gamma the finished SDR picture is decoded with before it goes into HDR10: the calibration LUT's
	// when one is on (its gamma known), else the output gamma (2.4 for 2.4 and BT.1886), else Unplugged's 2.2.
	constants[15] = m_bCubeLutEnabled ? ((m_view.gmGamma > 1.5f && m_view.gmGamma < 3.0f) ? m_view.gmGamma : (m_ClipGuard.OutGamma() == 0 ? 2.2f : 2.4f))
		: (OutGammaActive() ? 2.4f : 2.2f);
	// 2.154.0: gamut mapping to the projector's measured primaries, before a LUT built without
	// its edge fade. The player sends it only for such a LUT; here: the output in the LUT's space, full 3D.
	m_bGamutMapOn = m_view.gmOn == 1 && m_bCubeLutEnabled && m_iCubeLutMode == 3 && m_iOutputGamut == (m_view.gmSpace == 0 ? 0 : 1)   // 2.155.0: BT.709 too
		&& m_view.gmGamma > 1.5f && m_view.gmGamma < 3.0f;
	if (m_bGamutMapOn) {
		constants[12] = 1.0f;
		constants[13] = m_view.gmGamma;
		constants[14] = 0.80f;
		for (int r = 0; r < 3; r++)
			for (int c = 0; c < 3; c++) {
				constants[16 + r * 4 + c] = m_view.gmM[r * 3 + c];
				constants[28 + r * 4 + c] = m_view.gmI[r * 3 + c];
			}
		for (int c = 0; c < 3; c++) constants[40 + c] = m_view.gmY[c];
	}
	if (m_bGamutMapOn != m_bGamutMapLogged) {
		m_bGamutMapLogged = m_bGamutMapOn;
		m_pFilter->LogLine("renderer: gamut mapping to the projector's primaries %s (gamma %.2f)", m_bGamutMapOn ? "on" : "off", m_view.gmGamma);
	}
	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pFinalPassConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FinalPass() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pFinalPassConstantBuffer, 0);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)dstRect.left;
	VP.TopLeftY = (FLOAT)dstRect.top;
	VP.Width    = (FLOAT)dstRect.Width();
	VP.Height   = (FLOAT)dstRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	// Set resources
	m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexDither.pShaderResource.p);
	m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerDither.p);

	// Display calibration LUT on t2/s2. Bound only when loaded; the shader guards
	// on the enable flag, so an unbound slot is never sampled.
	const bool bLutBound = m_bCubeLutEnabled && m_pCubeLutSRV && m_pCubeLutSampler;
	if (bLutBound) {
		m_pDeviceContext->PSSetShaderResources(2, 1, &m_pCubeLutSRV.p);
		m_pDeviceContext->PSSetSamplers(2, 1, &m_pCubeLutSampler.p);
	}

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, m_pPSFinalPass, Tex.pShaderResource, m_pSamplerPoint, m_pFinalPassConstantBuffer, m_pVertexBuffer);
	if (DiagOn()) DiagLut(Tex, srcRect, pRenderTargetView, VP, constants);   // 2.272.0: the tablet app's Diagnostics page: what the LUT changes

	ID3D11ShaderResourceView* views[1] = {};
	m_pDeviceContext->PSSetShaderResources(1, 1, views);
	if (bLutBound) {
		m_pDeviceContext->PSSetShaderResources(2, 1, views);
	}

	return hr;
}

void CDX11VideoProcessor::DrawSubtitles(ID3D11Texture2D* pRenderTarget)
{
	HRESULT hr = S_OK;

	// 2.68.0: the subtitle for the frame on screen, which the look-ahead holds back
	// (it was the one for the newest frame, so subtitles came early by the look-ahead).
	const REFERENCE_TIME rtShown = m_rtStart - m_rtClipGuardShownDelay;
	CComPtr<ISubPic> pSubPic = m_pFilter->GetSubPic(rtShown);
	if (pSubPic) {
		RECT rcSource, rcDest;
		hr = pSubPic->GetSourceAndDest(m_windowRect, m_videoRect, &rcSource, &rcDest, FALSE, {}, 0, FALSE);
		if (SUCCEEDED(hr)) {
			ID3D11RenderTargetView* pRenderTargetView;
			hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
			if (SUCCEEDED(hr)) {
				// Set render target and shaders
				m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
				m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
				m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
				m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);

				// call the function for drawing subtitles
				hr = pSubPic->AlphaBlt(&rcSource, &rcDest, nullptr);

				pRenderTargetView->Release();
			}
		}
		return;
	}

	if (m_pFilter->m_pSub11CallBack) {
		ID3D11RenderTargetView* pRenderTargetView;
		hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
		if (SUCCEEDED(hr)) {
			const CRect rSrcPri(POINT(0, 0), m_windowRect.Size());
			const CRect rDstVid(m_videoRect);
			const auto rtStart = m_pFilter->m_rtStartTime + rtShown;

			// Set render target and shaders
			m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
			m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
			m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
			m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);

			// call the function for drawing subtitles
			hr = m_pFilter->m_pSub11CallBack->Render11(rtStart, 0, m_rtAvgTimePerFrame, rDstVid, rDstVid, rSrcPri,
													   1., m_iStereo3dTransform == 1 ? m_nStereoSubtitlesOffsetInPixels : 0);

			pRenderTargetView->Release();
		}
	}
}

// ---- 2.93.0: Depth --------------------------------------------------------------

// ---- 2.105.0: anamorphic lens and screen geometry -------------------------------------

static const char kGeoVS[] = R"(
cbuffer CB : register(b0) { float4 P[6]; float4 prm; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float2 Pt(int i) { float4 q = P[i >> 1]; return (i & 1) ? q.zw : q.xy; }
float2 Lag4(float t, float2 a, float2 b, float2 c, float2 d)
{
	const float n0 = 0.0, n1 = 1.0 / 3.0, n2 = 2.0 / 3.0, n3 = 1.0;
	const float l0 = (t - n1) * (t - n2) * (t - n3) / ((n0 - n1) * (n0 - n2) * (n0 - n3));
	const float l1 = (t - n0) * (t - n2) * (t - n3) / ((n1 - n0) * (n1 - n2) * (n1 - n3));
	const float l2 = (t - n0) * (t - n1) * (t - n3) / ((n2 - n0) * (n2 - n1) * (n2 - n3));
	const float l3 = (t - n0) * (t - n1) * (t - n2) / ((n3 - n0) * (n3 - n1) * (n3 - n2));
	return l0 * a + l1 * b + l2 * c + l3 * d;
}
VSOut main(uint id : SV_VertexID)
{
	const uint nx = (uint)prm.x, ny = (uint)prm.y;
	const uint q = id / 6, c = id % 6;
	const uint qx = q % nx, qy = q / nx;
	const uint cx = (c == 1 || c == 3 || c == 4) ? 1 : 0;
	const uint cy = (c == 2 || c == 4 || c == 5) ? 1 : 0;
	const float u = (float)(qx + cx) / (float)nx, v = (float)(qy + cy) / (float)ny;
	// the 12 points are on the edges: 0-3 top, 4-7 bottom, 8-9 left (upper, lower third),
	// 10-11 right. Each edge is a curve through its 4; the inside blends the four edges.
	const float2 T = Lag4(u, Pt(0), Pt(1), Pt(2), Pt(3));
	const float2 B = Lag4(u, Pt(4), Pt(5), Pt(6), Pt(7));
	const float2 L = Lag4(v, Pt(0), Pt(8), Pt(9), Pt(4));
	const float2 R = Lag4(v, Pt(3), Pt(10), Pt(11), Pt(7));
	const float2 C = (1.0 - u) * (1.0 - v) * Pt(0) + u * (1.0 - v) * Pt(3) + (1.0 - u) * v * Pt(4) + u * v * Pt(7);
	const float2 off = (1.0 - v) * T + v * B + (1.0 - u) * L + u * R - C;
	const float2 p = float2(u, v) + off;
	VSOut o;
	o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
	o.uv = float2(u, v);
	return o;
}
)";

// 2.106.0: EWA Lanczos (jinc, radius 3.24, as mpv's ewa_lanczossharp) with anti-ringing:
// a round filter, so a warped picture keeps the same sharpness in every direction.
static const char kGeoPS[] = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
float J1(float x)
{
	const float ax = abs(x);
	if (ax < 8.0) {
		const float y = x * x;
		const float a1 = x * (72362614232.0 + y * (-7895059235.0 + y * (242396853.1 + y * (-2972611.439 + y * (15704.48260 + y * (-30.16036606))))));
		const float a2 = 144725228442.0 + y * (2300535178.0 + y * (18583304.74 + y * (99447.43394 + y * (376.9991397 + y))));
		return a1 / a2;
	}
	const float z = 8.0 / ax, y2 = z * z, xx = ax - 2.356194491;
	const float b1 = 1.0 + y2 * (0.183105e-2 + y2 * (-0.3516396496e-4 + y2 * (0.2457520174e-5 + y2 * (-0.240337019e-6))));
	const float b2 = 0.04687499995 + y2 * (-0.2002690873e-3 + y2 * (0.8449199096e-5 + y2 * (-0.88228987e-6 + y2 * 0.105787412e-6)));
	const float r = sqrt(0.636619772 / ax) * (cos(xx) * b1 - z * sin(xx) * b2);
	return x < 0.0 ? -r : r;
}
float Jinc(float x)
{
	if (x < 1e-5) return 1.0;
	const float px = 3.14159265 * x;
	return 2.0 * J1(px) / px;
}
// 2.151.0: where the warp shrinks the picture the filter is widened to match (as a proper
// downscale: no shimmer or moire there), up to 2x; and the result is dithered to the back
// buffer's bits (8 or 10), since it is drawn again from the finished, already dithered frame.
// 2.158.0: Z, prm2: the lens colour fringe (as kCaPS: red x, y, blue x, y per zone, in
// screen pixels at 4K; prm2.x 1 = on, prm2.y the scale to this screen). With it on, red and
// blue are each read from their own shifted screen position, so the picture is resampled
// once for both the geometry and the fringe.
cbuffer CB : register(b0) { float4 P[6]; float4 prm; float4 Z[15]; float4 prm2; };
float Hash(float2 q)
{
	return frac(sin(dot(q, float2(12.9898, 78.233))) * 43758.5453);
}
float4 Ewa(float2 uv, float2 wh, float sc)
{
	const float2 p = uv * wh - 0.5;
	const float2 base = floor(p);
	const float2 f = p - base;
	const float R = 3.2383154841662362, BLUR = 0.9812505644269356, WZ = 1.2196698912665045;
	const int rr = (int)ceil(R * sc);
	float4 sum = float4(0.0, 0.0, 0.0, 0.0);
	float wsum = 0.0;
	float4 lo = float4(1e9, 1e9, 1e9, 1e9), hi = float4(-1e9, -1e9, -1e9, -1e9);
	[loop] for (int y = -rr + 1; y <= rr; y++) {
		[loop] for (int x = -rr + 1; x <= rr; x++) {
			const float2 o = float2((float)x, (float)y) - f;
			const float d = length(o) / sc;
			if (d >= R) continue;
			const int2 cc = clamp(int2(base) + int2(x, y), int2(0, 0), int2(wh) - 1);
			const float4 t = tex.Load(int3(cc, 0));
			const float wt = Jinc(d / BLUR) * Jinc(d * WZ / R);
			sum += t * wt;
			wsum += wt;
			if (d < 1.5) { lo = min(lo, t); hi = max(hi, t); }
		}
	}
	float4 c = sum / max(wsum, 1e-6);
	return lerp(c, clamp(c, lo, hi), 0.8);   // anti-ringing: no halos past the nearby pixels
}
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
	uint w, h;
	tex.GetDimensions(w, h);
	const float2 wh = float2(w, h);
	// the source pixels one screen pixel covers: above 1 the picture is shrunk there
	const float2 dx = ddx(uv), dy = ddy(uv);
	const float sc = clamp(max(length(dx * wh), length(dy * wh)), 1.0, 2.0);
	float4 c;
	if (prm2.x > 0.5) {
		float2 zc = float2(pos.x / wh.x * 5.0 - 0.5, pos.y / wh.y * 3.0 - 0.5);
		zc = clamp(zc, float2(0.0, 0.0), float2(4.0, 2.0));
		const int2 z0 = min(int2(floor(zc)), int2(3, 1));
		const float2 fz = zc - (float2)z0;
		const float4 a = Z[z0.y * 5 + z0.x], b = Z[z0.y * 5 + z0.x + 1], e = Z[(z0.y + 1) * 5 + z0.x], g = Z[(z0.y + 1) * 5 + z0.x + 1];
		const float4 so = lerp(lerp(a, b, fz.x), lerp(e, g, fz.x), fz.y) * prm2.y;   // screen pixels
		// the source position of a screen position a few pixels away: the warp is smooth, so
		// its local slope (dx, dy per screen pixel) carries it
		const float2 uvR = uv + dx * so.x + dy * so.y, uvB = uv + dx * so.z + dy * so.w;
		const float4 cg = Ewa(uv, wh, sc);
		c = float4(Ewa(uvR, wh, sc).r, cg.g, Ewa(uvB, wh, sc).b, cg.a);
	} else
		c = Ewa(uv, wh, sc);
	if (prm.z > 0.0) {   // triangular dither, one step of the output's bits, a new pattern each frame
		const float2 q = pos.xy + prm.w * float2(37.0, 17.0);
		const float n = Hash(q) + Hash(q + float2(19.19, 47.47)) - 1.0;
		c.rgb = saturate(c.rgb + n / prm.z);
	}
	return c;
}
)";

// 2.272.0: the tablet app's Diagnostics page. Two measures, each on the
// graphics card, about 4 and 2 times a second, only while that page is open (ViewShared.diag):
// - the tone mapping: the tone mapping pass is run once more over the frame into a 480 x 270 picture; for each of its pixels
//   the source pixel at the same place gives the light before (PQ, BT.2020 luminance) and the small picture the light after
//   (the shader's output: gamma 2.2, 1.0 = the SDR display nits, over the display black). Two 64-step histograms on one axis:
//   PQ code 0 to kTcPqMax (4000 nits), the tone curve's axis. The bars the picture carries (top, bottom) are left out.
// - the calibration LUT: the final pass is run once more, without its dither, into a 320 x 180 picture; each pixel is compared
//   with the pixel that went in. A pixel counts with its colour part (brightest minus darkest channel) for the one of six hues
//   it is nearest (red, yellow, green, cyan, blue, magenta) and with its grey part (darkest channel) for greys: no cut-offs.
//   Per group: the weight, the average colour in and out, and the average distance moved (R G B codes, 0 to 1).
static const char kDgHist[] = R"(
Texture2D<float4> src : register(t0);
Texture2D<float4> tm : register(t1);
RWByteAddressBuffer o : register(u0);
cbuffer c : register(b0) { float4 P; float4 Q; float4 Wi; float4 Wo; };   // P: the part of src measured (left, top, width, height); Q: white nits, black nits, the axis' last PQ code, 1 = src is PQ; Wi / Wo: luminance weights in / out
float3 pq2lin(float3 v) { const float3 p = pow(max(v, 0.0), 1.0 / 78.84375); return pow(max(p - 0.8359375, 0.0) / (18.8515625 - 18.6875 * p), 1.0 / 0.1593017578125); }
float lin2pq(float y) { const float p = pow(max(y, 0.0), 0.1593017578125); return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 480 || id.y >= 270) return;
	uint was;
	const float2 f = (float2(id.xy) + 0.5) / float2(480.0, 270.0);
	if (Q.w > 0.5) {
		const float3 a = src.Load(int3(int2(P.xy + f * P.zw), 0)).rgb;
		const float y = dot(pq2lin(saturate(a)), Wi.xyz);
		o.InterlockedAdd(min((uint)(lin2pq(y) / Q.z * 64.0), 63u) * 4, 1u, was);
	}
	const float3 b = tm.Load(int3(id.xy, 0)).rgb;
	const float yb = dot(pow(saturate(b), 2.2), Wo.xyz);
	const float nits = Q.y + yb * max(Q.x - Q.y, 1.0);
	o.InterlockedAdd((64 + min((uint)(lin2pq(nits / 10000.0) / Q.z * 64.0), 63u)) * 4, 1u, was);
	o.InterlockedAdd(128 * 4, 1u, was);
}
)";
static const char kDgLut[] = R"(
Texture2D<float4> src : register(t0);
Texture2D<float4> lut : register(t1);
RWStructuredBuffer<float> o : register(u0);
cbuffer c : register(b0) { float4 P; float4 Q; float4 Wi; float4 Wo; };   // P: the part of src measured (left, top, width, height)
[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float acc[56];
	[loop] for (uint n = 0; n < 56; n++) acc[n] = 0.0;
	[loop] for (uint j = 0; j < 16; j++) {
		[loop] for (uint i = 0; i < 16; i++) {
			const uint gx = id.x * 16 + i, gy = id.y * 16 + j;
			if (gx < 320 && gy < 180) {
				const float2 f = (float2(gx, gy) + 0.5) / float2(320.0, 180.0);
				const float3 a = saturate(src.Load(int3(int2(P.xy + f * P.zw), 0)).rgb);
				const float3 b = saturate(lut.Load(int3(gx, gy, 0)).rgb);
				const float mx = max(a.r, max(a.g, a.b)), mn = min(a.r, min(a.g, a.b)), ch = mx - mn;
				const float d = distance(a, b);
				if (ch > 1e-5) {
					float h = (mx == a.r) ? (a.g - a.b) / ch : (mx == a.g) ? 2.0 + (a.b - a.r) / ch : 4.0 + (a.r - a.g) / ch;
					if (h < 0.0) h += 6.0;
					const uint g = (((uint)floor(h + 0.5)) % 6u) * 8u;
					acc[g] += ch; acc[g + 1] += ch * a.r; acc[g + 2] += ch * a.g; acc[g + 3] += ch * a.b;
					acc[g + 4] += ch * b.r; acc[g + 5] += ch * b.g; acc[g + 6] += ch * b.b; acc[g + 7] += ch * d;
				}
				if (mn > 1e-5) {
					acc[48] += mn; acc[49] += mn * a.r; acc[50] += mn * a.g; acc[51] += mn * a.b;
					acc[52] += mn * b.r; acc[53] += mn * b.g; acc[54] += mn * b.b; acc[55] += mn * d;
				}
			}
		}
	}
	const uint base = (id.y * 20 + id.x) * 56;
	[loop] for (uint m = 0; m < 56; m++) o[base + m] = acc[m];
}
)";

void CDX11VideoProcessor::DiagRelease()
{
	m_dgTm.Release(); m_dgLut.Release();
	m_pCSDgH.Release(); m_pCSDgL.Release(); m_dgHBuf.Release(); m_dgLBuf.Release(); m_dgCB.Release(); m_dgHUav.Release(); m_dgLUav.Release();
	for (int i = 0; i < 2; i++) { m_dgHStage[i].Release(); m_dgLStage[i].Release(); m_dgHBusy[i] = m_dgLBusy[i] = false; }
	m_dgTried = m_dgOk = false;
	m_pCSDgP.Release(); m_dgPBuf.Release(); m_dgPCB.Release(); m_dgPUav.Release();   // 2.273.0
	for (int i = 0; i < 2; i++) { m_dgPStage[i].Release(); m_dgPBusy[i] = false; }
	m_dgPTried = m_dgPOk = false;
}

bool CDX11VideoProcessor::DiagSetup()
{
	if (m_dgTried) return m_dgOk;
	m_dgTried = true;
	CComPtr<ID3DBlob> bh, bl;
	bool ok = SUCCEEDED(CompileShader(std::string(kDgHist), nullptr, "cs_5_0", &bh)) && SUCCEEDED(m_pDevice->CreateComputeShader(bh->GetBufferPointer(), bh->GetBufferSize(), nullptr, &m_pCSDgH))
		&& SUCCEEDED(CompileShader(std::string(kDgLut), nullptr, "cs_5_0", &bl)) && SUCCEEDED(m_pDevice->CreateComputeShader(bl->GetBufferPointer(), bl->GetBufferSize(), nullptr, &m_pCSDgL));
	ok = ok && SUCCEEDED(m_dgTm.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, 480, 270, Tex2D_DefaultShaderRTarget))
		&& SUCCEEDED(m_dgLut.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, 320, 180, Tex2D_DefaultShaderRTarget));
	if (ok) {
		const UINT NH = 132;
		D3D11_BUFFER_DESC bd = { NH * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = NH; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_dgHBuf)) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_dgHBuf, &ud, &m_dgHUav));
		D3D11_BUFFER_DESC sd = { NH * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
		for (auto& s : m_dgHStage) ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &s));
	}
	if (ok) {
		const UINT NL = 240 * 56;
		D3D11_BUFFER_DESC bd = { NL * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = NL;
		ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_dgLBuf)) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_dgLBuf, &ud, &m_dgLUav));
		D3D11_BUFFER_DESC sd = { NL * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
		for (auto& s : m_dgLStage) ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &s));
		D3D11_BUFFER_DESC cd = { 64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_dgCB));
	}
	m_dgOk = ok;
	LaserLogLine(ok ? "tablet diagnostics: the tone mapping and LUT measures: ready" : "tablet diagnostics: the measures failed to set up: the page shows none");
	return ok;
}

// After the frame's tone mapping pass, with its constants and tone LUT still bound (as ToneCurveProbe)
void CDX11VideoProcessor::DiagTone(const Tex2D_t& in, const CRect& rect, ID3D11Buffer* pCB)
{
	const ULONGLONG now = GetTickCount64();
	for (int i = 0; i < 2; i++) {   // what has come back
		if (!m_dgHBusy[i] || !m_dgHStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_dgHStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		memcpy(m_dgHist, ms.pData, sizeof(m_dgHist));
		m_pDeviceContext->Unmap(m_dgHStage[i], 0);
		m_dgHBusy[i] = false;
		m_dgHistPq = m_dgHPq[i];
		m_dgHT = now;
	}
	if (now < m_dgHNext || !m_pPSCorrection || !in.pShaderResource || rect.Width() <= 0 || rect.Height() <= 0) return;
	if (!DiagSetup()) return;
	int slot = -1;
	for (int i = 0; i < 2 && slot < 0; i++) if (!m_dgHBusy[i]) slot = i;
	if (slot < 0) return;
	m_dgHNext = now + 250;
	CRect r = rect;
	if (m_ClipGuard.StableBarsValid()) {   // the picture between its bars
		const float t = std::clamp(m_ClipGuard.StableTopBarFrac(), 0.0f, 0.45f), bb = std::clamp(m_ClipGuard.StableBottomBarFrac(), 0.0f, 0.45f);
		const int hgt = rect.Height();
		r.top = rect.top + (int)std::lround(t * hgt);
		r.bottom = rect.bottom - (int)std::lround(bb * hgt);
		if (r.Height() < 16) r = rect;
	}
	if (FAILED(TextureCopyRect(in, m_dgTm.pTexture, r, CRect(0, 0, 480, 270), m_pPSCorrection, pCB, 0, false))) return;
	m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);   // the next pass binds its own
	const bool wide = m_iOutputGamut == 1;
	const float c[16] = { (float)r.left, (float)r.top, (float)r.Width(), (float)r.Height(),
		(float)m_iSDRDisplayNits, std::max(0.0f, m_fHdrDisplayMinNits), kTcPqMax, m_bCorrPqCodes ? 1.0f : 0.0f,
		0.2627f, 0.6780f, 0.0593f, 0.0f,
		wide ? 0.2627f : 0.2126f, wide ? 0.6780f : 0.7152f, wide ? 0.0593f : 0.0722f, 0.0f };
	m_pDeviceContext->UpdateSubresource(m_dgCB, 0, nullptr, c, 0, 0);
	const UINT zero[4] = {};
	m_pDeviceContext->ClearUnorderedAccessViewUint(m_dgHUav, zero);
	ID3D11ShaderResourceView* srv[2] = { in.pShaderResource, m_dgTm.pShaderResource };
	ID3D11UnorderedAccessView* uav[1] = { m_dgHUav };
	ID3D11Buffer* cb[1] = { m_dgCB };
	m_pDeviceContext->CSSetConstantBuffers(0, 1, cb);
	m_pDeviceContext->CSSetShaderResources(0, 2, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetShader(m_pCSDgH, nullptr, 0);
	m_pDeviceContext->Dispatch(60, 34, 1);
	ID3D11ShaderResourceView* nsrv[2] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 2, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	m_pDeviceContext->CopyResource(m_dgHStage[slot], m_dgHBuf);
	m_dgHBusy[slot] = true;
	m_dgHPq[slot] = m_bCorrPqCodes;
}

// In the final pass, after its own draw, with its dither and LUT still bound: the same shader once more, small and without the
// dither (and without Output as HDR), then the frame's own render target, viewport and constants are put back.
void CDX11VideoProcessor::DiagLut(const Tex2D_t& in, const CRect& srcRect, ID3D11RenderTargetView* pBack, const D3D11_VIEWPORT& vpBack, const FLOAT* constants)
{
	const ULONGLONG now = GetTickCount64();
	for (int i = 0; i < 2; i++) {   // what has come back
		if (!m_dgLBusy[i] || !m_dgLStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_dgLStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		const float* p = (const float*)ms.pData;
		double s[56] = {};
		for (int k = 0; k < 240; k++) for (int n = 0; n < 56; n++) s[n] += p[k * 56 + n];
		m_pDeviceContext->Unmap(m_dgLStage[i], 0);
		m_dgLBusy[i] = false;
		for (int n = 0; n < 56; n++) m_dgGrp[n] = (float)s[n];
		m_dgLT = now;
	}
	if (now < m_dgLNext || !m_bCubeLutEnabled || !m_pCubeLutSRV || m_iCubeLutMode < 1 || !m_pPSFinalPass || !in.pShaderResource || srcRect.Width() <= 0 || srcRect.Height() <= 0) return;
	if (!DiagSetup()) return;
	int slot = -1;
	for (int i = 0; i < 2 && slot < 0; i++) if (!m_dgLBusy[i]) slot = i;
	if (slot < 0) return;
	m_dgLNext = now + 500;
	FLOAT c2[44];
	memcpy(c2, constants, sizeof(c2));
	c2[4] = 0.0f;    // no dither
	c2[10] = 0.0f;   // no Output as HDR
	D3D11_MAPPED_SUBRESOURCE mr;
	if (FAILED(m_pDeviceContext->Map(m_pFinalPassConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr))) return;
	memcpy(mr.pData, c2, sizeof(c2));
	m_pDeviceContext->Unmap(m_pFinalPassConstantBuffer, 0);
	CComPtr<ID3D11RenderTargetView> pRtv;
	bool drawn = false;
	if (SUCCEEDED(m_pDevice->CreateRenderTargetView(m_dgLut.pTexture, nullptr, &pRtv))) {
		D3D11_VIEWPORT vp = { 0.0f, 0.0f, 320.0f, 180.0f, 0.0f, 1.0f };
		TextureBlt11(m_pDeviceContext, pRtv, vp, m_pVSimpleInputLayout, m_pVS_Simple, m_pPSFinalPass, in.pShaderResource, m_pSamplerPoint, m_pFinalPassConstantBuffer, m_pVertexBuffer);
		drawn = true;
	}
	// put back what the final pass had: its constants, render target and viewport (the vertex buffer was not changed)
	if (SUCCEEDED(m_pDeviceContext->Map(m_pFinalPassConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr))) {
		memcpy(mr.pData, constants, sizeof(c2));
		m_pDeviceContext->Unmap(m_pFinalPassConstantBuffer, 0);
	}
	m_pDeviceContext->OMSetRenderTargets(1, &pBack, nullptr);
	m_pDeviceContext->RSSetViewports(1, &vpBack);
	if (!drawn) return;
	const float c[16] = { (float)srcRect.left, (float)srcRect.top, (float)srcRect.Width(), (float)srcRect.Height() };
	m_pDeviceContext->UpdateSubresource(m_dgCB, 0, nullptr, c, 0, 0);
	ID3D11ShaderResourceView* srv[2] = { in.pShaderResource, m_dgLut.pShaderResource };
	ID3D11UnorderedAccessView* uav[1] = { m_dgLUav };
	ID3D11Buffer* cb[1] = { m_dgCB };
	m_pDeviceContext->CSSetConstantBuffers(0, 1, cb);
	m_pDeviceContext->CSSetShaderResources(0, 2, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetShader(m_pCSDgL, nullptr, 0);
	m_pDeviceContext->Dispatch(20, 12, 1);
	ID3D11ShaderResourceView* nsrv[2] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 2, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	m_pDeviceContext->CopyResource(m_dgLStage[slot], m_dgLBuf);
	m_dgLBusy[slot] = true;
}

// Local\ClipGuard_diag_v1, 2048 bytes of 32-bit words, for the player (it sends them on to the tablet app):
// [0] 0x44474E31 "DGN1" = written (0 = the page is not open); [1] the moment (GetTickCount); [2] bits: 1 the tone curve is there,
// 2 the histograms are there, 4 the "before" histogram is there (a PQ source), 8 the LUT's numbers are there, 16 a calibration
// LUT is on, 32 gamut mapping is on; [3] the SDR display nits; [4] float: the display black, nits; [5] the film's MaxCLL (0 =
// none); [6] frames skipped since the film started (-1 = not known); [7] / [8] a frame's render time and the frame's own time,
// ms x100 (-1 = not known); [9] the LUT's mode (1 gamma only, 2 greyscale, 3 full 3D); [10] the histograms' pixel count;
// [16]-[63] float: the tone curve, nits sent for 48 source PQ codes from 0 to kTcPqMax (4000 nits); [64]-[127] the histogram
// before the tone mapping and [128]-[191] after it, 64 steps each over the same PQ axis; [192]-[247] float: the LUT, seven
// groups (red, yellow, green, cyan, blue, magenta, grey) of eight: weight, colour in (R G B), colour out (R G B), distance,
// each of the last seven already multiplied by the weight.
void CDX11VideoProcessor::DiagWrite()
{
	if (!DiagOn()) { if (m_pDiag) m_pDiag[0] = 0; if (m_pDiagPic) m_pDiagPic[0] = 0; return; }   // 2.273.0: the lift picture too
	if (!m_pDiag) {
		if (!m_hDiagMap) m_hDiagMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 2048, L"Local\\ClipGuard_diag_v1");
		if (m_hDiagMap) m_pDiag = (volatile int32_t*)MapViewOfFile(m_hDiagMap, FILE_MAP_WRITE, 0, 0, 2048);
		if (!m_pDiag) return;
	}
	volatile float* f = (volatile float*)m_pDiag;
	const ULONGLONG now = GetTickCount64();
	const bool hist = m_dgHT != 0 && now - m_dgHT < 1500, lut = m_bCubeLutEnabled && m_dgLT != 0 && now - m_dgLT < 2500;
	m_pDiag[1] = (int32_t)GetTickCount();
	m_pDiag[2] = (m_tcHave ? 1 : 0) | (hist ? 2 : 0) | (hist && m_dgHistPq ? 4 : 0) | (lut ? 8 : 0) | (m_bCubeLutEnabled ? 16 : 0) | (m_bGamutMapOn ? 32 : 0);
	m_pDiag[3] = (int32_t)m_iSDRDisplayNits;
	f[4] = std::max(0.0f, m_fHdrDisplayMinNits);
	m_pDiag[5] = (int32_t)(m_hdr10Cll ? m_hdr10Cll : m_lastHdr10.hdr10.MaxContentLightLevel);
	m_pDiag[6] = m_pFilter ? (int32_t)(m_pFilter->m_DrawStats.m_dropped + m_RenderStats.dropped2) : -1;
	m_pDiag[7] = m_loadMs > 0.0f ? (int32_t)std::lround(m_loadMs * 100.0f) : -1;
	{ const float lim = FrameLimitMs(); m_pDiag[8] = lim > 0.0f ? (int32_t)std::lround(lim * 100.0f) : -1; }
	m_pDiag[9] = (int32_t)m_iCubeLutMode;
	m_pDiag[10] = (int32_t)m_dgHist[128];
	for (int i = 0; i < kTcN; i++) f[16 + i] = m_tcNits[i];
	for (int i = 0; i < 128; i++) m_pDiag[64 + i] = (int32_t)m_dgHist[i];
	for (int i = 0; i < 56; i++) f[192 + i] = m_dgGrp[i];
	m_pDiag[0] = 0x44474E31;
}

// The player's view block: lens (x100, 0 = none), scope screen (x100), the film's aspect
// (x1000, 0 = the frame's own), geometry on, and the 12 points' moves (4 across x 3 down,
// row by row, x / y in 1/10000 of the width / height). Opened once a second until it
// exists; nothing changes without it.
// 2.154.2: the advanced banner's tone curve. Every 250 ms while the banner shows it, the
// tone mapping shader runs over kTcN grey PQ codes (0 to 4000 nits) with the constants and
// tone LUT of this frame; the result is read back on a later frame (no stall).
void CDX11VideoProcessor::ToneCurveProbe(ID3D11Buffer* pCB)
{
	if (!((m_ClipGuard.InfoVisible() && m_view.advBanner == 1) || DiagOn()) || !m_pPSCorrection || !m_bCorrPqCodes) { m_tcHave = false; return; }   // 2.272.0: also for the tablet app's Diagnostics page
	ToneCurveRead();
	const ULONGLONG now = GetTickCount64();
	if (m_tcPending || now < m_tcNext) return;
	m_tcNext = now + 250;
	if (!m_tcIn.pTexture) {
		float ramp[kTcN * 4];
		for (int i = 0; i < kTcN; i++) {
			const float v = kTcPqMax * (float)i / (float)(kTcN - 1);
			ramp[i * 4 + 0] = ramp[i * 4 + 1] = ramp[i * 4 + 2] = v; ramp[i * 4 + 3] = 1.0f;
		}
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = kTcN; d.Height = 1; d.MipLevels = 1; d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init = { ramp, sizeof(ramp), 0 };
		if (FAILED(m_pDevice->CreateTexture2D(&d, &init, &m_tcIn.pTexture))) { m_tcIn.pTexture.Release(); return; }
		m_tcIn.pTexture->GetDesc(&m_tcIn.desc);
		if (FAILED(m_pDevice->CreateShaderResourceView(m_tcIn.pTexture, nullptr, &m_tcIn.pShaderResource))) { m_tcIn.pTexture.Release(); return; }
		if (FAILED(m_tcOut.Create(m_pDevice, DXGI_FORMAT_R32G32B32A32_FLOAT, kTcN, 1, Tex2D_DefaultRTarget))
			|| FAILED(m_tcStage.Create(m_pDevice, DXGI_FORMAT_R32G32B32A32_FLOAT, kTcN, 1, Tex2D_StagingRead))) {
			m_tcIn.pTexture.Release(); m_tcIn.pShaderResource.Release(); return;
		}
	}
	const CRect r(0, 0, kTcN, 1);
	if (FAILED(TextureCopyRect(m_tcIn, m_tcOut.pTexture, r, r, m_pPSCorrection, pCB, 0, false))) return;
	m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);   // the next pass binds its own
	m_pDeviceContext->CopyResource(m_tcStage.pTexture, m_tcOut.pTexture);
	m_tcPending = true;
}

void CDX11VideoProcessor::ToneCurveRead()
{
	if (!m_tcPending || !m_tcStage.pTexture) return;
	D3D11_MAPPED_SUBRESOURCE mr;
	const HRESULT hr = m_pDeviceContext->Map(m_tcStage.pTexture, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mr);
	if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
	m_tcPending = false;
	if (FAILED(hr)) return;
	// the shader's output: gamma 2.2, 1.0 = SDR display nits, over the display black (2.244.6: with a LUT of another gamma the picture
	// is converted to it (m_lutStep), so 2.2 is the light shown there too)
	const float* px = (const float*)mr.pData;
	const float white = (float)m_iSDRDisplayNits, black = std::max(0.0f, m_fHdrDisplayMinNits);
	for (int i = 0; i < kTcN; i++) {
		const float v = std::clamp(px[i * 4 + 1], 0.0f, 1.0f);
		m_tcNits[i] = black + std::pow(v, 2.2f) * std::max(white - black, 1.0f);
	}
	m_pDeviceContext->Unmap(m_tcStage.pTexture, 0);
	m_tcHave = true;
}

void CDX11VideoProcessor::ReadView()
{
	if (!m_pView) {
		const ULONGLONG now = GetTickCount64();
		if (now < m_viewRetry) { m_view = {}; return; }
		m_viewRetry = now + 1000;
		HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\ClipGuard_view_v1");
		if (!h) { m_view = {}; return; }
		void* p = MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(ViewShared));
		if (!p) { CloseHandle(h); m_view = {}; return; }
		m_hViewMap = h;
		m_pView = (const volatile ViewShared*)p;
	}
	ViewShared v;
	memcpy(&v, (const void*)m_pView, sizeof(v));
	if (v.magic != 0x56574543) v = {};
	m_view = v;
	m_ClipGuard.SetVersion(v.ver);   // 2.264.0: the player's own version, for the banner, the menu and the log
	m_ClipGuard.SetBitrateHelp(v.detail, v.grain, v.cbState, v.cbKbps, v.cbMode);   // 2.108.0 / 2.109.0: for the log
	if (v.geoEdit != m_s3dFilm) { m_s3dFilm = v.geoEdit; m_ClipGuard.S3dReset(); }   // 2.139.0: a new film: its 3D check starts again
	if (v.geoEdit != m_lensFilm) { m_lensFilm = v.geoEdit; m_lensNNOff = false; m_lensBad = 0; }   // 2.113.0: a new film (the film counter)
	if (v.lensUp != m_lensUpLast) { m_lensUpLast = v.lensUp; m_lensNNOff = false; m_lensBad = 0; m_lensRunSince = 0; }   // 2.117.1: chosen again (L or Settings)
	// 2.111.0: the player's JointBilateral / CfL choice overrides Unplugged's chroma setting
	{
		// 2.118.1: 3 = KrigBilateral (the player asks for it in Video Processor with the lens)
		const int want = v.chromaCg == 1 ? CHROMA_JointBilateral : (v.chromaCg == 2 ? CHROMA_CfL : (v.chromaCg == 3 ? CHROMA_Krig : -1));
		int next = m_iChromaScaling;
		if (want >= 0 && !(m_cgFailed && want != CHROMA_Krig)) {
			if (!m_chromaOver) { m_iChromaUnplugged = m_iChromaScaling; m_chromaOver = true; }
			next = want;
		}
		else if (want < 0 && (m_chromaOver || m_cgFailed)) {
			next = m_iChromaUnplugged >= 0 ? m_iChromaUnplugged : CHROMA_Krig;
			m_chromaOver = false;
		}
		if (want < 0) m_cgFailed = false;
		if (next != m_iChromaScaling) {
			m_iChromaScaling = next;
			if (m_PSConvColorData.bEnable && (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422)) UpdateConvertColorShader();
		}
	}
}

// With a lens, two cases only, decided by the player once per film (no switching while it
// plays): SCOPE (the film is 2.2 or wider): the letterbox is cut off and the picture fills
// the panel's height at the screen's shape, so the lens widens it to fill the screen.
// NOT SCOPE: the film keeps its own shape at the screen's full height, squeezed sideways by
// the lens factor, with black at the sides. aspect1000: the film's aspect (x1000) from the
// player, 0 = Auto (read from the picture, below), -1 = not scope (the frame's own shape).
void CDX11VideoProcessor::ApplyAnamorphic()
{
	const CRect vr0 = m_videoRectOrig.IsRectEmpty() ? m_videoRect : m_videoRectOrig;
	CRect vr = vr0;
	CRect sr = m_srcRect;
	const int W = m_windowRect.Width(), H = m_windowRect.Height();
	// 2.139.0: a 3D film is shown in 2D: one eye (the left half or the top half). Two full-size
	// eyes (a frame 3.0 or wider side by side, 1.2 or narrower top and bottom) keep the eye's
	// own shape; half-size eyes are stretched back to the frame's shape.
	m_s3dShown = StereoNow();
	m_s3dFull = false;
	if (m_s3dShown != 0 && sr.Width() > 1 && sr.Height() > 1 && vr0.Width() > 0 && vr0.Height() > 0) {
		const float a0 = (float)vr0.Width() / (float)vr0.Height();
		float a1 = a0;
		if (m_s3dShown == 1) { sr.right = sr.left + sr.Width() / 2; if (a0 >= 3.0f) { a1 = a0 / 2.0f; m_s3dFull = true; } }
		else { sr.bottom = sr.top + sr.Height() / 2; if (a0 <= 1.2f) { a1 = a0 * 2.0f; m_s3dFull = true; } }
		if (m_s3dFull && W > 0 && H > 0) {
			// the eye's shape, as large as the window allows, centred
			int w = W, h = std::max(1, (int)std::lround(W / a1));
			if (h > H) { h = H; w = std::max(1, (int)std::lround(H * a1)); }
			vr = CRect(CPoint(m_windowRect.left + (W - w) / 2, m_windowRect.top + (H - h) / 2), CSize(w, h));
		}
	}
	const float f = (float)m_view.lens100 / 100.0f;
	m_anaStretch = false;   // 2.110.0
	m_anaLensOn = false;    // 2.117.0
	if (f > 1.01f && W > 0 && H > 0 && vr.Width() > 0 && vr.Height() > 0 && sr.Width() > 0 && sr.Height() > 0) {
		const float S = m_view.screen100 > 0 ? (float)m_view.screen100 / 100.0f : 2.40f;
		const float As = (float)vr.Width() / (float)vr.Height();   // the frame's shape as shown
		// 2.105.2: Auto reads the film's shape from the picture. A new film starts as not scope;
		// once 4 s of bright frames show a scope letterbox (the picture 68-80% of the height,
		// bars the same top and bottom), it becomes scope for the rest of the film. Never back.
		static const float usual[] = { 1.85f, 1.90f, 2.00f, 2.10f, 2.20f, 2.35f, 2.39f, 2.40f, 2.55f, 2.76f };
		auto snap = [](float x) { float best = x, bd = 0.02f; for (const float u : usual) { const float d = std::abs(x / u - 1.0f); if (d < bd) { bd = d; best = u; } } return best; };
		if (m_view.geoEdit != m_anaFilm) {
			m_anaFilm = m_view.geoEdit; m_anaVotes = 0; m_anaScopeVotes = 0; m_anaScope = false; m_anaWide = 0.0f; m_anaMeasured = 0.0f; m_anaSrc = 0;
		}
		// Auto. A film starts as not scope (the frame's shape). 2.117.0: scope is held: once a film
		// shows a scope letterbox it stays scope for the rest of the film (IMAX scenes are cropped
		// top and bottom to the screen's shape); a "wide" film (2.00, 2.10) can still turn scope,
		// never back.
		if (m_view.aspect1000 == 0 && !m_anaScope) {
			// 2.117.0: Dolby Vision's active area (L5), exact and at once, when the film has it
			const int fw = (int)m_srcWidth, fh = (int)m_srcHeight;
			if (m_dvL5.tick && GetTickCount64() - m_dvL5.tick < 2000 && fw > 0 && fh > 0
				&& m_dvL5.t + m_dvL5.b > fh / 30 && m_dvL5.t + m_dvL5.b < fh / 2 && m_dvL5.l + m_dvL5.r < fw / 2) {
				const float fa = snap(As * ((float)(fw - m_dvL5.l - m_dvL5.r) / fw) / ((float)(fh - m_dvL5.t - m_dvL5.b) / fh));
				if (fa >= 2.2f) { m_anaScope = true; m_anaMeasured = fa; m_anaSrc = 2; }
				else if (m_anaWide <= 0.0f && fa > As * 1.03f) { m_anaWide = fa; m_anaMeasured = fa; m_anaSrc = 2; }
			}
			// otherwise the picture: 4 s of bright frames with the same letterbox
			int cy0, cy1, rows; float pic;
			if (!m_anaScope && m_ClipGuard.ContentRows(cy0, cy1, rows, pic) && rows > 0 && pic >= 0.3f && m_ClipGuard.TextPct() < 20.0f) {   // 2.106.0: not credits or text
				const float frac = (float)(cy1 - cy0 + 1) / (float)rows;
				const int top = cy0, bot = rows - 1 - cy1;
				// 2.117.0: frames up to 2.1 wide (3840 x 1920 encodes) are read too
				const bool letterbox = As < 2.1f && frac >= 0.60f && frac <= 0.95f && std::abs(top - bot) <= std::max(2, rows / 36);
				if (letterbox) {
					const float fa = As / frac;
					if (m_anaWide > 0.0f) {
						// decided wide: only a scope letterbox counts now
						if (fa >= 2.15f && ++m_anaScopeVotes >= 96) { m_anaScope = true; m_anaMeasured = snap(fa); m_anaSrc = 0; }
					}
					else {
						// a different shape from the one being averaged starts the count again
						if (m_anaVotes > 8 && std::abs(fa / m_anaMeasured - 1.0f) > 0.06f) { m_anaVotes = 0; m_anaMeasured = 0.0f; }
						++m_anaVotes;
						m_anaMeasured += (fa - m_anaMeasured) / (float)std::min(m_anaVotes, 96);   // the film's aspect, averaged
						if (m_anaVotes >= 96) {
							const float best = snap(m_anaMeasured);
							m_anaMeasured = best; m_anaSrc = 0;
							if (best >= 2.2f) m_anaScope = true;
							else if (best > As * 1.03f) m_anaWide = best;
							else m_anaVotes = 0;
						}
					}
				}
				else if (frac > 0.97f) { m_anaVotes = std::max(0, m_anaVotes - 2); m_anaScopeVotes = std::max(0, m_anaScopeVotes - 2); }
			}
		}
		const float a = std::clamp(m_view.aspect1000 > 0 ? (float)m_view.aspect1000 / 1000.0f : (m_anaScope ? 2.39f : (m_anaWide > 0.0f ? m_anaWide : As)), 1.0f, 3.0f);
		const bool scope = m_view.aspect1000 >= 0 && a >= 2.2f;
		const float T = scope ? S : a;   // the shape shown, at the panel's full height
		m_anaStretch = scope;   // 2.110.0
		m_anaLensOn = true;     // 2.117.0
		const int ph = H;
		const int pw = std::max(1, std::min(W, (int)std::lround(T * H / f)));
		const CRect nv(CPoint(m_windowRect.left + (W - pw) / 2, m_windowRect.top), CSize(pw, ph));
		if (T > As * 1.005f) {          // wider than the frame: its letterbox is cut off
			const int keep = std::max(1, (int)std::lround(sr.Height() * As / T));
			const int cut = (sr.Height() - keep) / 2;
			sr.top += cut; sr.bottom = sr.top + keep;
		} else if (T < As / 1.005f) {   // narrower: the sides are cut off
			const int keep = std::max(1, (int)std::lround(sr.Width() * T / As));
			const int cut = (sr.Width() - keep) / 2;
			sr.left += cut; sr.right = sr.left + keep;
		}
		m_srcRectAna = sr;
		if (nv != m_videoRect) { m_videoRect = nv; UpdateRenderRect(); UpdateTexures(); }
	} else {
		m_srcRectAna = sr;   // 2.139.0: one eye of a 3D film (else the whole frame)
		if (!m_videoRectOrig.IsRectEmpty() && m_videoRect != vr) { m_videoRect = vr; UpdateRenderRect(); UpdateTexures(); }
	}
}

// 2.139.0: 3D films in 2D. The Media Player's setting (Auto, Off, side-by-side, top-and-bottom);
// Auto takes what the picture showed (ClipGuard's check: the two halves match).
int CDX11VideoProcessor::StereoNow() const
{
	const int set = m_view.magic == 0x56574543 ? m_view.stereo : 0;
	if (set == 1) return 0;
	if (set == 2) return 1;
	if (set == 3) return 2;
	// Auto is for films (the Media Player): a live source changes what it shows without a new film
	return (m_ClipGuard.Ready() && !m_ClipGuard.FromCapture()) ? m_ClipGuard.S3dMode() : 0;
}

// 2.141.0 (test): RIFE 24p -> 48p, switched on in the Media Player; files only (the frame lock),
// two refreshes per frame (23.976 at 47.952 Hz), playing.
bool CDX11VideoProcessor::RifeSetUp()
{
	static int known = -1;   // looked at once
	if (known < 0) {
		wchar_t buf[MAX_PATH] = {};
		const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
		known = (n > 0 && n < MAX_PATH && GetFileAttributesW((std::wstring(buf) + L"\\ClipGuard\\rife\\rife.engine").c_str()) != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
	}
	return known == 1;
}

bool CDX11VideoProcessor::RifeWanted() const
{
	return m_view.magic == 0x56574543 && m_view.rife >= 1 && FrameLockOn() && !m_bDoubleFrames   // 2.147.0: capture too
		&& m_pFilter->m_filterState == State_Running && (m_flN == 2 || m_flN == 0);
}


// ---- 2.159.0: RIFE when moving -------------------------------------------------------------
static const char kMvDown[] = R"(
Texture2D<float4> src : register(t0);
SamplerState smp : register(s0);
RWTexture2D<float> dst : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	// 4 bilinear taps: the average of a 4 x 4 patch at 3840 wide
	const float2 px = 1.0 / float2(960.0, 540.0);
	const float2 uv = (float2(id.xy) + 0.5) * px;
	float3 c = src.SampleLevel(smp, uv + px * float2(-0.25, -0.25), 0).rgb + src.SampleLevel(smp, uv + px * float2(0.25, -0.25), 0).rgb
		+ src.SampleLevel(smp, uv + px * float2(-0.25, 0.25), 0).rgb + src.SampleLevel(smp, uv + px * float2(0.25, 0.25), 0).rgb;
	dst[id.xy] = dot(c * 0.25, float3(0.2126, 0.7152, 0.0722));
}
)";
// One group per 16 x 16 block: the best match within +-6 pixels in the frame before (sum of
// absolute differences, no motion preferred on a near tie, parabola for the fraction).
// Blocks without texture are left out. [0] textured blocks, [1..3] blocks moving at least
// 1, 2.5, 5 pixels here (4, 10, 20 at 3840 wide), [4] the sum of motion x 100 (up to 8).
static const char kMvMatch[] = R"(
Texture2D<float> cur : register(t0);
Texture2D<float> prv : register(t1);
RWByteAddressBuffer O : register(u0);
groupshared float W[784];
groupshared float C[256];
groupshared float S[169];
[numthreads(16, 16, 1)]
void main(uint3 g : SV_GroupID, uint3 t : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
	const int2 b0 = int2(g.xy) * 16;
	C[gi] = cur.Load(int3(b0 + int2(t.xy), 0));
	for (uint i = gi; i < 784; i += 256) {
		int2 p = b0 - 6 + int2(i % 28, i / 28);
		p = clamp(p, int2(0, 0), int2(959, 539));
		W[i] = prv.Load(int3(p, 0));
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi < 169) {
		const int dx = int(gi % 13), dy = int(gi / 13);
		float s = 0.0;
		for (int y = 0; y < 16; y++)
			for (int x = 0; x < 16; x++)
				s += abs(C[y * 16 + x] - W[(y + dy) * 28 + (x + dx)]);
		S[gi] = s;
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi == 0) {
		float m = 0.0, m2 = 0.0;
		for (int k = 0; k < 256; k++) { m += C[k]; m2 += C[k] * C[k]; }
		m /= 256.0;
		const float sd = sqrt(max(m2 / 256.0 - m * m, 0.0));
		if (sd < 0.02) return;   // flat: motion can't be told
		int bi = 84; float bs = S[84];
		for (int k2 = 0; k2 < 169; k2++) if (S[k2] < bs) { bs = S[k2]; bi = k2; }
		if (S[84] <= bs * 1.03 + 1e-4) { bi = 84; bs = S[84]; }   // a near tie: no motion
		const int dx = bi % 13 - 6, dy = bi / 13 - 6;
		float fx = (float)dx, fy = (float)dy;
		if (abs(dx) < 6) { const float a = S[bi - 1], c = S[bi + 1], d = a + c - 2.0 * bs; if (d > 1e-6) fx += clamp(0.5 * (a - c) / d, -0.5, 0.5); }
		if (abs(dy) < 6) { const float a = S[bi - 13], c = S[bi + 13], d = a + c - 2.0 * bs; if (d > 1e-6) fy += clamp(0.5 * (a - c) / d, -0.5, 0.5); }
		const float mag = (abs(dx) == 6 || abs(dy) == 6) ? 8.0 : length(float2(fx, fy));
		uint o;
		O.InterlockedAdd(0, 1, o);
		if (mag >= 1.0) O.InterlockedAdd(4, 1, o);
		if (mag >= 2.5) O.InterlockedAdd(8, 1, o);
		if (mag >= 5.0) O.InterlockedAdd(12, 1, o);
		O.InterlockedAdd(16, (uint)(min(mag, 8.0) * 100.0), o);
	}
}
)";

void CDX11VideoProcessor::RifeMotionRelease()
{
	m_pCSMvDown.Release(); m_pCSMvMatch.Release();
	for (int i = 0; i < 2; i++) { m_mvLuma[i].Release(); m_mvLumaSrv[i].Release(); m_mvLumaUav[i].Release(); }
	m_mvBuf.Release(); m_mvUav.Release(); m_mvSmp.Release();
	for (int i = 0; i < 4; i++) { m_mvStage[i].Release(); m_mvStageKey[i] = LLONG_MIN; }
	m_mvTried = m_mvOk = m_mvHavePrev = false;
	m_mvLastKey = LLONG_MIN;
	for (auto& r : m_mvRes) r = MvRes();
}

void CDX11VideoProcessor::RifeMotionCollect()
{
	if (!m_mvOk) return;
	for (int i = 0; i < 4; i++) {
		if (m_mvStageKey[i] == LLONG_MIN) continue;
		D3D11_MAPPED_SUBRESOURCE mm;
		if (SUCCEEDED(m_pDeviceContext->Map(m_mvStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mm))) {
			const UINT* v = (const UINT*)mm.pData;
			MvRes& r = m_mvRes[(size_t)(m_mvStageKey[i] & 63)];
			r.key = m_mvStageKey[i];
			r.valid = v[0]; r.m[0] = v[1]; r.m[1] = v[2]; r.m[2] = v[3]; r.sum = v[4];
			m_pDeviceContext->Unmap(m_mvStage[i], 0);
			m_mvStageKey[i] = LLONG_MIN;
		}
	}
}

// The new frame (as it enters the look-ahead) against the one before.
void CDX11VideoProcessor::RifeMotionMeasure(const Tex2D_t* in, REFERENCE_TIME t)
{
	if (!in || !in->pShaderResource || t == INVALID_TIME || m_rtAvgTimePerFrame <= 0) return;
	const long long key = llround((double)t / (double)m_rtAvgTimePerFrame);
	if (key == m_mvLastKey) return;
	if (!m_mvTried) {
		m_mvTried = true;
		CComPtr<ID3DBlob> b1, b2;
		bool ok = SUCCEEDED(CompileShader(kMvDown, nullptr, "cs_5_0", &b1)) && SUCCEEDED(m_pDevice->CreateComputeShader(b1->GetBufferPointer(), b1->GetBufferSize(), nullptr, &m_pCSMvDown))
			&& SUCCEEDED(CompileShader(kMvMatch, nullptr, "cs_5_0", &b2)) && SUCCEEDED(m_pDevice->CreateComputeShader(b2->GetBufferPointer(), b2->GetBufferSize(), nullptr, &m_pCSMvMatch));
		for (int i = 0; i < 2 && ok; i++) {
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = 960; td.Height = 540; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R16_FLOAT;
			td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			ok = SUCCEEDED(m_pDevice->CreateTexture2D(&td, nullptr, &m_mvLuma[i])) && SUCCEEDED(m_pDevice->CreateShaderResourceView(m_mvLuma[i], nullptr, &m_mvLumaSrv[i]))
				&& SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_mvLuma[i], nullptr, &m_mvLumaUav[i]));
		}
		if (ok) {
			D3D11_BUFFER_DESC bd = { 32, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
			ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_mvBuf));
			if (ok) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
				ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.FirstElement = 0; ud.Buffer.NumElements = 8; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				ok = SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_mvBuf, &ud, &m_mvUav));
			}
			D3D11_BUFFER_DESC sd = { 32, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			for (int i = 0; i < 4 && ok; i++) ok = SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &m_mvStage[i]));
			D3D11_SAMPLER_DESC smd = {};
			smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			smd.MaxLOD = D3D11_FLOAT32_MAX;
			ok = ok && SUCCEEDED(m_pDevice->CreateSamplerState(&smd, &m_mvSmp));
		}
		m_mvOk = ok;
		m_pFilter->LogLine(ok ? "renderer: RIFE when moving: motion measure ready" : "renderer: RIFE when moving: motion measure failed to set up (RIFE runs on every frame)");
	}
	if (!m_mvOk) return;
	RifeMotionCollect();
	const bool follows = m_mvHavePrev && key == m_mvLastKey + 1;
	const int now = m_mvHavePrev ? 1 - m_mvCur : m_mvCur;
	{
		ID3D11ShaderResourceView* srv[1] = { in->pShaderResource };
		ID3D11UnorderedAccessView* uav[1] = { m_mvLumaUav[now] };
		ID3D11SamplerState* smp[1] = { m_mvSmp };
		m_pDeviceContext->CSSetShader(m_pCSMvDown, nullptr, 0);
		m_pDeviceContext->CSSetShaderResources(0, 1, srv);
		m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
		m_pDeviceContext->CSSetSamplers(0, 1, smp);
		m_pDeviceContext->Dispatch(960 / 8, (540 + 7) / 8, 1);
		ID3D11ShaderResourceView* nsrv[1] = {};
		ID3D11UnorderedAccessView* nuav[1] = {};
		m_pDeviceContext->CSSetShaderResources(0, 1, nsrv);
		m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	}
	if (follows) {
		const UINT zero[4] = {};
		m_pDeviceContext->ClearUnorderedAccessViewUint(m_mvUav, zero);
		ID3D11ShaderResourceView* srv[2] = { m_mvLumaSrv[now], m_mvLumaSrv[m_mvCur] };
		ID3D11UnorderedAccessView* uav[1] = { m_mvUav };
		m_pDeviceContext->CSSetShader(m_pCSMvMatch, nullptr, 0);
		m_pDeviceContext->CSSetShaderResources(0, 2, srv);
		m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
		m_pDeviceContext->Dispatch(60, 33, 1);
		ID3D11ShaderResourceView* nsrv[2] = {};
		ID3D11UnorderedAccessView* nuav[1] = {};
		m_pDeviceContext->CSSetShaderResources(0, 2, nsrv);
		m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
		// read back a few frames later, never waiting; a slot still in use is dropped
		const int w = m_mvStageW;
		m_mvStageW = (m_mvStageW + 1) % 4;
		m_pDeviceContext->CopyResource(m_mvStage[w], m_mvBuf);
		m_mvStageKey[w] = key;
	}
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	m_mvCur = now;
	m_mvHavePrev = true;
	m_mvLastKey = key;
}

// Whether RIFE makes the frame in between for the frame shown at shownT: on when it, the 2 after
// it or the 3 before it moved enough. A frame not measured counts as still.
// 2.164.0: laser off on black. One thread per 4 x 4 patch at 3840 wide (4 bilinear taps, as the
// motion measure); [0] = the brightest patch's max of R, G, B x 10000, of the finished picture.
static const char kBlkMax[] = R"(
Texture2D<float4> src : register(t0);
SamplerState smp : register(s0);
RWByteAddressBuffer o : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const float2 px = 1.0 / float2(960.0, 540.0);
	const float2 uv = (float2(id.xy) + 0.5) * px;
	float3 c = src.SampleLevel(smp, uv + px * float2(-0.25, -0.25), 0).rgb + src.SampleLevel(smp, uv + px * float2(0.25, -0.25), 0).rgb
		+ src.SampleLevel(smp, uv + px * float2(-0.25, 0.25), 0).rgb + src.SampleLevel(smp, uv + px * float2(0.25, 0.25), 0).rgb;
	c *= 0.25;
	const uint v = (uint)(saturate(max(c.r, max(c.g, c.b))) * 10000.0);
	uint was;
	o.InterlockedMax(0, v, was);
}
)";

void CDX11VideoProcessor::LaserCollect()
{
	for (int i = 0; i < 16; i++) {
		if (m_blkStageKey[i] == LLONG_MIN || !m_blkStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_blkStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		const int v = (int)((const UINT*)ms.pData)[0];
		m_pDeviceContext->Unmap(m_blkStage[i], 0);
		BlkRes& r = m_blk[(size_t)(m_blkStageKey[i] & 63)];
		{ const long long age = m_blkLastKey - m_blkStageKey[i]; m_lzColN++; m_lzColAgeSum += (unsigned)std::max(0LL, age); m_lzColAgeMax = std::max(m_lzColAgeMax, (int)age); }   // 2.165.4: frames measured since this one, when it came back
		r.key = m_blkStageKey[i];
		r.peak = v;
		m_blkStageKey[i] = LLONG_MIN;
	}
}

// 2.165.3: frames are matched by their count into the look-ahead, not by time (2.165.2's log: the
// time-based numbers of the measured and the shown frames never matched, every peak was "missing")
void CDX11VideoProcessor::LaserMeasure(const Tex2D_t* in, long long key)
{
	if (!in || !in->pShaderResource) return;
	if (key == m_blkLastKey) return;
	m_blkLastKey = key;
	if (!m_blkTried) {
		m_blkTried = true;
		CComPtr<ID3DBlob> b;
		bool ok = SUCCEEDED(CompileShader(kBlkMax, nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pCSBlk));
		if (ok) {
			D3D11_BUFFER_DESC bd = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
			ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_blkBuf));
			if (ok) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
				ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.FirstElement = 0; ud.Buffer.NumElements = 4; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				ok = SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_blkBuf, &ud, &m_blkUav));
			}
			D3D11_BUFFER_DESC sd = { 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			for (int i = 0; i < 16 && ok; i++) ok = SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &m_blkStage[i]));
			D3D11_SAMPLER_DESC smd = {};
			smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			smd.MaxLOD = D3D11_FLOAT32_MAX;
			ok = ok && SUCCEEDED(m_pDevice->CreateSamplerState(&smd, &m_blkSmp));
		}
		m_blkOk = ok;
		m_pFilter->LogLine(ok ? "renderer: laser off on black: black measure ready" : "renderer: laser off on black: black measure failed to set up (the laser stays on)");
		LaserLogLine(ok ? "black measure ready" : "black measure failed to set up (the laser stays on)");   // 2.165.2
	}
	if (!m_blkOk) return;
	LaserCollect();
	const UINT zero[4] = {};
	m_pDeviceContext->ClearUnorderedAccessViewUint(m_blkUav, zero);
	ID3D11ShaderResourceView* srv[1] = { in->pShaderResource };
	ID3D11UnorderedAccessView* uav[1] = { m_blkUav };
	ID3D11SamplerState* smp[1] = { m_blkSmp };
	m_pDeviceContext->CSSetShader(m_pCSBlk, nullptr, 0);
	m_pDeviceContext->CSSetShaderResources(0, 1, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetSamplers(0, 1, smp);
	m_pDeviceContext->Dispatch(960 / 8, (540 + 7) / 8, 1);
	ID3D11ShaderResourceView* nsrv[1] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 1, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	const int w = m_blkStageW;
	m_blkStageW = (m_blkStageW + 1) % 16;
	if (m_blkStageKey[w] != LLONG_MIN) m_lzLost++;   // 2.165.1: a readback not collected before its slot came round again
	m_pDeviceContext->CopyResource(m_blkStage[w], m_blkBuf);
	m_blkStageKey[w] = key;
}

// 2.170.0: DBLE off at cuts, decided early. One thread per 4 x 4 patch at 3840 wide, as the black
// measure: a count of patches at each level (the max of R, G, B, 0-255) in [0..255], and in [256] the
// near-white (not warm) patches at 250 or more, of the finished picture as it enters the hold.
static const char kDblHist[] = R"(
Texture2D<float4> src : register(t0);
SamplerState smp : register(s0);
RWByteAddressBuffer o : register(u0);
cbuffer cb : register(b0) { float4 Act; float4 Keep; };   // 2.244.2: the picture without its bars and bottom 14% (left, top, right, bottom); 0 = not used   // 2.253.0: Keep: the part counted for the level, the white rules and the true brightest pixel (Ignore subtitles: without the bars and the bottom 14%)
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const float2 px = 1.0 / float2(960.0, 540.0);
	const float2 uv = (float2(id.xy) + 0.5) * px;
	uint was;
	// 2.253.0: Ignore subtitles: a patch left out counts as black (the picture's size stays the same for the area rules)
	if (!(uv.x >= Keep.x && uv.x < Keep.z && uv.y >= Keep.y && uv.y < Keep.w)) { o.InterlockedAdd(0, 1u, was); return; }
	float3 c = src.SampleLevel(smp, uv + px * float2(-0.25, -0.25), 0).rgb + src.SampleLevel(smp, uv + px * float2(0.25, -0.25), 0).rgb
		+ src.SampleLevel(smp, uv + px * float2(-0.25, 0.25), 0).rgb + src.SampleLevel(smp, uv + px * float2(0.25, 0.25), 0).rgb;
	const float over = max(c.r, max(c.g, c.b)) * 0.25;
	c = saturate(c * 0.25);
	const float m = max(c.r, max(c.g, c.b));
	const uint b = min((uint)(m * 255.0 + 0.5), 255u);
	if (over > 1.0) o.InterlockedAdd((1666 + min((uint)(over * 255.0 - 254.5), 63u)) * 4, 1u, was);
	o.InterlockedAdd(b * 4, 1u, was);
	if (m >= 250.0 / 255.0 && (c.r - c.b) <= 0.1 * c.r) o.InterlockedAdd(1024, 1u, was);
	// 2.244.2: DBLE+'s lift per area: the luma's histogram in [258..513] (its darkest and brightest content), 32 x 18 block
	// sums in [514..1089] and counts in [1090..1665] (for cuts)
	if (uv.x >= Act.x && uv.x < Act.z && uv.y >= Act.y && uv.y < Act.w) {
		const uint L = min((uint)(dot(c, float3(0.2126, 0.7152, 0.0722)) * 255.0 + 0.5), 255u);
		const uint2 bl = min((uint2)((uv - Act.xy) / (Act.zw - Act.xy) * float2(32.0, 18.0)), uint2(31, 17));
		o.InterlockedAdd((258 + L) * 4, 1u, was);
		o.InterlockedAdd((514 + bl.y * 32 + bl.x) * 4, L, was);
		o.InterlockedAdd((1090 + bl.y * 32 + bl.x) * 4, 1u, was);
	}
	// 2.241.0 (as DBLE 2.0, 2.235.0): DBLE+'s roll-off: the frame's true brightest pixel (every source pixel of this
	// patch, its brightest colour) in [257], not the patch average (a thin light is averaged down and clipped above it)
	uint W, H;
	src.GetDimensions(W, H);
	const uint x0 = id.x * W / 960u, y0 = id.y * H / 540u;
	const uint x1 = max((id.x + 1u) * W / 960u, x0 + 1u), y1 = max((id.y + 1u) * H / 540u, y0 + 1u);
	float mx = 0.0;
	for (uint y = y0; y < y1 && y < H; y++)
		for (uint x = x0; x < x1 && x < W; x++) {
			const float3 t = clamp(src.Load(int3(x, y, 0)).rgb, 0.0, 2.0);   // over 1 only in 16-bit float
			mx = max(mx, max(t.r, max(t.g, t.b)));
		}
	o.InterlockedMax(1028, asuint(mx), was);
}
)";

// The shown frame's DBLE state: 1 = the player switches DBLE off.
bool CDX11VideoProcessor::DbleOffShown() const
{
	if (m_ClipGuard.DbleDarkOff()) return true;   // 2.171.0: DBLE only in dark scenes: not a dark scene
	if (!m_ClipGuard.DbleCutActive()) return false;
	if (m_dbEarly) return m_laserShownSeq >= 0 && DbleFlag(m_laserShownSeq) >= 1;
	return m_ClipGuard.DbleWantOff();
}

// Reads back the measurements that are ready, then gives the early model each frame in order.
void CDX11VideoProcessor::DbleCollect()
{
	for (int i = 0; i < 8; i++) {
		if (m_dblStageKey[i] == LLONG_MIN || !m_dblStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_dblStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		const UINT* h = (const UINT*)ms.pData;
		// the level of the brightest 0.05% of the picture (518400 patches), and the tiny pure white rule
		// (0.02% near-white at 250 or more counts as level 0.94), as ClipGuard's own measure
		UINT acc = 0;
		int b = 255;
		for (; b > 0; b--) { acc += h[b]; if (acc >= 259) break; }
		float p = (float)b / 255.0f;
		if (h[256] >= 104) p = std::max(p, 0.94f);
		// 2.233.0 (2.239.0: for DBLE off at cuts' early model): DBLE High's rule as measured on 13 Dec 2026 (FPGA level
		// register 0x01B6 against white patches on a dark background): a bright area under 0.05% of the screen is
		// ignored, 0.1% pulls the level 77.5% of the way up, 1% or more all the way; in between blended on the area's
		// log. Every brightness level is tried from the top: it asks for its light (signal ^ 2.15) weighted by the area
		// at that level or brighter, and the frame's level is the highest of those, never below 20% (5x).
		float dbT = 0.0f, dbA = 0.0f;
		{
			const float F = 0.20f;
			UINT cum = 0;
			dbT = F;
			for (int bb = 255; bb >= 0; bb--) {
				cum += h[bb];
				const float lin = std::pow((float)bb / 255.0f, 2.15f);
				if (lin <= F) break;
				const float A = (float)cum / 518400.0f;
				float s;
				if (A < 0.0005f) s = 0.0f;
				else if (A < 0.001f) s = 0.775f * std::log(A / 0.0005f) / std::log(2.0f);
				else if (A < 0.01f) s = 0.775f + 0.225f * std::log10(A / 0.001f);
				else s = 1.0f;
				const float c = F + (lin - F) * s;
				if (c > dbT) { dbT = c; dbA = A; }
			}
		}
		// 2.241.0: DBLE+: the same rule, down to its own floor (2.244.15: Deepest dimming; was 8x)
		float d2T = DpFloor(), d2A = 0.0f;
		{
			const float F = DpFloor(), G = m_sigGamma;   // 2.244.6: was 2.15: the gamma the signal is shown with (LutGammaUpdate)
			// 2.251.0: Stay dark. 0 Off: as 2.244.4 (below); 1 Mild: the rule alone;
			// 2 Strong: the rule alone, a bright area counted 3x smaller; 3 Max: 10x smaller. The rise time keeps the real area (d2A).
			const int sd = DpStayDark();
			const float aDiv = sd == 2 ? 3.0f : sd == 3 ? 10.0f : 1.0f;
			UINT cum = 0;
			for (int bb = 255; bb >= 0; bb--) {
				cum += h[bb];
				const float lin = std::pow((float)bb / 255.0f, G);
				if (lin <= F) break;
				const float A = (float)cum / 518400.0f;
				const float As = A / aDiv;
				float s;
				if (As < 0.0005f) s = 0.0f;
				else if (As < 0.001f) s = 0.775f * std::log(As / 0.0005f) / std::log(2.0f);
				else if (As < 0.01f) s = 0.775f + 0.225f * std::log10(As / 0.001f);
				else s = 1.0f;
				const float cc = F + (lin - F) * s;
				if (cc > d2T) { d2T = cc; d2A = A; }
			}
			// 2.244.4: halfway between that and the light the brightest 0.05% needs (b, above); Stay dark Off only
			if (sd == 0) d2T = 0.5f * (d2T + std::max(F, std::pow((float)b / 255.0f, G)));
		}
		float pkTrue = 0.0f;
		memcpy(&pkTrue, &h[257], sizeof(float));
		pkTrue = std::clamp(pkTrue, 0.0f, m_carry ? 1.25f : 1.0f);
		double sumL = 0.0; UINT nL = 0;   // 2.240.0: the average level, for DBLE+'s cuts
		for (int bb = 0; bb < 256; bb++) { sumL += (double)h[bb] * bb; nL += h[bb]; }
		const float avg = nL ? (float)(sumL / nL / 255.0) : 0.0f;
		if (m_dpOn) DlNumbers(h + 258, m_dblStageKey[i]);   // 2.244.2: the lift per area: the frame's range, blocks; 2.244.4: and DBLE+'s cuts, with either lift
		DbRes& r = m_dbRes[(size_t)(m_dblStageKey[i] & 63)];
		for (int j = 0; j < 256; j++) r.hh[j] = (float)h[j];   // 2.244.23
		for (int j = 0; j < 64; j++) r.ho[j] = (float)h[1666 + j];
		m_pDeviceContext->Unmap(m_dblStage[i], 0);
		r.key = m_dblStageKey[i];
		r.p = p;
		r.dbT = dbT; r.dbA = dbA; r.avg = avg;
		r.d2T = d2T; r.d2A = d2A; r.pk = pkTrue;
		m_dblStageKey[i] = LLONG_MIN;
	}
	if (m_dbProc == LLONG_MIN || m_dbLastKey == LLONG_MIN) return;
	for (;;) {
		const long long k = m_dbProc + 1;
		if (k > m_dbLastKey) break;
		const DbRes& r = m_dbRes[(size_t)(k & 63)];
		float p, dT, dA, avg, d2T, d2A;
		const bool noPic = r.key == k ? r.pk <= 0.02f : m_dpLastNoPic;   // 2.244.5: laser off on black's 2%, on the frame's true brightest pixel
		if (r.key == k) { p = r.p; dT = r.dbT; dA = r.dbA; avg = r.avg; d2T = r.d2T; d2A = r.d2A; }
		else if (m_dbLastKey - k > 6) { p = m_dbLastP; dT = m_dbLastT; dA = m_dbLastA; avg = m_dpLastAvg; d2T = m_dpLastT; d2A = m_dpLastA; m_dbLost++; }   // never came back: as the frame before it
		else break;
		bool trig = false;
		const int f = m_dbEarly && !m_dpOn ? m_ClipGuard.EarlyStep(p, dT, dA, trig) : 0;   // 2.244.0: not while DBLE+ holds (its own rule below)   // 2.177.0: only with DBLE off at cuts on
		m_dbFlagKey[(size_t)(k & 63)] = k;
		m_dbFlag[(size_t)(k & 63)] = (BYTE)f;
		{	// 2.177.0: iris in dark scenes; 2.178.0 / 2.179.0: the rules in the header, on each frame's own level
			const int below = std::clamp((int)m_view.irisBelow, 1, 245);
			const int openAt = std::max(std::clamp((int)m_view.irisOpen, 1, 255), below + 10);
			const float lv = p * 255.0f;
			const bool black = lv <= kIrisBlack;                    // no scene: laser off on black's frames
			const bool dark = !black && lv < (float)below;
			const bool bright = lv >= (float)openAt;
			const int fps = m_rtAvgTimePerFrame > 0 ? std::clamp((int)llround(10000000.0 / (double)m_rtAvgTimePerFrame), 20, 120) : 24;
			const long long brake = 5LL * fps;                      // no close within 5 s of the last open
			const int closeRun = m_ClipGuard.HoldFrames() >= 48 ? kIrisCloseRunLong : kIrisCloseRun;
			auto mark = [&](BYTE v, long long from) {   // 2.244.14: from that frame on (was every frame still to be shown: over a second early with 48 held)
				for (int j = 1; j <= 63; j++) {
					const long long q = k - j;
					if (q >= 0 && q >= from && m_dbFlagKey[(size_t)(q & 63)] == q) m_irFlag[(size_t)(q & 63)] = v;
				}
			};
			if (black) m_irBlackRun++; else m_irBlackRun = 0;
			if (!m_irOn) { m_irClosedM = false; m_irDarkRun = 0; m_irBrightRun = 0; }
			else if (!m_irClosedM) {
				if (dark) { if (m_irDarkRun++ == 0) m_irDarkFrom = k; }
				else if (!black) m_irDarkRun = 0;                               // a brighter frame: the count starts again
				else if (m_irBlackRun >= kIrisBlackRun) m_irDarkRun = 0;        // a real black: what follows is judged on its own
				if (m_irDarkRun >= closeRun) {
					const bool wait = m_irOpenKey != LLONG_MIN && k - m_irOpenKey < brake;
					if (!wait) {
						m_irClosedM = true;
						m_irBrightRun = 0;
						long long from = m_irDarkFrom - kIrisLead;
						if (m_irOpenKey != LLONG_MIN) from = std::max(from, m_irOpenKey + brake);
						mark(1, from);
						m_irCloses++;
						char t[400];
						sprintf_s(t, "Iris in dark scenes: CLOSE decided at measured frame %lld (%d frames under the line; DBLE level %.1f, closes below %d%s), %lld frames before it is shown (shown frame %lld), closes so far %u",
							k, m_irDarkRun, lv, below, m_irWaitLogged ? "; held back until 5 s after the last open" : "", m_laserShownSeq >= 0 ? k - m_laserShownSeq : -1LL, m_laserShownSeq, m_irCloses);
						LaserLogLine(t);
						m_irWaitLogged = false;
					} else if (!m_irWaitLogged) {
						m_irWaitLogged = true;
						char t[360];
						sprintf_s(t, "Iris in dark scenes: a dark scene at measured frame %lld (DBLE level %.1f, closes below %d) waits: the iris opened %lld frames before (5 s = %lld)", k, lv, below, k - m_irOpenKey, brake);
						LaserLogLine(t);
					}
				} else m_irWaitLogged = false;
			} else {
				if (bright) m_irBrightRun++; else m_irBrightRun = 0;
				if (m_irBrightRun >= kIrisOpenRun) {
					m_irClosedM = false;
					m_irOpenKey = k - m_irBrightRun + 1 - kIrisLead;   // where it opens
					m_irBrightRun = 0; m_irDarkRun = 0; m_irWaitLogged = false;
					mark(0, m_irOpenKey);   // the switch goes out just before the brighter scene shows
					char t[360];
					sprintf_s(t, "Iris in dark scenes: open decided at measured frame %lld (DBLE level %.1f, opens at %d; %d frames in a row), %lld frames before it is shown (shown frame %lld)",
						k, lv, openAt, (int)kIrisOpenRun, m_laserShownSeq >= 0 ? k - m_laserShownSeq : -1LL, m_laserShownSeq);
					LaserLogLine(t);
				}
			}
			m_irFlag[(size_t)(k & 63)] = m_irClosedM ? 1 : 0;
		}
		{	// 2.244.0: DBLE+ holds the laser all the time (LALD-DESIGN 10): every frame's light share, by DBLE 2.0's rule and
			// speeds, down to DpFloor. 2.244.2: on every scene; DBLE off at cuts and DBLE only in dark scenes
			// don't apply, nothing forces the laser to full (a forced full laser overshot: 12.5 to 100% for a frame needing 24%).
			// 2.244.4: here only what the frame asks for; its level is worked out once the frames after it are in (DpLevels)
			const size_t ki = (size_t)(k & 63);
			const bool blkF = p * 255.0f <= 5.0f;   // DBLE 2.0's black: the brightest 0.05% at 2% or below (laser off on black's frames)
			m_dpAvgA[ki] = avg;
			m_lzAvgMin = std::min(m_lzAvgMin, avg); m_lzAvgMax = std::max(m_lzAvgMax, avg);   // 2.241.1
			m_dpF[ki].key = k;
			m_dpF[ki].t = blkF ? DpFloor() : std::clamp(d2T, DpFloor(), 1.0f);
			m_dpF[ki].a = d2A;
			m_dpF[ki].noPic = noPic;
			m_dpLastNoPic = noPic;
			m_dpLastAvg = avg; m_dpLastT = d2T; m_dpLastA = d2A;
		}
		if (trig) {
			// DBLE goes off already on the frames before this one (those not yet shown)
			const int lead = std::clamp((int)m_view.dbleLead, 0, 22);
			for (int j = 1; j <= lead; j++) {
				const long long q = k - j;
				if (q >= 0 && m_dbFlagKey[(size_t)(q & 63)] == q && m_dbFlag[(size_t)(q & 63)] == 0) m_dbFlag[(size_t)(q & 63)] = 1;
			}
			char t[220];
			sprintf_s(t, "DBLE off at cuts (early): frame %lld needs the laser (DBLE level %.0f, laser was %.0f%%), seen %lld frames before it is shown (shown frame %lld), window %u, lost %u",
				k, p * 255.0f, m_dbLaserBefore * 100.0f, m_laserShownSeq >= 0 ? k - m_laserShownSeq : -1LL, m_laserShownSeq, m_ClipGuard.DbleCutCount(), m_dbLost);
			LaserLogLine(t);
		}
		m_dbLaserBefore = m_ClipGuard.EarlyLaser();
		m_dbProc = k;
		m_dbLastP = p; m_dbLastT = dT; m_dbLastA = dA;
	}
	DpLevels();   // 2.244.4
}

// 2.241.0: DBLE+: DBLE 2.0's timing (2.233.0, stock DBLE measured 13 Dec 2026 from the FPGA's level
// register and live currents), down to DpFloor: up at once for a bright area of half the screen or more, about 0.6 s at
// 10%, about 2.5 s at 1% or less (blended on the area's log); down a steady fall reaching the new level about 2.5 s later.
// Black frames (laser off on black's) aim for the floor.
float CDX11VideoProcessor::DpRiseTime(float A)
{
	if (A >= 0.5f) return 0.0f;
	if (A >= 0.1f) return 0.6f * (1.0f - std::log(A / 0.1f) / std::log(5.0f));
	if (A >= 0.01f) return 2.5f + (0.6f - 2.5f) * std::log10(A / 0.01f);
	return 2.5f;
}

int CDX11VideoProcessor::DpNewShot(long long g)   // 1 = frame g starts a shot, 0 = it doesn't, -1 = not known yet
{
	const DpFrame& f = m_dpF[(size_t)(g & 63)];
	const DpFrame& b = m_dpF[(size_t)((g - 1) & 63)];
	if (f.key == g && (f.fresh || (b.key == g - 1 && b.noPic && !f.noPic))) return 1;   // 2.250.12: only when the slot is frame g (the faces look further ahead than is measured)
	const int c = DlChange(g);
	return c == 1 ? 1 : c < 0 ? -1 : 0;
}

// 2.244.13: the grey laser test's plan: the laser's share for frame n since its start: 4 s at 15%, then 2 s at 50% and 2 s at 15%, over
// and over, straight up and down (test only: a film never goes straight down). 15% is the lowest at which the clip's grey (104 of 255) still
// fits under what the laser can show, at gamma 2.2 too, so nothing is rolled off.
float CDX11VideoProcessor::DpTestPlan(long long n)
{
	return n < 96 || (n - 96) % 96 >= 48 ? 0.15f : 0.50f;
}
// 2.244.14: the level changes by at most kDpStep (10%) from one frame to the next, up or down, everywhere; a bigger change is
// spread over as many frames as it needs (12.5 to 100%: 22), and the lift follows each frame's own share. Inside a shot a rise ends on
// the frame that needs it: it starts up to kDpLead frames before (a small light's as long before as its own rise takes, a large bright
// area's only as long before as kDpStep needs). It never starts before a new shot (a cut, the first picture after black or after a
// skip): the shot before is left alone, and the laser climbs after it to the most the shot asks for in the frames seen ahead, and in
// those doesn't go under what is still to come. Down is always slow, at cuts too. m_dpAim: the level wanted, m_dpL the level
// given; m_dpLag: how far behind what came without being seen ahead (a short hold, a lost frame), made up at the speeds above. A
// frame's level is worked out when the frames it looks at are in (with the 3 more that tell a cut), at the latest 12 frames before it shows.
// faster up after a cut and out of black (kDpQuick); down, inside a shot and before a cut as above.
void CDX11VideoProcessor::DpLevels()
{
	const float dt = m_rtAvgTimePerFrame > 0 ? (float)((double)m_rtAvgTimePerFrame / 10000000.0) : (1.0f / 23.976f);
	const long long next = m_cgSeq + 1 - (long long)m_ClipGuard.HoldFrames();   // the frame about to be shown
	for (;;) {
		const long long k = m_dpProc + 1;
		if (k > m_dbProc || (k + kDpLead + 3 > m_dbProc && k > next + 12)) break;
		const DpFrame& q = m_dpF[(size_t)(k & 63)];
		const float was = m_dpL;
		if (!m_dpOn) { m_dpRun = false; m_dpL = 1.0f; m_dpQuick = 0; m_dpClimb = 0; }
		else {
			bool black = false;   // the first picture frame after black
			const bool first = !m_dpRun;   // down from the full laser before it
			m_dpRun = true;
			if (first || DpNewShot(k) == 1) {   // 2.244.5
				float need = q.t;
				m_dpStartTo = k;
				for (int j = 1; j <= kDpLead; j++) {
					const DpFrame& f = m_dpF[(size_t)((k + j) & 63)];
					if (k + j > m_dbProc || f.key != k + j || DpNewShot(k + j) != 0 || DlChange(k + j) == 3) break;   // 2.282.0: nor past a change of shot
					need = std::max(need, f.t);
					m_dpStartTo = k + j;
				}
				if (first || need > was) m_dpFall = false;
				m_dpAim = first ? need : std::max(was, need);
				m_dpLag = 0.0f; m_dpLagRate = 0.0f;
				{
					const DpFrame& pb = m_dpF[(size_t)((k - 1) & 63)];
					const bool plus = !first;   // EBL+ too (not for it before)
					black = plus && pb.key == k - 1 && pb.noPic && !q.noPic;
					const bool mark = plus && !black && DlChange(k) == 1, again = mark && k > m_dpMarkAt && k - m_dpMarkAt <= 3;
					if (mark) m_dpMarkAt = k;
					if (!again) m_dpQuick = mark ? 3 : 0;
				}
				m_dpClimb = 0;
			}
			else if (DlChange(k) == 3) {
				// 2.282.0 (Peter, 1 Jan 2027: "I would prefer that the laser never come up on that dark scene", "Let's try half a second"):
				// a change of shot (2.250.12's, the one that flows) to a shot that asks for more. Nothing rises for it before it (the
				// look-ahead below stops at the change); from its first frame the laser climbs to the most its start asks for (the frames
				// seen ahead, up to the next change) in half a second, by the same share each frame, whatever the size of the step
				// (never slower than kDpStep). First Blood 0:51:00: 5% to 51% over the dark scene's last 1.2 s ("the laser gave up").
				float need = q.t; long long to = k;
				for (int j = 1; j <= kDpLead; j++) {
					const DpFrame& f = m_dpF[(size_t)((k + j) & 63)];
					if (k + j > m_dbProc || f.key != k + j || DpNewShot(k + j) != 0 || DlChange(k + j) == 3) break;
					need = std::max(need, f.t); to = k + j;
				}
				if (need > was) {
					m_dpStartTo = to; m_dpAim = need; m_dpLag = 0.0f; m_dpLagRate = 0.0f; m_dpFall = false;
					m_dpClimb = std::max(1, (int)std::lround(0.5f / dt));
					m_dpClimbR = std::max(kDpStep, std::pow(need / std::max(was, kDpDeepest), 1.0f / (float)m_dpClimb));
				}
			}
			float low = q.t;   // what it may come down to now: at a shot's start not under what the rest of that start asks for
			const float dur = DpRiseTime(q.a);
			const bool seen = k <= m_dpSeen && dur >= dt;
			if (!seen && q.t > m_dpAim) {   // first what wasn't seen coming, or a large bright area
				m_dpLag += q.t - m_dpAim;
				m_dpAim = q.t;
				m_dpFall = false;
				if (dur <= dt) m_dpLag = 0.0f; else m_dpLagRate = std::max(m_dpLagRate, m_dpLag / dur);
			}
			float up = std::max(0.0f, q.t - m_dpAim), hi = q.t, g = 1.0f, least = q.t; bool soft = false;   // this frame's step up, the most asked for from here on   // 2.250.12: soft = past a shot change (it flows)
			for (int j = 1; j <= kDpLead; j++) {
				const DpFrame& f = m_dpF[(size_t)((k + j) & 63)];
				if (k + j > m_dbProc || f.key != k + j || DpNewShot(k + j) != 0) break; if (DlChange(k + j) == 3) break;   // a new shot, or not known yet   // 2.250.12: a change of shot that flows was looked past (soft)   // 2.282.0: no longer: nothing rises before it
				m_dpSeen = k + j;
				if (k + j <= m_dpStartTo) low = std::max(low, f.t);
				g *= kDpStep;
				least = std::max(least, f.t / g);   // the least it must have now to be there in j frames at kDpStep a frame
				if (!soft && DpRiseTime(f.a) < (float)j * dt) continue;   // 2.250.12: past a shot change the rise is spread over the look-ahead (small steps), whatever the area
				hi = std::max(hi, f.t);
				up = std::max(up, (f.t - m_dpAim) / (float)(j + 1));
			}
			hi = std::max(hi, least);
			up = std::max(up, least - m_dpAim);
			if (up > 0.0f) { m_dpAim += up; m_dpFall = false; }
			if (m_dpLag > 0.0f && m_dpAim > hi) {   // less is asked for than the laser is still rising to
				const float x = std::min(m_dpLag, m_dpAim - hi);
				m_dpAim -= x; m_dpLag -= x;
			}
			const float most = std::max({ was, hi, low });
			if (m_dpLag <= 0.0f && m_dpAim > most) { m_dpAim = most; m_dpFall = false; }   // still climbing to what is no longer asked for
			if (up <= 0.0f && m_dpLag <= 0.0f && m_dpAim > low + 0.0005f) {
				if (!m_dpFall || std::fabs(low - m_dpFallTgt) > 0.005f) { m_dpFall = true; m_dpFallL0 = m_dpAim; m_dpFallTgt = low; }
				m_dpAim = std::max({ low, least, m_dpAim - (m_dpFallL0 - low) * dt / 2.5f });
			}
			m_dpLag = std::max(0.0f, m_dpLag - m_dpLagRate * dt);
			if (m_dpLag <= 0.0f) m_dpLagRate = 0.0f;
			float top = was * kDpStep;   // the most it may have now
			if (black) top = std::max(top, least);
			else if (m_dpClimb > 0) { top = was * m_dpClimbR; m_dpClimb--; }   // 2.282.0: the half second after a change of shot
			else if (m_dpQuick > 0) top = was * kDpQuick[3 - m_dpQuick--];
			m_dpL = std::clamp(std::clamp(m_dpAim - m_dpLag, was / kDpStep, top), kDpDeepest, 1.0f);
		}
		if (m_dpOn && m_view.magic == 0x56574543 && m_view.dpTest == 1) {   // 2.244.8: the grey laser test's plan instead
			if (m_dpTestAt == LLONG_MIN || q.fresh) m_dpTestAt = k;
			m_dpL = DpTestPlan(k - m_dpTestAt);
		} else m_dpTestAt = LLONG_MIN;
		m_dpShareA[(size_t)(k & 63)] = m_dpL;
		m_dpKey[(size_t)(k & 63)] = k;
		m_dpProc = k;
	}
}

// DPKNEE BEGIN (2.244.23; scratchpad work\tied ev4.cpp, mode 2, is the tested version of this)
// Where one frame's roll-off would start, as a share of the ceiling C (what the laser shows, in signal): of the starts 0.75, 0.76 ... 0.95 the
// earliest whose detail left above 75% of C is within 0.002 of the best one's. Detail: the frame's patches above 75% of C, each counted by the
// log of how much the roll-off keeps of its steps there (its slope in log light), so nearly flat parts count heavily. cap: 0.95, back down to
// 0.75 as the level that 1% of the screen is at or above goes from C to 10% over it (no later start while much of the picture is over C).
static float DpKneeFor(const float* hh, float share, float pk, float gamE, float G, float& cap)
{
	const float C = std::pow(std::clamp(share, 0.0001f, 1.0f), 1.0f / G), P = std::max(std::pow(pk, gamE), C);
	float acc = 0.0f, q1 = 0.0f;
	for (int i = 255; i >= 0; i--) { acc += hh[i]; if (acc >= 5184.0f) { q1 = std::pow((float)i / 255.0f, gamE); break; } }
	const float x = q1 / C;
	cap = 0.75f + 0.20f * (x <= 1.0f ? 1.0f : std::clamp(1.0f - (x - 1.0f) / 0.10f, 0.0f, 1.0f));
	if (C >= 0.999f) return 0.75f;
	auto slope = [&](float m, float ks) {
		const float k = ks * C;
		if (P <= C + 0.005f || m <= k) return 1.0f;
		const float t = (m - k) / (P - k), r = (C - k) / (P - k), a = 1.0f / std::max(r, 1e-4f) - 1.0f, d = 1.0f + t * a, o = k + (P - k) * t / d;
		return m / (d * d) / o;
	};
	double sum = 0.0;
	for (int i = 1; i < 256; i++) if (std::pow((float)i / 255.0f, gamE) > 0.75f * C) sum += hh[i];
	if (sum <= 0.0) return 0.75f;
	float v[21], best = -1e30f;
	for (int j = 0; j <= 20; j++) {
		double s = 0.0;
		for (int i = 1; i < 256; i++) {
			const float m = std::pow((float)i / 255.0f, gamE);
			if (m > 0.75f * C && hh[i] > 0.0f) s += hh[i] * std::log(std::max(slope(m, 0.75f + 0.01f * j), 1e-3f));
		}
		v[j] = (float)(s / sum);
		best = std::max(best, v[j]);
	}
	for (int j = 0; j <= 20; j++) if (v[j] >= best - 0.002f) return 0.75f + 0.01f * j;
	return 0.75f;
}
// DPKNEE END

// DPROLL BEGIN (the tested version: scratchpad work\bench variants.h, rollk 2, rp 0.1)
// The roll-off by the shot's own levels hs (256, patches, averaged): for 17 ceilings between this frame's C and full, how far from 75% of the
// ceiling (0) to the ceiling (1) each of 256 levels up to the peak P goes, in log light. A level's share of the room goes by the square root of
// how many patches sit there, a tenth is shared out evenly, and no level gets more contrast than it had.
static void DpRollTable(const float* hs, float C, float P, float* t)
{
	for (int q = 0; q <= 16; q++) {
		const float Cp = C * powf(1 / C, q / 16.f), k = .75f * Cp, top = std::max(P, Cp * 1.0001f), Hh = log2f(1 / .75f);
		float w[255], d[255], tot = 0, dt = 0;
		for (int j = 0; j < 255; j++) {
			const float m0 = k + (top - k) * j / 255, m1 = k + (top - k) * (j + 1) / 255, a = m0 * 255, b = m1 * 255;   // hs: 320 levels, 255 = full
			d[j] = log2f(m1 / m0);
			float n = 0;
			for (int i = (int)a; i <= std::min((int)b, 319); i++) n += hs[i] * std::max(0.f, std::min(b, i + 1.f) - std::max(a, (float)i));
			w[j] = n / std::max(d[j], 1e-6f); tot += n; dt += d[j];
		}
		const float mean = std::max(tot, 1.f) / dt;
		for (float& z : w) z = .9f * sqrtf(z / mean) + .1f;
		for (int pass = 0; pass < 12; pass++) {
			float o[255];
			for (int j = 0; j < 255; j++) o[j] = (w[std::max(j - 2, 0)] + w[std::max(j - 1, 0)] + w[j] + w[std::min(j + 1, 254)] + w[std::min(j + 2, 254)]) / 5;
			std::copy(o, o + 255, w);
		}
		float la = 0, lb = 1000;
		for (int it = 0; it < 40; it++) {
			const float l = (la + lb) / 2;
			float sum = 0;
			for (int j = 0; j < 255; j++) sum += std::min(1.f, l * w[j]) * d[j];
			(sum < std::min(Hh, dt) ? la : lb) = l;
		}
		float u = 0;
		for (int j = 0; j < 255; j++) { t[q * 256 + j] = u / Hh; u += std::min(1.f, la * w[j]) * d[j]; }
		t[q * 256 + 255] = std::min(u / Hh, 1.f);
	}
}
// DPROLL END

// The table for the shown frame, from the measured frames a to b of its shot (DpKnee's), bound to t5
bool CDX11VideoProcessor::DpRollSet(long long a, long long b, float gamE, float C, float P)
{
	float hs[320] = {};
	int n = 0;
	for (long long g = a; g <= b; g++) {
		const DbRes& r = m_dbRes[(size_t)(g & 63)];
		if (r.key != g) continue;
		n++;
		for (int i = 0; i < 256; i++) {
			float c = r.hh[i];
			if (i == 255) for (int j = 1; j < 64; j++) c -= r.ho[j];
			if (c <= 0.0f) continue;
			if (gamE == 1.0f) { hs[i] += c; continue; }
			// measured before the output gamma: its level as drawn, shared between the two steps it falls in
			const float x = std::pow((float)i / 255.0f, gamE) * 255.0f;
			const int j = std::min((int)x, 254);
			hs[j] += c * (1.0f - (x - j)); hs[j + 1] += c * (x - j);
		}
		for (int i = 1; i < 64; i++) if (r.ho[i] > 0.0f) hs[std::clamp((int)(std::pow((255.0f + i) / 255.0f, gamE) * 255.0f + 0.5f), 255, 319)] += r.ho[i];   // over full
	}
	if (n < 1) return false;
	for (float& h : hs) h /= (float)n;
	float t[17 * 256];
	DpRollTable(hs, std::clamp(C, 0.05f, 0.999f), P, t);
	if (!m_dpRollBuf) {
		D3D11_BUFFER_DESC bd = { sizeof(t), D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = 17 * 256;
		if (FAILED(m_pDevice->CreateBuffer(&bd, nullptr, &m_dpRollBuf)) || FAILED(m_pDevice->CreateShaderResourceView(m_dpRollBuf, &sd, &m_dpRollSrv))) { m_dpRollSrv.Release(); m_dpRollBuf.Release(); return false; }
	}
	m_pDeviceContext->UpdateSubresource(m_dpRollBuf, 0, nullptr, t, 0, 0);
	ID3D11ShaderResourceView* ps[1] = { m_dpRollSrv };
	m_pDeviceContext->PSSetShaderResources(5, 1, ps);
	return true;
}

float CDX11VideoProcessor::DpKnee(long long k, float gamE, long long& a, long long& b)
{
	a = b = k;
	auto ok = [&](long long g) { return g >= 0 && m_dbRes[(size_t)(g & 63)].key == g && m_dpKey[(size_t)(g & 63)] == g; };
	if (!ok(k)) return 0.75f;
	while (a > k - 15 && DpNewShot(a) == 0 && ok(a - 1)) a--;
	while (b < k + 12 && ok(b + 1) && DpNewShot(b + 1) == 0) b++;
	double s = 0.0, cs = 0.0; float capK = 0.95f; int n = 0;
	for (long long g = a; g <= b; g++) {
		const size_t i = (size_t)(g & 63);
		const float sh = m_dpShareA[i];
		if (m_dpKiKey[i] != g || m_dpKiSh[i] != sh || m_dpKiGam[i] != gamE) {
			m_dpKi[i] = DpKneeFor(m_dbRes[i].hh, sh, m_dbRes[i].pk, gamE, m_sigGamma, m_dpKiCap[i]);
			m_dpKiKey[i] = g; m_dpKiSh[i] = sh; m_dpKiGam[i] = gamE;
		}
		s += m_dpKi[i]; cs += m_dpKiCap[i]; n++;
		if (g == k) capK = m_dpKiCap[i];
	}
	return std::clamp(std::min((float)(s / n), std::min(capK, (float)(cs / n))), 0.75f, 0.95f);
}

// 2.244.0: the light share the laser gets for a frame, and its lift: the rule's, or full while a menu is up, the laser app is
// still starting, or the frame isn't measured (the look-ahead filling). 2.244.14: going from one to the other takes at most kDpStep
// a frame too (DpEase), but not while paused: no frames pass then, so at once.
float CDX11VideoProcessor::DpShare(long long key) const
{
	if (!m_dpOn || !m_dbMeasure || key < 0 || m_dpKey[(size_t)(key & 63)] != key) return 1.0f;
	const DpEase& e = key >= m_dpEase.at ? m_dpEase : m_dpEaseWas;
	const float a = m_dpShareA[(size_t)(key & 63)];
	float s = e.dim ? a : 1.0f;
	if (!m_dpPaused && e.at != LLONG_MIN && key - e.at < 40) {
		const float g = std::pow(kDpStep, (float)std::max(0LL, key - e.at + 1));
		s = e.dim && e.down ? std::max(a, e.from / g) : std::min(s, e.from * g);
	}
	return std::clamp(s, kDpDeepest, 1.0f);
}

// 2.244.14: from frame at on, dimmed or full, starting from the level from
void CDX11VideoProcessor::DpEaseTo(bool dim, long long at, float from)
{
	m_dpEaseWas = m_dpEase;
	m_dpEase.dim = dim; m_dpEase.at = at; m_dpEase.from = from;
	m_dpEase.down = at == LLONG_MIN || m_dpKey[(size_t)(at & 63)] != at || from >= m_dpShareA[(size_t)(at & 63)];
	if (at == LLONG_MIN) m_dpEaseWas = m_dpEase;
}

// ViewShared.dpOn: bits 0-3: 0 DBLE+ doesn't hold (stock DBLE), 1 it holds, 2 it holds and a menu is up, 3 it is starting;
// bit 4: the film is paused. Dimming goes on and off from 4 frames ahead (the player sends each frame's level ahead), paused at once.
void CDX11VideoProcessor::DpViewState(bool bypass)
{
	const int st = m_view.magic == 0x56574543 ? (m_view.dpOn & 15) : 0;
	const bool on = st >= 1 && !bypass && (m_ClipGuard.MeasuredMode() || m_view.dpProj == 1), dim = st == 1;
	const bool paused = m_view.magic == 0x56574543 && (m_view.dpOn & 16) != 0;
	if (on != m_dpOn) {
		m_dpOn = on;
		m_ClipGuard.EarlyReset();
		LaserLogLine(on ? "DBLE+: on" : "DBLE+: off");
	}
	m_dpState = st;
	if (paused != m_dpPaused) {   // 2.244.14: playing again: on from the level it was paused at
		if (!paused && m_laserShownSeq >= 0) {
			const float from = DpShare(m_laserShownSeq);
			DpEaseTo(m_dpDim, LLONG_MIN, from);
			DpEaseTo(m_dpDim, m_laserShownSeq + 1, from);
		}
		m_dpPaused = paused;
	}
	if (dim != m_dpDim) {
		m_dpDim = dim;
		const bool again = m_dpEase.at != LLONG_MIN && m_dpEase.at > m_laserShownSeq;   // the last change hasn't come up yet: this one instead of it
		const long long at = paused || m_laserShownSeq < 0 ? LLONG_MIN : again ? m_dpEase.at : m_laserShownSeq + 4;
		const DpEase before = m_dpEaseWas;
		DpEaseTo(dim, at, at == LLONG_MIN ? 1.0f : DpShare(at - 1));
		if (again && at != LLONG_MIN) m_dpEaseWas = before;
		char t[160];
		sprintf_s(t, "DBLE+: dimming %s from frame %lld (%s)", dim ? "on" : "off", at == LLONG_MIN ? m_laserShownSeq : at, st == 1 ? "playing" : st == 2 ? "a menu is up" : st == 3 ? "starting" : "DBLE+ doesn't hold");
		LaserLogLine(t);
	}
}

// The banner's DBLE+ lines (items: text and colour, 0 plain, 1 lit, 2 yellow; wide: the widest texts)
template <class I, class W> void CDX11VideoProcessor::DpBanner(I& items, W& wide) const
{
	const std::wstring nm = m_view.magic == 0x56574543 && m_view.dpProj == 1 ? L"EBL+" : L"DBLE+";   // 2.244.17
	if (!m_dpOn) {
		if (m_view.magic != 0x56574543 || m_view.dpWhy <= 0) return;
		static const wchar_t* kWhy[] = { L"", L"laser app not answering", L"projector not connected", L"reinstall the laser app (2.9.7)", L"the projector's values weren't read", L"not set by the projector", L"the laser is too hot", L"not a VisionMaster Max" };   // public 2.0.0: 7 = the Valerion is not a VisionMaster Max (its laser table differs)
		items.push_back({ nm + L" \u00B7 not holding: " + kWhy[std::clamp((int)m_view.dpWhy, 1, 7)], 2 });
		return;
	}
	wide.push_back(nm + L" \u00B7 full laser (bright scene)");
	wide.push_back(L"Currents 1020 / 585 / 725 \u00B7 39.4 \u00B0C, corrected at 39.4 \u00B0C");
	if (m_dpState == 3) { items.push_back({ nm + L" \u00B7 starting", 0 }); return; }
	// 2.263.0: the laser, lift and currents lines are the advanced banner's only; the Cockpit's dials show them
	if (m_view.advBanner != 1) return;
	if (m_dpShownShare < 0.999f) {
		const float C = std::pow(m_dpShownShare, 1.0f / m_sigGamma);
		items.push_back({ std::format(L"{} \u00B7 laser {:.0f}% \u00B7 {:.1f}x", nm, m_dpShownShare * 100.0f, 1.0f / m_dpShownShare), 1 });
		items.push_back({ std::format(L"{} {:.2f}x \u00B7 {}", m_dlShown ? (m_aiShown ? L"Lift AI per area, up to" : L"Lift per area, up to") : L"Lift", 1.0f / C, m_dpShownPk > C + 0.005f ? L"highlights rolled off" : L"everything fits"), 0 });   // 2.244.2: + per area
	} else {
		const wchar_t* why = m_dpState == 2 ? L"menu" : !m_dbMeasure ? L"Look-ahead over 12 needed" : m_laserShownSeq < 0 ? L"look-ahead filling" : L"bright scene";
		items.push_back({ std::format(L"{} \u00B7 full laser ({})", nm, why), 0 });
	}
	const int c = m_view.dpCur, t = m_view.dpTemp;
	if (c > 0 && t > 0) items.push_back({ std::format(L"Currents {} / {} / {} \u00B7 {:.1f} \u00B0C, corrected at {:.1f} \u00B0C", (c >> 20) & 1023, (c >> 10) & 1023, c & 1023, (t >> 16) / 100.0, (t & 0xFFFF) / 100.0), 0 });
}

// 2.244.2: DBLE+'s lift per area, from 2.230.2 (Look-Ahead Laser Dimming, per area over the frame's range; taken out in
// 2.232.0). The areas are an edge-following (guided) filter of log2 luminance (linear light, gamma 2.4), worked out as each
// frame enters the hold on a 960 x 540 grid over the picture, radius 16 grid steps (about 3% of the picture's height), and
// applied with each pixel's own light when drawn (area = A x pixel + B), so strong edges stay sharp.
static const char kDlDown[] = R"(
Texture2D<float4> src : register(t0);
RWStructuredBuffer<float2> o : register(u0);
cbuffer c : register(b0) { float4 P; uint4 Q; };   // P: the darkest real content, the picture's width, height; Q: left, top
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const uint x0 = Q.x + (uint)floor(id.x * P.y / 960.0), x1 = max(x0 + 1, Q.x + (uint)floor((id.x + 1) * P.y / 960.0));
	const uint y0 = Q.y + (uint)floor(id.y * P.z / 540.0), y1 = max(y0 + 1, Q.y + (uint)floor((id.y + 1) * P.z / 540.0));
	float s = 0.0, s2 = 0.0, n = 0.0;
	for (uint y = y0; y < y1; y++)
		for (uint x = x0; x < x1; x++) {
			const float3 l = pow(saturate(src.Load(int3(x, y, 0)).rgb), 2.4);
			const float lY = max(log2(max(dot(l, float3(0.2126, 0.7152, 0.0722)), 1e-6)), P.x);   // below the darkest real content: left out (noise)
			s += lY; s2 += lY * lY; n += 1.0;
		}
	o[id.y * 960 + id.x] = float2(s, s2) / max(n, 1.0);
}
)";
// box mean, radius 16, running sums: one thread per row (Q.w 0) or per column (Q.w 1)
static const char kDlBox[] = R"(
StructuredBuffer<float2> a : register(t0);
RWStructuredBuffer<float2> o : register(u0);
cbuffer c : register(b0) { float4 P; uint4 Q; };
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	const bool col = Q.w == 1;
	const int n = col ? 540 : 960, lines = col ? 960 : 540, R = 16;
	if ((int)id.x >= lines) return;
	const int base = col ? (int)id.x : (int)id.x * 960, step = col ? 960 : 1;
	float2 acc = float2(0.0, 0.0);
	int cnt = 0;
	for (int i = 0; i <= R && i < n; i++) { acc += a[base + i * step]; cnt++; }
	for (int x = 0; x < n; x++) {
		o[base + x * step] = acc / (float)cnt;
		const int add = x + R + 1, rem = x - R;
		if (add < n) { acc += a[base + add * step]; cnt++; }
		if (rem >= 0) { acc -= a[base + rem * step]; cnt--; }
	}
}
)";
static const char kDlAB[] = R"(
StructuredBuffer<float2> a : register(t0);
RWStructuredBuffer<float2> o : register(u0);
cbuffer c : register(b0) { float4 P; uint4 Q; };   // P.w: how strong an edge must be to hold (DpEdge)
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const float2 m = a[id.y * 960 + id.x];
	const float v = max(m.y - m.x * m.x, 0.0);
	const float A = v / (v + P.w);   // 2.230.2's: texture is smoothed over (an area reads as one), strong edges still hold
	o[id.y * 960 + id.x] = float2(A, m.x - A * m.x);
}
)";
static const char kDlStore[] = R"(
StructuredBuffer<float2> a : register(t0);
RWStructuredBuffer<uint> o : register(u0);
cbuffer c : register(b0) { float4 P; uint4 Q; };   // Q.z: where this frame's map starts
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const float2 m = a[id.y * 960 + id.x];
	o[Q.z + id.y * 960 + id.x] = f32tof16(m.x) | (f32tof16(m.y) << 16);
}
)";
// the shown frame's A, B averaged with those of the frames around it in the same shot (triangle weights)
static const char kDlTime[] = R"(
StructuredBuffer<uint> a : register(t0);
RWStructuredBuffer<uint> o : register(u0);
cbuffer c : register(b0) { uint4 sl[6]; float4 w[6]; uint4 n; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const uint i = id.y * 960 + id.x;
	float2 r = float2(0.0, 0.0);
	for (uint k = 0; k < n.x; k++) {
		const uint u = a[sl[k >> 2][k & 3] + i];
		r += w[k >> 2][k & 3] * float2(f16tof32(u & 0xffff), f16tof32(u >> 16));
	}
	o[i] = f32tof16(r.x) | (f32tof16(r.y) << 16);
}
)";

bool CDX11VideoProcessor::DlSetup()
{
	if (m_dlTried) return m_dlOk;
	m_dlTried = true;
	auto cs = [&](const char* src, CComPtr<ID3D11ComputeShader>& out) {
		CComPtr<ID3DBlob> b;
		return SUCCEEDED(CompileShader(src, nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &out));
	};
	bool ok = cs(kDlDown, m_pCSDl[0]) && cs(kDlBox, m_pCSDl[1]) && cs(kDlAB, m_pCSDl[2]) && cs(kDlStore, m_pCSDl[3]) && cs(kDlTime, m_pCSDl[4]);
	// [0] the last 64 frames' packed A, B; [1] [2] [3] working; [4] the shown frame's
	const UINT N = 960 * 540;
	const UINT cnt[5] = { N * 64, N, N, N, N }, stride[5] = { 4, 8, 8, 8, 4 };
	for (int i = 0; i < 5 && ok; i++) {
		D3D11_BUFFER_DESC bd = { cnt[i] * stride[i], D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride[i] };
		ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_dlBuf[i]));
		if (ok) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
			ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = cnt[i];
			ok = SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_dlBuf[i], &ud, &m_dlUav[i]));
		}
		if (ok) {
			D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
			sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = cnt[i];
			ok = SUCCEEDED(m_pDevice->CreateShaderResourceView(m_dlBuf[i], &sd, &m_dlSrv[i]));
		}
	}
	D3D11_BUFFER_DESC cd = { 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_dlCB));
	cd.ByteWidth = 208;
	ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_dlCBT));
	m_dlOk = ok;
	for (auto& k : m_dlMapKey) k = LLONG_MIN;
	LaserLogLine(ok ? "DBLE+: lift per area: ready" : "DBLE+: lift per area failed to set up: the whole picture is lifted");
	return ok;
}

void CDX11VideoProcessor::DlRelease()
{
	for (auto& c : m_pCSDl) c.Release();
	m_pCSLa.Release(); m_laUav.Release(); m_laBuf.Release(); m_laCB.Release(); for (auto& s : m_laStage) s.Release();   // 2.262.1
	m_laTried = m_laOk = false; for (auto& b : m_laBusy) b = false; m_laAvg = -1.0f;
	for (int i = 0; i < 5; i++) { m_dlUav[i].Release(); m_dlSrv[i].Release(); m_dlBuf[i].Release(); }
	m_dlCB.Release(); m_dlCBT.Release();
	for (auto& k : m_dlMapKey) k = LLONG_MIN;
	m_dlTried = m_dlOk = false;
}

void CDX11VideoProcessor::DlPass(int cs, ID3D11ShaderResourceView* in, int out, ID3D11Buffer* cb, UINT gx, UINT gy)
{
	ID3D11UnorderedAccessView* uav[1] = { m_dlUav[out] };
	m_pDeviceContext->CSSetConstantBuffers(0, 1, &cb);
	m_pDeviceContext->CSSetShaderResources(0, 1, &in);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetShader(m_pCSDl[cs], nullptr, 0);
	m_pDeviceContext->Dispatch(gx, gy, 1);
	ID3D11ShaderResourceView* nsrv[1] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 1, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
}

// A held frame's areas into the ring (2.244.7: once its own numbers are back, a frame or two after it came in: DlHeld)
void CDX11VideoProcessor::DlStats(const Tex2D_t* in, long long key, const CRect& rect)
{
	if (!in || !in->pShaderResource || rect.Width() <= 0 || rect.Height() <= 0 || !DlSetup()) return;
	const int slot = (int)(key & 63);
	auto cb = [&](UINT col) {
		struct { float p[4]; UINT q[4]; } c = { { m_dl[slot].lo, (float)rect.Width(), (float)rect.Height(), DpEdge(m_dl[slot].hi - m_dl[slot].lo) },
			{ (UINT)std::max(0L, (long)rect.left), (UINT)std::max(0L, (long)rect.top), (UINT)slot * 960 * 540, col } };
		m_pDeviceContext->UpdateSubresource(m_dlCB, 0, nullptr, &c, 0, 0);
	};
	cb(0); DlPass(0, in->pShaderResource, 1, m_dlCB, 120, 68);   // log light and its square -> [1]
	DlPass(1, m_dlSrv[1], 2, m_dlCB, 9, 1);                      // rows -> [2]
	cb(1); DlPass(1, m_dlSrv[2], 3, m_dlCB, 15, 1);              // columns -> [3]: their means
	DlPass(2, m_dlSrv[3], 2, m_dlCB, 120, 68);                   // A, B -> [2]
	cb(0); DlPass(1, m_dlSrv[2], 3, m_dlCB, 9, 1);               // rows -> [3]
	cb(1); DlPass(1, m_dlSrv[3], 2, m_dlCB, 15, 1);              // columns -> [2]: mean A, mean B
	DlPass(3, m_dlSrv[2], 0, m_dlCB, 120, 68);                   // packed into the ring
	m_dlMapKey[slot] = key;
}

// 2.244.7: the areas of the held frames whose numbers have come back, oldest first, each once, with its own darkest content (was: as the
// frame came in, with the last measured frame's: after a cut the shot before's). One a frame; up to 3 to catch up.
void CDX11VideoProcessor::DlHeld(const CRect& rect)
{
	const int ring = (int)m_ClipGuardDelayRing, have = (int)std::min(m_ClipGuardDelayN, m_ClipGuardDelayRing - 1);   // the frames before the newest (at m_ClipGuardDelayPos)
	for (int age = have, done = 0; age >= 0 && done < 3; age--) {
		const int i = ((int)m_ClipGuardDelayPos + ring - age) % ring;
		const long long g = m_cgSlotSeq[i];
		if (m_dl[(size_t)(g & 63)].key != g || m_dlMapKey[(size_t)(g & 63)] == g) continue;
		DlStats(&m_ClipGuardDelay[i], g, rect);
		done++;
	}
}

// A frame's numbers, read back: the luma's histogram h[0..255], block sums h[256..831] and counts h[832..1407]
void CDX11VideoProcessor::DlNumbers(const UINT* h, long long key)
{
	DlFrame& q = m_dl[(size_t)(key & 63)];
	q = DlFrame();
	double n = 0.0, nz = 0.0, lin = 0.0;
	for (int i = 0; i < 256; i++) { n += h[i]; if (i) nz += h[i]; lin += h[i] * std::pow(i / 255.0, 2.4); }
	if (n <= 0.0) return;
	int p05 = 1, p90 = 0, p995 = 0;   // the darkest real content: the 5th percentile of the codes above black (0)
	double c = 0.0;
	if (nz > 0.0) for (int i = 1; i < 256; i++) { c += h[i]; if (c >= 0.05 * nz) { p05 = i; break; } }
	c = 0.0; bool got90 = false;
	for (int i = 0; i < 256; i++) {
		c += h[i];
		if (!got90 && c >= 0.90 * n) { p90 = i; got90 = true; }
		if (c >= 0.995 * n) { p995 = i; break; }
	}
	q.lo = (float)(2.4 * std::log2(p05 / 255.0));
	// 2.244.7: everything from the scene's average light up gets all of the lift (was: only its brightest 0.5%, so a face in a dark
	// scene got about half); never above that brightest 0.5%
	q.hi = std::max((float)std::min(std::log2(std::max(lin / n, 1e-6)), 2.4 * std::log2(std::max(p995, 1) / 255.0)), q.lo + 0.5f);
	q.lv = (float)std::clamp((lin / n + std::pow(p90 / 255.0, 2.4)) * 0.5 / 0.2 * 100.0, 0.1, 100.0);   // how light the scene is, for cuts
	for (int i = 0; i < 16; i++) { double s2 = 0.0; for (int j = 0; j < 16; j++) s2 += h[i * 16 + j]; q.hist[i] = (float)(s2 / n); }
	for (int i = 0; i < 576; i++) q.blk[i] = h[832 + i] ? (float)h[256 + i] / h[832 + i] / 255.0f : -1.0f;
	q.key = key;
}

// Is frame g a cut (1), movement inside a shot (2) or neither (0)? -1: not known yet (it needs the 3 frames after it). A cut: a
// big change from the frame before (block means over 8% on average and the histogram over 30%), or 2 stops of scene light,
// still there 3 frames later
int CDX11VideoProcessor::DlChange(long long g)
{
	// (EBL+ too): a measurement that never came back (m_dbProc is past it) left this not known for good, for its frame and the
	// one 3 before it, and DBLE+'s look-ahead stopped there; a cut on the frame after it was missed. Now: such a frame is no cut itself (it has
	// the level of the one before it), the one after it is compared with the one before it, and 2 or 1 frames later serve for 3
	auto got = [&](long long k) { return m_dl[(size_t)(k & 63)].key == k; };
	auto gone = [&](long long k) { return m_dbProc != LLONG_MIN && k <= m_dbProc && k > m_dbProc - 60 && !got(k); };
	if (gone(g)) return 0;
	long long at3 = g + 3, at0 = g - 1;
	while (at3 > g + 1 && gone(at3)) at3--;
	if (gone(at0) && got(g - 2)) at0 = g - 2;
	DlFrame& a = m_dl[(size_t)(g & 63)];
	const DlFrame& b = m_dl[(size_t)(at0 & 63)];
	const DlFrame& l = m_dl[(size_t)(at3 & 63)];
	if (a.key != g || l.key != at3) return -1;
	if (a.chg >= 0) return a.chg;
	if (b.key != at0) return a.chg = 0;
	auto diff = [](const DlFrame& x, const DlFrame& y, double& blk, double& hd) {
		double s1 = 0.0, s2 = 0.0; int n1 = 0;
		for (int i = 0; i < 576; i++) if (x.blk[i] >= 0.0f && y.blk[i] >= 0.0f) { s1 += std::fabs(x.blk[i] - y.blk[i]); n1++; }
		for (int i = 0; i < 16; i++) s2 += std::fabs(x.hist[i] - y.hist[i]);
		blk = n1 ? s1 / n1 : 0.0; hd = s2 * 0.5;
	};
	double b1, h1, b2, h2;
	diff(a, b, b1, h1); diff(l, b, b2, h2);
	const double d1 = std::log2((double)a.lv / b.lv), d3 = std::log2((double)l.lv / b.lv);
	bool cut = (b1 > 0.08 && h1 > 0.30 && b2 > 0.08 && h2 > 0.30) || (std::fabs(d1) >= 2.0 && std::fabs(d3) >= 2.0 && d1 * d3 > 0.0);
	// (EBL+ too): the rule above needs a big change in light and misses cuts between two dark or two alike shots (189 of 415 real
	// cuts found in 140 films; with this one 407). The blocks' change as a share of their own light, over 12%, the picture not alike any more
	// (correlation under 0.7), both still so 3 frames later; and over 1.5 times every change in the 3 frames before and after, so that flashes
	// and movement don't count
	bool near7 = true;
	for (long long j = g - 4; j <= g + 3 && near7; j++) near7 = got(j) || (gone(j) && (got(j - 1) || got(j - 2) || got(j - 3)));   // a lost one is left out
	if (near7) {
		auto rel = [](const DlFrame& x, const DlFrame& y, double& alike) {
			double sx = 0.0, sy = 0.0, sd = 0.0; int n = 0;
			for (int i = 0; i < 576; i++) if (x.blk[i] >= 0.0f && y.blk[i] >= 0.0f) { sx += x.blk[i]; sy += y.blk[i]; sd += std::fabs(x.blk[i] - y.blk[i]); n++; }
			n = std::max(n, 1);
			const double mx = sx / n, my = sy / n; double xy = 0.0, xx = 0.0, yy = 0.0;
			for (int i = 0; i < 576; i++) if (x.blk[i] >= 0.0f && y.blk[i] >= 0.0f) { const double p = x.blk[i] - mx, q = y.blk[i] - my; xy += p * q; xx += p * p; yy += q * q; }
			alike = xy / std::max(std::sqrt(xx * yy), 1e-9);
			return sd / std::max(sx + sy, 1e-3 * n);
		};
		double c1, c2, c, around = 0.0;
		const double r1 = rel(a, b, c1), r2 = rel(l, b, c2);
		for (long long j = g - 3; j <= g + 3; j++) if (j != g && got(j) && got(j - 1)) around = std::max(around, rel(m_dl[(size_t)(j & 63)], m_dl[(size_t)((j - 1) & 63)], c));
		cut = r1 > 1.5 * around && (cut || (r1 > 0.12 && r2 > 0.12 && c1 < 0.7 && c2 < 0.7));
	}
	return a.chg = cut ? 3 : (b1 > 0.02 ? 2 : 0);   // 2.250.12: a change of shot is 3, a shot change that flows; nothing in DBLE+ / EBL+ takes it as a cut (1). A start, a seek and the first picture after black still are new (DpNewShot)
}

// The shown frame's areas (bound to t3 for the picture pass) and range, averaged with the frames around it in the same shot:
// 4 each way while the picture moves, up to 11 before and 12 after on a still one (2.227.0). False: not there (the lift is the
// whole picture's)
bool CDX11VideoProcessor::DlMap(long long s, float& lo, float& hi)
{
	if (!DlWant() || !m_dlOk || s < 0 || m_dpShownShare >= 0.999f) return false;
	auto have = [&](long long g) { return g >= 0 && m_dlMapKey[(size_t)(g & 63)] == g && m_dl[(size_t)(g & 63)].key == g; };
	if (!have(s)) return false;
	bool mv = false;
	for (long long g = s - 4; g <= s + 4 && !mv; g++) mv = g >= 0 && DlChange(g) == 2;
	const long long rb = mv ? 4 : 11, ra = mv ? 4 : 12;
	long long a = s, b = s;
	while (a > s - rb && DpNewShot(a) != 1 && have(a - 1)) a--;   // 2.250.12: only a start, a seek or after black stops it (shot changes flow)
	while (b < s + ra && have(b + 1) && DpNewShot(b + 1) == 0) b++;   // 2.250.12
	struct { UINT sl[24]; float w[24]; UINT n[4]; } cb = {};
	float sum = 0.0f;
	UINT n = 0;
	for (long long g = a; g <= b && n < 24; g++, n++) {
		cb.sl[n] = (UINT)(g & 63) * 960 * 540;
		cb.w[n] = (float)(std::max(rb, ra) + 1 - std::llabs(g - s));
		sum += cb.w[n];
	}
	lo = hi = 0.0f;
	for (UINT i = 0; i < n; i++) {
		cb.w[i] /= sum;
		const DlFrame& q = m_dl[(size_t)((a + i) & 63)];
		lo += cb.w[i] * q.lo; hi += cb.w[i] * q.hi;
	}
	// 2.280.0 (Peter, 1 Jan 2027, "build it with half the size of the lift"): from no lift to all of it is never a smaller step than
	// half the lift's own size (in signal: all of it from lo x the square root of the lift; 3.48x: lo x 1.87). Before, half a stop of
	// light was the least (in DlNumbers and the shaders; both still there, under this): First Blood's dark scene (black near 3% signal,
	// the scene's average light hardly above it) had no lift at 3.1% and all 3.48x from 3.6%: a dim figure glowed against its
	// background. The lift is the one the picture pass uses (2.249.2's fade, by the scene's own point, kept in m_dlHiRaw).
	m_dlHiRaw = hi;
	{
		const float full = 1.0f / std::clamp(std::pow(m_dpShownShare, 1.0f / m_sigGamma), 0.05f, 1.0f);   // as SetDpLift takes it
		hi = std::max(hi, lo + 1.2f * std::log2(std::max(CClipGuard::DpFaded(full, hi), 1.0f)));
	}
	cb.n[0] = n;
	m_pDeviceContext->UpdateSubresource(m_dlCBT, 0, nullptr, &cb, 0, 0);
	DlPass(4, m_dlSrv[0], 4, m_dlCBT, 120, 68);
	ID3D11ShaderResourceView* ps[1] = { m_dlSrv[4] };
	m_pDeviceContext->PSSetShaderResources(3, 1, ps);   // ClipGuard's UnbindMask takes it off again
	const ULONGLONG now = GetTickCount64();
	if (now - m_dlLogT >= 1000) {
		m_dlLogT = now;
		char t[340], wd[64] = "";
		if (hi > m_dlHiRaw + 1e-4f) sprintf_s(wd, " (step widened, the scene's own %.1f%%)", std::exp2(m_dlHiRaw / 2.4f) * 100.0f);   // 2.280.0
		sprintf_s(t, "DBLE+: lift per area: shown frame %lld, laser %.1f%%, no lift at %.2f%% signal, all of it (%.2fx) from %.1f%% up%s, averaged over frames %lld to %lld%s",
			s, m_dpShownShare * 100.0f, std::exp2(lo / 2.4f) * 100.0f, std::pow(m_dpShownShare, -1.0f / m_sigGamma), std::exp2(hi / 2.4f) * 100.0f, wd, a, b, mv ? " (moving)" : "");
		LaserLogLine(t);
	}
	return true;
}
// 2.244.21: AI per area. At draw time, on the 960 x 540 grid of the lift per area and on the frame about to be shown: its faces (from the
// whole look-ahead, AiFaces.h; soft ovals that follow edges: a guided filter, as the areas) get all of the lift; and the detail, what
// each grid step differs from its own area, is made stronger by as much as the eye loses there: the steps it sees (PQ) per stop at
// full laser against those at this laser and lift, with the projector's black in both. Pure black stays black, differences under about
// 0.12 stop (grain) are left alone, and nothing gets more than all of the lift.
static const char kAiCommon[] = R"(
cbuffer c : register(b0) { float4 P; uint4 Q; float4 S; float4 T; float4 box[8]; float4 wt[2]; float4 U; };   // 2.252.0: U.x Smooth deep scenes (DpFlat)
// P: the darkest real content, the picture's width, height, average light; Q: left, top, faces, column pass; S: laser share, gamma, white nits, black nits; T: the small picture's width, height
)";
static const char kAiIn[] = R"(
Texture2D<float4> src : register(t0);
Texture2D<float> ppl : register(t1);   // the people's outline, T.x x T.y of it used; T.w: how much of the lift they get (0: none)
RWStructuredBuffer<float4> o : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const uint x0 = Q.x + (uint)floor(id.x * P.y / 960.0), x1 = max(x0 + 1, Q.x + (uint)floor((id.x + 1) * P.y / 960.0));
	const uint y0 = Q.y + (uint)floor(id.y * P.z / 540.0), y1 = max(y0 + 1, Q.y + (uint)floor((id.y + 1) * P.z / 540.0));
	float s = 0.0, s2 = 0.0, n = 0.0;
	for (uint y = y0; y < y1; y++)
		for (uint x = x0; x < x1; x++) {
			const float3 l = pow(saturate(src.Load(int3(x, y, 0)).rgb), 2.4);
			const float lY = max(log2(max(dot(l, float3(0.2126, 0.7152, 0.0722)), 1e-6)), P.x);
			s += lY; s2 += lY * lY; n += 1.0;
		}
	s /= max(n, 1.0); s2 /= max(n, 1.0);
	float f = 0.0;
	const float2 uv = (float2(id.xy) + 0.5) / float2(960.0, 540.0);
	for (uint i = 0; i < Q.z; i++) {
		const float2 d = (uv - box[i].xy) / box[i].zw;
		f = max(f, wt[i >> 2][i & 3] * (1.0 - smoothstep(0.75, 1.25, length(d))));
	}
	if (T.w > 0.0) {
		const float2 p = clamp(uv * T.xy - 0.5, 0.0, T.xy - 1.0);
		const int2 q = (int2)p, q1 = min(q + 1, (int2)T.xy - 1);
		const float2 r = p - q;
		f = max(f, T.w * lerp(lerp(ppl.Load(int3(q, 0)), ppl.Load(int3(q1.x, q.y, 0)), r.x), lerp(ppl.Load(int3(q.x, q1.y, 0)), ppl.Load(int3(q1, 0)), r.x), r.y));
	}
	o[id.y * 960 + id.x] = float4(s, s2, f, s * f);
}
)";
static const char kAiBox[] = R"(
StructuredBuffer<float4> a : register(t0);
RWStructuredBuffer<float4> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	const bool col = COL == 1;
	const int n = col ? 540 : 960, lines = col ? 960 : 540, R = 16;
	if ((int)id.x >= lines) return;
	const int base = col ? (int)id.x : (int)id.x * 960, step = col ? 960 : 1;
	float4 acc = float4(0.0, 0.0, 0.0, 0.0);
	int cnt = 0;
	for (int i = 0; i <= R && i < n; i++) { acc += a[base + i * step]; cnt++; }
	for (int x = 0; x < n; x++) {
		o[base + x * step] = acc / (float)cnt;
		const int add = x + R + 1, rem = x - R;
		if (add < n) { acc += a[base + add * step]; cnt++; }
		if (rem >= 0) { acc -= a[base + rem * step]; cnt--; }
	}
}
)";
static const char kAiAB[] = R"(
StructuredBuffer<float4> a : register(t0);
RWStructuredBuffer<float4> o : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const float4 m = a[id.y * 960 + id.x];
	const float v = max(m.y - m.x * m.x, 0.0), A = v / (v + T.z), F = (m.w - m.x * m.z) / (v + 0.1);
	o[id.y * 960 + id.x] = float4(A, m.x - A * m.x, F, m.z - F * m.x);
}
)";
static const char kAiOut[] = R"(
StructuredBuffer<float4> a : register(t0);   // the frame's own areas and faces
StructuredBuffer<float4> l : register(t1);   // its log light
RWStructuredBuffer<uint> o : register(u0);
StructuredBuffer<uint> ar : register(t2);    // the areas the lift goes by (averaged over the frames around it)
float pq(float n) { const float p = pow(max(n, 1e-7) / 10000.0, 0.1593017578125); return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375); }
float see(float e, float black) { return pq(S.z * e * 1.0353 + black) - pq(S.z * e * 0.9659 + black); }   // the steps seen in a tenth of a stop
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const uint i = id.y * 960 + id.x;
	const float4 m = a[i];
	const float lc = l[i].x, base = m.x * lc + m.y;
	// 2.281.0 (Peter, 1 Jan 2027: "a face should get a little more lift than other things, but not enough to make them glow", "25%"):
	// a face (and the people's outline) gets what its own level earns plus a quarter of the rest of the lift; it was all of it.
	// First Blood 0:50:58 with 2.280.0's wider step: the face alone at all 3.48x "lit him up like a candle".
	// 2.282.0 (Peter: "25% is still too much for the face. I think we need to change it to like 5%"): 0.05 (was 0.25)
	const float face = Q.z > 0 || T.w > 0.0 ? 0.05 * saturate(m.z * lc + m.w) : 0.0;
	const uint u = ar[i];
	const float area = f16tof32(u & 0xffff) * lc + f16tof32(u >> 16);
	const float f0 = saturate((area - P.x) / max(P.w - P.x, 0.5)), f = lerp(f0 + (1.0 - f0) * U.x, 1.0, face);   // 2.252.0: Smooth deep scenes
	const float eF = min(exp2(base), 1.0), eD = S.x * eF * pow(S.x, -f);   // the area's light in the film, and as shown
	const float k = clamp(see(eF, S.w) / max(see(eD, S.w * S.x), 1e-7) - 1.0, 0.0, 3.0);
	float d = lc - base;
	d *= d * d / (d * d + 0.0144);
	d = 1.2 * tanh(d / 1.2);
	o[i] = f32tof16(k * d / S.y) | (f32tof16(face) << 16);
}
)";
// the small picture the faces are looked for in: each colour's square root in 10 bits
static const char kAiSmall[] = R"(
Texture2D<float4> src : register(t0);
RWStructuredBuffer<uint> o : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 480 || id.y >= 270) return;
	const float2 sz = float2(P.y / T.x, P.z / T.y);
	float3 c = float3(0.0, 0.0, 0.0);
	if (id.x < (uint)T.x && id.y < (uint)T.y)
		for (int j = 0; j < 4; j++)
			for (int i = 0; i < 4; i++)
				c += saturate(src.Load(int3(int2(Q.xy) + int2((float2(id.xy) + (float2(i, j) + 0.5) / 4.0) * sz), 0)).rgb);
	const uint3 q = (uint3)(sqrt(c / 16.0) * 1023.0 + 0.5);
	o[id.y * 480 + id.x] = q.r | (q.g << 10) | (q.b << 20);
}
)";
struct AiCB { float p[4]; UINT q[4]; float s[4], t[4], box[8][4], w[8]; float u[4]; };   // 2.252.0: u[0] Smooth deep scenes' share of the lift the dark areas get (DpFlat)

bool CDX11VideoProcessor::AiSetup()
{
	if (m_aiTried) return m_aiOk;
	m_aiTried = true;
	auto cs = [&](const std::string& src, CComPtr<ID3D11ComputeShader>& out) {
		CComPtr<ID3DBlob> b;
		return SUCCEEDED(CompileShader(std::string(kAiCommon) + src, nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &out));
	};
	bool ok = cs(kAiIn, m_pCSAi[0]) && cs(kAiAB, m_pCSAi[2]) && cs(kAiOut, m_pCSAi[3]) && cs(kAiSmall, m_pCSAi[4]);
	{	// one shader for rows and columns, told by Q.w
		std::string s = kAiBox;
		s.replace(s.find("COL == 1"), 8, "Q.w == 1");
		ok = ok && cs(s, m_pCSAi[1]);
	}
	const UINT N = 960 * 540, cnt[5] = { N, N, N, N, 480 * 270 }, stride[5] = { 16, 16, 16, 4, 4 };
	for (int i = 0; i < 5 && ok; i++) {
		D3D11_BUFFER_DESC bd = { cnt[i] * stride[i], D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride[i] };
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = cnt[i];
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = cnt[i];
		ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_aiBuf[i])) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_aiBuf[i], &ud, &m_aiUav[i]))
			&& SUCCEEDED(m_pDevice->CreateShaderResourceView(m_aiBuf[i], &sd, &m_aiSrv[i]));
	}
	D3D11_BUFFER_DESC sd = { 480 * 270 * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
	for (auto& b : m_aiStage) ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &b));
	D3D11_BUFFER_DESC cd = { sizeof(AiCB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_aiCB));
	for (auto& k : m_aiStageKey) k = LLONG_MIN;
	m_aiSaid = false;
	m_aiOk = ok;
	if (ok) {
		HRSRC h = FindResourceW(g_hInst, L"CG_YUNET", RT_RCDATA);
		HGLOBAL g = h ? LoadResource(g_hInst, h) : nullptr;
		if (g) m_ai.Start(LockResource(g), SizeofResource(g_hInst, h));
		else LaserLogLine("DBLE+: AI per area: the face finder isn't in this build: no faces");
	}
	LaserLogLine(ok ? "DBLE+: AI per area: ready" : "DBLE+: AI per area failed to set up: the lift is per area");
	return ok;
}

void CDX11VideoProcessor::AiRelease()
{
	m_ai.Stop();
	m_aiPpl.Stop(); m_pplSrv.Release(); m_pplTex.Release(); m_pplSaid = false;
	for (auto& c : m_pCSAi) c.Release();
	for (int i = 0; i < 5; i++) { m_aiUav[i].Release(); m_aiSrv[i].Release(); m_aiBuf[i].Release(); }
	for (auto& b : m_aiStage) b.Release();
	m_aiCB.Release();
	m_aiTried = m_aiOk = m_aiShown = false;
}

void CDX11VideoProcessor::AiPass(int cs, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, int out, UINT gx, UINT gy)
{
	ID3D11ShaderResourceView* srv[3] = { a, b, cs == 3 ? m_dlSrv[4].p : nullptr };
	ID3D11UnorderedAccessView* uav[1] = { m_aiUav[out] };
	ID3D11Buffer* cb[1] = { m_aiCB };
	m_pDeviceContext->CSSetConstantBuffers(0, 1, cb);
	m_pDeviceContext->CSSetShaderResources(0, 3, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetShader(m_pCSAi[cs], nullptr, 0);
	m_pDeviceContext->Dispatch(gx, gy, 1);
	ID3D11ShaderResourceView* nsrv[3] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 3, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
}

// 2.262.1: only while the banner shows. On the 960 x 540 grid, one pixel of the shown frame per
// grid step: its lift worked out as the picture pass does (ClipGuard.h, DpArea), as a share of all of the lift in stops (log): 0 = not
// lifted, 1 = all of it. Summed per 8 x 8 steps on the graphics card, read back without waiting, averaged here.
static const char kLiftAvg[] = R"(
Texture2D<float4> src : register(t0);
StructuredBuffer<uint> ar : register(t1);   // the areas the lift goes by (dpMap)
StructuredBuffer<uint> ai : register(t2);   // AI per area's detail and faces (dpAi)
RWStructuredBuffer<float> o : register(u0);
cbuffer c : register(b0) { float4 P; uint4 Q; float4 S; };   // P: no lift at, width, height, all of it from; Q: left, top, AI; S: log2 of the lift, 1 / log2 of all of the lift, Smooth deep scenes
[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float s = 0.0;
	for (uint j = 0; j < 8; j++)
		for (uint i = 0; i < 8; i++) {
			const uint gx = id.x * 8 + i, gy = id.y * 8 + j;
			if (gx < 960 && gy < 540) {
				const uint x = Q.x + (uint)floor((gx + 0.5) * P.y / 960.0), y = Q.y + (uint)floor((gy + 0.5) * P.z / 540.0);
				const float lY = log2(max(dot(pow(saturate(src.Load(int3(x, y, 0)).rgb), 2.4), float3(0.2126, 0.7152, 0.0722)), 1e-6));
				const uint k = gy * 960 + gx, u = ar[k];
				const float area = f16tof32(u & 0xffff) * max(lY, P.x) + f16tof32(u >> 16);
				const float share0 = saturate((area - P.x) / max(P.w - P.x, 0.5));
				const float share = share0 + (1.0 - share0) * S.z;
				float lg = share * S.x;
				if (Q.z == 1) { const uint v = ai[k]; lg = clamp(lerp(share, 1.0, saturate(f16tof32(v >> 16))) * S.x + f16tof32(v & 0xffff), 0.0, S.x); }
				s += lg * S.y;
			}
		}
	o[id.y * 120 + id.x] = s;
}
)";
void CDX11VideoProcessor::LiftAvg(const Tex2D_t* show, const CRect& rect, bool ai, float lo, float hi)
{
	for (int i = 0; i < 3; i++) {   // what has come back
		if (!m_laBusy[i] || !m_laStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_laStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		const float* p = (const float*)ms.pData;
		double s = 0.0;
		for (int k = 0; k < 120 * 68; k++) s += p[k];
		m_pDeviceContext->Unmap(m_laStage[i], 0);
		m_laBusy[i] = false;
		m_laAvg = std::clamp((float)(s / (960.0 * 540.0)), 0.0f, 1.0f);
		m_laT = GetTickCount64();
	}
	if (!show || !show->pShaderResource || rect.Width() <= 0 || rect.Height() <= 0 || !m_dlSrv[4] || (ai && !m_aiSrv[3])) return;
	if (!m_laTried) {
		m_laTried = true;
		CComPtr<ID3DBlob> b;
		bool ok = SUCCEEDED(CompileShader(std::string(kLiftAvg), nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pCSLa));
		const UINT N = 120 * 68;
		D3D11_BUFFER_DESC bd = { N * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = N;
		ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_laBuf)) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_laBuf, &ud, &m_laUav));
		D3D11_BUFFER_DESC sd = { N * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
		for (auto& s : m_laStage) ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &s));
		D3D11_BUFFER_DESC cd = { 48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_laCB));
		m_laOk = ok;
		LaserLogLine(ok ? "DBLE+: the banner's lift average: ready" : "DBLE+: the banner's lift average failed to set up: the dial shows none");
	}
	if (!m_laOk) return;
	int slot = -1;
	for (int i = 0; i < 3 && slot < 0; i++) if (!m_laBusy[i]) slot = i;
	if (slot < 0) return;
	// the lift as the picture pass has it (ClipGuard.h FillMainCB: 1 / C, faded out in an all but black scene, 2.249.2)
	const float full = 1.0f / std::clamp(std::pow(m_dpShownShare, 1.0f / m_sigGamma), 0.05f, 1.0f);
	if (full <= 1.0005f) { m_laAvg = 0.0f; m_laT = GetTickCount64(); return; }
	const float fu = std::clamp((hi + 14.5414f) / 3.3961f, 0.0f, 1.0f);
	const float gain = 1.0f + (full - 1.0f) * (fu * fu * (3.0f - 2.0f * fu));
	struct { float p[4]; UINT q[4]; float s[4]; } c = { { lo, (float)rect.Width(), (float)rect.Height(), hi },
		{ (UINT)std::max(0L, (long)rect.left), (UINT)std::max(0L, (long)rect.top), ai ? 1u : 0u, 0u },
		{ std::log2(std::max(gain, 1.0f)), 1.0f / std::log2(full), DpFlat(), 0.0f } };
	m_pDeviceContext->UpdateSubresource(m_laCB, 0, nullptr, &c, 0, 0);
	ID3D11ShaderResourceView* srv[3] = { show->pShaderResource, m_dlSrv[4].p, ai ? m_aiSrv[3].p : nullptr };
	ID3D11UnorderedAccessView* uav[1] = { m_laUav };
	ID3D11Buffer* cb[1] = { m_laCB };
	m_pDeviceContext->CSSetConstantBuffers(0, 1, cb);
	m_pDeviceContext->CSSetShaderResources(0, 3, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetShader(m_pCSLa, nullptr, 0);
	m_pDeviceContext->Dispatch(120, 68, 1);
	ID3D11ShaderResourceView* nsrv[3] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 3, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	m_pDeviceContext->CopyResource(m_laStage[slot], m_laBuf);
	m_laBusy[slot] = true;
}

// 2.273.0: the tablet app's Diagnostics page: the lift picture. The shown frame on the 960 x 540 grid the lift
// average uses (kLiftAvg), 3 x 3 grid steps per pixel of a 320 x 180 picture: the average colour (the signal as it is, before the
// lift) and the average share of the lift in stops (log), worked out as the picture pass does (ClipGuard.h, DpArea): 0 = not lifted,
// 255 = all of the frame's lift. Q.w: 0 = nothing is lifted (the laser is at full, or ClipGuard is bypassed), 1 = the whole picture
// gets all of it (no areas), 2 = per area. About 4 times a second, read back without waiting.
// Local\ClipGuard_diagpic_v1, 64 bytes of 32-bit words and then the picture: [0] 0x44475031 "DGP1" (0 = the page is not open);
// [1] a count, odd while the picture is being written (the player reads it before and after); [2] the moment (GetTickCount);
// [3] / [4] 320 / 180; [5] 0 nothing lifted, 1 the whole picture, 2 per area, 3 AI per area; [6] float: all of the frame's lift
// (1 = none); [7] / [8] the frame's own width and height (for the shape); from [16]: 320 x 180 words, red | green << 8 |
// blue << 16 | the share of the lift << 24.
static const char kDgPic[] = R"(
Texture2D<float4> src : register(t0);
StructuredBuffer<uint> ar : register(t1);   // the areas the lift goes by (dpMap)
StructuredBuffer<uint> ai : register(t2);   // AI per area's detail and faces (dpAi)
RWStructuredBuffer<uint> o : register(u0);
cbuffer c : register(b0) { float4 P; uint4 Q; float4 S; };   // as kLiftAvg; Q.w: 0 nothing lifted, 1 the whole picture, 2 per area
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 320 || id.y >= 180) return;
	float3 sum = float3(0.0, 0.0, 0.0);
	float ls = 0.0;
	for (uint j = 0; j < 3; j++)
		for (uint i = 0; i < 3; i++) {
			const uint gx = id.x * 3 + i, gy = id.y * 3 + j;
			const uint x = Q.x + (uint)floor((gx + 0.5) * P.y / 960.0), y = Q.y + (uint)floor((gy + 0.5) * P.z / 540.0);
			const float3 a = saturate(src.Load(int3(x, y, 0)).rgb);
			sum += a;
			if (Q.w == 2) {
				const float lY = log2(max(dot(pow(a, 2.4), float3(0.2126, 0.7152, 0.0722)), 1e-6));
				const uint k = gy * 960 + gx, u = ar[k];
				const float area = f16tof32(u & 0xffff) * max(lY, P.x) + f16tof32(u >> 16);
				const float share0 = saturate((area - P.x) / max(P.w - P.x, 0.5));
				const float share = share0 + (1.0 - share0) * S.z;
				float lg = share * S.x;
				if (Q.z == 1) { const uint v = ai[k]; lg = clamp(lerp(share, 1.0, saturate(f16tof32(v >> 16))) * S.x + f16tof32(v & 0xffff), 0.0, S.x); }
				ls += lg * S.y;
			}
		}
	const float3 m = sum / 9.0;
	const float l = Q.w == 1 ? 1.0 : (Q.w == 2 ? saturate(ls / 9.0) : 0.0);
	o[id.y * 320 + id.x] = (uint)(m.r * 255.0 + 0.5) | ((uint)(m.g * 255.0 + 0.5) << 8) | ((uint)(m.b * 255.0 + 0.5) << 16) | ((uint)(l * 255.0 + 0.5) << 24);
}
)";
void CDX11VideoProcessor::DiagPic(const Tex2D_t* show, const CRect& rect, bool lifted, bool area, bool ai, float lo, float hi)
{
	const ULONGLONG now = GetTickCount64();
	const UINT N = 320 * 180;
	for (int i = 0; i < 2; i++) {   // what has come back
		if (!m_dgPBusy[i] || !m_dgPStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_dgPStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		if (!m_pDiagPic) {
			if (!m_hDiagPic) m_hDiagPic = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 64 + N * 4, L"Local\\ClipGuard_diagpic_v1");
			if (m_hDiagPic) m_pDiagPic = (volatile uint32_t*)MapViewOfFile(m_hDiagPic, FILE_MAP_WRITE, 0, 0, 64 + N * 4);
		}
		if (m_pDiagPic) {
			volatile uint32_t* p = m_pDiagPic;
			p[1] = p[1] | 1u;   // odd: being written
			memcpy((void*)(p + 16), ms.pData, N * 4);
			p[2] = (uint32_t)GetTickCount();
			p[3] = 320; p[4] = 180;
			p[5] = (uint32_t)m_dgPMode[i];
			*(volatile float*)(p + 6) = m_dgPFull[i];
			p[7] = (uint32_t)m_dgPW[i]; p[8] = (uint32_t)m_dgPH[i];
			p[0] = 0x44475031;
			p[1] = p[1] + 1u;   // even again: whole
		}
		m_pDeviceContext->Unmap(m_dgPStage[i], 0);
		m_dgPBusy[i] = false;
	}
	if (now < m_dgPNext || !show || !show->pShaderResource || rect.Width() <= 0 || rect.Height() <= 0) return;
	if (!m_dgPTried) {
		m_dgPTried = true;
		CComPtr<ID3DBlob> b;
		bool ok = SUCCEEDED(CompileShader(std::string(kDgPic), nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pCSDgP));
		D3D11_BUFFER_DESC bd = { N * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = N;
		ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_dgPBuf)) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_dgPBuf, &ud, &m_dgPUav));
		D3D11_BUFFER_DESC sd = { N * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
		for (auto& s : m_dgPStage) ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &s));
		D3D11_BUFFER_DESC cd = { 48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_dgPCB));
		m_dgPOk = ok;
		LaserLogLine(ok ? "tablet diagnostics: the lift picture: ready" : "tablet diagnostics: the lift picture failed to set up: the page shows none");
	}
	if (!m_dgPOk) return;
	// the lift as the picture pass has it (ClipGuard.h FillMainCB: 1 / C, faded out in an all but black scene, 2.249.2), as LiftAvg
	const float full = 1.0f / std::clamp(std::pow(m_dpShownShare, 1.0f / m_sigGamma), 0.05f, 1.0f);
	const UINT mode = (!lifted || full <= 1.0005f) ? 0u : (area ? 2u : 1u);
	if (mode == 2 && (!m_dlSrv[4] || (ai && !m_aiSrv[3]))) return;
	int slot = -1;
	for (int i = 0; i < 2 && slot < 0; i++) if (!m_dgPBusy[i]) slot = i;
	if (slot < 0) return;
	m_dgPNext = now + 250;
	const float fu = std::clamp((hi + 14.5414f) / 3.3961f, 0.0f, 1.0f);
	const float gain = 1.0f + (full - 1.0f) * (fu * fu * (3.0f - 2.0f * fu));
	struct { float p[4]; UINT q[4]; float s[4]; } c = { { lo, (float)rect.Width(), (float)rect.Height(), hi },
		{ (UINT)std::max(0L, (long)rect.left), (UINT)std::max(0L, (long)rect.top), (mode == 2 && ai) ? 1u : 0u, mode },
		{ std::log2(std::max(gain, 1.0f)), mode == 2 ? 1.0f / std::log2(full) : 0.0f, DpFlat(), 0.0f } };
	m_pDeviceContext->UpdateSubresource(m_dgPCB, 0, nullptr, &c, 0, 0);
	ID3D11ShaderResourceView* srv[3] = { show->pShaderResource, mode == 2 ? m_dlSrv[4].p : nullptr, (mode == 2 && ai) ? m_aiSrv[3].p : nullptr };
	ID3D11UnorderedAccessView* uav[1] = { m_dgPUav };
	ID3D11Buffer* cb[1] = { m_dgPCB };
	m_pDeviceContext->CSSetConstantBuffers(0, 1, cb);
	m_pDeviceContext->CSSetShaderResources(0, 3, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetShader(m_pCSDgP, nullptr, 0);
	m_pDeviceContext->Dispatch(40, 23, 1);
	ID3D11ShaderResourceView* nsrv[3] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 3, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	m_pDeviceContext->CopyResource(m_dgPStage[slot], m_dgPBuf);
	m_dgPBusy[slot] = true;
	m_dgPMode[slot] = (mode == 2 && ai) ? 3 : (int)mode;
	m_dgPFull[slot] = mode == 0 ? 1.0f : full;
	m_dgPW[slot] = rect.Width(); m_dgPH[slot] = rect.Height();
}

// The small pictures that have come back go to the face finder's thread
void CDX11VideoProcessor::AiCollect()
{
	for (int i = 0; i < 8; i++) {
		if (m_aiStageKey[i] == LLONG_MIN || !m_aiStage[i]) continue;
		D3D11_MAPPED_SUBRESOURCE ms;
		if (m_pDeviceContext->Map(m_aiStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
		m_ai.Submit(m_aiStageKey[i], (const uint8_t*)ms.pData, 480 * 4, m_aiStageW[i], m_aiStageH[i]);
		if (PplWant() && m_aiPpl.Started()) m_aiPpl.Submit(m_aiStageKey[i], (const uint8_t*)ms.pData, 480 * 4, m_aiStageW[i], m_aiStageH[i]);
		m_pDeviceContext->Unmap(m_aiStage[i], 0);
		m_aiStageKey[i] = LLONG_MIN;
	}
	if (!m_aiSaid && m_ai.State() != 0) {
		m_aiSaid = true;
		if (m_ai.State() > 0) LaserLogLine("DBLE+: AI per area: the face finder runs");
		else { char e[400]; sprintf_s(e, "DBLE+: AI per area: the face finder didn't start: no faces (%.300ls)", m_ai.Why().c_str()); LaserLogLine(e); }
	}
}

// Every second frame entering the look-ahead: made small and sent for reading back
void CDX11VideoProcessor::AiMeasure(const Tex2D_t* in, long long key, const CRect& rect)
{
	if (!in || !in->pShaderResource || rect.Width() <= 0 || rect.Height() <= 0 || !AiSetup()) return;
	AiCollect();
	if (PplWant() && !m_aiPpl.Started()) m_aiPpl.Start(GetMLModelPath(L"yolo26n-seg_op21.onnx"));
	else if (!PplWant() && m_aiPpl.Started()) { m_aiPpl.Stop(); m_pplSaid = false; }
	if (!m_pplSaid && m_aiPpl.State() != 0) {
		m_pplSaid = true;
		if (m_aiPpl.State() > 0) LaserLogLine("DBLE+: AI per area: the people finder runs");
		else { char e[400]; sprintf_s(e, "DBLE+: AI per area: the people finder didn't start: faces only (%.300ls)", m_aiPpl.Why().c_str()); LaserLogLine(e); }
	}
	if ((key & 1) || (m_ai.State() < 0 && m_aiPpl.State() <= 0)) return;
	int slot = -1;
	for (int i = 0; i < 8 && slot < 0; i++) if (m_aiStageKey[i] == LLONG_MIN) slot = i;
	if (slot < 0) return;
	const float sc = std::min(480.0f / rect.Width(), 270.0f / rect.Height());
	const int w = std::clamp((int)(rect.Width() * sc + 0.5f), 16, 480), h = std::clamp((int)(rect.Height() * sc + 0.5f), 16, 270);
	AiCB c = {};
	c.p[1] = (float)rect.Width(); c.p[2] = (float)rect.Height();
	c.q[0] = (UINT)std::max(0L, (long)rect.left); c.q[1] = (UINT)std::max(0L, (long)rect.top);
	c.t[0] = (float)w; c.t[1] = (float)h;
	m_pDeviceContext->UpdateSubresource(m_aiCB, 0, nullptr, &c, 0, 0);
	AiPass(4, in->pShaderResource, nullptr, 4, 60, 34);
	m_pDeviceContext->CopyResource(m_aiStage[slot], m_aiBuf[4]);
	m_aiStageKey[slot] = key; m_aiStageW[slot] = w; m_aiStageH[slot] = h;
}

// The shown frame's map (bound to t4 for the picture pass). After DlMap: lo, hi and the areas are its.
bool CDX11VideoProcessor::AiMap(const Tex2D_t* show, long long s, const CRect& rect, float lo, float hi)
{
	if (!AiWant() || !m_aiOk || !show || !show->pShaderResource || rect.Width() <= 0 || rect.Height() <= 0) return false;
	// its shot, as far as it is known: all of the look-ahead, and up to 60 frames back
	for (long long g = s; g > s - 4; g--) if (DpNewShot(g) == 1) { m_ai.Cut(g); break; }   // 2.250.12: faces and people too: only a start, a seek or after black
	long long b = s, a = s;
	bool aCut = false, bCut = false;
	while (b < s + 60) { const int ch = DpNewShot(b + 1); if (ch < 0) break; if (ch == 1) { bCut = true; break; } b++; }   // 2.250.12
	while (a > s - 14) { const int ch = DpNewShot(a); if (ch == 1) { aCut = true; break; } if (ch < 0) break; a--; }   // 2.250.12
	if (!aCut) a = std::max(0LL, s - 60);   // further back than the cuts are known: CAiFaces knows the shot's first frame (Cut)
	CAiFaces::Out f[8];
	const int n = m_ai.At(s, a, b, aCut, bCut, f, 8);
	AiCB c = {};
	c.p[0] = lo; c.p[1] = (float)rect.Width(); c.p[2] = (float)rect.Height(); c.p[3] = hi;
	c.q[0] = (UINT)std::max(0L, (long)rect.left); c.q[1] = (UINT)std::max(0L, (long)rect.top); c.q[2] = (UINT)n;
	c.t[2] = DpEdge(m_dl[(size_t)(s & 63)].hi - m_dl[(size_t)(s & 63)].lo);   // 34
	c.s[0] = m_dpShownShare; c.s[1] = m_sigGamma; c.s[2] = std::max((float)m_iSDRDisplayNits, 1.0f); c.s[3] = std::max(m_fHdrDisplayMinNits, 0.0f);
	c.u[0] = DpFlat();   // 2.252.0
	for (int i = 0; i < n; i++) { c.box[i][0] = f[i].cx; c.box[i][1] = f[i].cy; c.box[i][2] = f[i].rx; c.box[i][3] = f[i].ry; c.w[i] = f[i].w; }
	// the whole person gets half of what a face gets
	if (PplWant() && m_aiPpl.State() > 0) {
		int w = 0, h = 0;
		if (m_aiPpl.At(s, a, b, m_pplMap, w, h)) {
			if (!m_pplTex) {
				D3D11_TEXTURE2D_DESC td = {};
				td.Width = CAiPeople::PW; td.Height = CAiPeople::PH; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				if (FAILED(m_pDevice->CreateTexture2D(&td, nullptr, &m_pplTex)) || FAILED(m_pDevice->CreateShaderResourceView(m_pplTex, nullptr, &m_pplSrv))) { m_pplSrv.Release(); m_pplTex.Release(); }
			}
			if (m_pplSrv) {
				const D3D11_BOX bx = { 0, 0, 0, (UINT)w, (UINT)h, 1 };
				m_pDeviceContext->UpdateSubresource(m_pplTex, 0, &bx, m_pplMap.data(), (UINT)w, 0);
				c.t[0] = (float)w; c.t[1] = (float)h; c.t[3] = 0.5f;
			}
		}
	}
	auto up = [&](UINT col) { c.q[3] = col; m_pDeviceContext->UpdateSubresource(m_aiCB, 0, nullptr, &c, 0, 0); };
	up(0); AiPass(0, show->pShaderResource, c.t[3] > 0.0f ? m_pplSrv.p : nullptr, 0, 120, 68);
	AiPass(1, m_aiSrv[0], nullptr, 1, 9, 1);
	up(1); AiPass(1, m_aiSrv[1], nullptr, 2, 15, 1);
	AiPass(2, m_aiSrv[2], nullptr, 1, 120, 68);
	up(0); AiPass(1, m_aiSrv[1], nullptr, 2, 9, 1);
	up(1); AiPass(1, m_aiSrv[2], nullptr, 1, 15, 1);
	AiPass(3, m_aiSrv[1], m_aiSrv[0], 3, 120, 68);
	ID3D11ShaderResourceView* ps[1] = { m_aiSrv[3] };
	m_pDeviceContext->PSSetShaderResources(4, 1, ps);
	const ULONGLONG now = GetTickCount64();
	if (now - m_aiLogT >= 1000) {
		m_aiLogT = now;
		char t[400]; int k = sprintf_s(t, "DBLE+: AI per area: shown frame %lld, shot known from %lld to %lld, white %.0f nits, black %.4f, finding %.1f ms, %d face%s", s, a, b, c.s[2], c.s[3], m_ai.Ms(), n, n == 1 ? "" : "s");
		for (int i = 0; i < n && k < 340; i++) k += sprintf_s(t + k, sizeof(t) - k, " [%.2f %.2f %.0f%%]", f[i].cx, f[i].cy, f[i].w * 100.0f);
		if (PplWant() && k < 370) sprintf_s(t + k, sizeof(t) - k, ", people %s, %.0f ms", c.t[3] > 0.0f ? "yes" : "no", m_aiPpl.Ms());
		LaserLogLine(t);
	}
	return true;
}

// SHPMAP BEGIN
// how the bright areas' shape is found, on a 960 x 540 grid of the frame about to be shown: each place's level (average log2 of the
// strongest colour), its area (a guided filter over about 100 pixels of 4K, 0.01), how much shape there is around it (what the places differ from
// their areas) and how much finest pattern, grain mostly (what the pixels differ from their place), both over about 50 pixels.
static const char kShpCS[] = R"(
cbuffer c : register(b0) { float4 P; uint4 Q; };   // P: the picture's width, height; Q: left, top, column pass, radius
Texture2D<float4> src : register(t0);
StructuredBuffer<float4> a : register(t1);
StructuredBuffer<float4> b : register(t2);
StructuredBuffer<float4> d : register(t3);
#if PASS == 4
RWStructuredBuffer<uint2> o : register(u0);
#else
RWStructuredBuffer<float4> o : register(u0);
#endif
#if PASS == 1
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	const bool col = Q.z == 1;
	const int n = col ? 540 : 960, lines = col ? 960 : 540, R = (int)Q.w;
	if ((int)id.x >= lines) return;
	const int base = col ? (int)id.x : (int)id.x * 960, step = col ? 960 : 1;
	float4 acc = float4(0.0, 0.0, 0.0, 0.0);
	int cnt = 0;
	for (int i = 0; i <= R && i < n; i++) { acc += a[base + i * step]; cnt++; }
	for (int x = 0; x < n; x++) {
		o[base + x * step] = acc / (float)cnt;
		const int add = x + R + 1, rem = x - R;
		if (add < n) { acc += a[base + add * step]; cnt++; }
		if (rem >= 0) { acc -= a[base + rem * step]; cnt--; }
	}
}
#else
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= 960 || id.y >= 540) return;
	const uint i = id.y * 960 + id.x;
#if PASS == 0
	const uint x0 = Q.x + (uint)floor(id.x * P.x / 960.0), x1 = max(x0 + 1, Q.x + (uint)floor((id.x + 1) * P.x / 960.0));
	const uint y0 = Q.y + (uint)floor(id.y * P.y / 540.0), y1 = max(y0 + 1, Q.y + (uint)floor((id.y + 1) * P.y / 540.0));
	float s = 0.0, s2 = 0.0, n = 0.0;
	for (uint y = y0; y < y1; y++)
		for (uint x = x0; x < x1; x++) {
			const float3 v = src.Load(int3(x, y, 0)).rgb;
			const float l = log2(max(max(v.r, max(v.g, v.b)), 0.01));
			s += l; s2 += l * l; n += 1.0;
		}
	s /= max(n, 1.0); s2 /= max(n, 1.0);
	o[i] = float4(s, s * s, max(s2 - s * s, 0.0), 0.0);
#elif PASS == 2
	const float v = max(a[i].y - a[i].x * a[i].x, 0.0), A = v / (v + 0.01);
	o[i] = float4(A, a[i].x * (1.0 - A), 0.0, 0.0);
#elif PASS == 3
	const float e = a[i].x - (b[i].x * a[i].x + b[i].y);
	o[i] = float4(e * e, a[i].z, 0.0, 0.0);
#else
	const float s = a[i].x, area = b[i].x * s + b[i].y;
	o[i] = uint2(f32tof16(s) | (f32tof16(area) << 16), f32tof16(d[i].x) | (f32tof16(d[i].y) << 16));
#endif
}
#endif
)";
struct ShpCBuf { float p[4]; UINT q[4]; };
// For 256 levels of the signal, 0 to 2: how much of the film's contrast the Unplugged curve and the frame's own grade (its curve for greys, as
// ps_ml_gamma applyToneCurve without sky and skin) leave there (1: all; not under 0.2)
template <class Gr> static void ShpFilm(float ceilNits, float white, float gam, const Gr& q, float* t)
{
	auto hab = [](float x) { return (x * (0.15f * x + 0.05f) + 0.004f) / (x * (0.15f * x + 0.5f) + 0.06f) - 0.02f / 0.3f; };
	auto pqD = [](float v) { const float p = std::pow(std::max(v, 0.0f), 1.0f / 78.84375f); return 10000.0f * std::pow(std::max(p - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * p), 1.0f / 0.1593017578125f); };
	auto pqE = [](float n) { const float l = std::pow(std::max(n, 0.0f) / 10000.0f, 0.1593017578125f); return std::pow((0.8359375f + 18.8515625f * l) / (1.0f + 18.6875f * l), 78.84375f); };
	auto st = [](float a, float b, float x) { const float u = std::clamp((x - a) / (b - a), 0.0f, 1.0f); return u * u * (3.0f - 2.0f * u); };
	const float d = hab(ceilNits / white), top = 0.5893f;
	float m[1000], l[1000];
	for (int i = 0; i < 1000; i++) {
		const float n = pqD((i + 1) / 1000.0f), L = std::max(hab(n / white) / d, 0.0f), I = pqE(L * 203.0f);
		float gain = 1.0f;
		if (I < top && I > 0.0f) {
			float x = I / top;
			if (q.toe > 0.005f && x < q.knee) { const float u = 1.0f - x / std::max(q.knee, 0.01f); x = std::clamp(x + q.toe * x * u * u, 0.0f, 1.0f); }
			if (q.g != 1.0f && x > 0.001f && x < 0.999f) x += (std::pow(x, 1.0f / q.g) - x) * st(0.08f, 0.45f, x) * (1.0f - st(q.guard, 0.98f, x));
			if (std::fabs(q.ro) > 0.005f && x > q.hk && x < 1.0f) { const float u = (x - q.hk) / std::max(1.0f - q.hk, 0.01f); x = std::clamp(x + q.ro * u * u * (1.0f - x), 0.0f, 1.0f); }
			gain = pqD(x * top) / std::max(pqD(I), 1e-6f);
		}
		m[i] = std::pow(L * gain, 1.0f / gam);
		l[i] = std::log2(std::max(n, 1e-4f));
	}
	for (int i = 0; i < 256; i++) {
		const float x = i / 127.5f;
		int j = 12;
		while (j + 12 < 1000 && m[j] < x) j++;
		const int e = std::min(j + 12, 999);
		const float df = l[e] - l[j - 12];
		t[i] = df > 1e-4f && m[j - 12] > 1e-3f ? std::clamp(gam * std::log2(m[e] / m[j - 12]) / df, 0.2f, 1.0f) : 1.0f;
	}
}
// SHPMAP END
bool CDX11VideoProcessor::ShpSetup()
{
	if (m_shpTried) return m_shpOk;
	m_shpTried = true;
	bool ok = true;
	for (int i = 0; i < 5 && ok; i++) {
		CComPtr<ID3DBlob> b;
		ok = SUCCEEDED(CompileShader("#define PASS " + std::to_string(i) + "\n" + kShpCS, nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pCSShp[i]));
	}
	for (int i = 0; i < 5 && ok; i++) {
		const UINT n = 960 * 540 + (i == 4 ? 256 : 0), st = i == 4 ? 8 : 16;
		D3D11_BUFFER_DESC bd = { n * st, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, st };
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = n;
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = n;
		ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_shpBuf[i])) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_shpBuf[i], &ud, &m_shpUav[i]))
			&& SUCCEEDED(m_pDevice->CreateShaderResourceView(m_shpBuf[i], &sd, &m_shpSrv[i]));
	}
	D3D11_BUFFER_DESC cd = { sizeof(ShpCBuf), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cd, nullptr, &m_shpCB));
	m_shpCeil = -1.0f;
	m_shpOk = ok;
	LaserLogLine(ok ? "DBLE+: shape in the bright areas: ready" : "DBLE+: shape in the bright areas failed to set up: without it");
	return ok;
}

void CDX11VideoProcessor::ShpRelease()
{
	for (int i = 0; i < 5; i++) { m_pCSShp[i].Release(); m_shpUav[i].Release(); m_shpSrv[i].Release(); m_shpBuf[i].Release(); }
	m_shpCB.Release();
	m_shpTried = m_shpOk = false;
}

// The grade the newest frame was drawn with is kept for when it is shown
void CDX11VideoProcessor::ShpKeep(long long key)
{
	ShpGrade& q = m_shpGrade[(size_t)(key & 63)];
	q = ShpGrade();
	q.key = key;
	if (!m_bMLActive || !m_pPSMLGamma || !m_pMLParams) return;   // no grade: neutral
	q.g = std::clamp(m_lastMLParams.MLGamma + m_lastMLParams.MLGammaTopUp, 0.25f, 3.0f);
	q.toe = m_lastMLParams.MLShadowToe; q.knee = m_lastMLParams.MLShadowKnee; q.guard = std::min(m_lastMLParams.MLGuard, 0.97f);
	q.ro = m_lastMLParams.MLHighlightRolloff; q.hk = m_lastMLParams.MLHighlightKnee;
}

// The shown frame's map and the table (bound to t6 for the picture pass)
bool CDX11VideoProcessor::ShpMap(const Tex2D_t* show, const CRect& rect, long long k)
{
	if (!show || !show->pShaderResource || rect.Width() <= 0 || rect.Height() <= 0 || !(m_fHableCeilNits > 10.0f) || !ShpSetup()) return false;
	const ShpGrade& q = m_shpGrade[(size_t)(k & 63)];
	if (q.key != k) return false;
	const float white = std::max((float)m_iSDRDisplayNits, 1.0f);
	if (m_shpCeil != m_fHableCeilNits || m_shpWhite != white || m_shpGam != m_sigGamma || std::fabs(q.g - m_shpGradeT.g) > 0.0005f || std::fabs(q.toe - m_shpGradeT.toe) > 0.0005f
		|| q.knee != m_shpGradeT.knee || std::fabs(q.guard - m_shpGradeT.guard) > 0.0005f || std::fabs(q.ro - m_shpGradeT.ro) > 0.0005f || std::fabs(q.hk - m_shpGradeT.hk) > 0.0005f) {
		m_shpGradeT = q;
		m_shpCeil = m_fHableCeilNits; m_shpWhite = white; m_shpGam = m_sigGamma;
		float t[256], u[512] = {};
		ShpFilm(m_shpCeil, white, m_sigGamma, q, t);
		for (int i = 0; i < 256; i++) u[i * 2] = t[i];
		const D3D11_BOX bx = { 960 * 540 * 8, 0, 0, (960 * 540 + 256) * 8, 1, 1 };
		m_pDeviceContext->UpdateSubresource(m_shpBuf[4], 0, &bx, u, 0, 0);
	}
	auto run = [&](int cs, int a, int b, int d, int out, UINT gx, UINT gy, UINT col = 0, UINT R = 0) {
		const ShpCBuf c = { { (float)rect.Width(), (float)rect.Height(), 0.0f, 0.0f }, { (UINT)std::max(0L, (long)rect.left), (UINT)std::max(0L, (long)rect.top), col, R } };
		m_pDeviceContext->UpdateSubresource(m_shpCB, 0, nullptr, &c, 0, 0);
		ID3D11ShaderResourceView* srv[4] = { cs == 0 ? show->pShaderResource.p : nullptr, a >= 0 ? m_shpSrv[a].p : nullptr, b >= 0 ? m_shpSrv[b].p : nullptr, d >= 0 ? m_shpSrv[d].p : nullptr };
		ID3D11UnorderedAccessView* uav[1] = { m_shpUav[out] };
		ID3D11Buffer* cb[1] = { m_shpCB };
		m_pDeviceContext->CSSetConstantBuffers(0, 1, cb);
		m_pDeviceContext->CSSetShaderResources(0, 4, srv);
		m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
		m_pDeviceContext->CSSetShader(m_pCSShp[cs], nullptr, 0);
		m_pDeviceContext->Dispatch(gx, gy, 1);
		ID3D11ShaderResourceView* nsrv[4] = {}; ID3D11UnorderedAccessView* nuav[1] = {}; ID3D11Buffer* ncb[1] = {};
		m_pDeviceContext->CSSetShaderResources(0, 4, nsrv);
		m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
		m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
		m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	};
	run(0, -1, -1, -1, 0, 120, 68);
	run(1, 0, -1, -1, 1, 9, 1, 0, 12); run(1, 1, -1, -1, 2, 15, 1, 1, 12);
	run(2, 2, -1, -1, 1, 120, 68);
	run(1, 1, -1, -1, 2, 9, 1, 0, 12); run(1, 2, -1, -1, 1, 15, 1, 1, 12);
	run(3, 0, 1, -1, 2, 120, 68);
	run(1, 2, -1, -1, 3, 9, 1, 0, 6); run(1, 3, -1, -1, 2, 15, 1, 1, 6);
	run(4, 0, 1, 2, 4, 120, 68);
	ID3D11ShaderResourceView* ps[1] = { m_shpSrv[4] };
	m_pDeviceContext->PSSetShaderResources(6, 1, ps);
	return true;
}

void CDX11VideoProcessor::DbleMeasure(const Tex2D_t* in, long long key, const CRect& rect)
{
	if (!in || !in->pShaderResource) return;
	if (key == m_dbLastKey) return;
	if (!m_dbTried) {
		m_dbTried = true;
		CComPtr<ID3DBlob> b;
		bool ok = SUCCEEDED(CompileShader(kDblHist, nullptr, "cs_5_0", &b)) && SUCCEEDED(m_pDevice->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pCSDbl));
		if (ok) {
			D3D11_BUFFER_DESC bd = { 1730 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
			ok = SUCCEEDED(m_pDevice->CreateBuffer(&bd, nullptr, &m_dblBuf));
			if (ok) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
				ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.FirstElement = 0; ud.Buffer.NumElements = 1730; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				ok = SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_dblBuf, &ud, &m_dblUav));
			}
			D3D11_BUFFER_DESC sd = { 1730 * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			for (int i = 0; i < 8 && ok; i++) ok = SUCCEEDED(m_pDevice->CreateBuffer(&sd, nullptr, &m_dblStage[i]));
			D3D11_SAMPLER_DESC smd = {};
			smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			smd.MaxLOD = D3D11_FLOAT32_MAX;
			ok = ok && SUCCEEDED(m_pDevice->CreateSamplerState(&smd, &m_dblSmp));
			D3D11_BUFFER_DESC cbd = { 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };   // 2.244.2; 2.253.0: + Keep
			ok = ok && SUCCEEDED(m_pDevice->CreateBuffer(&cbd, nullptr, &m_dblCB));
		}
		m_dbOk = ok;
		LaserLogLine(ok ? "DBLE off at cuts: early measure ready" : "DBLE off at cuts: early measure failed to set up (ClipGuard's own 10 frames are used)");
	}
	if (!m_dbOk) return;
	// a new run (the first frame, or the setting was off for a while): the early model starts fresh
	if (m_dbLastKey == LLONG_MIN || key != m_dbLastKey + 1) {
		m_ai.Clear(); m_aiPpl.Clear(); for (auto& k : m_aiStageKey) k = LLONG_MIN;   // 2.244.21
		for (int i = 0; i < 64; i++) { m_dbFlagKey[i] = LLONG_MIN; m_dbFlag[i] = 0; m_irFlag[i] = 0; m_dpShareA[i] = 1.0f; m_dbRes[i].key = LLONG_MIN; m_dl[i].key = LLONG_MIN; m_dlMapKey[i] = LLONG_MIN; m_dpKey[i] = LLONG_MIN; m_dpF[i] = DpFrame(); }
		m_dpFresh = true; m_dpLastAvg = 0.0f; m_dpLastT = 1.0f; m_dpLastA = 0.0f;   // 2.244.0
		m_irClosedM = false; m_irDarkRun = 0; m_irBrightRun = 0; m_irBlackRun = 0; m_irOpenKey = LLONG_MIN; m_irWaitLogged = false;   // 2.177.0 / 2.179.0
		for (int i = 0; i < 8; i++) m_dblStageKey[i] = LLONG_MIN;
		m_ClipGuard.EarlyReset();
		m_dbLaserBefore = 1.0f;
		m_dbProc = key - 1;
		m_dpProc = key - 1;
		m_dpRun = false; m_dpL = 1.0f;   // 2.244.14
	}
	m_dbLastKey = key;
	{	// 2.244.4
		DpFrame& q = m_dpF[(size_t)(key & 63)];
		q = DpFrame();
		q.fresh = m_dpFresh;
		m_dpFresh = false;
	}
	const UINT zero[4] = {};
	m_pDeviceContext->ClearUnorderedAccessViewUint(m_dblUav, zero);
	ID3D11ShaderResourceView* srv[1] = { in->pShaderResource };
	ID3D11UnorderedAccessView* uav[1] = { m_dblUav };
	ID3D11SamplerState* smp[1] = { m_dblSmp };
	{	// 2.244.2: DBLE+'s lift per area: the picture between its bars, without the bottom 14% (subtitles), as 2.230.2
		float act[8] = { 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, -1.0f, 2.0f, 2.0f };   // 2.253.0: [4..7] Keep: everything (Ignore subtitles off)
		const float W = (float)in->desc.Width, H = (float)in->desc.Height, rh = (float)rect.Height();
		const bool bars = m_ClipGuard.StableBarsValid();
		const float t = bars ? std::clamp(m_ClipGuard.StableTopBarFrac(), 0.0f, 0.45f) : 0.0f, bb = bars ? std::clamp(m_ClipGuard.StableBottomBarFrac(), 0.0f, 0.45f) : 0.0f;
		if (m_dpOn) {   // 2.244.4: with either lift (was per area only): DBLE+'s cuts
			act[0] = rect.left / W; act[2] = rect.right / W;
			act[1] = (rect.top + t * rh) / H; act[3] = (rect.top + t * rh + (1.0f - t - bb) * rh * 0.86f) / H;
		}
		if (SubIgnore()) {   // 2.253.0: Ignore subtitles: the same part as the lift per area's
			act[4] = rect.left / W; act[6] = rect.right / W;
			act[5] = (rect.top + t * rh) / H; act[7] = (rect.top + t * rh + (1.0f - t - bb) * rh * 0.86f) / H;
		}
		m_pDeviceContext->UpdateSubresource(m_dblCB, 0, nullptr, act, 0, 0);
		ID3D11Buffer* cbs[1] = { m_dblCB };
		m_pDeviceContext->CSSetConstantBuffers(0, 1, cbs);
	}
	m_pDeviceContext->CSSetShader(m_pCSDbl, nullptr, 0);
	m_pDeviceContext->CSSetShaderResources(0, 1, srv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
	m_pDeviceContext->CSSetSamplers(0, 1, smp);
	m_pDeviceContext->Dispatch(960 / 8, (540 + 7) / 8, 1);
	ID3D11ShaderResourceView* nsrv[1] = {};
	ID3D11UnorderedAccessView* nuav[1] = {};
	ID3D11Buffer* ncb[1] = {};
	m_pDeviceContext->CSSetShaderResources(0, 1, nsrv);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, ncb);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);
	const int w = m_dblStageW;
	m_dblStageW = (m_dblStageW + 1) % 8;
	if (m_dblStageKey[w] != LLONG_MIN) m_dbLost++;   // a readback not collected before its slot came round again
	m_pDeviceContext->CopyResource(m_dblStage[w], m_dblBuf);
	m_dblStageKey[w] = key;
}


// At each shown frame: the wanted laser state for the frame lead frames ahead (1 = off: black, and
// the black lasts at least the minimum, or it is already off; 0 = on, also when not known), to the
// player through the shared block: [0] magic, [1] want (-1 = not in use), [2] shown frame,
// [3] tick, [4] that frame's peak (x10000, -1 not known), [5] counter.
void CDX11VideoProcessor::LaserUpdate(REFERENCE_TIME frameStartTime)
{
	if (!m_pLaser) {
		if (!m_hLaserMap) m_hLaserMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 512, L"Local\\ClipGuard_laser_v1");   // 2.194.0: 128 (was 64); 2.234.3: 512 (DBLE 2.0's frames ahead)
		if (m_hLaserMap) m_pLaser = (volatile int32_t*)MapViewOfFile(m_hLaserMap, FILE_MAP_WRITE, 0, 0, 512);
		if (!m_pLaser) return;
	}
	const bool use = m_view.magic == 0x56574543 && (CapOld() ? m_view.laserVp == 1 : m_view.laserMode >= 1) && m_blkOk && m_laserShownSeq >= 0;   // 2.165.3 (2.168.0: Video Processor too)
	int want = -1, peak = -1;
	int lightPlan[23];   // 2.238.0: laser off on black for the shown frame and the 12 after it (-1 not known) (2.240.4: room for 23; only 13 worked out)
	for (int j = 0; j < 23; j++) lightPlan[j] = -1;
	long long s = 0;
	if (use) {
		s = m_laserShownSeq;   // 2.165.3: the shown frame's count (was its time / frame length)
		LaserCollect();
		// 2.166.0: the picture is held m_laserT frames (24); every frame up to there is measured. Off is
		// wanted from offF frames before the first black frame and on from onF frames before the first
		// frame with picture (the TITAN's call times, from the player in ms), so the light changes on
		// those frames. A black too short for an off and then an on in time keeps the light on.
		const int T = std::max(0, m_laserT);
		const double frMs = m_rtAvgTimePerFrame > 0 ? (double)m_rtAvgTimePerFrame / 10000.0 : 41.708;
		const int onF = std::clamp(m_view.laserLead, 0, std::max(0, T - 1));   // 2.168.4: set in frames (was ms)
		// off early by (ms): negative = late, off only once that much of the black has been shown (the
		// TITAN's light goes off about 0.15-0.2 s before a picture sent at the same moment: J test)
		// 2.168.3: laserMin is in frames now (negative = late), so what is set is exactly what happens
		// 2.168.4: the Video Processor has its own (1 frame late by default: its newest measure is a frame behind)
		const int offF = std::clamp(CapOld() ? m_view.laserOffVp : m_view.laserMin, -30, std::max(0, T - 1));
		auto black = [&](long long k) -> int {
			const BlkRes& r = m_blk[(size_t)(k & 63)];
			if (r.key != k || r.peak < 0) return -1;
			return r.peak <= 200 ? 1 : 0;   // the brightest patch at 2% or below: black
		};
		// the furthest frame whose measurement is back (the newest takes about a frame)
		long long hz = s + T;
		while (hz > s - 8 && black(hz) == -1) hz--;   // 2.168.0: with no look-ahead the newest known frame is behind the shown one
		const long long lead = hz - s;
		long long f = hz;
		const BlkRes& rf = m_blk[(size_t)(f & 63)];
		peak = rf.key == f ? rf.peak : -1;
		want = 0;
		if (m_laserWant == 1) {
			// off: stay off until a frame with picture AFTER the black's start is onF frames away (or
			// nearer). 2.166.1: the frames before the black (still shown while the off call runs) don't
			// count: 2.166.0 turned the light back on for them and off again mid-black.
			want = 1;
			const long long lo = std::max(m_laserBlackFrom, std::min(s, hz)), hi = std::max(lo, std::min(s + onF, hz));   // 2.168.0: from the newest known frame when it is behind
			for (long long k = lo; k <= hi; k++) if (black(k) != 1) { want = 0; m_laserNoOffUntil = k; break; }   // 2.168.2: this black is done
		}
		else if (hz >= s + offF) {
			// on: go off when the frame offF ahead is black and stays black for onF frames from there
			// (the on call can only go out once the off call is back, offF frames from now), or to the
			// furthest frame seen when that is nearer
			const long long a = s + offF;   // with a late off, a black frame already shown
			// 2.168.2: the black must last laserShort ms (0 = Auto: the on time, so the light is back for the picture)
			const int shortMs = std::clamp(m_view.laserShort, 0, 3000);
			const int runF = shortMs > 0 ? std::max(1, (int)llround(shortMs / frMs)) - 1 : onF;   // 2.168.3: nearest frame
			const long long need = std::min(std::max(a + runF, s), hz);
			bool ok = black(a) == 1 && a > m_laserNoOffUntil;   // 2.168.2: a black relit for its picture isn't switched off again
			for (long long k = a; ok && k <= need; k++) if (black(k) != 1) ok = false;
			want = ok ? 1 : 0;
			if (ok) m_laserBlackFromNew = a;   // 2.166.1: where this black starts
		}
		{	// 2.238.0: the same rules, worked out on for the next 12 frames from what is measured now (the player sends
			// each switch ahead to the laser app with the moment its frame is shown)
			int wPrev = want;
			long long bFrom = (want == 1 && m_laserWant != 1) ? m_laserBlackFromNew : m_laserBlackFrom;
			long long noOff = m_laserNoOffUntil;
			lightPlan[0] = want;
			for (int j = 1; j < 13; j++) {
				const long long sj = s + j;
				if (hz < sj) break;   // not measured that far
				int w = 0;
				long long bNew = bFrom;
				if (wPrev == 1) {
					w = 1;
					const long long lo = std::max(bFrom, std::min(sj, hz)), hi = std::max(lo, std::min(sj + onF, hz));
					for (long long k = lo; k <= hi; k++) if (black(k) != 1) { w = 0; noOff = k; break; }
				}
				else if (hz >= sj + offF) {
					const long long a = sj + offF;
					const int shortMs = std::clamp(m_view.laserShort, 0, 3000);
					const int runF = shortMs > 0 ? std::max(1, (int)llround(shortMs / frMs)) - 1 : onF;
					const long long need = std::min(std::max(a + runF, sj), hz);
					bool ok = black(a) == 1 && a > noOff;
					for (long long k = a; ok && k <= need; k++) if (black(k) != 1) ok = false;
					w = ok ? 1 : 0;
					if (ok) bNew = a;
				}
				if (w == 1 && wPrev != 1) bFrom = bNew;
				wPrev = w;
				lightPlan[j] = w;
			}
		}
		m_laserOnF = onF; m_laserOffF = offF;
		if (s != m_laserKey) {
			m_laserKey = s;
			// 2.165.1: the once-a-second count
			m_lzFrames++;
			if (peak < 0) m_lzMissing++;
			else { m_lzMin = std::min(m_lzMin, peak); m_lzMax = std::max(m_lzMax, peak); if (peak <= 200) m_lzBlack++; m_lzAheadSum += (unsigned)std::max(0LL, f - s); }
			const DWORD now = GetTickCount();
			if (now - m_lzTick >= 1000) {
				if (m_lzTick != 0) {
					char t[520];
					sprintf_s(t, "%u frames, %u peak known, %u missing, %u readbacks lost, %u black, peak min %d max %d (x10000, black = 200 or less), seen %d ahead, used %.1f frames ahead on average, held %d (on %d / off %d frames early), shown frame %lld, newest measured %lld, %u came back %.1f frames late on average (max %d), average level of the measured frames min %.1f%% max %.1f%%",
						m_lzFrames, m_lzFrames - m_lzMissing, m_lzMissing, m_lzLost, m_lzBlack, m_lzMin == INT_MAX ? -1 : m_lzMin, m_lzMax, (int)lead,
						m_lzFrames > m_lzMissing ? (double)m_lzAheadSum / (double)(m_lzFrames - m_lzMissing) : -1.0, m_laserT, m_laserOnF, m_laserOffF, s, m_blkLastKey, m_lzColN, m_lzColN ? (double)m_lzColAgeSum / (double)m_lzColN : -1.0, m_lzColAgeMax,
						m_lzAvgMax < 0.0f ? -1.0 : (double)m_lzAvgMin * 100.0, m_lzAvgMax < 0.0f ? -1.0 : (double)m_lzAvgMax * 100.0);
					LaserLogLine(t);   // 2.165.2: m_pFilter->LogLine has no sink in the player
				}
				m_lzTick = now; m_lzFrames = m_lzMissing = m_lzBlack = m_lzLost = m_lzAheadSum = m_lzColN = m_lzColAgeSum = 0; m_lzColAgeMax = -1; m_lzMin = INT_MAX; m_lzMax = -1; m_lzAvgMin = 2.0f; m_lzAvgMax = -1.0f;
			}
			if (want == 1 && m_laserWant != 1) { m_laserOffs++; m_laserBlackFrom = m_laserBlackFromNew; }   // 2.166.1
			if (want == 1) m_laserOffFrames++;
			m_laserWant = want;
		}
	}
	else m_laserWant = 0;
	m_pLaser[1] = want;
	m_pLaser[2] = (int32_t)s;
	m_pLaser[3] = (int32_t)GetTickCount();
	m_pLaser[4] = peak;
	m_pLaser[50] = m_laAutoPick == -2 ? 0 : m_laAutoPick;   // public 2.0.3: automatic look-ahead: 48, 24, -1 = can't, 0 = not automatic
	m_pLaser[51] = m_laAutoNeedMB;
	m_pLaser[52] = m_laAutoFreeMB;
	m_pLaser[6] = m_holdMs;   // 2.167.0: the picture's hold in ms (the player holds the sound by it)
	{	// 2.169.0: DBLE off at cuts: the shown frame's state for the player (1 = DBLE off), and how many windows so far
		const bool dbleOff = m_dpOn || DbleOffShown();   // 2.170.0: decided early with the 24-frame hold   // 2.244.0: DBLE is off while DBLE+ holds
		if (!m_dpOn && m_laserShownSeq >= 0 && m_laserShownSeq != m_dbPctKey) { m_dbPctKey = m_laserShownSeq; m_dbPctAll++; if (!dbleOff) m_dbPctOn++; }   // 2.192.0
		if (dbleOff != m_dbleOffLast) {
			m_dbleOffLast = dbleOff;
			char t[260];
			if (m_ClipGuard.DbleDarkActive())   // 2.171.0
				sprintf_s(t, "DBLE: want %s at shown frame %lld (dark scenes only: DBLE level %.0f, average %.1f%%, dark below %.1f %s, %s; cut windows %u)", dbleOff ? "OFF" : "on", m_laserShownSeq, m_ClipGuard.DbleLevel(), m_ClipGuard.AvgShown(), m_ClipGuard.DbleDarkAvg() ? m_ClipGuard.DbleDarkBelowAvg() : (float)m_ClipGuard.DbleDarkBelow(), m_ClipGuard.DbleDarkAvg() ? "% average" : "DBLE level", m_ClipGuard.DbleDarkOff() ? "not a dark scene" : "dark scene", m_ClipGuard.DbleCutCount());
			else
				sprintf_s(t, "DBLE off at cuts: want %s at shown frame %lld (window %u, off %d frames early, back on after %d)", dbleOff ? "OFF" : "on", m_laserShownSeq, m_ClipGuard.DbleCutCount(), m_view.dbleLead, m_view.dbleBack);
			LaserLogLine(t);
		}
		m_pLaser[7] = dbleOff ? 1 : 0;
		m_pLaser[8] = (int32_t)m_ClipGuard.DbleCutCount();
	}
	{	// 2.177.0: iris in dark scenes: the shown frame's state for the player (1 = iris closed), and with Deeper
		// blacks the picture's gain: it follows the switch irisDelay ms later (the call and the iris take time),
		// over kIrisRampMs, and never lifts the frame's brightest 0.05% past full
		const bool want = m_irOn && m_dbMeasure && m_laserShownSeq >= 0 && IrisFlag(m_laserShownSeq) == 1;
		const ULONGLONG now = GetTickCount64();
		const float full = (m_irOn && m_view.irisDark == 2) ? std::pow((float)std::clamp((int)m_view.irisGain, 100, 500) / 100.0f, 1.0f / kIrisGamma) : 1.0f;
		const float target = want ? full : 1.0f;
		const long long delay = std::clamp((int)m_view.irisDelay, 0, 3000);
		if (want != m_irWantLast) {
			m_irWantLast = want;
			m_irT0 = now; m_irGainFrom = m_irGain; m_irGainTo = target;
			char t[240];
			sprintf_s(t, "Iris in dark scenes: want %s at shown frame %lld (%s, picture gain to %.3f after %lld ms)", want ? "CLOSED (F7.0)" : "open", m_laserShownSeq, m_view.irisDark == 2 ? "Deeper blacks" : "Darker picture", target, delay);
			LaserLogLine(t);
		}
		else if (target != m_irGainTo) { m_irT0 = now >= (ULONGLONG)delay ? now - (ULONGLONG)delay : 0; m_irGainFrom = m_irGain; m_irGainTo = target; }   // the setting changed: at once
		const long long el = (long long)(now - m_irT0) - delay;
		m_irGain = el <= 0 ? m_irGainFrom : m_irGainFrom + (m_irGainTo - m_irGainFrom) * std::min(1.0f, (float)el / (float)kIrisRampMs);
		float out = m_irGain;
		if (out > 1.0f && m_laserShownSeq >= 0) {
			const DbRes& r = m_dbRes[(size_t)(m_laserShownSeq & 63)];
			if (r.key == m_laserShownSeq && r.p > 0.01f) out = std::min(out, 0.98f / r.p);
		}
		out = std::max(out, 1.0f);
		m_irGainOut = out;
		m_irShown = want;
		m_ClipGuard.SetIrisGain(out);
		m_pLaser[9] = want ? 1 : 0;
		m_pLaser[10] = (int32_t)(out * 1000.0f + 0.5f);
		// 2.178.0: the banner's DBLE level: the shown frame's level from the early measure (real at every level;
		// ClipGuard's own measure reads 0 under about 100), eased a little so it can be read; a jump at once.
		// Both go to the player (x10) for the log, so they can be compared.
		bool have = false;
		if (m_dbMeasure && m_laserShownSeq >= 0) {
			const DbRes& r = m_dbRes[(size_t)(m_laserShownSeq & 63)];
			if (r.key == m_laserShownSeq) {
				have = true;
				if (!m_meterOk || std::fabs(r.p - m_meterLv) > 0.04f) m_meterLv = r.p;
				else m_meterLv += 0.3f * (r.p - m_meterLv);
			}
		}
		if (have) m_meterOk = true;
		else if (!m_dbMeasure || m_laserShownSeq < 0) m_meterOk = false;   // (a readback that never came: the last value stays)
		m_pLaser[11] = m_meterOk ? (int32_t)(m_meterLv * 2550.0f + 0.5f) : -1;
		m_pLaser[12] = (int32_t)(m_ClipGuard.DbleLevel() * 10.0f + 0.5f);
	}
	{	// 2.198.0: where the picture is on the screen (its letterbox bars measured, as the banner does), x10000 of the
		// window's height, for the player's volume card; -1 when not known
		int32_t t = -1, b = -1;
		const int H = (int)m_windowRect.Height();
		CRect v = m_videoRect;
		v.IntersectRect(v, CRect(0, 0, (int)m_windowRect.Width(), H));
		if (H > 0 && !v.IsRectEmpty()) {
			const float vh = (float)v.Height();
			float top = (float)v.top, bot = (float)v.bottom;
			if (m_ClipGuard.StableBarsValid()) {
				const float tf = m_bnTopFrac >= 0.0f ? m_bnTopFrac : m_ClipGuard.StableTopBarFrac();
				top += std::max(0.0f, tf) * vh;
				bot -= std::max(0.0f, m_ClipGuard.StableBottomBarFrac()) * vh;
				if (bot - top < vh * 0.3f) { top = (float)v.top; bot = (float)v.bottom; }
			}
			t = (int32_t)std::lround(top * 10000.0f / H);
			b = (int32_t)std::lround(bot * 10000.0f / H);
		}
		m_pLaser[18] = t;
		m_pLaser[19] = b;
	}
	// 2.194.0: the capture-to-screen time in this PC (ms, -1 = not capturing), for the capture card's sound
	m_pLaser[16] = LatencyLive() ? (int32_t)std::lround(m_latTotalMs) : -1;
	m_pLaser[17] = (int32_t)GetTickCount();
	{	// 2.238.0: this moment ([25] / [26], QueryPerformanceCounter, ms, low / high) and the frame length ([27], us), for
		// the switches sent ahead below (2.239.0: DBLE 2.0's [20]-[24], [28]-[30] and [32]-[103] are no longer written)
		LARGE_INTEGER qf, qc; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&qc);
		const long long nowMs = (long long)((double)qc.QuadPart * 1000.0 / (double)qf.QuadPart);
		m_pLaser[25] = (int32_t)(nowMs & 0xFFFFFFFF);
		m_pLaser[26] = (int32_t)(nowMs >> 32);
		m_pLaser[27] = m_rtAvgTimePerFrame > 0 ? (int32_t)(m_rtAvgTimePerFrame / 10) : 41708;
		// 2.244.9: from that moment to the refresh this frame comes up on ([20], us; [21] 1 = known), for DBLE+'s levels: the
		// wait is 17-53 ms in the F11 logs of 14-15 Dec, with the work a frame takes, and the laser came early by it
		m_ftDrawn = qc.QuadPart;
		m_ftAim = m_dpOn ? FrameLockAim(frameStartTime) : 0;
		m_pLaser[20] = m_ftAim ? (int32_t)std::llround(((double)m_ftAim * 1000.0 / (double)qf.QuadPart - (double)nowMs) * 1000.0) : 0;
		m_pLaser[21] = m_ftAim ? 1 : 0;
	}
	{	// 2.266.0: the tablet app's numbers (the player reads them and sends them on). [30] 0x54424C31 = these are written;
		// [31] the lift: 0 DBLE+ not on, 1 whole picture, 2 per area, 3 AI per area; [32] per area / AI: the share of the lift
		// the picture uses x1000 (-1 = not measured now); [33] / [34] whole picture: the lift and the most it can be, x1000;
		// [35] the dimming x1000 (1000 = full laser; -1 = DBLE+ not on); [36] GPU load % (-1 = not known); [37] / [38] a
		// frame's render time and the frame's own time, ms x100 (-1 = not known); [39] / [40] the source's size; [41] 0 SDR,
		// 1 HDR10, 2 HLG, 3 Dolby Vision; [42] its bits; [43] 1 = interlaced; [44] primaries: 0 other, 1 BT.709, 2 BT.2020;
		// [45] the status: 0 the guard is off, 1 no video, 2 measured ([46] = the clip level x10, 2550 = no clipping),
		// 3 the guard ([46] = its % x10); [47] the source's own clipping, % x10 (0 = none); [48] the scene's nits (-1 = not
		// known); [49] the calibration LUT: 0 applied, 1 failed to load, 2 off, 3 none. The same values the banner shows.
		const bool cgView = m_view.magic == 0x56574543;
		const int deep = (cgView && m_view.dpDeep >= 5 && m_view.dpDeep <= 20) ? (int)m_view.dpDeep : 8;
		const float gam = m_sigGamma > 0.1f ? m_sigGamma : 2.4f;
		const float share = (m_dpOn && m_dpState != 3 && m_dpShownShare < 0.999f) ? std::max(m_dpShownShare, 0.01f) : 1.0f;
		const float dimX = 1.0f / share;
		const bool dl = m_dpOn && m_dlShown;
		m_pLaser[31] = !m_dpOn ? 0 : dl ? (m_aiShown ? 3 : 2) : 1;
		m_pLaser[32] = (dl && m_laAvg >= 0.0f && GetTickCount64() - m_laT < 1500) ? (int32_t)std::lround(m_laAvg * 1000.0f) : -1;
		m_pLaser[33] = (int32_t)std::lround(std::pow(dimX, 1.0f / gam) * 1000.0f);
		m_pLaser[34] = (int32_t)std::lround(std::pow((float)deep, 1.0f / gam) * 1000.0f);
		m_pLaser[35] = m_dpOn ? (int32_t)std::lround(dimX * 1000.0f) : -1;
		m_pLaser[36] = (int32_t)m_loadGpu;
		m_pLaser[37] = m_loadMs > 0.0f ? (int32_t)std::lround(m_loadMs * 100.0f) : -1;
		{ const float lim = FrameLimitMs(); m_pLaser[38] = lim > 0.0f ? (int32_t)std::lround(lim * 100.0f) : -1; }
		m_pLaser[39] = (int32_t)m_srcRectWidth;
		m_pLaser[40] = (int32_t)m_srcRectHeight;
		m_pLaser[41] = m_Dovi.bValid ? 3 : m_decExFmt.VideoTransferFunction == MFVideoTransFunc_2084 ? 1 : m_decExFmt.VideoTransferFunction == MFVideoTransFunc_HLG ? 2 : 0;
		{
			int bits = m_srcParams.CDepth;
			if (m_srcParams.str) {
				const std::wstring_view fn(m_srcParams.str);
				if (fn == L"P010" || fn == L"P210" || fn == L"Y210" || fn == L"Y410") bits = 10;
			}
			m_pLaser[42] = (int32_t)bits;
		}
		m_pLaser[43] = m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE ? 1 : 0;
		m_pLaser[44] = (m_Dovi.bValid || m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) ? 2 : m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT709 ? 1 : 0;
		{
			int st = 0, sv = 0;
			if (m_ClipGuard.MeasuredMode() && m_ClipGuard.FixOn() && m_ClipGuard.RampStale()) st = 1;
			else if (m_ClipGuard.MeasuredMode() && m_ClipGuard.FixOn() && m_ClipGuard.Measured()) { st = 2; sv = (int)std::lround(m_ClipGuard.ClipLevel() * 10.0f); }
			else if (m_ClipGuard.FixOn() && m_ClipGuard.Measured()) { st = 3; sv = (int)std::lround(m_ClipGuard.FixPct() * 10.0f); }
			m_pLaser[45] = st;
			m_pLaser[46] = sv;
		}
		m_pLaser[47] = (int32_t)std::lround(std::max(0.0f, m_ClipGuard.SourceClip()) * 1000.0f);
		m_pLaser[48] = m_bMLFeaturesReady ? (int32_t)std::lround(std::max(0.0f, m_MLMeanNitsRaw)) : -1;
		{
			int lut;
			if (m_ClipGuard.Lut() != 0) { const int ls = m_ClipGuard.LutState(); lut = (ls == 1 && m_bCubeLutEnabled) ? 0 : ls == 2 ? 1 : ls == 3 ? 2 : 3; }
			else lut = m_bCubeLutEnabled ? 0 : m_bCubeLutFailed ? 1 : m_bCubeLutHad ? 2 : 3;
			m_pLaser[49] = lut;
		}
		m_pLaser[30] = 0x54424C31;   // "TBL1"
	}
	{	// 2.238.0: the TITAN's switches for the shown frame and the 12 after it, so the player can send each one ahead to
		// the laser app with the moment its frame is shown ([25] / [26] now, [27] the frame length): [104 + j] bits 1 laser
		// off, 2 DBLE off, 4 iris closed; 8 / 16 / 32 = each of those known; [117] the shown frame
		auto dbleAt = [&](int j) -> int {
			if (m_laserShownSeq < 0) return -1;
			if (m_dpOn) return 1;   // 2.244.0: DBLE stays off while DBLE+ holds
			if (j == 0) return DbleOffShown() ? 1 : 0;
			bool dd = false, dc = false;
			const bool hs = m_ClipGuard.SnapAhead(j, dd, dc);
			if (m_ClipGuard.DbleDarkActive()) { if (!hs) return -1; if (dd) return 1; }
			if (!m_ClipGuard.DbleCutActive()) return 0;
			if (m_dbEarly) { const long long k = m_laserShownSeq + j; if (m_dbFlagKey[(size_t)(k & 63)] != k) return -1; return DbleFlag(k) >= 1 ? 1 : 0; }
			if (!hs) return -1;
			return dc ? 1 : 0;
		};
		auto irisAt = [&](int j) -> int {
			if (m_laserShownSeq < 0) return -1;
			if (!(m_irOn && m_dbMeasure)) return 0;
			const long long k = m_laserShownSeq + j;
			if (m_dbFlagKey[(size_t)(k & 63)] != k) return -1;
			return IrisFlag(k) == 1 ? 1 : 0;
		};
		// 2.244.0: DBLE+: bit 64 = it dims, 128 = known, bits 8-23 the frame's light share x 65535. The shown frame's is always
		// known (full while the look-ahead fills)
		auto dpAt = [&](int j) -> int {
			if (!m_dpOn) return 0;
			const long long k = m_laserShownSeq + j;
			if (j > 0 && (m_laserShownSeq < 0 || !m_dbMeasure || m_dpKey[(size_t)(k & 63)] != k)) return 0;
			return 64 | 128 | (std::clamp((int)std::lround(DpShare(m_laserShownSeq < 0 ? -1 : k) * 65535.0f), 1, 65535) << 8);
		};
		for (int j = 0; j < 23; j++) {   // 2.240.4: 23 frames (was 13), [104]-[126]; the shown frame moves to [127]
			const int l = j < 13 ? (use ? lightPlan[j] : 0) : -1, d = dbleAt(j), i = irisAt(j);
			m_pLaser[104 + j] = (l >= 0 ? (8 | l) : 0) | (d >= 0 ? (16 | (d << 1)) : 0) | (i >= 0 ? (32 | (i << 2)) : 0) | dpAt(j);
		}
		m_pLaser[127] = (int32_t)m_laserShownSeq;
	}
	DiagWrite();   // 2.272.0
	m_pLaser[5] = (int32_t)++m_laserSeq;
	m_pLaser[0] = 0x4C415352;   // "LASR"
}

bool CDX11VideoProcessor::RifeMotionGate(REFERENCE_TIME shownT)
{
	if (!m_mvOk || m_rtAvgTimePerFrame <= 0 || shownT == INVALID_TIME) return true;
	RifeMotionCollect();
	const int lvl = std::clamp(m_view.rifeMove, 1, 3);
	const long long s = llround((double)shownT / (double)m_rtAvgTimePerFrame);
	bool on = false;
	for (long long k = s - 3; k <= s + 2 && !on; k++) {
		const MvRes& r = m_mvRes[(size_t)(k & 63)];
		if (r.key != k || r.valid < 50) continue;
		on = r.m[lvl - 1] * 5 >= r.valid;   // 20% or more of the textured blocks
	}
	const MvRes& r0 = m_mvRes[(size_t)(s & 63)];
	if (r0.key == s && r0.valid >= 50) { m_mvShareSum += 100.0 * r0.m[lvl - 1] / r0.valid; m_mvShareN++; }
	if (on) m_rifeGateOn++; else m_rifeGateOff++;
	if (on != m_rifeGateLast && (m_rifeGateOn + m_rifeGateOff) > 1) m_rifeGateSwitch++;
	m_rifeGateLast = on;
	return on;
}

// 2.182.0: RIFE with an 8-bit output: the 10-bit picture in between to the 8-bit back buffer, dithered
// exactly as the final pass dithers the real frames (the same dither texture; Dither Temporal moves it).
static const char kRifeOut8[] = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
Texture2D texDither : register(t1);
SamplerState sampDither : register(s1);
cbuffer C : register(b0)
{
	float2 ditherCoordScale;
	float2 ditherOffset;
	float ditherOn;
	float3 pad;
};
struct PS_INPUT
{
	float4 Pos : SV_POSITION;
	float2 Tex : TEXCOORD;
};
float4 main(PS_INPUT input) : SV_Target
{
	float4 pixel = tex.Sample(samp, input.Tex);
	if (ditherOn > 0.5) {
		float4 d = texDither.Sample(sampDither, input.Tex * ditherCoordScale + ditherOffset);
		pixel = floor(pixel * 255.0 + d) / 255.0;
	}
	return pixel;
}
)";

bool CDX11VideoProcessor::RifeOut8Init()
{
	if (m_pPSRifeOut8 && m_rifeOut8CB) return true;
	if (!m_pPSRifeOut8) {
		CComPtr<ID3DBlob> b;
		if (FAILED(CompileShader(std::string(kRifeOut8, sizeof(kRifeOut8) - 1), nullptr, "ps_4_0", &b)) || !b
			|| FAILED(m_pDevice->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pPSRifeOut8))) {
			m_pFilter->LogLine("renderer: RIFE 8-bit output: the dither pass did not compile");
			return false;
		}
	}
	if (!m_rifeOut8CB) {
		D3D11_BUFFER_DESC cbd = { 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		if (FAILED(m_pDevice->CreateBuffer(&cbd, nullptr, &m_rifeOut8CB))) return false;
	}
	return true;
}

void CDX11VideoProcessor::RifeOut8Draw(ID3D11Texture2D* pBackBuffer)
{
	if (!pBackBuffer || !m_rifeMid || !m_rifeMidSrv || !m_pPSRifeOut8 || !m_rifeOut8CB) return;
	Tex2D_t t;
	t.pTexture = m_rifeMid;
	m_rifeMid->GetDesc(&t.desc);
	t.pShaderResource = m_rifeMidSrv;
	const bool dith = m_bDitherActive && m_TexDither.pShaderResource;
	FLOAT off[2] = { 0.0f, 0.0f };
	if (dith && m_ClipGuard.TemporalDither()) {
		m_DitherSeed = m_DitherSeed * 1664525u + 1013904223u;
		off[0] = (float)((m_DitherSeed >> 8) % dither_size) / dither_size;
		off[1] = (float)((m_DitherSeed >> 20) % dither_size) / dither_size;
	}
	const FLOAT c[8] = { (float)t.desc.Width / dither_size, (float)t.desc.Height / dither_size, off[0], off[1], dith ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
	m_pDeviceContext->UpdateSubresource(m_rifeOut8CB, 0, nullptr, c, 0, 0);
	if (dith) {
		m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexDither.pShaderResource.p);
		m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerDither.p);
	}
	const CRect r(0, 0, (int)t.desc.Width, (int)t.desc.Height);
	TextureCopyRect(t, pBackBuffer, r, r, m_pPSRifeOut8, m_rifeOut8CB, 0, false);
	ID3D11ShaderResourceView* none[2] = {};
	m_pDeviceContext->PSSetShaderResources(0, 2, none);   // the picture in between is written by RIFE again next frame
}

// Keeps this frame's finished picture and makes the one in between it and the last frame.
// True when that one is ready (m_rifeMid).
bool CDX11VideoProcessor::RifePrepare(ID3D11Texture2D* pBackBuffer, REFERENCE_TIME frameStartTime)
{
	if (!pBackBuffer) return false;
	D3D11_TEXTURE2D_DESC bd;
	pBackBuffer->GetDesc(&bd);
	// 2.182.0: an 8-bit output too (Output bit depth 8-bit)
	const bool is8 = bd.Format == DXGI_FORMAT_B8G8R8A8_UNORM || bd.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
	if ((bd.Format != DXGI_FORMAT_R10G10B10A2_UNORM && !is8) || bd.SampleDesc.Count != 1) {
		if (!m_rifeTried) { m_rifeTried = true; m_pFilter->LogLine("renderer: RIFE off: needs a 10-bit or 8-bit output (format %d)", (int)bd.Format); }
		return false;
	}
	if (bd.Width != m_rifeW || bd.Height != m_rifeH || bd.Format != m_rifeFmt) {
		m_rifeW = bd.Width; m_rifeH = bd.Height; m_rifeFmt = bd.Format;
		m_rifeTried = false;
		m_rifeTex[0].Release(); m_rifeTex[1].Release(); m_rifeSrv[0].Release(); m_rifeSrv[1].Release();
		RifeMotionRelease();   // 2.159.0
		m_rifeMid.Release(); m_rifeMidUav.Release(); m_rifeMidSrv.Release(); m_rifeOut8 = false;
		RifeReset();
		if (m_rifeLat != 0) {   // 2.148.0: back to what it was, then set again for the new size
			CComQIPtr<IDXGIDevice1> dxgi1(m_pDevice);
			if (dxgi1) dxgi1->SetMaximumFrameLatency(m_rifeLatBefore);
			m_rifeLat = 0;
		}
	}
	if (!m_rifeTried) {
		m_rifeTried = true;
		const bool ok = m_rife.Init(m_pDevice, bd.Width, bd.Height);
		if (ok) {
			D3D11_TEXTURE2D_DESC td = bd;
			td.MipLevels = 1; td.ArraySize = 1; td.Usage = D3D11_USAGE_DEFAULT; td.CPUAccessFlags = 0; td.MiscFlags = 0;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bool made = true;
			for (int i = 0; i < 2 && made; i++) {
				made = SUCCEEDED(m_pDevice->CreateTexture2D(&td, nullptr, &m_rifeTex[i])) && SUCCEEDED(m_pDevice->CreateShaderResourceView(m_rifeTex[i], nullptr, &m_rifeSrv[i]));
			}
			td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			if (is8) {   // 2.182.0: the picture in between stays 10-bit; it is dithered to the 8-bit back buffer when shown
				td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
				td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			}
			made = made && SUCCEEDED(m_pDevice->CreateTexture2D(&td, nullptr, &m_rifeMid)) && SUCCEEDED(m_pDevice->CreateUnorderedAccessView(m_rifeMid, nullptr, &m_rifeMidUav));
			if (made && is8) made = SUCCEEDED(m_pDevice->CreateShaderResourceView(m_rifeMid, nullptr, &m_rifeMidSrv)) && RifeOut8Init();
			m_rifeOut8 = made && is8;
			if (!made) { m_rife.Release(); m_pFilter->LogLine("renderer: RIFE off: can't make the picture textures%s", is8 ? " (8-bit output)" : ""); }
			else {
				m_pFilter->LogLine("renderer: RIFE ready, %ux%u, engine %ux%u%s%s", bd.Width, bd.Height, m_rife.Width(), m_rife.Height(), m_rife.Scaled() ? " (scaled)" : "", is8 ? ", 8-bit output (dithered)" : "");
			}
		} else {
			m_pFilter->LogLine("renderer: RIFE off: %s", m_rife.Why().c_str());
		}
	}
	if (!m_rife.Ready()) return false;
	// 2.141.7: two presents a frame. The 2.141.6 log: the presents blocked 15 + 36 ms a frame
	// (frames 61 ms instead of 42: a hold every second frame). Present waits when more than the
	// frame latency (default 3) are queued; with RIFE it's raised (2.148.0: and put back when off).
	if (m_rifeLat == 0) {
		CComQIPtr<IDXGIDevice1> dxgi1(m_pDevice);
		if (dxgi1) {
			UINT before = 0, after = 0;
			dxgi1->GetMaximumFrameLatency(&before);
			const HRESULT hrL = dxgi1->SetMaximumFrameLatency(6);
			dxgi1->GetMaximumFrameLatency(&after);
			m_pFilter->LogLine("renderer: RIFE frame latency %u -> %u (hr 0x%08X)", before, after, (unsigned)hrL);
			m_rifeLatBefore = before ? before : 3;
			m_rifeLat = after ? after : 6;
		}
	}
	// 2.148.0: a run that keeps failing (e.g. a driver error) turns RIFE off for this picture size
	if (m_rife.Fails() >= 30) {
		m_pFilter->LogLine("renderer: RIFE off: %d runs failed (%s)", m_rife.Fails(), m_rife.Why().c_str());
		m_rife.Release();
		return false;
	}
	// this frame's picture into the free slot; the frame before it must be the one just before
	// (not after a seek or a skipped frame)
	const int slot = m_rifeHavePrev ? 1 - m_rifeCur : m_rifeCur;
	m_pDeviceContext->CopyResource(m_rifeTex[slot], pBackBuffer);
	const REFERENCE_TIME dur = m_rtAvgTimePerFrame;
	const bool follows = m_rifeHavePrev && m_rifeLastT != INVALID_TIME && frameStartTime != INVALID_TIME && dur > 0
		&& std::abs(frameStartTime - m_rifeLastT - dur) < dur / 2;
	bool made = false;
	// 2.159.0: RIFE when moving (Media Player): still stretches show the real frame twice
	const bool gate = m_view.rifeMove < 1 || RifeMotionGate(frameStartTime - m_rtClipGuardShownDelay);   // 2.168.5: Video Processor too
	if (follows && gate) {
		// 2.150.0: RIFE upscale RAVU-Zoom-AR (setting), else Lanczos
		RifeTrt::UpFn upFn;
		if (m_view.rifeUp == 1) {
			m_Ravu.Request();
			if (m_Ravu.Ready(m_pDevice)) {
				const UINT ew = m_rife.Width(), eh = m_rife.Height(), pw = bd.Width, ph = bd.Height;
				upFn = [this, ew, eh, pw, ph](ID3D11ShaderResourceView* src, ID3D11RenderTargetView* rtv) -> bool {
					if (FAILED(FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, ew, eh, CRect(0, 0, ew, eh), 0, false))) return false;
					const UINT stride = sizeof(VERTEX), offset = 0;
					auto draw = [&](ID3D11RenderTargetView* r, const D3D11_VIEWPORT& vp, ID3D11PixelShader* ps, ID3D11ShaderResourceView* const* srvs, UINT nSrv, ID3D11Buffer* cb, ID3D11SamplerState* samp) {
						m_pDeviceContext->OMSetRenderTargets(1, &r, nullptr);
						m_pDeviceContext->RSSetViewports(1, &vp);
						m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
						m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
						m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
						m_pDeviceContext->PSSetShader(ps, nullptr, 0);
						m_pDeviceContext->PSSetShaderResources(0, nSrv, srvs);
						ID3D11SamplerState* sm = samp ? samp : m_pSamplerLinear.p;
						m_pDeviceContext->PSSetSamplers(0, 1, &sm);
						m_pDeviceContext->PSSetConstantBuffers(0, 1, &cb);
						m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
						m_pDeviceContext->IASetVertexBuffers(0, 1, &m_pVertexBuffer.p, &stride, &offset);
						m_pDeviceContext->Draw(4, 0);
						ID3D11ShaderResourceView* none[4] = {};
						m_pDeviceContext->PSSetShaderResources(0, 4, none);
						m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
					};
					return SUCCEEDED(m_Ravu.Run(m_pDeviceContext, src, CRect(0, 0, ew, eh), rtv, CRect(0, 0, pw, ph), draw));
				};
			}
		}
		made = m_rife.Run(m_pDeviceContext, m_rifeSrv[m_rifeCur], m_rifeSrv[slot], m_rifeMidUav, 0.005f * (float)std::min(m_view.rife, 100), upFn ? &upFn : nullptr);   // 2.144.0: strength 1-100% = t up to 0.5
		if (!made && m_rife.Fails() == 1) m_pFilter->LogLine("renderer: RIFE run failed: %s", m_rife.Why().c_str());
		// 2.161.1: the cut check's pairs of 4% or more, with their time, to the log
		RifeTrt::DiffRec dr[8];
		const int ndr = m_rife.TakeDiffs(dr, 8);
		for (int i = 0; i < ndr; i++) m_ClipGuard.AddRifeDiff(dr[i].q, dr[i].pct, dr[i].kind);
	}
	m_rifeCur = slot;
	m_rifeHavePrev = true;
	m_rifeLastT = frameStartTime;
	return made;
}

void CDX11VideoProcessor::ReleaseGeometry()
{
	m_pVSGeo.Release(); m_pPSGeo.Release(); m_pCBGeo.Release(); m_pRSGeo.Release();
	m_pGeoSRV.Release(); m_pGeoCopy.Release();
	m_bGeoTried = false;
	m_pVSCa.Release(); m_pPSCa.Release(); m_pCBCa.Release(); m_pRSCa.Release(); m_pCaSRV.Release(); m_pCaCopy.Release();   // 2.157.0
	m_bCaTried = false;
}

// The finished frame (picture, subtitles, banner, menus) is drawn again through a mesh
// that moves each of the 12 points by its amount, smoothly between them (a cubic across,
// a quadratic down, through all 12), onto black.
void CDX11VideoProcessor::DrawGeometry(ID3D11Texture2D* pBackBuffer)
{
	m_bCaInGeo = false;
	if (!pBackBuffer || !m_pDevice || !m_pDeviceContext || !m_view.geoOn) return;
	bool any = false;
	for (int i = 0; i < 24; i++) if (m_view.pt[i] != 0) { any = true; break; }
	if (!any) return;
	if (!m_bGeoTried) {
		m_bGeoTried = true;
		ID3DBlob* b = nullptr;
		if (SUCCEEDED(CompileShader(std::string(kGeoVS, sizeof(kGeoVS) - 1), nullptr, "vs_4_0", &b)) && b)
			m_pDevice->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pVSGeo);
		if (b) { b->Release(); b = nullptr; }
		if (SUCCEEDED(CompileShader(std::string(kGeoPS, sizeof(kGeoPS) - 1), nullptr, "ps_4_0", &b)) && b)
			m_pDevice->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pPSGeo);
		if (b) { b->Release(); b = nullptr; }
		D3D11_BUFFER_DESC bd = { 368, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };   // 2.158.0: with the colour fringe
		m_pDevice->CreateBuffer(&bd, nullptr, &m_pCBGeo);
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
		m_pDevice->CreateRasterizerState(&rd, &m_pRSGeo);
	}
	if (!m_pVSGeo || !m_pPSGeo || !m_pCBGeo || !m_pSamplerLinear) return;

	D3D11_TEXTURE2D_DESC d;
	pBackBuffer->GetDesc(&d);
	if (m_pGeoCopy) {
		D3D11_TEXTURE2D_DESC c;
		m_pGeoCopy->GetDesc(&c);
		if (c.Width != d.Width || c.Height != d.Height || c.Format != d.Format) { m_pGeoSRV.Release(); m_pGeoCopy.Release(); }
	}
	if (!m_pGeoCopy) {
		D3D11_TEXTURE2D_DESC c = d;
		c.MipLevels = 1; c.ArraySize = 1; c.SampleDesc.Count = 1; c.SampleDesc.Quality = 0;
		c.Usage = D3D11_USAGE_DEFAULT; c.BindFlags = D3D11_BIND_SHADER_RESOURCE; c.CPUAccessFlags = 0; c.MiscFlags = 0;
		if (FAILED(m_pDevice->CreateTexture2D(&c, nullptr, &m_pGeoCopy))) return;
		if (FAILED(m_pDevice->CreateShaderResourceView(m_pGeoCopy, nullptr, &m_pGeoSRV))) { m_pGeoCopy.Release(); return; }
	}
	m_pDeviceContext->CopyResource(m_pGeoCopy, pBackBuffer);

	ID3D11RenderTargetView* rtv = nullptr;
	if (FAILED(m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &rtv)) || !rtv) return;
	ID3D11DeviceContext* ctx = m_pDeviceContext;

	// keep the pipeline as it was
	ID3D11InputLayout* oIL = nullptr; ctx->IAGetInputLayout(&oIL);
	D3D11_PRIMITIVE_TOPOLOGY oTop; ctx->IAGetPrimitiveTopology(&oTop);
	ID3D11VertexShader* oVS = nullptr; ctx->VSGetShader(&oVS, nullptr, nullptr);
	ID3D11PixelShader* oPS = nullptr; ctx->PSGetShader(&oPS, nullptr, nullptr);
	ID3D11Buffer* oCB = nullptr; ctx->VSGetConstantBuffers(0, 1, &oCB);
	ID3D11ShaderResourceView* oSRV = nullptr; ctx->PSGetShaderResources(0, 1, &oSRV);
	ID3D11SamplerState* oSamp = nullptr; ctx->PSGetSamplers(0, 1, &oSamp);
	ID3D11RasterizerState* oRS = nullptr; ctx->RSGetState(&oRS);
	UINT nVP = 1; D3D11_VIEWPORT oVP = {}; ctx->RSGetViewports(&nVP, &oVP);
	ID3D11BlendState* oBS = nullptr; FLOAT oBF[4] = {}; UINT oSM = 0; ctx->OMGetBlendState(&oBS, oBF, &oSM);

	const FLOAT black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	ctx->ClearRenderTargetView(rtv, black);
	struct { float pt[24]; float prm[4]; float z[60]; float prm2[4]; } cbd = {};
	for (int i = 0; i < 24; i++) cbd.pt[i] = (float)m_view.pt[i] / 10000.0f;
	// 2.158.0: the lens colour fringe in the same resample (DrawCA then does nothing)
	bool anyCa = false;
	if (m_view.caOn == 1) for (int i = 0; i < 60; i++) if (m_view.ca[i] != 0) { anyCa = true; break; }
	if (anyCa) {
		for (int i = 0; i < 60; i++) cbd.z[i] = (float)m_view.ca[i] / 100.0f;
		cbd.prm2[0] = 1.0f;
		cbd.prm2[1] = (float)d.Width / 3840.0f;
	}
	m_bCaInGeo = anyCa;
	const UINT NX = 48, NY = 27;
	cbd.prm[0] = (float)NX; cbd.prm[1] = (float)NY;
	// 2.151.0: the dither step: 10-bit or 8-bit back buffer (0: none)
	cbd.prm[2] = (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) ? 1023.0f : (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM) ? 255.0f : 0.0f;
	cbd.prm[3] = (float)(m_geoFrame++ & 255);
	ctx->UpdateSubresource(m_pCBGeo, 0, nullptr, &cbd, 0, 0);
	const D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)d.Width, (FLOAT)d.Height, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_pRSGeo);
	ctx->OMSetRenderTargets(1, &rtv, nullptr);
	ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(m_pVSGeo, nullptr, 0);
	ID3D11Buffer* cb = m_pCBGeo;
	ctx->VSSetConstantBuffers(0, 1, &cb);
	ctx->PSSetShader(m_pPSGeo, nullptr, 0);
	ID3D11Buffer* oPSCB = nullptr; ctx->PSGetConstantBuffers(0, 1, &oPSCB);   // 2.151.0: the PS reads it too
	ctx->PSSetConstantBuffers(0, 1, &cb);
	ID3D11ShaderResourceView* srv = m_pGeoSRV;
	ctx->PSSetShaderResources(0, 1, &srv);
	ID3D11SamplerState* smp = m_pSamplerLinear;
	ctx->PSSetSamplers(0, 1, &smp);
	ctx->Draw(NX * NY * 6, 0);

	ID3D11ShaderResourceView* nullSRV = nullptr;
	ctx->PSSetShaderResources(0, 1, &nullSRV);
	ctx->OMSetRenderTargets(0, nullptr, nullptr);
	ctx->IASetInputLayout(oIL); ctx->IASetPrimitiveTopology(oTop);
	ctx->VSSetShader(oVS, nullptr, 0); ctx->PSSetShader(oPS, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, &oCB); ctx->PSSetShaderResources(0, 1, &oSRV); ctx->PSSetSamplers(0, 1, &oSamp);
	ctx->PSSetConstantBuffers(0, 1, &oPSCB); if (oPSCB) oPSCB->Release();
	ctx->RSSetState(oRS); if (nVP) ctx->RSSetViewports(1, &oVP);
	ctx->OMSetBlendState(oBS, oBF, oSM);
	if (oIL) oIL->Release(); if (oVS) oVS->Release(); if (oPS) oPS->Release(); if (oCB) oCB->Release();
	if (oSRV) oSRV->Release(); if (oSamp) oSamp->Release(); if (oRS) oRS->Release(); if (oBS) oBS->Release();
	rtv->Release();
}

// ---- 2.157.0: lens colour fringe (lateral chromatic aberration) ---------------------------
// The lens puts red and blue a little off green, more towards the sides. Per zone (5 x 3,
// smooth between the zone centres) red and blue are taken from where they are moved to:
// green stays, red and blue are resampled (2.158.0: Lanczos3; with the screen geometry on, in
// the geometry's own resample instead), so the fringes close up on screen.
static const char kCaVS[] = R"(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint id : SV_VertexID)
{
	VSOut o;
	const float2 t = float2((float)((id << 1) & 2), (float)(id & 2));
	o.pos = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	return o;
}
)";

static const char kCaPS[] = R"(
Texture2D tex : register(t0);
cbuffer CB : register(b0) { float4 Z[15]; float4 prm; };   // Z: red x, y, blue x, y (pixels at 4K) per zone, row by row; prm: scale to this screen, dither levels, frame
// 2.158.0: Lanczos3 (6 x 6, sharper than 2.157's Catmull-Rom) with anti-ringing
float Lz(float x)
{
	x = abs(x);
	if (x < 1e-5) return 1.0;
	if (x >= 3.0) return 0.0;
	const float px = 3.14159265 * x;
	return 3.0 * sin(px) * sin(px / 3.0) / (px * px);
}
float Ch(float2 p, int c, int2 wh)
{
	const float2 q = p - 0.5;
	const float2 b = floor(q);
	const float2 f = q - b;
	float wx[6], wy[6];
	float sx = 0.0, sy = 0.0;
	[unroll] for (int k = 0; k < 6; k++) { wx[k] = Lz(f.x - (float)(k - 2)); wy[k] = Lz(f.y - (float)(k - 2)); sx += wx[k]; sy += wy[k]; }
	float s = 0.0, lo = 1e9, hi = -1e9;
	[unroll] for (int j = 0; j < 6; j++) {
		float r = 0.0;
		[unroll] for (int i = 0; i < 6; i++) {
			const int2 cc = clamp(int2(b) + int2(i - 2, j - 2), int2(0, 0), wh - 1);
			const float t = tex.Load(int3(cc, 0))[c];
			r += t * wx[i];
			if (i >= 2 && i <= 3 && j >= 2 && j <= 3) { lo = min(lo, t); hi = max(hi, t); }
		}
		s += r * wy[j];
	}
	s /= max(sx * sy, 1e-6);
	return lerp(s, clamp(s, lo, hi), 0.8);   // anti-ringing: no halos past the nearest pixels
}
float Hash(float2 q)
{
	return frac(sin(dot(q, float2(12.9898, 78.233))) * 43758.5453);
}
float4 main(float4 pos : SV_Position) : SV_Target
{
	uint w, h;
	tex.GetDimensions(w, h);
	const int2 wh = int2((int)w, (int)h);
	float2 zc = float2(pos.x / (float)w * 5.0 - 0.5, pos.y / (float)h * 3.0 - 0.5);
	zc = clamp(zc, float2(0.0, 0.0), float2(4.0, 2.0));
	const int2 z0 = min(int2(floor(zc)), int2(3, 1));
	const float2 fz = zc - (float2)z0;
	const float4 a = Z[z0.y * 5 + z0.x], b = Z[z0.y * 5 + z0.x + 1], c = Z[(z0.y + 1) * 5 + z0.x], d = Z[(z0.y + 1) * 5 + z0.x + 1];
	const float4 o = lerp(lerp(a, b, fz.x), lerp(c, d, fz.x), fz.y) * prm.x;
	const float4 px = tex.Load(int3(int2(pos.xy), 0));
	float3 col = saturate(float3(Ch(pos.xy + o.xy, 0, wh), px.g, Ch(pos.xy + o.zw, 2, wh)));
	if (prm.y > 0.0) {
		const float n = Hash(pos.xy + prm.z * 7.13) + Hash(pos.xy * 1.37 + prm.z * 3.71) - 1.0;
		col = saturate(col + n / prm.y);
	}
	return float4(col, 1.0);
}
)";

void CDX11VideoProcessor::DrawCA(ID3D11Texture2D* pBackBuffer)
{
	if (!pBackBuffer || !m_pDevice || !m_pDeviceContext || m_view.caOn != 1) return;
	if (m_bCaInGeo) return;   // 2.158.0: done in the geometry's resample
	bool any = false;
	for (int i = 0; i < 60; i++) if (m_view.ca[i] != 0) { any = true; break; }
	if (!any) return;
	if (!m_bCaTried) {
		m_bCaTried = true;
		ID3DBlob* b = nullptr;
		if (SUCCEEDED(CompileShader(std::string(kCaVS, sizeof(kCaVS) - 1), nullptr, "vs_4_0", &b)) && b)
			m_pDevice->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pVSCa);
		if (b) { b->Release(); b = nullptr; }
		if (SUCCEEDED(CompileShader(std::string(kCaPS, sizeof(kCaPS) - 1), nullptr, "ps_4_0", &b)) && b)
			m_pDevice->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &m_pPSCa);
		if (b) { b->Release(); b = nullptr; }
		D3D11_BUFFER_DESC bd = { 256, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		m_pDevice->CreateBuffer(&bd, nullptr, &m_pCBCa);
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
		m_pDevice->CreateRasterizerState(&rd, &m_pRSCa);
		m_pFilter->LogLine("renderer: colour fringe correction %s", (m_pVSCa && m_pPSCa && m_pCBCa) ? "ready" : "failed to set up");
	}
	if (!m_pVSCa || !m_pPSCa || !m_pCBCa || !m_pRSCa) return;

	D3D11_TEXTURE2D_DESC d;
	pBackBuffer->GetDesc(&d);
	if (m_pCaCopy) {
		D3D11_TEXTURE2D_DESC c;
		m_pCaCopy->GetDesc(&c);
		if (c.Width != d.Width || c.Height != d.Height || c.Format != d.Format) { m_pCaSRV.Release(); m_pCaCopy.Release(); }
	}
	if (!m_pCaCopy) {
		D3D11_TEXTURE2D_DESC c = d;
		c.MipLevels = 1; c.ArraySize = 1; c.SampleDesc.Count = 1; c.SampleDesc.Quality = 0;
		c.Usage = D3D11_USAGE_DEFAULT; c.BindFlags = D3D11_BIND_SHADER_RESOURCE; c.CPUAccessFlags = 0; c.MiscFlags = 0;
		if (FAILED(m_pDevice->CreateTexture2D(&c, nullptr, &m_pCaCopy))) return;
		if (FAILED(m_pDevice->CreateShaderResourceView(m_pCaCopy, nullptr, &m_pCaSRV))) { m_pCaCopy.Release(); return; }
	}
	m_pDeviceContext->CopyResource(m_pCaCopy, pBackBuffer);

	ID3D11RenderTargetView* rtv = nullptr;
	if (FAILED(m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &rtv)) || !rtv) return;
	ID3D11DeviceContext* ctx = m_pDeviceContext;

	// keep the pipeline as it was
	ID3D11InputLayout* oIL = nullptr; ctx->IAGetInputLayout(&oIL);
	D3D11_PRIMITIVE_TOPOLOGY oTop; ctx->IAGetPrimitiveTopology(&oTop);
	ID3D11VertexShader* oVS = nullptr; ctx->VSGetShader(&oVS, nullptr, nullptr);
	ID3D11PixelShader* oPS = nullptr; ctx->PSGetShader(&oPS, nullptr, nullptr);
	ID3D11Buffer* oPSCB = nullptr; ctx->PSGetConstantBuffers(0, 1, &oPSCB);
	ID3D11ShaderResourceView* oSRV = nullptr; ctx->PSGetShaderResources(0, 1, &oSRV);
	ID3D11RasterizerState* oRS = nullptr; ctx->RSGetState(&oRS);
	UINT nVP = 1; D3D11_VIEWPORT oVP = {}; ctx->RSGetViewports(&nVP, &oVP);
	ID3D11BlendState* oBS = nullptr; FLOAT oBF[4] = {}; UINT oSM = 0; ctx->OMGetBlendState(&oBS, oBF, &oSM);

	struct { float z[60]; float prm[4]; } cbd = {};
	for (int i = 0; i < 60; i++) cbd.z[i] = (float)m_view.ca[i] / 100.0f;
	cbd.prm[0] = (float)d.Width / 3840.0f;   // the values are pixels at 4K
	cbd.prm[1] = (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) ? 1023.0f : (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM) ? 255.0f : 0.0f;
	cbd.prm[2] = (float)(m_caFrame++ & 255);
	ctx->UpdateSubresource(m_pCBCa, 0, nullptr, &cbd, 0, 0);
	const D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)d.Width, (FLOAT)d.Height, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_pRSCa);
	ctx->OMSetRenderTargets(1, &rtv, nullptr);
	ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(m_pVSCa, nullptr, 0);
	ctx->PSSetShader(m_pPSCa, nullptr, 0);
	ID3D11Buffer* cb = m_pCBCa;
	ctx->PSSetConstantBuffers(0, 1, &cb);
	ID3D11ShaderResourceView* srv = m_pCaSRV;
	ctx->PSSetShaderResources(0, 1, &srv);
	ctx->Draw(3, 0);

	ID3D11ShaderResourceView* nullSRV = nullptr;
	ctx->PSSetShaderResources(0, 1, &nullSRV);
	ctx->OMSetRenderTargets(0, nullptr, nullptr);
	ctx->IASetInputLayout(oIL); ctx->IASetPrimitiveTopology(oTop);
	ctx->VSSetShader(oVS, nullptr, 0); ctx->PSSetShader(oPS, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 1, &oPSCB); ctx->PSSetShaderResources(0, 1, &oSRV);
	ctx->RSSetState(oRS); if (nVP) ctx->RSSetViewports(1, &oVP);
	ctx->OMSetBlendState(oBS, oBF, oSM);
	if (oIL) oIL->Release(); if (oVS) oVS->Release(); if (oPS) oPS->Release(); if (oPSCB) oPSCB->Release();
	if (oSRV) oSRV->Release(); if (oRS) oRS->Release(); if (oBS) oBS->Release();
	rtv->Release();
}

HRESULT CDX11VideoProcessor::InitDepth()
{
	ReleaseDepth();
	if (!m_pDevice) return E_POINTER;
	auto ps = [&](const char* src, size_t len, ID3D11PixelShader** pp) {
		ID3DBlob* pBlob = nullptr;
		HRESULT h = CompileShader(std::string(src, len), nullptr, "ps_4_0", &pBlob);
		if (SUCCEEDED(h) && pBlob) h = m_pDevice->CreatePixelShader(pBlob->GetBufferPointer(), pBlob->GetBufferSize(), nullptr, pp);
		if (pBlob) pBlob->Release();
		return h;
	};
	auto cb = [&](UINT bytes, ID3D11Buffer** pp) {
		D3D11_BUFFER_DESC bd = { bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		return m_pDevice->CreateBuffer(&bd, nullptr, pp);
	};
	HRESULT hr = ps(kDepthLumaHLSL, sizeof(kDepthLumaHLSL) - 1, &m_pPSDepthLuma);
	if (SUCCEEDED(hr)) hr = ps(kDepthBlurHLSL, sizeof(kDepthBlurHLSL) - 1, &m_pPSDepthBlur);
	if (SUCCEEDED(hr)) hr = ps(kDepthEnergyHLSL, sizeof(kDepthEnergyHLSL) - 1, &m_pPSDepthEnergy);
	if (SUCCEEDED(hr)) hr = ps(kDepthMainHLSL, sizeof(kDepthMainHLSL) - 1, &m_pPSDepthMain);
	if (SUCCEEDED(hr)) hr = cb(16, &m_pCBDepthLuma);
	if (SUCCEEDED(hr)) hr = cb(16, &m_pCBDepthBlur);
	if (SUCCEEDED(hr)) hr = cb(16, &m_pCBDepthEnergy);
	if (SUCCEEDED(hr)) hr = cb(80, &m_pCBDepthMain);
	if (FAILED(hr)) { ReleaseDepth(); return hr; }
	if (FAILED(ps(kBitrateHLSL, sizeof(kBitrateHLSL) - 1, &m_pPSBitrate)) || FAILED(cb(48, &m_pCBBitrate))) {
		m_pPSBitrate.Release(); m_pCBBitrate.Release();   // 2.107.0: Depth still works without it
	}
	m_bDepthReady = true;
	return S_OK;
}

void CDX11VideoProcessor::ReleaseDepth()
{
	m_bDepthReady = false;
	m_pPSDepthLuma.Release(); m_pPSDepthBlur.Release(); m_pPSDepthEnergy.Release(); m_pPSDepthMain.Release();
	m_pCBDepthLuma.Release(); m_pCBDepthBlur.Release(); m_pCBDepthEnergy.Release(); m_pCBDepthMain.Release();
	m_pPSBitrate.Release(); m_pCBBitrate.Release(); m_bOut.Release();   // 2.107.0
	for (Tex2D_t* t : { &m_dL0, &m_dT0, &m_dG1, &m_dL1, &m_dT1, &m_dG2, &m_dL2, &m_dT2, &m_dG3, &m_dE, &m_dTE, &m_dEB, &m_dOut }) t->Release();
}

bool CDX11VideoProcessor::DepthActive() const
{
	if (!m_bDepthReady || m_ClipGuard.DepthView() == 1) return false;
	return m_ClipGuard.DepthDetail() > 0 || m_ClipGuard.DepthEdges() > 0 || m_ClipGuard.DepthWide() > 0;
}

// 2.107.0: Detail and Grain for low-bitrate films (Bitrate.h)
HRESULT CDX11VideoProcessor::DrawBitrate(Tex2D_t* pInput, ID3D11Texture2D* pRenderTarget, const CRect& rect)
{
	if (!pInput || !pRenderTarget || !m_pPSBitrate) return E_POINTER;
	const bool src2020 = (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) || m_Dovi.bValid;
	const float det = std::clamp(m_view.detail, 0, 100) / 100.0f, grn = std::clamp(m_view.grain, 0, 100) / 100.0f;
	const float cb[12] = {
		det * 4.0f, grn * 0.02f, (float)(m_bitrateSeed++ % 997), 0.0012f,   // 2.108.0: twice the strength, a third of the cut-off
		(float)rect.left, (float)rect.top, (float)(rect.right - 1), (float)(rect.bottom - 1),
		src2020 ? 0.2627f : 0.2126f, src2020 ? 0.6780f : 0.7152f, src2020 ? 0.0593f : 0.0722f, 0.0f };
	m_pDeviceContext->UpdateSubresource(m_pCBBitrate, 0, nullptr, cb, 0, 0);
	return TextureCopyRect(*pInput, pRenderTarget, rect, rect, m_pPSBitrate, m_pCBBitrate, 0, false);
}

HRESULT CDX11VideoProcessor::DrawDepth(Tex2D_t* pInput, ID3D11Texture2D* pRenderTarget, const CRect& rect, bool bypass)
{
	if (!pInput || !pRenderTarget) return E_POINTER;
	const UINT W = (UINT)std::max(1, rect.Width()), H = (UINT)std::max(1, rect.Height());
	if (bypass || !DepthActive() || W < 64 || H < 64) {
		return TextureCopyRect(*pInput, pRenderTarget, rect, rect, m_pPS_Simple, nullptr, 0, false);
	}
	const UINT w1 = std::max(1u, W / 2), h1 = std::max(1u, H / 2);
	const UINT w2 = std::max(1u, W / 4), h2 = std::max(1u, H / 4);
	const UINT w3 = std::max(1u, W / 8), h3 = std::max(1u, H / 8);
	const DXGI_FORMAT f1 = DXGI_FORMAT_R16_FLOAT, f2 = DXGI_FORMAT_R16G16_FLOAT;
	const Tex2DType tt = Tex2D_DefaultShaderRTarget;
	HRESULT hr = S_OK;
	struct Mk { Tex2D_t* t; DXGI_FORMAT f; UINT w, h; };
	const Mk mk[] = { { &m_dL0, f1, w1, h1 }, { &m_dT0, f1, w1, h1 }, { &m_dG1, f1, w1, h1 },
		{ &m_dL1, f1, w2, h2 }, { &m_dT1, f1, w2, h2 }, { &m_dG2, f1, w2, h2 },
		{ &m_dL2, f1, w3, h3 }, { &m_dT2, f1, w3, h3 }, { &m_dG3, f1, w3, h3 },
		{ &m_dE, f2, w2, h2 }, { &m_dTE, f2, w2, h2 }, { &m_dEB, f2, w2, h2 } };
	for (const Mk& m : mk) {
		hr = m.t->CheckCreate(m_pDevice, m.f, m.w, m.h, tt);
		if (FAILED(hr)) return TextureCopyRect(*pInput, pRenderTarget, rect, rect, m_pPS_Simple, nullptr, 0, false);
	}
	auto full = [](const Tex2D_t& t) { return CRect(0, 0, (int)t.desc.Width, (int)t.desc.Height); };
	ID3D11SamplerState* lin = m_pSamplerLinear.p;

	// a 1080p film on a 4K screen gets the same strength as a 4K one: the blurs are spaced in source pixels
	float s = 1.0f;
	if (m_srcRectWidth > 0) s = std::clamp(std::round((float)W / (float)m_srcRectWidth), 1.0f, 2.0f);

	const bool src2020 = (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) || m_Dovi.bValid;
	const float lw[4] = { src2020 ? 0.2627f : 0.2126f, src2020 ? 0.6780f : 0.7152f, src2020 ? 0.0593f : 0.0722f, 0.0f };
	m_pDeviceContext->UpdateSubresource(m_pCBDepthLuma, 0, nullptr, lw, 0, 0);
	TextureCopyRect(*pInput, m_dL0.pTexture, rect, full(m_dL0), m_pPSDepthLuma, m_pCBDepthLuma, 0, false, lin);

	auto blur = [&](const Tex2D_t& src, Tex2D_t& dst, float sx, float sy) {
		const float st[4] = { sx, sy, 0.0f, 0.0f };
		m_pDeviceContext->UpdateSubresource(m_pCBDepthBlur, 0, nullptr, st, 0, 0);
		TextureCopyRect(src, dst.pTexture, full(src), full(dst), m_pPSDepthBlur, m_pCBDepthBlur, 0, false, lin);
	};
	// three blurs, each on a smaller copy; the widest twice as wide as tall
	blur(m_dL0, m_dT0, s / w1, 0.0f);         blur(m_dT0, m_dG1, 0.0f, s / h1);
	TextureCopyRect(m_dG1, m_dL1.pTexture, full(m_dG1), full(m_dL1), m_pPS_Simple, nullptr, 0, false, lin);
	blur(m_dL1, m_dT1, s / w2, 0.0f);         blur(m_dT1, m_dG2, 0.0f, s / h2);
	TextureCopyRect(m_dG2, m_dL2.pTexture, full(m_dG2), full(m_dL2), m_pPS_Simple, nullptr, 0, false, lin);
	blur(m_dL2, m_dT2, 2.0f * s / w3, 0.0f);  blur(m_dT2, m_dG3, 0.0f, s / h3);

	// the masks: fine energy and structure, a quarter the size, then smoothed
	{
		ID3D11ShaderResourceView* srv[2] = { m_dG1.pShaderResource, m_dG2.pShaderResource };
		m_pDeviceContext->PSSetShaderResources(1, 2, srv);
		m_pDeviceContext->PSSetSamplers(1, 1, &lin);
		const float hf[4] = { 1.0f / w1, 1.0f / h1, 0.0f, 0.0f };
		m_pDeviceContext->UpdateSubresource(m_pCBDepthEnergy, 0, nullptr, hf, 0, 0);
		TextureCopyRect(m_dL0, m_dE.pTexture, full(m_dL0), full(m_dE), m_pPSDepthEnergy, m_pCBDepthEnergy, 0, false, lin);
		ID3D11ShaderResourceView* nul[2] = {};
		m_pDeviceContext->PSSetShaderResources(1, 2, nul);
	}
	blur(m_dE, m_dTE, 1.0f / w2, 0.0f);       blur(m_dTE, m_dEB, 0.0f, 1.0f / h2);

	// the picture
	const float inW = (float)pInput->desc.Width, inH = (float)pInput->desc.Height;
	const int dv = m_ClipGuard.DepthView();
	// 2.93.1: about 2.5x the 2.93.0 strengths (100 is strong; 30-40 is the usual range)
	const float cbm[20] = {
		m_ClipGuard.DepthDetail() / 100.0f * 3.0f, m_ClipGuard.DepthEdges() / 100.0f * 2.5f, m_ClipGuard.DepthWide() / 100.0f * 2.2f, dv == 2 ? 1.0f : 0.0f,
		(float)rect.left / inW, (float)rect.top / inH, (float)rect.Width() / inW, (float)rect.Height() / inH,
		1.0f / inW, 1.0f / inH, 0.004f, m_depthPeak,
		lw[0], lw[1], lw[2], 0.0f,
		s / w1, s / h1, 0.0f, 0.0f };
	m_pDeviceContext->UpdateSubresource(m_pCBDepthMain, 0, nullptr, cbm, 0, 0);
	ID3D11ShaderResourceView* srv[5] = { m_dG1.pShaderResource, m_dG2.pShaderResource, m_dG3.pShaderResource, m_dEB.pShaderResource, m_dL0.pShaderResource };
	m_pDeviceContext->PSSetShaderResources(1, 5, srv);
	m_pDeviceContext->PSSetSamplers(1, 1, &lin);
	hr = TextureCopyRect(*pInput, pRenderTarget, rect, rect, m_pPSDepthMain, m_pCBDepthMain, 0, false);
	ID3D11ShaderResourceView* nul[5] = {};
	m_pDeviceContext->PSSetShaderResources(1, 5, nul);
	return hr;
}

HRESULT CDX11VideoProcessor::DrawMLMicroContrast(Tex2D_t* pInput, ID3D11Texture2D* pRenderTarget, const CRect& rect)
{
	if (!pInput || !pRenderTarget) {
		return E_POINTER;
	}
	if (!m_pPSMLShadow || !m_pMLParams) {
		return S_OK;      // grade resources not built: nothing to draw, not an error
	}
	const bool bCopy = m_bMLDebugCopy || m_bHDRPassthroughRaw || m_bMLTransition;   // 2.137.0: + the transition frame
	// Skin LUT (t1) for person-gated skin damping, semseg mask (t2) for the
	// person .g term. Re-bound here because the deferred position runs after the
	// taste and custom post-scale passes, which do not preserve these slots.
	if (m_SkinLUTSRV && m_pSamplerSkin) {
		m_pDeviceContext->PSSetShaderResources(1, 1, &m_SkinLUTSRV.p);
		m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerSkin.p);
	}
	if (m_SkyMaskSRV && m_pSamplerSky) {
		m_pDeviceContext->PSSetShaderResources(2, 1, &m_SkyMaskSRV.p);
		m_pDeviceContext->PSSetSamplers(2, 1, &m_pSamplerSky.p);
	}

	ID3D11PixelShader* psMC = bCopy ? m_pPS_Simple.p : m_pPSMLShadow.p;
	const HRESULT hr = TextureCopyRect(*pInput, pRenderTarget, rect, rect, psMC,
	                                   bCopy ? nullptr : m_pMLParams, 0, false);

	if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 60 == 0) {
		fwprintf(m_pMLDebugFile,
			L"MC_DRAW shader=%s lut=%s maskT2=%s mcStr=%.3f mcProtect=%.3f pStr=%.3f skyS=%.3f pos=%s hr=%x\n",
			(m_bMLDebugCopy ? L"copy" : L"shadow"),
			(m_SkinLUTSRV ? L"skin" : L"NULL"),
			(m_SkyMaskSRV ? L"mask" : L"NULL"),
			(double)m_lastMLParams.MCStrength,
			(double)m_lastMLParams.MCSkinProtect,
			(double)m_lastMLParams.MLSkinPersonStrength,
			(double)m_lastMLParams.MLSkyStrength,
			m_bMLPostWarpMC ? L"post-warp" : L"in-grade",
			(unsigned)hr);
		fflush(m_pMLDebugFile);
	}
	{
		ID3D11ShaderResourceView* nullSRVs[2] = {};
		m_pDeviceContext->PSSetShaderResources(1, 2, nullSRVs);
	}
	return hr;
}

HRESULT CDX11VideoProcessor::Process(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second)
{
	HRESULT hr = S_OK;
	m_bDitherUsed = false;
	m_mlqUsed = 0;   // 2.250.14: set by the ML grade's wait below when a frame is held there
	int rotation = m_iRotation;

	CRect rSrc = srcRect;
	Tex2D_t* pInputTexture = nullptr;

	const UINT numSteps = GetPostScaleSteps();

	if (m_D3D11VP.IsReady()) {
		if (!(m_iSwapEffect == SWAPEFFECT_Discard && (m_VendorId == PCIV_AMDATI || m_VendorId == PCIV_INTEL))) {
			const bool bNeedShaderTransform =
				(m_TexConvertOutput.desc.Width != dstRect.Width() || m_TexConvertOutput.desc.Height != dstRect.Height() || m_bFlip
				|| dstRect.right > m_windowRect.right || dstRect.bottom > m_windowRect.bottom)
				|| (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping || m_bMLActive)); // At least on Nvidia we can sometimes get the "D3D11: Removing Device" error here when HDR Passthrough.
			if (!bNeedShaderTransform && !numSteps) {
				m_bVPScalingUseShaders = false;
				hr = D3D11VPPass(pRenderTarget, rSrc, dstRect, second);

				return hr;
			}
		}

		CRect rect(0, 0, m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height);
		hr = D3D11VPPass(m_TexConvertOutput.pTexture, rSrc, rect, second);
		pInputTexture = &m_TexConvertOutput;
		rSrc = rect;
		rotation = 0;
	}
	else if (m_PSConvColorData.bEnable) {
		ConvertColorPass(m_TexConvertOutput.pTexture);
		pInputTexture = &m_TexConvertOutput;
		const int cw = (int)m_TexConvertOutput.desc.Width, ch = (int)m_TexConvertOutput.desc.Height;
		if (srcRect != m_srcRect && m_srcRect.Width() > 0 && m_srcRect.Height() > 0) {
			// 2.105.2: a crop of the source (the lens's letterbox cut) carried into the
			// converted copy, which holds all of m_srcRect (before, it was always shown whole)
			rSrc.SetRect(MulDiv(srcRect.left - m_srcRect.left, cw, m_srcRect.Width()), MulDiv(srcRect.top - m_srcRect.top, ch, m_srcRect.Height()),
				MulDiv(srcRect.right - m_srcRect.left, cw, m_srcRect.Width()), MulDiv(srcRect.bottom - m_srcRect.top, ch, m_srcRect.Height()));
		} else {
			rSrc.SetRect(0, 0, cw, ch);
		}
	}
	else {
		pInputTexture = &m_TexSrcVideo;
	}

	if (numSteps) {
		m_MLDebugStepCount = numSteps;

		UINT step = 0;
		Tex2D_t* pTex = m_TexsPostScale.GetFirstTex();
		ID3D11Texture2D* pRT = pTex->pTexture;

		auto StepSetting = [&]() {
			step++;
			pInputTexture = pTex;
			if (step < numSteps) {
				pTex = m_TexsPostScale.GetNextTex();
				pRT = pTex->pTexture;
			} else {
				pRT = pRenderTarget;
			}
		};

		CRect rect;
		rect.IntersectRect(dstRect, CRect(0, 0, pTex->desc.Width, pTex->desc.Height));

		if (m_D3D11VP.IsReady()) {
			m_bVPScalingUseShaders = rSrc.Width() != dstRect.Width() || rSrc.Height() != dstRect.Height();
		}

		if (rSrc != dstRect || rotation != 0) {
			hr = ResizeShaderPass(*pInputTexture, pRT, rSrc, dstRect, rotation);
		} else {
			pTex = pInputTexture; // Hmm
			// 2.117.0: no scaling: the banner says so (it kept the last film's path)
			m_scaleSteps.assign(1, L"none (1:1)");
			m_scaleW1 = m_scaleW2 = rSrc.Width(); m_scaleH1 = m_scaleH2 = rSrc.Height();
			m_iRavuBanner = 0; m_iSsimdBanner = 0;
		}

		if (m_pPSCorrection) {
			// Raw HDR/DV passthrough also bypasses the correction step (the
			// 10000/sdrNits scale) so the SDR display gets the UNconverted signal.
			StepSetting();

			// Experimental tone curve on t1/s1. TextureCopyRect only binds t0/s0 and
			// b0, so anything bound here survives into the draw â€” the same trick the
			// final pass uses for its dither and cube LUT. Unbound when inactive: the
			// shader branches on toneLutEnable, so a disabled mapper never samples it.
			const bool bToneLut = !m_bHDRPassthroughRaw && ToneLutActive();
			if (bToneLut) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pToneLutSRV.p);
				m_pDeviceContext->PSSetSamplers(1, 1, &m_pToneLutSampler.p);
			}

			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect,
				m_bHDRPassthroughRaw ? m_pPS_Simple.p : m_pPSCorrection.p,
				m_bHDRPassthroughRaw ? nullptr : m_pCorrectionConstants, 0, false);
			if (!m_bHDRPassthroughRaw) ToneCurveProbe(m_pCorrectionConstants);   // 2.154.2: with the tone LUT still bound
			if (!m_bHDRPassthroughRaw && DiagOn()) DiagTone(*pInputTexture, rect, m_pCorrectionConstants);   // 2.272.0: the tablet app's Diagnostics page

			if (bToneLut) {
				ID3D11ShaderResourceView* none[1] = {};
				m_pDeviceContext->PSSetShaderResources(1, 1, none);
			}

			// DELIVERED instrument, boundary A: the frame the tone curve just wrote.
			// StepSetting advanced pTex to the chain texture this step rendered INTO,
			// so *pTex is the correction's output â€” unless the correction is the last
			// step and drew straight to the swap chain, in which case there is no
			// texture to sample and boundary A reports n/a.
			if (m_bMLDebug && pRT != pRenderTarget) {
				DownsampleDelivered(*pTex, m_MLDeliveredCurveOut.p);
				m_bDeliveredA = true;
				// Stamp the dials THIS frame was drawn with. Read at log time instead
				// and every line pairs a dial value with the previous push's picture.
				m_DeliveredTrim   = m_iExposureTrim;
				m_DeliveredShadow = m_iShadowLift;
				m_DeliveredPunch  = m_iPunch;
			}

			// [CBPROBE] read-back, armed by every [SHADER-CB] push. Nothing rebound
			// b0 between the draw above and this query, so this is the state the
			// correction pixel shader drew with.
			if (++m_uCorrectionDraws % 300 == 1) {
				DLog(L"renderer: [CBPROBE] alive: correction draw #{} (raw-passthrough={})",
					m_uCorrectionDraws, m_bHDRPassthroughRaw ? 1 : 0);
			}
			if (InterlockedCompareExchange(&m_iCbProbeTicks, 0, 0) > 0) {
				InterlockedDecrement(&m_iCbProbeTicks);
				ID3D11Buffer* pBound = nullptr;
				m_pDeviceContext->PSGetConstantBuffers(0, 1, &pBound);
				const bool bSame = pBound == (ID3D11Buffer*)m_pCorrectionConstants;
				float f0 = 0, f18 = 0, f20 = 0, f8 = 0, f21 = 0, f19 = 0, f13 = 0, f9 = 0, f15 = 0;
				D3D11_BUFFER_DESC bd = {};
				if (pBound) {
					pBound->GetDesc(&bd);
				}
				// Failure codes are LOGGED, never silent: a zero read without a
				// failed hr below means the GPU buffer really holds zero.
				HRESULT hrStage = S_OK, hrMap = 0x1337C0DE; // sentinel: map never attempted
				if (pBound && bd.ByteWidth >= sizeof(FLOAT) * 24) {
					if (!m_pCbProbeStaging) {
						const D3D11_BUFFER_DESC sd = {
							.ByteWidth        = sizeof(FLOAT) * 24,
							.Usage            = D3D11_USAGE_STAGING,
							.BindFlags        = 0,
							.CPUAccessFlags   = D3D11_CPU_ACCESS_READ,
							.MiscFlags        = 0,
							.StructureByteStride = 0,
						};
						hrStage = m_pDevice->CreateBuffer(&sd, nullptr, &m_pCbProbeStaging);
						if (FAILED(hrStage)) {
							m_pCbProbeStaging = nullptr;
						}
					}
					if (m_pCbProbeStaging) {
						m_pDeviceContext->CopyResource(m_pCbProbeStaging, pBound);
						D3D11_MAPPED_SUBRESOURCE ms = {};
						hrMap = m_pDeviceContext->Map(m_pCbProbeStaging, 0, D3D11_MAP_READ, 0, &ms);
						if (SUCCEEDED(hrMap)) {
							const float* pf = (const float*)ms.pData;
							f0 = pf[0]; f18 = pf[18]; f20 = pf[20];
							// [8] the curve selection and [21] the GT7 blend, read back
							// from the buffer the draw actually had bound: this is what
							// proves "GT7 ran" rather than "GT7 was asked for".
							f8 = pf[8]; f21 = pf[21];
							// [19] refWhite and [13] the scene peak â€” the two inputs to
							// the GT7 adapted gain. If the picture is "blown" the first
							// suspect is one of these being a value we did not intend:
							// refWhite=0 (silent, fallback to 1.0) or sPk<=10 (silent,
							// fallback to maxCLL) would both change the gain ~10x.
							f19 = pf[19]; f13 = pf[13];
							// [9] the maxCLL the shader actually divides by, and [15] the
							// softKnee pre-compressor gate. The GT7 branch now reads slot
							// 9 directly as its scene peak; on the file path m_lastHdr10
							// may not populate, and the CPU falls back (<=10 -> mMax ->
							// <=10 -> titlePeak clamped to as low as 100) â€” which would
							// make cbuffer[9] ~100 instead of 991 and blow the gain 10x.
							f9 = pf[9]; f15 = pf[15];
							m_pDeviceContext->Unmap(m_pCbProbeStaging, 0);
						}
					}
				}
				DLog(L"renderer: [CBPROBE] correction draw: bound=0x{:x} updated=0x{:x} same={} b0size={} b0usage={} stageHr={:x} mapHr={:x} LuminanceScale read={:.4f} expect={:.4f} hlN read={:.2f} clE read={:.4f} curve read={:.0f} gtB read={:.2f} refW read={:.1f} sPk read={:.1f} mCLL read={:.1f} knee read={:.2f}",
					(uintptr_t)pBound, (uintptr_t)(ID3D11Buffer*)m_pCorrectionConstants, bSame ? 1 : 0, bd.ByteWidth, (int)bd.Usage,
					(UINT)hrStage, (UINT)hrMap, f0, 10000.0f / m_iSDRDisplayNits, f18, f20, f8, f21, f19, f13, f9, f15);
				if (pBound) {
					pBound->Release();
				}
			}
		}

		if (m_pPSHDR10ToneMapping) {
			// Raw HDR/DV passthrough: keep the pipeline (and the ring step count)
			// intact but bind the copy shader so no tone compression happens â€”
			// the SDR display then shows the unprocessed HDR/DV signal.
			StepSetting();

			if (m_pDoViDynamicConstants && !m_bHDRPassthroughRaw) {
				m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pDoViDynamicConstants.p);
			}

			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect,
				m_bHDRPassthroughRaw ? m_pPS_Simple.p : m_pPSHDR10ToneMapping.p,
				m_bHDRPassthroughRaw ? nullptr : m_pHDR10ToneMappingConstants, 0, false);
		}

		if (m_bMLActive && m_pPSMLGamma && m_pMLParams) {
			// 2.250.14: the grade's values were set at the top of Render from a measurement 2 frames old (4 with
			// the RIFE read-back ring), so every frame was graded with an earlier frame's numbers, and at a cut the new shot's first
			// 2 (4) frames got the old shot's lift (Thor: Love and Thunder 0:57:09: 4 frames 37.4 then 28.7). Each frame now waits here
			// until its own measurement is the one the values come from, and is graded with it. Nothing is done at cuts: every frame,
			// always. The tone curve (before this) is not touched. The sound, subtitles and RIFE's motion check get the frames held
			// (m_mlqUsed, in the look-ahead below). Not for double-rate deinterlacing (two pictures a frame).
			{
				// only where the look-ahead below runs and counts it (ClipGuard ready, not an HDR output / raw passthrough), so the hold always includes it
				const bool qBypass = m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || m_bHDRPassthroughRaw;
				const UINT L = (!m_bDoubleFrames && !qBypass && m_ClipGuard.Ready() && m_mlFeatLag >= 1 && m_mlFeatLag <= 4) ? m_mlFeatLag : 0;
				if (L > 0 && pTex && pTex->pTexture) {
					const D3D11_TEXTURE2D_DESC& qd = pTex->desc;
					const REFERENCE_TIME qdur = m_rtAvgTimePerFrame;
					const bool same = m_mlqN > 0 && m_rtStart == m_mlqLastT;   // the same frame drawn again (paused): the same one shown
					const bool follows = m_mlqN > 0 && m_mlqLastT != INVALID_TIME && qdur > 0 && std::abs(m_rtStart - m_mlqLastT - qdur) < qdur / 2;
					if (L + 1 != m_mlqRing || (!same && !follows)) { m_mlqN = 0; m_mlqPos = 0; m_mlqRing = L + 1; }   // start, seek, skip, RIFE on / off
					bool qok = true;
					for (UINT i = 0; i < m_mlqRing; i++) {
						Tex2D_t& t = m_mlq[i];
						if (t.desc.Width != qd.Width || t.desc.Height != qd.Height || t.desc.Format != qd.Format) {
							m_mlqN = 0; m_mlqPos = 0;
							if (FAILED(t.Create(m_pDevice, qd.Format, qd.Width, qd.Height, Tex2D_DefaultShader))) qok = false;
						}
					}
					if (qok && !same) {
						m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
						m_pDeviceContext->CopyResource(m_mlq[m_mlqPos].pTexture, pTex->pTexture);
						const UINT have = std::min(m_mlqN + 1, m_mlqRing);
						// the frame L before this one; until that many are kept, the first one kept (held, as the look-ahead does at a start)
						m_mlqOut = (m_mlqPos + m_mlqRing - (have - 1)) % m_mlqRing;
						m_mlqPos = (m_mlqPos + 1) % m_mlqRing;
						m_mlqN = have;
						m_mlqLastT = m_rtStart;
					}
					if (qok && m_mlqN > 0 && m_mlq[m_mlqOut].pTexture) {
						pTex = &m_mlq[m_mlqOut];   // the grade below reads this frame (StepSetting makes it the input)
						m_mlqUsed = L;
					}
				}
				else if (m_mlqRing) {
					for (auto& t : m_mlq) t.Release();
					m_mlqRing = m_mlqN = m_mlqPos = m_mlqOut = 0;
					m_mlqLastT = INVALID_TIME;
				}
			}
			// Zion ML grade â€” hook order matches libplacebo: shadow -> highlight -> gamma
			// MLDebugPassthrough: bind the proven copy shader to all three steps
			// to bisect "bad ML shader math" vs "broken step plumbing".
			// Raw HDR/DV passthrough also copies every ML step (ring stays intact).
			const bool bCopy = m_bMLDebugCopy || m_bHDRPassthroughRaw || m_bMLTransition;   // 2.137.0: + the transition frame
			ID3D11PixelShader* psHighlight = bCopy ? m_pPS_Simple.p : m_pPSMLHighlight.p;
			ID3D11PixelShader* psGamma     = bCopy ? m_pPS_Simple.p : m_pPSMLGamma.p;
			// psShadow (the MC shader) is bound inside DrawMLMicroContrast, which is
			// used by BOTH positions so a relocated MC can never bind a different
			// shader than the in-grade one.

			// Remap face box UVs from convertTex [0,1] to post-scale shader UV space.
			// The shader's input.Tex spans [rect.left/inputW .. rect.right/inputW],
			// not [0..1], when the video is pillarboxed/letterboxed in a larger surface.
			const float inputW = (float)pInputTexture->desc.Width;
			const float inputH = (float)pInputTexture->desc.Height;
			const float uvOffX = (float)rect.left / inputW;
			const float uvOffY = (float)rect.top / inputH;
			const float uvScX  = (float)rect.Width() / inputW;
			const float uvScY  = (float)rect.Height() / inputH;
			// Always refresh the per-frame cbuffer: face boxes (if any) remap into
			// window UV AND the sky mask's UV remap follows the same rect.
			m_lastMLParams.MLSkyUVOffX = uvOffX;
			m_lastMLParams.MLSkyUVOffY = uvOffY;
			m_lastMLParams.MLSkyUVScX = uvScX;
			m_lastMLParams.MLSkyUVScY = uvScY;
			if (m_lastMLParams.NumFaces > 0 && (uvOffX > 0.001f || uvOffY > 0.001f || uvScX < 0.999f || uvScY < 0.999f)) {
				for (int i = 0; i < m_lastMLParams.NumFaces && i < 4; i++) {
					float& bx = m_lastMLParams.FaceBox[i * 4 + 0];
					float& by = m_lastMLParams.FaceBox[i * 4 + 1];
					float& bw = m_lastMLParams.FaceBox[i * 4 + 2];
					float& bh = m_lastMLParams.FaceBox[i * 4 + 3];
					bx = uvOffX + bx * uvScX;
					by = uvOffY + by * uvScY;
					bw = bw * uvScX;
					bh = bh * uvScY;
				}
			}
			{
				auto up = m_lastMLParams;
				if (DepthActive()) up.MCStrength = 0.0f;   // 2.93.0: Depth replaces micro contrast
				m_pDeviceContext->UpdateSubresource(m_pMLParams, 0, nullptr, &up, 0, 0);
			}

			HRESULT hrs[4] = {};
			if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 60 == 0) {
				fwprintf(m_pMLDebugFile, L"MLPASS rect=(%d,%d,%d,%d) inputTex=%ux%u convertTex=%ux%u uvOff=(%.4f,%.4f) uvSc=(%.4f,%.4f)",
					rect.left, rect.top, rect.right, rect.bottom,
					pInputTexture->desc.Width, pInputTexture->desc.Height,
					m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height,
					(double)uvOffX, (double)uvOffY, (double)uvScX, (double)uvScY);
				// The exact UVs the per-frame cbuffer refresh just pushed for the
				// sky mask â€” the shader computes cuv=(input.Tex-uvOff)/uvSc.
				fwprintf(m_pMLDebugFile, L" SKYUV=(%.4f,%.4f,%.4f,%.4f) sfrac=%.4f pfrac=%.4f luma=%.3f pDbg=%.0f pStr=%.3f\n",
					(double)m_lastMLParams.MLSkyUVOffX, (double)m_lastMLParams.MLSkyUVOffY,
					(double)m_lastMLParams.MLSkyUVScX, (double)m_lastMLParams.MLSkyUVScY,
					(double)m_SkyFrac, (double)m_PersonFrac, (double)m_SkyLuma,
					(double)m_lastMLParams.MLSkinPersonDebugVis, (double)m_lastMLParams.MLSkinPersonStrength);
				if (m_lastMLParams.NumFaces > 0) {
					for (int i = 0; i < m_lastMLParams.NumFaces && i < 4; i++)
						fwprintf(m_pMLDebugFile, L"  FACE_REMAP[%d] x=%.4f y=%.4f w=%.4f h=%.4f\n",
							i, (double)m_lastMLParams.FaceBox[i*4], (double)m_lastMLParams.FaceBox[i*4+1],
							(double)m_lastMLParams.FaceBox[i*4+2], (double)m_lastMLParams.FaceBox[i*4+3]);
				}
				fflush(m_pMLDebugFile);
			}
			if (m_bMLDebug && m_pMLDebugFile) {
				fwprintf(m_pMLDebugFile, L"MLPASS enter step=%u\n", (unsigned)(step + 1));
			}

			// Order: highlight (passthrough) â†’ gamma tone curve â†’ micro-contrast
			// â€” the MC pass runs on the post-tone-curve I_norm (what you see).
			StepSetting();
			hrs[0] = TextureCopyRect(*pInputTexture, pRT, rect, rect, psHighlight, m_bMLDebugCopy ? nullptr : m_pMLParams, 0, false);
			StepSetting();
			// Sky/person mask (640x360 R8G8: R=sky, G=person) + sampler bound on t2/s2 for
			// the gamma + MC passes; chroma re-binds t2 for the person channel below.
			if (m_SkyMaskSRV && m_pSamplerSky) {
				m_pDeviceContext->PSSetShaderResources(2, 1, &m_SkyMaskSRV.p);
				m_pDeviceContext->PSSetSamplers(2, 1, &m_pSamplerSky.p);
			}
			// Seg preview = the PRESENTED content rect (the same geometry cuv samples in
			// the shaders). Keying the mask to the presentation â€” not the full source
			// convert â€” keeps it aligned under player crop/zoom/pillarbox on any display
			// aspect (e.g. ultrawide 2.39:1 with a 2.39 picture auto-cropped to fill).
			// Staged in the next ExtractMLFeatures (1-frame latency, pre-existing).
			{
				const bool wantPers = m_bPersonEnabled || m_bPersonDebugVis;
				const bool wantSky  = m_bSkyEnabled || m_bSkyDebugVis;
				if ((wantPers || wantSky) && m_SegDownsample && m_pPSFaceDown && m_pFaceDownParams &&
					rect.right > rect.left && rect.bottom > rect.top) {
					const CRect segRect(0, 0, 640, 360);
					TextureCopyRect(*pInputTexture, m_SegDownsample, rect, segRect, m_pPSFaceDown, m_pFaceDownParams, 0, false);
				}
			}
			// Skin tone-preservation: pre-grade source (t3) for srcLumAt + the
			// Poisson-relaxed personÃ—skin gate (t4). Unbound right after the gamma
			// draw; t2 stays for MC person .g.
			if (m_TexConvertOutput.pShaderResource && m_pSamplerSky) {
				m_pDeviceContext->PSSetShaderResources(3, 1, &m_TexConvertOutput.pShaderResource.p);
				m_pDeviceContext->PSSetSamplers(3, 1, &m_pSamplerSky.p);
			}
			if (m_SkinGateSRV && m_pSamplerGate) {
				m_pDeviceContext->PSSetShaderResources(4, 1, &m_SkinGateSRV.p);
				m_pDeviceContext->PSSetSamplers(4, 1, &m_pSamplerGate.p);
			}
			// Trained P(skin) LUT on t1/s1 for the gamma pass's skin-gated top-up â€”
			// the SAME LUT the chroma pass uses, sampled with the same derivation so
			// both passes agree on what counts as skin. t1 is free in this pass:
			// t0=tex, t2=sky/person mask, t3=source, t4=gate.
			if (m_SkinLUTSRV && m_pSamplerSkin) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_SkinLUTSRV.p);
				m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerSkin.p);
			}
			hrs[1] = TextureCopyRect(*pInputTexture, pRT, rect, rect, psGamma, m_bMLDebugCopy ? nullptr : m_pMLParams, 0, false);
			{
				ID3D11ShaderResourceView* nul = nullptr;   // unbind t1 (skin LUT), t3 (source), t4 (gate); t2 stays for MC
				m_pDeviceContext->PSSetShaderResources(1, 1, &nul);
				m_pDeviceContext->PSSetShaderResources(3, 1, &nul);
				m_pDeviceContext->PSSetShaderResources(4, 1, &nul);
			}
			if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 60 == 0) {
				fwprintf(m_pMLDebugFile,
					L"GAMMA_DRAW shader=%s t2=%s pDbg=%.0f pStr=%.3f skyS=%.3f skyG=%.3f sfrac=%.3f pfrac=%.3f\n",
					(m_bMLDebugCopy ? L"copy" : L"gamma"),
					(m_SkyMaskSRV ? L"mask" : L"NULL"),
					(double)m_lastMLParams.MLSkinPersonDebugVis,
					(double)m_lastMLParams.MLSkinPersonStrength,
					(double)m_lastMLParams.MLSkyStrength,
					(double)m_lastMLParams.MLSkyGuard,
					(double)m_SkyFrac, (double)m_PersonFrac);
				fflush(m_pMLDebugFile);
			}
			// MC pass: skin LUT (t1) for person-gated skin damping; the R8G8 semseg
			// mask stays on t2 from the gamma step (person .g damping only â€” the
			// SKY channel was removed from MC in skyMC-decouple-v3).
			//
			// With NLS active the engine sets MLPostWarpMC and this draw moves to
			// after the custom post-scale chain â€” the ring step is consumed there
			// instead of here, so the count (and the ring sizing) is unchanged.
			// The advance must move WITH the draw: an unmatched StepSetting leaves
			// the last pass writing into a ring texture instead of the target.
			if (!m_bMLPostWarpMC) {
				StepSetting();
				hrs[2] = DrawMLMicroContrast(pInputTexture, pRT, rect);
			}

			// log luma stats of the gamma-step INPUT (pre-grade content) every 8th frame
			if (m_bMLDebug && m_bMLDebugCopy == false && m_MLDebugFrame % 8 == 0) {
				LogMLFrameStats(*pInputTexture, L"IN");
			}

			// 4. chroma vector tuning (skin-guarded) â€” LUT on t1, semseg mask on t2 (person .g)
			hrs[3] = S_OK;
			if (m_pPSMLChroma && m_SkinLUTSRV) {
				StepSetting();
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_SkinLUTSRV.p);
				m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerSkin.p);
				if (m_SkyMaskSRV && m_pSamplerSky) {
					m_pDeviceContext->PSSetShaderResources(2, 1, &m_SkyMaskSRV.p);
					m_pDeviceContext->PSSetSamplers(2, 1, &m_pSamplerSky.p);
				}
				hrs[3] = TextureCopyRect(*pInputTexture, pRT, rect, rect,
					bCopy ? m_pPS_Simple.p : m_pPSMLChroma.p,
					m_bMLDebugCopy ? nullptr : m_pMLParams, 0, false);
				if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 30 == 15) {
					fwprintf(m_pMLDebugFile,
						L"CHROMA_DRAW shader=%s lut=%s maskT2=%s gate=%.2f chN=%.3f chF=%.3f knee=%.3f skinP=%.3f pStr=%.3f pres=%.3f pfrac=%.3f\n",
						(m_bMLDebugCopy ? L"copy" : L"chroma"),
						(m_SkinLUTSRV ? L"skin" : L"NULL"),
						(m_SkyMaskSRV ? L"mask" : L"NULL"),
						(double)m_lastMLParams.MLChromaGate,
						(double)m_lastMLParams.MLChromaNeutral,
						(double)m_lastMLParams.MLChromaFire,
						(double)m_lastMLParams.MLChromaKnee,
						(double)m_lastMLParams.MLChromaSkinProtect,
						(double)m_lastMLParams.MLSkinPersonStrength,
						(double)m_lastMLParams.MLSkinPreserve,
						(double)m_PersonFrac);
					fflush(m_pMLDebugFile);
				}
				ID3D11ShaderResourceView* nullSRVs[2] = {};
				m_pDeviceContext->PSSetShaderResources(1, 2, nullSRVs);
			}

			if (m_bMLDebug && m_pMLDebugFile) {
				fwprintf(m_pMLDebugFile, L"MLPASS draws %s %s %s %s (hr=%x,%x,%x,%x)\n",
					m_bMLDebugCopy ? L"copy" : L"highlight",
					m_bMLDebugCopy ? L"copy" : L"gamma",
					m_bMLDebugCopy ? L"copy" : L"microcont",
					(m_pPSMLChroma ? (m_bMLDebugCopy ? L"copy" : L"chroma") : L"none"),
					(unsigned)hrs[0], (unsigned)hrs[1], (unsigned)hrs[2], (unsigned)hrs[3]);
				fflush(m_pMLDebugFile);
			}
		}

		// TASTE -- the user's dials, drawn after every automatic stage (the grade
		// block above has just closed) and before the bar repaint, so bars keep the
		// last word on letterbox black.
		//
		// Placed here rather than in the converter because the dials used to run
		// BEFORE the grade: the model's gamma, shadow slope and highlight rolloff
		// were applied on top of what the user asked for, so a dial could be undone
		// silently and nothing explained it. User intent goes last, or it isn't
		// intent.
		if (m_pPSTaste && m_pTasteParams) {
			StepSetting();
			// Which curves the SHAPE dials run on. They were locked to the Unplugged
			// (Reference) curve â€” inherited from when the operators lived in the
			// converter â€” and that lock is what made "exposure / shadow detail / punch do
			// nothing" a reported symptom on GT7 Adapt: the dials were real, the values
			// reached the cbuffer, and this stage simply refused to draw. A control the
			// user can see and move has to behave the same on every curve that delivers
			// SDR; a curve-conditional dial is precisely the convoluted thing that stops
			// people trusting the rail.
			const bool bRefCurve = (m_iHdrLocalToneMappingType == TONE_CURVE_REFERENCE);
			const bool bToneMappedSdr =
				bRefCurve
				|| m_iHdrLocalToneMappingType == TONE_CURVE_GT7
				|| m_iHdrLocalToneMappingType == TONE_CURVE_GT7_ADAPT;
			// Exposure trim is deliberately NOT in this test: trim is a LIGHT change
			// and is applied before the curve, where the shoulder absorbs it. Only the
			// SHAPE dials run here, so a trim-only setting must not cost a full-screen
			// draw.
			const bool bAnyDial  = (m_iShadowLift || m_iPunch);
			// The operators are defined on the pipeline's gamma-2.2 display-referred
			// code. On a PQ (HDR) swapchain the frame here is PQ-coded and the same
			// maths means something else entirely, so pass through rather than apply
			// a wrong curve quietly; raw HDR/DV passthrough is bypassed too, since
			// nothing has been tone-mapped at that point.
			const bool bPqOut = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
			const bool bApply = bAnyDial && bToneMappedSdr && !bPqOut && !m_bHDRPassthroughRaw;

			struct { float lift, punch, reserved0, active, dbg, p0, p1, p2; } tp = {};
			tp.lift     = (float)m_iShadowLift / 5.0f;
			tp.punch    = (float)m_iPunch / 5.0f;
			tp.reserved0 = 0.0f;   // was expTrimGain; trim is pre-curve now. Field kept
			                       // so this struct and the HLSL cbuffer stay one-to-one.
			tp.active   = bApply ? 1.0f : 0.0f;
			// gt7Dbg 1 and 2 render the taste operators themselves (delta map / shadow
			// window mask). They only mean that here when the reference curve is up --
			// under GT7 the same values are its own debug views, and GT7 draws earlier,
			// so claiming them unconditionally would overwrite a view someone asked for.
			// Deliberately still Reference-only now that the SHAPE dials run under GT7:
			// the operators and the views share one field, and view 1/2 under GT7 means
			// GT7's own chroma-fade/knee readout, which the converter draws. Letting the
			// taste pass claim it here would silently replace a view someone asked for
			// with a picture they did not.
			tp.dbg    = (bApply && bRefCurve && m_fHdrGt7Dbg > 0.5f && m_fHdrGt7Dbg < 2.5f) ? m_fHdrGt7Dbg : 0.0f;

			D3D11_MAPPED_SUBRESOURCE mr = {};
			if (SUCCEEDED(m_pDeviceContext->Map(m_pTasteParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr))) {
				memcpy(mr.pData, &tp, sizeof(tp));
				m_pDeviceContext->Unmap(m_pTasteParams, 0);
				hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSTaste.p, m_pTasteParams, 0, false);
				if (m_bMLDebug && m_pMLDebugFile && m_MLDebugFrame % 60 == 0) {
					fwprintf(m_pMLDebugFile,
						// gate= reports the curve test ACTUALLY used, not the reference
						// flag â€” otherwise a dial failing under GT7 looks like a dial
						// failing for a different reason.
						L"TASTE_DRAW step=%u hr=%x apply=%d lift=%.2f punch=%.2f dbg=%.0f trim=%d(pre-curve) "
						L"gate=%d anyDial=%d pqOut=%d raw=%d\n",
						(unsigned)step, (unsigned)hr, (int)bApply, (double)tp.lift, (double)tp.punch,
						(double)tp.dbg, m_iExposureTrim, (int)bToneMappedSdr, (int)bAnyDial, (int)bPqOut,
						(int)m_bHDRPassthroughRaw);
					fflush(m_pMLDebugFile);
				}
			} else {
				// A failed Map leaves the previous frame's values in the buffer, which
				// would apply a stale look with no indication. Say so, loudly, in the
				// same log the dials are being diagnosed from.
				DLog(L"TASTE: Map() failed -- dials NOT applied this frame");
			}
		}
		// Skin-retention metric on real video (frame log; every ~30 frames):
			// source preview vs graded output over person/skin pixels.
			if (m_bMLDebug && m_pMLDebugFile && !m_bMLDebugCopy && (m_MLDebugFrame % 30 == 15)) {
				LogSkinMetric(pRT, rect);
			}

			if (m_bMLActive && m_pPSMLBars && m_bMLBarsEnabled && !m_bMLDebugCopy && !m_bMLTransition && !m_bHDRPassthroughRaw) {
			StepSetting();
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSMLBars, m_pMLParams, 0, false);
			if (m_bMLDebug && m_pMLDebugFile) {
				D3D11_TEXTURE2D_DESC rtDesc = {};
				pRT->GetDesc(&rtDesc);
				fwprintf(m_pMLDebugFile,
					L"BARS_DRAW step=%u hr=%x fTop=%.4f fBot=%.4f "
					L"rect=[%d,%d,%d,%d] inTex=%ux%u rtTex=%ux%u "
					L"videoRect=[%d,%d,%d,%d] winRect=[%d,%d,%d,%d] "
					L"uBarV0=%.4f uBarSpan=%.4f uBarFeather=%.1f uBarHL=%.0f "
					L"cropTop=%d cropBot=%d barAge=%u\n",
					(unsigned)step, (unsigned)hr,
					(double)m_lastMLParams.uBarTop, (double)m_lastMLParams.uBarBottom,
					rect.left, rect.top, rect.right, rect.bottom,
					pInputTexture->desc.Width, pInputTexture->desc.Height,
					rtDesc.Width, rtDesc.Height,
					m_videoRect.left, m_videoRect.top, m_videoRect.right, m_videoRect.bottom,
					m_windowRect.left, m_windowRect.top, m_windowRect.right, m_windowRect.bottom,
					(double)m_lastMLParams.uBarV0, (double)m_lastMLParams.uBarSpan,
					(double)m_lastMLParams.uBarFeather, (double)m_lastMLParams.uBarHighlight,
					(int)m_MLCropTop, (int)m_MLCropBot, m_MLCropAge);
				fflush(m_pMLDebugFile);
			}
		}

		if (m_pPostScaleShaders.size()) {
			static __int64 counter = 0;
			static long start = GetTickCount();

			long stop = GetTickCount();
			long diff = stop - start;
			if (diff >= 10 * 60 * 1000) {
				start = stop;    // reset after 10 min (ps float has its limits in both range and accuracy)
			}

			PS_EXTSHADER_CONSTANTS ConstData = {
				{1.0f / pTex->desc.Width, 1.0f / pTex->desc.Height },
				{(float)pTex->desc.Width, (float)pTex->desc.Height},
				counter++,
				(float)diff / 1000,
				0, 0
			};
			m_pDeviceContext->UpdateSubresource(m_pPostScaleConstants, 0, nullptr, &ConstData, 0, 0);

			for (UINT idx = 0; idx < m_pPostScaleShaders.size(); idx++) {
				StepSetting();
				hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPostScaleShaders[idx].shader, m_pPostScaleConstants, 0, false);
			}
		}

		// Micro contrast, post-warp position. Drawn AFTER the custom post-scale
		// chain (NLS crop+warp, deband, sharpen) so its kernel operates on the
		// geometry the viewer actually sees: no 4x-wide halos at the stretched
		// edges, and no black band under the kernel. This is the SAME single draw
		// the grade block skipped above â€” the ring step count is unchanged.
		if (m_bMLPostWarpMC && m_bMLActive && m_pPSMLShadow && m_pMLParams) {
			StepSetting();
			const HRESULT hrMc = DrawMLMicroContrast(pInputTexture, pRT, rect);
			if (FAILED(hrMc)) {
				DLog(L"ML post-warp MC failed: {}", HR2Str(hrMc));
			}
		}

		if (m_lutStep) {   // 2.244.6
			StepSetting();
			const float cb[4] = { 2.2f / m_sigGamma, m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 0.0f : m_InternalTexFmt == DXGI_FORMAT_R10G10B10A2_UNORM ? 1.0f / 1023.0f : 1.0f / 255.0f, m_carry ? 1.0f : 0.0f, 0.0f };
			m_pDeviceContext->UpdateSubresource(m_pCBLutGamma, 0, nullptr, cb, 0, 0);
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSLutGamma, m_pCBLutGamma, 0, false);
		}
		// ClipGuard: measure the finished SDR picture, then apply the highlight
		// roll-off (and the test views). After every Unplugged stage and the custom
		// shaders; before interlaced output and the final calibration LUT / dither.
		if (m_ClipGuard.Ready()) {
			StepSetting();
			const bool bPqOut = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
			const bool bBypass = bPqOut || m_bHDRPassthroughRaw;
			{	// 2.170.0: DBLE off at cuts, decided early (needs the hold longer than ClipGuard's own 12 frames)
				LaAutoDecide(bBypass, pInputTexture->desc);   // public 2.0.3: automatic look-ahead, before the hold is read
				const int hold = m_ClipGuard.HoldFrames();
				// 2.177.0: iris in dark scenes uses the same early measure
				m_irOn = !bBypass && m_view.magic == 0x56574543 && m_view.irisDark >= 1 && m_ClipGuard.IrisOk();
				// 2.178.0: and the banner's DBLE level is read from it, so it runs whenever the hold is long enough (Titan model, films)
				DpViewState(bBypass);   // 2.244.0
				if (m_dlTried && m_view.dpLift < 1) DlRelease();   // 2.244.2: Whole picture: its video memory back
				if (m_aiTried && m_view.dpLift != 2) AiRelease();   // 2.244.21
	if (m_shpTried && !m_carry) ShpRelease();
				m_dbMeasure = !bBypass && (m_ClipGuard.DbleCutActive() || m_irOn || m_dpOn || (m_ClipGuard.DbleDarkActive() && m_ClipGuard.DbleDarkAvg()) || (m_view.magic == 0x56574543 && m_ClipGuard.IrisOk())) && hold > 12 && (!m_dbTried || m_dbOk);
				m_dbEarly = m_dbMeasure && m_ClipGuard.DbleCutActive();
				if (m_dbMeasure) DbleCollect();
				// the frame whose measurement BeginFrame reads now: sent to ClipGuard two frames ago, hold - 12 frames old then
				m_ClipGuard.SetDbleExt(m_dbEarly, m_dbEarly && DbleFlag(m_cgSeq - 1 - (long long)(hold - 12)) == 2);
				m_ClipGuard.SetDpHold(m_dpOn, m_view.magic == 0x56574543 && m_view.dpProj == 1);   // 2.244.0: the whole time
				m_ClipGuard.SetAvgIn(m_dbMeasure ? DpAvg(m_cgSeq - 1 - (long long)(hold - 12)) : -1.0f);   // 2.242.0: its average level
			}
			m_ClipGuard.BeginFrame(bBypass, (m_bMLFeaturesReady && m_MLMeanNitsRaw > 0.0f) ? m_MLMeanNitsRaw : -1.0f);
			{
				// Banner "Skipped": nothing counts until 10 s have been played
				// since the start or the last seek.
				const unsigned raw = m_pFilter->m_DrawStats.m_dropped + m_RenderStats.dropped2;
				if (raw < m_SkipBase) { m_SkipBase = raw; m_SkipGraceT = 0; }   // counters were reset: a new start
				// The frame count started again: a new file. Its picture may have
				// another shape, so the remembered one is dropped.
				const unsigned frames = (unsigned)m_pFilter->m_FrameStats.GetFrames();
				if (frames < m_LastFrames) { m_ClipGuard.AreaReset(); m_laAutoW = 0; }   // public 2.0.3: and the automatic look-ahead is decided again for the new film
				m_LastFrames = frames;
				if (m_SkipGraceT < 100000000) {
					m_SkipGraceT += (m_rtAvgTimePerFrame > 0) ? m_rtAvgTimePerFrame : 416667;
					m_SkipBase = raw;
				}
			}

			const float inW = (float)pInputTexture->desc.Width;
			const float inH = (float)pInputTexture->desc.Height;
			const float offX = (float)rect.left / inW;
			const float offY = (float)rect.top / inH;
			const float scX = (float)rect.Width() / inW;
			const float scY = (float)rect.Height() / inH;

			m_ClipGuard.GpuBegin();
			// 2.166.0: laser off on black holds the picture 24 frames; ClipGuard still measures the frame
			// its own look-ahead expects (the one la frames before the shown one), taken from the ring
			auto cgMeasure = [&](const Tex2D_t* src) {
				if (bBypass || rect.Width() <= 0 || rect.Height() <= 0 || !src) return;
				m_ClipGuard.FillMeasureCB(scX / m_ClipGuard.CellsX(), scY / m_ClipGuard.CellsY(), offX, offY, scX, scY);
				const HRESULT hrM = TextureCopyRect(*src, m_ClipGuard.MeasureTex(), rect,
					CRect(0, 0, m_ClipGuard.CellsX(), m_ClipGuard.CellsY()), m_ClipGuard.PSMeasure(), m_ClipGuard.CBMeasure(), 0, false);
				if (SUCCEEDED(hrM)) {
					m_ClipGuard.EndMeasure();
				}
			};
			// 2.167.0: Ultra High Performance (24) holds 24 frames; ClipGuard's method stays at 12 inside it.
			// Laser off on black no longer forces 24: it uses the hold that is set.
			const UINT laHold = (UINT)m_ClipGuard.HoldFrames();
			const UINT laCg = std::min(laHold, 12u);
			const UINT laT = laHold;   // all the frames the picture is held back
			const UINT laPre = laT - laCg;                              // of them, before ClipGuard's own look-ahead
			m_laserT = (int)laT;
			m_holdMs = (!bBypass && laT + m_mlqUsed > 0 && m_rtAvgTimePerFrame > 0) ? (int)llround((double)(laT + m_mlqUsed) * (double)m_rtAvgTimePerFrame / 10000.0) : 0;   // 2.167.0: for the sound (films and the Video Processor)   // 2.250.14: + the frames waiting for their ML measurement
			const REFERENCE_TIME mlqT = (REFERENCE_TIME)m_mlqUsed * m_rtAvgTimePerFrame;   // 2.250.14: the newest frame here is this much older than m_rtStart
			bool cgMeasured = false;
			if (laPre == 0) { cgMeasure(pInputTexture); cgMeasured = true; }

			// Look-ahead: keep the last frames and show the one from N frames ago.
			// The measurement just read is from 2 frames ago, so at N = 2 the fix
			// lands on the frame it was measured on; beyond 2 it can also start
			// fading a new spot in before the light appears.
			const Tex2D_t* pShow = pInputTexture;
			// 2.244.7: the gamma a tone-mapped picture's signal has now (LutGammaUpdate), and the shown frame's; 0 = not tone mapped (SDR)
			const float gamNow = m_pPSCorrection && m_bCorrToSdr && !m_bHDRPassthroughRaw ? (m_lutStep ? m_sigGamma : 2.2f) : 0.0f;
			float gamShown = gamNow;
			const UINT la = laT;   // 2.166.0 (was ClipGuard's look-ahead alone)
			m_rtClipGuardShownDelay = 0;
			if (!bBypass && la > 0) {
				const UINT ring = la + 1;
				if (ring != m_ClipGuardDelayRing) {
					for (auto& t : m_ClipGuardDelay) t.Release();
					m_ClipGuardDelayRing = ring;
					m_ClipGuardDelayN = 0;
					m_ClipGuardDelayPos = 0;
				}
				const D3D11_TEXTURE2D_DESC& d = pInputTexture->desc;
				bool ok = true;
				for (UINT i = 0; i < ring; i++) {
					Tex2D_t& t = m_ClipGuardDelay[i];
					if (t.desc.Width != d.Width || t.desc.Height != d.Height || t.desc.Format != d.Format) {
						m_ClipGuardDelayN = 0;
						if (FAILED(t.Create(m_pDevice, d.Format, d.Width, d.Height, Tex2D_DefaultShader))) ok = false;
					}
				}
				if (!ok) LaAutoStep("a held frame could not be made (video memory)");   // public 2.0.3: the automatic pick was too big
				// 2.261.0:
				// - the same frame drawn again (a paused film redrawn after a menu key, once a second with a menu up, a still taken): it was kept a second
				//   time, so the paused picture moved on a frame with every redraw. Now nothing is kept, counted or measured again and the frame shown
				//   last time is shown (as the wait for the ML measurement above does with m_mlqLastT). The sample's number, not its time: Flush zeroes the time.
				// - a seek (Flush): the frames kept from the old place were shown first, so the old scene ran on for the look-ahead's length. Now the
				//   kept frames are dropped with the first new frame, and the picture holds on it while they are collected, as at a film's start (2.244.7).
				const bool holdSame = m_ClipGuardDelayN > 0 && m_cgSampleNo == m_cgHoldSample && second == m_cgHoldSecond;
				if (m_cgHoldFlush && !holdSame) {
					m_ClipGuardDelayN = 0;
					m_ClipGuardDelayPos = 0;
					m_cgHoldFlush = false;
				}
				if (ok && pInputTexture->pTexture && holdSame) {
					// the newest kept frame is at Pos - 1; ClipGuard measures the one laPre before it, as when it came in
					if (!cgMeasured && m_ClipGuardDelayN - 1 >= laPre) {
						cgMeasure(&m_ClipGuardDelay[(m_ClipGuardDelayPos + 2 * ring - 1 - laPre) % ring]);
						cgMeasured = true;
					}
					if (m_ClipGuardDelayN >= ring) {
						pShow = &m_ClipGuardDelay[m_ClipGuardDelayPos];
						gamShown = m_cgSlotGam[m_ClipGuardDelayPos];
						m_rtClipGuardShownDelay = (REFERENCE_TIME)la * m_rtAvgTimePerFrame;
						m_laserShownSeq = m_cgSlotSeq[m_ClipGuardDelayPos];
					}
					else {
						const UINT first = (m_ClipGuardDelayPos + ring - m_ClipGuardDelayN) % ring;
						pShow = &m_ClipGuardDelay[first];
						gamShown = m_cgSlotGam[first];
						m_rtClipGuardShownDelay = (REFERENCE_TIME)(m_ClipGuardDelayN - 1) * m_rtAvgTimePerFrame;
						m_laserShownSeq = -1;
					}
				}
				else if (ok && pInputTexture->pTexture) {
					m_cgHoldSample = m_cgSampleNo;
					m_cgHoldSecond = second;
					// the picture's last pass may still have it bound as its render target. A compute shader can't read it then
					// (Direct3D binds nothing: it measures 0, black). ClipGuard's own measure unbinds it, but runs only once the hold has all but
					// its last 12 frames: until then (36 frames with 48 held) black, DBLE+'s level, cuts, faces and movement were all measured as black,
					// so at a film's start and after a seek the light went off and the laser went down without a black frame.
					m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
					m_pDeviceContext->CopyResource(m_ClipGuardDelay[m_ClipGuardDelayPos].pTexture, pInputTexture->pTexture);
					const long long seqNew = ++m_cgSeq;   // 2.165.3
					m_cgSlotSeq[m_ClipGuardDelayPos] = seqNew;
					m_cgSlotGam[m_ClipGuardDelayPos] = gamNow;
					// 2.166.0: ClipGuard measures the frame laPre frames older than the newest, once it is there
					if (!cgMeasured && m_ClipGuardDelayN >= laPre) {
						cgMeasure(&m_ClipGuardDelay[(m_ClipGuardDelayPos + ring - laPre) % ring]);
						cgMeasured = true;
					}
					// 2.159.0: RIFE when moving: the new frame's motion, measured as it comes in
					if (!second && m_view.magic == 0x56574543 && m_view.rife >= 1 && m_view.rifeMove >= 1) RifeMotionMeasure(pInputTexture, m_rtStart - mlqT);   // 2.168.5: + Video Processor   // 2.250.14: its own time
					// 2.164.0: laser off on black: the new frame's brightest patch, measured as it comes in
					if (!second && m_view.magic == 0x56574543 && (CapOld() ? m_view.laserVp == 1 : m_view.laserMode >= 1)) LaserMeasure(pInputTexture, seqNew);   // 2.168.0: + Video Processor
					if (!second && m_carry) ShpKeep(seqNew);
			if (!second && m_dbMeasure) DbleMeasure(pInputTexture, seqNew, rect);   // 2.170.0: DBLE off at cuts: the new frame's DBLE level
					if (!second && m_dbMeasure && DlWant()) DlHeld(rect);   // 2.244.2: DBLE+'s lift per area
					if (!second && m_dbMeasure && AiWant()) AiMeasure(pInputTexture, seqNew, rect);   // 2.244.21: its faces
					if (m_ClipGuardDelayN >= la) {
						pShow = &m_ClipGuardDelay[(m_ClipGuardDelayPos + 1) % ring];
						gamShown = m_cgSlotGam[(m_ClipGuardDelayPos + 1) % ring];
						m_rtClipGuardShownDelay = (REFERENCE_TIME)la * m_rtAvgTimePerFrame;
						m_laserShownSeq = m_cgSlotSeq[(m_ClipGuardDelayPos + 1) % ring];   // 2.165.3: the shown frame's number
					}
					else if (m_ClipGuardDelayN > 0) {
						const UINT first = (m_ClipGuardDelayPos + ring - m_ClipGuardDelayN) % ring;
						pShow = &m_ClipGuardDelay[first];
						gamShown = m_cgSlotGam[first];
						m_rtClipGuardShownDelay = (REFERENCE_TIME)m_ClipGuardDelayN * m_rtAvgTimePerFrame;   // the subtitles stay with it
						m_laserShownSeq = -1;
					}
					else m_laserShownSeq = -1;
					m_ClipGuardDelayPos = (m_ClipGuardDelayPos + 1) % ring;
					m_ClipGuardDelayN = std::min(m_ClipGuardDelayN + 1, ring);
				}
			} else {
				if (m_ClipGuardDelayRing) {
					for (auto& t : m_ClipGuardDelay) t.Release();
					m_ClipGuardDelayN = 0;
					m_ClipGuardDelayRing = 0;
				}
				m_laserT = 0;
				m_laserShownSeq = -1;
				// 2.168.5: RIFE when moving with no look-ahead (Video Processor): the frame's motion, measured as it
				// comes in; the gate uses it about a frame later, so RIFE switches a frame or two after a pan starts / ends
				m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);   // as above
				if (!bBypass && !second && m_view.magic == 0x56574543 && m_view.rife >= 1 && m_view.rifeMove >= 1) RifeMotionMeasure(pInputTexture, m_rtStart - mlqT);   // 2.250.14: its own time
				// 2.168.0: no look-ahead (Video Processor with it Off): the frame is shown as it comes in; laser
				// off on black still counts and measures it (its result is back about a frame later)
				if (!bBypass && m_view.magic == 0x56574543 && (CapOld() ? m_view.laserVp == 1 : m_view.laserMode >= 1)) {
					if (!second) LaserMeasure(pInputTexture, ++m_cgSeq);
					m_laserShownSeq = m_cgSeq;
				}
			}
			m_rtClipGuardShownDelay += mlqT;   // 2.250.14: the frame on screen is also behind by the frames the ML grade's wait holds (subtitles, RIFE)
			if (!cgMeasured) cgMeasure(pInputTexture);   // 2.166.0: the ring not filled yet, or not in use

			// 2.244.7: the LUT was changed while this frame was held: its signal to the gamma the new one reads (the same light)
			float gamE = 1.0f;
			if (!bBypass && gamShown > 0.0f && gamNow > 0.0f && std::fabs(gamShown - gamNow) > 0.005f && m_pPSLutGamma && m_pCBLutGamma && pShow && pShow->pTexture) {
				const D3D11_TEXTURE2D_DESC& sd = pShow->desc;
				const float cb[4] = { gamShown / gamNow, sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 0.0f : sd.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? 1.0f / 1023.0f : 1.0f / 255.0f, m_carry ? 1.0f : 0.0f, 0.0f };
				m_pDeviceContext->UpdateSubresource(m_pCBLutGamma, 0, nullptr, cb, 0, 0);
				if (SUCCEEDED(m_lgOut.CheckCreate(m_pDevice, sd.Format, sd.Width, sd.Height, Tex2D_DefaultShaderRTarget))
					&& SUCCEEDED(TextureCopyRect(*pShow, m_lgOut.pTexture, rect, rect, m_pPSLutGamma, m_pCBLutGamma, 0, false))) {
					pShow = &m_lgOut;
					gamE = cb[0];
				}
			}
			// 2.93.2: Depth on the frame about to be shown (after the look-ahead), so a change
			// shows on the next redraw, paused too, and the look-ahead frames stay as they are.
			// ClipGuard measured the frame before Depth (Depth never brightens near white).
			// 2.107.0: Detail and Grain (low-bitrate films) first, so Depth works on the restored texture
			if (!bBypass && BitrateActive() && pShow && pShow->pTexture && rect.Width() > 2 && rect.Height() > 2) {
				const D3D11_TEXTURE2D_DESC& sd = pShow->desc;
				if (SUCCEEDED(m_bOut.CheckCreate(m_pDevice, sd.Format, sd.Width, sd.Height, Tex2D_DefaultShaderRTarget))
					&& SUCCEEDED(DrawBitrate(const_cast<Tex2D_t*>(pShow), m_bOut.pTexture, rect))) {
					pShow = &m_bOut;
				}
			}
			if (!bBypass && m_bDepthReady && DepthActive() && pShow && pShow->pTexture) {
				const D3D11_TEXTURE2D_DESC& sd = pShow->desc;
				{	// the shown frame's peak as DBLE+ goes by it (below), while it holds the laser
					const DbRes& pr = m_dbRes[(size_t)(m_laserShownSeq & 63)];
					m_depthPeak = m_dpOn && m_laserShownSeq >= 0 && pr.key == m_laserShownSeq ? std::pow(pr.pk, gamE) : 0.0f;
				}
				if (SUCCEEDED(m_dOut.CheckCreate(m_pDevice, sd.Format, sd.Width, sd.Height, Tex2D_DefaultShaderRTarget))
					&& SUCCEEDED(DrawDepth(const_cast<Tex2D_t*>(pShow), m_dOut.pTexture, rect, false))) {
					pShow = &m_dOut;
				}
			}

			{	// 2.244.0: DBLE+: the shown frame's lift, from the same share the laser gets (C = share ^ (1 / gamma), 2.244.6: m_sigGamma: what the
				// laser can show, in signal) and the frame's true brightest pixel
				const long long k = m_laserShownSeq;
				const DbRes& r = m_dbRes[(size_t)(k & 63)];
				if (k >= 0 && m_dpFill) { DpEaseTo(m_dpDim, LLONG_MIN, 1.0f); DpEaseTo(m_dpDim, k, 1.0f); }   // 2.244.14: the look-ahead is full: down from the full laser
				m_dpFill = k < 0;
				m_dpShownShare = DpShare(k);
				m_dpShownPk = (k >= 0 && r.key == k) ? std::pow(r.pk, gamE) : 1.0f;
				// 2.244.8: the grey laser test: the whole picture's lift, no roll-off
				const bool test = m_dpTestAt != LLONG_MIN && k >= m_dpTestAt;
				if (test) {
					const float now = DpTestPlan(k - m_dpTestAt), was = DpTestPlan(k - m_dpTestAt - 1);
					if (k != m_dpTestLog && std::fabs(now - was) > 0.05f) {
						m_dpTestLog = k;
						char t[200];
						sprintf_s(t, "grey laser test: shown frame %lld (test frame %lld): laser %.0f%% -> %.0f%%, sent as %.1f%%", k, k - m_dpTestAt, was * 100.0f, now * 100.0f, m_dpShownShare * 100.0f);
						LaserLogLine(t);
					}
				}
				// 2.244.23: where the roll-off starts (75% of the ceiling before)
				long long ka = k, kb = k;
				m_dpShownKnee = test || (m_dpShownShare >= 0.999f && !m_carry) ? 0.75f : DpKnee(k, gamE, ka, kb);
				// with what is over full kept, the whole look-ahead's peak and levels of this shot, so the bend stays still
				float pShot = m_dpShownPk;
				if (m_carry && !test && k >= 0) {
					while (kb < k + 47 && m_dbRes[(size_t)((kb + 1) & 63)].key == kb + 1 && DpNewShot(kb + 1) == 0) kb++;
					for (long long q = ka; q <= kb; q++) if (m_dbRes[(size_t)(q & 63)].key == q) pShot = std::max(pShot, std::pow(m_dbRes[(size_t)(q & 63)].pk, gamE));
				}
				const bool bendIn = m_dpShownShare < 0.999f || (m_carry && !test && pShot > 1.002f);
				if (m_dpShownShare < 0.999f && !test) {
					const ULONGLONG now = GetTickCount64();
					if (now - m_dpKneeLogT >= 1000) {
						m_dpKneeLogT = now;
						char t[200];
						sprintf_s(t, "DBLE+: roll-off: shown frame %lld, laser %.1f%%, starts at %.0f%% of what the laser shows (75%% before 2.244.23), averaged over frames %lld to %lld", k, m_dpShownShare * 100.0f, m_dpShownKnee * 100.0f, ka, kb);
						LaserLogLine(t);
					}
				}
				m_ClipGuard.SetDpLift(bendIn, std::pow(m_dpShownShare, 1.0f / m_sigGamma), test ? 0.0f : pShot, m_dpShownKnee);
				m_ClipGuard.m_dpRoll = !test && bendIn && DpRollShot() && DpRollSet(ka, kb, gamE, std::pow(m_dpShownShare, 1.0f / m_sigGamma), pShot);
				// 2.244.2: per area: its map and range; none yet (just switched on, or the look-ahead filling): the whole picture
				float lo = 0.0f, hi = 1.0f;
				const bool area = !test && DlMap(k, lo, hi);
				const bool ai = area && AiMap(pShow, k, rect, lo, hi);   // 2.244.21
				m_ClipGuard.SetDpArea(area, lo, hi, ai, area ? m_dlHiRaw : hi);   // 2.280.0
				m_ClipGuard.m_dpFlat = area ? DpFlat() : 0.0f;   // 2.252.0: Smooth deep scenes
				if (area && bendIn && (m_ClipGuard.InfoVisible() || (m_view.magic == 0x56574543 && m_view.tablet == 1 && (++m_tabN % 6) == 0))) LiftAvg(pShow, rect, ai, lo, hi);   // 2.262.1: the banner's lift dial   // 2.266.0: and the tablet app's (every 6th frame while the banner is not up)
				if (DiagOn()) DiagPic(pShow, rect, bendIn && !bBypass, area, ai, lo, hi);   // 2.273.0: the tablet app's Diagnostics page: the lift picture
				m_ClipGuard.m_shpOn = m_carry && !test && k >= 0 && r.key == k && ShpMap(pShow, rect, k);
				m_ClipGuard.m_shpPeak = pShot;
				if (m_dpShownShare < 0.999f && (area != m_dlShown || ai != m_aiShown)) {
					m_dlShown = area; m_aiShown = ai;
					char t[160];
					sprintf_s(t, "DBLE+: lift %s from shown frame %lld", ai ? "AI per area" : area ? "per area" : "of the whole picture", k);
					LaserLogLine(t);
				}
			}
			m_ClipGuard.FillMainCB(bBypass, offX, offY, scX, scY, inW);
			hr = TextureCopyRect(*pShow, pRT, rect, rect, m_ClipGuard.PSMain(), m_ClipGuard.CBMain(), 0, false);
			m_ClipGuard.UnbindMask();

			// While the overlay shows: measure the picture as sent (after the fix),
			// for the before/after ADL and peak readout.
			if (!bBypass && SUCCEEDED(hr) && m_ClipGuard.OverlayVisible() && rect.Width() > 0 && rect.Height() > 0) {
				D3D11_TEXTURE2D_DESC od = {};
				pRT->GetDesc(&od);
				if (SUCCEEDED(m_ClipGuardOut.CheckCreate(m_pDevice, od.Format, od.Width, od.Height, Tex2D_DefaultShader))) {
					const D3D11_BOX box = { (UINT)rect.left, (UINT)rect.top, 0, (UINT)rect.right, (UINT)rect.bottom, 1 };
					m_pDeviceContext->CopySubresourceRegion(m_ClipGuardOut.pTexture, 0, (UINT)rect.left, (UINT)rect.top, 0, pRT, 0, &box);
					const HRESULT hrO = TextureCopyRect(m_ClipGuardOut, m_ClipGuard.MeasureOutTex(), rect,
						CRect(0, 0, m_ClipGuard.CellsX(), m_ClipGuard.CellsY()), m_ClipGuard.PSMeasure(), m_ClipGuard.CBMeasure(), 0, false);
					if (SUCCEEDED(hrO)) {
						m_ClipGuard.EndMeasureOut();
					}
				}
			}
			m_ClipGuard.GpuEnd();
		}

		// 2.43.2: BT.709 -> BT.2020, after ClipGuard (which measures the original
		// colour) and before interlacing, the calibration LUT and dither.
		if (Gamut2020Step()) {
			StepSetting();
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSGamut2020, nullptr, 0, false);
		}

		if (m_pPSHalfOUtoInterlace) {
			DrawSubtitles(pRT);

			StepSetting();
			FLOAT ConstData[] = {
				(float)pTex->desc.Height, 0,
				(float)dstRect.top / pTex->desc.Height, (float)dstRect.bottom / pTex->desc.Height,
			};
			D3D11_MAPPED_SUBRESOURCE mr;
			hr = m_pDeviceContext->Map(m_pHalfOUtoInterlaceConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
			if (SUCCEEDED(hr)) {
				memcpy(mr.pData, &ConstData, sizeof(ConstData));
				m_pDeviceContext->Unmap(m_pHalfOUtoInterlaceConstantBuffer, 0);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHalfOUtoInterlace, m_pHalfOUtoInterlaceConstantBuffer, 0, false);
		}

		// 2.88.1: the output gamma turns the final pass on and off as it changes
		if (OutGammaActive() != m_bOutGammaWas) {
			m_bOutGammaWas = OutGammaActive();
			UpdatePostScaleTexures();
		}
		if (m_bFinalPass) {
			StepSetting();
			hr = FinalPass(*pTex, pRT, rect, rect);
			m_bDitherUsed = true;
		}
	}
	else {
		hr = ResizeShaderPass(*pInputTexture, pRenderTarget, rSrc, dstRect, rotation);
	}

	// Latch "a convert output exists" for whoever wants the statistics. Gated on the
	// same predicate as the extraction itself â€” gating it on the Zion grade alone
	// was what left the experimental mapper permanently unbuilt.
	if (MLStatsNeeded() && m_TexConvertOutput.pTexture) {
		m_bMLConvertSeen = true;
	}

	// Post-grade/present proof: stats of the exact texture slot the present
	// reads are compared against the grade INPUT (STATS IN) in the log.
	if (m_bMLDebug && m_pMLDebugFile && pInputTexture && m_MLDebugFrame % 8 == 0) {
		LogMLFrameStats(*pInputTexture, L"OUT");
	}

	DLogIf(FAILED(hr), L"CDX11VideoProcessor::Process() : failed with error {}", HR2Str(hr));

	// 2.137.0: the transition frame has been drawn through the copy shaders; the next one uses the grade
	m_bMLTransition = false;

	return hr;
}

void CDX11VideoProcessor::SetVideoRect(const CRect& videoRect)
{
	m_videoRectOrig = videoRect;   // 2.105.0: kept, so the lens can be switched off again
	m_videoRect = videoRect;
	UpdateRenderRect();
	UpdateTexures();
}

HRESULT CDX11VideoProcessor::SetWindowRect(const CRect& windowRect)
{
	DLog(L"[VP-DBG] CDX11VideoProcessor::SetWindowRect({}x{}) - chain={}, exclusive={}",
		windowRect.Width(), windowRect.Height(), (void*)m_pDXGISwapChain1 ? 1 : 0, (int)m_bExclusiveScreen);
	m_windowRect = windowRect;
	UpdateRenderRect();

	HRESULT hr = S_OK;
	const UINT w = m_windowRect.Width();
	const UINT h = m_windowRect.Height();

	if (m_pDXGISwapChain1 && !m_bExclusiveScreen) {
		hr = m_pDXGISwapChain1->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
		DLog(L"[VP-DBG] ResizeBuffers(0, {}, {}) returned {}", w, h, HR2Str(hr));
	}

	UpdateStatsByWindow();

	UpdatePostScaleTexures();

	return hr;
}

HRESULT CDX11VideoProcessor::Reset(bool bDisplayModeChange)
{
	DLog(L"CDX11VideoProcessor::Reset({})", bDisplayModeChange);
	m_rtFirstPresent = -1;   // re-anchor the present-latency gauge on the next frame

	CAutoLock cRendererLock(&m_HDRToggleLock);

	if (bDisplayModeChange) {
		if (m_bDisplayModeChangeAfterHDRToggle) {
			m_bDisplayModeChangeAfterHDRToggle = false;
			return S_OK;
		}
	}

	if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR10orHLG()) {
		MONITORINFOEXW mi = { sizeof(mi) };
		GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
		DisplayConfig_t displayConfig = {};

		if (GetDisplayConfig(mi.szDevice, displayConfig)) {
			const auto bHdrPassthroughSupport = displayConfig.HDRSupported() && displayConfig.HDREnabled();
			if ((bHdrPassthroughSupport && !m_bHdrPassthroughSupport) || (!displayConfig.HDREnabled() && m_bHdrPassthroughSupport)) {
				m_bHDRModeChangeOutside = true;

				if (m_pFilter->m_inputMT.IsValid()) {
					CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
					ReleaseSwapChain();

					if (m_iSwapEffect == SWAPEFFECT_Discard && !displayConfig.HDREnabled()) {
						m_pFilter->Init(true);
					} else {
						Init(m_hWnd, true);
					}
				}
			}
		}
	}

	return S_OK;
}

HRESULT CDX11VideoProcessor::GetCurentImage(long *pDIBImage)
{
	UINT w = m_srcRectWidth;
	UINT h = m_srcRectHeight;
	if (m_srcAnamorphic) {
		w = MulDiv(h, m_srcAspectRatioX, m_srcAspectRatioY);
	}
	if (m_iRotation == 90 || m_iRotation == 270) {
		std::swap(w, h);
	}
	const CRect imageRect(0, 0, w, h);

	const UINT dib_bitdepth = 32;
	const UINT dib_pitch    = CalcDibRowPitch(w, dib_bitdepth);

	BITMAPINFOHEADER* pBIH = (BITMAPINFOHEADER*)pDIBImage;
	ZeroMemory(pBIH, sizeof(BITMAPINFOHEADER));
	pBIH->biSize      = sizeof(BITMAPINFOHEADER);
	pBIH->biWidth     = w;
	pBIH->biHeight    = -(LONG)h; // top-down RGB bitmap
	pBIH->biPlanes    = 1;
	pBIH->biBitCount  = dib_bitdepth;
	pBIH->biSizeImage = dib_pitch * h;

	HRESULT hr = S_OK;
	CComPtr<ID3D11Texture2D> pRGB32Texture2D;
	D3D11_TEXTURE2D_DESC texdesc = CreateTex2DDesc(DXGI_FORMAT_B8G8R8X8_UNORM, w, h, Tex2D_DefaultRTarget);

	hr = m_pDevice->CreateTexture2D(&texdesc, nullptr, &pRGB32Texture2D);
	if (FAILED(hr)) {
		return hr;
	}

	const bool bHdrPassthrough = (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && (SourceIsHDR() || m_bVPUseRTXVideoHDR));
	const bool bSavedHdrPassthrough = m_bHdrPassthrough;
	const bool bSavedHdrLocalToneMapping = m_bHdrLocalToneMapping;

	if (bHdrPassthrough) {
		m_pPSHDR10ToneMapping.Release();
		m_pHDR10ToneMappingConstants.Release();

		if (m_D3D11VP.IsReady()) {
			m_pPSCorrection.Release();

			auto resId = (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 || m_bVPUseRTXVideoHDR) ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
			m_bCorrPqCodes = (resId == IDF_PS_11_CONVERT_PQ_TO_SDR);   // 2.154.2: the tone curve probe feeds PQ codes
			SetShaderLuminanceParams();
		} else {
			m_bHdrPassthrough = false;
			m_bHdrLocalToneMapping = false;
			UpdateConvertColorShader();
		}
	}

	const auto backupVidRect = m_videoRect;
	const auto backupWndRect = m_windowRect;
	m_videoRect  = imageRect;
	m_windowRect = imageRect;
	UpdateTexures();
	UpdatePostScaleTexures();

	auto pSub11CallBack = m_pFilter->m_pSub11CallBack;
	m_pFilter->m_pSub11CallBack = nullptr;

	hr = Process(pRGB32Texture2D, m_srcRect, imageRect, false);

	m_pFilter->m_pSub11CallBack = pSub11CallBack;

	m_videoRect  = backupVidRect;
	m_windowRect = backupWndRect;
	UpdateTexures();
	UpdatePostScaleTexures();

	if (bHdrPassthrough) {
		if (m_D3D11VP.IsReady()) {
			m_pCorrectionConstants.Release();
			m_pPSCorrection.Release();

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, IDF_PS_11_CONVERT_HLG_TO_PQ));
				m_bCorrPqCodes = false;   // 2.154.2: the tone curve probe feeds PQ codes
			}
		} else {
			m_bHdrPassthrough = bSavedHdrPassthrough;
			m_bHdrLocalToneMapping = bSavedHdrLocalToneMapping;
			UpdateConvertColorShader();
		}

		if (m_bHdrPassthroughSupport && m_bHdrLocalToneMapping) {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSHDR10ToneMapping, IDF_PS_11_HDR10_TONEMAP));
			DLogIf(m_pPSHDR10ToneMapping, L"CDX11VideoProcessor::InitMediaType() m_pPSHDR10ToneMapping(type: '{}') created", m_iHdrLocalToneMappingType);
		}
	}

	if (FAILED(hr)) {
		return hr;
	}

	CComPtr<ID3D11Texture2D> pRGB32Texture2D_Shared;
	texdesc = CreateTex2DDesc(DXGI_FORMAT_B8G8R8X8_UNORM, w, h, Tex2D_StagingRead);

	hr = m_pDevice->CreateTexture2D(&texdesc, nullptr, &pRGB32Texture2D_Shared);
	if (FAILED(hr)) {
		return hr;
	}
	m_pDeviceContext->CopyResource(pRGB32Texture2D_Shared, pRGB32Texture2D);

	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (S_OK == m_pDeviceContext->Map(pRGB32Texture2D_Shared, 0, D3D11_MAP_READ, 0, &mr)) {
		CopyPlaneAsIs(h, (BYTE*)(pBIH + 1), dib_pitch, (BYTE*)mr.pData, mr.RowPitch);
		m_pDeviceContext->Unmap(pRGB32Texture2D_Shared, 0);
	} else {
		return E_FAIL;
	}

	return S_OK;
}

HRESULT CDX11VideoProcessor::GetDisplayedImage(BYTE **ppDib, unsigned* pSize)
{
	if (!m_pDXGISwapChain1 || !m_pDevice || !m_pDeviceContext) {
		return E_ABORT;
	}

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() failed with error {}", HR2Str(hr));
		return hr;
	}

	D3D11_TEXTURE2D_DESC desc;
	pBackBuffer->GetDesc(&desc);

	if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() backbuffer format not supported");
		return E_FAIL;
	}

	D3D11_TEXTURE2D_DESC desc2 = CreateTex2DDesc(desc.Format, desc.Width, desc.Height, Tex2D_StagingRead);
	CComPtr<ID3D11Texture2D> pTexture2DShared;
	hr = m_pDevice->CreateTexture2D(&desc2, nullptr, &pTexture2DShared);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_pDeviceContext->CopyResource(pTexture2DShared, pBackBuffer);

	UINT dib_bitdepth;
	CopyFrameDataFn pConvertToDibFunc;
	if (desc2.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
		if (m_bAllowDeepColorBitmaps) {
			dib_bitdepth = 48;
			pConvertToDibFunc = ConvertR10G10B10A2toBGR48;
		} else {
			dib_bitdepth = 32;
			pConvertToDibFunc = ConvertR10G10B10A2toBGR32;
		}
	} else {
		dib_bitdepth = 32;
		pConvertToDibFunc = CopyPlaneAsIs;
	}
	const UINT dib_pitch    = CalcDibRowPitch(desc.Width, dib_bitdepth);
	const UINT dib_size     = dib_pitch * desc.Height;

	*pSize = sizeof(BITMAPINFOHEADER) + dib_size;
	BYTE* p = (BYTE*)LocalAlloc(LMEM_FIXED, *pSize); // only this allocator can be used
	if (!p) {
		return E_OUTOFMEMORY;
	}

	BITMAPINFOHEADER* pBIH = (BITMAPINFOHEADER*)p;
	ZeroMemory(pBIH, sizeof(BITMAPINFOHEADER));
	pBIH->biSize      = sizeof(BITMAPINFOHEADER);
	pBIH->biWidth     = desc.Width;
	pBIH->biHeight    = -(LONG)desc.Height; // top-down RGB bitmap
	pBIH->biBitCount  = dib_bitdepth;
	pBIH->biPlanes    = 1;
	pBIH->biSizeImage = dib_size;

	D3D11_MAPPED_SUBRESOURCE mappedResource = {};
	hr = m_pDeviceContext->Map(pTexture2DShared, 0, D3D11_MAP_READ, 0, &mappedResource);
	if (SUCCEEDED(hr)) {
		pConvertToDibFunc(desc.Height, (BYTE*)(pBIH + 1), dib_pitch, (BYTE*)mappedResource.pData, mappedResource.RowPitch);
		m_pDeviceContext->Unmap(pTexture2DShared, 0);
		*ppDib = p;
	} else {
		LocalFree(p);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::GetVPInfo(std::wstring& str)
{
	str = L"DirectX 11";
	str += std::format(L"\nGraphics adapter: {}", m_strAdapterDescription);
	str.append(L"\nVideoProcessor  : ");
	if (m_D3D11VP.IsReady()) {
		D3D11_VIDEO_PROCESSOR_CAPS caps;
		UINT rateConvIndex;
		D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rateConvCaps;
		m_D3D11VP.GetVPParams(caps, rateConvIndex, rateConvCaps);

		str += std::format(L"D3D11, RateConversion_{}", rateConvIndex);

		str.append(L"\nDeinterlaceTech.:");
		if (rateConvCaps.ProcessorCaps) {
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND)               str.append(L" Blend,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB)                 str.append(L" Bob,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE)            str.append(L" Adaptive,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_MOTION_COMPENSATION) str.append(L" Motion Compensation,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_INVERSE_TELECINE)                str.append(L" Inverse Telecine,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_FRAME_RATE_CONVERSION)           str.append(L" Frame Rate Conversion");
		} else {
			str.append(L" none");
		}
		str_trim_end(str, ',');
		str += std::format(L"\nReference Frames: Past {}, Future {}", rateConvCaps.PastFrames, rateConvCaps.FutureFrames);
	} else {
		str.append(L"Shaders");
	}

	str.append(m_strStatsDispInfo);

	if (m_pPostScaleShaders.size()) {
		str.append(L"\n\nPost scale pixel shaders:");
		for (const auto& pshader : m_pPostScaleShaders) {
			str += std::format(L"\n  {}", pshader.name);
		}
	}

#ifdef _DEBUG
	str.append(L"\n\nDEBUG info:");
	str += std::format(L"\nSource tex size: {}x{}", m_srcWidth, m_srcHeight);
	str += std::format(L"\nSource rect    : {},{},{},{} - {}x{}", m_srcRect.left, m_srcRect.top, m_srcRect.right, m_srcRect.bottom, m_srcRect.Width(), m_srcRect.Height());
	str += std::format(L"\nVideo rect     : {},{},{},{} - {}x{}", m_videoRect.left, m_videoRect.top, m_videoRect.right, m_videoRect.bottom, m_videoRect.Width(), m_videoRect.Height());
	str += std::format(L"\nWindow rect    : {},{},{},{} - {}x{}", m_windowRect.left, m_windowRect.top, m_windowRect.right, m_windowRect.bottom, m_windowRect.Width(), m_windowRect.Height());

	if (m_pDevice) {
		std::vector<std::pair<const DXGI_FORMAT, UINT>> formatsYUV = {
			{ DXGI_FORMAT_NV12,               0 },
			{ DXGI_FORMAT_P010,               0 },
			{ DXGI_FORMAT_P016,               0 },
			{ DXGI_FORMAT_YUY2,               0 },
			{ DXGI_FORMAT_Y210,               0 },
			{ DXGI_FORMAT_Y216,               0 },
			{ DXGI_FORMAT_AYUV,               0 },
			{ DXGI_FORMAT_Y410,               0 },
			{ DXGI_FORMAT_Y416,               0 },
		};
		std::vector<std::pair<const DXGI_FORMAT, UINT>> formatsRGB = {
			{ DXGI_FORMAT_B8G8R8X8_UNORM,     0 },
			{ DXGI_FORMAT_B8G8R8A8_UNORM,     0 },
			{ DXGI_FORMAT_R10G10B10A2_UNORM,  0 },
			{ DXGI_FORMAT_R16G16B16A16_UNORM, 0 },
		};
		for (auto& [format, formatSupport] : formatsYUV) {
			m_pDevice->CheckFormatSupport(format, &formatSupport);
		}
		for (auto& [format, formatSupport] : formatsRGB) {
			m_pDevice->CheckFormatSupport(format, &formatSupport);
		}

		int count = 0;
		str += L"\nD3D11 VP input formats  :";
		for (const auto& [format, formatSupport] : formatsYUV) {
			if (formatSupport & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
				count++;
			}
		}
		if (count) {
			str += L"\n ";
		}
		for (const auto& [format, formatSupport] : formatsRGB) {
			if (formatSupport & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
			}
		}

		count = 0;
		str += L"\nShader Texture2D formats:";
		for (const auto& [format, formatSupport] : formatsYUV) {
			if (formatSupport & (D3D11_FORMAT_SUPPORT_TEXTURE2D|D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
				count++;
			}
		}
		if (count) {
			str += L"\n ";
		}
		for (const auto& [format, formatSupport] : formatsRGB) {
			if (formatSupport & (D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
			}
		}
	}
#endif

	return S_OK;
}

void CDX11VideoProcessor::Configure(const Settings_t& config)
{
	bool changeWindow            = false;
	bool changeDevice            = false;
	bool changeVP                = false;
	bool changeHDR               = false;
	bool changeTextures          = false;
	bool changeConvertShader     = false;
	bool changeBitmapShader      = false;
	bool changeUpscalingShader   = false;
	bool changeDowndcalingShader = false;
	bool changeNumTextures       = false;
	bool changeResizeStats       = false;
	bool changeSuperRes          = false;
	bool changeRTXVideoHDR       = false;
	bool changeLuminanceParams   = false;
	bool changeInputColor        = false;

	// settings that do not require preparation
	m_bShowStats           = config.bShowStats;
	m_bDeintDouble         = config.bDeintDouble;
	m_bInterpolateAt50pct  = config.bInterpolateAt50pct;
	m_bVBlankBeforePresent = config.bVBlankBeforePresent;
	m_bAdjustPresentTime   = config.bAdjustPresentTime;
	m_bDeintBlend          = config.bDeintBlend;

	// checking what needs to be changed

	if (config.iResizeStats != m_iResizeStats) {
		m_iResizeStats = config.iResizeStats;
		changeResizeStats = true;
	}

	if (config.iTexFormat != m_iTexFormat) {
		m_iTexFormat = config.iTexFormat;
		changeTextures = true;
	}

	if (m_srcParams.cformat == CF_NV12) {
		changeVP = config.VPFmts.bNV12 != m_VPFormats.bNV12;
	}
	else if (m_srcParams.cformat == CF_P010 || m_srcParams.cformat == CF_P016) {
		changeVP = config.VPFmts.bP01x != m_VPFormats.bP01x;
	}
	else if (m_srcParams.cformat == CF_YUY2) {
		changeVP = config.VPFmts.bYUY2 != m_VPFormats.bYUY2;
	}
	else {
		changeVP = config.VPFmts.bOther != m_VPFormats.bOther;
	}
	m_VPFormats = config.VPFmts;

	if (config.iVPDeinterlacing != m_iVPDeinterlacing) {
		m_iVPDeinterlacing = config.iVPDeinterlacing;
		if (m_bInterlaced) {
			changeVP = true;
		}
	}

	if (config.bVPScaling != m_bVPScaling) {
		m_bVPScaling = config.bVPScaling;
		changeTextures = true;
		changeVP = true; // temporary solution
	}

	if (config.iChromaScaling != m_iChromaScaling) {
		m_iChromaScaling = config.iChromaScaling; m_iChromaUnplugged = config.iChromaScaling; m_cgFailed = false;   // 2.111.0 (ReadView re-applies an override)
		changeConvertShader = m_PSConvColorData.bEnable && (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422);
	}

	if (config.iHdrOsdBrightness != m_iHdrOsdBrightness) {
		m_iHdrOsdBrightness = config.iHdrOsdBrightness;
		changeBitmapShader = true;
	}

	if (config.iUpscaling != m_iUpscaling) {
		m_iUpscaling = config.iUpscaling;
		changeUpscalingShader = true;
	}
	if (config.iDownscaling != m_iDownscaling) {
		m_iDownscaling = config.iDownscaling;
		changeDowndcalingShader = true;
	}

	if (config.bUseDither != m_bUseDither) {
		m_bUseDither = config.bUseDither;
		changeNumTextures = m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM;
	}

	if (config.iSwapEffect != m_iSwapEffect) {
		m_iSwapEffect = config.iSwapEffect;
		changeWindow = !m_pFilter->m_bExclusiveScreen;
	}

	if (config.bHdrPreferDoVi != m_bHdrPreferDoVi) {
		if (m_Dovi.bValid && !config.bHdrPreferDoVi && SourceIsHDR10orHLG()) {
			m_Dovi = {};
			m_DoviExtensionMetadata = {};
			changeVP = true;
		}
		m_bHdrPreferDoVi = config.bHdrPreferDoVi;
	}

	if (config.bHdrPassthrough != m_bHdrPassthrough) {
		m_bHdrPassthrough = config.bHdrPassthrough;
		changeHDR = true;
	}

	if (config.bHdrLocalToneMapping != m_bHdrLocalToneMapping ||
			config.iHdrLocalToneMappingType != m_iHdrLocalToneMappingType) {
		const bool bEnableChanged = config.bHdrLocalToneMapping != m_bHdrLocalToneMapping;
		const bool bCurveChanged  = config.iHdrLocalToneMappingType != m_iHdrLocalToneMappingType;
		m_bHdrLocalToneMapping = config.bHdrLocalToneMapping;
		m_iHdrLocalToneMappingType = config.iHdrLocalToneMappingType;

		// changeHDR belongs to the ENABLE toggle only â€” and the split matters more
		// than it looks, for two reasons.
		//
		// 1. changeHDR is expensive and dangerous on an HDR source: it reaches
		//    ReleaseSwapChain() + m_pFilter->Init(true) + InitMediaType() (see the
		//    `if (changeHDR)` block ~line 7676). That is the exact teardown the
		//    bHDRPassthroughRaw comment below records as a hard fault â€” and the
		//    diagnosis there was that the FAULT LAY IN THE TEARDOWN, not in the
		//    setting. Dragging a curve row should not rebuild the graph.
		// 2. It also made the live path dead code. That block `return`s, and
		//    changeLuminanceParams is not consumed until ~7735, so the flag set here
		//    was DISCARDED and the new selection only landed as a side effect of
		//    InitMediaType re-creating everything.
		//
		// Nothing about the SELECTION needs a rebuild. Verified against every read of
		// m_iHdrLocalToneMappingType: it is cbuffer[8] on the PQ->SDR path, an argument
		// to SetHDR10ShaderParams() re-read per frame on the HDR-output path (which
		// creates that shader lazily), a stats/OSD string, and the ToneLutActive()
		// predicate. The two sites that CREATE the HDR10 tone-map shader gate on
		// m_bHdrLocalToneMapping, never on the type â€” which is why the enable toggle
		// keeps changeHDR and the type does not.
		if (bEnableChanged) {
			changeHDR = true;
		}
		if (bCurveChanged || bEnableChanged) {
			changeLuminanceParams = true;
		}
	}

	if (config.bHDRPassthroughRaw != m_bHDRPassthroughRaw) {
		m_bHDRPassthroughRaw = config.bHDRPassthroughRaw;
		// NO changeHDR â€” deliberately, and this is the crash fix.
		//
		// The raw toggle only changes WHICH shader the render loop binds: per frame
		// it picks m_pPS_Simple over the correction / HDR10-tone-map shader, and
		// copies the ML steps (see the bind sites in Render()). All of that is read
		// every frame, so the toggle takes effect on the next one.
		//
		// changeHDR did not do that. It took the HDR-output path, and because the
		// source is HDR10 that meant ReleaseSwapChain() + m_pFilter->Init(true) +
		// InitMediaType() â€” tearing the swap chain and media type out from under a
		// live render thread. Observed as a hard fault on toggling the row:
		//   Unplugged.exe, faulting module MpcVideoRenderer64.ax v0.10.8.2637,
		//   exception 0xc0000005 at offset 0x93ccf.
		// Nothing about "show me the raw signal" needs a media-type re-init.
	}

	if (config.iHdrDisplayMaxNits != m_iHdrDisplayMaxNits) {
		m_iHdrDisplayMaxNits = config.iHdrDisplayMaxNits;
		//changeHDR = true;
	}

	if (config.iOutputGamut != m_iOutputGamut) {
		m_iOutputGamut = config.iOutputGamut;
		UpdatePostScaleTexures();   // 2.43.2: the BT.709 -> BT.2020 step comes or goes
		// Read from the correction shader's constant buffer, so it needs the SAME
		// update mechanism as iSDRDisplayNits just below â€” changeLuminanceParams
		// -> SetShaderLuminanceParams(). NOT changeConvertShader: that flag
		// rebuilds the YCbCr->RGB shader and left the gamut value never reaching
		// the GPU, which made the control appear to do nothing.
		if (SourceIsHDR()) {
			changeLuminanceParams = true;
		}
		if (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020 && !SrcIsPq()) {   // BT.2020 SDR and HLG: both steps go by it
			changeLuminanceParams = true;
			changeConvertShader = true;
		}
	}

	if (config.fHdrDisplayMinNits != m_fHdrDisplayMinNits) {
		m_fHdrDisplayMinNits = config.fHdrDisplayMinNits;
		// Shader-constant only: SetHDR10ShaderParams memcmps its cbuffer, so the
		// next call picks the new value up without a media-type or swap-chain
		// rebuild. Same treatment as iHdrDisplayMaxNits above.
		//
		// The experimental curve reads it too, and as its OUTPUT BLACK â€” force a
		// rebuild, or the new black waits for the next scene change to appear.
		if (m_iExperimentalToneMapper != 0) {
			m_bToneLutReady = false;
		}
		// The standard curves read it in the converter's cbuffer, so re-push.
		changeLuminanceParams = true;
	}

	if (config.fHdrTitlePeakNits != m_fHdrTitlePeakNits) {
		m_fHdrTitlePeakNits = config.fHdrTitlePeakNits;
		// Read by the converter's cbuffer (the standard curves' normalisation) AND
		// by the experimental spline's index axis, so both need to see it.
		changeLuminanceParams = true;
		m_bToneLutReady = false;
	}

	if (config.fHdrHableKnee != m_fHdrHableKnee) {
		m_fHdrHableKnee = config.fHdrHableKnee;
		// Shader-constant only: the Hable branch reads it from the converter's
		// cbuffer, so a re-push is enough. No curve rebuild â€” it is a per-pixel
		// blend weight, not a table.
		changeLuminanceParams = true;
	}

	// Soft-plus pre-compressor parameters â€” shader-constant only, cbuffer re-push.
	if (config.fSoftKnee != m_fSoftKnee ||
		config.fSoftKneeRatio != m_fSoftKneeRatio ||
		config.fSoftKneeWidth != m_fSoftKneeWidth) {
		m_fSoftKnee      = config.fSoftKnee;
		m_fSoftKneeRatio = config.fSoftKneeRatio;
		m_fSoftKneeWidth = config.fSoftKneeWidth;
		changeLuminanceParams = true;
	}

	// Hable reference white â€” shader-constant only, cbuffer re-push.
	if (config.fHdrRefWhiteNits != m_fHdrRefWhiteNits) {
		m_fHdrRefWhiteNits = config.fHdrRefWhiteNits;
		changeLuminanceParams = true;
	}

	// Highlight neutral roll â€” shader-constant only, cbuffer re-push. A live drag
	// on the rail therefore re-fills the converter's cbuffer alone (no curve
	// rebuild, no graph op): the picture changes in real time.
	if (config.fHdrHighlightNeutral != m_fHdrHighlightNeutral) {
		m_fHdrHighlightNeutral = std::clamp(config.fHdrHighlightNeutral, 0.0f, 1.0f);
		changeLuminanceParams = true;
	}

	// STAGE 2: the stored exponent now feeds the shader via cbuffer[20]; a change
	// re-pushes it live so the drag takes effect immediately (guarded in HLSL).
	if (config.fHdrChromaExp != m_fHdrChromaExp) {
		m_fHdrChromaExp = std::clamp(config.fHdrChromaExp, -1.0f, 3.5f);
		changeLuminanceParams = true;
	}

	// GT7 operator knobs â€” cbuffer[21..23], live re-push like the two above, so a
	// drag on the rail changes the picture without a curve rebuild or a graph op.
	// The fade window is validated as a PAIR: an inverted or degenerate window would
	// make smoothstep return garbage, and the shader falls back to Polyphony's
	// 0.98/1.16 when it sees one.
	if (config.fHdrGt7Blend != m_fHdrGt7Blend) {
		m_fHdrGt7Blend = std::clamp(config.fHdrGt7Blend, 0.0f, 1.0f);
		changeLuminanceParams = true;
	}
	if (config.fHdrGt7FadeStart != m_fHdrGt7FadeStart) {
		m_fHdrGt7FadeStart = std::clamp(config.fHdrGt7FadeStart, 0.05f, 3.0f);
		changeLuminanceParams = true;
	}
	if (config.fHdrGt7FadeEnd != m_fHdrGt7FadeEnd) {
		m_fHdrGt7FadeEnd = std::clamp(config.fHdrGt7FadeEnd, 0.05f, 4.0f);
		changeLuminanceParams = true;
	}
	// GT7 Adapt's scene-peak weight (selection 10 only). Live re-push, and note the
	// clamp: 0 is a legal value (it makes the curve identical to plain GT7), so this
	// must not be an "if (v > 0)" style enable.
	if (config.fHdrGt7Adapt != m_fHdrGt7Adapt) {
		m_fHdrGt7Adapt = std::clamp(config.fHdrGt7Adapt, 0.0f, 1.0f);
		changeLuminanceParams = true;
	}
	// The shoulder's reach. Bounded away from 1.0, where k = (LS-1)/(alpha-1) divides
	// by zero, and from 0 â€” the shader reads 0 as "unset" and falls back to Polyphony's
	// 0.25, so a clamped-to-zero value would silently mean something else.
	if (config.fHdrGt7Alpha != m_fHdrGt7Alpha) {
		m_fHdrGt7Alpha = std::clamp(config.fHdrGt7Alpha, 0.02f, 0.90f);
		changeLuminanceParams = true;
	}
	// 0 is the "off" value and must survive the clamp, so this is a range clamp and
	// not an enable test.
	if (config.fHdrGt7Desat != m_fHdrGt7Desat) {
		m_fHdrGt7Desat = std::clamp(config.fHdrGt7Desat, 0.0f, 1.0f);
		changeLuminanceParams = true;
	}
	// Capacity target. 0 would mean "collapse everything to grey", so the floor is
	// well above it; 1 is the neutral boundary behaviour.
	if (config.fGamutCap != m_fGamutCap) {
		m_fGamutCap = std::clamp(config.fGamutCap, 0.20f, 1.0f);
		changeLuminanceParams = true;
	}
	if (config.fHdrGt7Dbg != m_fHdrGt7Dbg) {
		m_fHdrGt7Dbg = std::clamp(config.fHdrGt7Dbg, 0.0f, 4.0f);
		changeLuminanceParams = true;
	}
	if (config.iHdrExposureTrim != m_iExposureTrim) {
		m_iExposureTrim = std::clamp(config.iHdrExposureTrim, -5, 5);
		changeLuminanceParams = true;
		m_bTasteProbePending = true;
	}
	if (config.iHdrShadowLift != m_iShadowLift) {
		m_iShadowLift = std::clamp(config.iHdrShadowLift, -5, 5);
		changeLuminanceParams = true;
		m_bTasteProbePending = true;
	}
	if (config.iHdrPunch != m_iPunch) {
		m_iPunch = std::clamp(config.iHdrPunch, -5, 5);
		changeLuminanceParams = true;
		m_bTasteProbePending = true;
	}
	if (config.fCtlWhiteNits != m_fCtlWhiteNits) {
		m_fCtlWhiteNits = std::clamp(config.fCtlWhiteNits, 100.0f, 400.0f);
	}
	if (config.bMLController != m_bMLController) {
		m_bMLController = config.bMLController;
		// Drop the warm start: values solved under one mode are not a good starting
		// point for the other. (SetMLParams runs every frame while the grade is up,
		// so no change-flag is needed here.)
		m_ctlS = 1.0f; m_ctlG = 1.0f; m_ctlR = 0.0f;
		for (int i = 0; i < 3; i++) { m_ctlWA[i] = -1.0f; m_ctlWT[i] = -1.0f; }
	}
	// Auto exposure. Changing either input invalidates the solved value, so drop it
	// and let the anchor block re-solve on the next frame rather than slewing from a
	// number that was solved under different rules.
	if (config.bHdrAutoRefWhite != m_bAutoRefWhite ||
	    config.fHdrRefWhiteTarget != m_fRefWhiteTarget) {
		m_bAutoRefWhite = config.bHdrAutoRefWhite;
		m_fRefWhiteTarget = std::clamp(config.fHdrRefWhiteTarget, 0.20f, 0.70f);
		m_fRefWhiteAuto = 0.0f;
		changeLuminanceParams = true;
	}

	if (config.iExperimentalToneMapper != m_iExperimentalToneMapper) {
		m_iExperimentalToneMapper = config.iExperimentalToneMapper;
		// Also covers switching back to Off: ToneLutActive() goes false, the next
		// SetShaderLuminanceParams writes toneLutEnable = 0, and the converter
		// takes the shipped branch again. Drop the built table so re-enabling
		// rebuilds from the current scene rather than reusing a stale one.
		m_bToneLutReady = false;
		if (m_iExperimentalToneMapper == 0) {
			m_MLToneMaxSmooth = -1.0f;
		}
		// Reads the correction shader's constant buffer â€” same flag as iOutputGamut.
		changeLuminanceParams = true;
	}

	if (config.fToneLutContrast != m_fToneLutContrast) {
		m_fToneLutContrast = config.fToneLutContrast;
		m_bToneLutReady = false;   // the curve is built from it
	}

	if (config.fToneLutPivotScale != m_fToneLutPivotScale) {
		m_fToneLutPivotScale = config.fToneLutPivotScale;
		m_bToneLutReady = false;   // pivot scale changes the built curve
	}

	if (config.iHdrToggleDisplay != m_iHdrToggleDisplay) {
		if (config.iHdrToggleDisplay == HDRTD_Disabled || m_iHdrToggleDisplay == HDRTD_Disabled) {
			changeHDR = true;
		}
		m_iHdrToggleDisplay = config.iHdrToggleDisplay;
	}

	if (config.bConvertToSdr != m_bConvertToSdr) {
		m_bConvertToSdr = config.bConvertToSdr;
		if (SourceIsHDR()) {
			// Re-select the converter shader DIRECTLY. This used to ask for a full
			// VP re-init (changeVP) and that request is silently dropped in several
			// situations â€” Configure() clears changeVP for Dolby Vision sources, and
			// a re-init that lands before the media type has settled does nothing.
			// Whenever it was dropped, the control simply had no effect, which is
			// why Convert to SDR behaved intermittently: the setting was stored
			// correctly every time, but only took on the runs where a rebuild
			// happened to follow it.
			//
			// bConvertToSdr is not a shader constant, it decides WHICH shader exists,
			// so it cannot be pushed as one â€” but it can be re-selected in place,
			// which is all a re-init was achieving.
			UpdateCorrectionShader();
			// The correction pass is one step of the post-scale ring, so the ring's
			// step count can change with it (see the m_pPSCorrection block in the
			// render path). Mirrors what UpdateMLActive() does for the ML steps.
			UpdatePostScaleTexures();
		}
	}

	if (config.iVPSuperRes != m_iVPSuperRes) {
		m_iVPSuperRes = config.iVPSuperRes;
		changeSuperRes = true;
	}

	if (config.bVPRTXVideoHDR != m_bVPRTXVideoHDR) {
		m_bVPRTXVideoHDR = config.bVPRTXVideoHDR;
		changeRTXVideoHDR = true;
	}

	if (config.iSDRDisplayNits != m_iSDRDisplayNits) {
		DLog(L"renderer: [SDR] display nits {} -> {}  converting={}  (live re-push)",
			m_iSDRDisplayNits, config.iSDRDisplayNits, config.bConvertToSdr ? 1 : 0);
		m_iSDRDisplayNits = config.iSDRDisplayNits;
		// ALWAYS re-push: sdrNits is the OUTPUT/DISPLAY scale â€” LuminanceScale in
		// the converter cbuffer. The old `if (SourceIsHDR())` gate silently broke
		// live drags on the file path, where m_decExFmt carries no colour info
		// (flags=0 -> SourceIsHDR()==false) even though the picture IS an HDR
		// convert: the value was stored and echoed back in logs while the frame
		// never moved. (2026-09-25, live-drag report.)
		changeLuminanceParams = true;
		// SDR white is the experimental curve's OUTPUT WHITE, so the table itself
		// is stale, not just the constant that scales it.
		if (m_iExperimentalToneMapper != 0) {
			m_bToneLutReady = false;
		}
	}

	if (config.bMLEnabled != m_bML || config.iMLMode != m_iMLMode ||
			config.fMLGamma != m_fMLGamma || config.fMLShadow != m_fMLShadow || config.fMLShadowDehaze != m_fMLShadowDehaze || config.fMLHighlightRolloffCtrl != m_fMLHighlightRolloffCtrl || config.fMLGammaTopUp != m_fMLGammaTopUp || config.fMLShadowPedestal != m_fMLShadowPedestal || config.fMLTargetMid != m_fMLTargetMid ||
			config.fMLHighlight != m_fMLHighlight ||
			config.bMLGammaEnabled != m_bMLGammaEnabled ||
			config.bMLShadowEnabled != m_bMLShadowEnabled ||
			config.bMLHighlightEnabled != m_bMLHighlightEnabled ||
			config.bMLDebugCopy != m_bMLDebugCopy || config.bMLDebugLog != m_bMLDebug || config.bMLShadowDebugVis != m_bMLShadowDebugVis || config.bMLContrastDebugVis != m_bMLContrastDebugVis || config.bMLSkyEnabled != m_bSkyEnabled || config.bMLSkyDebugVis != m_bSkyDebugVis || config.fMLSkyStrength != m_fMLSkyStrength ||
			config.bMLPersonEnabled != m_bPersonEnabled || config.fMLPersonStrength != m_fPersonStrength || config.bMLPersonDebugVis != m_bPersonDebugVis || config.fMLSkinPreserve != m_fMLSkinPreserve ||
			config.fMLShadowZoneCeil != m_fMLShadowZoneCeil || config.fMLShadowSkinProtect != m_fMLShadowSkinProtect || config.fMLShadowRatioCap != m_fMLShadowRatioCap ||
			config.bMLContrastEnabled != m_bMLContrastEnabled || config.fMLContrast != m_fMLContrast ||
			config.fMLContrastZoneLo != m_fMLContrastZoneLo || config.fMLContrastSkinProtect != m_fMLContrastSkinProtect || config.fMLContrastRatioCap != m_fMLContrastRatioCap ||
			config.bMLHuntEnabled != m_bMLHuntEnabled || config.fMLHunt != m_fMLHunt ||
			config.bMLChromaEnabled != m_bMLChromaEnabled ||
			config.bMLChromaNeutralEnabled != m_bMLChromaNeutralEnabled ||
			config.fMLChromaNeutral != m_fMLChromaNeutral ||
			config.bMLChromaFireEnabled != m_bMLChromaFireEnabled ||
			config.fMLChromaFire != m_fMLChromaFire ||
			config.bMLChromaKneeEnabled != m_bMLChromaKneeEnabled ||
			config.fMLChromaKnee != m_fMLChromaKnee ||
			config.bMLChromaSkinEnabled != m_bMLChromaSkinEnabled ||
			config.fMLChromaSkinProtect != m_fMLChromaSkinProtect ||
			// clamped on BOTH sides of this test: the stored value is clamped where it
			// is assigned, so comparing it against the raw incoming float re-arms the
			// block on every push once the dial leaves 0..1 and re-pushes the whole
			// grade chain each frame.
			std::clamp(config.fMLHiDesat, 0.0f, 1.0f) != m_fMLHiDesat ||
			config.bMLBars != m_bMLBarsEnabled ||
			config.bMLBarsHighlight != m_bMLBarsHighlight ||
			config.bMLFaceProtectEnabled != m_bFaceProtectEnabled ||
			config.fMLFaceProtect != m_fFaceProtect ||
			config.fMLFaceFeather != m_fFaceFeather ||
			config.fMLFaceExpand != m_fFaceExpand ||
			config.bMLFaceDebugVis != m_bFaceDebugVis) {
		m_bML          = config.bMLEnabled;
		m_iMLMode      = config.iMLMode;
		m_fMLGamma     = config.fMLGamma;
		m_fMLShadow    = config.fMLShadow;
		m_fMLShadowDehaze = config.fMLShadowDehaze;
		m_fMLHighlightRolloffCtrl = config.fMLHighlightRolloffCtrl;
		m_fMLGammaTopUp = config.fMLGammaTopUp;
		m_fMLShadowPedestal = std::clamp(config.fMLShadowPedestal, 0.0f, 0.08f);
		// 0 is a meaningful value here â€” it means OFF, manual top-up only â€” so the
		// clamp must not be an enable test.
		m_fMLTargetMid = std::clamp(config.fMLTargetMid, 0.0f, 0.95f);
		m_fMLHighlight = config.fMLHighlight;
		m_bMLToneCurveEnabled = config.bMLToneCurveEnabled;
		m_bMLGammaEnabled   = config.bMLGammaEnabled;
		m_bMLShadowEnabled  = config.bMLShadowEnabled;
		m_bMLHighlightEnabled = config.bMLHighlightEnabled;
		m_bMLDebugCopy = config.bMLDebugCopy;
		m_bMLDebug     = config.bMLDebugLog;
		mpcvr::SetTraceVerbose(m_bMLDebug);   // ONE flag: the CSV and the per-frame trace
		if (m_pFaceDetect) m_pFaceDetect->SetLogEnabled(m_bMLDebug);
		if (m_pSkySeg) m_pSkySeg->SetLogEnabled(m_bMLDebug);
		m_bMLShadowDebugVis = config.bMLShadowDebugVis;
		m_bMLContrastDebugVis = config.bMLContrastDebugVis;
			m_bSkyEnabled          = config.bMLSkyEnabled;
			m_bSkyDebugVis         = config.bMLSkyDebugVis;
			m_fMLSkyStrength      = config.fMLSkyStrength;
			m_bPersonEnabled       = config.bMLPersonEnabled;
			m_fPersonStrength      = config.fMLPersonStrength;
			m_bPersonDebugVis      = config.bMLPersonDebugVis;
			m_fMLSkinPreserve      = config.fMLSkinPreserve;
		m_fMLShadowZoneCeil    = config.fMLShadowZoneCeil;
		m_fMLShadowSkinProtect = config.fMLShadowSkinProtect;
		m_fMLShadowRatioCap    = config.fMLShadowRatioCap;
		m_bMLContrastEnabled   = config.bMLContrastEnabled;
		m_fMLContrast          = config.fMLContrast;
		m_fMLContrastZoneLo    = config.fMLContrastZoneLo;
		m_fMLContrastSkinProtect = config.fMLContrastSkinProtect;
		m_fMLContrastRatioCap  = config.fMLContrastRatioCap;
		m_bMLHuntEnabled = config.bMLHuntEnabled;
		m_fMLHunt        = config.fMLHunt;
		m_bMLChromaEnabled = config.bMLChromaEnabled;
		m_bMLChromaNeutralEnabled = config.bMLChromaNeutralEnabled;
		m_fMLChromaNeutral = config.fMLChromaNeutral;
		m_bMLChromaFireEnabled = config.bMLChromaFireEnabled;
		m_fMLChromaFire    = config.fMLChromaFire;
		m_bMLChromaKneeEnabled = config.bMLChromaKneeEnabled;
		m_fMLChromaKnee    = config.fMLChromaKnee;
		m_bMLChromaSkinEnabled = config.bMLChromaSkinEnabled;
		m_fMLChromaSkinProtect = config.fMLChromaSkinProtect;
		m_fMLHiDesat = std::clamp(config.fMLHiDesat, 0.0f, 1.0f);
		m_bMLBarsEnabled   = config.bMLBars;
		m_bMLBarsHighlight = config.bMLBarsHighlight;
		m_bFaceProtectEnabled = config.bMLFaceProtectEnabled;
		m_fFaceProtect     = config.fMLFaceProtect;
		m_fFaceFeather     = config.fMLFaceFeather;
		m_fFaceExpand      = config.fMLFaceExpand;
		m_bFaceDebugVis    = config.bMLFaceDebugVis;
		// std::format, NOT printf. This line used to carry %u/%d/%.3f specifiers, which
		// std::format treats as LITERAL TEXT -- it silently dropped all 25 arguments and
		// printed the specifiers, because extra args are legal while missing ones are not.
		// So the one line meant to prove "what the renderer actually received" proved
		// nothing, and the hiDesat delivery check built on it was dead on arrival. Using
		// {} makes a mismatched argument list a COMPILE error instead of a quiet lie.
		// gamutCap was added here for the same reason: it is the dial under investigation
		// and the only place it was readable is a cbuffer slot the probe cannot confirm.
		DLog(L"CDX11VideoProcessor::Configure() configSeq={} ML: enable={} mode={} toneCurve={} gamma={:.3}(en={}) shadow={:.3}(en={}) "
			L"highlight={:.3}(en={}) chroma={} hunt={:.2}(en={}) chN={:.2}(en={}) chF={:.2}(en={}) "
			L"knee={:.2} skin={:.2} hiDesat={:.2} gamutCap={:.2} bars={} barsHL={} debugLog={} debugCopy={} sizeof(Settings_t)={}",
			config.configSeq, (int)config.bMLEnabled, config.iMLMode, (int)config.bMLToneCurveEnabled,
			config.fMLGamma, (int)config.bMLGammaEnabled, config.fMLShadow, (int)config.bMLShadowEnabled,
			config.fMLHighlight, (int)config.bMLHighlightEnabled, (int)config.bMLChromaEnabled,
			config.fMLHunt, (int)config.bMLHuntEnabled, config.fMLChromaNeutral, (int)config.bMLChromaNeutralEnabled,
			config.fMLChromaFire, (int)config.bMLChromaFireEnabled, config.fMLChromaKnee, config.fMLChromaSkinProtect,
			config.fMLHiDesat, config.fGamutCap,
			(int)config.bMLBars, (int)config.bMLBarsHighlight,
			(int)config.bMLDebugLog, (int)config.bMLDebugCopy, sizeof(Settings_t));
		UpdateMLActive();
	}

	// forced input colour space (live HDMI / DeckLink) â€” re-derive the media
	// type so the override lands on m_srcExFmt + m_decExFmt before the tone-map
	// and swapchain decisions read them (mirrors the changeHDR path).
	if (config.iInputColorSpace != m_InputColorSpaceOverride) {
		if (m_pMLDebugFile) {
			fwprintf(m_pMLDebugFile, L"Configure: inputColorSpace %d -> %d (changeInputColor)\n",
				m_InputColorSpaceOverride, config.iInputColorSpace);
			fflush(m_pMLDebugFile);
		}
		m_InputColorSpaceOverride = config.iInputColorSpace;
		changeInputColor = true;
	}

	if (!m_pFilter->GetActive()) {
		return;
	}

	// High-level: a settings application that will RENEGOTIATE the media type or
	// the swap chain. These are the destructive Configure paths â€” the ones this
	// project has already faulted on â€” so the trigger and the thread it runs on
	// are exactly what a post-mortem needs.
	if (changeWindow || changeInputColor || changeHDR) {
		m_pFilter->LogLine("renderer: Configure â€” renegotiation triggered  window=%d inputColor=%d hdr=%d "
			"ics=%d active=1", changeWindow ? 1 : 0, changeInputColor ? 1 : 0, changeHDR ? 1 : 0,
			m_InputColorSpaceOverride);
	}

	// apply new settings

	if (changeWindow) {
		ReleaseSwapChain();
		EXECUTE_ASSERT(S_OK == m_pFilter->Init(true));

		if (changeHDR && (SourceIsHDR10orHLG() || m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR) || m_iHdrToggleDisplay) {
			m_srcVideoTransferFunction = 0;
			InitMediaType(&m_pFilter->m_inputMT);
		}
		return;
	}

	if (changeInputColor) {
		// force re-derive of the input colour space (ICS override or back to
		// Auto) â€” invalidate the PQ/HLG transition latch so the HDR-toggle and
		// shader selection re-evaluate against the new signal.
		if (m_pMLDebugFile) {
			fwprintf(m_pMLDebugFile, L"Configure: changeInputColor -> InitMediaType(override=%d)\n",
				m_InputColorSpaceOverride);
			fflush(m_pMLDebugFile);
		}
		m_srcVideoTransferFunction = 0;
		InitMediaType(&m_pFilter->m_inputMT);

		return;
	}

	if (changeHDR) {
		if (SourceIsHDR10orHLG() || m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR || m_iHdrToggleDisplay) {
			if (m_iSwapEffect == SWAPEFFECT_Discard) {
				ReleaseSwapChain();
				m_pFilter->Init(true);
			}

			m_srcVideoTransferFunction = 0;
			InitMediaType(&m_pFilter->m_inputMT);

			return;
		}
	}

	if (m_Dovi.bValid) {
		changeVP = false;
	}
	if (changeVP) {
		InitMediaType(&m_pFilter->m_inputMT);
		if (m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR) {
			InitSwapChain(false);
		}

		return; // need some test
	}

	if (changeRTXVideoHDR) {
		InitMediaType(&m_pFilter->m_inputMT);

		return;
	}

	// changes that do not require a global rebuild of the video processor

	if (changeTextures) {
		UpdateTexParams(m_srcParams.CDepth);
		if (m_D3D11VP.IsReady()) {
			// update m_D3D11OutputFmt
			EXECUTE_ASSERT(S_OK == InitializeD3D11VP(m_srcParams, m_srcWidth, m_srcHeight, &m_pFilter->m_inputMT));
		}
		UpdateTexures();
		UpdatePostScaleTexures();
	}

	if (changeConvertShader) {
		UpdateConvertColorShader();
	}

	if (changeBitmapShader) {
		UpdateBitmapShader();
	}

	if (changeUpscalingShader) {
		UpdateUpscalingShaders();
	}
	if (changeDowndcalingShader) {
		UpdateDownscalingShaders();
	}

	if (changeLuminanceParams) {
		SetShaderLuminanceParams();
	}

	if (changeNumTextures) {
		UpdatePostScaleTexures();
	}

	if (changeResizeStats) {
		UpdateStatsByWindow();
		UpdateStatsByDisplay();
	}

	if (changeSuperRes) {
		auto superRes = (m_bVPScaling && (m_srcParams.CDepth == 8 || !m_bACMEnabled)) ? m_iVPSuperRes : SUPERRES_Disable;
		m_bVPUseSuperRes = (m_D3D11VP.SetSuperRes(superRes) == S_OK);
	}

	UpdateStatsStatic();
}

void CDX11VideoProcessor::SetRotation(int value)
{
	m_iRotation = value;
	if (m_D3D11VP.IsReady()) {
		m_D3D11VP.SetRotation(static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(value / 90));
	}
}

void CDX11VideoProcessor::SetStereo3dTransform(int value)
{
	m_iStereo3dTransform = value;

	if (m_iStereo3dTransform == 1) {
		if (!m_pPSHalfOUtoInterlace) {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSHalfOUtoInterlace, IDF_PS_11_HALFOU_TO_INTERLACE));
		}
	}
	else {
		m_pPSHalfOUtoInterlace.Release();
	}
}

void CDX11VideoProcessor::Flush()
{
	if (m_D3D11VP.IsReady()) {
		m_D3D11VP.ResetFrameOrder();
	}

	m_rtStart = 0;
	m_SkipGraceT = 0;   // banner "Skipped": the 10 s start again after a seek
	m_dpFresh = true;   // 2.241.2: DBLE+: the first frame after a seek starts a new shot (2.244.14)
	m_cgHoldFlush = true;   // 2.261.0: the look-ahead's kept frames are from the old place: dropped with the next new frame

	m_DoviExtensionMetadata = {};
#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

void CDX11VideoProcessor::ClearPreScaleShaders()
{
	for (auto& pExtShader : m_pPreScaleShaders) {
		pExtShader.shader.Release();
	}
	m_pPreScaleShaders.clear();
	DLog(L"CDX11VideoProcessor::ClearPreScaleShaders().");
}


void CDX11VideoProcessor::ClearPostScaleShaders()
{
	for (auto& pExtShader : m_pPostScaleShaders) {
		pExtShader.shader.Release();
	}
	m_pPostScaleShaders.clear();
	//UpdateStatsPostProc();
	DLog(L"CDX11VideoProcessor::ClearPostScaleShaders().");
}

HRESULT CDX11VideoProcessor::AddPreScaleShader(const std::wstring& name, const std::string& srcCode)
{
#ifdef _DEBUG
	if (!m_pDevice) {
		return E_ABORT;
	}

	ID3DBlob* pShaderCode = nullptr;
	HRESULT hr = CompileShader(srcCode, nullptr, "ps_4_0", &pShaderCode);
	if (S_OK == hr) {
		m_pPreScaleShaders.emplace_back();
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPreScaleShaders.back().shader);
		if (S_OK == hr) {
			m_pPreScaleShaders.back().name = name;
			//UpdatePreScaleTexures(); //TODO
			DLog(L"CDX11VideoProcessor::AddPreScaleShader() : \"{}\" pixel shader added successfully.", name);
		}
		else {
			DLog(L"CDX11VideoProcessor::AddPreScaleShader() : create pixel shader \"{}\" FAILED!", name);
			m_pPreScaleShaders.pop_back();
		}
		pShaderCode->Release();
	}

	if (S_OK == hr && m_D3D11VP.IsReady() && m_bVPScaling) {
		return S_FALSE;
	}

	return hr;
#else
	return E_NOTIMPL;
#endif
}

HRESULT CDX11VideoProcessor::AddPostScaleShader(const std::wstring& name, const std::string& srcCode)
{
	if (!m_pDevice) {
		return E_ABORT;
	}

	ID3DBlob* pShaderCode = nullptr;
	HRESULT hr = CompileShader(srcCode, nullptr, "ps_4_0", &pShaderCode);
	if (S_OK == hr) {
		m_pPostScaleShaders.emplace_back();
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPostScaleShaders.back().shader);
		if (S_OK == hr) {
			m_pPostScaleShaders.back().name = name;
			UpdatePostScaleTexures();
			DLog(L"CDX11VideoProcessor::AddPostScaleShader() : \"{}\" pixel shader added successfully.", name);
		}
		else {
			DLog(L"CDX11VideoProcessor::AddPostScaleShader() : create pixel shader \"{}\" FAILED!", name);
			m_pPostScaleShaders.pop_back();
		}
		pShaderCode->Release();
	}

	return hr;
}

ISubPicAllocator* CDX11VideoProcessor::GetSubPicAllocator()
{
	if (!m_pSubPicAllocator && m_pDevice) {
		m_pSubPicAllocator = new CDX11SubPicAllocator(m_pDevice, { 1280, 720 });
	}
	return m_pSubPicAllocator;
}

void CDX11VideoProcessor::UpdateStatsPresent()
{
	DXGI_SWAP_CHAIN_DESC1 swapchain_desc;
	if (m_pDXGISwapChain1 && S_OK == m_pDXGISwapChain1->GetDesc1(&swapchain_desc)) {
		m_strStatsPresent.assign(L"\nPresentation  : ");
		switch (swapchain_desc.SwapEffect) {
		case DXGI_SWAP_EFFECT_DISCARD:
			m_strStatsPresent.append(L"Discard");
			break;
		case DXGI_SWAP_EFFECT_SEQUENTIAL:
			m_strStatsPresent.append(L"Sequential");
			break;
		case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
			m_strStatsPresent.append(L"Flip sequential");
			break;
		case DXGI_SWAP_EFFECT_FLIP_DISCARD:
			m_strStatsPresent.append(L"Flip discard");
			break;
		}
		m_strStatsPresent.append(L", ");
		m_strStatsPresent.append(DXGIFormatToString(swapchain_desc.Format));

		if ((m_bVBlankBeforePresent && m_pDXGIOutput) || m_bAdjustPresentTime) {
			m_strStatsPresent.append(L"\nFrame sync    :");
			if (m_bVBlankBeforePresent && m_pDXGIOutput) {
				m_strStatsPresent.append(L" wait VBlank");
			}
			if (m_bAdjustPresentTime) {
				if (m_strStatsPresent.back() != ':') {
					m_strStatsPresent += ',';
				}
				m_strStatsPresent.append(L" adjust present time");
			}
		}
	}
}

void CDX11VideoProcessor::UpdateStatsStatic()
{
	if (!m_bShowStats) {
		return;
	}

	if (m_srcParams.cformat) {
		m_strStatsHeader = std::format(L"MPC VR {}, Direct3D 11, Windows {}", _CRT_WIDE(VERSION_STR), GetWindowsVersion());

		UpdateStatsInputFmt();

		m_strStatsVProc.assign(L"\nVideoProcessor: ");
		if (m_D3D11VP.IsReady()) {
			m_strStatsVProc += std::format(L"D3D11 VP, output to {}", DXGIFormatToString(m_D3D11OutputFmt));
		} else {
			m_strStatsVProc.append(L"Shaders");
			if (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422) {
				m_strStatsVProc.append(L", Chroma scaling: ");
				switch (m_iChromaScaling) {
				case CHROMA_Nearest:
					m_strStatsVProc.append(L"Nearest-neighbor");
					break;
				case CHROMA_Bilinear:
					m_strStatsVProc.append(L"Bilinear");
					break;
				case CHROMA_CatmullRom:
					m_strStatsVProc.append(L"Catmull-Rom");
					break;
				}
			}
		}
		m_strStatsVProc += std::format(L"\nInternalFormat: {}", DXGIFormatToString(m_InternalTexFmt));

		if (SourceIsHDR() || m_bVPUseRTXVideoHDR) {
			m_strStatsHDR.assign(L"\nHDR processing: ");
			if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
				if (m_bHdrPassthrough) {
					m_strStatsHDR.append(L"Passthrough");
				} else if (m_bHdrLocalToneMapping) {
					m_strStatsHDR.append(L"Local tone mapping:");
					switch (m_iHdrLocalToneMappingType) {
						case 1:
							m_strStatsHDR.append(L" ACES");
							break;
						case 2:
							m_strStatsHDR.append(L" Reinhard");
							break;
						case 3:
							m_strStatsHDR.append(L" Habel");
							break;
						case 4:
							m_strStatsHDR.append(L" Mobius");
							break;
						case 5:
							if (m_DoviExtensionMetadata.L1.present) {
								m_strStatsHDR.append(L" ST 2094-10");
							} else {
								m_strStatsHDR.append(L" BT2390");
							}
							break;
						default:
							break;
					}
					m_strStatsHDR.append(std::format(L"\n Display Max Nits: {} nits", m_iHdrDisplayMaxNits));
				}
				if (m_bVPUseRTXVideoHDR) {
					m_strStatsHDR.append(L", RTX Video HDR*");
				}
				if (m_bHdrLocalToneMapping && m_DoviExtensionMetadata.L1.present) {
					m_strStatsHDR += std::format(L", {} nits", m_DoviExtensionMetadata.L1.max_pq);
#ifndef NDEBUG
					if (m_DoviExtensionMetadata.L1.present || m_DoviExtensionMetadata.L2.present) {
						m_strStatsHDR.append(L"\n Dolby Vision metadata:");

						if (m_DoviExtensionMetadata.L1.present) {
							m_strStatsHDR.append(std::format(L"\n  L1: min/max/avg pq : {}/{}/{}",
															 m_DoviExtensionMetadata.L1.min_pq,
															 m_DoviExtensionMetadata.L1.max_pq,
															 m_DoviExtensionMetadata.L1.avg_pq));
						}

						if (m_DoviExtensionMetadata.L2.present) {
							m_strStatsHDR.append(
								std::format(L"\n  L2: trim_slope: {:.2f}\n      trim_offset: {:.2f}\n      trim_power: {:.2f}\n      trim_saturation_gain: {:.2f}\n      trim_chroma_weight: {:.2f}",
											m_DoviExtensionMetadata.L2.trim_slope,
											m_DoviExtensionMetadata.L2.trim_offset,
											m_DoviExtensionMetadata.L2.trim_power,
											m_DoviExtensionMetadata.L2.trim_saturation_gain,
											m_DoviExtensionMetadata.L2.trim_chroma_weight));
						}
					}
#endif
				} else if (m_lastHdr10.bValid) {
					if (m_bHdrLocalToneMapping) {
						m_strStatsHDR += std::format(L"\n HDR10 metadata  : Max Luminance: {}", m_lastHdr10.hdr10.MaxMasteringLuminance);
						if (m_lastHdr10.hdr10.MaxContentLightLevel) {
							m_strStatsHDR += std::format(L", MaxCLL: {}", m_lastHdr10.hdr10.MaxContentLightLevel);
						}
						m_strStatsHDR += L" nits";
					} else {
						m_strStatsHDR += std::format(L", {} nits", m_lastHdr10.hdr10.MaxMasteringLuminance);
					}
				}
			} else if (m_bConvertToSdr) {
				m_strStatsHDR.append(L"Convert to SDR");
#ifndef NDEBUG
				if (m_DoviExtensionMetadata.L2.present) {
					m_strStatsHDR.append(L"\n Dolby Vision metadata:");
					m_strStatsHDR.append(
						std::format(L"\n  L2: trim_slope: {:.2f}\n      trim_offset: {:.2f}\n      trim_power: {:.2f}\n      trim_saturation_gain: {:.2f}\n      trim_chroma_weight: {:.2f}",
									m_DoviExtensionMetadata.L2.trim_slope,
									m_DoviExtensionMetadata.L2.trim_offset,
									m_DoviExtensionMetadata.L2.trim_power,
									m_DoviExtensionMetadata.L2.trim_saturation_gain,
									m_DoviExtensionMetadata.L2.trim_chroma_weight));
				}
#endif
			} else {
				m_strStatsHDR.append(L"Not used");
			}
		} else {
			m_strStatsHDR.clear();
		}

		UpdateStatsPresent();
	}
	else {
		m_strStatsHeader = L"Error";
		m_strStatsVProc.clear();
		m_strStatsInputFmt.clear();
		//m_strStatsPostProc.clear();
		m_strStatsHDR.clear();
		m_strStatsPresent.clear();
	}
}

/*
void CDX11VideoProcessor::UpdateStatsPostProc()
{
	if (m_strCorrection || m_pPostScaleShaders.size() || m_bFinalPass) {
		m_strStatsPostProc.assign(L"\nPostProcessing:");
		if (m_strCorrection) {
			m_strStatsPostProc += std::format(L" {},", m_strCorrection);
		}
		if (m_pPostScaleShaders.size()) {
			m_strStatsPostProc += std::format(L" shaders[{}],", m_pPostScaleShaders.size());
		}
		if (m_bFinalPass) {
			m_strStatsPostProc.append(L" dither");
		}
		str_trim_end(m_strStatsPostProc, ',');
	}
	else {
		m_strStatsPostProc.clear();
	}
}
*/

// ClipGuard overlay: a dark, slightly see-through panel with rounded corners
// at the bottom left of the active picture (inside the black bars): title, the settings in three sections (the
// selected one on a blue bar), the keys, and the readout. Kept dim so it does
// not set off the projector's laser dimming. In Split screen and Side by side
// a note sits above the picture. Drawn on the back buffer after the video, so
// it is never measured by the fix.
// 2.56.0: tone curve names as Unplugged's menu shows them (7 is "Unplugged")
// 2.87.5: the processor for the banner: "AMD Ryzen 7 7700X, 8 cores / 16 threads"
// (the name from the registry, with (R), (TM), "n-Core Processor" and "CPU @ ..." cut).
// ---- 2.112.0: load: GPU %, CPU %, GPU time per frame ----------------------------------------
typedef void* (*NvQI_t)(unsigned int);
static int NvGpuLoad()
{
	static bool tried = false; static void* gpu = nullptr;
	typedef int (*NvInit_t)(); typedef int (*NvEnum_t)(void**, unsigned long*); typedef int (*NvPst_t)(void*, void*);
	static NvPst_t pst = nullptr;
	if (!tried) {
		tried = true;
		HMODULE h = LoadLibraryW(L"nvapi64.dll");
		NvQI_t qi = h ? (NvQI_t)GetProcAddress(h, "nvapi_QueryInterface") : nullptr;
		if (qi) {
			NvInit_t init = (NvInit_t)qi(0x0150E828); NvEnum_t en = (NvEnum_t)qi(0xE5AC921F); pst = (NvPst_t)qi(0x60DED2ED);
			void* gpus[64] = {}; unsigned long n = 0;
			if (init && en && pst && init() == 0 && en(gpus, &n) == 0 && n > 0) gpu = gpus[0]; else pst = nullptr;
		}
	}
	if (!pst || !gpu) return -1;
	struct { unsigned int version, flags; struct { unsigned int present, percent; } u[8]; } info = {};
	info.version = (unsigned int)sizeof(info) | (1u << 16);
	if (pst(gpu, &info) != 0 || !(info.u[0].present & 1)) return -1;
	return (int)std::min(100u, info.u[0].percent);
}

// 2.123.0: the NVIDIA card's temperature (C) and fan speed (%) through the driver's
// management library (nvml.dll). Read-only. -1 when unavailable.
static void NvGpuTemp(int& tempC, int& fanPct)
{
	typedef int (*Init_t)(); typedef int (*Handle_t)(unsigned int, void**);
	typedef int (*Temp_t)(void*, int, unsigned int*); typedef int (*Fan_t)(void*, unsigned int*);
	static bool tried = false; static void* dev = nullptr; static Temp_t temp = nullptr; static Fan_t fan = nullptr;
	tempC = -1; fanPct = -1;
	if (!tried) {
		tried = true;
		HMODULE h = LoadLibraryW(L"nvml.dll");
		if (h) {
			Init_t init = (Init_t)GetProcAddress(h, "nvmlInit_v2");
			Handle_t handle = (Handle_t)GetProcAddress(h, "nvmlDeviceGetHandleByIndex_v2");
			temp = (Temp_t)GetProcAddress(h, "nvmlDeviceGetTemperature");
			fan = (Fan_t)GetProcAddress(h, "nvmlDeviceGetFanSpeed");
			if (!init || !handle || !temp || init() != 0 || handle(0, &dev) != 0) { dev = nullptr; temp = nullptr; }
		}
	}
	if (!dev || !temp) return;
	unsigned int v = 0;
	if (temp(dev, 0, &v) == 0) tempC = (int)v;   // 0 = NVML_TEMPERATURE_GPU
	if (fan && fan(dev, &v) == 0) fanPct = (int)v;
}

static const std::wstring& CgCpuText();
// 2.112.0: what the OUTPUT column used to show from the lens down, for the log
void CDX11VideoProcessor::OutputDetail(std::vector<std::wstring>& v)
{
			// 2.125.0: the latency, for the log's "# output:" line
			if (LatencyLive())
				v.push_back(std::format(L"Latency {:.1f} ms (capture {:.1f}, queue {:.1f}, wait {:.1f}, draw {:.1f})", m_latTotalMs, m_latCapMs, m_latFwdMs, m_latWaitMs, m_latDrawMs));
			// 2.106.0: the anamorphic lens: lens and screen, the film's shape and how it was
			// decided, its measured aspect, the scaling, and the screen geometry
			if (m_view.lens100 > 101) {
				const float lf = (float)m_view.lens100 / 100.0f, S = m_view.screen100 > 0 ? (float)m_view.screen100 / 100.0f : 2.40f;
				const CRect vo = m_videoRectOrig.IsRectEmpty() ? m_videoRect : m_videoRectOrig;
				const float As = vo.Height() > 0 ? (float)vo.Width() / (float)vo.Height() : 1.78f;
				v.push_back(std::wstring(std::format(L"Lens {:.2f}x, {:.2f} screen", lf, S)));
				std::wstring shape;
				if (m_view.aspect1000 > 0) shape = L"Scope (set)";
				else if (m_view.aspect1000 < 0) shape = L"Not scope (set)";
				else if (As >= 2.2f) shape = L"Scope (the frame's shape)";
				else if (m_anaScope || m_anaWide > 0.0f) {   // 2.117.0: and how it was decided
					const wchar_t* how = m_anaSrc == 2 ? L"Dolby Vision metadata" : L"read from the picture";
					shape = m_anaScope ? std::format(L"Scope ({})", how) : std::format(L"{:.2f} ({})", m_anaWide, how);
				}
				else if (m_anaVotes > 0) shape = std::format(L"Not scope, checking {}%", std::min(99, m_anaVotes * 100 / 96));
				else shape = L"Not scope (read from the picture)";
				v.push_back(std::wstring(shape));
				v.push_back(std::wstring(m_anaMeasured > 0.5f ? std::format(L"Film {:.2f} in a {:.2f} frame", m_anaMeasured, As) : std::format(L"Frame {:.2f}", As)));
				const CRect sr = m_srcRectAna.IsRectEmpty() ? m_srcRect : m_srcRectAna;
				if (sr.Width() > 0 && sr.Height() > 0 && m_videoRect.Width() > 0) {
					const float k = ((float)m_videoRect.Height() / sr.Height()) / ((float)m_videoRect.Width() / sr.Width());
					v.push_back(std::wstring(std::format(L"{} x {} -> {} x {}{}", sr.Width(), sr.Height(), m_videoRect.Width(), m_videoRect.Height(),
						k > 1.01f ? std::format(L", x{:.2f} tall", k) : (k < 0.99f ? std::format(L", x{:.2f} wide", k) : std::wstring()))));
				}
				if (m_view.lensUp == 1) {   // 2.110.0
					if (!m_anaStretch) v.push_back(std::wstring(m_anaWide > 0.0f ? L"Lens upscale: RAVU-Zoom-AR height, SSimDownscaler width (Neural 2x is for scope films)"
						: L"Lens upscale: neural 2x (not scope: not used)"));
					else if (m_lensNN == 1) v.push_back(std::wstring(m_iSsimdBanner == 1 ? L"Lens upscale: FSRCNNX 2x on the picture, then SSimDownscaler to size"
						: L"Lens upscale: FSRCNNX 2x on the picture, then down to size"));
					else if (m_lensNN == 2) v.push_back(std::wstring(L"Lens upscale: ArtCNN 2x on the picture, then down to size"));
					else v.push_back(std::wstring(L"Lens upscale: neural not ready, standard upscaler"));
				}
				else if (m_view.lensUp == 2) v.push_back(std::wstring(L"Lens upscale: lightweight (Lanczos3)"));   // 2.115.0
				else v.push_back(std::wstring(L"Lens upscale: standard (RAVU-Zoom-AR)"));
			}
			{
				// 2.114.0: RAVU-Zoom-AR / SSimDownscaler
				if (m_iRavuBanner == 1) v.push_back(std::wstring(L"Upscaler RAVU-Zoom-AR"));
				else if (m_iRavuBanner == 2) v.push_back(std::wstring(L"Upscaler RAVU-Zoom-AR loading"));
				else if (m_iRavuBanner == 3) v.push_back(std::wstring(L"Upscaler RAVU-Zoom-AR failed: standard upscaler"));
				if (m_iSsimdBanner == 1 && m_lensNN != 1) v.push_back(std::wstring(L"Downscaler SSimDownscaler"));
				else if (m_iSsimdBanner == 2) v.push_back(std::wstring(L"Downscaler SSimDownscaler loading"));
				else if (m_iSsimdBanner == 3) v.push_back(std::wstring(L"Downscaler SSimDownscaler failed: standard downscaler"));
			}
			{
				bool anyPt = false;
				for (int i = 0; i < 24; i++) if (m_view.pt[i] != 0) { anyPt = true; break; }
				if (m_view.geoOn && anyPt) v.push_back(std::wstring(L"Screen geometry on (EWA Lanczos, widened where shrunk, dithered)"));
				{
					bool anyCa = false;
					for (int i = 0; i < 60; i++) if (m_view.ca[i] != 0) { anyCa = true; break; }
					if (m_view.caOn == 1 && anyCa) v.push_back(std::wstring(L"Lens colour fringe corrected (5 x 3 zones)"));   // 2.157.0
				}
			}
			{
				std::wstring a = m_strAdapterDescription;
				const size_t i = a.find(L" (");
				if (i != std::wstring::npos) a.erase(i);
				if (!a.empty()) v.push_back(std::wstring(a));
			}
			{
				const std::wstring& c = CgCpuText();   // 2.87.5: the processor, under the graphics card
				if (!c.empty()) v.push_back(std::wstring(c));
			}
			{
				// 2.88.1: the output gamma (2.2 is Unplugged's own; with a LUT on, the LUT sets it)
				static const wchar_t* kG[] = { L"2.2", L"2.4", L"BT.1886" };
				const int og = std::clamp(m_ClipGuard.OutGamma(), 0, 2);
				if (m_bCubeLutEnabled) v.push_back(std::wstring(std::format(L"Output gamma {} (LUT)", kG[og])));   // 2.97.2: no warning
				else if (OutGammaActive()) v.push_back(std::wstring(std::format(L"Output gamma {}", kG[og])));
				else v.push_back(std::wstring(L"Output gamma 2.2"));
			}
}

// 2.113.0: the time one frame has: the film's frame time (0 if unknown)
float CDX11VideoProcessor::FrameLimitMs()
{
	if (m_rtAvgTimePerFrame > 0) return (float)(m_rtAvgTimePerFrame / 10000.0);
	return 0.0f;
}

void CDX11VideoProcessor::LoadBegin()
{
	LoadQ& q = m_loadQ[m_loadQi];
	if (q.used) {   // this slot's frame is 4 frames old: read it if the GPU is done
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {}; UINT64 a = 0, b = 0;
		if (m_pDeviceContext->GetData(q.dis, &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
			&& m_pDeviceContext->GetData(q.t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
			&& m_pDeviceContext->GetData(q.t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
			&& !d.Disjoint && d.Frequency > 0 && b >= a) {
			m_loadMsAcc += (float)((double)(b - a) * 1000.0 / (double)d.Frequency); m_loadMsN++;
		}
		q.used = false;
	}
	if (!q.dis) {
		D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
		D3D11_QUERY_DESC qt = { D3D11_QUERY_TIMESTAMP, 0 };
		if (FAILED(m_pDevice->CreateQuery(&qd, &q.dis)) || FAILED(m_pDevice->CreateQuery(&qt, &q.t0)) || FAILED(m_pDevice->CreateQuery(&qt, &q.t1))) {
			q.dis.Release(); q.t0.Release(); q.t1.Release(); return;
		}
	}
	m_pDeviceContext->Begin(q.dis);
	m_pDeviceContext->End(q.t0);
}

void CDX11VideoProcessor::LoadEnd()
{
	LoadQ& q = m_loadQ[m_loadQi];
	if (q.dis) {
		m_pDeviceContext->End(q.t1);
		m_pDeviceContext->End(q.dis);
		q.used = true;
	}
	m_loadQi = (m_loadQi + 1) % 4;
	LoadSample();
}

void CDX11VideoProcessor::LoadSample()
{
	const uint64_t now = GetTickCount64();
	if (now - m_loadTick < 1000) return;
	m_loadTick = now;
	m_loadGpu = NvGpuLoad();
	NvGpuTemp(m_loadTempC, m_loadFan);   // 2.123.0
	FILETIME fi, fk, fu;
	if (GetSystemTimes(&fi, &fk, &fu)) {
		const uint64_t idle = ((uint64_t)fi.dwHighDateTime << 32) | fi.dwLowDateTime;
		const uint64_t total = (((uint64_t)fk.dwHighDateTime << 32) | fk.dwLowDateTime) + (((uint64_t)fu.dwHighDateTime << 32) | fu.dwLowDateTime);   // kernel includes idle
		if (m_cpuTotal && total > m_cpuTotal) m_loadCpu = (int)std::clamp(100.0 - 100.0 * (double)(idle - m_cpuIdle) / (double)(total - m_cpuTotal), 0.0, 100.0);
		m_cpuIdle = idle; m_cpuTotal = total;
	}
	if (m_loadMsN > 0) { m_loadMs = m_loadMsAcc / m_loadMsN; m_loadMsAcc = 0.0f; m_loadMsN = 0; }
	const float limit = FrameLimitMs();   // 2.113.0: the film's own frame time
	if (m_pFilter && m_pFilter->m_filterState == State_Running)   // 2.118.0: the log's averages leave paused time out
		m_ClipGuard.SetLoad(m_loadGpu, m_loadCpu, m_loadMs, limit);
	// 2.113.0: Lens upscale skipping frames 3 seconds running: off for the rest of this film
	{
		const unsigned dropped = m_pFilter ? m_pFilter->m_DrawStats.m_dropped : 0;
		// 2.117.1: 3 or more frames skipped in the second, and only after 5 s of steady playing:
		// a pause, a step, a seek or a switch of the upscaler skips a few on its own.
		const bool running = m_pFilter && m_pFilter->m_filterState == State_Running;
		if (!running) m_lensRunSince = 0;
		else if (!m_lensRunSince) m_lensRunSince = now;
		const bool steady = running && m_lensRunSince && now - m_lensRunSince >= 5000;
		const bool more = steady && dropped >= m_dropLast + 3;
		m_dropLast = dropped;
		if (m_lensNN == 1 && !m_lensNNOff) {
			m_lensBad = more ? m_lensBad + 1 : 0;
			if (m_lensBad >= 3) { m_lensNNOff = true; m_lensBad = 0; DLog(L"Lens upscale: frames skipped 3 s running, off for this film"); }
		}
		else m_lensBad = 0;
	}
	std::vector<std::wstring> v; OutputDetail(v);
	std::wstring all; for (auto& x : v) { if (!all.empty()) all += L" | "; all += x; }
	m_ClipGuard.SetOutputDetail(all);
}

static const std::wstring& CgCpuText()
{
	static std::wstring s;
	static bool done = false;
	if (done) return s;
	done = true;
	wchar_t name[256] = {};
	DWORD cb = sizeof(name);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
			RRF_RT_REG_SZ, nullptr, name, &cb) != ERROR_SUCCESS) {
		return s;
	}
	std::wstring n(name);
	for (const wchar_t* cut : { L"(R)", L"(TM)", L"(tm)", L" CPU" }) {
		size_t i;
		while ((i = n.find(cut)) != std::wstring::npos) n.erase(i, wcslen(cut));
	}
	size_t at = n.find(L" @");
	if (at != std::wstring::npos) n.erase(at);
	at = n.find(L"-Core Processor");
	if (at != std::wstring::npos) {
		size_t b = n.rfind(L' ', at);
		n.erase(b == std::wstring::npos ? at : b);
	}
	at = n.find(L" Processor");
	if (at != std::wstring::npos) n.erase(at);
	while (!n.empty() && n.back() == L' ') n.pop_back();
	while (!n.empty() && n.front() == L' ') n.erase(0, 1);
	size_t sp;
	while ((sp = n.find(L"  ")) != std::wstring::npos) n.erase(sp, 1);
	DWORD len = 0, cores = 0;
	GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
	if (len) {
		std::vector<BYTE> buf(len);
		if (GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf.data(), &len)) {
			for (DWORD off = 0; off < len; ) {
				auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
				cores++;
				off += e->Size;
			}
		}
	}
	const DWORD threads = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	s = cores ? std::format(L"{}, {} cores / {} threads", n, cores, threads) : n;
	return s;
}

// 2.87.5: the whole processor's load, from GetSystemTimes, read twice a second.
static float CgCpuLoad()
{
	static ULONGLONG lastTick = 0, lastIdle = 0, lastTotal = 0;
	static float load = -1.0f;
	const ULONGLONG now = GetTickCount64();
	if (now - lastTick < 500) return load;
	lastTick = now;
	FILETIME fi, fk, fu;
	if (!GetSystemTimes(&fi, &fk, &fu)) return load;
	auto q = [](const FILETIME& f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; };
	const ULONGLONG idle = q(fi), total = q(fk) + q(fu);   // kernel time includes idle
	if (lastTotal && total > lastTotal) {
		const double dt = (double)(total - lastTotal), di = (double)(idle - lastIdle);
		load = (float)std::clamp(100.0 * (1.0 - di / dt), 0.0, 100.0);
	}
	lastIdle = idle;
	lastTotal = total;
	return load;
}

template <class CI> static std::wstring CgLookAheadText(const CI& ci)
{
	const wchar_t* who = ci.laSource == 1 ? L" (Kaleidescape)" : ci.laSource == 2 ? L" (Video Processor)" : ci.laSource == 3 ? L" (Media Player)" : L"";
	if (ci.lookAhead >= 48) return std::wstring(L"Look-ahead 48 frames") + who;   // 2.240.4
	if (ci.lookAhead >= 24) return std::wstring(L"Ultra High Performance") + who;   // 2.167.0
	if (ci.lookAhead >= 12) return std::wstring(L"High Performance") + who;
	if (ci.lookAhead > 0) return std::format(L"Look-ahead {} frames", ci.lookAhead) + who;
	return std::wstring(L"Look-ahead Off") + who;
}

static const wchar_t* const kBannerCurves[] = { L"", L"ACES", L"Reinhard", L"Hable", L"Mobius", L"BT.2390", L"ST 2094-10", L"Unplugged",
	L"GT7", L"Spline", L"GT7 Adapt", L"Dynamic & Auto", L"Identity" };

void CDX11VideoProcessor::DrawClipGuardOverlay(ID3D11Texture2D* pRenderTarget)
{
	if (m_windowRect.IsRectEmpty()) {
		return;
	}
	const SIZE rtSize = m_windowRect.Size();
	m_ClipGuard.EnsureFont(rtSize.cy);
	const int u = (int)m_ClipGuard.FontH();
	if (u <= 0) {
		return;
	}
	CD3D11Font& fM = m_ClipGuard.Font();
	CD3D11Font& fS = m_ClipGuard.FontS();
	CD3D11Font& fT = m_ClipGuard.FontT();
	CD3D11Font& fB = m_ClipGuard.FontB();
	CD3D11Font& fH = m_ClipGuard.FontHd();

	CRect video = m_videoRect;
	video.IntersectRect(video, CRect(0, 0, rtSize.cx, rtSize.cy));
	if (video.IsRectEmpty()) {
		video.SetRect(0, 0, rtSize.cx, rtSize.cy);
	}

	// The active picture: the video without its black bars (as measured).
	int actTop = (int)video.top, actBot = (int)video.bottom;
	{
		const float vh = (float)video.Height();
		// 2.88.0: the banner sits on the largest picture seen in this film (the
		// smallest top bar): credits and dark scenes no longer move it.
		if (m_bnVideo != video) { m_bnVideo = video; m_bnTopFrac = -1.0f; }
		{
			const float f = m_ClipGuard.StableTopBarFrac();
			if (m_ClipGuard.StableBarsValid() && (m_bnTopFrac < 0.0f || f < m_bnTopFrac)) m_bnTopFrac = f;
			// 2.128.6: a full-frame picture (a source's menu before the film) kept the banner at the
			// top of the screen for the whole film. A bigger top bar that holds for 10 s now moves
			// it down onto the picture.
			const ULONGLONG now = GetTickCount64();
			if (m_ClipGuard.StableBarsValid() && m_bnTopFrac >= 0.0f && f > m_bnTopFrac + 0.01f) {
				if (m_bnCandSince == 0 || std::abs(f - m_bnCand) > 0.01f) { m_bnCand = f; m_bnCandSince = now; }
				else if (now - m_bnCandSince >= 10000) { m_bnTopFrac = f; m_bnCandSince = 0; }
			} else {
				m_bnCandSince = 0;
			}
		}
		actTop += (int)(std::max(0.0f, m_bnTopFrac) * vh);
		actBot -= (int)(m_ClipGuard.StableBottomBarFrac() * vh);
		if (actBot - actTop < u * 6) {
			actTop = (int)video.top;
			actBot = (int)video.bottom;
		}
	}

	CComPtr<ID3D11RenderTargetView> pRTV;
	if (FAILED(m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRTV))) {
		return;
	}

	// Colours (premultiplied for the see-through ones).
	auto pm = [](int a, int r, int g, int b) { return D3DCOLOR_ARGB(a, r * a / 255, g * a / 255, b * a / 255); };
	// The Unplugged menu's palette: near-black panel, orange accent, off-white text.
	// 2.120.0: the Media Player's theme (its view block) sets the panel, card, rules and
	// accent; warnings keep their own colour so they stand out in every theme.
	const bool themed = m_view.themeOn == 1;
	auto rgbOf = [](int32_t c) { return D3DCOLOR_XRGB((c >> 16) & 255, (c >> 8) & 255, c & 255); };
	const D3DCOLOR cPanel = themed ? pm(240, (m_view.themeBg >> 16) & 255, (m_view.themeBg >> 8) & 255, m_view.themeBg & 255) : pm(240, 12, 14, 14);
	const D3DCOLOR cEdge = D3DCOLOR_XRGB(150, 150, 150);
	const D3DCOLOR cRule = themed ? rgbOf(m_view.themeDim) : D3DCOLOR_XRGB(48, 50, 52);
	const D3DCOLOR cSelBar = themed ? rgbOf(m_view.themeCard) : D3DCOLOR_XRGB(33, 35, 37);
	const D3DCOLOR cText = D3DCOLOR_XRGB(226, 226, 226), cTextSel = D3DCOLOR_XRGB(242, 242, 242);
	const D3DCOLOR cDim = D3DCOLOR_XRGB(128, 128, 128), cSub = themed ? rgbOf(m_view.themeGrey) : D3DCOLOR_XRGB(176, 176, 176), cTitle = D3DCOLOR_XRGB(242, 242, 242);
	const D3DCOLOR cOrange = D3DCOLOR_XRGB(245, 97, 26), cKnob = D3DCOLOR_XRGB(255, 147, 71), cInk = D3DCOLOR_XRGB(10, 10, 10);   // warnings
	const D3DCOLOR cAccent = themed ? rgbOf(m_view.themeHi) : cOrange;   // 2.120.0: headings, lines, arrows
	const D3DCOLOR cKeyCap = cSelBar, cKeyEdge = D3DCOLOR_XRGB(96, 98, 100), cKeyText = D3DCOLOR_XRGB(242, 242, 242);
	const D3DCOLOR cWhite = D3DCOLOR_XRGB(255, 255, 255);
	const D3DCOLOR cYellowB = D3DCOLOR_XRGB(240, 200, 30);   // 2.103.0: the source-clipping badge

	auto fill = [&](int x0, int y0, int x1, int y1, D3DCOLOR c) {
		if (x1 <= x0 || y1 <= y0) return;
		m_ClipGuardRect.Set({ x0, y0, x1, y1 }, rtSize, c);
		m_ClipGuardRect.Draw(pRTV, rtSize);
	};
	// Inset of a rounded rectangle's edge on scanline j (0 = top) of r rows.
	auto inset = [](int j, int r) {
		const float dy = (float)r - (float)j - 0.5f;
		return (int)std::lround((float)r - std::sqrt(std::max(0.0f, (float)(r * r) - dy * dy)));
	};
	auto fillRound = [&](int x0, int y0, int x1, int y1, int r, D3DCOLOR c) {
		r = std::min(r, std::min((x1 - x0) / 2, (y1 - y0) / 2));
		for (int j = 0; j < r; j++) {
			const int d = inset(j, r);
			fill(x0 + d, y0 + j, x1 - d, y0 + j + 1, c);
			fill(x0 + d, y1 - j - 1, x1 - d, y1 - j, c);
		}
		fill(x0, y0 + r, x1, y1 - r, c);
	};
	// A rounded outline t pixels wide, drawn without covering the inside.
	auto edgeRound = [&](int x0, int y0, int x1, int y1, int r, int t, D3DCOLOR c) {
		r = std::min(r, std::min((x1 - x0) / 2, (y1 - y0) / 2));
		const int ri = std::max(0, r - t);
		for (int j = 0; j < r; j++) {
			const int d = inset(j, r);
			int a, b;
			if (j < t) { a = x0 + d; b = x1 - d; }
			else { a = x0 + d; b = x0 + t + inset(j - t, ri); }
			for (int k = 0; k < 2; k++) {
				const int yy = k ? (y1 - j - 1) : (y0 + j);
				if (j < t) fill(a, yy, b, yy + 1, c);
				else { fill(a, yy, b, yy + 1, c); fill(x1 - (b - x0), yy, x1 - (a - x0), yy + 1, c); }
			}
		}
		fill(x0, y0 + r, x0 + t, y1 - r, c);
		fill(x1 - t, y0 + r, x1, y1 - r, c);
	};
	auto width = [](CD3D11Font& f, const std::wstring& s) {
		SIZE sz = {};
		f.GetTextExtent(s.c_str(), &sz);
		return (int)sz.cx;
	};
	auto text = [&](CD3D11Font& f, int x, int y, D3DCOLOR c, const std::wstring& s) {
		f.Draw2DText(pRTV, rtSize, (float)x, (float)y, c, s.c_str());
	};
	// Settings rows: values off-white, Off and hints grey. Readout lines: what
	// is active in the lighter orange, notes in orange, the cost line grey.
	auto rowColor = [&](int st, bool sel) {
		if (st == 3 || st == 2) return cDim;
		return sel ? cTextSel : cText;
	};
	auto lineColor = [&](int st) {
		if (st == 3) return cOrange;
		if (st == 2) return cDim;
		if (st == 1) return cKnob;
		return cText;
	};
	auto ndcX = [&](float x) { return x * 2.0f / rtSize.cx - 1.0f; };
	auto ndcY = [&](float y) { return 1.0f - y * 2.0f / rtSize.cy; };
	// A right-pointing triangle sz pixels high (the menu's section arrow).
	auto tri = [&](int x, int y, int sz, D3DCOLOR c) {
		const float l = (float)x, t = (float)y, b = (float)(y + sz), rr = (float)x + 0.7f * (float)sz, m = (float)y + 0.5f * (float)sz;
		m_ClipGuardQuad.Set(ndcX(l), ndcY(t), ndcX(rr), ndcY(m), ndcX(rr), ndcY(m), ndcX(l), ndcY(b), c);
		m_ClipGuardQuad.Draw(pRTV, rtSize);
	};
	// 2.95.0: the ClipBee logo (a bee in a yellow honeycomb cell with a white edge), drawn with
	// quads; sz is its height.
	auto quad = [&](float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4, D3DCOLOR c) {
		m_ClipGuardQuad.Set(ndcX(x1), ndcY(y1), ndcX(x2), ndcY(y2), ndcX(x3), ndcY(y3), ndcX(x4), ndcY(y4), c);
		m_ClipGuardQuad.Draw(pRTV, rtSize);
	};
	auto hexagon = [&](float cx, float cy, float R, D3DCOLOR c) {
		const float w = 0.866f * R, h = 0.5f * R;
		quad(cx - w, cy - h, cx, cy - R, cx + w, cy - h, cx + w, cy - h, c);
		quad(cx - w, cy - h, cx + w, cy - h, cx + w, cy + h, cx - w, cy + h, c);
		quad(cx - w, cy + h, cx + w, cy + h, cx, cy + R, cx, cy + R, c);
	};
	auto bee = [&](int x, int y, int sz) {
		const D3DCOLOR yel = D3DCOLOR_XRGB(255, 198, 26), blk = D3DCOLOR_XRGB(21, 20, 23);
		const float R = sz * 0.5f, cx = x + 0.866f * R, cy = y + R;
		hexagon(cx, cy, R, cWhite);
		hexagon(cx, cy, R * 0.82f, yel);
		// wings: white diamonds up left and right
		quad(cx - R * 0.62f, cy - R * 0.30f, cx - R * 0.30f, cy - R * 0.52f, cx - R * 0.06f, cy - R * 0.30f, cx - R * 0.30f, cy - R * 0.10f, cWhite);
		quad(cx + R * 0.06f, cy - R * 0.30f, cx + R * 0.30f, cy - R * 0.52f, cx + R * 0.62f, cy - R * 0.30f, cx + R * 0.30f, cy - R * 0.10f, cWhite);
		// body: a black capsule with two yellow stripes, and the head
		const float bw = R * 0.30f;
		quad(cx - bw, cy - R * 0.10f, cx + bw, cy - R * 0.10f, cx + bw, cy + R * 0.40f, cx - bw, cy + R * 0.40f, blk);
		quad(cx - bw, cy + R * 0.40f, cx + bw, cy + R * 0.40f, cx, cy + R * 0.68f, cx, cy + R * 0.68f, blk);
		quad(cx - bw, cy - R * 0.10f, cx, cy - R * 0.22f, cx + bw, cy - R * 0.10f, cx + bw, cy - R * 0.10f, blk);
		quad(cx - bw, cy + R * 0.04f, cx + bw, cy + R * 0.04f, cx + bw, cy + R * 0.12f, cx - bw, cy + R * 0.12f, yel);
		quad(cx - bw, cy + R * 0.22f, cx + bw, cy + R * 0.22f, cx + bw, cy + R * 0.30f, cx - bw, cy + R * 0.30f, yel);
		quad(cx, cy - R * 0.44f, cx + R * 0.13f, cy - R * 0.31f, cx, cy - R * 0.18f, cx - R * 0.13f, cy - R * 0.31f, blk);
		return x + (int)(1.732f * R + 0.5f);
	};
	auto ksMark = [&](int x, int y, int h) {
		static const float kT[20][9] = {
			{0.4646f,0.0000f,0.4646f,0.1956f,0.6325f,0.0978f,0,88,144},
			{0.1900f,0.1345f,0.1900f,0.3301f,0.0208f,0.2323f,0,88,144},
			{0.2316f,0.1345f,0.2316f,0.3287f,0.4008f,0.2316f,0,88,144},
			{0.6546f,0.1345f,0.6546f,0.3287f,0.4854f,0.2316f,105,154,197},
			{0.6963f,0.1345f,0.6963f,0.3301f,0.8655f,0.2323f,0,88,144},
			{0.0000f,0.2691f,0.0000f,0.4632f,0.1692f,0.3662f,105,154,197},
			{0.4216f,0.2691f,0.4216f,0.4632f,0.2538f,0.3662f,253,185,36},
			{0.4646f,0.2691f,0.4646f,0.4632f,0.6325f,0.3662f,105,154,197},
			{0.8863f,0.2691f,0.8863f,0.4632f,0.7171f,0.3662f,0,88,144},
			{0.1900f,0.4022f,0.1900f,0.5978f,0.0222f,0.5000f,0,88,144},
			{0.2316f,0.4022f,0.2316f,0.5978f,0.4008f,0.5000f,0,88,144},
			{0.0000f,0.5368f,0.0000f,0.7309f,0.1692f,0.6338f,253,185,36},
			{0.4216f,0.5368f,0.4216f,0.7309f,0.2538f,0.6338f,105,154,197},
			{0.4646f,0.5368f,0.4646f,0.7309f,0.6325f,0.6338f,105,154,197},
			{0.8863f,0.5368f,0.8863f,0.7309f,0.7171f,0.6338f,0,88,144},
			{0.1900f,0.6699f,0.1900f,0.8655f,0.0208f,0.7677f,105,154,197},
			{0.6963f,0.6699f,0.6963f,0.8655f,0.8655f,0.7677f,253,185,36},
			{0.6546f,0.6713f,0.6546f,0.8655f,0.4854f,0.7684f,0,88,144},
			{0.4216f,0.8044f,0.4216f,1.0000f,0.2538f,0.9022f,105,154,197},
			{0.4646f,0.8044f,0.4646f,1.0000f,0.6325f,0.9022f,105,154,197}
		};
		for (const auto& t : kT) {
			const D3DCOLOR c = D3DCOLOR_XRGB((int)t[6], (int)t[7], (int)t[8]);
			quad(x + t[0] * h, y + t[1] * h, x + t[2] * h, y + t[3] * h, x + t[4] * h, y + t[5] * h, x + t[4] * h, y + t[5] * h, c);
		}
		return x + (int)(0.8863f * h + 0.5f);
	};
	// ClipGuard's shield (as on the player's top bar), h high: blue to cyan, a dark peak line, a white clip.
	auto cgShield = [&](int x, int y, int h) {
		const float k = h / 48.0f;
		auto X = [&](float v) { return x + v * k; };
		auto Y = [&](float v) { return y + v * k; };
		std::vector<std::pair<float, float>> P = { { 24.f, 3.f }, { 42.f, 9.f }, { 42.f, 23.f } };
		auto bez = [&](float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3) {
			for (int i = 1; i <= 10; i++) {
				const float t = i / 10.0f, m = 1 - t;
				P.push_back({ m * m * m * x0 + 3 * m * m * t * x1 + 3 * m * t * t * x2 + t * t * t * x3, m * m * m * y0 + 3 * m * m * t * y1 + 3 * m * t * t * y2 + t * t * t * y3 });
			}
		};
		bez(42, 23, 42, 34, 34, 41, 24, 45);
		bez(24, 45, 14, 41, 6, 34, 6, 23);
		P.push_back({ 6.f, 9.f });
		P.push_back({ 24.f, 3.f });
		auto grad = [](float px, float py) {
			const float t = std::min(1.0f, std::max(0.0f, (px + py) / 90.0f));
			return D3DCOLOR_XRGB((int)(92 + (56 - 92) * t), (int)(155 + (214 - 155) * t), (int)(255 + (224 - 255) * t));
		};
		for (size_t i = 0; i + 1 < P.size(); i++) {
			const float mx = (P[i].first + P[i + 1].first + 24) / 3, my = (P[i].second + P[i + 1].second + 24) / 3;
			quad(X(24), Y(24), X(P[i].first), Y(P[i].second), X(P[i + 1].first), Y(P[i + 1].second), X(P[i + 1].first), Y(P[i + 1].second), grad(mx, my));
		}
		auto segQ = [&](float x1, float y1, float x2, float y2, float w, D3DCOLOR c) {
			const float dx = x2 - x1, dy = y2 - y1, l = std::max(0.001f, std::sqrt(dx * dx + dy * dy));
			const float nx = -dy / l * w / 2, ny = dx / l * w / 2;
			quad(X(x1) + nx * k, Y(y1) + ny * k, X(x2) + nx * k, Y(y2) + ny * k, X(x2) - nx * k, Y(y2) - ny * k, X(x1) - nx * k, Y(y1) - ny * k, c);
		};
		const float L[7][2] = { { 11, 31 }, { 17, 22 }, { 21, 27 }, { 26, 14 }, { 30, 14 }, { 33, 22 }, { 37, 18 } };
		for (int i = 0; i < 6; i++) segQ(L[i][0], L[i][1], L[i + 1][0], L[i + 1][1], 3.4f, D3DCOLOR_XRGB(11, 16, 32));
		segQ(24.2f, 14, 31.8f, 14, 3.4f, cWhite);
		return x + (int)(48 * k * 0.92f);
	};
	// A section heading: arrow and bold capitals in orange. Returns its right edge.
	auto heading = [&](int x, int y, const std::wstring& s) {
		const int sz = u * 3 / 5;
		tri(x, y + u / 8, sz, cAccent);
		text(fH, x + sz, y, cAccent, s);
		return x + sz + width(fH, s);
	};

	// ---- info banner (F6) ---------------------------------------------------------
	// Along the top of the picture: large badges for the essentials on the left,
	// live status badges on the right, and below them one column per group
	// with every detail, in the Unplugged menu's look. kind: 0 = normal, 1 = active, 2 = worth a look.
	if (m_ClipGuard.InfoVisible()) {
		struct InfoItem { std::wstring t; int k; };
		struct InfoGroup { std::wstring name; std::vector<InfoItem> items; std::vector<std::wstring> wide; };   // wide: the widest lines it can show, so the column keeps one width
		struct InfoBadge { std::wstring t; bool hot; std::wstring wide; bool yellow = false; };   // 2.103.0: yellow: source clipping   // wide: widest text it can show, so it keeps one width
		std::vector<InfoGroup> groups;
		std::vector<InfoBadge> left, right;
		bool hasTitle = false;   // 2.262.0: left[0] is the film's title
		std::wstring cpSize, cpHdr, cpRate;   // 2.263.0: the Cockpit tiles' headlines (the size, HDR type and rate badges' texts)
		std::vector<InfoItem> playback;   // 2.155.2: drawn rate, frame lock, RIFE, ClipBit, load: under HDR

		const bool bHDRsrc = SourceIsHDR();
		const bool bPQsrc = m_decExFmt.VideoTransferFunction == MFVideoTransFunc_2084;
		const bool bHLGsrc = m_decExFmt.VideoTransferFunction == MFVideoTransFunc_HLG;
		const double fpsIn = m_pFilter->m_DrawStats.GetAverageFps();
		const double fpsOut = m_pFilter->m_DrawStats.GetAverageFps();
		const wchar_t scan = (m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE) ? L'i' : L'p';
		LPCSTR fx[6] = {};
		const bool bYUV = m_srcParams.CSType == CS_YUV;
		if (bYUV) {
			GetExtendedFormatString(fx, m_srcExFmt, m_srcParams.CSType);
		}
		auto fxStr = [&](int i) { return (bYUV && fx[i]) ? A2WStr(fx[i]) : std::wstring(); };
		// Bit depth: P010, P210, Y210 and Y410 hold 10 bits in a 16-bit container.
		int srcBits = m_srcParams.CDepth;
		if (m_srcParams.str) {
			const std::wstring_view fn(m_srcParams.str);
			if (fn == L"P010" || fn == L"P210" || fn == L"Y210" || fn == L"Y410") srcBits = 10;
		}

		// Badges on the left: size class, HDR type, frame rate, primaries, bit depth.
		{
			const UINT w = m_srcRectWidth, h = m_srcRectHeight;
			left.push_back({ (w >= 3800 || h >= 2100) ? L"4K" : (w >= 2500 || h >= 1400) ? L"1440p" : (w >= 1900 || h >= 1000) ? L"1080p"
				: (w >= 1200 || h >= 700) ? L"720p" : L"SD", false });
			left.push_back({ m_Dovi.bValid ? L"DOLBY VISION" : bPQsrc ? L"HDR10" : bHLGsrc ? L"HLG" : L"SDR", bHDRsrc });
			cpSize = left[0].t; cpHdr = left[1].t;   // 2.263.0
			// 2.88.0: the film's nominal rate (the measured one moved 23.974-23.978 and
			// the badges beside it with it); SOURCE keeps the measured rate.
			// 2.116.0: the rate the file declares (frame duration), when it has one; the measured
			// arrival rate wobbled 23.95-24.06 and the badge with it.
			const double fpsNom = m_rtAvgTimePerFrame > 0 ? 10000000.0 / (double)m_rtAvgTimePerFrame : fpsIn;
			if (fpsNom > 1.0) {
				static const double kRates[] = { 23.976, 24.0, 25.0, 29.97, 30.0, 47.952, 48.0, 50.0, 59.94, 60.0, 100.0, 119.88, 120.0 };
				std::wstring fr = std::format(L"{:.2f}", fpsNom);
				for (const double r : kRates) {
					if (std::abs(fpsNom - r) < 0.011) {
						fr = (r == std::floor(r)) ? std::format(L"{}", (int)r) : std::format(L"{:.3f}", r);
						if (r == 29.97 || r == 59.94) fr = std::format(L"{:.2f}", r);
						break;
					}
				}
				left.push_back({ fr + scan, false, L"00.000p" });
				cpRate = fr + scan;   // 2.263.0
			}
			// 2.59.0: Dolby Vision is rebuilt in BT.2020 (Profile 5 files say BT.709)
			if (m_Dovi.bValid) left.push_back({ L"BT.2020", false });
			else if (!fxStr(4).empty()) left.push_back({ fxStr(4), false });
			if (srcBits > 0) left.push_back({ std::format(L"{}-bit", srcBits), false });
		}

		{
			std::vector<std::wstring> ks = m_ClipGuard.KscapeLines();
			const wchar_t* head = L"KALEIDESCAPE";
			if (ks.empty()) { ks = m_ClipGuard.FileLines(); head = L"FILE"; }   // 2.86.0: a film's file details
			if (!ks.empty()) {
				if (!ks[0].empty()) {
					std::wstring t = ks[0];
					if (t.size() > 40) t = t.substr(0, 37) + L"...";
					left.insert(left.begin(), InfoBadge{ t, false, L"" });
					hasTitle = true;   // 2.262.0: the Cockpit shows it as the title, not as a badge
				}
				InfoGroup k{ head, {} };
				for (size_t i = 1; i < ks.size(); i++) if (!ks[i].empty()) k.items.push_back({ ks[i], 0 });
				if (!k.items.empty()) groups.push_back(k);
			}
		}

		// SOURCE
		{
			InfoGroup g{ L"SOURCE", {} };
			// 2.68.0 (Player): where the picture comes from.
			{
				const int src = m_ClipGuard.GetInfo().laSource;
				if (src == 2) g.items.push_back({ L"Capture", 0 });
				else if (src == 3) g.items.push_back({ L"File", 0 });
			}
			g.items.push_back({ fpsIn > 1.0 ? std::format(L"{} x {}, {:.3f} fps in", m_srcRectWidth, m_srcRectHeight, fpsIn)
				: std::format(L"{} x {}", m_srcRectWidth, m_srcRectHeight), 0 });
			if (m_srcParams.str) {
				std::wstring f = m_srcParams.str;
				if (srcBits > 0 && bYUV) {
					f += std::format(L" {}-bit {}", srcBits,
						m_srcParams.Subsampling == 420 ? L"4:2:0" : m_srcParams.Subsampling == 422 ? L"4:2:2" : L"4:4:4");
				}
				g.items.push_back({ f, 0 });
			}
			if (m_Dovi.bValid) {
				g.items.push_back({ std::wstring(L"Dolby Vision, range ") + (m_srcExFmt.NominalRange == DXVA2_NominalRange_0_255 ? L"Full" : L"Limited"), 1 });   // 2.92.0: and its range
			} else if (bYUV) {
				std::wstring mx = fxStr(2).empty() ? std::wstring() : L"Matrix " + fxStr(2);
				// 2.92.0: Full / Limited, from the range the renderer uses (after its own check)
				mx += (mx.empty() ? L"Range " : L", range ") + std::wstring(m_srcExFmt.NominalRange == DXVA2_NominalRange_0_255 ? L"Full" : L"Limited");
				// 2.58.0: what the range check found for a file labelled full range
				if (m_rangeCheck == 1) mx += L" (checking)";
				else if (m_rangeCheck == 2) mx += L" (file said 0-255)";
				else if (m_rangeCheck == 3) mx += L" (checked)";
				if (!mx.empty()) g.items.push_back({ mx, 0 });
				// 2.128.2: SDR brightness curves (BT.709, BT.601, sRGB, gamma) show as "SDR"; PQ and HLG
				// keep their names.
				if (!fxStr(5).empty()) {
					const std::wstring tf = fxStr(5);
					const bool hdrTf = tf.find(L"2084") != std::wstring::npos || tf.find(L"PQ") != std::wstring::npos
						|| tf.find(L"HLG") != std::wstring::npos || tf.find(L"B67") != std::wstring::npos;
					g.items.push_back({ hdrTf ? L"Transfer " + tf : std::wstring(L"Transfer SDR"), 0 });
				}
			}
			// The picture inside the black bars, as its aspect ratio (measured on
			// the grid, so snapped to the usual ratios when within 1.5%).
			{
				float wf = 1.0f, hf = 1.0f;
				if (m_ClipGuard.PictureArea(wf, hf) && hf > 0.01f && m_srcRectHeight) {
					double ar = ((double)m_srcRectWidth * wf) / ((double)m_srcRectHeight * hf);
					static const double usual[] = { 1.33, 1.37, 1.66, 1.78, 1.85, 1.90, 2.00, 2.20, 2.35, 2.39, 2.76 };
					double best = ar;
					double bestD = 0.015;
					for (const double v : usual) {
						const double dd = fabs(ar / v - 1.0);
						if (dd < bestD) { bestD = dd; best = v; }
					}
					g.items.push_back({ std::format(L"Picture area {:.2f}:1", best), 0 });
				}
			}
			// 2.43.2: how colour (chroma) is upscaled (2.92.0: moved here from PROCESS)
			{
				static const wchar_t* kChroma[CHROMA_COUNT] = { L"Nearest", L"Bilinear", L"Catmull-Rom", L"KrigBilateral", L"JointBilateral", L"CfL" };
				const int sub = m_srcParams.Subsampling;
				std::wstring c;
				if (m_D3D11VP.IsReady()) c = L"Chroma by D3D11 VP";
				else if (m_cgFailed) c = L"Chroma JointBilateral / CfL failed: Catmull-Rom";   // 2.111.0
				else if (sub == 444 || sub == 0) c = L"Chroma 4:4:4, none needed";
				else c = std::format(L"Chroma {} {}", kChroma[std::clamp(m_iChromaScaling, 0, CHROMA_COUNT - 1)], sub == 420 ? L"4:2:0" : L"4:2:2");
				if (m_iNeuralBanner == 1 || m_iNeuralBanner == 11) c += L" + Krig 2x";
				g.items.push_back({ c, 0 });
			}
			groups.push_back(g);
		}
		// HDR metadata (ST 2086 as the renderer read it from the file)
		if (bHDRsrc) {
			InfoGroup g{ L"HDR", {} };
			// 2.57.0: the Dolby Vision in the file, and whether the renderer uses it.
			if (m_doviSeenProfile) {
				const int pr = m_doviSeenProfile;
				std::wstring dvs = std::format(L"Dolby Vision P{}", pr);
				if (pr == 7) dvs += m_doviSeenFel ? L" FEL" : L" MEL";
				if (m_doviFromTunnel) dvs = L"Dolby Vision (HDMI, TV-led)";   // 2.122.0: from the capture's tunnel
				const bool used = m_Dovi.bValid;
				const wchar_t* why = L"Not Used";
				if (used) why = (pr == 7 && m_Dovi.bFel) ? L"FEL Composed" : L"Used";
				else if (!m_bHdrPreferDoVi) why = L"Off, HDR10 Used";
				const bool baseByDesign = !used && m_bHdrPreferDoVi && ((pr == 7 && m_doviSeenFel) || pr == 4);
				if (baseByDesign) why = L"HDR10 Base Used";
				// 2.68.0: the HDR10 base for FEL / P4 is how it plays (not an error); the
				// marker is only for Dolby Vision that should have been used and was not.
				g.items.push_back({ dvs + L": " + why, (used || baseByDesign || !m_bHdrPreferDoVi) ? 0 : 2 });
				// 2.87.0 (Test only): how the enhancement layer is doing
				if (pr == 7 && m_doviSeenFel && m_ClipGuard.Fel()) {
					std::wstring st;
					if (!m_felRing) st = L"FEL: waiting for the engine";
					else if (m_felRing->state == -1) st = L"FEL: no EL decoder (LAV version)";
					else if (m_felRing->state == 0) st = L"FEL: no EL in the file yet";
					else st = std::format(L"FEL: {} frames added, {} missed, {}", m_felHits, m_felMiss, m_felUpOk ? L"Annex B filter" : L"bilinear");   // 2.133.0
					if (m_felRing && m_felRing->errors) st += std::format(L", {} EL errors", (long)m_felRing->errors);
					if (m_felRing && m_felRing->wrongFormat) st += std::format(L", {} not 10-bit", (long)m_felRing->wrongFormat);
					g.items.push_back({ st, (m_Dovi.bValid && m_Dovi.bFel) ? 0 : 2 });
				}
			}
			// 2.58.0: what the file says (Dolby Vision's own figures when it is used),
			// whether or not the tone mapping reads it.
			UINT cll = m_hdr10Cll ? m_hdr10Cll : m_bnCll, fall = m_hdr10Fall ? m_hdr10Fall : m_bnFall;
			UINT mmax = m_hdr10Mmax ? m_hdr10Mmax : m_bnMmax, mmin = m_hdr10Mmax ? m_hdr10Mmin : m_bnMmin;
			if (m_Dovi.bValid) {
				if (m_DoviMaxContentLightLevel) cll = m_DoviMaxContentLightLevel;
				if (m_DoviMaxFrameAverageLightLevel) fall = m_DoviMaxFrameAverageLightLevel;
				if (m_DoviMaxMasteringLuminance) { mmax = m_DoviMaxMasteringLuminance; mmin = m_DoviMinMasteringLuminance; }
			}
			if (cll) g.items.push_back({ std::format(L"MaxCLL {}", cll), 0 });
			if (fall) g.items.push_back({ std::format(L"MaxFALL {}", fall), 0 });
			if (mmax) g.items.push_back({ std::format(L"Master {:.4f} - {} nits", (double)mmin / 10000.0, mmax), 0 });
			if (m_Dovi.bValid && m_DoviExtensionMetadata.L1.present)
				g.items.push_back({ std::format(L"Scene max {} nits (Dolby Vision)", (UINT)m_DoviExtensionMetadata.L1.max_pq), 0 });
			if (g.items.empty()) {
				// 2.70.0: a capture card never passes the HDR figures on; that is normal, not
				// an error. The picture is measured every frame, and the Title peak stands in
				// for the signal's peak.
				if (m_ClipGuard.GetInfo().laSource == 2) {
					g.items.push_back({ L"Not sent with capture (normal)", 0 });
					g.items.push_back({ L"Measured every frame: scene peak and average", 0 });
					g.items.push_back({ std::format(L"Signal peak: {:.0f} nits (Title peak)", std::clamp(m_fHdrTitlePeakNits, 100.0f, 4000.0f)), 0 });
				} else {
					g.items.push_back({ L"None received", 2 });
				}
			}
			groups.push_back(g);
		}
		// 2.92.0: PROCESS and UNPLUGGED are no longer shown (chroma moved to SOURCE; the
		// scene nits stay as the badge on the right)
		// OUTPUT: the display line of the statistics, the adapter, the drawn rate.
		{
			InfoGroup g{ L"OUTPUT", {} };
			std::wstring d = m_strStatsDispInfo;
			auto cut = [&](const wchar_t* what) {
				const size_t i = d.find(what);
				if (i != std::wstring::npos) d.erase(i, wcslen(what));
				return i != std::wstring::npos;
			};
			cut(L"\nDisplay: ");
			std::wstring color;
			{
				const size_t i = d.find(L"\n  Color: ");
				if (i != std::wstring::npos) { color = d.substr(i + 10); d.erase(i); }
			}
			cut(L" Primary");
			const bool exclusive = cut(L" exclusive");
			cut(L" windowed");
			if (!d.empty()) g.items.push_back({ d, 0 });
			// 2.92.0: Full / Limited as the graphics card sends it (read from the NVIDIA driver by the player)
			{
				const int orng = m_ClipGuard.OutRange();
				if (!color.empty() && orng) color += orng == 1 ? L" Full" : L" Limited";
			}
			if (!color.empty()) g.items.push_back({ color, 0 });
			// 2.43.2: the colour space the picture is sent in
			{
				const bool pq = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
				const bool src2020 = (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) || m_Dovi.bValid;   // Dolby Vision is rebuilt in BT.2020
				const wchar_t* gm = Gamut2020Step() ? L"Gamut BT.2020, BT.709 converted"
					: (pq || (src2020 && m_iOutputGamut == 1)) ? L"Gamut BT.2020"
					: L"Gamut BT.709";
				g.items.push_back({ gm, 0 });
				if (m_bGamutMapOn) g.items.push_back({ L"Gamut mapped to the projector's primaries", 0 });   // 2.154.0
			}
			// 2.92.0: the skipped frames (from SYNC, which is no longer shown) beside the drawn rate
			{
				const unsigned skippedAll = m_pFilter->m_DrawStats.m_dropped + m_RenderStats.dropped2;
				const unsigned skipped = skippedAll > m_SkipBase ? skippedAll - m_SkipBase : 0;   // not those of the first 10 s
				if (fpsOut > 1.0) playback.push_back({ std::format(L"{:.3f} fps drawn, {} skipped", fpsOut, skipped), skipped ? 2 : 0 });
				else playback.push_back({ std::format(L"{} skipped", skipped), skipped ? 2 : 0 });
			}
			// 2.136.0: frame lock (file playback)
			if (m_flUsed && m_flPeriod > 0) {
				LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
				playback.push_back({ std::format(L"Frame lock: refresh {:.3f} ms, {} holds, {} shifts", (double)m_flPeriod * 1000.0 / (double)fq.QuadPart, m_flHolds, m_flShifts), 0 });
			}
			// 2.141.0 (test): RIFE 24p -> 48p
			if (m_view.magic == 0x56574543 && m_view.rife >= 1) {
				if (!m_rife.Ready()) playback.push_back({ m_rifeTried ? L"RIFE 48p: off (see log)" : L"RIFE 48p: waiting (23.976 film at 47.952 Hz, frame lock)", 2 });
				else playback.push_back({ std::format(L"RIFE 48p {}%: {} made, {} not shown, GPU {:.1f} ms", std::min(m_view.rife, 100), m_rifeMade, m_rifeNot, m_rife.LastMs()), m_rifeNot ? 2 : 0 });
			}
			// 2.109.0: ClipBit (Detail and Grain for low-bitrate 4K films)
			if (m_view.magic == 0x56574543 && m_view.cbMode > 0) {
				const std::wstring rate = m_view.cbKbps > 0 ? std::format(L"{:.1f} Mbps", m_view.cbKbps / 1000.0) : std::wstring(L"bitrate unknown");
				if (m_view.cbState > 0 && !m_pPSBitrate) playback.push_back({ L"ClipBit: shader failed", 2 });
				else if (m_view.cbState > 0) playback.push_back({ std::format(L"ClipBit on{}: detail {}, grain {} ({})", m_view.cbState == 2 ? L" for this film" : L"", m_view.detail, m_view.grain, rate), 0 });
				else playback.push_back({ std::format(L"ClipBit off ({})", rate), 0 });
			}
			// 2.112.0: the load: GPU %, CPU %, GPU time per frame against the frame's time.
			// (The lens, scaling, screen geometry, graphics card, processor and output gamma
			// lines moved to the log's "# output:" line.)
			{
				const float limit = FrameLimitMs();   // 2.113.0: the film's frame time, not the drawn rate
				std::wstring t = m_loadGpu >= 0 ? std::format(L"GPU {}%", m_loadGpu) : std::wstring(L"GPU -");
				t += m_loadCpu >= 0 ? std::format(L" \u00b7 CPU {}%", m_loadCpu) : std::wstring(L" \u00b7 CPU -");
				if (m_loadMs >= 0.0f) t += limit > 0.0f ? std::format(L" \u00b7 render {:.1f} ms of {:.1f}", m_loadMs, limit) : std::format(L" \u00b7 render {:.1f} ms", m_loadMs);
				const bool hot = m_loadGpu > 85 || (limit > 0.0f && m_loadMs > limit * 0.8f);
				playback.push_back({ t, hot ? 2 : 0 });
				// 2.123.0: the graphics card's temperature and fan speed
				if (m_loadTempC >= 0)
					playback.push_back({ m_loadFan >= 0 ? std::format(L"GPU {} \u00b0C, fan {}%", m_loadTempC, m_loadFan) : std::format(L"GPU {} \u00b0C", m_loadTempC), 0 });
				// 2.125.0: Video Processor's capture-to-display time in this PC
				if (LatencyLive()) {
					playback.push_back({ std::format(L"Latency {:.0f} ms in this PC", m_latTotalMs), 0 });
					playback.push_back({ std::format(L"capture {:.0f} \u00b7 queue {:.0f} \u00b7 wait {:.0f} \u00b7 draw {:.0f}", m_latCapMs, m_latFwdMs, m_latWaitMs, m_latDrawMs), 0 });
				}
				if (m_lensNNOff) playback.push_back({ L"Lens upscale off for this film: frames were skipped", 2 });   // 2.113.0
			}
			// 2.115.0: the scaling path: sizes, then each step (yellow when one fell back)
			if (m_scaleW1 > 0 && m_scaleW2 > 0) {
				g.items.push_back({ std::format(L"Scale {}x{} > {}x{}", m_scaleW1, m_scaleH1, m_scaleW2, m_scaleH2), 0 });
				std::wstring p;
				for (const auto& s : m_scaleSteps) { if (!p.empty()) p += L" > "; p += s; }
				const bool fell = m_iRavuBanner == 3 || m_iSsimdBanner == 3 || m_iNeuralBanner == 3 || m_iNeuralBanner == 13 || m_iSsrBanner == 3;
				if (!p.empty()) g.items.push_back({ p, fell ? 2 : 0 });
				if (m_iRavuBanner == 3) g.items.push_back({ L"RAVU-Zoom-AR failed: standard upscaler", 2 });
				if (m_iSsimdBanner == 3) g.items.push_back({ L"SSimDownscaler failed: standard downscaler", 2 });
			}
			// 2.44.4: "filled" when the player asked for a few pixels less than its
			// full-screen window and the video fills it; otherwise what the player
			// window is, when the video is smaller than it.
			if (g_cgFilled)
				g.items.push_back({ std::format(L"{} {} x {}, filled", exclusive ? L"Exclusive" : L"Window", (int)rtSize.cx, (int)rtSize.cy), 0 });
			else if (g_cgPlayerW > 0 && (g_cgPlayerW != (int)rtSize.cx || g_cgPlayerH != (int)rtSize.cy))
				g.items.push_back({ std::format(L"{} {} x {} (player {} x {})", exclusive ? L"Exclusive" : L"Window", (int)rtSize.cx, (int)rtSize.cy, g_cgPlayerW, g_cgPlayerH), 2 });
			else if (exclusive)   // 2.92.0: a plain full-screen window says nothing the first line doesn't
				g.items.push_back({ std::format(L"Exclusive {} x {}", (int)rtSize.cx, (int)rtSize.cy), 0 });
			groups.push_back(g);
		}
		// 2.92.0: SYNC is no longer shown (the skipped frames are in OUTPUT)
		// CLIPGUARD: the fix and its settings. HOT SPOTS: the lights.
		{
			const auto ci = m_ClipGuard.GetInfo();
			InfoGroup g{ m_ClipGuard.VersionText()[0] ? std::wstring(L"CLIPGUARD ") + m_ClipGuard.VersionText() : std::wstring(L"CLIPGUARD"), {} };   // 2.264.0: the player's version, or none
			InfoGroup h{ L"HOT SPOTS", {} };
			g.wide = { L"Picture 100.0%, peak 100%", L"Guard 100%, white 100%", L"Strength 0.00, Normal", L"Strength 0.00, Anchor", L"Look-ahead 6 frames", L"Look-ahead 6 frames (Kaleidescape)", L"Look-ahead 6 frames (Video Processor)", L"High Performance (Video Processor)", L"Look-ahead Off", L"Normal grid", L"Titan Noir Max DBLE High (Predictive)", L"Titan Noir Max DBLE Low (Predictive)", L"Projector Universal (Reactive)", L"Laser 100%, clips above 255", L"DBLE level 255", L"Firmware V1.3.38", L"LUT: Valerion, BT.2020 BT.1886, dE 0.8, 17 Nov" };
			h.wide = { L"16 lights, 16 dimmed", L"Hot spot 0.00, Patch", L"Hot spot 0.00, Pixel", L"Below 10.0%: holding off", L"Below 10.0%: at 100%", L"16 lamps, 16 strips", L"16 fires left alone", L"16 graded to 100%", L"No graded spots" };
			// 2.238.0: how the TITAN's switches go: the laser app or ADB, with the last one's time
			if (m_view.magic == 0x56574543 && m_view.appPath >= 1 && m_view.appPath <= 3)
				g.items.push_back({ std::format(L"Laser via {}, {:.0f} ms", m_view.appPath == 1 ? L"app" : L"ADB", m_view.appMs10 / 10.0), m_view.appPath == 2 ? 2 : 0 });
			// 2.46.0: the projector mode is always shown.
			if (m_ClipGuard.MeasuredMode()) {
				// 2.47.0: the measured model replaces the Guard and Hot spot rules; show what it predicts.
				g.items.push_back({ m_dpOn && !m_ClipGuard.m_dpVal ? L"Titan Noir Max DBLE+" : m_ClipGuard.ProjectorName(), 0 });   // 2.60.0: DBLE High or DBLE Low   // 2.244.18: DBLE+ while it holds
				if (!m_ClipGuard.m_dpVal) g.items.push_back({ L"Firmware V1.3.38", 0 });   // 2.244.17: the TITAN's
				if (!m_ClipGuard.FixOn()) {
					g.items.push_back({ L"Guard Off", 2 });
				} else if (m_ClipGuard.RampStale()) {
					g.items.push_back({ L"No video: prediction paused", 0 });
				} else if (m_ClipGuard.Measured()) {
					if (m_dpOn) DpBanner(g.items, g.wide);   // 2.244.0: DBLE+ holds the laser: its own lines instead of DBLE's
					else {
					const float rp = m_ClipGuard.RampPct();
					g.items.push_back({ rp < 99.5f ? std::format(L"Laser {:.0f}%, clips above {:.0f}", rp, m_ClipGuard.ClipLevel()) : std::wstring(DbleOffShown() ? L"ClipGuard idle (DBLE off)" : L"Laser 100%, no clipping"), rp < 99.5f ? 1 : 0 });   // 2.171.1: says so while DBLE is off
					const std::wstring ddLine = m_ClipGuard.DbleDarkAvg() ? std::format(L"average {:.1f}%", m_ClipGuard.DbleDarkBelowAvg()) : std::format(L"{}", m_ClipGuard.DbleDarkBelow());   // 2.242.0
					if (DbleOffShown()) g.items.push_back({ m_ClipGuard.DbleDarkOff() ? L"DBLE off (not dark: " + ddLine + L" or more)" : std::wstring(L"DBLE off (cut)"), 1 });   // 2.169.0
					else if (m_ClipGuard.DbleDarkActive()) g.items.push_back({ L"DBLE on (dark: under " + ddLine + L")", 0 });   // 2.171.0
					else g.items.push_back({ L"DBLE", 0 });   // 2.234.1: stock DBLE running
					if (m_dbPctAll >= 24) g.items.push_back({ std::format(L"DBLE on {:.0f}% of the film so far", 100.0 * (double)m_dbPctOn / (double)m_dbPctAll), 0 });   // 2.192.0
					DpBanner(g.items, g.wide);   // 2.244.0: DBLE+ is on but doesn't hold: why
					}
					if (m_view.magic == 0x56574543 && m_view.irisDark >= 1) {   // 2.177.0: iris in dark scenes
						if (!m_irOn || !m_dbMeasure) g.items.push_back({ L"Iris: needs Look-ahead over 12", 2 });
						else {   // 2.178.0: the two lines
							const int irBelow = std::clamp((int)m_view.irisBelow, 1, 245);
							const int irOpen = std::max(std::clamp((int)m_view.irisOpen, 1, 255), irBelow + 10);
							// 2.180.0: and the film's running count of the player's switches
							const std::wstring irN = std::format(L" \u00B7 closed {}, opened {}", std::max((int)m_view.irisNClose, 0), std::max((int)m_view.irisNOpen, 0));
							if (m_irShown) g.items.push_back({ (m_view.irisDark == 2 ? std::format(L"Iris F7.0 (opens at {}, picture x{:.2f})", irOpen, m_irGainOut) : std::format(L"Iris F7.0 (opens at {})", irOpen)) + irN, 1 });
							else g.items.push_back({ std::format(L"Iris open (closes under {})", irBelow) + irN, 0 });
						}
					}
					if (m_view.advBanner == 1) {	// 2.263.0: the advanced banner's only (the Cockpit: his words at DpBanner)   // 2.178.0: the real level (the early measure, any level) when it runs; else ClipGuard's own (0 under about 100)
						const float dbLv = m_meterOk ? m_meterLv * 255.0f : m_ClipGuard.DbleLevel();
						g.items.push_back({ m_ClipGuard.DbleStrength() == 50 || m_ClipGuard.m_dpVal ? std::format(L"{} level {:.0f}", m_ClipGuard.m_dpVal ? L"EBL" : L"DBLE", dbLv)
							: std::format(L"DBLE level {:.0f}, strength {}", dbLv, m_ClipGuard.DbleStrength()), 0 });   // 2.101.0
						const float av = m_ClipGuard.AvgShown();   // 2.242.0: what dark scenes and DBLE+ go by
						if (av >= 0.0f) g.items.push_back({ std::format(L"Average level {:.1f}%", av), 0 });
					}
					g.items.push_back({ CgLookAheadText(ci), 0 });
				} else {
					g.items.push_back({ L"Measuring", 0 });
				}
				h.items.push_back({ L"Predictive model", 0 });
			} else {
				g.items.push_back({ L"Projector Universal (Reactive)", 0 });
				if (m_view.magic == 0x56574543 && m_view.dpProj == 1) DpBanner(g.items, g.wide);   // 2.244.17: the Valerion's EBL+ is on but doesn't hold: why
				if (m_ClipGuard.Ebl()) {   // 2.201.0: the Valerion's EBL, switched by the player
					if (DbleOffShown()) g.items.push_back({ m_ClipGuard.DbleDarkOff() ? std::format(L"EBL off (not dark: {} or more)", m_ClipGuard.DbleDarkBelow()) : std::wstring(L"EBL off (cut)"), 1 });
					else if (m_ClipGuard.DbleDarkActive()) g.items.push_back({ std::format(L"EBL on (dark: under {})", m_ClipGuard.DbleDarkBelow()), 0 });
					else if (m_ClipGuard.DbleCutActive()) g.items.push_back({ L"EBL on (off at cuts)", 0 });
					else g.items.push_back({ L"EBL: needs Look-ahead", 2 });
					if (m_dbPctAll >= 24 && (m_ClipGuard.DbleDarkActive() || m_ClipGuard.DbleCutActive()))   // 2.204.0: as the Titan's DBLE line
						g.items.push_back({ std::format(L"EBL on {:.0f}% of the film so far", 100.0 * (double)m_dbPctOn / (double)m_dbPctAll), 0 });
					if (m_ClipGuard.DbleDarkActive() || m_ClipGuard.DbleCutActive())   // 2.204.1: the level "Dark scene below" is compared with (brightest 0.05%, 0-255)
						g.items.push_back({ std::format(L"EBL level {:.0f}", m_ClipGuard.DbleLevel()), 0 });
				}
			}
			// 2.48.0: the calibration LUT, as the renderer has it.
			if (m_ClipGuard.Lut() != 0) {   // 2.50.0: the LUT row, not the projector
				const int ls = m_ClipGuard.LutState();
				if (ls == 1 && m_bCubeLutEnabled)
					g.items.push_back({ L"LUT: " + m_ClipGuard.LutDesc() + L" (on)", 0 });
				else if (ls == 2)
					g.items.push_back({ L"LUT: failed to load", 2 });
				else if (ls == 3)
					g.items.push_back({ L"LUT: off (F5)", 1 });
				else
					g.items.push_back({ L"LUT: none", 0 });
			} else {
				// 2.88.3: the player's Calibration LUT (or any LUT the renderer was given).
				if (m_bCubeLutEnabled) {
					static const wchar_t* kMode[] = { L"", L", gamma only", L", greyscale", L"" };
					g.items.push_back({ L"LUT: " + m_wsCubeLutName + kMode[std::clamp(m_iCubeLutMode, 0, 3)] + L" (on)", 0 });
				}
				else if (m_bCubeLutFailed)
					g.items.push_back({ L"LUT: " + m_wsCubeLutName + L" failed to load", 2 });
				else if (m_bCubeLutHad)
					g.items.push_back({ L"LUT: off (" + m_wsCubeLutName + L")", 1 });
				else
					g.items.push_back({ L"LUT: none", 0 });
			}
			// 2.93.0: Depth (2.94.0: one level; 2.95.0: named ClipBee, with its logo)
			if (m_bDepthReady) {
				const int dd = m_ClipGuard.DepthDetail(), de = m_ClipGuard.DepthEdges(), dw = m_ClipGuard.DepthWide();
				if (dd + de + dw == 0) g.items.push_back({ L"ClipBee Off", 3 });
				else g.items.push_back({ std::format(L"ClipBee {}", std::max(dd, de)), 3 });
			}
			if (m_ClipGuard.MeasuredMode()) {
				// shown above
			} else if (!m_ClipGuard.FixOn()) {
				g.items.push_back({ L"Guard Off", 2 });
			} else if (m_ClipGuard.Measured()) {
				g.items.push_back({ std::format(L"Picture {:.1f}%, peak {:.0f}%", ci.picture, ci.peak), 0 });
				g.items.push_back({ std::format(L"Guard {:.0f}%, white {:.0f}%", ci.fix, ci.white), ci.fix >= 0.5f ? 1 : 0 });
				g.items.push_back({ std::format(L"Strength {:.2f}, {}", ci.strength, ci.fixShape == 1 ? L"Anchor" : L"Normal"), 0 });
				g.items.push_back({ CgLookAheadText(ci), 0 });
				g.items.push_back({ ci.grid ? L"Fine grid" : L"Normal grid", 0 });

				const int spots = m_ClipGuard.SpotsDimmed();
				if (ci.hotSpot <= 0.0f) {
					h.items.push_back({ L"Hot spot Off", 2 });
				} else {
					h.items.push_back({ ci.lights ? std::format(L"{} light{}, {} dimmed", ci.lights, ci.lights == 1 ? L"" : L"s", spots) : std::wstring(L"No lights"), spots ? 1 : 0 });
					h.items.push_back({ std::format(L"Hot spot {:.2f}, {}", ci.hotSpot, m_ClipGuard.PixelMask() ? L"Pixel" : L"Patch"), 0 });
					h.items.push_back({ ci.gate >= 0.999f ? std::format(L"Below {:.1f}%: on", ci.hotBelow)
						: ci.gate <= 0.001f ? std::format(L"Below {:.1f}%: holding off", ci.hotBelow)
						: std::format(L"Below {:.1f}%: at {:.0f}%", ci.hotBelow, ci.gate * 100.0f), 0 });
					h.items.push_back({ std::format(L"{} lamp{}, {} strip{}", ci.lamps, ci.lamps == 1 ? L"" : L"s", ci.strips, ci.strips == 1 ? L"" : L"s"), 0 });
					if (ci.fires > 0) h.items.push_back({ std::format(L"{} fire{} left alone", ci.fires, ci.fires == 1 ? L"" : L"s"), 0 });
					h.items.push_back({ ci.graded ? std::format(L"{} graded to {:.0f}%", ci.graded, ci.gradeCeil) : std::wstring(L"No graded spots"), ci.graded ? 1 : 0 });
				}
			} else {
				g.items.push_back({ L"Measuring", 0 });
			}
			groups.push_back(g);
			(void)h;   // 2.92.0: HOT SPOTS is no longer shown (the hot spot count stays as a badge)
		}
		// Status badges on the right.
		if (m_ClipGuard.MeasuredMode() && m_ClipGuard.FixOn() && m_ClipGuard.RampStale()) {
			right.push_back({ std::wstring(L"NO VIDEO"), false, L"CLIPS ABOVE 000" });
		} else if (m_ClipGuard.MeasuredMode() && m_ClipGuard.FixOn() && m_ClipGuard.Measured()) {
			// 2.47.0: Titan Noir Max: what the model predicts instead of the Guard amount.
			const float cl = m_ClipGuard.ClipLevel();
			right.push_back({ cl < 254.5f ? std::format(L"CLIPS ABOVE {:.0f}", cl) : std::wstring(L"NO CLIPPING"), cl < 254.5f, L"CLIPS ABOVE 000" });
		} else if (m_ClipGuard.FixOn() && m_ClipGuard.Measured()) {
			const int spots = m_ClipGuard.SpotsDimmed();
			right.push_back({ std::format(L"GUARD {:.0f}%", m_ClipGuard.FixPct()), m_ClipGuard.FixPct() >= 0.5f, L"GUARD 100%" });
			// Always shown while Hot spot is on (unlit at 0), so the row doesn't shift.
			if (m_ClipGuard.GetInfo().hotSpot > 0.0f) right.push_back({ std::format(L"{} HOT SPOT{}", spots, spots == 1 ? L"" : L"S"), spots > 0, L"00 HOT SPOTS" });
		} else {
			right.push_back({ L"GUARD OFF", false, L"GUARD 100%" });
			if (m_ClipGuard.GetInfo().hotSpot > 0.0f) right.push_back({ L"0 HOT SPOTS", false, L"00 HOT SPOTS" });
		}
		{
			// 2.103.0: the source itself is clipped (a flat plateau at the frame's peak), held 2 s
			const float sc = m_ClipGuard.SourceClip();
			if (sc > 0.0f) {
				InfoBadge sb{ std::format(L"SOURCE CLIPPED {:.0f}%", std::max(1.0f, sc * 100.0f)), false, L"SOURCE CLIPPED 00%" };
				sb.yellow = true;
				right.push_back(sb);
			}
		}
		if (m_bMLFeaturesReady) right.push_back({ std::format(L"SCENE {:.0f} NITS", std::max(0.0f, m_MLMeanNitsRaw)), false, L"SCENE 0000 NITS" });
		if (bHDRsrc && m_hdr10Cll) right.push_back({ std::format(L"MAXCLL {}", m_hdr10Cll), false });

		// Layout: a row of large badges, then one column per group (its heading,
		// then its values one under another), sized to be read from a seat.
		const int bx0 = video.left, bx1 = video.right, by0 = actTop;
		const int padX = u * 3 / 2, padY = u * 4 / 5;
		const int hB = u * 3, bhB = hB * 4 / 3, hT = u * 3 / 2, bhT = hT * 3 / 2;
		const int avail = (bx1 - bx0) - padX * 2;
		// The columns in the large text when they all fit in one row, else in
		// the menu's text size.
		int hL = u * 31 / 20, hG = u * 13 / 10, minGap = u * 3 / 2;
		CD3D11Font* pL = &m_ClipGuard.FontL();
		CD3D11Font* pG = &m_ClipGuard.FontG();
		// The layout is kept from frame to frame: a column never gets narrower,
		// the banner never shorter and the text never switches size back while
		// the window and the set of columns stay the same, so only the numbers
		// change and nothing moves.
		static int sAvail = 0, sU = 0, sPass = 0, sBh = 0, sAdv = -1;
		static bool sBadgeSmall = false;
		const int adv = m_view.advBanner == 1 ? 1 : 0;   // 2.154.2: the second row
		if (sAvail != avail || sU != u || sAdv != adv) {
			sAvail = avail; sU = u; sAdv = adv;
			sPass = 0; sBh = 0; sBadgeSmall = false;
		}
		// 2.88.3: a fixed grid of five equal columns, lined up, each group always in its
		// own slot (an absent group leaves its slot empty), one text size and one height
		// for the window, so nothing moves while playing. 2.92.0: one row:
		//   FILE (or the source's own head) . SOURCE . HDR . OUTPUT . CLIPGUARD
		// 2.155.2: PLAYBACK goes under HDR (a sub-heading in its column), or in HDR's slot
		if (!playback.empty()) {
			InfoGroup* h = nullptr;
			for (auto& g : groups) if (g.name == L"HDR") h = &g;
			if (h) {
				h->items.push_back({ L"PLAYBACK", 4 });
				for (const auto& it : playback) h->items.push_back(it);
			} else {
				InfoGroup g{ L"PLAYBACK", playback };
				groups.push_back(g);
			}
		}
		constexpr int kCols = 5, kBands = 1;
		std::vector<int> slotOf(groups.size(), -1);
		{
			std::vector<bool> used(kCols * kBands, false);
			auto want = [](const std::wstring& n) -> int {
				if (n == L"SOURCE") return 1;
				if (n == L"HDR" || n == L"PLAYBACK") return 2;
				if (n == L"OUTPUT") return 3;
				if (n.rfind(L"CLIPGUARD", 0) == 0) return 4;
				return -1;
			};
			for (size_t i = 0; i < groups.size(); i++) {
				const int w = want(groups[i].name);
				if (w >= 0 && !used[w]) { slotOf[i] = w; used[w] = true; }
			}
			// the first group (FILE, KALEIDESCAPE, ...) and anything else: the first free slot
			for (size_t i = 0; i < groups.size(); i++) {
				if (slotOf[i] >= 0) continue;
				for (int sl = 0; sl < kCols * kBands; sl++) if (!used[sl]) { slotOf[i] = sl; used[sl] = true; break; }
			}
		}
		std::vector<std::vector<size_t>> bands(kBands);
		for (size_t i = 0; i < groups.size(); i++) if (slotOf[i] >= 0) bands[slotOf[i] / kCols].push_back(i);
		// the text size: the large one when every group's widest possible line (its
		// "wide" list, fixed text, not the live values) fits a column, else the smaller
		const int colWBig = (avail - (kCols - 1) * minGap) / kCols;
		if (sPass == 0) {
			bool fitsBig = true;
			for (size_t i = 0; i < groups.size() && fitsBig; i++)
				for (const auto& t : groups[i].wide) if (width(*pL, t) > colWBig) { fitsBig = false; break; }
			if (!fitsBig) sPass = 1;
		}
		if (sPass == 1) {
			hL = u * 5 / 4; hG = u; minGap = u;
			pL = &m_ClipGuard.FontL2(); pG = &m_ClipGuard.FontG2();
		}
		const int gapC = minGap;
		const int colWAll = (avail - (kCols - 1) * gapC) / kCols;
		CD3D11Font& fL = *pL;
		CD3D11Font& fG = *pG;
		const int rowH = hL * 27 / 20, headH = hL * 13 / 10;
		const int warnW = hL;
		// a line too long for its column ends in "..."
		auto fit = [&](CD3D11Font& f, const std::wstring& t, int maxW) {
			if (maxW <= 0 || width(f, t) <= maxW) return t;
			std::wstring c = t;
			while (!c.empty() && width(f, c + L"...") > maxW) c.pop_back();
			while (!c.empty() && c.back() == L' ') c.pop_back();
			return c + L"...";
		};
		// the height: at least 7 lines, and it never gets shorter for this window
		static int sRows[kBands] = { 0 };
		if (sBh == 0) { sRows[0] = 7; }
		std::vector<int> bandRows(kBands, 0);
		int colsH = 0;
		for (size_t b = 0; b < kBands; b++) {
			for (const size_t gi : bands[b]) sRows[b] = std::max(sRows[b], (int)groups[gi].items.size());
			bandRows[b] = sRows[b];
			colsH += headH + bandRows[b] * rowH + (b ? u / 2 : 0);
		}
		// 2.200.0: the title and badges on a rounded strip, the groups as separate cards under it (the advanced row
		// keeps the one panel)
		// ---- 2.263.0: the Cockpit banner, look 1 ----------
		// 2.262.0's was half the size of the picture he chose and kept the old detail columns and font ("the dials are too small
		// and too pushed together", "everything actually looks the same as it did before"). Now, in the banner's own unit cu (its
		// width / 170.7, so a 4K picture gets 22 px; never more than the menu's text height): the film's title large, the file's
		// facts, outlined badges and a status line on the left; four large dials spread over the right (dimming, lift, the three
		// laser currents, GPU); a row of what is applied now (green tick: applied; orange "!": went wrong; grey: not in use); then
		// the groups as five tiles of one height, each with a coloured top, a headline and "label ... value" rows. Titles and
		// numbers in Bahnschrift. The advanced banner keeps its panel.
		int cpBottom = 0;
		if (!adv) {
			const float kPi = 3.14159265f;
			// 2.264.0: everything at 70% of that
			const float cuF = std::min((float)u, (float)(bx1 - bx0) / 170.7f) * 0.7f;
			const int cu = std::max(8, (int)cuF);
			m_ClipGuard.EnsureCockpitFont(cu);
			const bool cfOk = m_ClipGuard.CockpitFontOk(cu);
			CD3D11Font& fBig = cfOk ? m_ClipGuard.FontC(0) : fB;
			CD3D11Font& fSuf = cfOk ? m_ClipGuard.FontC(1) : fB;
			CD3D11Font& fMid = cfOk ? m_ClipGuard.FontC(2) : fT;
			CD3D11Font& fLab = cfOk ? m_ClipGuard.FontC(3) : fT;
			CD3D11Font& fHd = cfOk ? m_ClipGuard.FontC(4) : fG;
			CD3D11Font& fTx = cfOk ? m_ClipGuard.FontC(5) : fL;
			CD3D11Font& fRow = cfOk ? m_ClipGuard.FontC(6) : fL;   // 2.264.0: the tiles' lines scale with the rest
			const int hRow = cfOk ? cu * 31 / 20 : hL;
			const bool more = m_ClipGuard.InfoMore();   // 2.264.0: the tiles only after a second press of F6
			const int hBig = cfOk ? cu * 6 : hB, hSuf = cfOk ? cu * 4 : hB, hMid = cfOk ? cu * 11 / 4 : hT, hLab = cfOk ? cu * 2 : hT, hHd = cfOk ? cu * 17 / 10 : hG, hTx = cfOk ? cu * 2 : hL;
			auto cq = [&](float v) { return (int)std::lround(v * (float)cu); };
			const int x0 = bx0 + cq(4.3f), x1 = bx1 - cq(4.3f);
			const D3DCOLOR cGreen = D3DCOLOR_XRGB(123, 224, 165), cRingR = D3DCOLOR_XRGB(255, 90, 90), cRingG = D3DCOLOR_XRGB(95, 224, 138), cRingB = D3DCOLOR_XRGB(90, 169, 255);
			const D3DCOLOR cTrack = themed ? rgbOf(m_view.themeDim) : D3DCOLOR_XRGB(48, 50, 52);
			const int bgR = themed ? (m_view.themeBg >> 16) & 255 : 12, bgG = themed ? (m_view.themeBg >> 8) & 255 : 14, bgB = themed ? m_view.themeBg & 255 : 14;
			const int cdR = themed ? (m_view.themeCard >> 16) & 255 : 22, cdG = themed ? (m_view.themeCard >> 8) & 255 : 24, cdB = themed ? m_view.themeCard & 255 : 26;
			auto soft = [&](D3DCOLOR c, int a) { return pm(a, (int)((c >> 16) & 255), (int)((c >> 8) & 255), (int)(c & 255)); };
			// a piece of a ring, r its middle radius, sw its width, from angle a0 to a1 (clockwise on screen, as the quads are)
			auto ring = [&](float cx, float cy, float r, float sw, float a0, float a1, D3DCOLOR c) {
				if (a1 <= a0) return;
				const int n = std::max(1, (int)std::ceil((a1 - a0) / (kPi / 24.0f)));
				const float ro = r + sw * 0.5f, ri = r - sw * 0.5f;
				for (int i = 0; i < n; i++) {
					const float a = a0 + (a1 - a0) * (float)i / (float)n, b = a0 + (a1 - a0) * (float)(i + 1) / (float)n;
					quad(cx + ro * std::cos(a), cy + ro * std::sin(a), cx + ro * std::cos(b), cy + ro * std::sin(b), cx + ri * std::cos(b), cy + ri * std::sin(b), cx + ri * std::cos(a), cy + ri * std::sin(a), c);
				}
			};
			auto disc = [&](float cx, float cy, float r, D3DCOLOR c) {
				const int n = 10;
				for (int i = 0; i < n; i++) {
					const float a = 2.0f * kPi * (float)i / (float)n, b = 2.0f * kPi * (float)(i + 1) / (float)n;
					quad(cx, cy, cx + r * std::cos(a), cy + r * std::sin(a), cx + r * std::cos(b), cy + r * std::sin(b), cx + r * std::cos(b), cy + r * std::sin(b), c);
				}
			};
			auto sg = [&](float ax, float ay, float bx, float by, float t, D3DCOLOR c) {
				const float dx = bx - ax, dy = by - ay, l = std::sqrt(dx * dx + dy * dy);
				if (l < 0.01f) return;
				const float nx = dy / l * t * 0.5f, ny = -dx / l * t * 0.5f;
				quad(ax + nx, ay + ny, bx + nx, by + ny, bx - nx, by - ny, ax - nx, ay - ny, c);
			};
			auto ctext = [&](CD3D11Font& f, float cx, int y, D3DCOLOR c, const std::wstring& s) { text(f, (int)(cx - (float)width(f, s) * 0.5f), y, c, s); };
			const float kA0 = kPi * 0.8f, kA1 = kPi * 2.2f;   // the dial's arc: open at the bottom
			// one dial arc: the track where the value isn't, then the value (0-1) with round ends, a soft wider ring under it
			auto dialArc = [&](float cx, float cy, float r, float sw, float frac, D3DCOLOR c, bool glow) {
				frac = std::clamp(frac, 0.0f, 1.0f);
				const float aE = kA0 + (kA1 - kA0) * frac;
				const bool on = frac > 0.004f;
				if (glow && on) ring(cx, cy, r, sw * 2.1f, kA0, aE, soft(c, 56));
				ring(cx, cy, r, sw, on ? aE : kA0, kA1, cTrack);
				disc(cx + r * std::cos(kA0), cy + r * std::sin(kA0), sw * 0.5f, on ? c : cTrack);
				disc(cx + r * std::cos(kA1), cy + r * std::sin(kA1), sw * 0.5f, cTrack);
				if (on) {
					ring(cx, cy, r, sw, kA0, aE, c);
					disc(cx + r * std::cos(aE), cy + r * std::sin(aE), sw * 0.5f, c);
				}
			};
			// a number with a smaller suffix ("5.2" "x"), centred on cx, its cell's top at y
			auto numText = [&](float cx, int y, D3DCOLOR c, const std::wstring& n, const std::wstring& suf) {
				const int wn = width(fBig, n), ws = suf.empty() ? 0 : width(fSuf, suf);
				const int x = (int)(cx - (float)(wn + ws) * 0.5f);
				text(fBig, x, y, c, n);
				if (ws) text(fSuf, x + wn, y + (hBig - hSuf) * 11 / 10, c, suf);
			};

			// what the dials show
			const bool cgView = m_view.magic == 0x56574543;
			const std::wstring nm = cgView && m_view.dpProj == 1 ? L"EBL+" : L"DBLE+";
			const int deep = (cgView && m_view.dpDeep >= 5 && m_view.dpDeep <= 20) ? (int)m_view.dpDeep : 8;
			const float gam = m_sigGamma > 0.1f ? m_sigGamma : 2.4f;
			const float share = (m_dpOn && m_dpState != 3 && m_dpShownShare < 0.999f) ? std::max(m_dpShownShare, 0.01f) : 1.0f;
			const float dimX = 1.0f / share, liftX = std::pow(dimX, 1.0f / gam), liftMax = std::pow((float)deep, 1.0f / gam);

			// the applied-now items: 0 applied, 1 went wrong, 2 not in use
			struct Ap { std::wstring t; int st; int w; int x; int y; };
			std::vector<Ap> aps;
			if (m_ClipGuard.Lut() != 0) {
				const int ls = m_ClipGuard.LutState();
				if (ls == 1 && m_bCubeLutEnabled) aps.push_back({ L"Calibration LUT", 0 });
				else if (ls == 2) aps.push_back({ L"Calibration LUT failed to load", 1 });
				else if (ls == 3) aps.push_back({ L"Calibration LUT off (F5)", 2 });
				else aps.push_back({ L"Calibration LUT: none", 2 });
			} else {
				if (m_bCubeLutEnabled) aps.push_back({ L"Calibration LUT", 0 });
				else if (m_bCubeLutFailed) aps.push_back({ L"Calibration LUT failed to load", 1 });
				else if (m_bCubeLutHad) aps.push_back({ L"Calibration LUT off", 2 });
				else aps.push_back({ L"Calibration LUT: none", 2 });
			}
			if (cgView) {
				// ViewShared.dpFix (the player): bit 0 the Color shift correction is saved, 1 the Deep dimming color correction is
				// saved, 2 / 3 each was in what the laser program took last (it answered OK), 4 the program did not take it
				const int fx = m_view.dpFix;
				if (m_dpOn && (fx & 4)) aps.push_back({ L"Color shift correction", 0 });
				else if ((fx & 16) && (fx & 1)) aps.push_back({ L"Color shift correction not taken", 1 });
				else aps.push_back({ (fx & 1) ? L"Color shift correction" : L"Color shift correction not run", 2 });
				if (m_dpOn && (fx & 8)) aps.push_back({ L"Deep dimming color correction", 0 });
				else if ((fx & 16) && (fx & 2)) aps.push_back({ L"Deep dimming color correction not taken", 1 });
				else aps.push_back({ (fx & 2) ? L"Deep dimming color correction" : L"Deep dimming color correction not run", 2 });
				if (m_dpOn && m_view.dpTemp > 0) aps.push_back({ std::format(L"Temperature correction {:.0f} \u00B0C", (m_view.dpTemp & 0xFFFF) / 100.0), 0 });
				if (m_dpOn) aps.push_back({ std::format(L"{} {}x", nm, deep), 0 });
				else if (m_view.dpWhy > 0) aps.push_back({ nm + L" not holding", 1 });
				else aps.push_back({ nm + L" off", 2 });
			}

			// the dials' places: four, each 24.5 cu from the next, the last one's box ending at the right edge
			const float R = 9.25f * cuF, sw = R * 0.17f, pitch = 24.5f * cuF;
			const float cyD = (float)by0 + 12.0f * cuF;
			auto dialX = [&](int i) { return (float)x1 - 11.56f * cuF - (float)(3 - i) * pitch; };
			const int maxR = (int)(dialX(0) - R) - cq(2.5f);   // where the left block's text ends

			// the applied row's places
			const int yAp = by0 + cq(25.8f), hp = cq(4.1f), apGap = cq(1.1f);
			const std::wstring apHead = L"APPLIED NOW";
			const int apX0 = x0 + width(fHd, apHead) + cq(1.6f);
			int apRows = 1;
			{
				int x = apX0, y = yAp;
				for (auto& a : aps) {
					a.w = hp + width(fTx, a.t) + cq(1.5f);
					if (x + a.w > x1 && x > apX0) { x = apX0; y += hp + cq(0.8f); apRows++; }
					a.x = x; a.y = y;
					x += a.w + apGap;
				}
			}
			const int yTiles = yAp + apRows * (hp + cq(0.8f)) + cq(1.2f);

			// the tiles: each group in its slot, its headline taken out of its lines
			struct Tile { const InfoGroup* g = nullptr; std::wstring name, hero; int skip = -1; int rows = 0; };
			Tile tiles[kCols];
			for (size_t gi = 0; gi < groups.size(); gi++) {
				if (slotOf[gi] < 0 || slotOf[gi] >= kCols) continue;
				Tile& t = tiles[slotOf[gi]];
				const InfoGroup& g = groups[gi];
				t.g = &g; t.name = g.name;
				if (g.name.rfind(L"CLIPGUARD", 0) == 0) {   // the projector's line (the first that isn't the laser app's timing)
					for (size_t i = 0; i < g.items.size() && t.skip < 0; i++) if (g.items[i].k != 4 && g.items[i].t.rfind(L"Laser via", 0) != 0) t.skip = (int)i;
					if (t.skip >= 0) t.hero = g.items[(size_t)t.skip].t;
				}
				else if (g.name == L"SOURCE") t.hero = cpRate.empty() ? cpSize : cpSize + L" \u00B7 " + cpRate;
				else if (g.name == L"HDR") t.hero = cpHdr;
				else {
					const bool out = g.name == L"OUTPUT";
					for (size_t i = 0; i < g.items.size() && t.skip < 0; i++) {
						const std::wstring& s = g.items[i].t;
						if (g.items[i].k == 4) continue;
						if (out ? (s.rfind(L"RGB", 0) == 0 || s.rfind(L"YCbCr", 0) == 0) : s.find(L"Mbps") != std::wstring::npos) t.skip = (int)i;
					}
					if (t.skip < 0 && !g.items.empty() && g.items[0].k != 4) t.skip = 0;
					if (t.skip >= 0) t.hero = g.items[(size_t)t.skip].t;
					// 2.264.0: 2.263.0's were cut off with "..." (his photo): OUTPUT "RGB 8-bit" + Full / Limited, without the HDR10 part;
					// FILE the video's bitrate (what follows the last comma). The whole line then stays among the lines below.
					std::wstring sh = t.hero;
					if (out) {
						const size_t i = sh.find(L"HDR10");
						if (i != std::wstring::npos) {
							const bool fu = sh.size() >= 5 && sh.compare(sh.size() - 5, 5, L" Full") == 0, li = sh.size() >= 8 && sh.compare(sh.size() - 8, 8, L" Limited") == 0;
							sh.erase(i);
							while (!sh.empty() && (sh.back() == L' ' || sh.back() == L',')) sh.pop_back();
							sh += fu ? L" Full" : li ? L" Limited" : L"";
						}
					} else {
						const size_t i = sh.rfind(L", ");
						if (i != std::wstring::npos && sh.find(L"Mbps", i) != std::wstring::npos) sh.erase(0, i + 2);
					}
					if (sh != t.hero && !sh.empty()) { t.hero = sh; t.skip = -1; }
				}
				t.rows = (int)g.items.size() - (t.skip >= 0 ? 1 : 0);
			}
			static int sTR = 0;
			if (sBh == 0) sTR = 4;
			for (const auto& t : tiles) sTR = std::max(sTR, t.rows);
			const int tGap = cq(1.25f), tPad = cq(1.6f), tBar = std::max(2, cq(0.45f)), tRow = hRow * 31 / 20;
			const int tW = (x1 - x0 - (kCols - 1) * tGap) / kCols;
			const int tHeadY = tBar + cq(1.0f), tHeroY = tHeadY + hHd * 5 / 4 + cq(0.2f), tRowsY = tHeroY + hMid * 5 / 4 + cq(0.9f);
			const int tH = tRowsY + sTR * tRow + cq(1.1f);
			cpBottom = more ? yTiles + tH + cq(1.2f) : yTiles;

			// the backdrop: the theme's dark over the top of the picture, fading out under the tiles
			{
				const int yEnd = cpBottom + cq(5.0f), hS = std::max(2, u / 3), H = std::max(1, yEnd - by0);
				for (int y = by0; y < yEnd; y += hS) {
					const float f = (float)(y - by0) / (float)H;
					const int a = f < 0.78f ? 240 : (int)(240.0f * (1.0f - (f - 0.78f) / 0.22f));
					if (a > 0) fill(bx0, y, bx1, std::min(y + hS, yEnd), pm(a, bgR, bgG, bgB));
				}
			}

			// left: the mark and the film's title, the file's facts, the badges, the status line
			{
				bool ks2 = false;
				const InfoGroup* fg = nullptr;
				for (const auto& g : groups) { if (g.name == L"KALEIDESCAPE") ks2 = true; if (!fg && (g.name == L"FILE" || g.name == L"KALEIDESCAPE")) fg = &g; }
				const int yT = by0 + cq(2.0f), shH = cq(6.0f);
				int x = x0;
				x = (ks2 ? ksMark(x, yT + cq(0.8f), shH) : cgShield(x, yT + cq(0.8f), shH)) + cq(1.6f);
				const std::wstring title = (hasTitle && !left.empty()) ? left[0].t : std::wstring(L"ClipGuard");
				if (width(fBig, title) <= maxR - x) text(fBig, x, yT, cTitle, title);
				else text(fSuf, x, yT + (hBig - hSuf) * 5 / 8, cTitle, fit(fSuf, title, maxR - x));
				if (fg) {
					std::wstring s;
					int n = 0;
					for (const auto& it : fg->items) { if (it.k != 0 || it.t.empty()) continue; if (n++ >= 3) break; s += (s.empty() ? L"" : L"  \u00B7  ") + it.t; }
					if (!s.empty()) text(fTx, x0, by0 + cq(10.2f), cSub, fit(fTx, s, maxR - x0));
				}
				const int yC = by0 + cq(14.0f), hC = cq(3.5f);
				int bx = x0;
				for (size_t i = hasTitle ? 1 : 0; i < left.size(); i++) {
					const InfoBadge& b = left[i];
					const int w = std::max(width(fLab, b.t), b.wide.empty() ? 0 : width(fLab, b.wide)) + cq(2.4f);
					if (bx + w > maxR) break;
					if (b.hot || b.yellow) fillRound(bx, yC, bx + w, yC + hC, cq(0.6f), b.yellow ? cYellowB : cOrange);
					else edgeRound(bx, yC, bx + w, yC + hC, cq(0.6f), std::max(2, cu / 6), cSub);
					text(fLab, bx + (w - width(fLab, b.t)) / 2, yC + (hC - hLab * 5 / 4) / 2, (b.hot || b.yellow) ? cInk : cTextSel, b.t);
					bx += w + cq(0.9f);
				}
				const int yS = by0 + cq(19.4f);
				bool warn = false;
				for (const auto& b : right) if (b.hot || b.yellow) warn = true;
				disc((float)x0 + cuF * 0.5f, (float)yS + (float)hTx * 0.66f, cuF * 0.42f, warn ? cOrange : cGreen);
				int sx = x0 + cq(1.5f);
				const std::wstring dot = L"  \u00B7  ";
				for (size_t i = 0; i < right.size(); i++) {
					const InfoBadge& b = right[i];
					const int w = width(fTx, b.t), wd = i ? width(fTx, dot) : 0;
					if (sx + wd + w > maxR) break;
					if (i) { text(fTx, sx, yS, cDim, dot); sx += wd; }
					text(fTx, sx, yS, b.yellow ? cYellowB : (b.hot ? cKnob : cTextSel), b.t);
					sx += w;
				}
			}

			// right: the four dials
			{
				const int yNum = (int)(cyD - cuF * 0.9f) - hBig * 5 / 8, yUnit = (int)(cyD + R * 0.30f), yLab = (int)(cyD + R * 1.02f);
				for (int i = 0; i < 4; i++) {
					const float cx = dialX(i);
					std::wstring num, suf, unit, lab;
					D3DCOLOR cNum = cTitle;
					if (i == 0) {
						lab = L"DIMMING"; cNum = cKnob;
						if (m_dpOn) { num = std::format(L"{:.1f}", dimX); suf = L"x"; unit = share < 0.999f ? L"dimmed" : L"full laser"; }
						else { num = L"-"; unit = nm + L" off"; }
						dialArc(cx, cyD, R, sw, m_dpOn ? (dimX - 1.0f) / (float)(deep - 1) : 0.0f, cKnob, true);
						const std::wstring e0 = L"none", e1 = std::format(L"{}x", deep);
						const int yE = (int)(cyD + R * 0.80f);
						text(fHd, (int)(cx - R * 0.86f) - width(fHd, e0) / 2, yE, cDim, e0);
						text(fHd, (int)(cx + R * 0.86f) - width(fHd, e1) / 2, yE, cDim, e1);
					} else if (i == 1) {
						const bool dl = m_dpOn && m_dlShown;
						lab = dl ? (m_aiShown ? L"AI LIFT" : L"AREA LIFT") : L"LIFT";
						// 2.262.1: with Per area / AI per area: how much of the available lift the picture uses, averaged over it
						// (LiftAvg, measured each frame the banner shows); with the whole picture: the one lift
						const bool laNow = dl && m_laAvg >= 0.0f && GetTickCount64() - m_laT < 1500;
						float fr = 0.0f;
						if (!m_dpOn) { num = L"-"; unit = nm + L" off"; }
						else if (dl) {
							if (laNow) { num = std::format(L"{:.0f}", m_laAvg * 100.0f); suf = L"%"; fr = m_laAvg; } else num = L"-";
							unit = L"of the lift used";
						} else {
							num = std::format(L"{:.1f}", liftX); suf = L"x"; unit = L"whole picture";
							fr = liftMax > 1.001f ? (liftX - 1.0f) / (liftMax - 1.0f) : 0.0f;
						}
						dialArc(cx, cyD, R, sw, fr, cAccent, true);
					} else if (i == 2) {
						lab = L"CURRENTS R G B";
						const int c = cgView ? m_view.dpCur : 0;
						const int cr = (c >> 20) & 1023, cg = (c >> 10) & 1023, cb = c & 1023;
						const float sw3 = sw * 0.7f;
						dialArc(cx, cyD, R, sw3, c > 0 ? cr / 1023.0f : 0.0f, cRingR, true);
						dialArc(cx, cyD, R - sw, sw3, c > 0 ? cg / 1023.0f : 0.0f, cRingG, true);
						dialArc(cx, cyD, R - sw * 2.0f, sw3, c > 0 ? cb / 1023.0f : 0.0f, cRingB, true);
						if (c > 0) {
							const int h3 = hMid * 21 / 20;
							int ty = (int)cyD - h3 * 3 / 2 - hMid / 8;
							ctext(fMid, cx, ty, cRingR, std::format(L"{}", cr)); ty += h3;
							ctext(fMid, cx, ty, cRingG, std::format(L"{}", cg)); ty += h3;
							ctext(fMid, cx, ty, cRingB, std::format(L"{}", cb));
						} else num = L"-";
					} else {
						lab = L"GPU";
						if (m_loadGpu >= 0) { num = std::format(L"{}", m_loadGpu); suf = L"%"; }
						else num = L"-";
						if (m_loadMs > 0.0f) unit = std::format(L"render {:.1f} ms", m_loadMs);
						dialArc(cx, cyD, R, sw, m_loadGpu >= 0 ? m_loadGpu / 100.0f : 0.0f, m_loadGpu > 85 ? cOrange : cGreen, true);
					}
					if (!num.empty()) numText(cx, yNum, cNum, num, suf);
					if (!unit.empty()) ctext(fTx, cx, yUnit, cSub, unit);
					ctext(fLab, cx, yLab, cTextSel, lab);
				}
			}

			// the applied-now row
			{
				text(fHd, x0, yAp + (hp - hHd * 5 / 4) / 2, cSub, apHead);
				for (const auto& a : aps) {
					const D3DCOLOR c = a.st == 0 ? cGreen : a.st == 1 ? cOrange : D3DCOLOR_XRGB(96, 104, 120);
					fillRound(a.x, a.y, a.x + a.w, a.y + hp, hp / 2, soft(c, 44));
					edgeRound(a.x, a.y, a.x + a.w, a.y + hp, hp / 2, std::max(2, cu / 8), c);
					const float icx = (float)a.x + hp * 0.5f, icy = (float)a.y + hp * 0.5f, ir = hp * 0.32f, t = std::max(2.0f, ir * 0.34f);
					disc(icx, icy, ir, c);
					if (a.st == 0) { sg(icx - ir * 0.50f, icy + ir * 0.02f, icx - ir * 0.12f, icy + ir * 0.40f, t, cInk); sg(icx - ir * 0.12f, icy + ir * 0.40f, icx + ir * 0.52f, icy - ir * 0.36f, t, cInk); }
					else if (a.st == 1) { sg(icx, icy - ir * 0.58f, icx, icy + ir * 0.14f, t, cInk); sg(icx, icy + ir * 0.36f, icx, icy + ir * 0.62f, t, cInk); }
					else sg(icx - ir * 0.46f, icy, icx + ir * 0.46f, icy, t, cInk);
					text(fTx, a.x + hp, a.y + (hp - hTx * 5 / 4) / 2, a.st == 2 ? cSub : cTextSel, a.t);
				}
			}

			// the tiles
			if (more) {
				static const D3DCOLOR kTile[kCols] = { D3DCOLOR_XRGB(201, 210, 226), D3DCOLOR_XRGB(90, 169, 255), D3DCOLOR_XRGB(255, 138, 60), D3DCOLOR_XRGB(180, 140, 255), D3DCOLOR_XRGB(123, 224, 165) };
				// a line that starts with one of these is drawn as "label ... value"
				static const wchar_t* kKeys[] = { L"Audio:", L"Subtitles:", L"LUT:", L"Picture area", L"Laser via", L"Look-ahead", L"Matrix", L"Transfer", L"Chroma", L"Master", L"MaxCLL", L"MaxFALL", L"Scale", L"Gamut", L"Firmware", L"ClipBee", L"RIFE", L"ClipBit" };
				const D3DCOLOR cCard = pm(244, cdR, cdG, cdB), cLine = pm(20, 255, 255, 255);
				const int rr = cq(1.2f);
				for (int sl = 0; sl < kCols; sl++) {
					const Tile& t = tiles[sl];
					const int tx = x0 + sl * (tW + tGap), ty = yTiles;
					const D3DCOLOR cc = kTile[sl];
					fillRound(tx, ty, tx + tW, ty + tH, rr, t.g ? cc : cCard);
					fill(tx, ty + tBar, tx + tW, ty + tBar + rr, cCard);
					fillRound(tx, ty + tBar, tx + tW, ty + tH, rr, cCard);
					if (!t.g) continue;
					const int ix = tx + tPad, iw = tW - tPad * 2;
					text(fHd, ix, ty + tHeadY, cc, fit(fHd, t.name, iw));
					if (!t.hero.empty()) text(fMid, ix, ty + tHeroY, cTitle, fit(fMid, t.hero, iw));
					int y = ty + tRowsY, n = 0;
					for (size_t i = 0; i < t.g->items.size() && n < sTR; i++) {
						if ((int)i == t.skip) continue;
						const InfoItem& it = t.g->items[i];
						const int yt = y + (tRow - hRow * 5 / 4) / 2;
						if (it.k == 4) text(fHd, ix, y + (tRow - hHd * 5 / 4) / 2, cc, fit(fHd, it.t, iw));
						else {
							const D3DCOLOR cv = it.k == 1 ? cKnob : it.k == 2 ? cOrange : cTextSel;
							std::wstring key, val;
							for (const wchar_t* p : kKeys) {
								const size_t kn = wcslen(p);
								if (it.t.size() > kn + 1 && it.t.compare(0, kn, p) == 0 && it.t[kn] == L' ') { key.assign(p, p[kn - 1] == L':' ? kn - 1 : kn); val = it.t.substr(kn + 1); break; }
							}
							if (!key.empty() && width(fRow, key) + width(fRow, val) + cq(1.0f) <= iw) {
								text(fRow, ix, yt, cSub, key);
								text(fRow, ix + iw - width(fRow, val), yt, cv, val);
							} else text(fRow, ix, yt, cv, fit(fRow, (it.k == 2 ? L"! " : L"") + it.t, iw));
							fill(ix, y + tRow - std::max(1, cu / 12), ix + iw, y + tRow, cLine);
						}
						y += tRow; n++;
					}
				}
			}
		}
		const int colsY = by0 + padY + bhB + u * 9 / 10;   // the advanced banner's
		const int advH = adv ? hL * 17 : 0;   // 2.154.2: the advanced row
		const int bh = std::max(adv ? (colsY - by0) + colsH + u / 2 + advH : cpBottom - by0, sBh);   // 2.263.0
		sBh = bh;
		// 2.175.0: the banner is a floating rounded bar with a thin edge (was a full-width square panel with an accent line under it)
		if (adv) {
			fillRound(bx0 + u / 2, by0 + u / 4, bx1 - u / 2, by0 + bh, u, cPanel);
			edgeRound(bx0 + u / 2, by0 + u / 4, bx1 - u / 2, by0 + bh, u, std::max(1, u / 12), cRule);
		}   // 2.262.0: without the advanced row the Cockpit above has drawn the top (the rounded strip of 2.200.0 is gone)
		bool ksSrc = false;
		for (const auto& g : groups) if (g.name == L"KALEIDESCAPE") ksSrc = true;

		auto badgeW = [&](CD3D11Font& f, int fh, const InfoBadge& b) { return std::max(width(f, b.t), b.wide.empty() ? 0 : width(f, b.wide)) + fh * 4 / 5; };
		auto badge = [&](CD3D11Font& f, int fh, int x, int y, int h, const InfoBadge& b) {
			const int w = badgeW(f, fh, b);
			fillRound(x, y, x + w, y + h, h / 2, b.yellow ? cYellowB : (b.hot ? cOrange : cSelBar));   // 2.175.0: a pill, no white edge
			text(f, x + (w - width(f, b.t)) / 2, y + (h - fh * 5 / 4) / 2, (b.hot || b.yellow) ? cInk : cTextSel, b.t);
			return x + w;
		};
		if (adv) {   // 2.262.0: the badge strip stays with the advanced banner only
			const int bgap = u * 3 / 5;
			int x = bx0 + padX;
			x = (ksSrc ? ksMark(x, by0 + padY - bhB / 10, bhB * 6 / 5) : cgShield(x, by0 + padY - bhB / 10, bhB * 6 / 5)) + u * 3 / 4;   // 2.200.0
			for (const auto& b : left) x = badge(fB, hB, x, by0 + padY, bhB, b) + bgap;
			// The status badges at the same size when they fit, else smaller.
			int wBig = 0;
			for (const auto& b : right) wBig += badgeW(fB, hB, b) + bgap;
			if (x + u * 2 + wBig > bx1 - padX) sBadgeSmall = true;
			const bool big = !sBadgeSmall;
			CD3D11Font& fR = big ? fB : fT;
			const int hR = big ? hB : hT, bhR = big ? bhB : bhT;
			int xr = bx1 - padX;
			const int ry = by0 + padY + (bhB - bhR) / 2;
			for (const auto& b : right) {
				const int w = badgeW(fR, hR, b);
				if (xr - w < x + u) break;   // no room left beside the left badges
				badge(fR, hR, xr - w, ry, bhR, b);
				xr -= w + bgap;
			}
		}
		if (adv) {   // 2.263.0: the columns are the advanced banner's only (the Cockpit draws its tiles above)
			int y = colsY;
			for (size_t b = 0; b < kBands; b++) {
				const int yBot = y + headH + bandRows[b] * rowH;
				// the rules between the columns, at the same places on both rows
				// 2.175.0: no rules between the columns
				for (const size_t gi : bands[b]) {
					const InfoGroup& g = groups[gi];
					const int x = bx0 + padX + (slotOf[gi] % kCols) * (colWAll + gapC);
					text(fG, x, y, cSub, fit(fG, g.name, colWAll));   // 2.175.0: a plain grey label (was an accent heading with a triangle)
					int iy = y + headH;
					int n = 0;
					for (const auto& it : g.items) {
						if (n++ >= bandRows[b]) break;
						int ix = x;
						if (it.k == 4) {
							// 2.155.2: a sub-heading inside the column, like the group's own
							text(fG, x, iy + (rowH - hG * 5 / 4) / 2, cSub, it.t);
							iy += rowH;
							continue;
						}
						if (it.k == 2) {
							// Worth a look: an orange box with "!", so it doesn't rest on colour alone.
							const int by = iy + (hL * 5 / 4 - warnW) / 2;
							fillRound(ix, by, ix + warnW, by + warnW, u / 5, cOrange);
							edgeRound(ix, by, ix + warnW, by + warnW, u / 5, 1, cWhite);
							text(fG, ix + (warnW - width(fG, L"!")) / 2, by + (warnW - hG * 5 / 4) / 2, cInk, L"!");
							ix += warnW + hL / 3;
						} else if (it.k == 3) {
							// 2.95.0: ClipBee, with its logo
							ix = bee(ix, iy + hL / 16, hL * 9 / 8) + hL / 3;
						}
						text(fL, ix, iy, (it.k == 1 || it.k == 3) ? cKnob : cTextSel, fit(fL, it.t, colWAll - (ix - x)));
						iy += rowH;
					}
				}
				y = yBot + u / 2;
			}
		}
		// ---- 2.154.2: the advanced row (Settings > General > Advanced banner) -----------
		// Left: the tone curve of this scene, measured from the shader (source nits on a PQ
		// scale, 0 to 4000, against the nits it sends to the display). Middle: the LUT's
		// measured primaries on the xy chart against BT.2020 and BT.709. Right: the figures.
		// Red, blue and yellow, each with a white outline.
		if (adv) {
			const D3DCOLOR cR = D3DCOLOR_XRGB(220, 40, 40), cB = D3DCOLOR_XRGB(40, 110, 230), cY = D3DCOLOR_XRGB(240, 200, 30);
			const D3DCOLOR cGrid = D3DCOLOR_XRGB(70, 72, 78), cSoft = D3DCOLOR_XRGB(160, 162, 170);
			auto seg = [&](float x1, float y1, float x2, float y2, float t, D3DCOLOR c) {
				const float dx = x2 - x1, dy = y2 - y1, l = std::sqrt(dx * dx + dy * dy);
				if (l < 0.01f) return;
				const float nx = dy / l * t * 0.5f, ny = -dx / l * t * 0.5f;   // clockwise, as the quad's rectangles are (the other way round is culled)
				quad(x1 + nx, y1 + ny, x2 + nx, y2 + ny, x2 - nx, y2 - ny, x1 - nx, y1 - ny, c);
			};
			const float lw = std::max(2.0f, u / 6.0f), ow = lw + std::max(2.0f, u / 6.0f);
			auto oseg = [&](float x1, float y1, float x2, float y2, D3DCOLOR c) { seg(x1, y1, x2, y2, ow, cWhite); seg(x1, y1, x2, y2, lw, c); };
			auto pq = [](float nits) {   // ST 2084 code of nits
				const float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
				const float y = std::pow(std::clamp(nits / 10000.0f, 0.0f, 1.0f), m1);
				return std::pow((c1 + c2 * y) / (1.0f + c3 * y), m2);
			};
			const int ay0 = colsY + colsH + u / 2, ah = advH - u;
			fill(bx0 + padX, ay0 - u / 4, bx1 - padX, ay0 - u / 4 + std::max(1, u / 12), cRule);
			const int titleH = hG * 3 / 2;
			const int gh = ah - titleH - hL * 2;   // the charts' height (room for axis labels)
			// -- tone curve
			{
				const int gx = bx0 + padX + hL * 2, gy = ay0 + titleH, gw = std::min(colWAll * 2 - hL * 2, gh * 2);
				tri(bx0 + padX, ay0 + (hG * 5 / 4 - hG * 3 / 5) / 2, hG * 3 / 5, cAccent);
				text(fG, bx0 + padX + hG, ay0, cAccent, L"TONE CURVE (THIS SCENE)");
				fill(gx, gy, gx + gw, gy + gh, D3DCOLOR_XRGB(20, 22, 26));
				const float white = (float)m_iSDRDisplayNits;
				const float yMax = std::max(white, 1.0f) * 1.1f;
				auto X = [&](float nits) { return gx + gw * std::clamp(pq(nits) / kTcPqMax, 0.0f, 1.0f); };
				auto Y = [&](float nits) { return gy + gh - gh * std::clamp(nits / yMax, 0.0f, 1.0f); };
				for (float n : { 10.0f, 100.0f, 1000.0f, 4000.0f }) {
					fill((int)X(n), gy, (int)X(n) + 1, gy + gh, cGrid);
					const std::wstring t = n >= 1000.0f ? std::format(L"{:.0f}k", n / 1000.0f) : std::format(L"{:.0f}", n);
					text(fL, (int)X(n) - width(fL, t) / 2, gy + gh + hL / 6, cSoft, t);
				}
				for (int k = 1; k <= 4; k++) fill(gx, (int)Y(white * k / 4.0f), gx + gw, (int)Y(white * k / 4.0f) + 1, cGrid);
				text(fL, gx - width(fL, std::format(L"{}", m_iSDRDisplayNits)) - hL / 4, (int)Y(white) - hL / 2, cSoft, std::format(L"{}", m_iSDRDisplayNits));
				text(fL, gx - width(fL, L"0") - hL / 4, gy + gh - hL / 2, cSoft, L"0");
				text(fL, gx + gw / 2 - width(fL, L"source nits") / 2, gy + gh + hL, cSoft, L"source nits");
				// no change (1:1) up to the display's white, dashed
				for (int i = 0; i < 24; i += 2) {
					const float a = (float)i / 24, b = (float)(i + 1) / 24;
					const float na = a * white, nb = b * white;
					seg(X(na), Y(na), X(nb), Y(nb), std::max(1.0f, u / 10.0f), cSoft);
				}
				// the display's white (blue) and the source's MaxCLL (yellow)
				oseg((float)gx, Y(white), (float)(gx + gw), Y(white), cB);
				const UINT cllN = m_hdr10Cll ? m_hdr10Cll : (m_Dovi.bValid ? (UINT)m_DoviMaxContentLightLevel : 0u);
				if (cllN > 0) oseg(X((float)cllN), (float)gy, X((float)cllN), (float)(gy + gh), cY);
				if (m_tcHave) {
					auto nitsAt = [&](int i) {   // the PQ code of sample i back to nits
						const float v = kTcPqMax * (float)i / (float)(kTcN - 1);
						const float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
						const float p = std::pow(v, 1.0f / m2);
						return 10000.0f * std::pow(std::max(p - c1, 0.0f) / (c2 - c3 * p), 1.0f / m1);
					};
					for (int i = 1; i < kTcN; i++) seg(X(nitsAt(i - 1)), Y(m_tcNits[i - 1]), X(nitsAt(i)), Y(m_tcNits[i]), ow, cWhite);
					for (int i = 1; i < kTcN; i++) seg(X(nitsAt(i - 1)), Y(m_tcNits[i - 1]), X(nitsAt(i)), Y(m_tcNits[i]), lw, cR);
				} else {
					const std::wstring t = m_pPSCorrection && m_bCorrPqCodes ? L"measuring..." : L"no tone mapping (SDR or passthrough)";
					text(fL, gx + gw / 2 - width(fL, t) / 2, gy + gh / 2 - hL / 2, cSoft, t);
				}
				// key
				int kx = gx + gw + hL, ky = gy;
				auto key = [&](D3DCOLOR c, const std::wstring& t) {
					oseg((float)kx, (float)(ky + hL * 5 / 8), (float)(kx + hL * 3 / 2), (float)(ky + hL * 5 / 8), c);
					text(fL, kx + hL * 2, ky, cTextSel, t); ky += hL * 3 / 2;
				};
				key(cR, L"Tone curve");
				key(cB, std::format(L"Display white {} nits", m_iSDRDisplayNits));
				if (cllN > 0) key(cY, std::format(L"MaxCLL {}", cllN));
				text(fL, kx, ky, cSoft, L"Dashed: no change"); ky += hL * 3 / 2;
				if (m_bMLFeaturesReady) { text(fL, kx, ky, cTextSel, std::format(L"Scene average {:.0f} nits", std::max(0.0f, m_MLMeanNitsRaw))); ky += hL * 3 / 2; }
				if (m_tcHave) {
					// a second column, halfway to the primaries
					kx = kx + std::max(hL * 12, (bx0 + padX + 3 * (colWAll + gapC) - kx) / 2);
					ky = gy;
					// what some source levels become (read off the measured samples)
					auto outAt = [&](float nits) {
						const float pf = pq(nits) / kTcPqMax * (kTcN - 1);
						const int i0 = std::clamp((int)pf, 0, kTcN - 2);
						const float f = std::clamp(pf - i0, 0.0f, 1.0f);
						return m_tcNits[i0] + f * (m_tcNits[i0 + 1] - m_tcNits[i0]);
					};
					text(fL, kx, ky, cAccent, L"Source -> sent"); ky += hL * 3 / 2;
					for (float n : { 10.0f, 50.0f, 100.0f, 200.0f, 500.0f, 1000.0f, 4000.0f }) {
						text(fL, kx, ky, cTextSel, std::format(L"{:.0f} -> {:.0f} nits", n, outAt(n))); ky += hL * 5 / 4;
					}
				}
			}
			// -- primaries
			{
				const int cx0 = bx0 + padX + 3 * (colWAll + gapC);
				tri(cx0, ay0 + (hG * 5 / 4 - hG * 3 / 5) / 2, hG * 3 / 5, cAccent);
				text(fG, cx0 + hG, ay0, cAccent, L"PRIMARIES (LUT)");
				const int gy = ay0 + titleH, side = gh;
				const float sc = side / 0.9f;
				const int gx = cx0 + hL * 2;
				fill(gx, gy, gx + (int)(0.8f * sc), gy + side, D3DCOLOR_XRGB(20, 22, 26));
				auto PX = [&](float x) { return gx + x * sc; };
				auto PY = [&](float y) { return gy + side - y * sc; };
				for (int i = 1; i < 8; i++) fill((int)PX(i / 10.0f), gy, (int)PX(i / 10.0f) + 1, gy + side, cGrid);
				for (int i = 1; i < 9; i++) fill(gx, (int)PY(i / 10.0f), gx + (int)(0.8f * sc), (int)PY(i / 10.0f) + 1, cGrid);
				auto triangle = [&](const float* p, D3DCOLOR c) {
					for (int i = 0; i < 3; i++) { const int j = (i + 1) % 3; oseg(PX(p[i * 2]), PY(p[i * 2 + 1]), PX(p[j * 2]), PY(p[j * 2 + 1]), c); }
				};
				const float b2020[6] = { 0.708f, 0.292f, 0.170f, 0.797f, 0.131f, 0.046f }, b709[6] = { 0.64f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f };
				triangle(b2020, cB);
				triangle(b709, cY);
				const bool havePrim = m_view.primOk == 1;
				const bool haveL = havePrim && m_view.primLOk == 1;   // 2.155.2
				if (havePrim) {
					const float pr[6] = { m_view.prim[0], m_view.prim[1], m_view.prim[2], m_view.prim[3], m_view.prim[4], m_view.prim[5] };
					if (haveL) {
						// raw thin and dashed (what the projector reaches), through the LUT solid
						for (int i = 0; i < 3; i++) {
							const int j = (i + 1) % 3;
							const float x1 = PX(pr[i * 2]), y1 = PY(pr[i * 2 + 1]), x2 = PX(pr[j * 2]), y2 = PY(pr[j * 2 + 1]);
							for (int k = 0; k < 16; k += 2)
								seg(x1 + (x2 - x1) * k / 16, y1 + (y2 - y1) * k / 16, x1 + (x2 - x1) * (k + 1) / 16, y1 + (y2 - y1) * (k + 1) / 16, lw * 0.6f, cR);
						}
						const float pl[6] = { m_view.primL[0], m_view.primL[1], m_view.primL[2], m_view.primL[3], m_view.primL[4], m_view.primL[5] };
						triangle(pl, cR);
					} else {
						triangle(pr, cR);
					}
					const float wx = m_view.prim[6], wy = m_view.prim[7];
					if (wx > 0 && wy > 0) { const float r = hL / 4.0f; fill((int)(PX(wx) - r - 1), (int)(PY(wy) - r - 1), (int)(PX(wx) + r + 1), (int)(PY(wy) + r + 1), cInk); fill((int)(PX(wx) - r), (int)(PY(wy) - r), (int)(PX(wx) + r), (int)(PY(wy) + r), cWhite); }
				} else {
					text(fL, gx + hL, gy + side / 2, cSoft, L"no primaries in this LUT's file");
				}
				// figures: the key and the state, then the readings beside them
				int tx = gx + (int)(0.8f * sc) + hL * 3 / 2, ty = gy;
				const int colW2 = std::max(hL * 10, (bx1 - padX - tx) / 2);
				auto aline = [&](D3DCOLOR c, const std::wstring& t) { text(fL, tx, ty, c, fit(fL, t, colW2 - hL / 2)); ty += hL * 3 / 2; };
				auto key = [&](D3DCOLOR c, const std::wstring& t) {
					oseg((float)tx, (float)(ty + hL * 5 / 8), (float)(tx + hL * 3 / 2), (float)(ty + hL * 5 / 8), c);
					text(fL, tx + hL * 2, ty, cTextSel, fit(fL, t, colW2 - hL * 5 / 2)); ty += hL * 3 / 2;
				};
				key(cR, haveL ? L"Through the LUT" : L"Projector (measured)");
				if (haveL) aline(cSoft, L"Dashed: raw");
				key(cB, L"BT.2020");
				key(cY, L"BT.709");
				ty += hL / 2;
				aline(m_bGamutMapOn ? cKnob : cSoft, m_bGamutMapOn ? L"Gamut mapped to these" : L"Gamut mapping off");
				if (havePrim) {
					tx += colW2; ty = gy;
					aline(cAccent, haveL ? L"x, y   raw  /  through LUT" : L"Measured x, y");
					const wchar_t* nm[3] = { L"Red", L"Green", L"Blue" };
					for (int i = 0; i < 3; i++) {
						if (haveL) aline(cTextSel, std::format(L"{:<6}{:.3f} {:.3f} / {:.3f} {:.3f}", nm[i], m_view.prim[i * 2], m_view.prim[i * 2 + 1], m_view.primL[i * 2], m_view.primL[i * 2 + 1]));
						else aline(cTextSel, std::format(L"{:<6}{:.4f}  {:.4f}", nm[i], m_view.prim[i * 2], m_view.prim[i * 2 + 1]));
					}
					if (m_view.prim[6] > 0) aline(cTextSel, std::format(L"White  {:.4f}  {:.4f}", m_view.prim[6], m_view.prim[7]));
					ty += hL / 2;
					aline(cAccent, L"Coverage (xy)");
					aline(cTextSel, std::format(L"BT.2020 {:.1f}%", m_view.primCov[0]));
					aline(cTextSel, std::format(L"DCI-P3 {:.1f}%   BT.709 {:.1f}%", m_view.primCov[1], m_view.primCov[2]));
				}
			}
		}
	}

	const int x0 = video.left + u * 2;
	if (m_ClipGuard.OverlayVisible()) {
		const CClipGuard::OvModel m = m_ClipGuard.Overlay();
		const int pad = u, rowH = u * 3 / 2, headH = u * 7 / 4, titleH = u * 5 / 2, keyH = u * 4 / 3, lineH = u * 5 / 4;
		const int nameX = pad + u * 3 / 2;
		// Fixed width: set by the setting names, the widest value any setting can
		// show, the keys and the title, never by the changing readout, so the panel
		// doesn't jump. Readout lines that don't fit wrap onto more lines.
		int wNames = 0;
		for (const auto& r : m.rows) {
			if (r.heading) continue;
			wNames = std::max(wNames, width(fM, r.name));
		}
		const int wVals = std::max(std::max(std::max(width(fM, L"Side by side"), width(fM, L"Restart & update")), width(fM, L"High Performance")), width(fM, L"6 frames (Kaleidescape)")) + u * 2;   // and the < > arrows
		int wKey = 0, wWhat = 0;
		for (const auto& k : m.keys) {
			wKey = std::max(wKey, width(fS, k.key));
			wWhat = std::max(wWhat, width(fS, k.what));
		}
		const int keyCol = wKey + u + u / 2 + wWhat + u;
		int pw = std::max(nameX + wNames + u * 2 + wVals + pad + u / 2, pad * 2 + keyCol * 2);
		pw = std::max(pw, pad * 2 + width(fT, L"ClipGuard+") + u + width(fS, m.version));
		pw = std::max(pw, u * 22);
		// Readout lines wrapped to the panel at spaces.
		struct WLine { std::wstring text; int style; };
		std::vector<WLine> wl;
		for (const auto& l : m.lines) {
			CD3D11Font& f = l.style == 2 ? fS : fM;
			const int avail = pw - pad * 2;
			std::wstring cur, word;
			const std::wstring src = l.text + L" ";
			for (wchar_t ch : src) {
				if (ch != L' ') { word += ch; continue; }
				if (word.empty()) continue;
				const std::wstring tryLine = cur.empty() ? word : cur + L" " + word;
				if (!cur.empty() && width(f, tryLine) > avail) {
					wl.push_back({ cur, l.style });
					cur = L"  " + word;
				} else {
					cur = tryLine;
				}
				word.clear();
			}
			if (!cur.empty() || l.text.empty()) wl.push_back({ cur, l.style });
		}
		// Fixed height too: the readout always takes kReadoutLines lines (blank
		// below when there is less), and anything beyond is cut with "...", so
		// the panel never grows or shrinks.
		constexpr size_t kReadoutLines = 9;
		if (wl.size() > kReadoutLines) {
			wl.resize(kReadoutLines);
			wl.back().text += L" ...";
		}
		// The selected setting's explanation: always kHelpLines small lines
		// (blank below when it is shorter), so the panel keeps its size as the
		// selection moves.
		constexpr size_t kHelpLines = 4;
		const int helpH = u * 11 / 10;
		std::vector<std::wstring> hl;
		{
			const int avail = pw - pad * 2 - u;
			std::wstring cur, word;
			const std::wstring src = m.help + L" ";
			for (wchar_t ch : src) {
				if (ch != L' ') { word += ch; continue; }
				if (word.empty()) continue;
				const std::wstring tryLine = cur.empty() ? word : cur + L" " + word;
				if (!cur.empty() && width(fS, tryLine) > avail) {
					hl.push_back(cur);
					cur = word;
				} else {
					cur = tryLine;
				}
				word.clear();
			}
			if (!cur.empty()) hl.push_back(cur);
			if (hl.size() > kHelpLines) {
				hl.resize(kHelpLines);
				hl.back() += L" ...";
			}
		}
		int ph = titleH + headH + (int)((m.keys.size() + 1) / 2) * keyH + u / 2 + (int)kReadoutLines * lineH + pad;
		ph += u / 2 + (int)kHelpLines * helpH + u / 4;
		for (const auto& r : m.rows) ph += r.heading ? headH : rowH;

		// Bottom left of the active picture; pinned to its top if it doesn't fit.
		int px = x0, py = actBot - u - ph;
		if (py < actTop + u) py = actTop + u;
		if (py + ph > rtSize.cy) py = std::max(0, (int)rtSize.cy - ph);
		const int rad = u * 3 / 4, edge = std::max(1, u / 16);

		fillRound(px, py, px + pw, py + ph, rad, cPanel);
		edgeRound(px, py, px + pw, py + ph, rad, edge, cEdge);

		// Title: an orange bar, the name in bold and the version.
		fill(px + pad / 2, py + u / 2, px + pad / 2 + std::max(3, u / 5), py + u * 2, cAccent);
		const int tx = px + pad + u / 2;
		text(fT, tx, py + u / 2, cTitle, m.title);
		text(fS, tx + width(fT, m.title) + u / 2, py + u / 2 + (u * 3 / 2 - u * 4 / 5), cDim, m.version);
		int y = py + titleH;
		fill(px + pad, y - u / 3, px + pw - pad, y - u / 3 + 1, cRule);

		for (const auto& r : m.rows) {
			if (r.heading) {
				heading(px + pad, y + u / 2, r.name);
				y += headH;
				continue;
			}
			const int vx1 = px + pw - pad - u / 2;
			if (r.selected) {
				// The selected row: a grey bar, and orange < > around the value.
				const int bx0 = px + u / 2, bx1 = px + pw - u / 2, by0 = y - u / 8, by1 = y + rowH - u / 8;
				fillRound(bx0, by0, bx1, by1, u / 4, cSelBar);
				const int wv = width(fM, r.value), wa = width(fM, L">");
				text(fM, vx1 - wa, y, cAccent, L">");
				text(fM, vx1 - wa - u / 2 - wv, y, rowColor(r.style, true), r.value);
				text(fM, vx1 - wa - u / 2 - wv - u / 2 - width(fM, L"<"), y, cAccent, L"<");
			} else {
				text(fM, vx1 - width(fM, r.value), y, rowColor(r.style, false), r.value);
			}
			text(fM, px + nameX, y, r.selected ? cTextSel : cText, r.name);
			y += rowH;
		}

		// The selected setting's explanation, in a fixed box under the settings.
		fill(px + pad, y + u / 4, px + pw - pad, y + u / 4 + 1, cRule);
		y += u / 2;
		for (size_t i = 0; i < hl.size(); i++) {
			text(fS, px + pad + u / 2, y + (int)i * helpH, cSub, hl[i]);
		}
		y += (int)kHelpLines * helpH + u / 4;

		// Keys, two columns of small key caps.
		heading(px + pad, y + u / 2, L"KEYS");
		y += headH;
		for (size_t i = 0; i < m.keys.size(); i++) {
			const int kx = px + pad + (int)(i % 2) * keyCol, ky = y + (int)(i / 2) * keyH;
			const int kw = width(fS, m.keys[i].key);
			const int capH = u;
			fillRound(kx, ky, kx + kw + u / 2, ky + capH, u / 6, cKeyCap);
			edgeRound(kx, ky, kx + kw + u / 2, ky + capH, u / 6, 1, cKeyEdge);
			text(fS, kx + u / 4, ky + (capH - u * 4 / 5) / 2, cKeyText, m.keys[i].key);
			text(fS, kx + kw + u, ky + (capH - u * 4 / 5) / 2, cSub, m.keys[i].what);
		}
		y += (int)((m.keys.size() + 1) / 2) * keyH;
		fill(px + pad, y + u / 4, px + pw - pad, y + u / 4 + 1, cRule);
		y += u / 2;

		// Readout.
		for (const auto& l : wl) {
			text(l.style == 2 ? fS : fM, px + pad, y + u / 8, lineColor(l.style), l.text);
			y += lineH;
		}
	} else {
		// Overlay hidden: the log note (F11) alone, on a small dark backing.
		const std::wstring note = m_ClipGuard.LogNote();
		if (!note.empty()) {
			const int ny = std::clamp(actBot - u * 2, 0, std::max(0, (int)rtSize.cy - u * 2));
			fillRound(x0 - u / 2, ny - u / 3, x0 + width(fM, note) + u / 2, ny + u * 4 / 3, u / 3, cPanel);
			text(fM, x0, ny, cText, note);
		}
	}
	if (m_ClipGuard.ShowViewNote()) {
		// Above the picture: in the top letterbox bar (Side by side: the black above
		// the half-size pictures), else above the video, else at the picture's top.
		const int lineH = u * 5 / 4, margin = u / 2;
		const float vh = (float)video.Height();
		const int topPx = (m_ClipGuard.View() == 3) ? (int)(0.25f * vh + 0.5f * m_ClipGuard.TopBarFrac() * vh) : (int)(m_ClipGuard.TopBarFrac() * vh);
		int ny;
		if (topPx >= lineH + margin) {
			ny = video.top + (topPx - lineH) / 2;
		} else if (video.top >= lineH + 4) {
			ny = video.top - lineH - 2;
		} else {
			ny = video.top + margin;
		}
		text(fM, x0, ny, cText,
			L"For evaluation only: this view changes the picture, so the projector's laser dimming behaves differently than in Normal view");
	}
}

HRESULT CDX11VideoProcessor::DrawStats(ID3D11Texture2D* pRenderTarget)
{
	if (m_windowRect.IsRectEmpty()) {
		return E_ABORT;
	}

	std::wstring str;
	str.reserve(700);
	str.assign(m_strStatsHeader);
	str.append(m_strStatsDispInfo);
	str += std::format(L"\nGraph. Adapter: {}", m_strAdapterDescription);

	wchar_t frametype = (m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE) ? 'i' : 'p';
	str += std::format(
		L"\nFrame rate    : {:7.3f}{},{:7.3f}",
		m_pFilter->m_DrawStats.GetAverageFps(),
		frametype,
		m_pFilter->m_DrawStats.GetAverageFps()
	);

	str.append(m_strStatsInputFmt);
	if (m_Dovi.bValid && m_Dovi.bHasMMR) {
		str.append(L", MMR");
	}
	str.append(m_strStatsVProc);

	const UINT dstW = m_videoRect.Width();
	const UINT dstH = m_videoRect.Height();
	if (m_iRotation) {
		str += std::format(L"\nScaling       : {}x{} r{}\u00B0> {}x{}", m_srcRectWidth, m_srcRectHeight, m_iRotation, dstW, dstH);
	} else {
		str += std::format(L"\nScaling       : {}x{} -> {}x{}", m_srcRectWidth, m_srcRectHeight, dstW, dstH);
	}
	if (m_srcRectWidth != dstW || m_srcRectHeight != dstH) {
		if (m_D3D11VP.IsReady() && m_bVPScaling && !m_bVPScalingUseShaders) {
			str.append(L" D3D11");
			if (m_bVPUseSuperRes && m_srcRectWidth < dstW && m_srcRectHeight < dstH) {
				str.append(L" SuperResolution*");
			}
		} else {
			str += L' ';
			if (m_strShaderX) {
				str.append(m_strShaderX);
				if (m_strShaderY && m_strShaderY != m_strShaderX) {
					str += L'/';
					str.append(m_strShaderY);
				}
			} else if (m_strShaderY) {
				str.append(m_strShaderY);
			}
		}
	}

	if (m_strCorrection || m_pPostScaleShaders.size() || m_bDitherUsed) {
		str.append(L"\nPostProcessing:");
		if (m_strCorrection) {
			str += std::format(L" {},", m_strCorrection);
		}
		if (m_pPostScaleShaders.size()) {
			str += std::format(L" shaders[{}],", m_pPostScaleShaders.size());
		}
		if (m_bDitherUsed) {
			str.append(L" dither");
		}
		str_trim_end(str, ',');
	}
	str.append(m_strStatsHDR);
	str.append(m_strStatsPresent);

	str += std::format(L"\nFrames        : {:5}, skipped: {}/{}, failed: {}",
		m_pFilter->m_FrameStats.GetFrames(), m_pFilter->m_DrawStats.m_dropped, m_RenderStats.dropped2, m_RenderStats.failed);

	str += std::format(L"\nTimes(ms)     : Copy{:3}, Paint{:3}, Present{:3}",
		m_RenderStats.copyticks    * 1000 / GetPreciseTicksPerSecondI(),
		m_RenderStats.paintticks   * 1000 / GetPreciseTicksPerSecondI(),
		m_RenderStats.presentticks * 1000 / GetPreciseTicksPerSecondI());

	str += std::format(L"\nSync offset   : {:+3} ms", (m_RenderStats.syncoffset + 5000) / 10000);

#if SYNC_OFFSET_EX
	{
		const auto [so_min, so_max] = m_Syncs.MinMax();
		const auto [sod_min, sod_max] = m_SyncDevs.MinMax();
		str += std::format(L", range[{:+3.0f};{:+3.0f}], max change{:+3.0f}/{:+3.0f}",
			so_min / 10000.0f,
			so_max / 10000.0f,
			sod_min / 10000.0f,
			sod_max / 10000.0f);
	}
#endif
#if TEST_TICKS
	str += std::format(L"\n1:{:6.3f}, 2:{:6.3f}, 3:{:6.3f}, 4:{:6.3f}, 5:{:6.3f}, 6:{:6.3f} ms",
		m_RenderStats.t1 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t2 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t3 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t4 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t5 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t6 * 1000 / GetPreciseTicksPerSecond());
#endif

	ID3D11RenderTargetView* pRenderTargetView = nullptr;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (S_OK == hr) {
		SIZE rtSize = m_windowRect.Size();

		m_StatsBackground.Draw(pRenderTargetView, rtSize);

		hr = m_Font3D.Draw2DText(pRenderTargetView, rtSize, m_StatsTextPoint.x, m_StatsTextPoint.y, m_dwStatsTextColor, str.c_str());
		static int col = m_StatsRect.right;
		if (--col < m_StatsRect.left) {
			col = m_StatsRect.right;
		}
		m_Rect3D.Set({ col, m_StatsRect.bottom - 11, col + 5, m_StatsRect.bottom - 1 }, rtSize, D3DCOLOR_XRGB(128, 255, 128));
		m_Rect3D.Draw(pRenderTargetView, rtSize);


		if (CheckGraphPlacement()) {
			m_Underlay.Draw(pRenderTargetView, rtSize);

			m_Lines.Draw();

			m_SyncLine.ClearPoints(rtSize);
			m_SyncLine.AddGFPoints(m_GraphRect.left, m_Xstep, m_Yaxis, m_Yscale,
				m_Syncs.Data(), m_Syncs.OldestIndex(), m_Syncs.Size(), D3DCOLOR_XRGB(100, 200, 100));
			m_SyncLine.UpdateVertexBuffer();
			m_SyncLine.Draw();
		}
		pRenderTargetView->Release();
	}

	return hr;
}

// IMFVideoProcessor

STDMETHODIMP CDX11VideoProcessor::SetProcAmpValues(DWORD dwFlags, DXVA2_ProcAmpValues *pValues)
{
	CheckPointer(pValues, E_POINTER);
	if (m_srcParams.cformat == CF_NONE) {
		return MF_E_TRANSFORM_TYPE_NOT_SET;
	}

	if (dwFlags & DXVA2_ProcAmp_Brightness) {
		m_DXVA2ProcAmpValues.Brightness.ll = std::clamp(pValues->Brightness.ll, m_DXVA2ProcAmpRanges[0].MinValue.ll, m_DXVA2ProcAmpRanges[0].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Contrast) {
		m_DXVA2ProcAmpValues.Contrast.ll = std::clamp(pValues->Contrast.ll, m_DXVA2ProcAmpRanges[1].MinValue.ll, m_DXVA2ProcAmpRanges[1].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Hue) {
		m_DXVA2ProcAmpValues.Hue.ll = std::clamp(pValues->Hue.ll, m_DXVA2ProcAmpRanges[2].MinValue.ll, m_DXVA2ProcAmpRanges[2].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Saturation) {
		m_DXVA2ProcAmpValues.Saturation.ll = std::clamp(pValues->Saturation.ll, m_DXVA2ProcAmpRanges[3].MinValue.ll, m_DXVA2ProcAmpRanges[3].MaxValue.ll);
	}

	if (dwFlags & DXVA2_ProcAmp_Mask) {
		CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

		m_D3D11VP.SetProcAmpValues(&m_DXVA2ProcAmpValues);

		if (!m_D3D11VP.IsReady()) {
			SetShaderConvertColorParams();
		}
	}

	return S_OK;
}

// IMFVideoMixerBitmap

STDMETHODIMP CDX11VideoProcessor::SetAlphaBitmap(const MFVideoAlphaBitmap *pBmpParms)
{
	CheckPointer(pBmpParms, E_POINTER);
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	HRESULT hr = S_FALSE;

	if (pBmpParms->GetBitmapFromDC && pBmpParms->bitmap.hdc) {
		HBITMAP hBitmap = (HBITMAP)GetCurrentObject(pBmpParms->bitmap.hdc, OBJ_BITMAP);
		if (!hBitmap) {
			return E_INVALIDARG;
		}
		DIBSECTION info = {0};
		if (!::GetObjectW(hBitmap, sizeof(DIBSECTION), &info)) {
			return E_INVALIDARG;
		}
		BITMAP& bm = info.dsBm;
		if (!bm.bmWidth || !bm.bmHeight || bm.bmBitsPixel != 32 || !bm.bmBits) {
			return E_INVALIDARG;
		}

		hr = m_TexAlphaBitmap.CheckCreate(m_pDevice, DXGI_FORMAT_B8G8R8A8_UNORM, bm.bmWidth, bm.bmHeight, Tex2D_DefaultShader);
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::SetAlphaBitmap() : CheckCreate() failed with error {}", HR2Str(hr));
		if (S_OK == hr) {
			m_pDeviceContext->UpdateSubresource(m_TexAlphaBitmap.pTexture, 0, nullptr, bm.bmBits, bm.bmWidthBytes, 0);
		}
	} else {
		return E_INVALIDARG;
	}

	m_bAlphaBitmapEnable = SUCCEEDED(hr) && m_TexAlphaBitmap.pShaderResource;

	if (m_bAlphaBitmapEnable) {
		m_AlphaBitmapRectSrc = { 0, 0, (LONG)m_TexAlphaBitmap.desc.Width, (LONG)m_TexAlphaBitmap.desc.Height };
		m_AlphaBitmapNRectDest = { 0, 0, 1, 1 };

		m_pAlphaBitmapVertex.Release();

		hr = UpdateAlphaBitmapParameters(&pBmpParms->params);
	}

	return hr;
}

STDMETHODIMP CDX11VideoProcessor::UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams *pBmpParms)
{
	CheckPointer(pBmpParms, E_POINTER);
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	if (m_bAlphaBitmapEnable) {
		if (pBmpParms->dwFlags & MFVideoAlphaBitmap_SrcRect) {
			m_AlphaBitmapRectSrc = pBmpParms->rcSrc;
			m_pAlphaBitmapVertex.Release();
		}
		if (!m_pAlphaBitmapVertex) {
			HRESULT hr = CreateVertexBuffer(m_pDevice, &m_pAlphaBitmapVertex, m_TexAlphaBitmap.desc.Width, m_TexAlphaBitmap.desc.Height, m_AlphaBitmapRectSrc, 0, false);
			if (FAILED(hr)) {
				m_bAlphaBitmapEnable = false;
				return hr;
			}
		}
		if (pBmpParms->dwFlags & MFVideoAlphaBitmap_DestRect) {
			m_AlphaBitmapNRectDest = pBmpParms->nrcDest;
		}
		DWORD validFlags = MFVideoAlphaBitmap_SrcRect|MFVideoAlphaBitmap_DestRect;

		return ((pBmpParms->dwFlags & validFlags) == validFlags) ? S_OK : S_FALSE;
	} else {
		return MF_E_NOT_INITIALIZED;
	}
}

void CDX11VideoProcessor::SetCallbackDevice()
{
	if (!m_bCallbackDeviceIsSet && m_pDevice && m_pFilter->m_pSub11CallBack) {
		m_bCallbackDeviceIsSet = SUCCEEDED(m_pFilter->m_pSub11CallBack->SetDevice11(m_pDevice));
	}
}

void CDX11VideoProcessor::UpdateSubPic()
{
	ASSERT(m_pDevice);

	if (m_pFilter->m_pSubPicProvider) {
		if (m_pSubPicAllocator) {
			m_pSubPicAllocator->ChangeDevice(m_pDevice);
		}

		if (m_pFilter->m_pSubPicQueue) {
			m_pFilter->m_pSubPicQueue->Invalidate();
			m_pFilter->m_pSubPicQueue->SetSubPicProvider(m_pFilter->m_pSubPicProvider);
		}
	}
}

void CDX11VideoProcessor::SwitchFullScreen(bool set)
{
	m_bFullScreen = set;

	if (HandleHDRToggle()) {
		InitMediaType(&m_pFilter->m_inputMT);
		InitSwapChain(false);
	}
}


// ---- 2.87.0 (Test only, private): Dolby Vision P7 FEL ------------------------

void CDX11VideoProcessor::FelClose()
{
	// 2.87.1: the counts go to fel.log (%LOCALAPPDATA%\\ClipGuard), after the player's line
	if (m_felRing && (m_felHits || m_felMiss)) {
		FelLogLine(std::format("renderer: FEL {}, {} frames added, {} missed, {} EL errors, {} not 10-bit, EL decoder {}, offset {} ms, longest wait {} ms",
			m_felHits ? "composed" : "not composed", m_felHits, m_felMiss, (long)m_felRing->errors, (long)m_felRing->wrongFormat,
			m_felRing->state == 1 ? "running" : (m_felRing->state == -1 ? "missing (LAV version)" : "never started"), m_felOffset / 10000, (m_felMaxWait + 1) * 2).c_str());
	}
	if (m_felRing) UnmapViewOfFile(m_felRing);
	if (m_felMap) CloseHandle(m_felMap);
	m_felRing = nullptr;
	m_felMap = nullptr;
	for (auto& t : m_felTex) t.Release();
	for (auto& v : m_felSrv) v.Release();
	FelUpRelease();   // 2.133.0
	m_pFelConstants.Release();
	m_felW = m_felH = 0;
}

void CDX11VideoProcessor::FelTick(IMediaSample* pSample, bool want)
{
	const DWORD now = GetTickCount();
	if (!m_felRing && want && now - m_felOpenTick > 1000) {
		m_felOpenTick = now;
		const std::wstring name = fel::MapName();
		HANDLE h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
		if (h) {
			void* p = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, fel::kMapBytes);
			if (p && ((fel::Ring*)p)->magic == fel::kMagic && ((fel::Ring*)p)->version == fel::kVersion) {
				m_felMap = h;
				m_felRing = (fel::Ring*)p;
				m_felHits = m_felMiss = m_felConsecMiss = 0;
				m_felOffset = m_felOffsetCand = 0;
				m_felOffsetVotes = 0;
				DLog(L"[FEL] ring open");
			} else {
				if (p) UnmapViewOfFile(p);
				CloseHandle(h);
			}
		}
	}
	if (!m_felRing) {
		if (want) m_felConsecMiss++;
		return;
	}
	InterlockedExchange(&m_felRing->wanted, m_ClipGuard.Fel() ? 1 : 0);
	if (!want) return;
	if (m_felRing->state != 1) {
		m_felConsecMiss++;
		return;
	}
	REFERENCE_TIME rs = 0, re = 0;
	if (FAILED(pSample->GetTime(&rs, &re))) {
		m_felMiss++;
		m_felConsecMiss++;
		return;
	}
	// 2.87.3: when the newest EL picture is older than this frame (and not far
	// behind), wait for it; 2.87.4: up to 40 ms (the engine now holds the frames back).
	bool felHit = FelLookup(rs);
	for (int w = 0; !felHit && w < 20 && m_felRingMax != INT64_MIN && m_felRingMax < rs + m_felOffset
			&& rs + m_felOffset - m_felRingMax < 5000000; w++) {
		Sleep(2);
		felHit = FelLookup(rs);
		if (felHit && w > m_felMaxWait) m_felMaxWait = w;
	}
	if (felHit) {
		m_felHave = true;
		m_felHits++;
		m_felConsecMiss = 0;
	} else {
		m_felMiss++;
		m_felConsecMiss++;
		if (m_felMiss <= 5 || (m_felMiss % 300) == 0) {   // 2.87.2: what the times were
			FelLogLine(std::format("renderer: miss {}: frame {} ms, nearest EL gap {} ms, EL pictures {} to {} ms, offset {} ms, {} written",
				m_felMiss, rs / 10000, m_felLastDelta == INT64_MAX ? 0 : m_felLastDelta / 10000,
				m_felRingMin == INT64_MAX ? 0 : m_felRingMin / 10000, m_felRingMax == INT64_MIN ? 0 : m_felRingMax / 10000,
				m_felOffset / 10000, (long)m_felRing->written).c_str());
		}
	}
}

bool CDX11VideoProcessor::FelTextures(UINT w, UINT h)
{
	if (m_felW == w && m_felH == h && m_felTex[0]) return true;
	for (auto& t : m_felTex) t.Release();
	for (auto& v : m_felSrv) v.Release();
	m_felW = m_felH = 0;
	for (int p = 0; p < 3; p++) {
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = p ? w / 2 : w;
		d.Height = p ? h / 2 : h;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R16_UNORM;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DYNAMIC;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(m_pDevice->CreateTexture2D(&d, nullptr, &m_felTex[p]))) return false;
		if (FAILED(m_pDevice->CreateShaderResourceView(m_felTex[p], nullptr, &m_felSrv[p]))) return false;
	}
	m_felW = w;
	m_felH = h;
	return true;
}

// 2.133.0: the enhancement layer (m_felTex, half size) enlarged to the base layer's size
// with the ETSI GS CCM 001 Annex B filters (FelFilter.h): luma to the base's luma size,
// U and V to its chroma size. Only for a layer exactly half the picture each way;
// anything else (or a failure) leaves the converter's bilinear sampling.
void CDX11VideoProcessor::FelUpRelease()
{
	for (auto& t : m_felV) t.Release();
	for (auto& t : m_felUp) t.Release();
	for (auto& p : m_pPSFelV) p.Release();
	m_pPSFelH.Release();
	m_felUpOk = false;
	m_felUpFailed = false;
}

HRESULT CDX11VideoProcessor::FelUpscale()
{
	const UINT w = m_felW, h = m_felH;
	if (!w || !h || !m_felSrv[0] || m_srcWidth != 2 * w || m_srcHeight != 2 * h) return S_FALSE;
	if (!m_pPSFelH) {
		const char* srcs[3] = { kFelV, kFelV, kFelH };
		for (int i = 0; i < 3; i++) {
			const D3D_SHADER_MACRO defs[] = { { "FEL_CHROMA", i == 1 ? "1" : "0" }, { nullptr, nullptr } };
			CComPtr<ID3DBlob> b;
			CComPtr<ID3D11PixelShader> ps;
			if (FAILED(CompileShader(std::string(kFelCommon) + srcs[i], defs, "ps_4_0", &b)) || !b
				|| FAILED(m_pDevice->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps))) {
				FelLogLine(std::format("renderer: Annex B filter shader {} failed, bilinear instead", i).c_str());
				for (auto& q : m_pPSFelV) q.Release();
				m_pPSFelH.Release();
				m_felUpFailed = true;
				return E_FAIL;
			}
			if (i < 2) m_pPSFelV[i] = ps; else m_pPSFelH = ps;
		}
		FelLogLine("renderer: enhancement layer enlarged with the Annex B filters");
	}
	for (int p = 0; p < 3; p++) {
		const UINT pw = p ? w / 2 : w, ph = p ? h / 2 : h;
		if (FAILED(m_felV[p].CheckCreate(m_pDevice, DXGI_FORMAT_R16_UNORM, pw, 2 * ph, Tex2D_DefaultShaderRTarget))
			|| FAILED(m_felUp[p].CheckCreate(m_pDevice, DXGI_FORMAT_R16_UNORM, 2 * pw, 2 * ph, Tex2D_DefaultShaderRTarget))) {
			return E_FAIL;
		}
	}
	const UINT Stride = sizeof(VERTEX), Offset = 0;
	auto run = [&](ID3D11PixelShader* ps, Tex2D_t& rt, ID3D11ShaderResourceView* in) -> HRESULT {
		CComPtr<ID3D11RenderTargetView> rtv;
		HRESULT hr = m_pDevice->CreateRenderTargetView(rt.pTexture, nullptr, &rtv);
		if (FAILED(hr)) return hr;
		D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)rt.desc.Width, (FLOAT)rt.desc.Height, 0.0f, 1.0f };
		ID3D11ShaderResourceView* none[1] = {};
		m_pDeviceContext->PSSetShaderResources(0, 1, none);
		m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
		m_pDeviceContext->OMSetRenderTargets(1, &rtv.p, nullptr);
		m_pDeviceContext->RSSetViewports(1, &vp);
		m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
		m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
		m_pDeviceContext->PSSetShader(ps, nullptr, 0);
		m_pDeviceContext->PSSetShaderResources(0, 1, &in);
		m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		m_pDeviceContext->IASetVertexBuffers(0, 1, &m_PSConvColorData.pVertexBuffer, &Stride, &Offset);
		m_pDeviceContext->Draw(4, 0);
		m_pDeviceContext->PSSetShaderResources(0, 1, none);
		m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);   // so it can be read next
		return S_OK;
	};
	for (int p = 0; p < 3; p++) {
		HRESULT hr = run(m_pPSFelV[p ? 1 : 0], m_felV[p], m_felSrv[p]);
		if (SUCCEEDED(hr)) hr = run(m_pPSFelH, m_felUp[p], m_felV[p].pShaderResource);
		if (FAILED(hr)) return hr;
	}
	return S_OK;
}

bool CDX11VideoProcessor::FelLookup(REFERENCE_TIME rt)
{
	// 2.87.2: the nearest EL picture, after the learned offset between the two
	// clocks, within 15 ms (frames are 17-42 ms apart). 2.87.1 asked for 0.5 ms
	// and matched nothing on the HTPC.
	fel::Ring* ring = m_felRing;
	const int64_t want = rt + m_felOffset;
	int best = -1;
	int64_t bestD = INT64_MAX, minRt = INT64_MAX, maxRt = INT64_MIN;
	for (uint32_t i = 0; i < fel::kSlots; i++) {
		fel::Slot& sl = ring->slot[i];
		const LONG s1 = sl.seq;
		if (s1 == 0 || (s1 & 1)) continue;
		MemoryBarrier();
		const int64_t srt = sl.rt;
		if (srt == INT64_MIN) continue;
		minRt = std::min(minRt, srt);
		maxRt = std::max(maxRt, srt);
		const int64_t d = srt - want;
		if (_abs64(d) < _abs64(bestD)) { bestD = d; best = (int)i; }
	}
	m_felLastDelta = bestD;
	m_felRingMin = minRt;
	m_felRingMax = maxRt;
	if (best < 0 || _abs64(bestD) > 150000) {
		// learn a constant offset: the same gap (within 2 ms) on 8 missed frames in a row
		if (best >= 0 && minRt <= want && want <= maxRt) {   // 2.87.3: only when the EL pictures span the frame
			if (_abs64(bestD - m_felOffsetCand) < 20000) m_felOffsetVotes++;
			else { m_felOffsetCand = bestD; m_felOffsetVotes = 1; }
			if (m_felOffsetVotes >= 8) {
				m_felOffset += m_felOffsetCand;
				m_felOffsetVotes = 0;
				FelLogLine(std::format("renderer: clocks differ by {} ms, using that offset", m_felOffset / 10000).c_str());
			}
		}
		return false;
	}
	fel::Slot& sl = ring->slot[best];
	const LONG s1 = sl.seq;
	const UINT w = sl.w, h = sl.h;
	if (!w || !h || w > fel::kMaxW || h > fel::kMaxH || (w & 1) || (h & 1)) return false;
	if (!FelTextures(w, h)) return false;
	const BYTE* src = fel::SlotData(ring, (uint32_t)best);
	const BYTE* planes[3] = { src, src + size_t(w) * h * 2, src + size_t(w) * h * 2 + size_t(w / 2) * (h / 2) * 2 };
	for (int p = 0; p < 3; p++) {
		const UINT pw = p ? w / 2 : w, ph = p ? h / 2 : h;
		D3D11_MAPPED_SUBRESOURCE mr = {};
		if (FAILED(m_pDeviceContext->Map(m_felTex[p], 0, D3D11_MAP_WRITE_DISCARD, 0, &mr))) return false;
		for (UINT y = 0; y < ph; y++) {
			memcpy((BYTE*)mr.pData + size_t(y) * mr.RowPitch, planes[p] + size_t(y) * pw * 2, size_t(pw) * 2);
		}
		m_pDeviceContext->Unmap(m_felTex[p], 0);
	}
	MemoryBarrier();
	if (sl.seq != s1) return false;   // the engine wrote over it while copying
	// 2.133.0: enlarge it with the Annex B filters (else the converter falls back to bilinear)
	m_felUpOk = false;
	if (!m_felUpFailed && SUCCEEDED(FelUpscale())) m_felUpOk = true;
	if (!m_felHits) FelLogLine(std::format("renderer: first EL match, frame {} ms, gap {} us", rt / 10000, bestD / 10).c_str());
	return true;
}

// 2.165.2: laser off on black: a line into the player's laser.log (%LOCALAPPDATA%\ClipGuard\MediaPlayer),
// which the player's logs carry
void CDX11VideoProcessor::LaserLogLine(const char* text)
{
	SYSTEMTIME t = {};
	GetLocalTime(&t);
	char line[600];
	_snprintf_s(line, _TRUNCATE, "%04u-%02u-%02u %02u:%02u:%02u.%03u  renderer: %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, text);
	// 2.276.0: the line (stamped with the time it was made) is only
	// queued here. Before, the file was opened, written and closed on the calling thread, five or more times a second from inside
	// the frame drawing, while the player writes the same file: late draws sat at the once-a-second report (log 2026-12-31_180449).
	std::lock_guard<std::mutex> l(m_llM);
	if (m_llDone) return;   // the destructor has stopped the writer
	if (!m_llRun) { m_llRun = true; m_llTh = std::thread([this] { LaserLogWork(); }); }
	if (m_llQ.size() >= 4000) m_llQ.pop_front();   // never grows without end if the file can't be written
	m_llQ.emplace_back(line);
	m_llCv.notify_one();
}

// 2.276.0: the writer. Everything queued goes out in one open / write / close.
void CDX11VideoProcessor::LaserLogWork()
{
	wchar_t dir[MAX_PATH] = {};
	if (!GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) dir[0] = 0;
	const std::wstring path = std::wstring(dir) + L"\\ClipGuard\\MediaPlayer\\laser.log";
	for (;;) {
		std::string all;
		bool run;
		{
			std::unique_lock<std::mutex> l(m_llM);
			m_llCv.wait(l, [this] { return !m_llQ.empty() || !m_llRun; });
			for (const auto& s : m_llQ) all += s;
			m_llQ.clear();
			run = m_llRun;
		}
		if (!all.empty() && dir[0]) {
			for (int tries = 0; tries < 3; tries++) {   // the player may be writing it at that moment
				HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (h != INVALID_HANDLE_VALUE) {
					DWORD wr = 0;
					WriteFile(h, all.data(), (DWORD)all.size(), &wr, nullptr);
					CloseHandle(h);
					break;
				}
				Sleep(1);
			}
		}
		if (!run) return;
	}
}

void CDX11VideoProcessor::LaserLogStop()
{
	{
		std::lock_guard<std::mutex> l(m_llM);
		m_llDone = true;
		if (!m_llTh.joinable()) return;
		m_llRun = false;
		m_llCv.notify_one();
	}
	m_llTh.join();
}

void CDX11VideoProcessor::FelLogLine(const char* text)
{
	wchar_t dir[MAX_PATH] = {};
	if (!GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) return;
	const std::wstring path = std::wstring(dir) + L"\\ClipGuard\\fel.log";
	SYSTEMTIME t = {};
	GetLocalTime(&t);
	char line[600];
	sprintf_s(line, "%04u-%02u-%02u %02u:%02u:%02u  %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, text);
	HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE) {
		DWORD wr = 0;
		WriteFile(h, line, (DWORD)strlen(line), &wr, nullptr);
		CloseHandle(h);
	}
}

void CDX11VideoProcessor::FelConstants()
{
	struct { float off[4], slope[4], thr[4], max[4], scale[4]; } cb = {};
	const auto& m = m_Dovi.msd;
	const double den = ldexp(1.0, m.Header.coef_log2_denom);
	const bool ok = m_felHave && m_felW && m.Mapping.nlq_method_idc == 0 && !m.Header.disable_residual_flag
		&& m.Header.el_bit_depth == 10 && m_srcWidth && m_srcHeight;
	for (int c = 0; c < 3; c++) {
		const auto& q = m.Mapping.nlq[c];
		cb.off[c] = (float)q.nlq_offset;
		cb.slope[c] = (float)((double)q.linear_deadzone_slope / den);
		cb.thr[c] = (float)((double)q.linear_deadzone_threshold / den);
		cb.max[c] = (float)((double)q.vdr_in_max / den);
	}
	cb.scale[0] = m_srcWidth ? (float)m_TexSrcVideo.desc.Width / (float)m_srcWidth : 1.0f;
	cb.scale[1] = m_srcHeight ? (float)m_TexSrcVideo.desc.Height / (float)m_srcHeight : 1.0f;
	cb.scale[2] = ok ? 1.0f : 0.0f;
	cb.scale[3] = m_felUpOk ? 1.0f : 0.0f;   // 2.133.0: luma is read pixel for pixel from the enlarged layer
	if (!m_pFelConstants) {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = sizeof(cb);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		D3D11_SUBRESOURCE_DATA init = { &cb, 0, 0 };
		m_pDevice->CreateBuffer(&bd, &init, &m_pFelConstants);
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (SUCCEEDED(m_pDeviceContext->Map(m_pFelConstants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr))) {
		memcpy(mr.pData, &cb, sizeof(cb));
		m_pDeviceContext->Unmap(m_pFelConstants, 0);
	}
}

// 2.88.1: an output gamma other than Unplugged's 2.2, for an SDR output without a
// calibration LUT (a LUT sets the gamma itself).
bool CDX11VideoProcessor::OutGammaActive() const
{
	if (m_ClipGuard.OutGamma() == 0 || m_bCubeLutEnabled) return false;
	return m_currentSwapChainColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
}

// public 2.0.3: automatic look-ahead. While DBLE+ / EBL+ is switched on (ViewShared.laAuto,
// the player's setting; not with Capture sound Receiver, which stops at 12 frames) the renderer picks the hold itself, once for
// each film: 48 frames when the ring of held frames fits the video memory Windows says this program may still use
// (IDXGIAdapter3::QueryVideoMemoryInfo: Budget - CurrentUsage, plus what the ring holds now), else 24, else -1: DBLE+ can't run
// (it needs a hold over 12) and the Look-ahead row's own value is used, at most 12. The ring is hold + 1 copies of the picture in
// the working format. Nothing else is counted and there is no card list and no margin. One thing corrects a pick that turns out
// too big: a ring texture that can't be made steps down one stage (48 -> 24 -> can't). The pick is made once, when the film's first
// frame gets here: what the player loads after that is not counted, and the pick is not changed again during the film.
// The pick goes to the player in Local\ClipGuard_laser_v1 words 50 (48, 24, -1, 0 = not automatic), 51 (MB a 24-frame hold
// needs) and 52 (MB free when it was decided); the sound follows the real hold as before (word 6).
static UINT64 LaBytesPerPixel(DXGI_FORMAT f)
{
	switch (f) {
	case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
	default: return 4;
	}
}

bool CDX11VideoProcessor::LaAutoMem(UINT64& budget, UINT64& usage)
{
	if (!m_pDevice) return false;
	CComPtr<IDXGIDevice> pDev;
	CComPtr<IDXGIAdapter> pAd;
	CComPtr<IDXGIAdapter3> pAd3;
	if (FAILED(m_pDevice->QueryInterface(IID_PPV_ARGS(&pDev))) || FAILED(pDev->GetAdapter(&pAd)) || FAILED(pAd->QueryInterface(IID_PPV_ARGS(&pAd3)))) return false;
	DXGI_QUERY_VIDEO_MEMORY_INFO mi = {};
	if (FAILED(pAd3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)) || mi.Budget == 0) return false;
	budget = mi.Budget;
	usage = mi.CurrentUsage;
	return true;
}

void CDX11VideoProcessor::LaAutoStep(const char* why)
{
	if (m_laAutoPick <= 0) return;
	m_laAutoPick = m_laAutoPick >= 48 ? 24 : -1;
	m_ClipGuard.SetAutoHold(m_laAutoPick);
	m_pFilter->LogLine("renderer: automatic look-ahead: %s, now %s", why, m_laAutoPick > 0 ? "24 frames" : "not possible (DBLE+ / EBL+ can't run)");
}

void CDX11VideoProcessor::LaAutoDecide(bool bBypass, const D3D11_TEXTURE2D_DESC& d)
{
	const bool want = !bBypass && m_view.magic == 0x56574543 && m_view.laAuto == 1;
	if (!want) {
		if (m_laAutoPick != 0) {
			m_laAutoPick = 0;
			m_ClipGuard.SetAutoHold(0);
			m_pFilter->LogLine("renderer: automatic look-ahead off (the Look-ahead row's value is used)");
		}
		m_laAutoW = 0;
		return;
	}
	UINT64 budget = 0, usage = 0;
	if (m_laAutoPick != 0 && m_laAutoW == d.Width && m_laAutoH == d.Height && m_laAutoFmt == d.Format) {
		return;
	}
	const UINT64 per = (UINT64)d.Width * d.Height * LaBytesPerPixel(d.Format);
	UINT64 held = 0;
	for (auto& t : m_ClipGuardDelay) {
		if (t.pTexture) held += (UINT64)t.desc.Width * t.desc.Height * LaBytesPerPixel(t.desc.Format);
	}
	m_laAutoW = d.Width; m_laAutoH = d.Height; m_laAutoFmt = d.Format;
	m_laAutoChk = m_cgSeq;
	m_laAutoNeedMB = (int)((per * 25) >> 20);
	if (!LaAutoMem(budget, usage)) {
		// Windows gives no budget (no IDXGIAdapter3): nothing to go by, the row's value is used
		m_laAutoPick = -2;
		m_laAutoFreeMB = -1;
		m_ClipGuard.SetAutoHold(0);
		m_pFilter->LogLine("renderer: automatic look-ahead: Windows gives no video memory budget, the Look-ahead row's value is used");
		return;
	}
	const UINT64 avail = (budget > usage ? budget - usage : 0) + held;
	m_laAutoFreeMB = (int)(avail >> 20);
	m_laAutoPick = per * 49 <= avail ? 48 : per * 25 <= avail ? 24 : -1;
	m_ClipGuard.SetAutoHold(m_laAutoPick);
	m_pFilter->LogLine("renderer: automatic look-ahead: %s (picture %ux%u, %u bytes a pixel; 48 frames need %llu MB, 24 need %llu MB; free %llu MB: budget %llu MB, in use %llu MB, of it the ring %llu MB)",
		m_laAutoPick == 48 ? "48 frames" : m_laAutoPick == 24 ? "24 frames" : "not possible, DBLE+ / EBL+ can't run",
		d.Width, d.Height, (unsigned)LaBytesPerPixel(d.Format), (per * 49) >> 20, (per * 25) >> 20, avail >> 20, budget >> 20, usage >> 20, held >> 20);
}
