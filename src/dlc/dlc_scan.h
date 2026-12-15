#pragma once
// Reads the DLC folder off the GUI thread. A scan runs only when asked (the interface asks when it is
// shown and every 60 s while visible), files are parsed again only when their size or write time
// changed, and each scan is published as an immutable snapshot (Current) that frames read for free.
// The refresh trim needs only dip_store.json: it asks for a DIP-only refresh (RequestDipRefresh, one file, no run or
// results folder listed) and reads CurrentDip, which full scans publish too.

#include "dlc/dlc_join.h"
#include "dlc/dlc_setup.h"   // UserHome (FolderCandidates' home)

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace dlc {

// A folder holding DLC's files: its profile (calibration_profile.yaml) or stack registry (stack_registry.json), or (a
// DLC not set up yet) its sources beside the example profile (src\dlc, calibration_profile.example.yaml).
bool LooksLikeDlcFolder(const std::wstring& dir);
// Where an unconfigured DesktopLUT looks for DLC, best first: next to the exe (<exe>\DLC, or the exe's own folder),
// beside the exe's folder (<exe>\..\DLC), a source checkout's layout (<exe>\..\..\DLC: bin\Release), a clone of the
// repository inside or beside the exe's folder (<exe>\DesktopLUT\DLC, <exe>\..\DesktopLUT\DLC), where the DLC tab's
// setup puts it (<home>\DesktopLUT\DLC, dlc_setup.h; `home` = the user's profile folder, "" to skip), then `lastUsed`
// (the folder a scan last found it in). Full paths, no duplicates; no file is touched.
std::vector<std::wstring> FolderCandidates(const std::wstring& exeDir, const std::wstring& lastUsed,
                                           const std::wstring& home = std::wstring());
// The folder to read: the configured one (authoritative: as it is, even when it does not exist), else the first
// candidate that holds DLC's files; "" none. `detected` (optional): true when it came from the candidates. Touches the
// file system (the scan worker calls it, never the GUI thread).
std::wstring ResolveFolder(const std::wstring& configured, const std::vector<std::wstring>& candidates,
                           bool* detected = nullptr);
// The newest verification_iterNN_patch_metrics.json of a run ("" none).
std::wstring PatchMetricsPath(const std::wstring& runDir);

// Parsed files kept between scans, keyed by path; reused while size and write time are unchanged.
struct ScanCache {
    struct Stamp { uint64_t size = 0, mtime = 0; bool operator==(const Stamp& o) const { return size == o.size && mtime == o.mtime; } };
    struct CachedReport { Stamp stamp; bool ok = false; Report report; };   // ok false: unreadable at this stamp
    std::map<std::wstring, CachedReport> reports;
    std::map<std::wstring, std::pair<Stamp, std::vector<std::wstring>>> runDone;   // events.jsonl -> results dirs
};

// One synchronous scan (the worker's body; tests call it on fixtures). `today` is YYYY-MM-DD. `cancel`
// set: returns early with what it has (shutdown).
std::shared_ptr<Data> ScanFolder(const std::wstring& folder, ScanCache& cache, const std::string& today,
                                 const std::atomic<bool>* cancel = nullptr);

// <folder>\dip_store.json (DLC keeps it beside its profile): parsed, and the FNV-1a hash of its bytes. False (out
// empty, hash 0) when there is none or it is not a DIP store. Touches the file system (the scan worker; the refresh
// trim's one synchronous read at startup).
bool ReadDipStore(const std::wstring& folder, DipStoreData& out, uint64_t& hash);

// The DIP alone (the refresh trim's input), published apart from the full scan (Current): by a full scan (its
// dip_store.json), by a DIP-only refresh (RequestDipRefresh: dip_store.json and nothing else), or seeded by the refresh
// trim's synchronous startup read (SeedPrimedDip). Immutable once published.
struct DipSnapshot {
    std::wstring folder;     // the folder it was read from; empty: no DLC folder (none configured or found, or not a directory)
    bool found = false;      // dip_store.json was there and readable
    DipStoreData data;
    uint64_t hash = 0;       // FNV-1a of the file's bytes (0: no file)
    uint64_t refresh = 0;    // the newest RequestDipRefresh answered by this publish or an earlier one (0: none yet)
};

// ---- the worker ------------------------------------------------------------------------------------
void SetScanListener(std::function<void()> onChange);   // called on the worker after each full scan / patch load
// Called on the worker after a DIP publish (a full scan or a DIP-only refresh) whose dip_store.json differs from the
// previous publish's or the seed's (another folder, the file appeared, went or changed): the refresh trim's cue to
// resolve its displays again. Any thread may set it.
void SetDipListener(std::function<void()> onChange);
// Any thread; coalesced; starts the worker. The worker resolves the folder (ResolveFolder) and scans it: runs, results,
// stores, the DIP. Returns the request's number: Data::request of the scan that answers it.
uint64_t RequestScan(const std::wstring& configured, const std::vector<std::wstring>& candidates);
// Any thread; coalesced; starts the worker. The worker resolves the folder and reads its dip_store.json only (never
// runs\ or results\; Current is untouched), then publishes CurrentDip. A full scan pending at the same time with the
// same folder setting answers it (it reads dip_store.json too). Returns the request's number (0 after StopScanner):
// answered once CurrentDip()->refresh >= it.
uint64_t RequestDipRefresh(const std::wstring& configured, const std::vector<std::wstring>& candidates);
// Any thread, once, before the worker publishes anything (ignored after): the caller's own read of the DIP (`folder` as
// ResolveFolder gave it, ReadDipStore's answer). Published as CurrentDip, and it is the baseline a later publish is
// compared with, so a scan that reads the same folder and file does not call the DIP listener. Checks that `folder`
// is a directory (a scan treats one that is not as no folder).
void SeedPrimedDip(const std::wstring& folder, bool found, const DipStoreData& data, uint64_t hash);
// Any thread; never null (empty until a seed or a publish).
std::shared_ptr<const DipSnapshot> CurrentDip();
// GUI thread, at shutdown; final (nothing starts the worker again). Joined at exit too if the host never calls it.
void StopScanner();
std::shared_ptr<const Data> Current();                    // any thread; never null
// Patch metrics of a run: the cached list, or null while it loads (the listener fires when it is in).
std::shared_ptr<const std::vector<Patch>> Patches(const std::wstring& runDir);
// Tests: StopScanner, then forget every scan, DIP snapshot, seed, patch list and the listeners; the next request starts
// a new worker.
void ResetScannerForTest();

}  // namespace dlc
