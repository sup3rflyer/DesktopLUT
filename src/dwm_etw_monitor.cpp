// DesktopLUT - dwm_etw_monitor.cpp
// Opt-in real-time ETW consumer for Microsoft-Windows-DxgKrnl Present keyword (0x08000000) events.
//
// Keyword and payload offsets verified directly against Windows 11 26200.9168 registered TDH manifests:
//   - Microsoft-Windows-DxgKrnl {802EC45A-1E99-4B83-9920-87C98277BA9D}, keyword Present = 0x08000000 (17 events total)
//   - Event 116 v0 (MMIOFlip):                  +0 pDxgAdapter (8B), +8 VidPnSourceId (4B)
//   - Event 171 v2 (PresentHistory):            +0 hAdapter (8B), +8 Token (8B), +16 Model (4B, D3DKMT_PRESENT_MODEL)
//   - Event 215 v2 (PresentHistoryDetailed):    +0 hAdapter (8B), +8 Token (8B), +16 Model (4B, D3DKMT_PRESENT_MODEL)
//   - Event 252 v0 (FlipMultiPlaneOverlay):     +0 VidPnSourceId (4B), +4 LayerIndex (4B), +8 Enabled (4B)
//   - Event 259 v3 (MMIOFlipMultiPlaneOverlay): +0 pDxgAdapter (8B), +8 VidPnSourceId (4B), +12 LayerIndex (4B),
//                                               +108 Enabled (4B)
//   - Event 266 v3 (IndependentFlip):           +0 hContext (8B), +8 SubmitSequence (4B), +12 VidPnSourceId (4B),
//                                               +28 PlaneIndex (4B), +56 FlipTrueImmediate (4B)

#include "dwm_etw_monitor.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wmistr.h>
#include <evntrace.h>
#include <evntcons.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

constexpr wchar_t kEtwSessionName[] = L"DesktopLUT_PresentMon_ETW";

// Microsoft-Windows-DxgKrnl: {802EC45A-1E99-4B83-9920-87C98277BA9D}
constexpr GUID kGuidDxgkrnl = {
    0x802EC45A, 0x1E99, 0x4B83, { 0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D }
};

// DxgKrnl "Present" keyword ONLY (17 flip/present events total; zero allocation/paging/rundown noise).
constexpr ULONGLONG kDxgkrnlKeywordPresent = 0x08000000ull;

// TDH-verified DxgKrnl Present event IDs:
constexpr uint16_t kDxgEventMmioFlip = 116;                  // v0: +0 pDxgAdapter(8), +8 VidPnSourceId(4)
constexpr uint16_t kDxgEventPresentHistory = 171;            // v2: +0 hAdapter(8), +8 Token(8), +16 Model(4)
constexpr uint16_t kDxgEventPresentHistoryDetailed = 215;    // v2: +0 hAdapter(8), +8 Token(8), +16 Model(4)
constexpr uint16_t kDxgEventFlipMpo = 252;                   // v0: +0 VidPnSourceId(4), +4 LayerIndex(4), +8 Enabled(4)
constexpr uint16_t kDxgEventMmioFlipMpo = 259;               // v3: +0 pDxgAdapter(8), +8 VidPnSourceId(4), +12 LayerIndex(4), +108 Enabled(4)
constexpr uint16_t kDxgEventIndependentFlip = 266;           // v3: +0 hContext(8), +8 SubmitSeq(4), +12 VidPnSourceId(4)

