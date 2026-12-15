// A frozen copy of LoadLUT as it was before the single-pass parser (src/lut.cpp at 41a60eb): one
// std::istringstream per line, imbued with the classic locale. tests/test_lut_parity.cpp holds the current
// LoadLUT to it: same accept / reject, same values bit for bit, on edge cases and on fuzzed files.
// Test-only. Do not "fix" it: it is the reference.

#pragma once

#include <cmath>
#include <fstream>
#include <iostream>
#include <locale>
#include <sstream>
#include <string>
#include <vector>
#include <cwctype>

namespace legacy_lut {

inline bool LoadLUT(const std::wstring& path, std::vector<float>& data, int& lutSize) {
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

    // Detect format by extension (case-insensitive)
    bool isCube = false;
    if (path.size() > 5) {
        std::wstring ext = path.substr(path.size() - 5);
        for (auto& c : ext) c = towlower(c);
        isCube = (ext == L".cube");
    }

    std::string line;
    int count = 0;

    if (isCube) {
        // Parse .cube format
        bool firstLine = true;
        while (std::getline(file, line)) {
            // A UTF-8 BOM on the first line, and indentation, must not hide a keyword
            if (firstLine && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);
            firstLine = false;
            const size_t start = line.find_first_not_of(" \t\r");
            if (start == std::string::npos) continue;   // empty / whitespace-only
            if (start > 0) line.erase(0, start);

            // Skip comments
            if (line[0] == '#') continue;

            // Parse header
            if (line.find("TITLE") == 0) continue;
            if (line.find("DOMAIN_MIN") == 0 || line.find("DOMAIN_MAX") == 0) {
                // Both renderers assume the 0..1 input domain: a file declaring another one would be
                // applied to the wrong inputs. Accept the default (written explicitly by many tools).
                const bool isMin = line.find("DOMAIN_MIN") == 0;
                std::istringstream iss(line.substr(10));
                iss.imbue(std::locale::classic());
                float d[3];
                if (!(iss >> d[0] >> d[1] >> d[2])) {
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

            if (line.find("LUT_3D_SIZE") == 0) {
                std::istringstream iss(line.substr(11));
                iss.imbue(std::locale::classic());
                iss >> lutSize;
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
            if (line.find("LUT_1D_SIZE") == 0) continue;
            if (line.find("LUT_1D_INPUT_RANGE") == 0) continue;

            // Parse RGB values
            std::istringstream iss(line);
            iss.imbue(std::locale::classic());
            float r, g, b;
            if (iss >> r >> g >> b) {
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

        while (std::getline(file, line)) {
            if (line.empty() || line[0] == '#') continue;

            std::istringstream iss(line);
            iss.imbue(std::locale::classic());
            float r, g, b;
            if (iss >> r >> g >> b) {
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

}  // namespace legacy_lut
