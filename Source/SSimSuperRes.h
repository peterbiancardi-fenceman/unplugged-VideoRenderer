/*
 * SSimSuperRes (ClipGuard 2.85.0): after the picture is upscaled to the screen, it is
 * scaled back down to the source size and compared with the source; the difference
 * corrects the upscale (halos, softness). Four pixel passes, ported from the mpv
 * shader (revised 12/08/23, https://gist.github.com/igv/2364ffa6e81540f29cb7ab4c9bc05b6b).
 *
 * SSimSuperRes by Shiandow, LGPL 3.0.
 */

#pragma once

#include <atomic>
#include <functional>
#include <thread>
#include <vector>
#include "DX11Helper.h"
#include "ShaderCache.h"

HRESULT CompileShader(const std::string& srcCode, const D3D_SHADER_MACRO* pDefines, LPCSTR pTarget, ID3DBlob** ppCode);

namespace sssr {
// cb: src offset in the source texture, source size (w1, h1), output size (w2, h2), output offset.
static const char* kCommon =
	"cbuffer C : register(b0) { int2 srcOff; int2 s1; int2 s2; int2 dstOff; };\n"
	"#define Luma(rgb) dot((rgb)*(rgb), float3(0.2126, 0.7152, 0.0722))\n"
	"#define MN(B,C,x) (x < 1.0 ? ((2.-1.5*B-(C))*x + (-3.+2.*B+C))*x*x + (1.-(B)/3.) : (((-(B)/6.-(C))*x + (B+5.*C))*x + (-2.*B-8.*C))*x+((4./3.)*B+4.*C))\n"
	"#define Kernel(x) MN(0.334, 0.333, abs(x))\n";

// I: HOOKED (w2 x h2) down to w2 x h1, vertically.
static const char* kDown1 =
	"Texture2D<float4> H : register(t0);\n"
	"float4 main(float4 pos : SV_POSITION) : SV_TARGET\n"
	"{\n"
	"\tconst int x = (int)pos.x, y = (int)pos.y;\n"
	"\tconst float c = (y + 0.5) / s1.y;\n"
	"\tconst int lo = (int)ceil((c - 2.0 / s1.y) * s2.y - 0.5), hi = (int)floor((c + 2.0 / s1.y) * s2.y - 0.5);\n"
	"\tfloat W = 0.0; float4 avg = 0.0;\n"
	"\tfor (int k = lo; k <= hi; k++) {\n"
	"\t\tconst float rel = ((k + 0.5) / s2.y - c) * s1.y;\n"
	"\t\tconst float w = Kernel(rel);\n"
	"\t\tfloat4 t; t.rgb = H.Load(int3(x, clamp(k, 0, s2.y - 1), 0)).rgb; t.a = Luma(t.rgb);\n"
	"\t\tavg += w * t; W += w;\n"
	"\t}\n"
	"\tavg /= W;\n"
	"\treturn float4(avg.rgb, max(abs(avg.a - Luma(avg.rgb)), 5e-7));\n"
	"}\n";

// II: down to w1 x h1, horizontally; a = variance of both steps.
static const char* kDown2 =
	"Texture2D<float4> L : register(t0);\n"
	"SamplerState sl : register(s0);\n"
	"float4 main(float4 pos : SV_POSITION) : SV_TARGET\n"
	"{\n"
	"\tconst int x = (int)pos.x, y = (int)pos.y;\n"
	"\tconst float c = (x + 0.5) / s1.x;\n"
	"\tconst int lo = (int)ceil((c - 2.0 / s1.x) * s2.x - 0.5), hi = (int)floor((c + 2.0 / s1.x) * s2.x - 0.5);\n"
	"\tfloat W = 0.0; float4 avg = 0.0;\n"
	"\tfor (int k = lo; k <= hi; k++) {\n"
	"\t\tconst float rel = ((k + 0.5) / s2.x - c) * s1.x;\n"
	"\t\tconst float w = Kernel(rel);\n"
	"\t\tfloat4 t; t.rgb = L.Load(int3(clamp(k, 0, s2.x - 1), y, 0)).rgb; t.a = Luma(t.rgb);\n"
	"\t\tavg += w * t; W += w;\n"
	"\t}\n"
	"\tavg /= W;\n"
	"\tconst float prev = L.SampleLevel(sl, float2(c, (y + 0.5) / s1.y), 0).a;\n"
	"\treturn float4(avg.rgb, max(abs(avg.a - Luma(avg.rgb)), 5e-7) + prev);\n"
	"}\n";

// var: local variance of the source (PREKERNEL) and of the downscaled upscale (LOWRES).
static const char* kVar =
	"Texture2D<float4> P : register(t0);\n"
	"Texture2D<float4> L : register(t1);\n"
	"#define GetL(dx,dy) P.Load(int3(srcOff + clamp(int2(x + dx, y + dy), int2(0, 0), s1 - 1), 0)).rgb\n"
	"#define GetH(dx,dy) L.Load(int3(clamp(int2(x + dx, y + dy), int2(0, 0), s1 - 1), 0)).rgb\n"
	"#define diff(dx,dy) float2(Luma(GetL(dx,dy) - meanL), Luma(GetH(dx,dy) - meanH))\n"
	"float4 main(float4 pos : SV_POSITION) : SV_TARGET\n"
	"{\n"
	"\tconst int x = (int)pos.x, y = (int)pos.y;\n"
	"\tconst float spread = 0.25;\n"
	"\tfloat3 meanL = GetL(0,0), meanH = GetH(0,0);\n"
	"\tmeanL += (GetL(-1,0) + GetL(1,0) + GetL(0,-1) + GetL(0,1)) * spread;\n"
	"\tmeanH += (GetH(-1,0) + GetH(1,0) + GetH(0,-1) + GetH(0,1)) * spread;\n"
	"\tmeanL /= (1.0 + 4.0 * spread); meanH /= (1.0 + 4.0 * spread);\n"
	"\tfloat2 v = diff(0,0) + (diff(-1,0) + diff(1,0) + diff(0,-1) + diff(0,1)) * spread;\n"
	"\treturn float4(max(v / (1.0 + 4.0 * spread), float2(1e-6, 1e-6)), 0.0, 0.0);\n"
	"}\n";

// final: the correction, written at the output rectangle.
static const char* kFinal =
	"Texture2D<float4> H : register(t0);\n"
	"Texture2D<float4> P : register(t1);\n"
	"Texture2D<float4> L : register(t2);\n"
	"Texture2D<float4> V : register(t3);\n"
	"#define C1(q) clamp(q, int2(0, 0), s1 - 1)\n"
	"#define GetL(X,Y) P.Load(int3(srcOff + C1(ip + int2(X, Y)), 0)).rgb\n"
	"#define GetH(X,Y) L.Load(int3(C1(ip + int2(X, Y)), 0))\n"
	"#define VarAt(X,Y) V.Load(int3(C1(ip + int2(X, Y)), 0)).rg\n"
	"float4 main(float4 spos : SV_POSITION) : SV_TARGET\n"
	"{\n"
	"\tconst int2 o = int2(spos.xy) - dstOff;\n"
	"\tfloat4 c0 = H.Load(int3(o, 0));\n"
	"\tfloat2 pos = (float2(o) + 0.5) / float2(s2) * float2(s1) - 0.5;\n"
	"\tconst float2 offset = pos - round(pos);\n"
	"\tconst int2 ip = int2(round(pos));\n"
	"\tfloat2 mVar = 0.0;\n"
	"\t[unroll] for (int X = -1; X <= 1; X++)\n"
	"\t[unroll] for (int Y = -1; Y <= 1; Y++) {\n"
	"\t\tconst float2 w = saturate(1.5 - abs(float2(X, Y)));\n"
	"\t\tmVar += w.x * w.y * float2(GetH(X,Y).a, 1.0);\n"
	"\t}\n"
	"\tmVar.x /= mVar.y;\n"
	"\tfloat weightSum = 0.0; float3 d = 0.0;\n"
	"\t[unroll] for (int X2 = -1; X2 <= 1; X2++)\n"
	"\t[unroll] for (int Y2 = -1; Y2 <= 1; Y2++) {\n"
	"\t\tconst float2 vr = VarAt(X2,Y2);\n"
	"\t\tconst float R = (-1.0 - 0.5) * sqrt(vr.x / (vr.y + mVar.x));\n"
	"\t\tconst float2 krnl = cos(3.14159265 * (float2(X2, Y2) - offset) / 3.0);\n"
	"\t\tconst float4 h = GetH(X2,Y2);\n"
	"\t\tconst float weight = krnl.x * krnl.y / (Luma(c0.rgb - h.rgb) + h.a);\n"
	"\t\td += weight * (GetL(X2,Y2) + h.rgb * R + (-1.0 - R) * c0.rgb);\n"
	"\t\tweightSum += weight;\n"
	"\t}\n"
	"\tc0.rgb += d / weightSum;\n"
	"\treturn c0;\n"
	"}\n";
} // namespace sssr