bool GuidsEqual(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

uint32_t ReadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t ReadU64LE(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

EtwSourceFlipStats* FindOrCreateSourceSlot(DwmEtwSnapshot& s, uint64_t adapterKey, uint32_t vidPnSourceId) {
    // Match exact (adapterKey, vidPnSourceId); when adapterKey==0 (events like 252/266 that omit pDxgAdapter),
    // merge into an existing slot with matching vidPnSourceId if unambiguous, else create a (0, vidPnSourceId) slot.
    EtwSourceFlipStats* fallbackMatch = nullptr;
    int fallbackCount = 0;
    for (auto& e : s.sources) {
        if (e.vidPnSourceId != vidPnSourceId) continue;
        if (e.adapterKey == adapterKey) return &e;
        if (adapterKey == 0 || e.adapterKey == 0) {
            fallbackMatch = &e;
            fallbackCount++;
        }
    }
    if (fallbackCount == 1 && fallbackMatch) {
        if (fallbackMatch->adapterKey == 0 && adapterKey != 0)
            fallbackMatch->adapterKey = adapterKey;
        return fallbackMatch;
    }
    if (s.sources.size() >= 32) return nullptr;
    EtwSourceFlipStats e;
    e.adapterKey = adapterKey;
    e.vidPnSourceId = vidPnSourceId;
    s.sources.push_back(e);
    return &s.sources.back();
}

// Separate lifecycle control mutex from fast data mutex so SnapshotDwmEtwStats() on the IPC pipe thread
// never stalls behind StartTraceW / ControlTraceW / ProcessTrace teardown.
std::mutex g_etwControlMutex;
std::mutex g_etwDataMutex;
DwmEtwSnapshot g_etwState;
TRACEHANDLE g_sessionHandle = 0;
TRACEHANDLE g_traceHandle = INVALID_PROCESSTRACE_HANDLE;
std::thread g_etwThread;
std::atomic<bool> g_etwStopRequested{ false };

void StopSessionByName() {
    const size_t propSize = sizeof(EVENT_TRACE_PROPERTIES) + sizeof(kEtwSessionName) + 64;
    std::vector<uint8_t> buf(propSize, 0);
    auto* props = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(buf.data());
    props->Wnode.BufferSize = static_cast<ULONG>(propSize);
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    ControlTraceW(0, kEtwSessionName, props, EVENT_TRACE_CONTROL_STOP);
}

VOID WINAPI EtwRecordCallback(PEVENT_RECORD rec) {
    if (!rec || g_etwStopRequested.load(std::memory_order_relaxed)) return;
    if (!GuidsEqual(rec->EventHeader.ProviderId, kGuidDxgkrnl)) return;

    const uint32_t now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_etwDataMutex);
    EtwProcessEventPayload(DwmEtwProviderKind::Dxgkrnl, rec->EventHeader.EventDescriptor.Id,
                           static_cast<const uint8_t*>(rec->UserData), rec->UserDataLength,
                           now, g_etwState);
}

ULONG WINAPI EtwBufferCallback(PEVENT_TRACE_LOGFILEW) {
    return g_etwStopRequested.load(std::memory_order_relaxed) ? FALSE : TRUE;
}

}  // namespace

void EtwProcessEventPayload(DwmEtwProviderKind provider, uint16_t eventId,
                            const uint8_t* userData, uint16_t userDataLen,
                            uint32_t nowTickMs, DwmEtwSnapshot& state) {
    if (provider != DwmEtwProviderKind::Dxgkrnl) return;
    state.totalEvents++;

    switch (eventId) {
    case kDxgEventIndependentFlip: {
        // Event 266 v3: +0 hContext(8), +8 SubmitSequence(4), +12 VidPnSourceId(4)
        if (!userData || userDataLen < 16) break;
        const uint32_t srcId = ReadU32LE(userData + 12);
        if (srcId > 63u) break;
        if (auto* s = FindOrCreateSourceSlot(state, 0u, srcId)) {
            s->directFlips++;
            s->lastDirectTickMs = nowTickMs;
        }
        break;
    }
    case kDxgEventMmioFlipMpo: {
        // Event 259 v3: +0 pDxgAdapter(8), +8 VidPnSourceId(4), +12 LayerIndex(4), ..., +108 Enabled(4)
        if (!userData || userDataLen < 16) break;
        const uint64_t adapter = ReadU64LE(userData + 0);
        const uint32_t srcId = ReadU32LE(userData + 8);
        const uint32_t layerIdx = ReadU32LE(userData + 12);
        const bool enabled = (userDataLen >= 112) ? (ReadU32LE(userData + 108) != 0) : true;
        if (srcId > 63u) break;
        if (auto* s = FindOrCreateSourceSlot(state, adapter, srcId)) {
            if (layerIdx > 0u && enabled) {
                s->mpoFlips++;
                s->lastMpoTickMs = nowTickMs;
            } else if (enabled) {
                s->composedFlips++;
                s->lastComposedTickMs = nowTickMs;
            }
        }
        break;
    }
    case kDxgEventFlipMpo: {
        // Event 252 v0: +0 VidPnSourceId(4), +4 LayerIndex(4), +8 Enabled(4)
        if (!userData || userDataLen < 12) break;
        const uint32_t srcId = ReadU32LE(userData + 0);
        const uint32_t layerIdx = ReadU32LE(userData + 4);
        const bool enabled = (ReadU32LE(userData + 8) != 0);
        if (srcId > 63u) break;
        if (auto* s = FindOrCreateSourceSlot(state, 0u, srcId)) {
            if (layerIdx > 0u && enabled) {
                s->mpoFlips++;
                s->lastMpoTickMs = nowTickMs;
            } else if (enabled) {
                s->composedFlips++;
                s->lastComposedTickMs = nowTickMs;
            }
        }
        break;
    }
    case kDxgEventMmioFlip: {
        // Event 116 v0: +0 pDxgAdapter(8), +8 VidPnSourceId(4)
        if (!userData || userDataLen < 12) break;
        const uint64_t adapter = ReadU64LE(userData + 0);
        const uint32_t srcId = ReadU32LE(userData + 8);
        if (srcId > 63u) break;
        if (auto* s = FindOrCreateSourceSlot(state, adapter, srcId)) {
            s->mmioFlips++;
        }
        break;
    }
    case kDxgEventPresentHistory:
    case kDxgEventPresentHistoryDetailed: {
        // Event 171/215 v2: +0 hAdapter(8), +8 Token(8), +16 Model(4, D3DKMT_PRESENT_MODEL)
        if (!userData || userDataLen < 20) break;
        state.presentHistoryEvents++;
        break;
    }
    default:
        break;
    }
}

