// The hook folder and the named objects' security (src/dwm_hook_staging.h, shared/dwm_hook_security.h,
// shared/dwm_hook_paths.h). Everything here runs unelevated and touches only a folder each test creates under this
// process's own temp folder (never %ProgramData%, never %SystemRoot%\Temp, never a real hook object name).
//
// Not decidable here (hardware test plan): that dwm.exe's token carries S-1-5-90-0 and loads the DLL through these
// ACEs; that an elevated host can set Administrators as the owner (an unelevated test cannot: it uses its own SID as
// the "trusted owner", and the product policy is shown to refuse that same folder); the SYSTEM-impersonated parts.

#include "doctest.h"
#include "../src/dwm_hook_staging.h"
#include "../shared/dwm_hook_paths.h"
#include "../shared/dwm_hook_security.h"

#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#include <winioctl.h>
#include <atomic>
#include <string>
#include <vector>

namespace {

std::wstring ToSddl(PSECURITY_DESCRIPTOR sd, SECURITY_INFORMATION si)
{
    LPWSTR s = nullptr;
    if (!sd || !ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, si, &s, nullptr) || !s) return L"?";
    std::wstring out(s);
    LocalFree(s);
    return out;
}

// The same text through the system's own parser and printer: masks, SID aliases and flags written either way compare.
std::wstring Normal(const wchar_t* text, SECURITY_INFORMATION si)
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(text, SDDL_REVISION_1, &sd, nullptr)) return L"(bad sddl)";
    std::wstring out = ToSddl(sd, si);
    LocalFree(sd);
    return out;
}

std::string N(const std::wstring& w)
{
    std::string s;
    for (wchar_t c : w) s += (c < 128) ? (char)c : '?';
    return s;
}

std::vector<BYTE> CurrentUserSid()
{
    std::vector<BYTE> out;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return out;
    BYTE buf[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)] = {};
    DWORD n = 0;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n)) {
        PSID sid = reinterpret_cast<TOKEN_USER*>(buf)->User.Sid;
        out.resize(GetLengthSid(sid));
        CopySid((DWORD)out.size(), out.data(), sid);
    }
    CloseHandle(tok);
    return out;
}

bool ProcessElevated()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION e = {};
    DWORD n = 0;
    const bool ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) != 0;
    CloseHandle(tok);
    return ok && e.TokenIsElevated;
}

// The test's policy: this (unelevated) user stands in for Administrators as the creator and trusted owner, and gets
// the extra full-access ACE (else the test could not work inside a folder only SYSTEM / Administrators may enter).
HookFolderPolicy TestPolicy()
{
    HookFolderPolicy p;
    const std::vector<BYTE> me = CurrentUserSid();
    p.trustedOwners.push_back(me);
    p.createOwner = me;
    p.extra = me;
    return p;
}

// A folder of its own under %TEMP%, deleted (by handle) at the end.
struct TempTree {
    std::wstring path;
    TempTree()
    {
        static std::atomic<int> counter{ 0 };
        wchar_t tmp[MAX_PATH + 1] = {};
        GetTempPathW(MAX_PATH + 1, tmp);
        path = std::wstring(tmp) + L"DesktopLUT_hookstaging_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
               std::to_wstring(counter++);
        DeleteTreeByPath(path);
        CreateDirectoryW(path.c_str(), nullptr);
    }
    ~TempTree() { DeleteTreeByPath(path); }
    std::wstring operator/(const wchar_t* name) const { return path + L"\\" + name; }
};

