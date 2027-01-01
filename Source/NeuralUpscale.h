/*
 * NeuralUpscale (ClipGuard 2.43.0): FSRCNNX x2 luma doubler for the shader
 * scaling path. Runs only when the picture is upscaled about 2x (1080p on a
 * 4K screen). The network doubles the luma (brightness detail); colour is
 * doubled by KrigBilateral guided by that new luma (2.43.1). The 2x
 * picture then goes through the normal scaler to the exact output size.
 *
 * The 27 pixel shaders are compiled once on a background thread; until they
 * are ready (a few seconds the first time) the usual scaler is used.
 *
 * FSRCNNX by igv, LGPL 3.0: https://github.com/igv/FSRCNN-TensorFlow
 */

#pragma once

#include <atomic>
#include <cstdio>
#include <D3Dcompiler.h>
#include <functional>
#include <thread>
#include <vector>
#include "DX11Helper.h"
#include "ShaderCache.h"
#include "NeuralUpscale_FSRCNNX.h"
#include "NeuralUpscale_ArtCNN.h"

HRESULT CompileShader(const std::string& srcCode, const D3D_SHADER_MACRO* pDefines, LPCSTR pTarget, ID3DBlob** ppCode);

class CNeuralUpscale
{
public:
	enum State { kOff = 0, kLoading = 1, kReady = 2, kFailed = 3 };

	// One pass: render target (its size), pixel shader and its inputs.
	using DrawFn = std::function<void(ID3D11RenderTargetView* rtv, UINT w, UINT h,
		ID3D11PixelShader* ps, ID3D11ShaderResourceView* const* srvs, UINT nSrv)>;

	~CNeuralUpscale() { m_stop = true; Join(); ReleaseBlobs(); }

	// Device lost or renderer reset: textures and shaders go; the compiled
	// code is kept, so shaders come back at once on the new device.
	void ReleaseDevice()
	{
		for (auto& p : m_ps) p.Release();
		m_ps.clear();
		ReleaseTextures();
		if (m_state == kReady) m_state = kLoading;
	}

	// Starts compiling the first time the upscaler is wanted.
	void Request()
	{
		if (m_started) return;
		m_started = true;
		m_state = kLoading;
		m_thread = std::thread([this]() {
			std::vector<ID3DBlob*> blobs(fsrcnnx::kPassCount, nullptr);
			bool ok = true;
			for (int i = 0; i < fsrcnnx::kPassCount && ok && !m_stop; i++) {
				ok = shadercache::Compile(fsrcnnx::kPasses[i].src, "ps_4_0", fsrcnnx::kPasses[i].name, &blobs[i]);   // 2.86.1: cached
			}
			if (!ok || m_stop) {
				for (auto* b : blobs) if (b) b->Release();
				m_compiled = -1;
				return;
			}
			m_blobs = blobs;
			m_compiled = 1;
		});
	}

	// Kept up to date by Ready(): kOff, kLoading, kReady or kFailed.
	int GetState() const { return m_state; }

	// True when the shaders exist on this device.
	bool Ready(ID3D11Device* pDevice)
	{
		if (m_state == kFailed || !m_started) return false;
		if (m_compiled == 0) return false;
		if (m_compiled < 0) { Join(); m_state = kFailed; return false; }
		if (m_ps.empty()) {
			Join();
			m_ps.resize(fsrcnnx::kPassCount);
			for (int i = 0; i < fsrcnnx::kPassCount; i++) {
				if (FAILED(pDevice->CreatePixelShader(m_blobs[i]->GetBufferPointer(), m_blobs[i]->GetBufferSize(), nullptr, &m_ps[i]))) {
					for (auto& p : m_ps) p.Release();
					m_ps.clear();
					m_state = kFailed;
					return false;
				}
			}
		}
		m_state = kReady;
		return true;
	}

	// Doubles src (w x h, any RGB format) into Out (2w x 2h, RGBA16F).
	HRESULT Run(ID3D11Device* pDevice, ID3D11DeviceContext* pContext,
		ID3D11ShaderResourceView* pSrc, UINT w, UINT h, const DrawFn& draw)
	{
		HRESULT hr = CheckTextures(pDevice, w, h);
		if (FAILED(hr)) return hr;
		for (int i = 0; i < fsrcnnx::kPassCount; i++) {
			const auto& p = fsrcnnx::kPasses[i];
			ID3D11ShaderResourceView* srvs[5] = {};
			for (int k = 0; k < p.nIn; k++) {
				srvs[k] = (p.in[k] == fsrcnnx::kSlotSrc) ? pSrc : m_tex[p.in[k]].pShaderResource.p;
			}
			const bool big = (p.out == fsrcnnx::kSlotOut || p.out == fsrcnnx::kSlotLuma2);
			draw(m_rtv[p.out], big ? 2 * w : w, big ? 2 * h : h, m_ps[i], srvs, (UINT)p.nIn);
		}
		// Leave nothing bound, so Out can be read straight away.
		ID3D11ShaderResourceView* none[5] = {};
		pContext->PSSetShaderResources(0, 5, none);
		pContext->OMSetRenderTargets(0, nullptr, nullptr);
		return S_OK;
	}

