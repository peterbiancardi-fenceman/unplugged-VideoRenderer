// ClipGuard: RIFE v4.6 frame interpolation (24p -> 48p) with NVIDIA TensorRT, on the finished
// picture (the swap chain's back buffer, ClipGuard and everything else already drawn).
//
// Nothing of NVIDIA's is shipped. The TensorRT runtime (nvinfer_10.dll) and the CUDA runtime
// (cudart64_*.dll) are loaded from the folder named in %LOCALAPPDATA%\ClipGuard\rife\path.txt,
// and the engine (RIFE v4.6, built for this GPU, normally 1920 x 1088) is
// %LOCALAPPDATA%\ClipGuard\rife\rife.engine. Both are made by "Set up RIFE.bat".
//
// The model's input (1 x 11 x H x W, fp16, H x W a multiple of 64): the two pictures (RGB 0..1),
// the time between them (the strength: 0.05 to 0.5), and four helper planes (vs-mlrt's RIFE form:
// the x and y grids from -1 to 1 and their steps). Its output: the new picture (1 x 3 x H x W,
// fp16). The pictures go in and out through two D3D11 buffers shared with CUDA. After the model:
// the scale-up to the picture's size (Lanczos, plus the real frame's fine detail), then the
// scene-cut and still-area pass. Nothing leaves the GPU.

#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <string>
#include <vector>
#include <cstdio>
#include <cmath>
#include <functional>
#include <future>
#include <algorithm>
#include "trt/NvInfer.h"

HRESULT CompileShader(const std::string& srcCode, const D3D_SHADER_MACRO* pDefines, LPCSTR pTarget, ID3DBlob** ppShaderBlob);

class RifeTrt
{
public:
	~RifeTrt() { Release(); }

	// the libraries and the engine (the slow part) on a thread of their own, from the moment the film is opened.
	// PreloadWait: until that is done. Init then only makes what belongs to the picture.
	void Preload()
	{
		if (m_ready || m_pre.valid() || m_preOk) return;
		m_pre = std::async(std::launch::async, [this] { m_why.clear(); return LoadLibs() && LoadEngine(); });
	}
	void PreloadWait() { if (m_pre.valid()) m_preOk = m_pre.get(); }

	bool Ready() const { return m_ready; }
	const std::string& Why() const { return m_why; }   // why it isn't ready (for the log)
	UINT Width() const { return m_W; }
	UINT Height() const { return m_PH; }
	bool Scaled() const { return m_scaled; }   // 2.141.9: the engine is smaller than the picture (e.g. 1080p for 4K)
	double LastMs() const { return m_lastMs; }
	double PostMs() const { return m_postN ? m_postSum / m_postN : -1.0; }   // 2.146.0: scale-up + still/cut passes, average GPU ms        // CUDA time of the last finished run, -1 not known

	// Loads everything for pictures of w x h (the back buffer). False: m_why says why.
	bool Init(ID3D11Device* dev, UINT w, UINT h)
	{
		PreloadWait();
		const bool pre = m_preOk;
		if (!pre) Release();
		m_preOk = false;
		m_why.clear();
		m_fails = 0;   // 2.148.0
		if (!pre && !LoadLibs()) return false;
		if (!pre && !LoadEngine()) return false;
		// 2.141.9: an engine smaller than the picture (same shape): the two pictures are shrunk into
		// it and the result is scaled back up (bilinear both ways)
		m_picW = w; m_picH = h;
		m_scaled = m_W != w || m_warp;
		m_PH = m_scaled ? (UINT)std::lround((double)h * (double)m_W / (double)w) : h;
		if (m_W > w || m_H < m_PH || m_H - m_PH >= 64) { m_why = Fmt("engine is %ux%u, the picture %ux%u", m_W, m_H, w, h); return false; }
		if (!MakeGpu(dev)) return false;
		m_ready = true;
		return true;
	}

