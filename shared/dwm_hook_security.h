// DesktopLUT - dwm_hook_security.h
// The security descriptors of everything the host (elevated DesktopLUT.exe) and the DLL inside dwm.exe share: the hook
// folder (shared/dwm_hook_paths.h) and the named kernel objects (shared/dwm_hook_config.h, dwm_hook_host_alive.h).
// Header-only and allocation-free: the DLL builds its descriptors on the stack under the loader lock.
//
// Who is who
//   SYSTEM (S-1-5-18), Administrators (S-1-5-32-544): trusted. The host runs elevated (Administrators enabled) and
//     impersonates SYSTEM while it opens dwm.exe.
//   Window Manager group (S-1-5-90-0): every session's dwm.exe runs as Window Manager\DWM-<session>
//     (S-1-5-90-0-<session>) and carries this group. Granted to the GROUP, never to DWM-1: the last RID is the session
//     id, so a second session's dwm.exe (fast user switching, RDP) would be locked out.
//   Everyone else (Users, Authenticated Users, Everyone, low integrity): nothing. Up to 3.0.0 these objects had NULL
//     DACLs (everyone full control), and the files lived in %SystemRoot%\Temp where any user can create files.
//
// No generic rights (GA/GR/...) and no CREATOR OWNER in any ACE: the kernel maps generic bits, and splits an
// inheritable ACE that carries them into two, when it creates an object, and the folder check compares ACE for ACE.
//
// Owners: an object of ours that someone else created first (a name squatted before we got to it) is refused. Its
// owner says who made it: only SYSTEM, Administrators and the Window Manager accounts are trusted
// (DwmHookTrustedObjectOwner). An unelevated user cannot make any of those the owner of an object.

#pragma once
#include <windows.h>
#include <string.h>

// ---------------------------------------------------------------------------------------------------------------------
// Access masks (spelled out: the folder check compares them exactly)
// ---------------------------------------------------------------------------------------------------------------------
constexpr DWORD kDwmHookFileFull   = 0x001F01FF;   // FILE_ALL_ACCESS ("FA")
constexpr DWORD kDwmHookFileRX     = 0x001200A9;   // FILE_GENERIC_READ | FILE_GENERIC_EXECUTE
constexpr DWORD kDwmHookFileModify = 0x001301BF;   // RX | FILE_GENERIC_WRITE | DELETE ("M")
constexpr DWORD kDwmHookSectionFull  = 0x000F001F; // SECTION_ALL_ACCESS
constexpr DWORD kDwmHookSectionRead  = 0x00000005; // SECTION_QUERY | SECTION_MAP_READ  (OpenFileMapping FILE_MAP_READ)
constexpr DWORD kDwmHookSectionRW    = 0x00000007; // + SECTION_MAP_WRITE                (FILE_MAP_READ | FILE_MAP_WRITE)
constexpr DWORD kDwmHookMutexFull    = 0x001F0001; // MUTEX_ALL_ACCESS
constexpr DWORD kDwmHookMutexWait    = 0x00100001; // SYNCHRONIZE | MUTEX_MODIFY_STATE (wait, release after a wait)
constexpr DWORD kDwmHookEventFull    = 0x001F0003; // EVENT_ALL_ACCESS
constexpr DWORD kDwmHookEventSignal  = 0x00000002; // EVENT_MODIFY_STATE (SetEvent)
constexpr DWORD kDwmHookEventObserve = 0x00120000; // SYNCHRONIZE | READ_CONTROL (open, read the owner)

constexpr BYTE kDwmHookInherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;

// ---------------------------------------------------------------------------------------------------------------------
// Well-known SIDs, as static binary SIDs (no AllocateAndInitializeSid: nothing to free, nothing allocated)
// ---------------------------------------------------------------------------------------------------------------------
struct DwmHookSid1 { BYTE revision; BYTE count; BYTE authority[6]; DWORD sub[1]; };
struct DwmHookSid2 { BYTE revision; BYTE count; BYTE authority[6]; DWORD sub[2]; };

