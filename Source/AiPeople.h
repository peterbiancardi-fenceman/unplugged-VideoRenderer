// AI per area: where people are, the whole person, not only the face. The same small picture the face finder gets
// (every second frame entering the look-ahead, made brighter) goes to yolo26n-seg, which ships with the automatic grade, on a thread of its own and on
// the processor (the graphics card is RIFE's). At draw time the outlines of the looks up to 6 frames before and after are averaged, never across a cut.
#pragma once
#include "person_seg.h"
#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class CAiPeople {
public:
	static constexpr int PW = 480, PH = 270, RING = 64, REACH = 6, THREADS = 4;
	~CAiPeople() { Stop(); }
	bool Started() const { return m_th.joinable(); }
	void Start(const std::wstring& model)
	{
		if (m_th.joinable()) return;
		m_path = model; m_run = true; m_state = 0;
		m_th = std::thread([this] { Work(); });
	}
	void Stop()
	{
		{ std::lock_guard<std::mutex> l(m_m); m_run = false; m_q.clear(); }
		m_cv.notify_all();
		if (m_th.joinable()) m_th.join();
		Clear();
		m_state = 0;
	}
	void Clear() { std::lock_guard<std::mutex> l(m_m); m_q.clear(); m_gen++; for (auto& r : m_r) r.key = LLONG_MIN; }
	int State() const { return m_state; }   // 0 starting, 1 ready, -1 failed
	std::wstring Why() { std::lock_guard<std::mutex> l(m_m); return m_why; }
	float Ms() const { return m_ms; }

	// px: PW x PH, each colour's square root in 10 bits; w, h: the part used
	void Submit(long long key, const uint8_t* px, size_t pitch, int w, int h)
	{
		Job j; j.key = key; j.w = w; j.h = h; j.px.resize((size_t)w * h);
		for (int y = 0; y < h; y++) memcpy(&j.px[(size_t)y * w], px + y * pitch, (size_t)w * 4);
		{
			std::lock_guard<std::mutex> l(m_m);
			if (m_state < 0 || !m_run) return;
			j.gen = m_gen;
			if (m_q.size() >= 12) m_q.pop_front();   // behind: the oldest is left out, the looks beside it fill in
			m_q.push_back(std::move(j));
		}
		m_cv.notify_one();
	}

	// The outline for frame s of the shot [a, b], averaged over the looks around it (nearer ones count more). False: no people there (or no look yet).
	bool At(long long s, long long a, long long b, std::vector<uint8_t>& out, int& w, int& h)
	{
		std::lock_guard<std::mutex> l(m_m);
		unsigned ws = 0; bool any = false;
		w = h = 0;
		for (long long g = std::max(a, s - REACH); g <= std::min(b, s + REACH); g++) {
			const Res& r = m_r[(size_t)(g & (RING - 1))];
			if (r.key != g) continue;
			if (!w) { w = r.w; h = r.h; m_sum.assign((size_t)w * h, 0); }
			if (r.w != w || r.h != h) continue;
			const unsigned k = (unsigned)(REACH + 1 - std::abs((int)(g - s)));
			ws += k;
			if (r.map.empty()) continue;   // looked at, nobody there
			any = true;
			const uint8_t* q = r.map.data(); unsigned short* o = m_sum.data();
			for (size_t i = 0, n = m_sum.size(); i < n; i++) o[i] = (unsigned short)(o[i] + k * q[i]);
		}
		if (!any || !ws) return false;
		out.resize(m_sum.size());
		for (size_t i = 0; i < out.size(); i++) out[i] = (uint8_t)((m_sum[i] + ws / 2) / ws);
		return true;
	}

	// The face finder's way to make the small picture brighter (AiFaces.h): its brightest 0.5% to 90%, then ^ 0.75
	static void Brighten(const std::vector<uint32_t>& px, std::vector<uint8_t>& pv)
	{
		unsigned h[256] = {}; const size_t n = px.size();
		for (uint32_t c : px) { const float r = (c & 1023) / 1023.0f, g = ((c >> 10) & 1023) / 1023.0f, b = ((c >> 20) & 1023) / 1023.0f; h[std::min((int)((0.2126f * r * r + 0.7152f * g * g + 0.0722f * b * b) * 255.0f + 0.5f), 255)]++; }
		size_t acc = 0; int p = 255; for (; p > 0; p--) { acc += h[p]; if (acc >= n / 200) break; }
		const float ex = 0.9f / std::max(p / 255.0f, 0.05f);
		uint8_t lut[1024]; for (int i = 0; i < 1024; i++) { const float x = i / 1023.0f; lut[i] = (uint8_t)(std::clamp(std::pow(x * x * ex, 0.75f), 0.0f, 1.0f) * 255.0f); }
		pv.resize(n * 4);
		for (size_t i = 0; i < n; i++) { const uint32_t c = px[i]; pv[i * 4] = lut[(c >> 20) & 1023]; pv[i * 4 + 1] = lut[(c >> 10) & 1023]; pv[i * 4 + 2] = lut[c & 1023]; pv[i * 4 + 3] = 255; }
	}

private:
	struct Job { long long key = 0; unsigned gen = 0; int w = 0, h = 0; std::vector<uint32_t> px; };
	struct Res { long long key = LLONG_MIN; int w = 0, h = 0; std::vector<uint8_t> map; };
	void Work()
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		CPersonSeg seg;
		if (FAILED(seg.InitCpu(m_path, THREADS)) || !seg.IsReady()) {
			std::lock_guard<std::mutex> l(m_m); m_why = seg.GetLastError(); m_state = -1; m_q.clear(); return;
		}
		m_state = 1;
		std::vector<uint8_t> pv;
		for (;;) {
			Job j;
			{
				std::unique_lock<std::mutex> l(m_m);
				m_cv.wait(l, [this] { return !m_run || !m_q.empty(); });
				if (!m_run) return;
				j = std::move(m_q.front()); m_q.pop_front();
			}
			LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
			Brighten(j.px, pv);
			Res r; r.key = j.key; r.w = j.w; r.h = j.h;
			if (!seg.DetectSoft(pv.data(), j.w, j.h, j.w * 4, r.map)) continue;
			if (std::none_of(r.map.begin(), r.map.end(), [](uint8_t v) { return v > 2; })) r.map.clear();
			QueryPerformanceCounter(&t1);
			const float ms = (float)((t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
			std::lock_guard<std::mutex> l(m_m);
			m_ms = m_ms <= 0 ? ms : m_ms * 0.95f + ms * 0.05f;
			if (j.gen == m_gen) m_r[(size_t)(j.key & (RING - 1))] = std::move(r);
		}
	}
	std::wstring m_path, m_why;
	std::thread m_th;
	std::mutex m_m;
	std::condition_variable m_cv;
	std::deque<Job> m_q;
	Res m_r[RING];
	std::vector<unsigned short> m_sum;
	unsigned m_gen = 0;
	bool m_run = false;
	std::atomic<int> m_state{ 0 };
	std::atomic<float> m_ms{ 0.0f };
};