	// The picture in between prev and cur (both SRVs of w x h), into out (a UAV of w x h).
	// 2.150.0: an upscaler for the made frame (src -> rtv at the picture's size), e.g. RAVU-Zoom-AR;
	// nullptr: Lanczos in the scale-up pass.
	using UpFn = std::function<bool(ID3D11ShaderResourceView* src, ID3D11RenderTargetView* rtv)>;
	const wchar_t* UpName() const { return m_warp ? L"4K pixels" : m_upUsed ? L"RAVU" : L"Lanczos"; }
	bool Run(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* prev, ID3D11ShaderResourceView* cur, ID3D11UnorderedAccessView* out, float t = 0.5f, const UpFn* up = nullptr)
	{
		if (!m_ready) return false;
		// the time of the previous run (finished by now; never waits)
		if (m_evPending && cudaEventQuery_(m_ev1) == 0) {
			float ms = 0.0f;
			if (cudaEventElapsedTime_(&ms, m_ev0, m_ev1) == 0) m_lastMs = ms;
			m_evPending = false;
		}
		// 1. the two pictures into the model's input
		{
			ID3D11ShaderResourceView* srv[2] = { prev, cur };
			ID3D11UnorderedAccessView* uav[1] = { m_inUav };
			ID3D11Buffer* cb[1] = { m_cb };
			ID3D11SamplerState* smp[1] = { m_smp };
			ctx->CSSetShader(m_csPack, nullptr, 0);
			ctx->CSSetSamplers(0, 1, smp);
			ctx->CSSetShaderResources(0, 2, srv);
			ctx->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
			ctx->CSSetConstantBuffers(0, 1, cb);
			if (t != m_constT) m_constDone = false;   // 2.143.0: strength changed: write the t channel again
			m_constT = t;
			UpdateCb(ctx, m_constDone ? 0u : 1u, t);
			ctx->Dispatch((m_W / 2 + 7) / 8, (m_H + 7) / 8, 1);
			m_constDone = true;
			ID3D11ShaderResourceView* nsrv[2] = {};
			ID3D11UnorderedAccessView* nuav[1] = {};
			ctx->CSSetShaderResources(0, 2, nsrv);
			ctx->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
		}
		// 2.142.0: scene cut: how different the two pictures are (mean luma difference on a 256 x 144
		// grid), summed on the GPU; the last pass uses it, so nothing waits
		{
			// 2.161.2: the last pair's sum kept as [2] (the spike test), [3] = the cut decision (set below)
			const D3D11_BOX b0 = { 0, 0, 0, 4, 1, 1 };
			ctx->CopySubresourceRegion(m_prevBuf, 0, 0, 0, 0, m_diffBuf, 0, &b0);
			const UINT zero[4] = {};
			ctx->ClearUnorderedAccessViewUint(m_diffUav, zero);
			ctx->CopySubresourceRegion(m_diffBuf, 0, 8, 0, 0, m_prevBuf, 0, &b0);
			ID3D11ShaderResourceView* srv[2] = { prev, cur };
			ID3D11UnorderedAccessView* uav[1] = { m_diffUav };
			ID3D11SamplerState* smp[1] = { m_smp };
			ctx->CSSetShader(m_csDiff, nullptr, 0);
			ctx->CSSetShaderResources(0, 2, srv);
			ctx->CSSetUnorderedAccessViews(0, 1, uav, nullptr);
			ctx->CSSetSamplers(0, 1, smp);
			ctx->Dispatch(256 / 16, 144 / 16, 1);
			ID3D11ShaderResourceView* nsrv[2] = {};
			ID3D11UnorderedAccessView* nuav[1] = {};
			ctx->CSSetShaderResources(0, 2, nsrv);
			ctx->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
		}
		ctx->Flush();
		// 2. the model (CUDA, on the same GPU; mapping orders it after the D3D11 work above,
		// unmapping orders the D3D11 work below after it)
		void* res[2] = { m_inRes, m_outRes };
		if (cudaGraphicsMapResources_(2, res, m_stream) != 0) { m_why = "map failed"; m_fails++; return false; }
		void* pin = nullptr; void* pout = nullptr; size_t sz = 0;
		bool ok = cudaGraphicsResourceGetMappedPointer_(&pin, &sz, m_inRes) == 0 && cudaGraphicsResourceGetMappedPointer_(&pout, &sz, m_outRes) == 0;
		if (ok) ok = m_ctx->setTensorAddress(m_inName.c_str(), pin) && m_ctx->setTensorAddress(m_outName.c_str(), pout);
		if (ok) {
			cudaEventRecord_(m_ev0, m_stream);
			ok = m_ctx->enqueueV3(m_stream);
			cudaEventRecord_(m_ev1, m_stream);
			m_evPending = ok;
		}
		cudaGraphicsUnmapResources_(2, res, m_stream);
		if (!ok) { m_why = "enqueue failed"; m_fails++; return false; }
		// 3. the model's output into the picture
		{
			ID3D11ShaderResourceView* srv[1] = { m_outSrv };
			ID3D11UnorderedAccessView* uav[2] = { m_scaled ? m_smallUav.p : out, m_maskUav };
			ID3D11Buffer* cb[1] = { m_cb };
			ctx->CSSetShader(m_csUnpack, nullptr, 0);
			ctx->CSSetShaderResources(0, 1, srv);
			ctx->CSSetUnorderedAccessViews(0, m_warp ? 2 : 1, uav, nullptr);
			ctx->CSSetConstantBuffers(0, 1, cb);
			ctx->Dispatch((m_W / 2 + 7) / 8, (m_PH + 7) / 8, 1);
			ID3D11ShaderResourceView* nsrv[4] = {};
			ID3D11UnorderedAccessView* nuav[2] = {};
			QBegin(ctx);   // 2.146.0: GPU time of the scale-up and still/cut passes
			bool upDone = false;
			if (m_scaled && !m_warp && up && *up && MakeBig(ctx)) {   // 2.150.0: the chosen upscaler, the real frame's detail the same way
				ctx->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
				ctx->CSSetShaderResources(0, 1, nsrv);
				{   // the earlier frame shrunk as the engine got it
					ID3D11ShaderResourceView* dsrv[1] = { prev };
					ID3D11UnorderedAccessView* duav[1] = { m_smallPrevUav };
					ID3D11Buffer* dcb[1] = { m_cb };
					ID3D11SamplerState* smp[1] = { m_smp };
					ctx->CSSetShader(m_csDown, nullptr, 0);
					ctx->CSSetShaderResources(0, 1, dsrv);
					ctx->CSSetUnorderedAccessViews(0, 1, duav, nullptr);
					ctx->CSSetConstantBuffers(0, 1, dcb);
					ctx->CSSetSamplers(0, 1, smp);
					ctx->Dispatch((m_W + 7) / 8, (m_PH + 7) / 8, 1);
					ctx->CSSetShaderResources(0, 1, nsrv);
					ctx->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
					ctx->CSSetShader(nullptr, nullptr, 0);
				}
				if ((*up)(m_smallSrv, m_bigRtv[0]) && (*up)(m_smallPrevSrv, m_bigRtv[1])) {
					ID3D11ShaderResourceView* usrv[4] = { m_bigSrv[0], prev, cur, m_bigSrv[1] };
					ID3D11UnorderedAccessView* ouav[1] = { out };
					ID3D11Buffer* ucb[1] = { m_cb };
					ID3D11SamplerState* smp[1] = { m_smp };
					ctx->CSSetShader(m_csUpR, nullptr, 0);
					ctx->CSSetShaderResources(0, 4, usrv);
					ctx->CSSetUnorderedAccessViews(0, 1, ouav, nullptr);
					ctx->CSSetConstantBuffers(0, 1, ucb);
					ctx->CSSetSamplers(0, 1, smp);
					ctx->Dispatch((m_picW + 7) / 8, (m_picH + 7) / 8, 1);
					ID3D11ShaderResourceView* n4[4] = {};
					ctx->CSSetShaderResources(0, 4, n4);
					upDone = true;
				}
			}
			m_upUsed = upDone;
			if (m_scaled && !upDone) {   // 2.141.9: back up to the picture's size
				ctx->CSSetUnorderedAccessViews(0, 2, nuav, nullptr);
				ID3D11ShaderResourceView* ssrv[4] = { m_smallSrv, prev, cur, m_maskSrv };   // 2.146.0: the real frames for their detail
				ID3D11UnorderedAccessView* ouav[1] = { out };
				ID3D11SamplerState* smp[1] = { m_smp };
				ctx->CSSetShader(m_csUp, nullptr, 0);
				ctx->CSSetShaderResources(0, 4, ssrv);
				ctx->CSSetUnorderedAccessViews(0, 1, ouav, nullptr);
				ctx->CSSetSamplers(0, 1, smp);
				ctx->Dispatch((m_picW + 7) / 8, (m_picH + 7) / 8, 1);
			}
			ID3D11Buffer* ncb[1] = {};
			ctx->CSSetShaderResources(0, 4, nsrv);
			ctx->CSSetUnorderedAccessViews(0, 1, nuav, nullptr);
			ctx->CSSetConstantBuffers(0, 1, ncb);
			ctx->CSSetShader(nullptr, nullptr, 0);
		}
		// 2.142.0: at a scene cut the earlier picture again instead of a blend of two shots
		{
			const bool copied = CopyMade(ctx, out);
			UpdateCb(ctx, 0u, t, copied ? 1u : 0u);
			ID3D11ShaderResourceView* srv[3] = { prev, copied ? m_madeSrv.p : nullptr, cur };   // 2.144.0: cur for still areas
			ID3D11UnorderedAccessView* uav[2] = { out, m_diffUav };   // 2.145.0: the cut sum read and the still count added here
			ctx->CSSetShader(m_csCut, nullptr, 0);
			ctx->CSSetShaderResources(0, 3, srv);
			ctx->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
			ID3D11Buffer* cb[1] = { m_cb };
			ctx->CSSetConstantBuffers(0, 1, cb);
			ctx->Dispatch((m_picW + 15) / 16, (m_picH + 15) / 16, 1);
			ID3D11ShaderResourceView* nsrv[3] = {};
			ID3D11UnorderedAccessView* nuav[2] = {};
			ID3D11Buffer* ncb[1] = {};
			ctx->CSSetShaderResources(0, 3, nsrv);
			ctx->CSSetUnorderedAccessViews(0, 2, nuav, nullptr);
			QEnd(ctx);
			// counted for the log two runs later (never waiting): [0] the cut sum, [1] still pixels
			ctx->CopyResource(m_diffStage[m_stageW], m_diffBuf);
			{ LARGE_INTEGER qq; QueryPerformanceCounter(&qq); m_stageQ[m_stageW] = qq.QuadPart; }   // 2.161.1: when, for the log
			m_stageW = (m_stageW + 1) % 3;
			if (m_stageN < 3) m_stageN++;
			if (m_stageN == 3) {
				D3D11_MAPPED_SUBRESOURCE mm;
				if (SUCCEEDED(ctx->Map(m_diffStage[m_stageW], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mm))) {
					const UINT* v = (const UINT*)mm.pData;
					// 2.161.1: pairs that differ 4% or more, with when, for the log (cuts and near misses)
					const float pct = 100.0f * (float)v[0] / (1000.0f * 256.0f * 144.0f);
					const bool isCut = v[3] != 0;   // 2.161.2: the shader's decision (10%+, or a 6%+ spike)
					const int kind = v[0] > kCutSum ? 0 : (isCut ? 1 : 2);   // cut / quick / near
					if (isCut || v[0] > kNearSum) {
						m_dr[m_drHead] = { m_stageQ[m_stageW], pct, kind };
						m_drHead = (m_drHead + 1) % kDrRecs;
						m_drNew = std::min(m_drNew + 1, kDrRecs);
						if (kind == 2) m_near++;
						if (kind == 1) m_quick++;
					}
					if (isCut) m_cuts++;
					else if (m_picW && m_picH) { m_stillSum += 100.0 * v[1] / ((double)m_picW * m_picH); m_stillN++; }
					ctx->Unmap(m_diffStage[m_stageW], 0);
				}
			}
			ctx->CSSetConstantBuffers(0, 1, ncb);
			ctx->CSSetShader(nullptr, nullptr, 0);
		}
		return true;
	}

