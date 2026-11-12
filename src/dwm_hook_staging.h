#pragma once
// DesktopLUT - dwm_hook_staging.h
// The host's side of the hook folder (shared/dwm_hook_paths.h: %ProgramData%\DesktopLUT): created by the elevated host
// with a protected DACL set in the same call that creates it (shared/dwm_hook_security.h), and checked before every use:
// opened by handle without following a reparse point, then it must be a real directory, owned by Administrators or
// SYSTEM, with exactly the DACL we give it, protected from inheritance. Anything else is refused, never repaired: a
// folder someone else made first (any user can create folders in %ProgramData%) may be held open by them with rights
// they keep whatever DACL we set afterwards. The injection then fails with a plain reason and the overlay takes over.
//
// While a folder is in use its handle is held without FILE_SHARE_DELETE: nobody (an administrator included) can rename
// or delete it, so a path below it names what we checked. Below a checked folder only SYSTEM, Administrators and (in
// hook\) dwm.exe can create anything. Inside it every create, write and delete goes through NtCreateFile relative to
// the folder's handle, with single-component names, without following reparse points; deletes are by handle.
//
// Also here: the race-safe tree delete the uninstall uses, and the clean-up of what older versions left in
// %SystemRoot%\Temp (a directory every user can create files in).

#include "../shared/dwm_hook_paths.h"
#include "../shared/dwm_hook_security.h"
#include <windows.h>
#include <string>
#include <vector>

// Who may own the folders and whom they are created for. The product: Administrators (created with that owner,
// SYSTEM accepted too), no extra principal. Tests: the test's own user, and that user as an extra full-access ACE (an
// unelevated test cannot set Administrators as an owner nor work in a folder only Administrators may enter).
struct HookFolderPolicy {
    std::vector<std::vector<BYTE>> trustedOwners;
    std::vector<BYTE> createOwner;
    std::vector<BYTE> extra;   // empty in the product
    static HookFolderPolicy Product();
    bool OwnerTrusted(PSID owner) const;
};

struct HookFolderLayout {
    std::wstring parent;   // %ProgramData% (a test: its own folder)
    std::wstring root;     // parent\DesktopLUT
    std::wstring dll;      // root\DwmHook.dll (what dwm.exe's LoadLibraryW gets)
    std::wstring luts;     // root\luts
    std::wstring hook;     // root\hook
    std::wstring InHook(const std::wstring& name) const { return hook + L"\\" + name; }
};
HookFolderLayout HookFolderLayoutUnder(const std::wstring& parent);
// %ProgramData% from the known-folder API ("" = unavailable).
std::wstring ProgramDataFolder();
// The DLL builds ANSI paths from its module path: the root must be plain printable ASCII and short. "" = usable.
std::wstring HookFolderPathProblem(const HookFolderLayout& layout);

// A directory handle, closed on destruction. Move-only.
class HookDir {
public:
    HookDir() = default;
    ~HookDir() { Close(); }
    HookDir(HookDir&& o) noexcept : h_(o.h_) { o.h_ = INVALID_HANDLE_VALUE; }
    HookDir& operator=(HookDir&& o) noexcept { if (this != &o) { Close(); h_ = o.h_; o.h_ = INVALID_HANDLE_VALUE; } return *this; }
    HookDir(const HookDir&) = delete;
    HookDir& operator=(const HookDir&) = delete;
    HANDLE get() const { return h_; }
    bool valid() const { return h_ != INVALID_HANDLE_VALUE && h_ != nullptr; }
    void reset(HANDLE h) { Close(); h_ = h; }
    void Close() { if (valid()) CloseHandle(h_); h_ = INVALID_HANDLE_VALUE; }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

// Opens a directory by path without following a reparse point at its last component (the parent of the hook
// folder, or %SystemRoot%\Temp). Refuses a reparse point. Win32 error (0 = ok).
DWORD OpenPlainDirectory(const std::wstring& path, HookDir& out);

// Is `dir` the hook folder we make? "" = yes, else why not (for the user: names what is wrong).
std::wstring ValidateHookFolder(HANDLE dir, DwmHookFolderKind kind, const HookFolderPolicy& policy);

// Opens (create: or creates, atomically with its descriptor) the folder `name` under `parent`, then validates it.
// The handle is held without FILE_SHARE_DELETE. "" = ok; *created = it was made by this call.
std::wstring OpenHookFolderAt(HANDLE parent, const std::wstring& name, DwmHookFolderKind kind, const HookFolderPolicy& policy,
                              bool create, HookDir& out, bool* created = nullptr);

// The hook folder for one use: root and hook\ opened (create: made when absent) and validated, handles held.
struct HookFolder {
    HookFolderLayout layout;
    HookDir parent, root, hook;
};
// "" = ok. notFound (optional): create == false and the root does not exist (nothing to use, not an error).
std::wstring OpenHookFolder(const HookFolderLayout& layout, const HookFolderPolicy& policy, bool create, HookFolder& out,
                            bool* notFound = nullptr);

// NtCreateFile dispositions and options for OpenChildAt (winternl.h names, spelled out so callers need no winternl.h).
constexpr ULONG kNtFileOpen = 1, kNtFileCreate = 2, kNtFileOpenIf = 3, kNtFileOverwriteIf = 5;
constexpr ULONG kNtDirectoryFile = 0x1, kNtNonDirectoryFile = 0x40;

// Relative to an open directory (NtCreateFile with RootDirectory): `name` must be one path component (no \ / : and not
// "." or ".."). Never follows a reparse point. All return a Win32 error (0 = ok).
DWORD OpenChildAt(HANDLE dir, const std::wstring& name, ACCESS_MASK access, ULONG share, ULONG disposition, ULONG options,
                  HANDLE& out, ULONG_PTR* information = nullptr, PSECURITY_DESCRIPTOR sd = nullptr);
// Creates a new file (fails when the name exists) and writes `data` to it. It inherits the folder's ACEs.
DWORD WriteNewChildAt(HANDLE dir, const std::wstring& name, const void* data, size_t size);
// Deletes the entry `name`: a file, a reparse point itself (never its target), or a real directory with everything in
// it (each level opened relative to its parent's handle). ERROR_FILE_NOT_FOUND when it is not there.
DWORD DeleteChildAt(HANDLE dir, const std::wstring& name);
// The same for a full path: the parent is opened by path (it must be a plain directory), the leaf by handle.
DWORD DeleteTreeByPath(const std::wstring& path);
// Lists the names in an open directory (FILE_LIST_DIRECTORY). False = the listing failed.
bool ListChildrenAt(HANDLE dir, std::vector<std::wstring>& names, std::vector<DWORD>* attributes = nullptr);

// The staged DLL of an older DesktopLUT in %SystemRoot%\Temp is called DwmHook.dll, outside the DesktopLUT_ namespace:
// ours only when its bytes carry a name only our DLL uses (its heartbeat event, its log file).
bool StagedDllBytesAreOurs(const std::vector<char>& data);
bool StagedDllAtIsOurs(HANDLE dir, const std::wstring& name);

// %SystemRoot%\Temp\ ("" = unavailable).
std::wstring SystemTempFolder();
// What an older version left in `tempDir` (full paths): DesktopLUT_* entries, and DwmHook.dll when it is ours.
std::vector<std::wstring> LegacyHookTempEntries(const std::wstring& tempDir);
// Deletes those (by handle). Returns how many could not be deleted; `failed` names them.
int CleanLegacyHookTemp(const std::wstring& tempDir, std::vector<std::wstring>* failed = nullptr);
