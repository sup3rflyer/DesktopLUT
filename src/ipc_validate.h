// DesktopLUT - ipc_validate.h
// Strict local-disk path validation for elevated IPC handlers.
// Rejects embedded NULs, UNC shares (prevents SMB auth coercion), Win32 device paths (\\.\, \\?\),
// non-disk handles (named pipes / consoles), remote drives, and symlinks / NTFS junctions.

#pragma once

#include <windows.h>
#include <string>

namespace ipc_val {

inline bool HasDisallowedPrefix(const std::wstring& path) {
    if (path.size() >= 2 && ((path[0] == L'\\' && path[1] == L'\\') || (path[0] == L'/' && path[1] == L'/')))
        return true;   // UNC (\\server\share) or device namespace (\\.\, \\?\)
    return false;
}

// Walk parent directories from the leaf's parent up to the drive root and reject any reparse point
// (symlink / NTFS junction) along the path so an unprivileged caller cannot redirect an elevated open
// through a junction to \RPC Control or an administrator-owned folder.
inline bool HasReparsePointAncestor(const std::wstring& path) {
    std::wstring cur = path;
    while (!cur.empty() && (cur.back() == L'\\' || cur.back() == L'/')) cur.pop_back();
    for (;;) {
        const size_t sep = cur.find_last_of(L"\\/");
        if (sep == std::wstring::npos || sep <= 2) break;   // reached "X:" root
        cur.resize(sep);
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) return true;
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return true;
    }
    return false;
}

// Validate that `rawPath` refers to an existing regular file (expectDir == false) or directory
// (expectDir == true) on a local fixed/removable disk with no reparse points or embedded NULs.
// On success, writes the normalized DOS path (e.g. "C:\...") to `canonicalOut`.
inline bool ValidateLocalDiskPath(const std::wstring& rawPath, bool expectDir,
                                  std::wstring& canonicalOut, std::string& errorOut,
                                  const char* paramName = "path") {
    canonicalOut.clear();
    if (rawPath.empty()) {
        errorOut = std::string("missing parameter: ") + paramName;
        return false;
    }
    if (rawPath.find(L'\0') != std::wstring::npos) {
        errorOut = std::string(paramName) + " contains embedded NUL";
        return false;
    }
    if (HasDisallowedPrefix(rawPath)) {
        errorOut = std::string(paramName) + " must be a local path (UNC and device paths are not permitted)";
        return false;
    }

    // Resolve relative paths via GetFullPathNameW first so ancestor checks inspect every component.
    wchar_t fullBuf[4096]{};
    const DWORD fullLen = GetFullPathNameW(rawPath.c_str(), _countof(fullBuf), fullBuf, nullptr);
    if (fullLen == 0 || fullLen >= _countof(fullBuf)) {
        errorOut = std::string(paramName) + " is invalid or too long";
        return false;
    }
    std::wstring full(fullBuf, fullLen);
    if (HasDisallowedPrefix(full) || full.size() < 3 || full[1] != L':' || (full[2] != L'\\' && full[2] != L'/')) {
        errorOut = std::string(paramName) + " must resolve to a local drive path";
        return false;
    }

    // Check drive type before touching the target so network-mapped drives cannot trigger SMB traffic.
    wchar_t rootDrive[4] = { full[0], L':', L'\\', L'\0' };
    const UINT driveType = GetDriveTypeW(rootDrive);
    if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE && driveType != DRIVE_RAMDISK) {
        errorOut = std::string(paramName) + " must be on a local disk drive";
        return false;
    }

    if (HasReparsePointAncestor(full)) {
        errorOut = std::string(paramName) + " contains a symbolic link or junction";
        return false;
    }

    HANDLE h = CreateFileW(
        full.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errorOut = std::string(paramName) + (expectDir ? " does not exist" : " does not exist");
        return false;
    }

    const DWORD fileType = GetFileType(h);
    BY_HANDLE_FILE_INFORMATION fi{};
    const BOOL gotInfo = GetFileInformationByHandle(h, &fi);
    wchar_t finalBuf[4096]{};
    const DWORD finalLen = GetFinalPathNameByHandleW(h, finalBuf, _countof(finalBuf), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);

    if (fileType != FILE_TYPE_DISK || !gotInfo) {
        errorOut = std::string(paramName) + " is not a local disk object";
        return false;
    }
    if (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        errorOut = std::string(paramName) + " must not be a symbolic link or junction";
        return false;
    }
    const bool isDir = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (expectDir && !isDir) {
        errorOut = std::string(paramName) + " is not a directory";
        return false;
    }
    if (!expectDir && isDir) {
        errorOut = std::string(paramName) + " is not a file";
        return false;
    }
    if (finalLen == 0 || finalLen >= _countof(finalBuf)) {
        errorOut = std::string(paramName) + " final path could not be resolved";
        return false;
    }
    std::wstring finalPath(finalBuf, finalLen);
    // GetFinalPathNameByHandleW returns "\\?\X:\..." for local disks and "\\?\UNC\..." for network shares.
    if (finalPath.size() < 7 || finalPath.compare(0, 4, L"\\\\?\\") != 0 || finalPath[5] != L':' || finalPath[6] != L'\\') {
        errorOut = std::string(paramName) + " does not resolve to a local volume";
        return false;
    }
    wchar_t finalDrive[4] = { finalPath[4], L':', L'\\', L'\0' };
    const UINT finalDriveType = GetDriveTypeW(finalDrive);
    if (finalDriveType != DRIVE_FIXED && finalDriveType != DRIVE_REMOVABLE && finalDriveType != DRIVE_RAMDISK) {
        errorOut = std::string(paramName) + " resolves to a non-local drive";
        return false;
    }
    canonicalOut = finalPath.substr(4);   // strip "\\?\" -> "X:\..."
    return true;
}

}  // namespace ipc_val