	void Release()
	{
		PreloadWait();
		m_preOk = false;
		m_ready = false;
		if (m_inRes && cudaGraphicsUnregisterResource_) cudaGraphicsUnregisterResource_(m_inRes);
		if (m_outRes && cudaGraphicsUnregisterResource_) cudaGraphicsUnregisterResource_(m_outRes);
		m_inRes = m_outRes = nullptr;
		if (m_ev0 && cudaEventDestroy_) cudaEventDestroy_(m_ev0);
		if (m_ev1 && cudaEventDestroy_) cudaEventDestroy_(m_ev1);
		m_ev0 = m_ev1 = nullptr;
		if (m_stream && cudaStreamDestroy_) cudaStreamDestroy_(m_stream);
		m_stream = nullptr;
		delete m_ctx; m_ctx = nullptr;
		delete m_engine; m_engine = nullptr;
		delete m_runtime; m_runtime = nullptr;
		m_inBuf.Release(); m_outBuf.Release(); m_inUav.Release(); m_outSrv.Release();
		m_cb.Release(); m_csPack.Release(); m_csUnpack.Release();
		for (int i = 0; i < 3; i++) { m_qDis[i].Release(); m_qT0[i].Release(); m_qT1[i].Release(); }
		m_qOk = false; m_qW = 0; m_qN = 0; m_postSum = 0.0; m_postN = 0;
		m_csDown.Release(); m_csUpR.Release(); m_smallPrev.Release(); m_smallPrevSrv.Release(); m_smallPrevUav.Release();
		for (int i = 0; i < 2; i++) { m_big[i].Release(); m_bigSrv[i].Release(); m_bigRtv[i].Release(); }
		m_bigTried = false; m_upUsed = false;
		m_mask.Release(); m_maskSrv.Release(); m_maskUav.Release(); m_csUp.Release(); m_small.Release(); m_smallSrv.Release(); m_smallUav.Release(); m_smp.Release();
		m_made.Release(); m_madeSrv.Release(); m_madeTried = false;
		m_csDiff.Release(); m_csCut.Release(); m_diffBuf.Release(); m_diffUav.Release();
		for (auto& t : m_diffStage) t.Release();
		m_stageW = 0; m_stageN = 0; m_cuts = 0; m_stillSum = 0.0; m_stillN = 0;
		m_near = 0; m_drNew = 0;   // 2.161.1
		m_quick = 0; m_prevBuf.Release();   // 2.161.2
		m_constDone = false; m_evPending = false; m_lastMs = -1.0;
	}

	int Fails() const { return m_fails; }
	// 2.142.0: scene cuts found (the in-between slot shows the earlier frame again)
	unsigned Cuts() const { return m_cuts; }
	// 2.161.1: frame pairs between 4% and the cut (blended, not caught), and the newest pairs of 4% or
	// more with their time (QPC at the run), taken once each for the log
	unsigned Near() const { return m_near; }
	unsigned Quick() const { return m_quick; }   // 2.161.2: cuts found by the spike rule (under 10%)
	struct DiffRec { LONGLONG q; float pct; int kind; };   // kind: 0 cut (10%+), 1 quick (spike), 2 near (blended)
	int TakeDiffs(DiffRec* out, int max)
	{
		const int n = std::min(m_drNew, max);
		for (int i = 0; i < n; i++) out[i] = m_dr[(m_drHead - m_drNew + i + kDrRecs) % kDrRecs];
		m_drNew -= n;
		return n;
	}
	double StillPct() const { return m_stillN ? m_stillSum / m_stillN : -1.0; }   // 2.145.0: average share of the picture kept real

private:
	class Logger : public nvinfer1::ILogger {
	public:
		std::string last;
		void log(Severity s, const char* msg) noexcept override { if (s <= Severity::kWARNING && msg) last = msg; }
	};

	template <class... A> static std::string Fmt(const char* f, A... a) { char b[512]; snprintf(b, sizeof(b), f, a...); return b; }

	static std::wstring Dir()
	{
		wchar_t p[MAX_PATH] = {};
		DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", p, MAX_PATH);
		if (n == 0 || n >= MAX_PATH) return L"";
		return std::wstring(p) + L"\\ClipGuard\\rife";
	}