inline PSID DwmHookSidSystem()
{
    static const DwmHookSid1 s = { 1, 1, { 0, 0, 0, 0, 0, 5 }, { 18 } };
    return (PSID)&s;
}
inline PSID DwmHookSidAdministrators()
{
    static const DwmHookSid2 s = { 1, 2, { 0, 0, 0, 0, 0, 5 }, { 32, 544 } };
    return (PSID)&s;
}
inline PSID DwmHookSidWindowManagers()
{
    static const DwmHookSid2 s = { 1, 2, { 0, 0, 0, 0, 0, 5 }, { 90, 0 } };
    return (PSID)&s;
}

// A SID's bytes, checked without any API (the DLL calls this under the loader lock).
inline bool DwmHookSidIsNt(const void* sid, BYTE* count, const DWORD** sub)
{
    if (!sid) return false;
    const BYTE* b = (const BYTE*)sid;
    if (b[0] != 1 || b[1] == 0 || b[1] > 15) return false;
    for (int i = 0; i < 5; i++) if (b[2 + i] != 0) return false;
    if (b[7] != 5) return false;   // SECURITY_NT_AUTHORITY
    *count = b[1];
    *sub = (const DWORD*)(b + 8);
    return true;
}

// SYSTEM, Administrators, or a Window Manager account / the group (authority NT, first sub-authority 90).
inline bool DwmHookTrustedObjectOwner(const void* sid)
{
    BYTE n = 0;
    const DWORD* s = nullptr;
    if (!DwmHookSidIsNt(sid, &n, &s)) return false;
    if (n == 1 && s[0] == 18) return true;                    // S-1-5-18
    if (n == 2 && s[0] == 32 && s[1] == 544) return true;     // S-1-5-32-544
    if (n >= 2 && s[0] == 90 && s[1] == 0) return true;       // S-1-5-90-0, S-1-5-90-0-<session>
    return false;
}
// The hook folder's owner: SYSTEM or Administrators only.
inline bool DwmHookTrustedFolderOwner(const void* sid)
{
    BYTE n = 0;
    const DWORD* s = nullptr;
    if (!DwmHookSidIsNt(sid, &n, &s)) return false;
    return (n == 1 && s[0] == 18) || (n == 2 && s[0] == 32 && s[1] == 544);
}

// ---------------------------------------------------------------------------------------------------------------------
// The descriptor builder: everything lives in the struct (absolute SD), so keep the struct alive while it is used and
// never copy it (the SD points into it).
// ---------------------------------------------------------------------------------------------------------------------
struct DwmHookAceSpec {
    PSID sid;
    DWORD mask;
    BYTE flags;
};

struct DwmHookSd {
    SECURITY_DESCRIPTOR sd;
    DWORD acl[96];                       // 384 bytes, DWORD aligned: room for 8 ACEs of the largest SID
    BYTE owner[SECURITY_MAX_SID_SIZE];
    SECURITY_ATTRIBUTES sa;
    bool ok = false;

    DwmHookSd() { memset(&sd, 0, sizeof(sd)); memset(acl, 0, sizeof(acl)); memset(owner, 0, sizeof(owner)); memset(&sa, 0, sizeof(sa)); }
    DwmHookSd(const DwmHookSd&) = delete;
    DwmHookSd& operator=(const DwmHookSd&) = delete;
    SECURITY_ATTRIBUTES* Attributes() { return ok ? &sa : nullptr; }
    PSECURITY_DESCRIPTOR Descriptor() { return ok ? (PSECURITY_DESCRIPTOR)&sd : nullptr; }
};

