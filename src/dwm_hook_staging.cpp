// DesktopLUT - dwm_hook_staging.cpp
// The hook folder and the race-safe file operations (dwm_hook_staging.h).

#include "dwm_hook_staging.h"

#include <winternl.h>
#include <aclapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <algorithm>
#include <cstring>
#include <cwchar>

#pragma comment(lib, "ntdll.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif
#ifndef FILE_CREATE
#define FILE_CREATE 0x00000002
#endif
#ifndef FILE_OPEN_IF
#define FILE_OPEN_IF 0x00000003
#endif
#ifndef FILE_DIRECTORY_FILE
#define FILE_DIRECTORY_FILE 0x00000001
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef FILE_OPEN_FOR_BACKUP_INTENT
#define FILE_OPEN_FOR_BACKUP_INTENT 0x00004000
#endif
#ifndef FILE_CREATED
#define FILE_CREATED 0x00000002
#endif
#ifndef OBJ_CASE_INSENSITIVE
#define OBJ_CASE_INSENSITIVE 0x00000040
#endif

namespace {

std::vector<BYTE> SidBytes(PSID sid)
{
    std::vector<BYTE> b;
    if (!sid || !IsValidSid(sid)) return b;
    b.resize(GetLengthSid(sid));
    CopySid((DWORD)b.size(), b.data(), sid);
    return b;
}

bool NameIsOneComponent(const std::wstring& name)
{
    if (name.empty() || name == L"." || name == L"..") return false;
    return name.find_first_of(L"\\/:") == std::wstring::npos && name.find(L'\0') == std::wstring::npos;
}

std::wstring SidText(PSID sid)
{
    LPWSTR s = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &s) || !s) return L"(unreadable)";
    std::wstring out(s);
    LocalFree(s);
    return out;
}

std::wstring Win32Text(DWORD e)
{
    return L"error " + std::to_wstring(e);
}

// FILE_DISPOSITION_INFO_EX (Windows 10 1709+): POSIX semantics take the name out of the folder at once, so the
// parent can go right after its children; IGNORE_READONLY spares a separate attribute write.
struct DispositionEx { DWORD flags; };
constexpr DWORD kDispDelete = 0x1, kDispPosix = 0x2, kDispIgnoreReadOnly = 0x10;
constexpr FILE_INFO_BY_HANDLE_CLASS kFileDispositionInfoEx = (FILE_INFO_BY_HANDLE_CLASS)21;

DWORD DeleteByHandle(HANDLE h)
{
    DispositionEx ex{ kDispDelete | kDispPosix | kDispIgnoreReadOnly };
    if (SetFileInformationByHandle(h, kFileDispositionInfoEx, &ex, sizeof(ex))) return 0;
    DWORD e = GetLastError();
    if (e != ERROR_INVALID_PARAMETER && e != ERROR_NOT_SUPPORTED && e != ERROR_INVALID_FUNCTION) {
        if (e != ERROR_ACCESS_DENIED) return e;
    }
    // Older Windows / other file systems: clear read-only (when we may), then the classic disposition.
    FILE_BASIC_INFO bi = {};
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi)) && (bi.FileAttributes & FILE_ATTRIBUTE_READONLY)) {
        bi.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;
        if (bi.FileAttributes == 0) bi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof(bi));
    }
    FILE_DISPOSITION_INFO di = { TRUE };
    if (SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof(di))) return 0;
    return GetLastError();
}

DWORD DeleteChildAtDepth(HANDLE dir, const std::wstring& name, int depth);

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Policy, layout
// ---------------------------------------------------------------------------------------------------------------------

HookFolderPolicy HookFolderPolicy::Product()
{
    HookFolderPolicy p;
    p.trustedOwners.push_back(SidBytes(DwmHookSidAdministrators()));
    p.trustedOwners.push_back(SidBytes(DwmHookSidSystem()));
    p.createOwner = SidBytes(DwmHookSidAdministrators());
    return p;
}

bool HookFolderPolicy::OwnerTrusted(PSID owner) const
{
    if (!owner || !IsValidSid(owner)) return false;
    for (const auto& t : trustedOwners)
        if (!t.empty() && EqualSid(owner, (PSID)t.data())) return true;
    return false;
}