DwmBypassVerdict ClassifyDwmBypass(const EtwSourceFlipStats* etwStats,
                                   const DwmHookMonitorTelemetry* telemetry,
                                   uint32_t hookPresentsDelta,
                                   bool monitorHasActiveWork,
                                   bool hookActive,
                                   uint32_t nowTickMs,
                                   uint32_t windowMs) {
    DwmBypassVerdict v;
    if (windowMs == 0) windowMs = 1500u;

    auto recent = [&](uint32_t tickMs) -> bool {
        return tickMs != 0 && static_cast<uint32_t>(nowTickMs - tickMs) <= windowMs;
    };

    const bool hookRecent = telemetry && (hookPresentsDelta > 0 || recent(telemetry->lastTickMs));
    const bool intentionallyProtected = telemetry && ((telemetry->bypassFlags & DWM_HOOK_BYPASS_PROTECTED) != 0);
    const bool intentionallyVrr = telemetry && ((telemetry->bypassFlags & DWM_HOOK_BYPASS_VRR_SUSPEND) != 0);

    if (intentionallyProtected) {
        v.active = hookRecent;
        v.mode = DwmPresentMode::HardwareProtected;
        v.detail = "Hardware-protected DRM surface (intentionally bypassed)";
        return v;
    }

    const bool etwDirectRecent = etwStats && etwStats->directFlips > 0 && recent(etwStats->lastDirectTickMs);
    const bool etwMpoRecent = etwStats && etwStats->mpoFlips > 0 && recent(etwStats->lastMpoTickMs);
    const bool etwComposedRecent = etwStats && etwStats->composedFlips > 0 && recent(etwStats->lastComposedTickMs);

    v.active = hookRecent || etwDirectRecent || etwMpoRecent || etwComposedRecent;

    if (hookPresentsDelta > 0) {
        v.mode = DwmPresentMode::Composed;
        v.detail = "DWM hook actively composing";
        return v;
    }

    if (etwMpoRecent) {
        v.mode = DwmPresentMode::MpoDirect;
    } else if (etwDirectRecent) {
        v.mode = DwmPresentMode::IndependentFlip;
    } else if (etwComposedRecent || hookRecent) {
        v.mode = DwmPresentMode::Composed;
    }

    if (hookActive && monitorHasActiveWork && !intentionallyVrr && (etwDirectRecent || etwMpoRecent) && !hookRecent) {
        v.bypassSuspected = true;
        v.detail = etwMpoRecent
            ? "MPO secondary overlay plane active on VidPn source while DWM hook Present count is stalled"
            : "Independent Flip observed on VidPn source while DWM hook Present count is stalled";
    } else if (intentionallyVrr && (etwDirectRecent || etwMpoRecent)) {
        v.detail = "VRR passthrough active (direct scanout permitted)";
    } else if (v.mode == DwmPresentMode::Composed) {
        v.detail = "Composed flip";
    } else {
        v.detail = "Idle";
    }
    return v;
}

