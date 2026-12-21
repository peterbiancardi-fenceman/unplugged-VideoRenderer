/*
 * a .cube file's numbers, read in one go. The line by line way (fgets, std::string, sscanf_s) held the
 * drawing for about 0.3 s for a 65^3 LUT, half a second into every film: its frames came too late and were skipped.
 * Same rules, same numbers: a line std::from_chars can't read goes to sscanf_s as before.
 */

#pragma once

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace cubetext {

// False: the file can't be opened or read. size: LUT_3D_SIZE (0 = none), lut: red, green, blue of every line.
inline bool Read(const wchar_t* path, int& size, std::vector<float>& lut)
{
	size = 0;
	lut.clear();
	FILE* f = nullptr;
	if (_wfopen_s(&f, path, L"rb") != 0 || !f) return false;
	fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	std::vector<char> t(n > 0 ? (size_t)n : 0);
	const bool ok = !t.empty() && fread(t.data(), 1, t.size(), f) == t.size();
	fclose(f);
	if (!ok) return n == 0;
	lut.reserve(3 * 65 * 65 * 65);
	const char* p = t.data();
	const char* const end = p + t.size();
	auto blank = [](char c) { return c == ' ' || c == '\t'; };
	while (p < end) {
		const char* e = (const char*)memchr(p, '\n', (size_t)(end - p));
		if (!e) e = end;
		const char* b = p;
		const char* z = e;
		p = e < end ? e + 1 : end;
		while (z > b && (z[-1] == '\r' || blank(z[-1]))) z--;
		while (b < z && blank(*b)) b++;
		if (b == z || *b == '#') continue;
		auto is = [&](const char* w) { const size_t k = strlen(w); return (size_t)(z - b) >= k && memcmp(b, w, k) == 0; };
		if (is("LUT_3D_SIZE")) { size = atoi(std::string(b, z).c_str() + 11); continue; }
		if (is("LUT_1D_SIZE") || is("DOMAIN_") || is("TITLE")) continue;
		float v[3];
		const char* q = b;
		int got = 0;
		for (; got < 3; got++) {
			while (q < z && blank(*q)) q++;
			const auto r = std::from_chars(q, z, v[got]);
			if (r.ec != std::errc() || (r.ptr < z && !blank(*r.ptr))) break;
			q = r.ptr;
		}
		if (got < 3 && sscanf_s(std::string(b, z).c_str(), "%f %f %f", &v[0], &v[1], &v[2]) != 3) continue;
		lut.insert(lut.end(), v, v + 3);
	}
	return true;
}

// The last LUT stays in memory: read before the drawing is held (VideoRenderer, cmd_loadCubeLut), used by LoadCubeLut, and
// again at the next film. Another file, size or time: read again.
inline bool ReadKept(const wchar_t* path, int& size, std::vector<float>& lut)
{
	static std::mutex mx;
	static std::wstring kPath;
	static WIN32_FILE_ATTRIBUTE_DATA kAt = {};
	static int kSize = 0;
	static std::vector<float> kLut;
	std::lock_guard<std::mutex> lock(mx);
	WIN32_FILE_ATTRIBUTE_DATA at = {};
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &at)) return Read(path, size, lut);
	if (kPath != path || at.nFileSizeLow != kAt.nFileSizeLow || CompareFileTime(&at.ftLastWriteTime, &kAt.ftLastWriteTime) != 0) {
		kPath.clear();
		if (!Read(path, kSize, kLut)) { size = 0; lut.clear(); return false; }
		kPath = path;
		kAt = at;
	}
	size = kSize;
	lut = kLut;
	return true;
}

} // namespace cubetext