bool WriteText(const std::wstring& path, const char* text)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    const bool ok = WriteFile(f, text, (DWORD)strlen(text), &w, nullptr) != 0;
    CloseHandle(f);
    return ok;
}

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// A directory junction (mount point) at `link` pointing at `target`: any user may make one in a folder they can write.
bool MakeJunction(const std::wstring& link, const std::wstring& target)
{
    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring subst = L"\\??\\" + target;
    const std::wstring print = target;
    std::vector<wchar_t> paths;
    paths.insert(paths.end(), subst.begin(), subst.end());
    paths.push_back(L'\0');
    paths.insert(paths.end(), print.begin(), print.end());
    paths.push_back(L'\0');
    const WORD pathBytes = (WORD)(paths.size() * sizeof(wchar_t));
    std::vector<BYTE> buf(8 + 8 + pathBytes, 0);
    DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    WORD dataLen = (WORD)(8 + pathBytes);
    WORD substOff = 0, substLen = (WORD)(subst.size() * sizeof(wchar_t));
    WORD printOff = (WORD)(substLen + sizeof(wchar_t)), printLen = (WORD)(print.size() * sizeof(wchar_t));
    memcpy(&buf[0], &tag, 4);
    memcpy(&buf[4], &dataLen, 2);
    memcpy(&buf[8], &substOff, 2);
    memcpy(&buf[10], &substLen, 2);
    memcpy(&buf[12], &printOff, 2);
    memcpy(&buf[14], &printLen, 2);
    memcpy(&buf[16], paths.data(), pathBytes);
    DWORD ret = 0;
    const bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), (DWORD)buf.size(), nullptr, 0, &ret, nullptr) != 0;
    CloseHandle(h);
    return ok;
}

PSID SidOf(const wchar_t* text, std::vector<BYTE>& keep)
{
    PSID s = nullptr;
    if (!ConvertStringSidToSidW(text, &s)) return nullptr;
    keep.resize(GetLengthSid(s));
    CopySid((DWORD)keep.size(), keep.data(), s);
    LocalFree(s);
    return (PSID)keep.data();
}

std::wstring DaclSddlOf(HANDLE h, SE_OBJECT_TYPE type)
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    if (GetSecurityInfo(h, type, DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr,
                        &sd) != ERROR_SUCCESS)
        return L"?";
    std::wstring s = ToSddl(sd, DACL_SECURITY_INFORMATION);
    LocalFree(sd);
    return s;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// The descriptors
// ---------------------------------------------------------------------------------------------------------------------

TEST_CASE("hook security: the folder descriptors, exactly") {
    const SECURITY_INFORMATION si = OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DwmHookSd ro, rw;
    REQUIRE(DwmHookFolderSd(ro, DwmHookFolderKind::ReadOnlyForDwm, DwmHookSidAdministrators()));
    REQUIRE(DwmHookFolderSd(rw, DwmHookFolderKind::WritableByDwm, DwmHookSidAdministrators()));
    // Owner Administrators; protected; SYSTEM + Administrators full; the Window Manager GROUP read+execute (root,
    // luts\) or modify (hook\); all inherited by what is created inside; nothing for anyone else.
    CHECK(N(ToSddl(ro.Descriptor(), si)) ==
          N(Normal(L"O:BAD:P(A;OICI;0x1f01ff;;;SY)(A;OICI;0x1f01ff;;;BA)(A;OICI;0x1200a9;;;S-1-5-90-0)", si)));
    CHECK(N(ToSddl(rw.Descriptor(), si)) ==
          N(Normal(L"O:BAD:P(A;OICI;0x1f01ff;;;SY)(A;OICI;0x1f01ff;;;BA)(A;OICI;0x1301bf;;;S-1-5-90-0)", si)));
    for (const std::wstring& s : { ToSddl(ro.Descriptor(), si), ToSddl(rw.Descriptor(), si) }) {
        CHECK(s.find(L";BU)") == std::wstring::npos);   // Users
        CHECK(s.find(L";AU)") == std::wstring::npos);   // Authenticated Users
        CHECK(s.find(L";WD)") == std::wstring::npos);   // Everyone
        CHECK(s.find(L";CO)") == std::wstring::npos);   // CREATOR OWNER
        CHECK(s.find(L"S-1-5-90-0-") == std::wstring::npos);   // never one session's DWM-n account
        CHECK(s.find(L";GA;") == std::wstring::npos);   // no generic rights (the kernel would split them)
    }
}

