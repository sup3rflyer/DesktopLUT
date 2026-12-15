// DesktopLUT - lut.cpp
// LUT loading and parsing

#include "lut.h"
#include "globals.h"
#include "../shared/dwm_hook_lut_bin.h"
#include <fstream>
#include <iostream>
#include <DirectXPackedVector.h>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <string_view>

// The parse mirrors what the per-line std::istringstream (classic locale) it replaced accepted, token for token:
// tests/test_lut_parity.cpp holds it to a frozen copy of that parser (tests/lut_legacy_loader.h).
namespace {

// isspace() of the classic locale: what operator>> skips before a number.
inline bool IsClassicSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}
inline bool IsDigit(char c) { return c >= '0' && c <= '9'; }
inline bool IsHexDigit(char c) { return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// `stream >> float` on [p, end), as MSVC's num_get reads it under the classic locale (_Parse_fp_with_locale in
// <xlocnum>): skip whitespace, an optional sign, then
//   decimal: digits [. digits] [(e|E) [+-] digits]
//   hex:     "0x" or "0X" right after the sign, hex digits [. hex digits] [(p|P) [+-] decimal digits]
// The significand needs a digit; an exponent marker after it needs exponent digits (any number of them: the stream
// saturates the exponent). No inf / nan, no grouping, '.' only. A value outside float range fails, as strtof's
// ERANGE failed the stream. std::from_chars gives the same correctly rounded value strtof did. On success p moves
// past the number (the next read starts there, as the stream's did).
bool ReadFloatToken(const char*& p, const char* end, float& out) {
    const char* q = p;
    while (q < end && IsClassicSpace(*q)) q++;
    bool neg = false;
    if (q < end && (*q == '+' || *q == '-')) { neg = (*q == '-'); q++; }
    const char* magnitude = q;   // the sign is applied after the parse (from_chars takes no '+', hex no prefix)
    bool hex = false;
    bool seen = false;           // a significand digit, then (after the marker) an exponent digit
    if (q < end && *q == '0') {
        if (q + 1 < end && (q[1] == 'x' || q[1] == 'X')) {
            hex = true;          // the '0' of "0x" is not a digit of the number
            q += 2;
            magnitude = q;
        } else {
            q++;
            seen = true;
        }
    }
    // While scanning a decimal, also gather it as an integer significand and a power of ten for the fast path.
    uint64_t significand = 0;
    int digits = 0;              // significand digits gathered (leading zeros skipped)
    int scale = 0;               // the power of ten of the significand's last digit
    bool exact = !hex;           // false once a digit does not fit
    const auto isDigit = [hex](char c) { return hex ? IsHexDigit(c) : IsDigit(c); };
    const auto gather = [&](char c, bool fraction) {
        if (!exact) return;
        if (c == '0' && digits == 0) { if (fraction) scale--; return; }
        if (digits >= 18) { exact = false; return; }
        significand = significand * 10 + (uint64_t)(c - '0');
        digits++;
        if (fraction) scale--;
    };
    while (q < end && isDigit(*q)) { gather(*q, false); q++; seen = true; }
    if (q < end && *q == '.') {
        q++;
        while (q < end && isDigit(*q)) { gather(*q, true); q++; seen = true; }
    }
    if (seen && q < end && (hex ? (*q == 'p' || *q == 'P') : (*q == 'e' || *q == 'E'))) {
        q++;
        seen = false;
        bool expNeg = false;
        if (q < end && (*q == '+' || *q == '-')) { expNeg = (*q == '-'); q++; }
        int exponent = 0;
        while (q < end && IsDigit(*q)) {
            if (exponent < 100000) exponent = exponent * 10 + (*q - '0');
            q++;
            seen = true;
        }
        scale += expNeg ? -exponent : exponent;
    }
    if (!seen) return false;
    // Fast path, exact: a significand below 2^24 and a power of ten up to 10^10 are both floats exactly, so one
    // IEEE multiply or divide rounds the true value once, correctly: the float from_chars / strtof return.
    if (exact && significand <= (1u << 24) && scale >= -10 && scale <= 10) {
        static constexpr float kPow10[11] = { 1e0f, 1e1f, 1e2f, 1e3f, 1e4f, 1e5f, 1e6f, 1e7f, 1e8f, 1e9f, 1e10f };
        const float m = (float)significand;
        const float v = scale >= 0 ? m * kPow10[scale] : m / kPow10[-scale];
        out = neg ? -v : v;
        p = q;
        return true;
    }
    float v = 0.0f;
    const auto res = std::from_chars(magnitude, q, v, hex ? std::chars_format::hex : std::chars_format::general);
    if (res.ec != std::errc() || res.ptr != q) return false;
    out = neg ? -v : v;          // exact: rounding is symmetric, and "-0" stays -0.0f
    p = q;
    return true;
}

// `stream >> int` on [p, end): skip whitespace, [+-] digits. Like the stream: 0 when there is no number, the
// int's limit when it overflows (both outside 2..128, so only the message sees them).
int ReadIntToken(const char* p, const char* end) {
    while (p < end && IsClassicSpace(*p)) p++;
    bool neg = false;
    if (p < end && (*p == '+' || *p == '-')) { neg = (*p == '-'); p++; }
    if (p >= end || !IsDigit(*p)) return 0;
    long long v = 0;
    while (p < end && IsDigit(*p)) {
        v = v * 10 + (*p - '0');
        if (v > 2147483648ll) return neg ? INT_MIN : INT_MAX;
        p++;
    }
    if (neg) v = -v;
    if (v > INT_MAX) return INT_MAX;
    return (int)v;
}

// Three floats from the start of [p, end), as `stream >> r >> g >> b`; anything after them is ignored.
inline bool ReadRgb(const char* p, const char* end, float& r, float& g, float& b) {
    return ReadFloatToken(p, end, r) && ReadFloatToken(p, end, g) && ReadFloatToken(p, end, b);
}

inline bool StartsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

bool LoadLUT(const std::wstring& path, std::vector<float>& data, int& lutSize) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        std::wcerr << L"Failed to open LUT file: " << path << std::endl;
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streampos endPos = file.tellg();
    constexpr uint64_t kMaxLutFileBytes = 256ull * 1024ull * 1024ull;
    if (endPos <= 0 || (uint64_t)endPos > kMaxLutFileBytes) {
        std::wcerr << L"Invalid LUT file size: " << path << std::endl;
        return false;
    }
    file.seekg(0);

    data.clear();
    lutSize = 0;

    // One read of the whole file (at most kMaxLutFileBytes), then lines are views into it.
    std::string text;
    try {
        text.resize((size_t)endPos);
    } catch (const std::bad_alloc&) {
        std::wcerr << L"Failed to allocate memory to read LUT file: " << path << std::endl;
        return false;
    }
    file.read(text.data(), (std::streamsize)text.size());
    if ((size_t)file.gcount() != text.size()) {
        std::wcerr << L"Failed to read LUT file: " << path << std::endl;
        return false;
    }
    file.close();

    // Detect format by extension (case-insensitive)
    bool isCube = false;
    if (path.size() > 5) {
        std::wstring ext = path.substr(path.size() - 5);
        for (auto& c : ext) c = towlower(c);
        isCube = (ext == L".cube");
    }

    // Lines as std::getline split them: on '\n' only (a '\r' stays in the line), the last one with or without its
    // '\n', no empty line after a final '\n'.
    const char* const base = text.data();
    const size_t textSize = text.size();
    size_t pos = 0;
    auto nextLine = [&](std::string_view& line) -> bool {
        if (pos >= textSize) return false;
        const void* nl = memchr(base + pos, '\n', textSize - pos);
        const size_t lineEnd = nl ? (size_t)((const char*)nl - base) : textSize;
        line = std::string_view(base + pos, lineEnd - pos);
        pos = nl ? lineEnd + 1 : textSize;
        return true;
    };

    std::string_view line;
    int count = 0;

    if (isCube) {
        // Parse .cube format
        bool firstLine = true;
        while (nextLine(line)) {
            // A UTF-8 BOM on the first line, and indentation, must not hide a keyword
            if (firstLine && StartsWith(line, "\xEF\xBB\xBF")) line.remove_prefix(3);
            firstLine = false;
            const size_t start = line.find_first_not_of(" \t\r");
            if (start == std::string_view::npos) continue;   // empty / whitespace-only
            line.remove_prefix(start);

            // Skip comments
            if (line[0] == '#') continue;

            // Parse header
            if (StartsWith(line, "TITLE")) continue;
            if (StartsWith(line, "DOMAIN_MIN") || StartsWith(line, "DOMAIN_MAX")) {
                // Both renderers assume the 0..1 input domain: a file declaring another one would be
                // applied to the wrong inputs. Accept the default (written explicitly by many tools).
                const bool isMin = StartsWith(line, "DOMAIN_MIN");
                float d[3];
                if (!ReadRgb(line.data() + 10, line.data() + line.size(), d[0], d[1], d[2])) {
                    std::cerr << "LUT error: malformed " << (isMin ? "DOMAIN_MIN" : "DOMAIN_MAX") << std::endl;
                    return false;
                }
                const float want = isMin ? 0.0f : 1.0f;
                for (float v : d) {
                    if (std::fabs(v - want) > 1e-6f) {
                        std::cerr << "LUT error: " << (isMin ? "DOMAIN_MIN" : "DOMAIN_MAX")
                                  << " other than " << want << " is not supported (input domain must be 0..1)"
                                  << std::endl;
                        return false;
                    }
                }
                continue;
            }

            if (StartsWith(line, "LUT_3D_SIZE")) {
                lutSize = ReadIntToken(line.data() + 11, line.data() + line.size());
                // Validate LUT size (reasonable range: 2-128, typical values: 17, 33, 65)
                // 128^3 = 8MB texture, 256^3 = 64MB which is excessive
                if (lutSize < 2 || lutSize > 128) {
                    std::cerr << "Invalid LUT size: " << lutSize << " (must be 2-128)" << std::endl;
                    return false;
                }
                try {
                    data.reserve((size_t)lutSize * lutSize * lutSize * 4);
                } catch (const std::bad_alloc&) {
                    std::cerr << "Failed to allocate memory for " << lutSize << "^3 LUT" << std::endl;
                    return false;
                }
                continue;
            }

            // Skip 1D LUT entries if present
            if (StartsWith(line, "LUT_1D_SIZE")) continue;
            if (StartsWith(line, "LUT_1D_INPUT_RANGE")) continue;

            // Parse RGB values (a line that does not start with three numbers is skipped)
            float r, g, b;
            if (ReadRgb(line.data(), line.data() + line.size(), r, g, b)) {
                if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                    std::cerr << "LUT error: non-finite entry in .cube" << std::endl;
                    return false;
                }
                constexpr int kMaxEntries = 128 * 128 * 128;
                if (count >= kMaxEntries) {
                    std::cerr << "LUT error: too many entries in .cube" << std::endl;
                    return false;
                }
                data.push_back(r);
                data.push_back(g);
                data.push_back(b);
                data.push_back(1.0f);
                count++;
            }
        }
    } else {
        // Parse eeColor .txt format (65^3)
        lutSize = 65;
        try {
            data.reserve(65 * 65 * 65 * 4);
        } catch (const std::bad_alloc&) {
            std::cerr << "Failed to allocate memory for 65^3 LUT" << std::endl;
            return false;
        }

        while (nextLine(line)) {
            if (line.empty() || line[0] == '#') continue;

            float r, g, b;
            if (ReadRgb(line.data(), line.data() + line.size(), r, g, b)) {
                if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                    std::cerr << "LUT error: non-finite entry in .txt" << std::endl;
                    return false;
                }
                if (count >= 65 * 65 * 65 + 1) {
                    std::cerr << "LUT error: too many entries in .txt" << std::endl;
                    return false;
                }
                data.push_back(r);
                data.push_back(g);
                data.push_back(b);
                data.push_back(1.0f);
                count++;
            }
        }

        // Single-pass normalization: if any RGB value exceeds 1.5 it's clearly integer
        // range (e.g. eeColor 0..65535). Normalize RGB by the max but SKIP the alpha
        // column (every 4th element) so alpha stays exactly 1.0 — dividing it too would
        // leave alpha ~1.5e-5 and break the "alpha is always 1.0" invariant.
        float maxVal = 0.0f;
        for (size_t i = 0; i < data.size(); i++) {
            if (i % 4 != 3) maxVal = (std::max)(maxVal, data[i]);
        }
        if (maxVal > 1.5f) {
            for (size_t i = 0; i < data.size(); i++) {
                if (i % 4 != 3) data[i] /= maxVal;
            }
        }
    }

    if (lutSize < 2 || lutSize > 128) {
        std::cerr << "LUT error: missing or invalid LUT_3D_SIZE (" << lutSize << ")" << std::endl;
        return false;
    }
    int expected = lutSize * lutSize * lutSize;
    if (count != expected) {
        std::cerr << "LUT error: Expected " << expected << " entries, got " << count << std::endl;
        return false;
    }

    std::cout << "Loaded " << lutSize << "^3 LUT with " << count << " entries" << std::endl;
    return true;
}