// owner = nullptr: the creator's default owner (the kernel fills it in). protect: the DACL takes nothing from the parent.
inline bool DwmHookBuildSd(DwmHookSd& out, const DwmHookAceSpec* aces, int count, PSID owner, bool protect)
{
    out.ok = false;
    if (!InitializeSecurityDescriptor(&out.sd, SECURITY_DESCRIPTOR_REVISION)) return false;
    PACL acl = (PACL)out.acl;
    if (!InitializeAcl(acl, sizeof(out.acl), ACL_REVISION)) return false;
    for (int i = 0; i < count; i++) {
        if (!aces[i].sid || !IsValidSid(aces[i].sid)) return false;
        if (!AddAccessAllowedAceEx(acl, ACL_REVISION, aces[i].flags, aces[i].mask, aces[i].sid)) return false;
    }
    if (!SetSecurityDescriptorDacl(&out.sd, TRUE, acl, FALSE)) return false;
    if (protect && !SetSecurityDescriptorControl(&out.sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) return false;
    if (owner) {
        if (!IsValidSid(owner)) return false;
        const DWORD len = GetLengthSid(owner);
        if (len > sizeof(out.owner) || !CopySid(sizeof(out.owner), out.owner, owner)) return false;
        if (!SetSecurityDescriptorOwner(&out.sd, out.owner, FALSE)) return false;
    }
    out.sa.nLength = sizeof(out.sa);
    out.sa.lpSecurityDescriptor = &out.sd;
    out.sa.bInheritHandle = FALSE;
    out.ok = true;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// The descriptors, one per kind of object. `extra` (tests only; nullptr in the product): one more principal with full
// access, so a test running unelevated can work inside a folder it made.
// ---------------------------------------------------------------------------------------------------------------------
enum class DwmHookFolderKind {
    ReadOnlyForDwm,   // the root and luts\: dwm.exe reads and executes
    WritableByDwm,    // hook\: dwm.exe also writes and deletes
};

inline int DwmHookFolderAces(DwmHookFolderKind kind, PSID extra, DwmHookAceSpec* out)
{
    int n = 0;
    out[n++] = { DwmHookSidSystem(), kDwmHookFileFull, kDwmHookInherit };
    out[n++] = { DwmHookSidAdministrators(), kDwmHookFileFull, kDwmHookInherit };
    out[n++] = { DwmHookSidWindowManagers(),
                 kind == DwmHookFolderKind::WritableByDwm ? kDwmHookFileModify : kDwmHookFileRX, kDwmHookInherit };
    if (extra) out[n++] = { extra, kDwmHookFileFull, kDwmHookInherit };
    return n;
}

// A folder of the hook: protected DACL, owner `owner` (the product: Administrators).
inline bool DwmHookFolderSd(DwmHookSd& out, DwmHookFolderKind kind, PSID owner, PSID extra = nullptr)
{
    DwmHookAceSpec aces[4];
    const int n = DwmHookFolderAces(kind, extra, aces);
    return DwmHookBuildSd(out, aces, n, owner, true);
}

enum class DwmHookObjectKind {
    SectionHostWritesDllReads,   // Global\DesktopLUT_DwmHook_Config
    SectionShared,               // FaldStatus, MhcPreview, FaldPanel_<pid>_<gen>: the DLL maps read + write
    HostAliveMutex,              // Global\DesktopLUT_DwmHook_HostAlive_<pid>: only the DLL waits on it
    HostOnlyMutex,               // Global\DesktopLUT_DwmHook_Owner: machine-wide single-host ownership across sessions
    EventDllSignals,             // Local\..._FaldSettle/Content/Prime: the host waits, the DLL only SetEvents
    EventDllOwns,                // Global\DesktopLUT_DwmHook_Active, ..._FaldPanelLive, UnloadBusy: the DLL creates, the host observes
    EventDllOwnsHostSignals,     // Global\DesktopLUT_DwmHook_Unload_<pid>: the DLL creates & waits, the host signals
};

inline int DwmHookObjectAces(DwmHookObjectKind kind, DwmHookAceSpec* out)
{
    int n = 0;
    switch (kind) {
    case DwmHookObjectKind::SectionHostWritesDllReads:
        out[n++] = { DwmHookSidSystem(), kDwmHookSectionFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), kDwmHookSectionFull, 0 };
        out[n++] = { DwmHookSidWindowManagers(), kDwmHookSectionRead, 0 };
        break;
    case DwmHookObjectKind::SectionShared:
        out[n++] = { DwmHookSidSystem(), kDwmHookSectionFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), kDwmHookSectionFull, 0 };
        out[n++] = { DwmHookSidWindowManagers(), kDwmHookSectionRW, 0 };
        break;
    case DwmHookObjectKind::HostAliveMutex:
        out[n++] = { DwmHookSidSystem(), kDwmHookMutexFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), kDwmHookMutexFull, 0 };
        out[n++] = { DwmHookSidWindowManagers(), kDwmHookMutexWait, 0 };
        break;
    case DwmHookObjectKind::HostOnlyMutex:
        out[n++] = { DwmHookSidSystem(), kDwmHookMutexFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), kDwmHookMutexFull, 0 };
        break;
    case DwmHookObjectKind::EventDllSignals:
        out[n++] = { DwmHookSidSystem(), kDwmHookEventFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), kDwmHookEventFull, 0 };
        out[n++] = { DwmHookSidWindowManagers(), kDwmHookEventSignal, 0 };
        break;
    case DwmHookObjectKind::EventDllOwns:
        // Every session's dwm.exe creates the same Global name: a second CreateEventW opens the first one with
        // EVENT_ALL_ACCESS, so the group gets all of it. The host only opens it (and reads its owner).
        out[n++] = { DwmHookSidSystem(), kDwmHookEventFull, 0 };
        out[n++] = { DwmHookSidWindowManagers(), kDwmHookEventFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), kDwmHookEventObserve, 0 };
        break;
    case DwmHookObjectKind::EventDllOwnsHostSignals:
        // Unload request event: the DLL creates and waits on it; the elevated host opens and SetEvents it.
        out[n++] = { DwmHookSidSystem(), kDwmHookEventFull, 0 };
        out[n++] = { DwmHookSidWindowManagers(), kDwmHookEventFull, 0 };
        out[n++] = { DwmHookSidAdministrators(), EVENT_MODIFY_STATE | SYNCHRONIZE | READ_CONTROL, 0 };
        break;
    }
    return n;
}

