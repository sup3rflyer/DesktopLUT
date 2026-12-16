// DesktopLUT - src/hw_lut_sink.h
// Experimental vendor hardware scanout 3D LUT sinks (AMD ADLX + Intel IGCL).
// Strictly opt-in (HwLutSinkEnabled=0 by default), zero static vendor DLL imports (runtime LoadLibraryExW
// from System32 only), zero overhead when absent/disabled, and full synthetic C-ABI mock testability.
#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct HwLutDisplayTarget {
    uint32_t displayIndex = 0;      // Sink-local index (0..N-1)
    uint64_t vendorUniqueId = 0;    // ADLX UniqueId / IGCL BlockId or handle key
    uint32_t hwLutPoints = 17;      // Hardware 3D LUT grid size per axis (typically 17 or 33)
    bool supports3DLut = false;
    std::string name;               // UTF-8 display name / identifier
};

struct HwLutProbeResult {
    bool dllLoaded = false;
    bool initialized = false;
    bool available = false;         // true iff >= 1 display supports hardware 3D LUT
    std::string vendor;             // "AMD ADLX" | "Intel IGCL"
    std::string version;            // runtime DLL version string if available
    std::string detail;             // human-readable diagnostic status
    std::vector<HwLutDisplayTarget> displays;
};

class IHwLutSink {
public:
    virtual ~IHwLutSink() = default;
    virtual const char* VendorName() const = 0;
    virtual HwLutProbeResult Probe() = 0;
    // Resample `rgbaLut` (srcSize^3 * 4 float32 RGBA, R-fastest .cube order) and upload to hardware scanout 3D LUT.
    virtual bool Apply3DLut(uint32_t displayIndex, const std::vector<float>& rgbaLut, int srcSize,
                            bool isHdr, std::string& outError) = 0;
    // Restore hardware 3D LUT on `displayIndex` to factory neutral / disabled state.
    virtual bool ResetToNeutral(uint32_t displayIndex, std::string& outError) = 0;
    // Restore hardware 3D LUT on all displays owned by this vendor sink.
    virtual bool ResetAll(std::string& outError) = 0;
};

// Pure tetrahedral 3D LUT resampler: resamples any N^3 RGBA float32 cube (R-fastest: ((b*N+g)*N+r)*4)
// to `dstSize^3` RGB float32 in [0, 1].
//   - When `blueFastest == false`: R-fastest ((b*dst+g)*dst+r)*3 (.cube / ADLX default).
//   - When `blueFastest == true`:  B-fastest ((r*dst+g)*dst+b)*3 (Intel IGCL ctl_pixtx_3dlut_config_t).
// Rejects non-finite inputs cleanly without UB.
bool Resample3DLutTetrahedral(const std::vector<float>& srcRgba, int srcSize,
                              int dstSize, bool blueFastest,
                              std::vector<float>& outRgb);

// Helper cube generators for standalone hardware verification (tools/hw_lut_probe.cpp) and tests.
std::vector<float> GenerateNeutral3DLutRgba(int size);
std::vector<float> GenerateSwapRG3DLutRgba(int size);

// Factory functions for production runtime sinks (dynamically LoadLibraryExW from System32).
std::unique_ptr<IHwLutSink> CreateAdlxHwLutSink();
std::unique_ptr<IHwLutSink> CreateIgclHwLutSink();

// Process-wide safety cleanup hook (called from /uninstall, calibration.enter, and calibration.exit).
// Zero-overhead no-op unless `forceProbe` is requested OR this process actually applied a hardware LUT.
// Returns true iff every probed/active vendor sink reset succeeded; clears the applied latch only on full success.
void MarkHwLutSinkApplied();
bool HasAnyHwLutSinkApplied();
bool ResetAllActiveHwLutSinks(bool forceProbe = false);