TEST_CASE("hook security: the named objects' descriptors, exactly") {
    const SECURITY_INFORMATION si = DACL_SECURITY_INFORMATION;
    struct Want { DwmHookObjectKind kind; const wchar_t* sddl; };
    const Want wants[] = {
        { DwmHookObjectKind::SectionHostWritesDllReads, L"D:P(A;;0xf001f;;;SY)(A;;0xf001f;;;BA)(A;;0x5;;;S-1-5-90-0)" },
        { DwmHookObjectKind::SectionShared,             L"D:P(A;;0xf001f;;;SY)(A;;0xf001f;;;BA)(A;;0x7;;;S-1-5-90-0)" },
        { DwmHookObjectKind::HostAliveMutex,            L"D:P(A;;0x1f0001;;;SY)(A;;0x1f0001;;;BA)(A;;0x100001;;;S-1-5-90-0)" },
        { DwmHookObjectKind::EventDllSignals,           L"D:P(A;;0x1f0003;;;SY)(A;;0x1f0003;;;BA)(A;;0x2;;;S-1-5-90-0)" },
        { DwmHookObjectKind::EventDllOwns,              L"D:P(A;;0x1f0003;;;SY)(A;;0x1f0003;;;S-1-5-90-0)(A;;0x120000;;;BA)" },
    };
    for (const Want& w : wants) {
        DwmHookSd sd;
        REQUIRE(DwmHookObjectSd(sd, w.kind));
        CHECK(N(ToSddl(sd.Descriptor(), si)) == N(Normal(w.sddl, si)));
    }
    // What each side may do, in the masks themselves:
    CHECK((kDwmHookSectionRead & 0x2) == 0);           // the config: the DLL cannot write it (no SECTION_MAP_WRITE)
    CHECK((kDwmHookMutexWait & WRITE_DAC) == 0);       // the DLL waits on the host mutex, nothing more
    CHECK(kDwmHookEventSignal == EVENT_MODIFY_STATE);  // the DLL signals the host's events, cannot wait on them
    CHECK((kDwmHookEventObserve & EVENT_MODIFY_STATE) == 0);   // the host cannot fake the DLL's heartbeat
}

TEST_CASE("hook security: the kernel takes each descriptor as built, and an unprivileged opener gets nothing") {
    // Unnamed / test-named objects only: never the product's names.
    for (DwmHookObjectKind kind : { DwmHookObjectKind::EventDllSignals, DwmHookObjectKind::EventDllOwns }) {
        DwmHookSd sd;
        REQUIRE(DwmHookObjectSd(sd, kind));
        const std::wstring name = L"Local\\DesktopLUT_test_hooksec_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                  std::to_wstring((int)kind);
        HANDLE h = CreateEventW(sd.Attributes(), FALSE, FALSE, name.c_str());
        REQUIRE(h != nullptr);
        CHECK(N(DaclSddlOf(h, SE_KERNEL_OBJECT)) == N(ToSddl(sd.Descriptor(), DACL_SECURITY_INFORMATION)));
        // The creator's own handle owner check: this test's user is no trusted owner (not SYSTEM / BA / DWM).
        CHECK_FALSE(DwmHookHandleOwnerTrusted(h));
        if (!ProcessElevated()) {   // elevated, Administrators is granted: nothing to show then
            HANDLE again = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
            CHECK(again == nullptr);
            CHECK(GetLastError() == ERROR_ACCESS_DENIED);
            if (again) CloseHandle(again);
        }
        CloseHandle(h);
    }
    {
        DwmHookSd sd;
        REQUIRE(DwmHookObjectSd(sd, DwmHookObjectKind::HostAliveMutex));
        const std::wstring name = L"Local\\DesktopLUT_test_hookmutex_" + std::to_wstring(GetCurrentProcessId());
        HANDLE m = CreateMutexW(sd.Attributes(), TRUE, name.c_str());
        REQUIRE(m != nullptr);
        if (!ProcessElevated()) {   // nobody but the Window Manager group (and SYSTEM / BA) may wait on it
            HANDLE again = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
            CHECK(again == nullptr);
            if (again) CloseHandle(again);
        }
        ReleaseMutex(m);
        CloseHandle(m);
    }
    {
        DwmHookSd sd;
        REQUIRE(DwmHookObjectSd(sd, DwmHookObjectKind::SectionHostWritesDllReads));
        HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, sd.Attributes(), PAGE_READWRITE, 0, 4096, nullptr);
        REQUIRE(s != nullptr);
        CHECK(N(DaclSddlOf(s, SE_KERNEL_OBJECT)) == N(ToSddl(sd.Descriptor(), DACL_SECURITY_INFORMATION)));
        CloseHandle(s);
    }
}

