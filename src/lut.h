// DesktopLUT - lut.h
// LUT loading and parsing

#pragma once

#include <string>
#include <vector>
#include <d3d11.h>

// Load LUT from file (.cube or .txt format)
bool LoadLUT(const std::wstring& path, std::vector<float>& data, int& lutSize);

// Hook mode stages a canonical copy of the host's parse instead of the user's file: the DLL's parser
// (header first, unindented lines, no BOM) silently skipped files LoadLUT accepts — an eeColor .txt or
// an indented .cube showed "Active" and applied nothing (T1.5). The text is "LUT_3D_SIZE N" + N^3 lines
// of shortest round-trip floats (exact, locale-independent). Empty on invalid input. Staging now writes the
// binary form below; the text form stays for the DLL's text parser (still read when a file has no binary magic).
std::string CanonicalCubeText(const std::vector<float>& data, int lutSize);
bool WriteCanonicalCube(const std::wstring& path, const std::vector<float>& data, int lutSize);

// What hook mode stages now: the host's parse as raw floats (shared/dwm_hook_lut_bin.h), so the DLL reads it with
// one fread instead of re-parsing text inside dwm.exe, bit for bit the host's values. Empty on invalid input: a size
// outside 2..128, a data size other than N^3 * 4, a non-finite RGB value or an alpha other than 1.0f.
std::vector<unsigned char> SerializeBinaryLut(const std::vector<float>& data, int lutSize);

// Create 3D texture from LUT data (default FP32 with FP16 fallback)
bool CreateLUTTexture(const std::vector<float>& data, int lutSize,
                      ID3D11Texture3D** outTexture, ID3D11ShaderResourceView** outSRV);

// Extended 3D LUT texture creator (CP4): when `preferUnorm16` is true and every RGB value lies in [0, 1]
// and the device supports filtered R16G16B16A16_UNORM 3D textures, uploads 16-bit normalized integers
// (half the VRAM/bandwidth of FP32 with full 16-bit uniform precision, vs FP16's 11-bit mantissa).
bool CreateLUTTextureEx(const std::vector<float>& data, int lutSize, bool preferUnorm16,
                        ID3D11Texture3D** outTexture, ID3D11ShaderResourceView** outSRV);

// Combined 1D Shaper + 3D .cube LUT (DaVinci Resolve / OCIO / ColourSpace format, CP4).
// Keeps LoadLUT() 100% parity-identical to the legacy parser (test_lut_parity.cpp) while adding full
// support for LUT_1D_SIZE + LUT_1D_INPUT_RANGE + LUT_3D_SIZE + LUT_3D_INPUT_RANGE files.
struct Shaper3DLut {
    int lut1DSize = 0;                // 0 if no 1D shaper present; else 2..65536
    float inputRange1D[2] = { 0.0f, 1.0f };
    float inputMin1D[3] = { 0.0f, 0.0f, 0.0f };
    float inputMax1D[3] = { 1.0f, 1.0f, 1.0f };
    std::vector<float> shaper1D;      // lut1DSize * 3 (RGB per entry)
    int lut3DSize = 0;                // 2..128
    float inputRange3D[2] = { 0.0f, 1.0f };
    float inputMin3D[3] = { 0.0f, 0.0f, 0.0f };
    float inputMax3D[3] = { 1.0f, 1.0f, 1.0f };
    std::vector<float> cube3D;        // lut3DSize^3 * 4 (RGBA with alpha = 1.0f)
};

// Parse a combined 1D shaper + 3D .cube file (or plain 3D .cube).
bool LoadShaper3DLut(const std::wstring& path, Shaper3DLut& out);

// Compose `3D(1D(x))` with exact tetrahedral interpolation onto a `targetSize^3` RGBA float32 3D LUT
// ready for the overlay, DWM hook, or vendor HW LUT sinks.
bool BakeShaperInto3DLut(const Shaper3DLut& src, std::vector<float>& outData, int targetSize);
