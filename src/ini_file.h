// DesktopLUT - ini_file.h
// Atomic UTF-8 INI parser & writer with 100% wire-compatibility with Win32 PrivateProfile INI files.
// - Reads UTF-8 (with or without BOM), UTF-16 LE (with BOM), and legacy ANSI codepage fallback.
// - No 32 KB section-size limit.
// - Preserves comments, blank lines, unknown keys, and section/key ordering on update.
// - Writes atomically via temp file + FlushFileBuffers + MoveFileExW(MOVEFILE_REPLACE_EXISTING).

#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cwchar>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <vector>

namespace ini_file {

inline std::wstring TrimWs(const std::wstring& s) {
    const size_t a = s.find_first_not_of(L" \t\r");
    if (a == std::wstring::npos) return {};
    const size_t b = s.find_last_not_of(L" \t\r");
    return s.substr(a, b - a + 1);
}

inline std::wstring LowerKey(const std::wstring& s) {
    std::wstring out = TrimWs(s);
    for (wchar_t& c : out) c = towlower(c);
    return out;
}

inline std::wstring LowerKey(const wchar_t* s) {
    return s ? LowerKey(std::wstring(s)) : std::wstring();
}

// Match Win32 GetPrivateProfileStringW value trimming: trim leading/trailing spaces & tabs,
// and strip a single matching pair of enclosing double or single quotes.
inline std::wstring NormalizeReadValue(const std::wstring& raw) {
    std::wstring v = TrimWs(raw);
    if (v.size() >= 2 && ((v.front() == L'"' && v.back() == L'"') || (v.front() == L'\'' && v.back() == L'\''))) {
        v = v.substr(1, v.size() - 2);
    }
    return v;
}

inline bool DecodeBytesToWide(const std::string& bytes, std::wstring& out) {
    out.clear();
    if (bytes.empty()) return true;

    // UTF-16 LE BOM
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xFE) {
        const size_t wcharCount = (bytes.size() - 2) / 2;
        out.resize(wcharCount);
        if (wcharCount > 0) std::memcpy(out.data(), bytes.data() + 2, wcharCount * 2);
        return true;
    }

    size_t offset = 0;
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF) {
        offset = 3;
    }

    const char* src = bytes.data() + offset;
    const int srcLen = static_cast<int>(bytes.size() - offset);
    if (srcLen == 0) return true;

    // Try strict UTF-8 first; fall back to legacy Windows ANSI codepage for pre-UTF-8 INI files.
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, srcLen, nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        cp = CP_ACP;
        flags = 0;
        needed = MultiByteToWideChar(cp, flags, src, srcLen, nullptr, 0);
        if (needed <= 0) return false;
    }
    out.resize(static_cast<size_t>(needed));
    return MultiByteToWideChar(cp, flags, src, srcLen, out.data(), needed) > 0;
}

inline bool EncodeWideToUtf8(const std::wstring& text, std::string& out) {
    out.clear();
    if (text.empty()) return true;
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    out.resize(static_cast<size_t>(needed));
    return WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                               out.data(), needed, nullptr, nullptr) > 0;
}

struct IniDocument {
    enum class LineKind { Raw, Section, KeyValue };

    struct Line {
        LineKind kind = LineKind::Raw;
        std::wstring text;       // Raw line text, or original section name, or original key name
        std::wstring value;      // KeyValue: raw text after '='
        std::wstring normKey;    // Section: lower section name; KeyValue: lower key name
    };

    std::vector<Line> lines;
    // Maps lower(section) -> { startLineIndex, map(lower(key) -> firstLineIndex) }
    struct SectionIndex {
        size_t headerLine = 0;
        std::unordered_map<std::wstring, size_t> keys;
    };
    std::unordered_map<std::wstring, SectionIndex> index;
    bool loadedOk = true;

    void Clear() {
        lines.clear();
        index.clear();
        loadedOk = true;
    }

    void RebuildIndex() {
        index.clear();
        SectionIndex* cur = nullptr;
        for (size_t i = 0; i < lines.size(); ++i) {
            const Line& ln = lines[i];
            if (ln.kind == LineKind::Section) {
                auto [it, inserted] = index.emplace(ln.normKey, SectionIndex{ i, {} });
                // First-section-wins (matches Win32 PrivateProfile and DLC neutral_audit.py).
                cur = inserted ? &it->second : nullptr;
            } else if (ln.kind == LineKind::KeyValue && cur) {
                cur->keys.emplace(ln.normKey, i);  // first occurrence wins (Win32 INI rule)
            }
        }
    }