// A named object's descriptor. Pass `owner = DwmHookSidAdministrators()` from the elevated host so
// systems with NoDefaultAdminOwner=1 still stamp Administrators as owner (matching DwmHookTrustedObjectOwner);
// leave `owner = nullptr` from DwmHook.dll (running as DWM-n, which cannot claim Administrators as owner).
inline bool DwmHookObjectSd(DwmHookSd& out, DwmHookObjectKind kind, PSID owner = nullptr)
{
    DwmHookAceSpec aces[4];
    const int n = DwmHookObjectAces(kind, aces);
    return DwmHookBuildSd(out, aces, n, owner, true);
}

// Who owns the object behind `h` (opened with READ_CONTROL): trusted per DwmHookTrustedObjectOwner. A stack buffer,
// no allocation (the DLL calls it in DllMain). False when the owner cannot be read.
inline bool DwmHookHandleOwnerTrusted(HANDLE h)
{
    DWORD buf[128];   // 512 bytes: a self-relative SD with only the owner
    DWORD needed = 0;
    if (!GetKernelObjectSecurity(h, OWNER_SECURITY_INFORMATION, (PSECURITY_DESCRIPTOR)buf, sizeof(buf), &needed))
        return false;
    PSID owner = nullptr;
    BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorOwner((PSECURITY_DESCRIPTOR)buf, &owner, &defaulted) || !owner) return false;
    return DwmHookTrustedObjectOwner(owner);
}