bool StartDwmEtwMonitor() {
    std::lock_guard<std::mutex> ctlLk(g_etwControlMutex);
    {
        std::lock_guard<std::mutex> dataLk(g_etwDataMutex);
        if (g_etwState.running) return true;
    }
    // Always join any previous exited consumer thread and close any leftover trace handle before starting anew.
    if (g_etwThread.joinable()) {
        g_etwThread.join();
    }
    if (g_traceHandle != INVALID_PROCESSTRACE_HANDLE) {
        CloseTrace(g_traceHandle);
        g_traceHandle = INVALID_PROCESSTRACE_HANDLE;
    }
    g_sessionHandle = 0;

    g_etwStopRequested.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> dataLk(g_etwDataMutex);
        g_etwState = DwmEtwSnapshot{};
    }

    StopSessionByName();

    const size_t propSize = sizeof(EVENT_TRACE_PROPERTIES) + sizeof(kEtwSessionName) + 64;
    std::vector<uint8_t> propBuf(propSize, 0);
    auto* props = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(propBuf.data());
    props->Wnode.BufferSize = static_cast<ULONG>(propSize);
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->Wnode.ClientContext = 1;  // QPC clock
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->BufferSize = 64;          // 64 KB buffers
    props->MinimumBuffers = 2;
    props->MaximumBuffers = 8;
    props->FlushTimer = 1;           // 1 s flush
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

    TRACEHANDLE hSession = 0;
    const ULONG startErr = StartTraceW(&hSession, kEtwSessionName, props);
    if (startErr != ERROR_SUCCESS) {
        return false;
    }

    const ULONG enErr = EnableTraceEx2(hSession, &kGuidDxgkrnl, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                       TRACE_LEVEL_INFORMATION, kDxgkrnlKeywordPresent, 0, 0, nullptr);
    if (enErr != ERROR_SUCCESS) {
        StopSessionByName();
        return false;
    }

    EVENT_TRACE_LOGFILEW logFile = {};
    logFile.LoggerName = const_cast<LPWSTR>(kEtwSessionName);
    logFile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    logFile.EventRecordCallback = EtwRecordCallback;
    logFile.BufferCallback = EtwBufferCallback;

    TRACEHANDLE hTrace = OpenTraceW(&logFile);
    if (hTrace == INVALID_PROCESSTRACE_HANDLE) {
        StopSessionByName();
        return false;
    }

    g_sessionHandle = hSession;
    g_traceHandle = hTrace;
    {
        std::lock_guard<std::mutex> dataLk(g_etwDataMutex);
        g_etwState.available = true;
        g_etwState.running = true;
    }

    g_etwThread = std::thread([hTrace]() {
        TRACEHANDLE h = hTrace;
        ProcessTrace(&h, 1, nullptr, nullptr);
        std::lock_guard<std::mutex> lock(g_etwDataMutex);
        g_etwState.running = false;
    });
    return true;
}

void StopDwmEtwMonitor() {
    std::lock_guard<std::mutex> ctlLk(g_etwControlMutex);
    g_etwStopRequested.store(true, std::memory_order_release);
    const TRACEHANDLE hTrace = g_traceHandle;
    g_traceHandle = INVALID_PROCESSTRACE_HANDLE;
    g_sessionHandle = 0;
    if (hTrace != INVALID_PROCESSTRACE_HANDLE) {
        StopSessionByName();
        CloseTrace(hTrace);
    }
    if (g_etwThread.joinable()) {
        g_etwThread.join();
    }
    std::lock_guard<std::mutex> dataLk(g_etwDataMutex);
    g_etwState.running = false;
}

void CleanupOrphanedDwmEtwSession() {
    StopDwmEtwMonitor();
    StopSessionByName();
}

DwmEtwSnapshot SnapshotDwmEtwStats() {
    std::lock_guard<std::mutex> dataLk(g_etwDataMutex);
    return g_etwState;
}