TEST_CASE("hook security: whose objects are trusted") {
    std::vector<BYTE> k;
    CHECK(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-18", k)));
    CHECK(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-32-544", k)));
    CHECK(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-90-0", k)));      // the Window Manager group
    CHECK(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-90-0-1", k)));    // DWM-1
    CHECK(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-90-0-7", k)));    // another session's DWM
    CHECK_FALSE(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-32-545", k)));   // Users
    CHECK_FALSE(DwmHookTrustedObjectOwner(SidOf(L"S-1-1-0", k)));        // Everyone
    CHECK_FALSE(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-11", k)));       // Authenticated Users
    CHECK_FALSE(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-90", k)));       // not an account of that authority
    CHECK_FALSE(DwmHookTrustedObjectOwner(SidOf(L"S-1-5-21-1-2-3-1001", k)));   // a user
    CHECK_FALSE(DwmHookTrustedObjectOwner(SidOf(L"S-1-16-12288", k)));   // a label, not an account
    CHECK_FALSE(DwmHookTrustedObjectOwner(nullptr));
    const std::vector<BYTE> me = CurrentUserSid();
    REQUIRE_FALSE(me.empty());
    CHECK_FALSE(DwmHookTrustedObjectOwner(me.data()));
    // The folder: SYSTEM and Administrators only (dwm.exe may write in hook\, never own a folder of ours).
    CHECK(DwmHookTrustedFolderOwner(SidOf(L"S-1-5-18", k)));
    CHECK(DwmHookTrustedFolderOwner(SidOf(L"S-1-5-32-544", k)));
    CHECK_FALSE(DwmHookTrustedFolderOwner(SidOf(L"S-1-5-90-0-1", k)));
    CHECK_FALSE(DwmHookTrustedFolderOwner(me.data()));
    const HookFolderPolicy product = HookFolderPolicy::Product();
    CHECK(product.OwnerTrusted(SidOf(L"S-1-5-32-544", k)));
    CHECK(product.OwnerTrusted(SidOf(L"S-1-5-18", k)));
    CHECK_FALSE(product.OwnerTrusted((PSID)me.data()));
    CHECK(product.extra.empty());   // no extra principal in the product
}

// ---------------------------------------------------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------------------------------------------------

TEST_CASE("hook paths: one layout for the host and the DLL") {
    const HookFolderLayout l = HookFolderLayoutUnder(L"C:\\ProgramData\\");
    CHECK(N(l.parent) == "C:\\ProgramData");
    CHECK(N(l.root) == "C:\\ProgramData\\DesktopLUT");
    CHECK(N(l.dll) == "C:\\ProgramData\\DesktopLUT\\DwmHook.dll");
    CHECK(N(l.luts) == "C:\\ProgramData\\DesktopLUT\\luts");
    CHECK(N(l.hook) == "C:\\ProgramData\\DesktopLUT\\hook");
    CHECK(N(l.InHook(L"DesktopLUT_dwmhook.log")) == "C:\\ProgramData\\DesktopLUT\\hook\\DesktopLUT_dwmhook.log");
    CHECK(HookFolderPathProblem(l).empty());
    CHECK_FALSE(HookFolderPathProblem(HookFolderLayoutUnder(L"C:\\Programmdat\u00e9n")).empty());   // not ASCII
    CHECK_FALSE(HookFolderPathProblem(HookFolderLayoutUnder(std::wstring(240, L'a'))).empty());     // too long
    CHECK_FALSE(HookFolderPathProblem(HookFolderLayoutUnder(L"")).empty());

    // The DLL's side: from the module path the host's LoadLibraryW gave it, the same three folders.
    DwmHookDllDirs d;
    REQUIRE(DwmHookDllDirsFromModulePath("C:\\ProgramData\\DesktopLUT\\DwmHook.dll", &d));
    CHECK(std::string(d.root) == N(l.root));
    CHECK(std::string(d.stage) == N(l.luts));
    CHECK(std::string(d.write) == N(l.hook));
    char p[260];
    REQUIRE(DwmHookJoinA(p, sizeof(p), d.write, DWM_HOOK_LOG_FILE_A));
    CHECK(std::string(p) == N(l.InHook(DWM_HOOK_LOG_FILE_W)));
    REQUIRE(DwmHookJoinA(p, sizeof(p), d.stage, DWM_HOOK_MONITORS_FILE_A));
    CHECK(std::string(p) == "C:\\ProgramData\\DesktopLUT\\luts\\monitors.dat");
    REQUIRE(DwmHookJoinA(p, sizeof(p), d.root, DWM_HOOK_LEVEL_FLAG_A));
    CHECK(std::string(p) == "C:\\ProgramData\\DesktopLUT\\DesktopLUT_HookLevel.flag");
    CHECK_FALSE(DwmHookDllDirsFromModulePath("DwmHook.dll", &d));   // no folder: nothing to read or write
    CHECK(d.root[0] == '\0');
    CHECK_FALSE(DwmHookJoinA(p, sizeof(p), "", "x"));               // an unknown folder joins to nothing
    CHECK(p[0] == '\0');
    char tiny[8];
    CHECK_FALSE(DwmHookJoinA(tiny, sizeof(tiny), "C:\\long", "name"));
    CHECK(tiny[0] == '\0');

    // Old %SystemRoot%\Temp names of ours
    CHECK(DwmHookLegacyTempName(L"DesktopLUT_luts"));
    CHECK(DwmHookLegacyTempName(L"DesktopLUT_dwmhook.log"));
    CHECK(DwmHookLegacyTempName(L"desktoplut_hook_routing_12.dat"));
    CHECK_FALSE(DwmHookLegacyTempName(L"DesktopLUT_"));
    CHECK_FALSE(DwmHookLegacyTempName(L"DwmHook.dll"));   // judged by its content, elsewhere
    CHECK_FALSE(DwmHookLegacyTempName(L"other.log"));
    CHECK_FALSE(DwmHookLegacyTempName(L"DesktopLUT_x\\..\\y"));
}

// ---------------------------------------------------------------------------------------------------------------------
// The folder: made with its descriptor, checked, refused when it is not as we make it
// ---------------------------------------------------------------------------------------------------------------------

TEST_CASE("hook folder: created with its descriptor in one call, checked, held against renaming") {
    TempTree t;
    const HookFolderPolicy policy = TestPolicy();
    HookDir parent;
    REQUIRE(OpenPlainDirectory(t.path, parent) == 0);
    HookDir root;
    bool created = false;
    CHECK(N(OpenHookFolderAt(parent.get(), DWM_HOOK_DIR_NAME_W, DwmHookFolderKind::ReadOnlyForDwm, policy, true, root,
                             &created)) == "");
    CHECK(created);
    REQUIRE(root.valid());
    // the folder on disk carries exactly the descriptor (owner = this user here, Administrators in the product)
    DwmHookSd want;
    REQUIRE(DwmHookFolderSd(want, DwmHookFolderKind::ReadOnlyForDwm, nullptr, (PSID)policy.extra.data()));
    CHECK(N(DaclSddlOf(root.get(), SE_FILE_OBJECT)) == N(ToSddl(want.Descriptor(), DACL_SECURITY_INFORMATION)));
    // held: it cannot be renamed away (and so nothing can be put in its place) while in use
    CHECK_FALSE(MoveFileW((t / DWM_HOOK_DIR_NAME_W).c_str(), (t / L"moved").c_str()));
    // opened again: the same folder, not created, still valid
    HookDir again;
    CHECK(N(OpenHookFolderAt(parent.get(), DWM_HOOK_DIR_NAME_W, DwmHookFolderKind::ReadOnlyForDwm, policy, true, again,
                             &created)) == "");
    CHECK_FALSE(created);
    // hook\ beneath it, the writable kind
    HookDir hook;
    CHECK(N(OpenHookFolderAt(root.get(), DWM_HOOK_WRITE_SUBDIR_W, DwmHookFolderKind::WritableByDwm, policy, true, hook)) == "");
    // the read-only kind's check refuses the writable folder and vice versa (exact access lists)
    CHECK_FALSE(ValidateHookFolder(hook.get(), DwmHookFolderKind::ReadOnlyForDwm, policy).empty());
    CHECK_FALSE(ValidateHookFolder(root.get(), DwmHookFolderKind::WritableByDwm, policy).empty());
    // the product's policy refuses this very folder: its owner is a user, not Administrators / SYSTEM
    const std::wstring why = ValidateHookFolder(root.get(), DwmHookFolderKind::ReadOnlyForDwm, HookFolderPolicy::Product());
    CHECK(why.find(L"owned by") != std::wstring::npos);
    // not created when told not to
    HookDir none;
    CHECK(N(OpenHookFolderAt(parent.get(), L"absent", DwmHookFolderKind::ReadOnlyForDwm, policy, false, none)) == "not found");
    CHECK_FALSE(Exists(t / L"absent"));
}

TEST_CASE("hook folder: the whole layout through OpenHookFolder") {
    TempTree t;
    const HookFolderPolicy policy = TestPolicy();
    const HookFolderLayout layout = HookFolderLayoutUnder(t.path);
    if (!HookFolderPathProblem(layout).empty()) return;   // a %TEMP% that is not plain ASCII: the product would refuse too
    HookFolder f;
    bool notFound = false;
    CHECK_FALSE(OpenHookFolder(layout, policy, false, f, &notFound).empty());
    CHECK(notFound);
    CHECK(N(OpenHookFolder(layout, policy, true, f)) == "");
    CHECK(Exists(layout.root));
    CHECK(Exists(layout.hook));
    HookFolder g;
    CHECK(N(OpenHookFolder(layout, policy, false, g)) == "");
}

TEST_CASE("hook folder: refused when it is not as DesktopLUT makes it") {
    const HookFolderPolicy policy = TestPolicy();

    SUBCASE("an extra entry in its access list") {
        TempTree t;
        HookDir parent, root;
        REQUIRE(OpenPlainDirectory(t.path, parent) == 0);
        REQUIRE(OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy, true, root).empty());
        root.Close();
        // add Users:(R) — the owner (this user) may edit its DACL
        PSECURITY_DESCRIPTOR sd = nullptr;
        PACL dacl = nullptr;
        REQUIRE(GetNamedSecurityInfoW((t / L"DesktopLUT").c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                      nullptr, &dacl, nullptr, &sd) == ERROR_SUCCESS);
        EXPLICIT_ACCESSW ea = {};
        std::vector<BYTE> k;
        ea.grfAccessPermissions = FILE_GENERIC_READ;
        ea.grfAccessMode = GRANT_ACCESS;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.ptstrName = (LPWSTR)SidOf(L"S-1-5-32-545", k);
        PACL wider = nullptr;
        REQUIRE(SetEntriesInAclW(1, &ea, dacl, &wider) == ERROR_SUCCESS);
        REQUIRE(SetNamedSecurityInfoW((LPWSTR)(t / L"DesktopLUT").c_str(), SE_FILE_OBJECT,
                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                      wider, nullptr) == ERROR_SUCCESS);
        LocalFree(wider);
        LocalFree(sd);
        const std::wstring why = OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy,
                                                  true, root);
        CHECK(why.find(L"entries") != std::wstring::npos);
        CHECK_FALSE(root.valid());   // never handed out
    }
    SUBCASE("an access list that inherits from its parent") {
        TempTree t;
        HookDir parent, root;
        REQUIRE(OpenPlainDirectory(t.path, parent) == 0);
        REQUIRE(OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy, true, root).empty());
        root.Close();
        DwmHookSd same;
        REQUIRE(DwmHookFolderSd(same, DwmHookFolderKind::ReadOnlyForDwm, nullptr, (PSID)policy.extra.data()));
        REQUIRE(SetNamedSecurityInfoW((LPWSTR)(t / L"DesktopLUT").c_str(), SE_FILE_OBJECT,
                                      DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                      (PACL)same.acl, nullptr) == ERROR_SUCCESS);
        CHECK_FALSE(OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy, true, root).empty());
    }
    SUBCASE("a plain folder someone made first") {
        TempTree t;
        REQUIRE(CreateDirectoryW((t / L"DesktopLUT").c_str(), nullptr));
        HookDir parent, root;
        REQUIRE(OpenPlainDirectory(t.path, parent) == 0);
        const std::wstring why = OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy,
                                                  true, root);
        CHECK_FALSE(why.empty());
        CHECK_FALSE(root.valid());
    }
    SUBCASE("a file where the folder should be") {
        TempTree t;
        REQUIRE(WriteText(t / L"DesktopLUT", "x"));
        HookDir parent, root;
        REQUIRE(OpenPlainDirectory(t.path, parent) == 0);
        CHECK(N(OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy, true, root)) ==
              "a file is in its place");
    }
    SUBCASE("a junction where the folder should be: refused, its target untouched") {
        TempTree t, elsewhere;
        REQUIRE(MakeJunction(t / L"DesktopLUT", elsewhere.path));
        HookDir parent, root;
        REQUIRE(OpenPlainDirectory(t.path, parent) == 0);
        const std::wstring why = OpenHookFolderAt(parent.get(), L"DesktopLUT", DwmHookFolderKind::ReadOnlyForDwm, policy,
                                                  true, root);
        CHECK(why.find(L"link") != std::wstring::npos);
        std::vector<std::wstring> inTarget;
        HookDir target;
        REQUIRE(OpenPlainDirectory(elsewhere.path, target) == 0);
        REQUIRE(ListChildrenAt(target.get(), inTarget));
        CHECK(inTarget.empty());
        // and the parent itself is never taken through a link
        HookDir viaLink;
        CHECK(OpenPlainDirectory(t / L"DesktopLUT", viaLink) == ERROR_DIRECTORY);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Handle-relative operations and the tree delete
// ---------------------------------------------------------------------------------------------------------------------

TEST_CASE("hook folder: files by handle, single names only") {
    TempTree t;
    HookDir d;
    REQUIRE(OpenPlainDirectory(t.path, d) == 0);
    CHECK(WriteNewChildAt(d.get(), L"a.txt", "hello", 5) == 0);
    CHECK(WriteNewChildAt(d.get(), L"a.txt", "again", 5) == ERROR_ALREADY_EXISTS);   // never overwritten by a create
    for (const wchar_t* bad : { L"", L".", L"..", L"..\\x", L"sub\\a.txt", L"c:x", L"a/b" }) {
        HANDLE h = INVALID_HANDLE_VALUE;
        CHECK(OpenChildAt(d.get(), bad, GENERIC_READ, FILE_SHARE_READ, kNtFileOpen, 0, h) == ERROR_INVALID_NAME);
    }
    std::vector<std::wstring> names;
    REQUIRE(ListChildrenAt(d.get(), names));
    REQUIRE(names.size() == 1);
    CHECK(N(names[0]) == "a.txt");
    CHECK(DeleteChildAt(d.get(), L"a.txt") == 0);
    CHECK(DeleteChildAt(d.get(), L"a.txt") == ERROR_FILE_NOT_FOUND);
    CHECK_FALSE(Exists(t / L"a.txt"));
}

TEST_CASE("hook folder: the tree delete never follows a link out of the tree") {
    TempTree t, outside;
    REQUIRE(WriteText(outside / L"sentinel.txt", "keep me"));
    REQUIRE(CreateDirectoryW((t / L"tree").c_str(), nullptr));
    REQUIRE(CreateDirectoryW((t / L"tree\\sub").c_str(), nullptr));
    REQUIRE(WriteText(t / L"tree\\sub\\f.cube", "x"));
    REQUIRE(WriteText(t / L"tree\\ro.txt", "x"));
    REQUIRE(SetFileAttributesW((t / L"tree\\ro.txt").c_str(), FILE_ATTRIBUTE_READONLY));
    REQUIRE(MakeJunction(t / L"tree\\sub\\link", outside.path));
    CHECK(DeleteTreeByPath(t / L"tree") == 0);
    CHECK_FALSE(Exists(t / L"tree"));
    CHECK(Exists(outside / L"sentinel.txt"));   // the junction went, never what it pointed at
    CHECK(DeleteTreeByPath(t / L"tree") == ERROR_FILE_NOT_FOUND);
    // a junction given as the path itself: the link goes, the target stays
    REQUIRE(MakeJunction(t / L"j", outside.path));
    CHECK(DeleteTreeByPath(t / L"j") == 0);
    CHECK_FALSE(Exists(t / L"j"));
    CHECK(Exists(outside / L"sentinel.txt"));
}

TEST_CASE("hook folder: what an older version left in %SystemRoot%\\Temp (a fake one) goes, nothing else") {
    TempTree temp, outside;
    REQUIRE(WriteText(outside / L"sentinel.txt", "keep me"));
    REQUIRE(CreateDirectoryW((temp / L"DesktopLUT_luts").c_str(), nullptr));
    REQUIRE(CreateDirectoryW((temp / L"DesktopLUT_luts\\fald").c_str(), nullptr));
    REQUIRE(WriteText(temp / L"DesktopLUT_luts\\0_0.cube", "x"));
    REQUIRE(WriteText(temp / L"DesktopLUT_luts\\fald\\0_0.bin", "x"));
    REQUIRE(WriteText(temp / L"DesktopLUT_dwmhook.log", "log"));
    REQUIRE(WriteText(temp / L"DesktopLUT_hook_routing_1234.dat", "DesktopLUT-hook-routing 1"));
    REQUIRE(WriteText(temp / L"DesktopLUT_HookLevel.flag", "4ode"));
    REQUIRE(WriteText(temp / L"DwmHook.dll", "MZ...DesktopLUT_dwmhook.log..."));   // ours: carries our log's name
    REQUIRE(WriteText(temp / L"other_app.log", "not ours"));
    REQUIRE(MakeJunction(temp / L"DesktopLUT_planted", outside.path));      // a link a user planted in our namespace

    std::vector<std::wstring> found = LegacyHookTempEntries(temp.path);
    CHECK(found.size() == 6);   // luts, log, routing, flag, the DLL, the planted link
    for (const std::wstring& f : found) CHECK(N(f).find("other_app") == std::string::npos);
    std::vector<std::wstring> failed;
    CHECK(CleanLegacyHookTemp(temp.path + L"\\", &failed) == 0);
    CHECK(failed.empty());
    std::vector<std::wstring> left;
    HookDir d;
    REQUIRE(OpenPlainDirectory(temp.path, d) == 0);
    REQUIRE(ListChildrenAt(d.get(), left));
    REQUIRE(left.size() == 1);
    CHECK(N(left[0]) == "other_app.log");
    CHECK(Exists(outside / L"sentinel.txt"));

    // a DwmHook.dll that is not ours stays
    REQUIRE(WriteText(temp / L"DwmHook.dll", "MZ someone else's library"));
    CHECK(LegacyHookTempEntries(temp.path).empty());
    CHECK(CleanLegacyHookTemp(temp.path) == 0);
    CHECK(Exists(temp / L"DwmHook.dll"));
    std::vector<char> ours = { 'x', 'D', 'e', 's', 'k', 't', 'o', 'p', 'L', 'U', 'T', '_', 'd', 'w', 'm', 'h', 'o', 'o', 'k',
                               '.', 'l', 'o', 'g' };
    CHECK(StagedDllBytesAreOurs(ours));
    CHECK_FALSE(StagedDllBytesAreOurs(std::vector<char>{ 'M', 'Z' }));
}