    bool LoadFromText(const std::wstring& content) {
        Clear();
        size_t pos = 0;
        const size_t n = content.size();
        while (pos < n) {
            size_t eol = pos;
            while (eol < n && content[eol] != L'\n' && content[eol] != L'\r') ++eol;
            std::wstring raw = content.substr(pos, eol - pos);
            if (eol < n) {
                if (content[eol] == L'\r' && eol + 1 < n && content[eol + 1] == L'\n') pos = eol + 2;
                else pos = eol + 1;
            } else {
                pos = n;
            }

            const size_t first = raw.find_first_not_of(L" \t");
            if (first == std::wstring::npos || raw[first] == L';') {
                lines.push_back(Line{ LineKind::Raw, std::move(raw), {}, {} });
                continue;
            }
            if (raw[first] == L'[') {
                const size_t close = raw.find(L']', first + 1);
                if (close != std::wstring::npos) {
                    std::wstring secName = TrimWs(raw.substr(first + 1, close - first - 1));
                    std::wstring norm = LowerKey(secName);
                    if (!norm.empty()) {
                        lines.push_back(Line{ LineKind::Section, std::move(secName), {}, std::move(norm) });
                        continue;
                    }
                }
                lines.push_back(Line{ LineKind::Raw, std::move(raw), {}, {} });
                continue;
            }
            const size_t eq = raw.find(L'=', first);
            if (eq != std::wstring::npos) {
                std::wstring key = TrimWs(raw.substr(first, eq - first));
                std::wstring norm = LowerKey(key);
                if (!norm.empty()) {
                    std::wstring val = raw.substr(eq + 1);
                    lines.push_back(Line{ LineKind::KeyValue, std::move(key), std::move(val), std::move(norm) });
                    continue;
                }
            }
            lines.push_back(Line{ LineKind::Raw, std::move(raw), {}, {} });
        }
        RebuildIndex();
        return true;
    }

