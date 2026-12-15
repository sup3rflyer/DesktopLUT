#include "dlc/dlc_scan.h"
#include "dlc/dlc_setup.h"  // SetupRepoFolder
#include "dlc/dlc_yaml.h"   // kMaxYamlBytes

#include <windows.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace dlc {

namespace {

// Size caps per kind of file (DLC's real ones: profile ~10 KB, stores and reports ~40 KB, patch metrics
// ~120 KB): anything far larger is not DLC's, and parsing it would cost memory for nothing.
constexpr uint64_t kProfileBytes = kMaxYamlBytes;
constexpr uint64_t kStoreBytes = 4ull << 20;
constexpr uint64_t kReportBytes = 4ull << 20;
constexpr uint64_t kPatchBytes = 16ull << 20;
constexpr uint64_t kEventsTailBytes = 256u << 10;   // run_done sits near the end of events.jsonl

bool Stat(const std::wstring& path, ScanCache::Stamp& st, bool* isDir = nullptr) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
    st.size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    st.mtime = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    if (isDir) *isDir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return true;
}

bool IsFile(const std::wstring& path) {
    ScanCache::Stamp st;
    bool dir = false;
    return Stat(path, st, &dir) && !dir;
}

bool IsDir(const std::wstring& path) {
    ScanCache::Stamp st;
    bool dir = false;
    return Stat(path, st, &dir) && dir;
}

// Reads a whole file (or its last `tail` bytes) with every share mode: DLC may be writing or replacing it.
bool ReadShared(const std::wstring& path, std::string& out, uint64_t maxBytes, uint64_t tail = 0) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(h, &size) != 0;
    uint64_t want = ok ? (uint64_t)size.QuadPart : 0;
    if (ok && tail && want > tail) {
        LARGE_INTEGER off;
        off.QuadPart = (LONGLONG)(want - tail);
        ok = SetFilePointerEx(h, off, nullptr, FILE_BEGIN) != 0;
        want = tail;
    }
    if (ok && want > maxBytes) ok = false;
    if (ok && want) {
        out.resize((size_t)want);
        DWORD got = 0;
        ok = ReadFile(h, out.data(), (DWORD)want, &got, nullptr) != 0;
        out.resize(got);
    }
    CloseHandle(h);
    return ok;
}