	const Tex2D_t& Out() const { return m_tex[fsrcnnx::kSlotOut]; }

private:
	HRESULT CheckTextures(ID3D11Device* pDevice, UINT w, UINT h)
	{
		if (m_w == w && m_h == h && m_tex[fsrcnnx::kSlotOut].pTexture) return S_OK;
		ReleaseTextures();
		for (int s = 0; s < fsrcnnx::kSlots; s++) {
			if (s == fsrcnnx::kSlotSrc) continue;
			const bool big = (s == fsrcnnx::kSlotOut || s == fsrcnnx::kSlotLuma2);
			const DXGI_FORMAT fmt = (s == fsrcnnx::kSlotLuma || s == fsrcnnx::kSlotLuma2) ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
			HRESULT hr = m_tex[s].Create(pDevice, fmt, big ? 2 * w : w, big ? 2 * h : h, Tex2D_DefaultShaderRTarget);
			if (SUCCEEDED(hr)) hr = pDevice->CreateRenderTargetView(m_tex[s].pTexture, nullptr, &m_rtv[s]);
			if (FAILED(hr)) { ReleaseTextures(); return hr; }
		}
		m_w = w; m_h = h;
		return S_OK;
	}

	void ReleaseTextures()
	{
		for (int s = 0; s < fsrcnnx::kSlots; s++) { m_rtv[s].Release(); m_tex[s].Release(); }
		m_w = m_h = 0;
	}

	void Join()
	{
		if (m_thread.joinable()) m_thread.join();
	}

	void ReleaseBlobs()
	{
		for (auto* b : m_blobs) if (b) b->Release();
		m_blobs.clear();
	}

	std::thread m_thread;
	std::atomic<int> m_compiled{ 0 };   // 0 compiling or not started, 1 done, -1 failed
	std::atomic<bool> m_stop{ false };
	bool m_started = false;
	int m_state = kOff;
	std::vector<ID3DBlob*> m_blobs;
	std::vector<CComPtr<ID3D11PixelShader>> m_ps;
	Tex2D_t m_tex[fsrcnnx::kSlots];
	CComPtr<ID3D11RenderTargetView> m_rtv[fsrcnnx::kSlots];
	UINT m_w = 0, m_h = 0;
};


/*
 * CArtCnnUpscale (ClipGuard 2.85.0): ArtCNN C4F32 x2 luma doubler, the same place and
 * conditions as FSRCNNX. The luma comes from FSRCNNX's luma pass; ArtCNN's eight
 * compute passes double it; FSRCNNX's KrigBilateral pass makes the colour from it.
 *
 * ArtCNN by Joao Chrisostomo and Kacper Michajlow, MIT: https://github.com/Artoriuz/ArtCNN
 */
class CArtCnnUpscale
{
public:
	enum State { kOff = 0, kLoading = 1, kReady = 2, kFailed = 3 };
	using DrawFn = CNeuralUpscale::DrawFn;

	~CArtCnnUpscale() { m_stop = true; Join(); ReleaseBlobs(); }

	void ReleaseDevice()
	{
		for (auto& c : m_cs) c.Release();
		m_cs.clear();
		m_psLuma.Release(); m_psKrig.Release();
		ReleaseTextures();
		if (m_state == kReady) m_state = kLoading;
	}

	void Request()
	{
		if (m_started) return;
		m_started = true;
		m_state = kLoading;
		m_thread = std::thread([this]() {
			std::vector<ID3DBlob*> blobs(artcnn::kPassCount + 2, nullptr);
			bool ok = shadercache::Compile(fsrcnnx::kPasses[0].src, "ps_4_0", "luma", &blobs[0])
				&& shadercache::Compile(fsrcnnx::kPasses[fsrcnnx::kPassCount - 1].src, "ps_4_0", "krig", &blobs[1]);
			if (!ok) Log("FSRCNNX luma or krig pass did not compile");
			for (int i = 0; i < artcnn::kPassCount && ok && !m_stop; i++) {
				ok = shadercache::Compile(artcnn::kPasses[i].src, "cs_5_0", artcnn::kPasses[i].name, &blobs[i + 2]);   // 2.86.1: cached
			}
			if (!ok || m_stop) {
				for (auto* b : blobs) if (b) b->Release();
				m_compiled = -1;
				return;
			}
			m_blobs = blobs;
			m_compiled = 1;
		});
	}