    bool LoadFromFile(const std::wstring& path) {
        Clear();
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                loadedOk = true;   // fresh/missing INI is valid and empty
                return true;
            }
            loadedOk = false;
            return false;
        }
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (64LL * 1024 * 1024)) {
            CloseHandle(h);
            loadedOk = false;
            return false;
        }
        std::string bytes(static_cast<size_t>(sz.QuadPart), '\0');
        size_t total = 0;
        while (total < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(
                (bytes.size() - total) > (1u << 20) ? (1u << 20) : (bytes.size() - total));
            DWORD got = 0;
            if (!ReadFile(h, bytes.data() + total, chunk, &got, nullptr)) {
                CloseHandle(h);
                loadedOk = false;
                return false;
            }
            if (got == 0) break;
            total += got;
        }
        CloseHandle(h);
        bytes.resize(total);

        std::wstring text;
        if (!DecodeBytesToWide(bytes, text)) {
            loadedOk = false;
            return false;
        }
        return LoadFromText(text);
    }

    std::wstring Serialize() const {
        std::wstring out;
        out.reserve(lines.size() * 32);
        for (const Line& ln : lines) {
            if (ln.kind == LineKind::Section) {
                out.push_back(L'[');
                out += ln.text;
                out.push_back(L']');
            } else if (ln.kind == LineKind::KeyValue) {
                out += ln.text;
                out.push_back(L'=');
                out += ln.value;
            } else {
                out += ln.text;
            }
            out += L"\r\n";
        }
        return out;
    }

    bool SaveAtomic(const std::wstring& path) const {
        std::string utf8;
        if (!EncodeWideToUtf8(Serialize(), utf8)) return false;

        static std::atomic<uint64_t> s_seq{ 0 };
        const uint64_t seq = s_seq.fetch_add(1, std::memory_order_relaxed);
        const std::wstring tmpPath = path + L".tmp." + std::to_wstring(GetCurrentProcessId()) +
                                     L"." + std::to_wstring(GetCurrentThreadId()) +
                                     L"." + std::to_wstring(seq);

        HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        size_t writtenTotal = 0;
        bool writeOk = true;
        while (writtenTotal < utf8.size()) {
            const DWORD chunk = static_cast<DWORD>(
                (utf8.size() - writtenTotal) > (1u << 20) ? (1u << 20) : (utf8.size() - writtenTotal));
            DWORD wrote = 0;
            if (!WriteFile(h, utf8.data() + writtenTotal, chunk, &wrote, nullptr) || wrote == 0) {
                writeOk = false;
                break;
            }
            writtenTotal += wrote;
        }
        if (writeOk && !FlushFileBuffers(h)) writeOk = false;
        CloseHandle(h);

        if (!writeOk) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        bool moved = false;
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (MoveFileExW(tmpPath.c_str(), path.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                moved = true;
                break;
            }
            const DWORD err = GetLastError();
            if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) break;
            Sleep(15u * (attempt + 1u));
        }
        if (!moved) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        return true;
    }

    bool HasKey(const wchar_t* section, const wchar_t* key) const {
        const auto sit = index.find(LowerKey(section));
        if (sit == index.end()) return false;
        return sit->second.keys.find(LowerKey(key)) != sit->second.keys.end();
    }

    std::wstring GetString(const wchar_t* section, const wchar_t* key, const wchar_t* def) const {
        const auto sit = index.find(LowerKey(section));
        if (sit == index.end()) return def ? def : L"";
        const auto kit = sit->second.keys.find(LowerKey(key));
        if (kit == sit->second.keys.end()) return def ? def : L"";
        return NormalizeReadValue(lines[kit->second].value);
    }

    int GetInt(const wchar_t* section, const wchar_t* key, int def) const {
        const auto sit = index.find(LowerKey(section));
        if (sit == index.end()) return def;
        const auto kit = sit->second.keys.find(LowerKey(key));
        if (kit == sit->second.keys.end()) return def;
        const std::wstring v = NormalizeReadValue(lines[kit->second].value);
        if (v.empty()) return def;
        // Match Win32 GetPrivateProfileIntW: decimal by default, hex only on explicit 0x/0X prefix
        // (never treat leading-zero decimal numbers like "090" or "0500" as octal).
        size_t p = 0;
        if (v[p] == L'+' || v[p] == L'-') ++p;
        const int base = (p + 1 < v.size() && v[p] == L'0' && (v[p + 1] == L'x' || v[p + 1] == L'X')) ? 16 : 10;
        wchar_t* end = nullptr;
        const long parsed = wcstol(v.c_str(), &end, base);
        if (end == v.c_str()) return def;
        return static_cast<int>(parsed);
    }

    std::vector<std::wstring> SectionNames() const {
        std::vector<std::wstring> out;
        std::unordered_map<std::wstring, bool> seen;
        for (const Line& ln : lines) {
            if (ln.kind == LineKind::Section && seen.emplace(ln.normKey, true).second) {
                out.push_back(ln.text);
            }
        }
        return out;
    }

    // Returns true if the document changed.
    bool SetValue(const wchar_t* section, const wchar_t* key, const wchar_t* value) {
        if (!section || !key || !value) return false;
        const std::wstring normSec = LowerKey(section);
        const std::wstring normKey = LowerKey(key);
        if (normSec.empty() || normKey.empty()) return false;

        auto sit = index.find(normSec);
        if (sit != index.end()) {
            auto kit = sit->second.keys.find(normKey);
            if (kit != sit->second.keys.end()) {
                Line& ln = lines[kit->second];
                if (ln.value == value) return false;
                ln.value = value;
                return true;
            }
            // Append key at the end of this section (before the next section and before trailing blank lines)
            size_t insertPos = sit->second.headerLine + 1;
            while (insertPos < lines.size() && lines[insertPos].kind != LineKind::Section) {
                ++insertPos;
            }
            while (insertPos > sit->second.headerLine + 1 &&
                   lines[insertPos - 1].kind == LineKind::Raw &&
                   TrimWs(lines[insertPos - 1].text).empty()) {
                --insertPos;
            }
            lines.insert(lines.begin() + static_cast<ptrdiff_t>(insertPos),
                         Line{ LineKind::KeyValue, TrimWs(key), value, normKey });
            RebuildIndex();
            return true;
        }

        // New section at end of file
        lines.push_back(Line{ LineKind::Section, TrimWs(section), {}, normSec });
        lines.push_back(Line{ LineKind::KeyValue, TrimWs(key), value, normKey });
        RebuildIndex();
        return true;
    }

    // Returns true if any matching key was deleted.
    bool DeleteKey(const wchar_t* section, const wchar_t* key) {
        if (!section || !key) return false;
        const std::wstring normSec = LowerKey(section);
        const std::wstring normKey = LowerKey(key);
        const auto sit = index.find(normSec);
        if (sit == index.end()) return false;
        if (sit->second.keys.find(normKey) == sit->second.keys.end()) return false;

        bool removed = false;
        bool inSec = false;
        std::vector<Line> next;
        next.reserve(lines.size());
        for (auto& ln : lines) {
            if (ln.kind == LineKind::Section) {
                inSec = (ln.normKey == normSec);
                next.push_back(std::move(ln));
            } else if (inSec && ln.kind == LineKind::KeyValue && ln.normKey == normKey) {
                removed = true;
            } else {
                next.push_back(std::move(ln));
            }
        }
        lines = std::move(next);
        if (removed) RebuildIndex();
        return removed;
    }

    // Returns true if any matching section was deleted.
    bool DeleteSection(const wchar_t* section) {
        if (!section) return false;
        const std::wstring normSec = LowerKey(section);
        if (index.find(normSec) == index.end()) return false;

        bool removed = false;
        bool inSec = false;
        std::vector<Line> next;
        next.reserve(lines.size());
        for (auto& ln : lines) {
            if (ln.kind == LineKind::Section) {
                inSec = (ln.normKey == normSec);
                if (inSec) {
                    removed = true;
                    continue;
                }
                next.push_back(std::move(ln));
            } else if (!inSec) {
                next.push_back(std::move(ln));
            }
        }
        lines = std::move(next);
        if (removed) RebuildIndex();
        return removed;
    }
};

}  // namespace ini_file