std::vector<std::wstring> ListDirs(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        out.push_back(n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

std::string Today() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[16];
    snprintf(b, sizeof(b), "%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
    return b;
}

// "..._verify-only_20261003_232912_382704" / "..._refine-mhc_20260925_160838" -> the run-id prefix.
std::wstring FolderStamp(const std::wstring& folderName) {
    for (const wchar_t* tag : { L"_verify-only_", L"_refine-mhc_" }) {
        const size_t at = folderName.rfind(tag);
        if (at != std::wstring::npos) return folderName.substr(at + wcslen(tag));
    }
    return {};
}

}  // namespace

bool LooksLikeDlcFolder(const std::wstring& dir) {
    if (dir.empty()) return false;
    if (IsFile(dir + L"\\calibration_profile.yaml") || IsFile(dir + L"\\stack_registry.json")) return true;
    return IsFile(dir + L"\\calibration_profile.example.yaml") && IsDir(dir + L"\\src\\dlc");
}

std::vector<std::wstring> FolderCandidates(const std::wstring& exeDir, const std::wstring& lastUsed, const std::wstring& home) {
    std::vector<std::wstring> out;
    auto add = [&out](const std::wstring& path) {
        if (path.empty()) return;
        // Lexical only (GetFullPathNameW resolves "..": no file is touched); no trailing separator.
        std::vector<wchar_t> full(32768);
        const DWORD n = GetFullPathNameW(path.c_str(), (DWORD)full.size(), full.data(), nullptr);
        if (n == 0 || n >= full.size()) return;
        std::wstring p(full.data(), n);
        while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
        for (const std::wstring& q : out) if (NormPath(q) == NormPath(p)) return;
        out.push_back(p);
    };
    if (!exeDir.empty()) {
        add(exeDir + L"\\DLC");
        add(exeDir);
        add(exeDir + L"\\..\\DLC");
        add(exeDir + L"\\..\\..\\DLC");
        // A clone of the repository inside the exe's folder or beside it.
        add(exeDir + L"\\DesktopLUT\\DLC");
        add(exeDir + L"\\..\\DesktopLUT\\DLC");
    }
    if (const std::wstring repo = SetupRepoFolder(home); !repo.empty()) add(repo + L"\\DLC");   // where the setup puts it
    add(lastUsed);
    return out;
}

std::wstring ResolveFolder(const std::wstring& configured, const std::vector<std::wstring>& candidates, bool* detected) {
    if (detected) *detected = false;
    if (!configured.empty()) return configured;
    for (const std::wstring& c : candidates) {
        if (!LooksLikeDlcFolder(c)) continue;
        if (detected) *detected = true;
        return c;
    }
    return {};
}

bool ReadDipStore(const std::wstring& folder, DipStoreData& out, uint64_t& hash) {
    out = DipStoreData();
    hash = 0;
    if (folder.empty()) return false;
    std::string text;
    if (!ReadShared(folder + L"\\dip_store.json", text, kStoreBytes)) return false;
    uint64_t h = 1469598103934665603ull;   // FNV-1a 64
    for (unsigned char c : text) { h ^= c; h *= 1099511628211ull; }
    out = ParseDipStore(text);
    if (!out.readable) { out = DipStoreData(); return false; }
    hash = h ? h : 1;
    return true;
}

std::wstring PatchMetricsPath(const std::wstring& runDir) {
    if (runDir.empty()) return {};
    const std::wstring dir = runDir + L"\\reports";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\verification_iter*_patch_metrics.json").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    do {
        const std::wstring n = fd.cFileName;
        if (best.empty() || n > best) best = n;   // iterNN is zero-padded: the largest name is the last iteration
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best.empty() ? std::wstring() : dir + L"\\" + best;
}

std::shared_ptr<Data> ScanFolder(const std::wstring& folder, ScanCache& cache, const std::string& today,
                                 const std::atomic<bool>* cancel) {
    auto stop = [cancel] { return cancel && cancel->load(std::memory_order_relaxed); };
    auto d = std::make_shared<Data>();
    d->today = today;
    if (folder.empty() || !IsDir(folder)) return d;
    d->folder = folder;
    std::string text;

    const std::wstring profilePath = folder + L"\\calibration_profile.yaml";
    if (ReadShared(profilePath, text, kProfileBytes)) {
        d->profileFound = true;
        d->profile = ParseProfile(text, folder);
    } else {
        d->profile.outputDir = folder + L"\\results";
    }
    if (ReadShared(folder + L"\\stack_registry.json", text, kStoreBytes)) d->stacks = ParseStackRegistry(text);
    if (ReadShared(folder + L"\\correction_store.json", text, kStoreBytes)) d->corrections = ParseCorrectionStore(text);
    d->dipFound = ReadDipStore(folder, d->dip, d->dipHash);

    // Runs: results folder -> run folder, from each run's run_done event (the reliable link).
    const std::wstring runsDir = folder + L"\\runs";
    std::vector<std::wstring> runNames;
    std::map<std::wstring, std::wstring> runOfResults;   // NormPath(results dir) -> run dir
    for (const std::wstring& n : ListDirs(runsDir)) {
        if (stop()) return d;   // shutting down: the snapshot is discarded anyway
        if (!IsRunFolderName(n)) continue;
        runNames.push_back(n);
        const std::wstring events = runsDir + L"\\" + n + L"\\events.jsonl";
        ScanCache::Stamp st;
        if (!Stat(events, st)) continue;
        auto it = cache.runDone.find(events);
        if (it == cache.runDone.end() || !(it->second.first == st)) {
            std::vector<std::wstring> dirs;
            if (ReadShared(events, text, kEventsTailBytes, kEventsTailBytes)) dirs = RunDoneResultsDirs(text);
            it = cache.runDone.insert_or_assign(events, std::make_pair(st, std::move(dirs))).first;
        }
        for (const std::wstring& r : it->second.second) runOfResults[NormPath(r)] = runsDir + L"\\" + n;
    }

    // Reports: <output>\<folder>\report.json (folders starting with '_' or '.' are DLC's scratch).
    const std::wstring out = d->profile.outputDir;
    for (const std::wstring& n : ListDirs(out)) {
        if (stop()) return d;
        if (n.empty() || n[0] == L'_' || n[0] == L'.') continue;
        const std::wstring dir = out + L"\\" + n;
        const std::wstring path = dir + L"\\report.json";
        ScanCache::Stamp st;
        if (!Stat(path, st)) continue;
        auto it = cache.reports.find(path);
        if (it == cache.reports.end() || !(it->second.stamp == st)) {
            ScanCache::CachedReport c;
            c.stamp = st;
            c.ok = ReadShared(path, text, kReportBytes) && ParseReport(text, c.report);
            if (!c.ok) {   // caught mid-write (DLC writes report.json in place): once more
                Sleep(150);
                c.report = Report();
                c.ok = ReadShared(path, text, kReportBytes) && ParseReport(text, c.report);
            }
            // A failure is remembered too: an unreadable file is not re-read until it changes.
            it = cache.reports.insert_or_assign(path, std::move(c)).first;
        }
        if (!it->second.ok) continue;
        Report r = it->second.report;
        r.path = path;
        r.folder = dir;
        r.mtime = st.mtime;
        // The run that wrote it: run_done, else the cube's runs\<id>, else the folder's stamp.
        if (auto f = runOfResults.find(NormPath(dir)); f != runOfResults.end()) {
            r.runDir = f->second;
        } else if (const std::string id = RunIdFromPath(r.cubePath); !id.empty() && IsDir(runsDir + L"\\" + Utf8ToWide(id))) {
            r.runDir = runsDir + L"\\" + Utf8ToWide(id);
        } else if (const std::wstring stamp = FolderStamp(n); !stamp.empty()) {
            for (const std::wstring& rn : runNames)
                if (rn.compare(0, stamp.size(), stamp) == 0) r.runDir = runsDir + L"\\" + rn;
        }
        d->reports.push_back(std::move(r));
    }
    // Newest first: by date, then by run id (it starts with the run's start time), then by file time
    // (a report can be rewritten after a later run's).
    // One lexicographic key (a strict weak order): date, then reports with a run id before those
    // without, then the run id, then the file time; all newest first.
    struct Key { std::string date; bool hasId; std::string id; uint64_t mtime; };
    auto keyOf = [](const Report& r) {
        const std::string id = RunIdFromPath(r.runDir);
        const bool valid = IsRunFolderName(Utf8ToWide(id));
        return Key{ r.date, valid, valid ? id : std::string(), r.mtime };
    };
    std::stable_sort(d->reports.begin(), d->reports.end(), [&](const Report& a, const Report& b) {
        const Key ka = keyOf(a), kb = keyOf(b);
        if (ka.date != kb.date) return ka.date > kb.date;
        if (ka.hasId != kb.hasId) return ka.hasId;
        if (ka.id != kb.id) return ka.id > kb.id;
        return ka.mtime > kb.mtime;
    });
    return d;
}

// ---- worker ----------------------------------------------------------------------------------------

namespace {

std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_thread;
bool g_stop = false;
std::atomic<bool> g_cancel{ false };   // StopScanner: an in-flight scan returns early
bool g_scanWanted = false;
bool g_dipWanted = false;
struct ScanRequest {
    std::wstring configured;
    std::vector<std::wstring> candidates;
    uint64_t seq = 0;
    uint64_t order = 0;      // across both kinds of request: which came last
};
ScanRequest g_request;       // the newest full-scan request (a scan takes the newest one)
ScanRequest g_dipRequest;    // the newest DIP-only request
uint64_t g_order = 0;
std::wstring g_folder;       // the folder the last scan read (worker)
std::deque<std::wstring> g_patchQueue;
std::shared_ptr<const Data> g_current = std::make_shared<Data>();
std::map<std::wstring, std::shared_ptr<const std::vector<Patch>>> g_patches;   // run dir -> patches
std::function<void()> g_listener;
std::function<void()> g_dipListener;
std::shared_ptr<const DipSnapshot> g_dip = std::make_shared<DipSnapshot>();   // CurrentDip
bool g_dipPublishedOnce = false;   // g_dip came from a seed or a publish (the listener's baseline)

void Notify() {
    std::function<void()> fn;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        fn = g_listener;
    }
    if (fn) fn();
}

// Worker: publishes a DIP (a full scan's or a DIP-only refresh's); `answered` = the newest DIP-only request it answers
// (0: none). The listener hears of a DIP that differs from the seed's or the last publish's (with neither, the first
// publish counts), after it is readable through CurrentDip.
void PublishDip(std::shared_ptr<DipSnapshot> s, uint64_t answered) {
    std::function<void()> fn;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        s->refresh = answered > g_dip->refresh ? answered : g_dip->refresh;
        const bool changed = !g_dipPublishedOnce || s->hash != g_dip->hash ||
                             NormPath(s->folder) != NormPath(g_dip->folder);
        g_dipPublishedOnce = true;
        g_dip = std::move(s);
        if (changed) fn = g_dipListener;
    }
    if (fn) fn();
}