std::string CanonicalCubeText(const std::vector<float>& data, int lutSize) {
    const size_t entries = (size_t)lutSize * lutSize * lutSize;
    if (lutSize < 2 || lutSize > 128 || data.size() != entries * 4) return {};
    std::string out = "# DesktopLUT canonical copy (host-parsed, staged for the DWM hook)\n";
    out += "LUT_3D_SIZE " + std::to_string(lutSize) + "\n";
    out.reserve(out.size() + entries * 3 * 16);
    char buf[64];
    for (size_t i = 0; i < entries; i++) {
        for (int c = 0; c < 3; c++) {
            const float v = data[i * 4 + c];
            if (!std::isfinite(v)) return {};
            // Shortest form that reads back as exactly this float; locale-independent (never a
            // decimal comma). Always starts with a digit or '-' — what the DLL's line filter accepts.
            const auto res = std::to_chars(buf, buf + sizeof(buf), v);
            if (res.ec != std::errc()) return {};
            out.append(buf, res.ptr);
            out += (c < 2) ? ' ' : '\n';
        }
    }
    return out;
}

bool WriteCanonicalCube(const std::wstring& path, const std::vector<float>& data, int lutSize) {
    const std::string text = CanonicalCubeText(data, lutSize);
    if (text.empty()) return false;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(text.data(), (std::streamsize)text.size());
    return (bool)f;
}

