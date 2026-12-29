// ClipGuard Media Player 1.20.0: the Gen 2 tone models of
// Unplugged DTM (github.com/spedagadi/unplugged-dtm, commit c84ecac, GPL-3.0-only; its README calls them "shipping
// candidate"). This is a port of its native/ml/pl_ml_decomposed.cpp and pl_ml_features.h for the three tone heads only
// (gamma, highlight, shadow; the micro contrast head is not used: ClipBee replaces micro contrast here).
//
// What Gen 2 is: each head asks two things, which direction and how far. A classifier gives the direction; regressors
// trained on one direction each give the size. Where the classifier is sure it is taken at its word, else the sizes are
// blended by its probabilities ("gated"). The numbers that come out mean the same as Gen 1's: gamma 0.5-1.5 around 1,
// highlight -0.3-0.5 around 0, shadow 0-0.4.
//
// What it reads: the same 88 values the renderer measures for Gen 1 (ml_features.h), without the two letterbox bar
// heights (slots 85 and 86): slots 0-84 as they are, slot 87 (compression) becomes 85. 86 values.
//
// The files are the same .plxgb format as Gen 1's, so CMLModel loads them as they are (the two loaders were compared
// line by line). The limits and gates below are the ones in the repo's heads_manifest.json; the manifests are not read
// at run time.
#pragma once

#include <cmath>
#include <string>
#include "ml_model.h"

class CMLGen2
{
public:
	// dirSlash: the folder the files are in, ending in a backslash (the renderer's own folder, as Gen 1's)
	bool Load(const std::wstring& dirSlash)
	{
		static const wchar_t* const names[12] = {
			L"gamma_cls3_class0.plxgb", L"gamma_cls3_class1.plxgb", L"gamma_cls3_class2.plxgb", L"gamma_mag_crush.plxgb", L"gamma_mag_boost.plxgb",
			L"highlight_cls3_class0.plxgb", L"highlight_cls3_class1.plxgb", L"highlight_cls3_class2.plxgb", L"highlight_mag_crush.plxgb", L"highlight_mag_boost.plxgb",
			L"shadow_clsBin.plxgb", L"shadow_mag.plxgb"
		};
		m_ok = true;
		for (int i = 0; i < 12; i++) {
			if (!m_m[i].Load((dirSlash + names[i]).c_str()) || m_m[i].FeatureCount() != 86) m_ok = false;
		}
		return m_ok;
	}
	bool Ready() const { return m_ok; }

	// raw88: the renderer's 88 values. Each returns false when a model could not be asked (the value is then not written).
	bool Gamma(const float* raw88, float& out) const
	{
		float d;
		if (!Ternary(0, raw88, 0.5f, 0.5f, 0.55f, d)) return false;
		out = Clamp(1.0f + d, 0.5f, 1.5f);
		return true;
	}
	bool Highlight(const float* raw88, float& out) const
	{
		float d;
		if (!Ternary(5, raw88, 0.3f, 0.5f, 0.55f, d)) return false;
		out = Clamp(d, -0.3f, 0.5f);
		return true;
	}
	bool Shadow(const float* raw88, float& out) const
	{
		if (!m_ok || !raw88) return false;
		float f[86];
		Reduce(raw88, f);
		float logit = 0.0f, mag = 0.0f;
		if (!m_m[10].Predict(f, 86, logit) || !m_m[11].Predict(f, 86, mag)) return false;
		const float p = 1.0f / (1.0f + expf(-logit));
		mag = Clamp(mag, 0.0f, 0.4f);
		const bool sure = p >= 0.6f || p <= 0.4f;
		const float v = sure ? (p >= 0.5f ? mag : 0.0f) : p * mag;
		out = Clamp(v, 0.0f, 0.4f);
		return true;
	}

	// the 86 values the Gen 2 models read, from the renderer's 88 (the bar heights left out)
	static void Reduce(const float* raw88, float* f86)
	{
		for (int i = 0; i < 85; i++) f86[i] = raw88[i];
		f86[85] = raw88[87];
	}

private:
	CMLModel m_m[12];
	bool m_ok = false;

	static float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

	// first: the head's first file (three classifier files: down, neutral, up; then the size down, the size up).
	// maxDown / maxUp: the sizes' limits. conf: the probability from which the classifier is taken at its word.
	bool Ternary(int first, const float* raw88, float maxDown, float maxUp, float conf, float& delta) const
	{
		if (!m_ok || !raw88) return false;
		float f[86];
		Reduce(raw88, f);
		float lg[3];
		for (int k = 0; k < 3; k++) {
			if (!m_m[first + k].Predict(f, 86, lg[k])) return false;
		}
		const float m = fmaxf(fmaxf(lg[0], lg[1]), lg[2]);
		const float e0 = expf(lg[0] - m), e1 = expf(lg[1] - m), e2 = expf(lg[2] - m);
		const float s = e0 + e1 + e2;
		const float p0 = e0 / s, p1 = e1 / s, p2 = e2 / s;
		const int arg = (p0 >= p1 && p0 >= p2) ? 0 : (p2 >= p1 ? 2 : 1);
		float down = 0.0f, up = 0.0f;
		if (!m_m[first + 3].Predict(f, 86, down) || !m_m[first + 4].Predict(f, 86, up)) return false;
		down = Clamp(down, 0.0f, maxDown);
		up = Clamp(up, 0.0f, maxUp);
		const float hard = arg == 0 ? -down : (arg == 2 ? up : 0.0f);
		const float soft = p2 * up - p0 * down;
		const float maxP = fmaxf(p0, fmaxf(p1, p2));
		delta = maxP >= conf ? hard : soft;
		return true;
	}
};
