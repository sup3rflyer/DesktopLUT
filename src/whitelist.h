// DesktopLUT - whitelist.h
// Process whitelist checking (gamma, VRR, MHC profile monitoring)

#pragma once

#include <string>
#include <vector>

// Gamma whitelist polling thread control
void StartGammaWhitelistThread();
void StopGammaWhitelistThread();

// The thread's two system reads besides the process snapshot (exposed for the tests; whitelist_logic.h says when
// each is used).
// The pids of every running process, sorted ascending. False = could not be read.
bool ReadSortedProcessIds(std::vector<unsigned long>& pids);
// A handle (SYNCHRONIZE) that signals when process `pid` ends, only if that process is still the program the process
// list named `exeName` (the image file's name, case-insensitive). Null otherwise. The caller closes it.
void* OpenWatchedProcess(unsigned long pid, const std::wstring& exeName);

// Per-monitor VRR passthrough target query for DWM hook selective iFlip/VRR (CP3).
// True when a VRR-whitelisted process is running and owns a visible window (not minimized, at least 160 x 120) on the
// monitor at (left, top). A matched process with no such window yet targets NO monitor — never "all monitors": a
// splashless launcher or a game still starting must not strip the calibration off every display. The whitelist
// thread re-samples the matched processes' windows every 500 ms while a match is held, and under Selective iFlip it
// keeps reading the process list as well (a held launcher does not stop it: whitelist.cpp), so a game the launcher
// starts later, and a window moved to another monitor, are followed. Thread-safe (any thread, one short lock).
bool IsMonitorVrrPassthrough(int left, int top);
// Test/override helper: set explicit VRR passthrough monitor targets (empty + allMonitors=false clears).
void SetMonitorVrrPassthroughState(bool active, bool allMonitors, const std::vector<std::pair<int, int>>& origins);
