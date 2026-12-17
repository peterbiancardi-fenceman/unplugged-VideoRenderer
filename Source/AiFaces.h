// ClipGuard 2.244.21: AI per area (the Lift of DBLE+ / EBL+): which faces are where. Each second frame entering the look-ahead is
// looked at on a thread of its own, on the CPU (the graphics card is RIFE's), by YuNet (built into this file, MIT licence). At draw
// time the whole look-ahead is used: a face counts when it is found 3 times or more in its shot (or in half of a short shot's
// looks), a gap of up to 40 frames between two finds of the same face is filled in, and it fades in and out over about a second.
// Never across a cut.
#pragma once
#include "face_detect.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <deque>
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>

class CAiFaces {
public:
	struct Out { float cx, cy, rx, ry, w; };   // the picture's 0-1: centre, half sizes, strength
	static constexpr int PW = 480, PH = 270, RING = 256;
	~CAiFaces() { Stop(); }

	void Start(const void* model, size_t n)
	{
		if (m_th.joinable()) return;
		m_model.assign((const uint8_t*)model, (const uint8_t*)model + n);
		m_run = true;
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
	void Clear() { std::lock_guard<std::mutex> l(m_m); m_q.clear(); m_gen++; for (auto& r : m_r) { r.key = LLONG_MIN; r.n = 0; } m_cut = LLONG_MIN; }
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
			if (m_q.size() >= 12) m_q.pop_front();   // behind: the oldest is left out, the frames beside it fill in
			m_q.push_back(std::move(j));
		}
		m_cv.notify_one();
	}
	void Cut(long long key) { m_cut = key; }   // the shown shot's first frame

	// The faces for frame s; [a, b]: the frames of its shot that are known. Returns how many.
	int At(long long s, long long a, long long b, bool aCut, bool bCut, Out* out, int most)
	{
		if (m_cut != LLONG_MIN && m_cut <= s && m_cut >= a) { a = m_cut; aCut = true; }
		struct Hit { long long g; CFaceDetect::FaceBox f; };
		struct Track { std::vector<Hit> h; };
		std::vector<Track> tr;
		int looks = 0; long long last = a;
		{
			std::lock_guard<std::mutex> l(m_m);
			for (long long g = a; g <= b; g++) {
				const Res& r = m_r[(size_t)(g & (RING - 1))];
				if (r.key != g) continue;
				looks++; last = g;
				std::vector<char> used(tr.size(), 0);
				for (int i = 0; i < r.n; i++) {
					const CFaceDetect::FaceBox& f = r.f[i];
					int best = -1; float bd = 1e9f;
					for (size_t t = 0; t < used.size(); t++) {
						const Hit& p = tr[t].h.back();
						if (used[t] || g - p.g > 40) continue;
						const float sw = 0.5f * (f.w + p.f.w), sh = 0.5f * (f.h + p.f.h), reach = 0.8f + 0.05f * (float)std::min(g - p.g, 12LL);
						const float dx = (f.x + f.w / 2 - p.f.x - p.f.w / 2) / std::max(sw, 1e-4f), dy = (f.y + f.h / 2 - p.f.y - p.f.h / 2) / std::max(sh, 1e-4f), d = std::sqrt(dx * dx + dy * dy);
						if (d < reach && d < bd && f.w < 2 * p.f.w && p.f.w < 2 * f.w) { bd = d; best = (int)t; }
					}
					if (best < 0) tr.push_back({ { { g, f } } });
					else { tr[best].h.push_back({ g, f }); used[best] = 1; }
				}
			}
		}
		int n = 0;
		for (const Track& t : tr) {
			if ((int)t.h.size() < 3 && (int)t.h.size() * 2 < looks) continue;   // seen once or twice in all of it: not a face
			// where it is known from, to: to the shot's ends when it is found within 4 frames of them
			long long p0 = t.h.front().g, p1 = t.h.back().g;
			if (aCut && p0 - a <= 4) p0 = a;
			if (last - p1 <= 4) p1 = bCut ? b : std::max(last, p1);
			float w = 0, ws = 0, sw = 0, sg = 0, sgg = 0, v[4] = {}, vg[4] = {};
			for (long long g = std::max(a, s - 24); g <= std::min(b, s + 24); g++) {
				const float q = 25.0f - std::fabs((float)(g - s));
				ws += q;
				if (g >= p0 && g <= p1) w += q;
				const float k = 7.0f - std::fabs((float)(g - s));
				if (k <= 0) continue;
				float bx[4]; Box(t.h, g, bx);
				const float x = (float)(g - s);
				sw += k; sg += k * x; sgg += k * x * x;
				for (int i = 0; i < 4; i++) { v[i] += k * bx[i]; vg[i] += k * x * bx[i]; }
			}
			w = ws > 0 ? w / ws : 0;
			w = std::clamp((w - 0.05f) / 0.6f, 0.0f, 1.0f); w = w * w * (3 - 2 * w);
			if (w < 0.004f || sw <= 0) continue;
			const float den = sw * sgg - sg * sg;   // a straight line through the box's places around s, read at s
			float e[4];
			for (int i = 0; i < 4; i++) e[i] = den > 1e-3f ? (sgg * v[i] - sg * vg[i]) / den : v[i] / sw;
			Out o = { e[0], e[1], std::max(e[2], 0.002f) * 0.62f, std::max(e[3], 0.002f) * 0.62f, w };
			if (n < most) out[n++] = o;
			else { int lo = 0; for (int i = 1; i < most; i++) if (out[i].w < out[lo].w) lo = i; if (out[lo].w < w) out[lo] = o; }
		}
		return n;
	}