	int GetState() const { return m_state; }

	bool Ready(ID3D11Device* pDevice)
	{
		if (m_state == kFailed || !m_started) return false;
		if (m_compiled == 0) return false;
		if (m_compiled < 0) { Join(); m_state = kFailed; return false; }
		if (m_cs.empty()) {
			Join();
			bool ok = SUCCEEDED(pDevice->CreatePixelShader(m_blobs[0]->GetBufferPointer(), m_blobs[0]->GetBufferSize(), nullptr, &m_psLuma))
				&& SUCCEEDED(pDevice->CreatePixelShader(m_blobs[1]->GetBufferPointer(), m_blobs[1]->GetBufferSize(), nullptr, &m_psKrig));
			m_cs.resize(artcnn::kPassCount);
			for (int i = 0; i < artcnn::kPassCount && ok; i++) {
				ok = SUCCEEDED(pDevice->CreateComputeShader(m_blobs[i + 2]->GetBufferPointer(), m_blobs[i + 2]->GetBufferSize(), nullptr, &m_cs[i]));
			}
			if (!ok) {
				Log("ArtCNN: the graphics card did not accept a compiled pass");
				for (auto& c : m_cs) c.Release();
				m_cs.clear();
				m_psLuma.Release(); m_psKrig.Release();
				m_state = kFailed;
				return false;
			}
		}
		m_state = kReady;
		return true;
	}

	// Doubles src (w x h, any RGB format) into Out (2w x 2h, RGBA16F).
	HRESULT Run(ID3D11Device* pDevice, ID3D11DeviceContext* pContext,
		ID3D11ShaderResourceView* pSrc, UINT w, UINT h, const DrawFn& draw)
	{
		HRESULT hr = CheckTextures(pDevice, w, h);
		if (FAILED(hr)) return hr;
		// 1. luma (FSRCNNX's pass: limited-range luma, as mpv gives the shader)
		{
			ID3D11ShaderResourceView* srvs[1] = { pSrc };
			draw(m_rtvLuma, w, h, m_psLuma, srvs, 1);
			pContext->OMSetRenderTargets(0, nullptr, nullptr);
		}
		// 2. ArtCNN
		for (int i = 0; i < artcnn::kPassCount; i++) {
			const auto& p = artcnn::kPasses[i];
			ID3D11ShaderResourceView* srvs[2] = {};
			for (int k = 0; k < p.nIn; k++) srvs[k] = p.in[k] == artcnn::kSlotLuma ? m_luma.pShaderResource.p : m_srv[p.in[k]].p;
			ID3D11UnorderedAccessView* uav = m_uav[p.out];
			pContext->CSSetShader(m_cs[i], nullptr, 0);
			pContext->CSSetShaderResources(0, 2, srvs);
			pContext->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			const UINT ow = (UINT)(p.sx * w + 0.5f), oh = (UINT)(p.sy * h + 0.5f);
			pContext->Dispatch((ow + p.bw - 1) / p.bw, (oh + p.bh - 1) / p.bh, 1);
			ID3D11ShaderResourceView* noSrv[2] = {};
			ID3D11UnorderedAccessView* noUav = nullptr;
			pContext->CSSetShaderResources(0, 2, noSrv);
			pContext->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
		}
		pContext->CSSetShader(nullptr, nullptr, 0);
		// 3. colour by KrigBilateral, guided by the doubled luma
		{
			ID3D11ShaderResourceView* srvs[2] = { m_srv[artcnn::kSlotLuma2].p, pSrc };
			draw(m_rtvOut, 2 * w, 2 * h, m_psKrig, srvs, 2);
		}
		ID3D11ShaderResourceView* none[5] = {};
		pContext->PSSetShaderResources(0, 5, none);
		pContext->OMSetRenderTargets(0, nullptr, nullptr);
		return S_OK;
	}