class CSsimSuperRes
{
public:
	enum State { kOff = 0, kLoading = 1, kReady = 2, kFailed = 3 };

	~CSsimSuperRes() { m_stop = true; Join(); for (auto* b : m_blobs) if (b) b->Release(); }

	void ReleaseDevice()
	{
		for (auto& p : m_ps) p.Release();
		m_ps.clear();
		m_cb.Release();
		ReleaseTextures();
		if (m_state == kReady) m_state = kLoading;
	}

	void Request()
	{
		if (m_started) return;
		m_started = true;
		m_state = kLoading;
		m_thread = std::thread([this]() {
			const char* srcs[4] = { sssr::kDown1, sssr::kDown2, sssr::kVar, sssr::kFinal };
			std::vector<ID3DBlob*> blobs(4, nullptr);
			bool ok = true;
			for (int i = 0; i < 4 && ok && !m_stop; i++) {
				ok = shadercache::Compile((std::string(sssr::kCommon) + srcs[i]).c_str(), "ps_4_0", "SSimSuperRes", &blobs[i]);   // 2.86.1: cached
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
		if (m_ps.empty()) {
			Join();
			m_ps.resize(4);
			bool ok = true;
			for (int i = 0; i < 4 && ok; i++) ok = SUCCEEDED(pDevice->CreatePixelShader(m_blobs[i]->GetBufferPointer(), m_blobs[i]->GetBufferSize(), nullptr, &m_ps[i]));
			if (ok) {
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth = 32; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				ok = SUCCEEDED(pDevice->CreateBuffer(&bd, nullptr, &m_cb));
			}
			if (!ok) { for (auto& p : m_ps) p.Release(); m_ps.clear(); m_state = kFailed; return false; }
		}
		m_state = kReady;
		return true;
	}

	// Where the upscale is drawn first (w2 x h2), before Run corrects it into the target.
	HRESULT CheckTextures(ID3D11Device* pDevice, UINT w1, UINT h1, UINT w2, UINT h2)
	{
		if (m_w1 == w1 && m_h1 == h1 && m_w2 == w2 && m_h2 == h2 && m_hooked.pTexture) return S_OK;
		ReleaseTextures();
		const DXGI_FORMAT f = DXGI_FORMAT_R16G16B16A16_FLOAT;
		HRESULT hr = m_hooked.Create(pDevice, f, w2, h2, Tex2D_DefaultShaderRTarget);
		if (SUCCEEDED(hr)) hr = m_low1.Create(pDevice, f, w2, h1, Tex2D_DefaultShaderRTarget);
		if (SUCCEEDED(hr)) hr = m_low.Create(pDevice, f, w1, h1, Tex2D_DefaultShaderRTarget);
		if (SUCCEEDED(hr)) hr = m_var.Create(pDevice, f, w1, h1, Tex2D_DefaultShaderRTarget);
		if (SUCCEEDED(hr)) hr = pDevice->CreateRenderTargetView(m_low1.pTexture, nullptr, &m_rtvLow1);
		if (SUCCEEDED(hr)) hr = pDevice->CreateRenderTargetView(m_low.pTexture, nullptr, &m_rtvLow);
		if (SUCCEEDED(hr)) hr = pDevice->CreateRenderTargetView(m_var.pTexture, nullptr, &m_rtvVar);
		if (FAILED(hr)) { ReleaseTextures(); return hr; }
		m_w1 = w1; m_h1 = h1; m_w2 = w2; m_h2 = h2;
		return S_OK;
	}

	ID3D11Texture2D* Hooked() const { return m_hooked.pTexture; }

	// One pass: render target, viewport, pixel shader, inputs (the caller binds the
	// vertex shader, quad, sampler and the constant buffer in slot b0).
	using DrawFn = std::function<void(ID3D11RenderTargetView* rtv, const D3D11_VIEWPORT& vp,
		ID3D11PixelShader* ps, ID3D11ShaderResourceView* const* srvs, UINT nSrv, ID3D11Buffer* cb)>;

	// pSrc: the source (PREKERNEL), its rectangle srcRect; the corrected picture goes to
	// rtvTarget at dstRect (its size w2 x h2, the same as Hooked()).
	HRESULT Run(ID3D11DeviceContext* pContext, ID3D11ShaderResourceView* pSrc, const CRect& srcRect,
		ID3D11RenderTargetView* rtvTarget, const CRect& dstRect, const DrawFn& draw)
	{
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(pContext->Map(m_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return E_FAIL;
		int* c = (int*)m.pData;
		c[0] = srcRect.left; c[1] = srcRect.top; c[2] = (int)m_w1; c[3] = (int)m_h1;
		c[4] = (int)m_w2; c[5] = (int)m_h2; c[6] = dstRect.left; c[7] = dstRect.top;
		pContext->Unmap(m_cb, 0);

		auto vp = [](float x, float y, float w, float h) { D3D11_VIEWPORT v = { x, y, w, h, 0.0f, 1.0f }; return v; };
		{ ID3D11ShaderResourceView* s[1] = { m_hooked.pShaderResource }; draw(m_rtvLow1, vp(0, 0, (float)m_w2, (float)m_h1), m_ps[0], s, 1, m_cb); }
		{ ID3D11ShaderResourceView* s[1] = { m_low1.pShaderResource }; draw(m_rtvLow, vp(0, 0, (float)m_w1, (float)m_h1), m_ps[1], s, 1, m_cb); }
		{ ID3D11ShaderResourceView* s[2] = { pSrc, m_low.pShaderResource }; draw(m_rtvVar, vp(0, 0, (float)m_w1, (float)m_h1), m_ps[2], s, 2, m_cb); }
		{ ID3D11ShaderResourceView* s[4] = { m_hooked.pShaderResource, pSrc, m_low.pShaderResource, m_var.pShaderResource };
		  draw(rtvTarget, vp((float)dstRect.left, (float)dstRect.top, (float)m_w2, (float)m_h2), m_ps[3], s, 4, m_cb); }
		return S_OK;
	}

private:
	void ReleaseTextures()
	{
		m_rtvLow1.Release(); m_rtvLow.Release(); m_rtvVar.Release();
		m_hooked.Release(); m_low1.Release(); m_low.Release(); m_var.Release();
		m_w1 = m_h1 = m_w2 = m_h2 = 0;
	}

	void Join() { if (m_thread.joinable()) m_thread.join(); }

	std::thread m_thread;
	std::atomic<int> m_compiled{ 0 };
	std::atomic<bool> m_stop{ false };
	bool m_started = false;
	int m_state = kOff;
	std::vector<ID3DBlob*> m_blobs;
	std::vector<CComPtr<ID3D11PixelShader>> m_ps;
	CComPtr<ID3D11Buffer> m_cb;
	Tex2D_t m_hooked, m_low1, m_low, m_var;
	CComPtr<ID3D11RenderTargetView> m_rtvLow1, m_rtvLow, m_rtvVar;
	UINT m_w1 = 0, m_h1 = 0, m_w2 = 0, m_h2 = 0;
};