private:
	struct Job { long long key = 0; unsigned gen = 0; int w = 0, h = 0; std::vector<uint32_t> px; };
	struct Res { long long key = LLONG_MIN; int n = 0; CFaceDetect::FaceBox f[4]; };
	template <class H> static void Box(const H& h, long long g, float* o)
	{
		size_t i = 0;
		while (i < h.size() && h[i].g < g) i++;
		const auto& p = h[i == 0 ? 0 : i - 1]; const auto& q = h[i < h.size() ? i : h.size() - 1];
		const float u = q.g > p.g ? std::clamp((float)(g - p.g) / (float)(q.g - p.g), 0.0f, 1.0f) : 0.0f;
		auto mix = [&](float a, float b) { return a + (b - a) * u; };
		o[0] = mix(p.f.x + p.f.w / 2, q.f.x + q.f.w / 2); o[1] = mix(p.f.y + p.f.h / 2, q.f.y + q.f.h / 2); o[2] = mix(p.f.w, q.f.w); o[3] = mix(p.f.h, q.f.h);
	}
	void Work()
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		CFaceDetect fd;
		if (FAILED(fd.InitCpu(m_model.data(), m_model.size()))) {
			std::lock_guard<std::mutex> l(m_m); m_why = fd.GetLastError(); m_state = -1; m_q.clear(); return;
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
			// brightened: its brightest 0.5% to 90%, then ^ 0.75
			unsigned h[256] = {}; const size_t n = j.px.size();
			for (uint32_t c : j.px) { const float r = (c & 1023) / 1023.0f, g = ((c >> 10) & 1023) / 1023.0f, b = ((c >> 20) & 1023) / 1023.0f; h[std::min((int)((0.2126f * r * r + 0.7152f * g * g + 0.0722f * b * b) * 255.0f + 0.5f), 255)]++; }
			size_t acc = 0; int p = 255; for (; p > 0; p--) { acc += h[p]; if (acc >= n / 200) break; }
			const float ex = 0.9f / std::max(p / 255.0f, 0.05f);
			uint8_t lut[1024]; for (int i = 0; i < 1024; i++) { const float x = i / 1023.0f; lut[i] = (uint8_t)(std::clamp(std::pow(x * x * ex, 0.75f), 0.0f, 1.0f) * 255.0f); }
			pv.resize(n * 4);
			for (size_t i = 0; i < n; i++) { const uint32_t c = j.px[i]; pv[i * 4] = lut[(c >> 20) & 1023]; pv[i * 4 + 1] = lut[(c >> 10) & 1023]; pv[i * 4 + 2] = lut[c & 1023]; pv[i * 4 + 3] = 255; }
			Res r; r.key = j.key;
			r.n = fd.DetectSync(pv.data(), j.w, j.h, j.w * 4, r.f, 4);
			QueryPerformanceCounter(&t1);
			const float ms = (float)((t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
			std::lock_guard<std::mutex> l(m_m);
			m_ms = m_ms <= 0 ? ms : m_ms * 0.95f + ms * 0.05f;
			if (j.gen == m_gen) m_r[(size_t)(j.key & (RING - 1))] = r;
		}
	}
	std::vector<uint8_t> m_model;
	std::thread m_th;
	std::mutex m_m;
	std::condition_variable m_cv;
	std::deque<Job> m_q;
	Res m_r[RING];
	unsigned m_gen = 0;
	bool m_run = false;
	long long m_cut = LLONG_MIN;
	std::atomic<int> m_state{ 0 };
	std::atomic<float> m_ms{ 0.0f };
	std::wstring m_why;
};