	const Tex2D_t& Out() const { return m_out; }

private:
	// 2.85.1: a compute pass compiled with the compiler's messages written to
	// %LOCALAPPDATA%\ClipGuard\artcnn.log when it fails.
	static void Log(const std::string& text)
	{
		wchar_t dir[MAX_PATH] = {};
		if (!GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) return;
		std::wstring path = std::wstring(dir) + L"\\ClipGuard\\artcnn.log";
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"ab") == 0 && f) {
			SYSTEMTIME t; GetLocalTime(&t);
			fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d  %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, text.c_str());
			fclose(f);
		}
	}

	static bool CompileLogged(const char* src, const char* name, ID3DBlob** ppBlob)
	{
		static HMODULE hDll = LoadLibraryW(L"d3dcompiler_47.dll");
		static pD3DCompile fn = hDll ? (pD3DCompile)GetProcAddress(hDll, "D3DCompile") : nullptr;
		if (!fn) { Log("d3dcompiler_47.dll not found"); return false; }
		ID3DBlob* err = nullptr;
		const std::string code(src);
		HRESULT hr = fn(code.c_str(), code.size(), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, ppBlob, &err);
		if (FAILED(hr) || !*ppBlob) {
			std::string msg = std::string("ArtCNN ") + name + " did not compile";
			if (err) msg += ": " + std::string((const char*)err->GetBufferPointer(), err->GetBufferSize());
			Log(msg);
			if (err) err->Release();
			if (*ppBlob) { (*ppBlob)->Release(); *ppBlob = nullptr; }
			return false;
		}
		if (err) err->Release();
		return true;
	}

	HRESULT CheckTextures(ID3D11Device* pDevice, UINT w, UINT h)
	{
		if (m_w == w && m_h == h && m_out.pTexture) return S_OK;
		ReleaseTextures();
		HRESULT hr = m_luma.Create(pDevice, DXGI_FORMAT_R16_FLOAT, w, h, Tex2D_DefaultShaderRTarget);
		if (SUCCEEDED(hr)) hr = pDevice->CreateRenderTargetView(m_luma.pTexture, nullptr, &m_rtvLuma);
		if (SUCCEEDED(hr)) hr = m_out.Create(pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, 2 * w, 2 * h, Tex2D_DefaultShaderRTarget);
		if (SUCCEEDED(hr)) hr = pDevice->CreateRenderTargetView(m_out.pTexture, nullptr, &m_rtvOut);
		for (int i = 0; i < artcnn::kPassCount && SUCCEEDED(hr); i++) {
			const auto& p = artcnn::kPasses[i];
			D3D11_TEXTURE2D_DESC d = {};
			d.Width = (UINT)(p.sx * w + 0.5f); d.Height = (UINT)(p.sy * h + 0.5f);
			d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			hr = pDevice->CreateTexture2D(&d, nullptr, &m_tex[p.out]);
			if (SUCCEEDED(hr)) hr = pDevice->CreateShaderResourceView(m_tex[p.out], nullptr, &m_srv[p.out]);
			if (SUCCEEDED(hr)) hr = pDevice->CreateUnorderedAccessView(m_tex[p.out], nullptr, &m_uav[p.out]);
		}
		if (FAILED(hr)) { ReleaseTextures(); return hr; }
		m_w = w; m_h = h;
		return S_OK;
	}

	void ReleaseTextures()
	{
		for (int s = 0; s < artcnn::kSlots; s++) { m_uav[s].Release(); m_srv[s].Release(); m_tex[s].Release(); }
		m_rtvLuma.Release(); m_luma.Release();
		m_rtvOut.Release(); m_out.Release();
		m_w = m_h = 0;
	}

	void Join() { if (m_thread.joinable()) m_thread.join(); }

	void ReleaseBlobs()
	{
		for (auto* b : m_blobs) if (b) b->Release();
		m_blobs.clear();
	}

	std::thread m_thread;
	std::atomic<int> m_compiled{ 0 };
	std::atomic<bool> m_stop{ false };
	bool m_started = false;
	int m_state = kOff;
	std::vector<ID3DBlob*> m_blobs;
	CComPtr<ID3D11PixelShader> m_psLuma, m_psKrig;
	std::vector<CComPtr<ID3D11ComputeShader>> m_cs;
	CComPtr<ID3D11Texture2D> m_tex[artcnn::kSlots];
	CComPtr<ID3D11ShaderResourceView> m_srv[artcnn::kSlots];
	CComPtr<ID3D11UnorderedAccessView> m_uav[artcnn::kSlots];
	Tex2D_t m_luma, m_out;
	CComPtr<ID3D11RenderTargetView> m_rtvLuma, m_rtvOut;
	UINT m_w = 0, m_h = 0;
};