std::shared_ptr<DipSnapshot> DipOf(const Data& d) {
    auto s = std::make_shared<DipSnapshot>();
    s->folder = d.folder;
    s->found = d.dipFound;
    s->data = d.dip;
    s->hash = d.dipHash;
    return s;
}

void WorkerMain() {
    ScanCache cache;
    for (;;) {
        ScanRequest req;
        std::wstring patchRun;
        bool scan = false, dipOnly = false;
        uint64_t dipAnswered = 0;   // the DIP-only request this job answers (0: none)
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_cv.wait(lock, [] { return g_stop || g_scanWanted || g_dipWanted || !g_patchQueue.empty(); });
            if (g_stop) return;
            if (g_scanWanted) {
                scan = true;
                g_scanWanted = false;
                req = g_request;
                // The full scan reads dip_store.json too: it answers a pending DIP-only request made before it, or one
                // for the same folder setting. A later one for another setting still runs after it.
                if (g_dipWanted && (g_dipRequest.order < req.order ||
                                    (g_dipRequest.configured == req.configured && g_dipRequest.candidates == req.candidates))) {
                    g_dipWanted = false;
                    dipAnswered = g_dipRequest.seq;
                }
            } else if (g_dipWanted) {
                dipOnly = true;
                g_dipWanted = false;
                req = g_dipRequest;
                dipAnswered = req.seq;
            } else {
                patchRun = g_patchQueue.front();
                g_patchQueue.pop_front();
            }
        }
        if (dipOnly) {
            // dip_store.json and nothing else: no run or results folder is listed, Current stays as it is.
            const std::wstring resolved = ResolveFolder(req.configured, req.candidates);
            auto s = std::make_shared<DipSnapshot>();
            s->folder = !resolved.empty() && IsDir(resolved) ? resolved : std::wstring();   // as ScanFolder sees it
            s->found = ReadDipStore(s->folder, s->data, s->hash);
            if (g_cancel.load()) return;
            PublishDip(std::move(s), dipAnswered);
        } else if (scan) {
            // Resolved here, not by the caller: a candidate (the last folder used) may sit on a slow or absent drive.
            bool detected = false;
            const std::wstring folder = ResolveFolder(req.configured, req.candidates, &detected);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (NormPath(folder) != NormPath(g_folder)) g_patches.clear();   // another folder: other runs
                g_folder = folder;
            }
            std::shared_ptr<Data> d = ScanFolder(folder, cache, Today(), &g_cancel);
            if (g_cancel.load()) return;
            d->configured = req.configured;
            d->detected = detected && !d->folder.empty();
            d->request = req.seq;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_current = d;
            }
            Notify();
            PublishDip(DipOf(*d), dipAnswered);
        } else {
            std::vector<Patch> patches;
            const std::wstring path = PatchMetricsPath(patchRun);
            std::string text;
            if (!path.empty() && ReadShared(path, text, kPatchBytes)) patches = ParsePatchMetrics(text);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_patches[NormPath(patchRun)] = std::make_shared<const std::vector<Patch>>(std::move(patches));
            }
            Notify();
        }
    }
}