	bool LoadLibs()
	{
		const std::wstring dir = Dir();
		std::wstring trtDir;
		if (FILE* f = _wfopen((dir + L"\\path.txt").c_str(), L"rb")) {
			char line[1024] = {};
			if (fgets(line, sizeof(line), f)) {
				std::string s(line);
				while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
				int wn = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
				if (wn > 0) { trtDir.resize(wn); MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &trtDir[0], wn); trtDir.resize(wn - 1); }
			}
			fclose(f);
		}
		if (trtDir.empty()) { m_why = "no %LOCALAPPDATA%\\ClipGuard\\rife\\path.txt (run Set up RIFE.bat)"; return false; }
		// TensorRT loads more of its DLLs by name later: the folder goes in front of PATH (this process only)
		{
			std::vector<wchar_t> path(32768);
			DWORD pn = GetEnvironmentVariableW(L"PATH", path.data(), (DWORD)path.size());
			std::wstring np = trtDir + L";" + std::wstring(path.data(), pn < path.size() ? pn : 0);
			SetEnvironmentVariableW(L"PATH", np.c_str());
		}
		// the CUDA runtime: cudart64_*.dll in that folder
		std::wstring cudart;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((trtDir + L"\\cudart64_*.dll").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE) { cudart = trtDir + L"\\" + fd.cFileName; FindClose(h); }
		if (cudart.empty()) { m_why = "no cudart64_*.dll in the TensorRT folder"; return false; }
		const DWORD fl = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
		m_cudart = LoadLibraryExW(cudart.c_str(), nullptr, fl);
		if (!m_cudart) { m_why = Fmt("can't load the CUDA runtime (error %lu)", GetLastError()); return false; }
		bool ok = true;
		auto get = [&](auto& fn, const char* name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(m_cudart, name)); if (!fn) { ok = false; m_why = std::string("CUDA runtime has no ") + name; } };
		get(cudaD3D11GetDevice_, "cudaD3D11GetDevice");
		get(cudaSetDevice_, "cudaSetDevice");
		get(cudaStreamCreate_, "cudaStreamCreate");
		get(cudaStreamDestroy_, "cudaStreamDestroy");
		get(cudaGraphicsD3D11RegisterResource_, "cudaGraphicsD3D11RegisterResource");
		get(cudaGraphicsUnregisterResource_, "cudaGraphicsUnregisterResource");
		get(cudaGraphicsMapResources_, "cudaGraphicsMapResources");
		get(cudaGraphicsUnmapResources_, "cudaGraphicsUnmapResources");
		get(cudaGraphicsResourceGetMappedPointer_, "cudaGraphicsResourceGetMappedPointer");
		get(cudaEventCreate_, "cudaEventCreate");
		get(cudaEventDestroy_, "cudaEventDestroy");
		get(cudaEventRecord_, "cudaEventRecord");
		get(cudaEventQuery_, "cudaEventQuery");
		get(cudaEventElapsedTime_, "cudaEventElapsedTime");
		get(cudaGetErrorString_, "cudaGetErrorString");
		if (!ok) return false;
		m_nvinfer = LoadLibraryExW((trtDir + L"\\nvinfer_10.dll").c_str(), nullptr, fl);
		if (!m_nvinfer) { m_why = Fmt("can't load nvinfer_10.dll (error %lu)", GetLastError()); return false; }
		createRuntime_ = reinterpret_cast<void* (*)(void*, int32_t)>(GetProcAddress(m_nvinfer, "createInferRuntime_INTERNAL"));
		if (!createRuntime_) { m_why = "nvinfer_10.dll has no createInferRuntime_INTERNAL"; return false; }
		return true;
	}

	bool LoadEngine()
	{
		std::vector<char> data;
		if (FILE* f = _wfopen((Dir() + L"\\rife.engine").c_str(), L"rb")) {
			fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
			if (n > 0) { data.resize((size_t)n); if (fread(data.data(), 1, (size_t)n, f) != (size_t)n) data.clear(); }
			fclose(f);
		}
		if (data.empty()) { m_why = "no %LOCALAPPDATA%\\ClipGuard\\rife\\rife.engine (run Set up RIFE.bat)"; return false; }
		m_runtime = static_cast<nvinfer1::IRuntime*>(createRuntime_(&m_log, NV_TENSORRT_VERSION));
		if (!m_runtime) { m_why = "TensorRT runtime not created: " + m_log.last; return false; }
		m_engine = m_runtime->deserializeCudaEngine(data.data(), data.size());
		if (!m_engine) { m_why = "engine not loaded (built by another TensorRT or for another GPU?): " + m_log.last; return false; }
		for (int32_t i = 0; i < m_engine->getNbIOTensors(); i++) {
			const char* nm = m_engine->getIOTensorName(i);
			if (m_engine->getTensorIOMode(nm) == nvinfer1::TensorIOMode::kINPUT) m_inName = nm; else m_outName = nm;
		}
		const nvinfer1::Dims di = m_engine->getTensorShape(m_inName.c_str());
		const nvinfer1::Dims dout = m_engine->getTensorShape(m_outName.c_str());
		if (di.nbDims != 4 || di.d[1] != 11 || dout.nbDims != 4 || (dout.d[1] != 3 && dout.d[1] != 5)) { m_why = "engine's input / output isn't RIFE's (11 / 3 or 5 planes)"; return false; }
		m_warp = dout.d[1] == 5;   // it gives the motion and the blend, the picture is made from the real frames
		if (m_engine->getTensorDataType(m_inName.c_str()) != nvinfer1::DataType::kHALF || m_engine->getTensorDataType(m_outName.c_str()) != nvinfer1::DataType::kHALF) {
			m_why = "engine's input / output isn't fp16 (build it with --inputIOFormats=fp16:chw --outputIOFormats=fp16:chw)"; return false;
		}
		if (m_engine->getTensorFormat(m_inName.c_str()) != nvinfer1::TensorFormat::kLINEAR || m_engine->getTensorFormat(m_outName.c_str()) != nvinfer1::TensorFormat::kLINEAR) {
			m_why = "engine's input / output isn't planar (chw)"; return false;
		}
		m_H = (UINT)di.d[2]; m_W = (UINT)di.d[3];
		if (m_H == 0 || m_W == 0 || (m_W & 1)) { m_why = "engine has no fixed size"; return false; }
		m_ctx = m_engine->createExecutionContext();
		if (!m_ctx) { m_why = "no execution context: " + m_log.last; return false; }
		return true;
	}

	bool MakeGpu(ID3D11Device* dev)
	{
		// CUDA on the GPU the renderer draws with
		CComQIPtr<IDXGIDevice> dxgiDev(dev);
		CComPtr<IDXGIAdapter> ad;
		int cudev = -1;
		if (!dxgiDev || FAILED(dxgiDev->GetAdapter(&ad)) || cudaD3D11GetDevice_(&cudev, ad) != 0 || cudev < 0) { m_why = "this GPU isn't a CUDA device"; return false; }
		if (cudaSetDevice_(cudev) != 0) { m_why = "cudaSetDevice failed"; return false; }
		if (cudaStreamCreate_(&m_stream) != 0 || cudaEventCreate_(&m_ev0) != 0 || cudaEventCreate_(&m_ev1) != 0) { m_why = "no CUDA stream"; return false; }
		// the shared buffers
		const UINT plane = m_W * m_H;
		auto makeBuf = [&](UINT bytes, CComPtr<ID3D11Buffer>& buf) -> bool {
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = bytes;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &buf));
		};
		const UINT outN = m_warp ? 5 : 3;
		if (!makeBuf(plane * 11 * 2, m_inBuf) || !makeBuf(plane * outN * 2, m_outBuf)) { m_why = "can't make the shared buffers (video memory?)"; return false; }
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		ud.Buffer.NumElements = plane * 11 * 2 / 4; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = DXGI_FORMAT_R32_TYPELESS; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		sd.BufferEx.NumElements = plane * outN * 2 / 4; sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		if (FAILED(dev->CreateUnorderedAccessView(m_inBuf, &ud, &m_inUav)) || FAILED(dev->CreateShaderResourceView(m_outBuf, &sd, &m_outSrv))) { m_why = "can't make the buffer views"; return false; }
		if (cudaGraphicsD3D11RegisterResource_(&m_inRes, m_inBuf, 0) != 0 || cudaGraphicsD3D11RegisterResource_(&m_outRes, m_outBuf, 0) != 0) {
			m_why = "CUDA can't use the D3D11 buffers"; return false;
		}
		// the shaders
		CComPtr<ID3DBlob> b1, b2;
		if (FAILED(CompileShader(kPack, nullptr, "cs_5_0", &b1)) || FAILED(dev->CreateComputeShader(b1->GetBufferPointer(), b1->GetBufferSize(), nullptr, &m_csPack))) { m_why = "pack shader failed"; return false; }
		if (FAILED(CompileShader(m_warp ? kUnpackM : kUnpack, nullptr, "cs_5_0", &b2)) || FAILED(dev->CreateComputeShader(b2->GetBufferPointer(), b2->GetBufferSize(), nullptr, &m_csUnpack))) { m_why = "unpack shader failed"; return false; }
		// 2.141.9: the sampler (shrinking, scaling up) and, for a smaller engine, its picture and the scaling-up shader
		D3D11_SAMPLER_DESC smd = {};
		smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		smd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(dev->CreateSamplerState(&smd, &m_smp))) { m_why = "no sampler"; return false; }
		if (m_scaled) {
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = m_W; td.Height = m_PH; td.MipLevels = 1; td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			CComPtr<ID3DBlob> b3;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_small)) || FAILED(dev->CreateShaderResourceView(m_small, nullptr, &m_smallSrv)) ||
				FAILED(dev->CreateUnorderedAccessView(m_small, nullptr, &m_smallUav))) { m_why = "can't make the small picture"; return false; }
			td.Format = DXGI_FORMAT_R16_FLOAT;
			if (m_warp && (FAILED(dev->CreateTexture2D(&td, nullptr, &m_mask)) || FAILED(dev->CreateShaderResourceView(m_mask, nullptr, &m_maskSrv)) ||
				FAILED(dev->CreateUnorderedAccessView(m_mask, nullptr, &m_maskUav)))) { m_why = "can't make the blend picture"; return false; }
			if (FAILED(CompileShader(m_warp ? kWarp : kUp, nullptr, "cs_5_0", &b3)) || FAILED(dev->CreateComputeShader(b3->GetBufferPointer(), b3->GetBufferSize(), nullptr, &m_csUp))) { m_why = "scale-up shader failed"; return false; }
		}
		// 2.142.0: the scene cut test: a 4-byte sum on the GPU, its shaders, and three read-back copies for the log
		{
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS; bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			D3D11_UNORDERED_ACCESS_VIEW_DESC u = {}; u.Format = DXGI_FORMAT_R32_TYPELESS; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; u.Buffer.NumElements = 4; u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			D3D11_BUFFER_DESC sd2 = {}; sd2.ByteWidth = 16; sd2.Usage = D3D11_USAGE_STAGING; sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			CComPtr<ID3DBlob> b4, b5;
			const std::string cutSum = std::to_string(kCutSum);
			const std::string spikeSum = std::to_string(kSpikeSum);
			const D3D_SHADER_MACRO cutDef[] = { { "CUTSUM", cutSum.c_str() }, { "SPIKESUM", spikeSum.c_str() }, { nullptr, nullptr } };
			bool ok2 = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &m_diffBuf)) && SUCCEEDED(dev->CreateUnorderedAccessView(m_diffBuf, &u, &m_diffUav))
				&& SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &m_prevBuf));
			for (auto& t : m_diffStage) ok2 = ok2 && SUCCEEDED(dev->CreateBuffer(&sd2, nullptr, &t));
			ok2 = ok2 && SUCCEEDED(CompileShader(kDiff, nullptr, "cs_5_0", &b4)) && SUCCEEDED(dev->CreateComputeShader(b4->GetBufferPointer(), b4->GetBufferSize(), nullptr, &m_csDiff))
				&& SUCCEEDED(CompileShader(kCut, cutDef, "cs_5_0", &b5)) && SUCCEEDED(dev->CreateComputeShader(b5->GetBufferPointer(), b5->GetBufferSize(), nullptr, &m_csCut));
			if (!ok2) { m_why = "scene cut test failed"; return false; }
		}
		{   // 2.146.0: timestamps for the passes after the model (optional: none, no time in the log)
			D3D11_QUERY_DESC qd = {};
			bool okq = true;
			for (int i = 0; i < 3; i++) {
				qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT; okq = okq && SUCCEEDED(dev->CreateQuery(&qd, &m_qDis[i]));
				qd.Query = D3D11_QUERY_TIMESTAMP; okq = okq && SUCCEEDED(dev->CreateQuery(&qd, &m_qT0[i])) && SUCCEEDED(dev->CreateQuery(&qd, &m_qT1[i]));
			}
			m_qOk = okq;
		}
		D3D11_BUFFER_DESC cd = {};
		cd.ByteWidth = 48; cd.Usage = D3D11_USAGE_DYNAMIC; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(dev->CreateBuffer(&cd, nullptr, &m_cb))) { m_why = "no constant buffer"; return false; }
		return true;
	}

	void UpdateCb(ID3D11DeviceContext* ctx, UINT writeConst, float t, UINT copied = 0)
	{
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(ctx->Map(m_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
		struct { UINT W, H, PH, wc; float t, gx, gy; UINT sc; UINT picW, picH, p2, p3; } c = { m_W, m_H, m_PH, writeConst, t, 2.0f / (float)(m_W - 1), 2.0f / (float)(m_H - 1), m_scaled ? 1u : 0u, m_picW, m_picH, copied, 0 };
		memcpy(m.pData, &c, sizeof(c));
		ctx->Unmap(m_cb, 0);
	}

	// Two pixels per thread (fp16 pairs in one 32-bit word). Rows below the picture repeat its last row.
	static constexpr const char* kPack = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
SamplerState S : register(s0);
RWByteAddressBuffer O : register(u0);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
uint P2(float a, float b) { return f32tof16(a) | (f32tof16(b) << 16); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint x = id.x * 2, y = id.y;
	if (x >= W || y >= H) return;
	uint sy = min(y, PH - 1);
	float3 a0, a1, b0, b1;
	if (sc != 0) {   // shrunk: each engine pixel the average of its picture pixels (bilinear at their middle)
		float2 u0 = float2((x + 0.5) / W, (sy + 0.5) / PH), u1 = float2((x + 1.5) / W, (sy + 0.5) / PH);
		a0 = saturate(A.SampleLevel(S, u0, 0).rgb); a1 = saturate(A.SampleLevel(S, u1, 0).rgb);
		b0 = saturate(B.SampleLevel(S, u0, 0).rgb); b1 = saturate(B.SampleLevel(S, u1, 0).rgb);
	} else {
		a0 = saturate(A.Load(int3(x, sy, 0)).rgb); a1 = saturate(A.Load(int3(x + 1, sy, 0)).rgb);
		b0 = saturate(B.Load(int3(x, sy, 0)).rgb); b1 = saturate(B.Load(int3(x + 1, sy, 0)).rgb);
	}
	uint pb = W * H * 2, o = (y * W + x) * 2;
	O.Store(o + 0 * pb, P2(a0.r, a1.r));
	O.Store(o + 1 * pb, P2(a0.g, a1.g));
	O.Store(o + 2 * pb, P2(a0.b, a1.b));
	O.Store(o + 3 * pb, P2(b0.r, b1.r));
	O.Store(o + 4 * pb, P2(b0.g, b1.g));
	O.Store(o + 5 * pb, P2(b0.b, b1.b));
	if (wc != 0) {
		O.Store(o + 6 * pb, P2(t, t));
		O.Store(o + 7 * pb, P2(x * gx - 1.0, (x + 1) * gx - 1.0));
		O.Store(o + 8 * pb, P2(y * gy - 1.0, y * gy - 1.0));
		O.Store(o + 9 * pb, P2(gx, gx));
		O.Store(o + 10 * pb, P2(gy, gy));
	}
}
)";

	static constexpr const char* kUnpack = R"(
ByteAddressBuffer I : register(t0);
RWTexture2D<float4> O : register(u0);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint x = id.x * 2, y = id.y;
	if (x >= W || y >= PH) return;
	uint pb = W * H * 2, o = (y * W + x) * 2;
	uint r = I.Load(o), g = I.Load(o + pb), b = I.Load(o + 2 * pb);
	O[uint2(x, y)]     = float4(saturate(f16tof32(r & 0xffff)), saturate(f16tof32(g & 0xffff)), saturate(f16tof32(b & 0xffff)), 1.0);
	O[uint2(x + 1, y)] = float4(saturate(f16tof32(r >> 16)), saturate(f16tof32(g >> 16)), saturate(f16tof32(b >> 16)), 1.0);
}
)";

	// 2.141.9: the small picture scaled back up to the picture's size
	// 2.146.0: Lanczos (2 lobes, 4 x 4) instead of bilinear, plus the fine detail the shrink lost,
	// taken from the earlier real full-size frame (its own detail: itself minus itself shrunk and
	// scaled up the same way); less of it where the two real frames differ (fast motion), where
	// it would land in the wrong place.
	// 2.150.0: the earlier frame shrunk to the engine's size (as the pack pass samples it)
	static constexpr const char* kDown = R"(
