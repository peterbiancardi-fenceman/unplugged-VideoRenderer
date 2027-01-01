// ClipGuard 2.87.0 (Test only, private): Dolby Vision Profile 7 FEL.
//
// The engine (mpchc_engine, same process) taps the HEVC packets between LAV
// Splitter and LAV Video, decodes the enhancement layer (NAL 63) with LAV's own
// libavcodec and writes the decoded pictures here, keyed by the packet time.
// The renderer finds the picture of the frame it is copying and adds the
// residual in the convert shader. The engine's copy of this layout is
// dblefix/engine FelTap.h: keep the two the same.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

namespace fel {

constexpr uint32_t kMagic   = 0x314C4546;   // "FEL1"
constexpr uint32_t kVersion = 1;
constexpr uint32_t kSlots   = 32;
constexpr uint32_t kMaxW    = 1920, kMaxH = 1080;
constexpr size_t   kPlaneY  = size_t(kMaxW) * kMaxH * 2;              // 16-bit codes
constexpr size_t   kPlaneC  = size_t(kMaxW / 2) * (kMaxH / 2) * 2;
constexpr size_t   kSlotBytes   = kPlaneY + 2 * kPlaneC;
constexpr size_t   kHeaderBytes = 4096;
constexpr size_t   kMapBytes    = kHeaderBytes + kSlots * kSlotBytes;

#pragma pack(push, 8)
struct Slot {
	volatile LONG seq;      // odd while the engine writes the slot
	uint32_t w, h;          // EL luma size (chroma is w/2 x h/2), rows are w (or w/2) codes
	uint32_t pad;
	int64_t  rt;            // the packet's start time (100 ns), as LAV Video passes it on
};
struct Ring {
	uint32_t magic, version;
	volatile LONG written;      // engine: pictures written
	volatile LONG tick;         // engine: GetTickCount of the last picture
	volatile LONG wanted;       // renderer: 0 = FEL is switched off (the engine stops decoding)
	volatile LONG elUnits;      // engine: EL NAL units seen
	volatile LONG errors;       // engine: decode errors
	volatile LONG state;        // engine: 0 = no EL yet, 1 = decoding, -1 = no decoder (DLL or version)
	volatile LONG wrongFormat;  // engine: pictures that were not 10-bit 4:2:0
	uint32_t reserved[7];
	Slot slot[kSlots];
};
#pragma pack(pop)
static_assert(sizeof(Ring) <= kHeaderBytes, "FEL ring header too big");

inline std::wstring MapName() { return L"Local\\ClipGuard_FEL_" + std::to_wstring(GetCurrentProcessId()); }
inline BYTE* SlotData(void* base, uint32_t i) { return (BYTE*)base + kHeaderBytes + size_t(i) * kSlotBytes; }

} // namespace fel