void EnsureWorkerLocked() {
    if (!g_thread.joinable() && !g_stop) g_thread = std::thread(WorkerMain);
}

}  // namespace

void SetScanListener(std::function<void()> onChange) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_listener = std::move(onChange);
}

void SetDipListener(std::function<void()> onChange) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_dipListener = std::move(onChange);
}

uint64_t RequestScan(const std::wstring& configured, const std::vector<std::wstring>& candidates) {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_stop) return 0;
        g_request.configured = configured;
        g_request.candidates = candidates;
        seq = ++g_request.seq;
        g_request.order = ++g_order;
        g_scanWanted = true;
        EnsureWorkerLocked();
    }
    g_cv.notify_one();
    return seq;
}

uint64_t RequestDipRefresh(const std::wstring& configured, const std::vector<std::wstring>& candidates) {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_stop) return 0;
        g_dipRequest.configured = configured;
        g_dipRequest.candidates = candidates;
        seq = ++g_dipRequest.seq;
        g_dipRequest.order = ++g_order;
        g_dipWanted = true;
        EnsureWorkerLocked();
    }
    g_cv.notify_one();
    return seq;
}

void SeedPrimedDip(const std::wstring& folder, bool found, const DipStoreData& data, uint64_t hash) {
    auto s = std::make_shared<DipSnapshot>();
    s->folder = !folder.empty() && IsDir(folder) ? folder : std::wstring();   // as ScanFolder sees it
    s->found = found && !s->folder.empty();
    if (s->found) {
        s->data = data;
        s->hash = hash;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_dipPublishedOnce) return;   // the worker already read it: newer than the caller's read
    g_dipPublishedOnce = true;
    g_dip = std::move(s);
}