Texture2D<float4> A : register(t0);
SamplerState S : register(s0);
RWTexture2D<float4> O : register(u0);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= W || id.y >= PH) return;
	O[id.xy] = float4(saturate(A.SampleLevel(S, (id.xy + 0.5) / float2(W, PH), 0).rgb), 1.0);
}
)";
	// 2.150.0: the made frame scaled up by the chosen upscaler (G), plus the earlier real frame's
	// own detail (itself minus itself shrunk and scaled up the same way, GA), less where it moves
	static constexpr const char* kUpR = R"(
Texture2D<float4> G : register(t0);
Texture2D<float4> A : register(t1);
Texture2D<float4> B : register(t2);
Texture2D<float4> GA : register(t3);
SamplerState S : register(s0);
RWTexture2D<float4> O : register(u0);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
static const float kMoveLo = 0.02, kMoveHi = 0.08;
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= picW || id.y >= picH) return;
	float2 eng = float2(W, PH), k = eng / float2(picW, picH);
	float3 a = saturate(A.Load(int3(id.xy, 0)).rgb);
	float2 u = (floor((id.xy + 0.5) * k) + 0.5) / eng;
	float3 dm = abs(A.SampleLevel(S, u, 0).rgb - B.SampleLevel(S, u, 0).rgb);
	float keep = 1.0 - saturate((max(dm.r, max(dm.g, dm.b)) - kMoveLo) / (kMoveHi - kMoveLo));
	O[id.xy] = float4(saturate(G.Load(int3(id.xy, 0)).rgb + (a - GA.Load(int3(id.xy, 0)).rgb) * keep), 1.0);
}
)";
	// a motion engine: its motion and blend as two pictures, then both real frames moved by it (Catmull-Rom, 9 reads) and blended
	static constexpr const char* kUnpackM = R"(