std::vector<unsigned char> SerializeBinaryLut(const std::vector<float>& data, int lutSize) {
    if (lutSize < (int)DLUT_BIN_MIN_SIZE || lutSize > (int)DLUT_BIN_MAX_SIZE) return {};
    const size_t entries = (size_t)lutSize * lutSize * lutSize;
    const size_t payload = DlutBinPayloadBytes((uint32_t)lutSize);
    if (data.size() != entries * 4 || payload != data.size() * sizeof(float)) return {};
    for (size_t i = 0; i < entries; i++) {
        const float* e = &data[i * 4];
        if (!std::isfinite(e[0]) || !std::isfinite(e[1]) || !std::isfinite(e[2]) || e[3] != 1.0f) return {};
    }
    std::vector<unsigned char> out;
    try {
        out.resize(sizeof(DlutBinHeader) + payload);
    } catch (const std::bad_alloc&) {
        return {};
    }
    DlutBinHeader h;
    DlutBinInitHeader(&h, (uint32_t)lutSize);
    memcpy(out.data(), &h, sizeof(h));
    memcpy(out.data() + sizeof(h), data.data(), payload);
    return out;
}

bool CreateLUTTexture(const std::vector<float>& data, int lutSize,
                      ID3D11Texture3D** outTexture, ID3D11ShaderResourceView** outSRV) {
    // FP32, like the DWM hook's LUT texture: an FP16 texel carries only an 11-bit significand, up to
    // a quarter of a 10-bit step of error in the HDR path, and the overlay is what previews and
    // verifies a cube the hook then applies at full precision. 65^3 x 16 B = 4.4 MB. Falls back to
    // FP16 only on a device that cannot sample a filtered FP32 3D texture.
    UINT fp32Support = 0;
    const bool useFp32 = SUCCEEDED(g_device->CheckFormatSupport(DXGI_FORMAT_R32G32B32A32_FLOAT, &fp32Support)) &&
                         (fp32Support & D3D11_FORMAT_SUPPORT_TEXTURE3D) &&
                         (fp32Support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE);
    std::vector<uint16_t> halfData;
    if (!useFp32) {
        halfData.reserve(data.size());
        for (float f : data) halfData.push_back(DirectX::PackedVector::XMConvertFloatToHalf(f));
        std::cout << "3D LUT texture: FP32 sampling unsupported on this device, using FP16" << std::endl;
    }

    D3D11_TEXTURE3D_DESC texDesc = {};
    texDesc.Width = lutSize;
    texDesc.Height = lutSize;
    texDesc.Depth = lutSize;
    texDesc.MipLevels = 1;
    texDesc.Format = useFp32 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData = {};
    const size_t texelBytes = useFp32 ? 4 * sizeof(float) : 4 * sizeof(uint16_t);   // RGBA
    initData.pSysMem = useFp32 ? (const void*)data.data() : (const void*)halfData.data();
    initData.SysMemPitch = (UINT)(lutSize * texelBytes);
    initData.SysMemSlicePitch = (UINT)(lutSize * lutSize * texelBytes);

    HRESULT hr = g_device->CreateTexture3D(&texDesc, &initData, outTexture);
    if (FAILED(hr)) {
        std::cerr << "Failed to create 3D LUT texture" << std::endl;
        return false;
    }

    hr = g_device->CreateShaderResourceView(*outTexture, nullptr, outSRV);
    if (FAILED(hr)) {
        std::cerr << "Failed to create LUT SRV" << std::endl;
        (*outTexture)->Release();
        *outTexture = nullptr;
        return false;
    }

    return true;
}