HookFolderLayout HookFolderLayoutUnder(const std::wstring& parent)
{
    HookFolderLayout l;
    l.parent = parent;
    while (!l.parent.empty() && (l.parent.back() == L'\\' || l.parent.back() == L'/')) l.parent.pop_back();
    if (l.parent.empty()) return l;
    l.root = l.parent + L"\\" + DWM_HOOK_DIR_NAME_W;
    l.dll = l.root + L"\\" + DWM_HOOK_DLL_NAME_W;
    l.luts = l.root + L"\\" + DWM_HOOK_STAGE_SUBDIR_W;
    l.hook = l.root + L"\\" + DWM_HOOK_WRITE_SUBDIR_W;
    return l;
}

std::wstring ProgramDataFolder()
{
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

std::wstring HookFolderPathProblem(const HookFolderLayout& layout)
{
    if (layout.root.empty()) return L"the ProgramData folder is unknown";
    for (wchar_t c : layout.root)
        if (c < 0x20 || c > 0x7E) return L"its path is not plain ASCII (" + layout.root + L")";
    // the DLL's longest path: hook\DesktopLUT_hook_routing_<10 digits>.dat in a 260-char buffer
    if (layout.root.size() + 48 >= 260) return L"its path is too long (" + layout.root + L")";
    return {};
}

// ---------------------------------------------------------------------------------------------------------------------
// Handle-relative file operations
// ---------------------------------------------------------------------------------------------------------------------

DWORD OpenPlainDirectory(const std::wstring& path, HookDir& out)
{
    out.Close();
    HANDLE h = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    FILE_ATTRIBUTE_TAG_INFO tag = {};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
        const DWORD e = GetLastError();
        CloseHandle(h);
        return e;
    }
    if (!(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        CloseHandle(h);
        return ERROR_DIRECTORY;
    }
    out.reset(h);
    return 0;
}

DWORD OpenChildAt(HANDLE dir, const std::wstring& name, ACCESS_MASK access, ULONG share, ULONG disposition, ULONG options,
                  HANDLE& out, ULONG_PTR* information, PSECURITY_DESCRIPTOR sd)
{
    out = INVALID_HANDLE_VALUE;
    if (information) *information = 0;
    if (!dir || dir == INVALID_HANDLE_VALUE) return ERROR_INVALID_HANDLE;
    if (!NameIsOneComponent(name) || name.size() > 255) return ERROR_INVALID_NAME;
    UNICODE_STRING us;
    us.Buffer = const_cast<PWSTR>(name.c_str());
    us.Length = (USHORT)(name.size() * sizeof(wchar_t));
    us.MaximumLength = us.Length;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, dir, sd);
    IO_STATUS_BLOCK io = {};
    HANDLE h = nullptr;
    const NTSTATUS st = NtCreateFile(&h, access | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, share, disposition,
                                     options | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, nullptr, 0);
    if (st < 0) return RtlNtStatusToDosError(st);
    out = h;
    if (information) *information = io.Information;
    return 0;
}

DWORD WriteNewChildAt(HANDLE dir, const std::wstring& name, const void* data, size_t size)
{
    HANDLE f = INVALID_HANDLE_VALUE;
    DWORD e = OpenChildAt(dir, name, GENERIC_WRITE | DELETE, 0, FILE_CREATE, FILE_NON_DIRECTORY_FILE, f);
    if (e) return e;
    const BYTE* p = static_cast<const BYTE*>(data);
    size_t left = size;
    while (left > 0) {
        const DWORD chunk = (DWORD)(std::min)(left, (size_t)(1u << 24));
        DWORD wrote = 0;
        if (!WriteFile(f, p, chunk, &wrote, nullptr) || wrote != chunk) {
            e = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
            break;
        }
        p += chunk;
        left -= chunk;
    }
    if (e) DeleteByHandle(f);   // never leave a half-written file behind
    CloseHandle(f);
    return e;
}

bool ListChildrenAt(HANDLE dir, std::vector<std::wstring>& names, std::vector<DWORD>* attributes)
{
    names.clear();
    if (attributes) attributes->clear();
    alignas(8) BYTE buf[16 * 1024];
    FILE_INFO_BY_HANDLE_CLASS cls = FileFullDirectoryRestartInfo;
    for (;;) {
        if (!GetFileInformationByHandleEx(dir, cls, buf, sizeof(buf))) {
            const DWORD e = GetLastError();
            return e == ERROR_NO_MORE_FILES;
        }
        cls = FileFullDirectoryInfo;
        const BYTE* p = buf;
        for (;;) {
            const FILE_FULL_DIR_INFO* fi = reinterpret_cast<const FILE_FULL_DIR_INFO*>(p);
            std::wstring n(fi->FileName, fi->FileNameLength / sizeof(wchar_t));
            if (n != L"." && n != L"..") {
                names.push_back(n);
                if (attributes) attributes->push_back(fi->FileAttributes);
            }
            if (fi->NextEntryOffset == 0) break;
            p += fi->NextEntryOffset;
        }
    }
}