ByteAddressBuffer I : register(t0);
RWTexture2D<float4> O : register(u0);
RWTexture2D<float> K : register(u1);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint x = id.x * 2, y = id.y;
	if (x >= W || y >= PH) return;
	uint pb = W * H * 2, o = (y * W + x) * 2;
	uint4 f = uint4(I.Load(o), I.Load(o + pb), I.Load(o + 2 * pb), I.Load(o + 3 * pb));
	uint k = I.Load(o + 4 * pb);
	O[uint2(x, y)] = f16tof32(f & 0xffff); O[uint2(x + 1, y)] = f16tof32(f >> 16);
	K[uint2(x, y)] = f16tof32(k & 0xffff); K[uint2(x + 1, y)] = f16tof32(k >> 16);
}
)";
	static constexpr const char* kWarp = R"(
Texture2D<float4> F : register(t0);   // motion in engine pixels: xy for A, zw for B
Texture2D<float4> A : register(t1);
Texture2D<float4> B : register(t2);
Texture2D<float> K : register(t3);
SamplerState S : register(s0);
RWTexture2D<float4> O : register(u0);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
float3 Cat(Texture2D<float4> T, float2 p, float2 sz)   // p: the place in pixels, middles at .5
{
	float2 c = floor(p - 0.5) + 0.5, f = p - c;
	float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f), w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
	float2 w12 = w1 + w2, i = 1.0 / sz, p0 = (c - 1.0) * i, p3 = (c + 2.0) * i, p12 = (c + w2 / w12) * i;
	return T.SampleLevel(S, float2(p0.x, p0.y), 0).rgb * w0.x * w0.y + T.SampleLevel(S, float2(p12.x, p0.y), 0).rgb * w12.x * w0.y + T.SampleLevel(S, float2(p3.x, p0.y), 0).rgb * w3.x * w0.y
		+ T.SampleLevel(S, float2(p0.x, p12.y), 0).rgb * w0.x * w12.y + T.SampleLevel(S, float2(p12.x, p12.y), 0).rgb * w12.x * w12.y + T.SampleLevel(S, float2(p3.x, p12.y), 0).rgb * w3.x * w12.y
		+ T.SampleLevel(S, float2(p0.x, p3.y), 0).rgb * w0.x * w3.y + T.SampleLevel(S, float2(p12.x, p3.y), 0).rgb * w12.x * w3.y + T.SampleLevel(S, float2(p3.x, p3.y), 0).rgb * w3.x * w3.y;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= picW || id.y >= picH) return;
	float2 sz = float2(picW, picH), p = id.xy + 0.5, u = p / sz;
	float4 f = F.SampleLevel(S, u, 0) * (sz / float2(W, PH)).xyxy;
	O[id.xy] = float4(saturate(lerp(Cat(B, p + f.zw, sz), Cat(A, p + f.xy, sz), saturate(K.SampleLevel(S, u, 0)))), 1.0);
}
)";
	static constexpr const char* kUp = R"(
Texture2D<float4> I : register(t0);
Texture2D<float4> A : register(t1);
Texture2D<float4> B : register(t2);
SamplerState S : register(s0);
RWTexture2D<float4> O : register(u0);
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
static const float kMoveLo = 0.02, kMoveHi = 0.08;   // detail full below, none above (starting values)
float L2(float x)
{
	x = abs(x);
	if (x < 1e-5) return 1.0;
	if (x >= 2.0) return 0.0;
	float px = 3.14159265 * x;
	return 2.0 * sin(px) * sin(px * 0.5) / (px * px);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= picW || id.y >= picH) return;
	float2 eng = float2(W, PH), k = eng / float2(picW, picH);
	float2 s = (id.xy + 0.5) * k - 0.5, f = floor(s), fr = s - f;
	float3 acc = 0, accA = 0;
	float ws = 0;
	[unroll] for (int j = -1; j <= 2; j++)
	[unroll] for (int i = -1; i <= 2; i++) {
		int2 q = clamp(int2(f) + int2(i, j), int2(0, 0), int2(W - 1, PH - 1));
		float w = L2(i - fr.x) * L2(j - fr.y);
		acc += w * I.Load(int3(q, 0)).rgb;
		accA += w * saturate(A.SampleLevel(S, (q + 0.5) / eng, 0).rgb);   // the earlier frame shrunk as the engine got it
		ws += w;
	}
	acc /= ws; accA /= ws;
	float3 a = saturate(A.Load(int3(id.xy, 0)).rgb);
	float2 u = (floor((id.xy + 0.5) * k) + 0.5) / eng;
	float3 dm = abs(A.SampleLevel(S, u, 0).rgb - B.SampleLevel(S, u, 0).rgb);
	float keep = 1.0 - saturate((max(dm.r, max(dm.g, dm.b)) - kMoveLo) / (kMoveHi - kMoveLo));
	O[id.xy] = float4(saturate(acc + (a - accA) * keep), 1.0);
}
)";

	// 2.142.0: scene cut. The mean luma difference of the two pictures (0..1, signal values) on a 256 x 144
	// grid, x 1000 per sample, summed: a cut above kCutMean (a starting value, to be checked on films).
	static constexpr float kCutMean = 0.10f;
	static constexpr UINT kCutSum = (UINT)(kCutMean * 1000.0f * 256.0f * 144.0f);
	// 2.161.1: near misses for the log: 4% and up (blended)
	static constexpr float kNearMean = 0.04f;
	// 2.161.2: the spike rule: a cut also when the pair differs 6% or more and at least twice the pair
	// before (a cut or whip pan jumps in one frame; a pan builds up over several)
	static constexpr float kSpikeMean = 0.06f;
	static constexpr UINT kSpikeSum = (UINT)(kSpikeMean * 1000.0f * 256.0f * 144.0f);
	static constexpr UINT kNearSum = (UINT)(kNearMean * 1000.0f * 256.0f * 144.0f);
	static constexpr int kDrRecs = 64;
	LONGLONG m_stageQ[3] = {};
	DiffRec m_dr[kDrRecs] = {};
	int m_drHead = 0, m_drNew = 0;
	unsigned m_near = 0;
	unsigned m_quick = 0;
	CComPtr<ID3D11Buffer> m_prevBuf;   // 2.161.2: the last pair's sum, carried over the clear
	static constexpr const char* kDiff = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
