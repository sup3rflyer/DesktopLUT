// DesktopLUT - tools/hw_lut_probe.cpp
// Standalone hardware tester CLI for experimental AMD ADLX and Intel IGCL hardware scanout 3D LUT sinks.
// Build:
//   cl /std:c++20 /EHsc /Isrc tools/hw_lut_probe.cpp src/hw_lut_sink.cpp src/hw_lut_adlx.cpp src/hw_lut_igcl.cpp /Fe:hw_lut_probe.exe
// Usage:
//   hw_lut_probe.exe --probe
//   hw_lut_probe.exe --test-swap amd|intel <displayIndex> [seconds=5] [--hdr]
//   hw_lut_probe.exe --reset amd|intel <displayIndex>
#include "hw_lut_sink.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>

namespace {
std::atomic<bool> g_cancelRequested{ false };
std::mutex g_revertMutex;
IHwLutSink* g_activeSink = nullptr;
uint32_t g_activeDisplayIdx = 0;
bool g_needRevert = false;

bool RevertActiveSinkLocked(std::string& outErr) {
    if (!g_needRevert || !g_activeSink) return true;
    g_needRevert = false;
    return g_activeSink->ResetToNeutral(g_activeDisplayIdx, outErr);
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        // Signal main thread to stop waiting and perform the revert cleanly under g_revertMutex (avoids
        // calling the vendor interface concurrently if Apply3DLut is still running).
        g_cancelRequested.store(true, std::memory_order_release);
        return TRUE;
    }
    if (ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_LOGOFF_EVENT ||
        ctrlType == CTRL_SHUTDOWN_EVENT) {
        g_cancelRequested.store(true, std::memory_order_release);
        // Perform the hardware revert synchronously inside the handler before returning TRUE:
        // on CTRL_CLOSE_EVENT / LOGOFF / SHUTDOWN Windows terminates the process as soon as the handler returns.
        std::lock_guard<std::mutex> lk(g_revertMutex);
        std::string err;
        RevertActiveSinkLocked(err);
        return TRUE;
    }
    return FALSE;
}

void PrintProbe(IHwLutSink& sink) {
    const HwLutProbeResult r = sink.Probe();
    std::cout << "=== " << r.vendor << " ===\n";
    std::cout << "  DLL loaded:   " << (r.dllLoaded ? "yes" : "no") << "\n";
    std::cout << "  Initialized:  " << (r.initialized ? "yes" : "no") << "\n";
    if (!r.version.empty()) std::cout << "  Version:      " << r.version << "\n";
    std::cout << "  3D LUT ready: " << (r.available ? "YES" : "no") << "\n";
    std::cout << "  Detail:       " << r.detail << "\n";
    for (const auto& d : r.displays) {
        std::cout << "    [" << d.displayIndex << "] \"" << d.name << "\""
                  << " uid=0x" << std::hex << d.vendorUniqueId << std::dec
                  << " points=" << d.hwLutPoints
                  << " 3DLUT=" << (d.supports3DLut ? "SUPPORTED" : "no") << "\n";
    }
}

std::unique_ptr<IHwLutSink> MakeSink(const std::string& vendor) {
    if (vendor == "amd" || vendor == "adlx") return CreateAdlxHwLutSink();
    if (vendor == "intel" || vendor == "igcl") return CreateIgclHwLutSink();
    return nullptr;
}
}  // namespace

int main(int argc, char** argv) {
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    if (argc <= 1 || std::strcmp(argv[1], "--probe") == 0) {
        auto adlx = CreateAdlxHwLutSink();
        auto igcl = CreateIgclHwLutSink();
        PrintProbe(*adlx);
        PrintProbe(*igcl);
        return 0;
    }

    if (std::strcmp(argv[1], "--reset") == 0 && argc >= 4) {
        auto sink = MakeSink(argv[2]);
        if (!sink) { std::cerr << "Unknown vendor (use amd or intel)\n"; return 2; }
        const uint32_t idx = (uint32_t)std::strtoul(argv[3], nullptr, 10);
        std::string err;
        if (!sink->ResetToNeutral(idx, err)) {
            std::cerr << "Reset failed: " << err << "\n";
            return 1;
        }
        std::cout << "Reset " << sink->VendorName() << " display [" << idx << "] to neutral OK.\n";
        return 0;
    }

    if (std::strcmp(argv[1], "--test-swap") == 0 && argc >= 4) {
        auto sink = MakeSink(argv[2]);
        if (!sink) { std::cerr << "Unknown vendor (use amd or intel)\n"; return 2; }
        const uint32_t idx = (uint32_t)std::strtoul(argv[3], nullptr, 10);
        int seconds = 5;
        bool isHdr = false;
        for (int i = 4; i < argc; i++) {
            if (std::strcmp(argv[i], "--hdr") == 0) isHdr = true;
            else {
                int s = std::atoi(argv[i]);
                if (s >= 1 && s <= 30) seconds = s;
            }
        }
        const HwLutProbeResult pr = sink->Probe();
        if (!pr.available) {
            std::cerr << sink->VendorName() << " not available: " << pr.detail << "\n";
            return 1;
        }
        const auto swapLut = GenerateSwapRG3DLutRgba(17);
        std::string err;
        // Hold g_revertMutex across Apply3DLut so CTRL_CLOSE/SHUTDOWN cannot race ResetToNeutral before
        // Apply3DLut completes or call the vendor COM interface from two threads at once.
        bool applied = false;
        {
            std::lock_guard<std::mutex> lk(g_revertMutex);
            g_activeSink = sink.get();
            g_activeDisplayIdx = idx;
            g_needRevert = true;
            applied = sink->Apply3DLut(idx, swapLut, 17, isHdr, err);
            if (!applied) {
                g_needRevert = false;
                g_activeSink = nullptr;
            }
        }
        if (!applied) {
            std::cerr << "Apply3DLut failed: " << err << "\n";
            return 1;
        }
        std::cout << "Applied reversible Swap-RG 17^3 hardware 3D LUT on " << sink->VendorName()
                  << " display [" << idx << "] (" << (isHdr ? "HDR" : "SDR") << ").\n"
                  << "WARNING: Replaces any active vendor user 3D LUT and clears it to neutral on revert.\n"
                  << "Reds and greens should appear swapped on scanout! Auto-reverting in " << seconds
                  << "s (press Ctrl+C to revert immediately)...\n";
        for (int tick = 0; tick < seconds * 10 && !g_cancelRequested.load(std::memory_order_acquire); tick++) {
            Sleep(100);
        }
        bool revertOk = true;
        {
            std::lock_guard<std::mutex> lk(g_revertMutex);
            revertOk = RevertActiveSinkLocked(err);
            g_activeSink = nullptr;
        }
        if (!revertOk) {
            std::cerr << "WARNING: ResetToNeutral failed: " << err << "\n";
            return 1;
        }
        std::cout << "Reverted display [" << idx << "] to neutral OK.\n";
        return 0;
    }

    std::cout << "Usage:\n"
              << "  hw_lut_probe --probe\n"
              << "  hw_lut_probe --test-swap amd|intel <displayIndex> [seconds=5] [--hdr]\n"
              << "  hw_lut_probe --reset amd|intel <displayIndex>\n";
    return 2;
}