namespace {

DWORD DeleteChildAtDepth(HANDLE dir, const std::wstring& name, int depth)
{
    if (depth > 64) return ERROR_DIRECTORY_NOT_SUPPORTED;   // a tree this deep is not ours
    HANDLE h = INVALID_HANDLE_VALUE;
    const ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    DWORD e = OpenChildAt(dir, name, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_LIST_DIRECTORY, share,
                          FILE_OPEN, FILE_OPEN_FOR_BACKUP_INTENT, h);
    if (e == ERROR_ACCESS_DENIED)   // a file we may delete but not read: no listing needed for a file
        e = OpenChildAt(dir, name, DELETE | FILE_READ_ATTRIBUTES, share, FILE_OPEN, FILE_OPEN_FOR_BACKUP_INTENT, h);
    if (e) return (e == ERROR_PATH_NOT_FOUND) ? ERROR_FILE_NOT_FOUND : e;
    FILE_ATTRIBUTE_TAG_INFO tag = {};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
        e = GetLastError();
        CloseHandle(h);
        return e;
    }
    // A reparse point (junction, symbolic link, anything) is deleted itself: never entered, never followed.
    if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::vector<std::wstring> children;
        if (!ListChildrenAt(h, children)) {
            e = GetLastError() ? GetLastError() : ERROR_ACCESS_DENIED;
            CloseHandle(h);
            return e;
        }
        for (const std::wstring& c : children) {
            const DWORD ce = DeleteChildAtDepth(h, c, depth + 1);
            if (ce && ce != ERROR_FILE_NOT_FOUND) e = ce;
        }
        if (e) { CloseHandle(h); return e; }
    }
    e = DeleteByHandle(h);
    CloseHandle(h);
    return e;
}

}  // namespace

DWORD DeleteChildAt(HANDLE dir, const std::wstring& name)
{
    return DeleteChildAtDepth(dir, name, 0);
}

DWORD DeleteTreeByPath(const std::wstring& path)
{
    std::wstring p = path;
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    const size_t slash = p.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0 || slash + 1 >= p.size()) return ERROR_INVALID_NAME;
    std::wstring parent = p.substr(0, slash);
    if (parent.size() == 2 && parent[1] == L':') parent += L"\\";   // "C:" -> "C:\"
    HookDir d;
    DWORD e = OpenPlainDirectory(parent, d);
    if (e) return (e == ERROR_PATH_NOT_FOUND) ? ERROR_FILE_NOT_FOUND : e;
    return DeleteChildAt(d.get(), p.substr(slash + 1));
}

// ---------------------------------------------------------------------------------------------------------------------
// The hook folder
// ---------------------------------------------------------------------------------------------------------------------