std::shared_ptr<const DipSnapshot> CurrentDip() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_dip;
}

void StopScanner() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop = true;
        g_listener = nullptr;
        g_dipListener = nullptr;
        g_cancel.store(true);
    }
    g_cv.notify_one();
    if (g_thread.joinable()) g_thread.join();
}

std::shared_ptr<const Data> Current() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_current;
}

std::shared_ptr<const std::vector<Patch>> Patches(const std::wstring& runDir) {
    if (runDir.empty()) return nullptr;
    const std::wstring key = NormPath(runDir);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (auto it = g_patches.find(key); it != g_patches.end()) return it->second;
        if (g_stop) return nullptr;
        for (const std::wstring& q : g_patchQueue) if (NormPath(q) == key) return nullptr;
        g_patchQueue.push_back(runDir);
        EnsureWorkerLocked();
    }
    g_cv.notify_one();
    return nullptr;
}

void ResetScannerForTest() {
    StopScanner();   // joined: nothing below races the worker
    std::lock_guard<std::mutex> lock(g_mutex);
    g_stop = false;
    g_cancel.store(false);
    g_scanWanted = false;
    g_dipWanted = false;
    g_request = ScanRequest();
    g_dipRequest = ScanRequest();
    g_order = 0;
    g_folder.clear();
    g_patchQueue.clear();
    g_current = std::make_shared<Data>();
    g_patches.clear();
    g_dip = std::make_shared<DipSnapshot>();
    g_dipPublishedOnce = false;
}

namespace {

// Declared last, so destroyed first at exit, while everything the worker touches is still alive: a process that
// started the worker and never called StopScanner (the interface drawn without ui::Shutdown: the UI shot tests) joins
// it here. A std::thread destroyed joinable calls std::terminate -> abort -> __fastfail, exit code 0xC0000409.
struct JoinAtExit {
    ~JoinAtExit() { StopScanner(); }
} g_joinAtExit;

}  // namespace

}  // namespace dlc