SamplerState S : register(s0);
RWByteAddressBuffer O : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float2 u = float2((id.x + 0.5) / 256.0, (id.y + 0.5) / 144.0);
	float3 w = float3(0.2627, 0.6780, 0.0593);
	float d = abs(dot(saturate(A.SampleLevel(S, u, 0).rgb), w) - dot(saturate(B.SampleLevel(S, u, 0).rgb), w));
	uint dummy;
	O.InterlockedAdd(0, (uint)(d * 1000.0 + 0.5), dummy);
}
)";
	static constexpr const char* kCut = R"(
Texture2D<float4> P : register(t0);
Texture2D<float4> M : register(t1);   // RIFE's picture (a copy of O, which can't be read here)
Texture2D<float4> N : register(t2);
RWTexture2D<float4> O : register(u0);
RWByteAddressBuffer D : register(u1);   // 2.145.0: [0] the cut sum, [1] still pixels (added here)
cbuffer C : register(b0) { uint W; uint H; uint PH; uint wc; float t; float gx; float gy; uint sc; uint picW; uint picH; uint p2; uint p3; };
// 2.144.0: still areas (titles, words on screen): where the two real pictures are the same, the
// real full-size pixels (their average) instead of RIFE's, which is made at the engine's size and
// can drag still edges along with the motion behind them.
// the same means the same PATTERN, not one pixel on its own (2.145.0): in what moves many
// pixels are alike by chance, and each was put over RIFE's (specks, jagged lines, cracks). Now a pixel
// counts when the two differ by kStill or less AND the 7 x 7 around it is alike in both (correlation
// from 90%, all of it from 95%) and has a pattern to tell by (spread from 4%, all of it from 6%).
// Elsewhere RIFE's pixel stays. Black in both pictures (black bars, space) stays black unless RIFE
// has something over kDark there (a bright thing passing over black). 40 moments of 40 films: specks in what moves 0.889 to 0.001%.
static const float kStill = 0.03;   // largest difference that counts as the same (a starting value)
static const float kBlack = 1.5 / 1023.0, kDark = 0.04;
groupshared uint gStill;
groupshared float2 gL[22 * 22];       // both pictures' luma, the group's 16 x 16 and 3 around
groupshared float gA[22 * 16], gB[22 * 16], gAA[22 * 16], gBB[22 * 16], gAB[22 * 16];   // sums of 7 along each line
void Get(uint k, int2 org)
{
	int2 q = clamp(org + int2(k % 22, k / 22) - 3, int2(0, 0), int2(picW, picH) - 1);
	float3 w = float3(0.2627, 0.6780, 0.0593);
	gL[k] = float2(dot(P.Load(int3(q, 0)).rgb, w), dot(N.Load(int3(q, 0)).rgb, w));
}
void Line(uint k)
{
	uint o = (k / 16) * 22 + (k % 16);
	float2 s = 0, ss = 0; float ab = 0;
	[unroll] for (uint i = 0; i < 7; i++) { float2 v = gL[o + i]; s += v; ss += v * v; ab += v.x * v.y; }
	gA[k] = s.x; gB[k] = s.y; gAA[k] = ss.x; gBB[k] = ss.y; gAB[k] = ab;
}
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 lid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
	if (gi == 0) gStill = 0;
	const int2 org = int2(gid.xy) * 16;
	Get(gi, org);
	if (gi + 256 < 22 * 22) Get(gi + 256, org);
	GroupMemoryBarrierWithGroupSync();
	Line(gi);
	if (gi + 256 < 22 * 16) Line(gi + 256);
	GroupMemoryBarrierWithGroupSync();
	// 2.161.2: [2] = the pair before's sum: a 6%+ spike of at least twice it is a cut too
	const uint s = D.Load(0), pv = D.Load(8);
	const bool cut = s > CUTSUM || (s > SPIKESUM && s >= 2u * pv);
	if (id.x == 0 && id.y == 0) D.Store(12, cut ? 1u : 0u);
	if (id.x < picW && id.y < picH) {
		float3 a = P.Load(int3(id.xy, 0)).rgb;
		if (cut) O[id.xy] = float4(a, 1.0);
		else {
			float3 b = N.Load(int3(id.xy, 0)).rgb, d = abs(a - b);
			if (max(d.r, max(d.g, d.b)) <= kStill) {
				float2 m = 0, q = 0; float ab = 0;
				[unroll] for (uint i = 0; i < 7; i++) {
					uint k = (lid.y + i) * 16 + lid.x;
					m += float2(gA[k], gB[k]); q += float2(gAA[k], gBB[k]); ab += gAB[k];
				}
				m /= 49.0; q /= 49.0; ab /= 49.0;
				float2 v = max(q - m * m, 0.0);
				float alike = (ab - m.x * m.y) / sqrt(max(v.x * v.y, 1e-10)), spread = sqrt(min(v.x, v.y));
				float f = saturate((alike - 0.90) / 0.05) * saturate((spread - 0.04) / 0.02);
				if (p2 == 0) f = f >= 0.5 ? 1.0 : 0.0;   // no copy of RIFE's picture: one or the other
				if (f < 1.0 && max(max(a.r, max(a.g, a.b)), max(b.r, max(b.g, b.b))) <= kBlack) {
					float3 x = M.Load(int3(id.xy, 0)).rgb;
					if (p2 == 0 || max(x.r, max(x.g, x.b)) <= kDark) f = 1.0;
				}
				if (f > 0.0) {
					float3 r = 0.5 * (a + b);
					if (f < 1.0) r = lerp(M.Load(int3(id.xy, 0)).rgb, r, f);
					O[id.xy] = float4(r, 1.0);
					if (f >= 0.5) InterlockedAdd(gStill, 1);
				}
			}
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi == 0 && gStill != 0) D.InterlockedAdd(4, gStill);
}
)";
	// RIFE's picture copied, for the soft edge of the still areas
	CComPtr<ID3D11Texture2D> m_made;
	CComPtr<ID3D11ShaderResourceView> m_madeSrv;
	bool m_madeTried = false;
	bool CopyMade(ID3D11DeviceContext* ctx, ID3D11UnorderedAccessView* out)
	{
		CComPtr<ID3D11Resource> res;
		out->GetResource(&res);
		if (!m_madeTried) {
			m_madeTried = true;
			CComQIPtr<ID3D11Texture2D> tex(res);
			CComPtr<ID3D11Device> dev;
			ctx->GetDevice(&dev);
			if (tex && dev) {
				D3D11_TEXTURE2D_DESC td = {};
				tex->GetDesc(&td);
				td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = 0; td.MiscFlags = 0;
				if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_made)) || FAILED(dev->CreateShaderResourceView(m_made, nullptr, &m_madeSrv))) { m_madeSrv.Release(); m_made.Release(); }
			}
		}
		if (!m_madeSrv) return false;
		ctx->CopyResource(m_made, res);
		return true;
	}
	CComPtr<ID3D11ComputeShader> m_csDiff, m_csCut;
	CComPtr<ID3D11Buffer> m_diffBuf, m_diffStage[3];
	CComPtr<ID3D11UnorderedAccessView> m_diffUav;
	int m_stageW = 0, m_stageN = 0;
	unsigned m_cuts = 0;
	double m_stillSum = 0.0; unsigned m_stillN = 0;   // 2.145.0

	Logger m_log;
	std::string m_why;
	bool m_ready = false, m_constDone = false, m_evPending = false;
	std::future<bool> m_pre;
	bool m_preOk = false;
	UINT m_W = 0, m_H = 0, m_PH = 0;
	UINT m_picW = 0, m_picH = 0;
	bool m_scaled = false;
	bool m_warp = false;
	CComPtr<ID3D11Texture2D> m_mask;
	CComPtr<ID3D11ShaderResourceView> m_maskSrv;
	CComPtr<ID3D11UnorderedAccessView> m_maskUav;
	CComPtr<ID3D11Texture2D> m_small;
	CComPtr<ID3D11ShaderResourceView> m_smallSrv;
	CComPtr<ID3D11UnorderedAccessView> m_smallUav;
	CComPtr<ID3D11ComputeShader> m_csUp;
	// 2.150.0: for an upscaler other than Lanczos: the earlier frame shrunk, both scaled up (RTVs)
	CComPtr<ID3D11ComputeShader> m_csDown, m_csUpR;
	CComPtr<ID3D11Texture2D> m_smallPrev, m_big[2];
	CComPtr<ID3D11ShaderResourceView> m_smallPrevSrv, m_bigSrv[2];
	CComPtr<ID3D11UnorderedAccessView> m_smallPrevUav;
	CComPtr<ID3D11RenderTargetView> m_bigRtv[2];
	bool m_bigTried = false, m_upUsed = false;
	bool MakeBig(ID3D11DeviceContext* ctx)
	{
		if (m_bigRtv[1]) return true;
		if (m_bigTried) return false;
		m_bigTried = true;
		CComPtr<ID3D11Device> dev;
		ctx->GetDevice(&dev);
		if (!dev) return false;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = m_W; td.Height = m_PH; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		bool ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &m_smallPrev)) && SUCCEEDED(dev->CreateShaderResourceView(m_smallPrev, nullptr, &m_smallPrevSrv))
			&& SUCCEEDED(dev->CreateUnorderedAccessView(m_smallPrev, nullptr, &m_smallPrevUav));
		td.Width = m_picW; td.Height = m_picH; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		for (int i = 0; i < 2 && ok; i++)
			ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &m_big[i])) && SUCCEEDED(dev->CreateShaderResourceView(m_big[i], nullptr, &m_bigSrv[i]))
				&& SUCCEEDED(dev->CreateRenderTargetView(m_big[i], nullptr, &m_bigRtv[i]));
		CComPtr<ID3DBlob> b1, b2;
		ok = ok && SUCCEEDED(CompileShader(kDown, nullptr, "cs_5_0", &b1)) && SUCCEEDED(dev->CreateComputeShader(b1->GetBufferPointer(), b1->GetBufferSize(), nullptr, &m_csDown))
			&& SUCCEEDED(CompileShader(kUpR, nullptr, "cs_5_0", &b2)) && SUCCEEDED(dev->CreateComputeShader(b2->GetBufferPointer(), b2->GetBufferSize(), nullptr, &m_csUpR));
		if (!ok) { for (int i = 0; i < 2; i++) { m_big[i].Release(); m_bigSrv[i].Release(); m_bigRtv[i].Release(); } }
		return ok;
	}
	// 2.146.0: GPU time of the passes after the model, read two runs later without waiting
	CComPtr<ID3D11Query> m_qDis[3], m_qT0[3], m_qT1[3];
	bool m_qOk = false; int m_qW = 0, m_qN = 0;
	double m_postSum = 0.0; unsigned m_postN = 0;
	void QBegin(ID3D11DeviceContext* ctx)
	{
		if (!m_qOk) return;
		ctx->Begin(m_qDis[m_qW]);
		ctx->End(m_qT0[m_qW]);
	}
	void QEnd(ID3D11DeviceContext* ctx)
	{
		if (!m_qOk) return;
		ctx->End(m_qT1[m_qW]);
		ctx->End(m_qDis[m_qW]);
		m_qW = (m_qW + 1) % 3;
		if (m_qN < 3) m_qN++;
		if (m_qN < 3) return;
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
		UINT64 t0 = 0, t1 = 0;
		if (ctx->GetData(m_qDis[m_qW], &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency
			&& ctx->GetData(m_qT0[m_qW], &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
			&& ctx->GetData(m_qT1[m_qW], &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && t1 >= t0) {
			m_postSum += 1000.0 * (double)(t1 - t0) / (double)dj.Frequency; m_postN++;
		}
	}
	CComPtr<ID3D11SamplerState> m_smp;
	double m_lastMs = -1.0;
	int m_fails = 0;
	HMODULE m_cudart = nullptr, m_nvinfer = nullptr;
	float m_constT = -1.0f;
	nvinfer1::IRuntime* m_runtime = nullptr;
	nvinfer1::ICudaEngine* m_engine = nullptr;
	nvinfer1::IExecutionContext* m_ctx = nullptr;
	std::string m_inName, m_outName;
	cudaStream_t m_stream = nullptr;
	cudaEvent_t m_ev0 = nullptr, m_ev1 = nullptr;
	void* m_inRes = nullptr;
	void* m_outRes = nullptr;
	CComPtr<ID3D11Buffer> m_inBuf, m_outBuf, m_cb;
	CComPtr<ID3D11UnorderedAccessView> m_inUav;
	CComPtr<ID3D11ShaderResourceView> m_outSrv;
	CComPtr<ID3D11ComputeShader> m_csPack, m_csUnpack;

	// the CUDA runtime, loaded at run time (x64: one calling convention)
	void* (*createRuntime_)(void*, int32_t) = nullptr;
	int (*cudaD3D11GetDevice_)(int*, IDXGIAdapter*) = nullptr;
	int (*cudaSetDevice_)(int) = nullptr;
	int (*cudaStreamCreate_)(cudaStream_t*) = nullptr;
	int (*cudaStreamDestroy_)(cudaStream_t) = nullptr;
	int (*cudaGraphicsD3D11RegisterResource_)(void**, ID3D11Resource*, unsigned int) = nullptr;
	int (*cudaGraphicsUnregisterResource_)(void*) = nullptr;
	int (*cudaGraphicsMapResources_)(int, void**, cudaStream_t) = nullptr;
	int (*cudaGraphicsUnmapResources_)(int, void**, cudaStream_t) = nullptr;
	int (*cudaGraphicsResourceGetMappedPointer_)(void**, size_t*, void*) = nullptr;
	int (*cudaEventCreate_)(cudaEvent_t*) = nullptr;
	int (*cudaEventDestroy_)(cudaEvent_t) = nullptr;
	int (*cudaEventRecord_)(cudaEvent_t, cudaStream_t) = nullptr;
	int (*cudaEventQuery_)(cudaEvent_t) = nullptr;
	int (*cudaEventElapsedTime_)(float*, cudaEvent_t, cudaEvent_t) = nullptr;
	const char* (*cudaGetErrorString_)(int) = nullptr;
};