std::wstring ValidateHookFolder(HANDLE dir, DwmHookFolderKind kind, const HookFolderPolicy& policy)
{
    FILE_ATTRIBUTE_TAG_INFO tag = {};
    if (!GetFileInformationByHandleEx(dir, FileAttributeTagInfo, &tag, sizeof(tag)))
        return L"its attributes cannot be read (" + Win32Text(GetLastError()) + L")";
    if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return L"it is a link (reparse point), not a folder";
    if (!(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return L"it is a file, not a folder";

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD gs = GetSecurityInfo(dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                     &owner, nullptr, &dacl, nullptr, &sd);
    if (gs != ERROR_SUCCESS) return L"its permissions cannot be read (" + Win32Text(gs) + L")";
    std::wstring why;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD rev = 0;
    if (!policy.OwnerTrusted(owner)) {
        why = L"it is owned by " + SidText(owner) + L", not by Administrators or SYSTEM";
    } else if (!GetSecurityDescriptorControl(sd, &control, &rev) || !(control & SE_DACL_PRESENT) || !dacl) {
        why = L"it has no access list (everyone has full control)";
    } else if (!(control & SE_DACL_PROTECTED)) {
        why = L"its access list inherits from its parent";
    } else {
        DwmHookSd expected;
        PSID extra = policy.extra.empty() ? nullptr : (PSID)policy.extra.data();
        if (!DwmHookFolderSd(expected, kind, nullptr, extra)) {
            why = L"the expected access list cannot be built";
        } else {
            const ACL* want = (const ACL*)expected.acl;
            if (dacl->AceCount != want->AceCount) {
                why = L"its access list has " + std::to_wstring(dacl->AceCount) + L" entries, not " +
                      std::to_wstring(want->AceCount);
            } else {
                for (DWORD i = 0; i < want->AceCount && why.empty(); i++) {
                    void* a = nullptr;
                    void* b = nullptr;
                    if (!GetAce(dacl, i, &a) || !GetAce((PACL)want, i, &b)) { why = L"its access list cannot be read"; break; }
                    const ACE_HEADER* ha = (const ACE_HEADER*)a;
                    const ACE_HEADER* hb = (const ACE_HEADER*)b;
                    if (ha->AceType != ACCESS_ALLOWED_ACE_TYPE || ha->AceType != hb->AceType || ha->AceFlags != hb->AceFlags) {
                        why = L"entry " + std::to_wstring(i + 1) + L" of its access list differs";
                        break;
                    }
                    const ACCESS_ALLOWED_ACE* xa = (const ACCESS_ALLOWED_ACE*)a;
                    const ACCESS_ALLOWED_ACE* xb = (const ACCESS_ALLOWED_ACE*)b;
                    if (xa->Mask != xb->Mask || !EqualSid((PSID)&xa->SidStart, (PSID)&xb->SidStart))
                        why = L"entry " + std::to_wstring(i + 1) + L" of its access list (" + SidText((PSID)&xa->SidStart) +
                              L") differs";
                }
            }
        }
    }
    LocalFree(sd);
    return why;
}

std::wstring OpenHookFolderAt(HANDLE parent, const std::wstring& name, DwmHookFolderKind kind, const HookFolderPolicy& policy,
                              bool create, HookDir& out, bool* created)
{
    out.Close();
    if (created) *created = false;
    DwmHookSd sd;
    PSID owner = policy.createOwner.empty() ? nullptr : (PSID)policy.createOwner.data();
    PSID extra = policy.extra.empty() ? nullptr : (PSID)policy.extra.data();
    if (create && !DwmHookFolderSd(sd, kind, owner, extra)) return L"its access list cannot be built";
    HANDLE h = INVALID_HANDLE_VALUE;
    ULONG_PTR info = 0;
    // No FILE_SHARE_DELETE: held, the folder can be neither renamed nor deleted. FILE_OPEN_IF with the descriptor:
    // created with it in the same call, or opened as it is (and then checked). FILE_OPEN_REPARSE_POINT: a link at this
    // name is opened itself and refused by the check.
    DWORD e = OpenChildAt(parent, name, READ_CONTROL | FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, create ? FILE_OPEN_IF : FILE_OPEN,
                          FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT, h, &info, create ? sd.Descriptor() : nullptr);
    if (e == ERROR_DIRECTORY) {
        // FILE_DIRECTORY_FILE on a file: say so plainly
        return L"a file is in its place";
    }
    if (e == ERROR_SHARING_VIOLATION) return L"another program has it open for deletion or renaming";
    if (e) return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? std::wstring(L"not found")
                                                                            : L"it cannot be opened (" + Win32Text(e) + L")";
    out.reset(h);
    if (created) *created = (info == FILE_CREATED);
    std::wstring why = ValidateHookFolder(h, kind, policy);
    if (!why.empty()) out.Close();
    return why;
}

std::wstring OpenHookFolder(const HookFolderLayout& layout, const HookFolderPolicy& policy, bool create, HookFolder& out,
                            bool* notFound)
{
    if (notFound) *notFound = false;
    out.layout = layout;
    out.root.Close();
    out.hook.Close();
    out.parent.Close();
    const std::wstring problem = HookFolderPathProblem(layout);
    if (!problem.empty()) return L"The hook folder cannot be used: " + problem + L".";
    DWORD e = OpenPlainDirectory(layout.parent, out.parent);
    if (e) return L"The folder " + layout.parent + L" cannot be opened (" + Win32Text(e) + L").";
    std::wstring why = OpenHookFolderAt(out.parent.get(), DWM_HOOK_DIR_NAME_W, DwmHookFolderKind::ReadOnlyForDwm, policy,
                                        create, out.root);
    if (!why.empty()) {
        if (why == L"not found" && notFound) *notFound = true;
        return L"The hook folder " + layout.root + L" is not as DesktopLUT makes it: " + why + L".";
    }
    why = OpenHookFolderAt(out.root.get(), DWM_HOOK_WRITE_SUBDIR_W, DwmHookFolderKind::WritableByDwm, policy, create, out.hook);
    if (!why.empty()) {
        out.root.Close();
        return L"The hook folder " + layout.hook + L" is not as DesktopLUT makes it: " + why + L".";
    }
    return {};
}

// ---------------------------------------------------------------------------------------------------------------------
// Older versions' files in %SystemRoot%\Temp
// ---------------------------------------------------------------------------------------------------------------------

bool StagedDllBytesAreOurs(const std::vector<char>& data)
{
    const wchar_t* wide = L"Global\\DesktopLUT_DwmHook_Active";
    const char* wideBytes = reinterpret_cast<const char*>(wide);
    const size_t wideLen = wcslen(wide) * sizeof(wchar_t);
    const char* narrow = "DesktopLUT_dwmhook.log";
    return std::search(data.begin(), data.end(), wideBytes, wideBytes + wideLen) != data.end() ||
           std::search(data.begin(), data.end(), narrow, narrow + strlen(narrow)) != data.end();
}

bool StagedDllAtIsOurs(HANDLE dir, const std::wstring& name)
{
    HANDLE f = INVALID_HANDLE_VALUE;
    if (OpenChildAt(dir, name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                    FILE_NON_DIRECTORY_FILE, f))
        return false;
    FILE_ATTRIBUTE_TAG_INFO tag = {};
    LARGE_INTEGER size = {};
    std::vector<char> data;
    if (GetFileInformationByHandleEx(f, FileAttributeTagInfo, &tag, sizeof(tag)) &&
        !(tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && GetFileSizeEx(f, &size) && size.QuadPart > 0 &&
        size.QuadPart < 64ll * 1024 * 1024) {
        data.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(f, data.data(), (DWORD)data.size(), &got, nullptr)) got = 0;
        data.resize(got);
    }
    CloseHandle(f);
    return StagedDllBytesAreOurs(data);
}

std::wstring SystemTempFolder()
{
    wchar_t win[MAX_PATH] = {};
    const UINT n = GetSystemWindowsDirectoryW(win, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 6) return {};
    std::wstring d(win, n);
    if (!d.empty() && d.back() == L'\\') d.pop_back();
    return d + L"\\Temp\\";
}

std::vector<std::wstring> LegacyHookTempEntries(const std::wstring& tempDir)
{
    std::vector<std::wstring> out;
    std::wstring dir = tempDir;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.size() < 3) return out;
    HookDir d;
    if (OpenPlainDirectory(dir, d)) return out;
    std::vector<std::wstring> names;
    if (!ListChildrenAt(d.get(), names)) return out;
    for (const std::wstring& n : names) {
        if (DwmHookLegacyTempName(n.c_str())) out.push_back(dir + L"\\" + n);
        else if (_wcsicmp(n.c_str(), DWM_HOOK_DLL_NAME_W) == 0 && StagedDllAtIsOurs(d.get(), n)) out.push_back(dir + L"\\" + n);
    }
    return out;
}

int CleanLegacyHookTemp(const std::wstring& tempDir, std::vector<std::wstring>* failed)
{
    if (failed) failed->clear();
    std::wstring dir = tempDir;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    HookDir d;
    if (dir.size() < 3 || OpenPlainDirectory(dir, d)) return 0;
    int bad = 0;
    for (const std::wstring& full : LegacyHookTempEntries(dir)) {
        const std::wstring name = full.substr(full.find_last_of(L'\\') + 1);
        // re-checked against the open folder: the listing above is a snapshot
        const bool ours = DwmHookLegacyTempName(name.c_str()) ||
                          (_wcsicmp(name.c_str(), DWM_HOOK_DLL_NAME_W) == 0 && StagedDllAtIsOurs(d.get(), name));
        if (!ours) continue;
        const DWORD e = DeleteChildAt(d.get(), name);
        if (e && e != ERROR_FILE_NOT_FOUND) {
            bad++;
            if (failed) failed->push_back(full);
        }
    }
    return bad;
}
