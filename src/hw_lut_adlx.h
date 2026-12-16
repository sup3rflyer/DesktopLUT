// DesktopLUT - src/hw_lut_adlx.h
// Verbatim AMD ADLX C-ABI vtable & struct declarations (verified against official MIT GPUOpen ADLX SDK headers:
// ADLX.h, ADLXDefines.h, ADLXStructures.h, ISystem.h, IDisplays.h, IDisplay3DLUT.h).
// Zero static link dependency on amdadlx64.dll; supports runtime LoadLibraryExW and synthetic mock ops for tests.
#pragma once

#include "hw_lut_sink.h"
#include <cstdint>
#include <cstddef>

namespace dlut_adlx {

constexpr int kMaxUser3DLutPoints = 17;
constexpr int kMaxUser3DLutEntries = kMaxUser3DLutPoints * kMaxUser3DLutPoints * kMaxUser3DLutPoints;  // 4913

enum AdlxResult : int32_t {
    ADLX_OK = 0,
    ADLX_ALREADY_ENABLED = 1,
    ADLX_ALREADY_INITIALIZED = 2,
    ADLX_FAIL = 3,
    ADLX_INVALID_ARGS = 4,
    ADLX_BAD_VER = 5,
    ADLX_NOT_SUPPORTED = 12,
};

inline bool AdlxSucceeded(AdlxResult r) {
    return r == ADLX_OK || r == ADLX_ALREADY_ENABLED || r == ADLX_ALREADY_INITIALIZED;
}

enum Adlx3DLutTransferFunction : int32_t {
    TF_SRGB = 1,
    TF_PQ   = 2,
    TF_G22  = 3,
};

enum Adlx3DLutColorSpace : int32_t {
    CS_SRGB   = 1,
    CS_BT2020 = 2,
    CS_DCIP3  = 3,
    CS_NATIVE = 4,
};

// ADLXStructures.h: values span 0 .. 0xFFFF (16-bit unsigned, zero-padded if driver uses fewer bits).
struct AdlxUint16Rgb {
    uint16_t red;
    uint16_t green;
    uint16_t blue;
};
static_assert(sizeof(AdlxUint16Rgb) == 6, "ADLX_UINT16_RGB ABI layout");

struct Adlx3DLutData {
    AdlxUint16Rgb data[kMaxUser3DLutEntries];
};
static_assert(sizeof(Adlx3DLutData) == kMaxUser3DLutEntries * 6, "ADLX_3DLUT_Data ABI layout");

struct IAdlxSystem;
struct IAdlxDisplayServices;
struct IAdlxDisplayList;
struct IAdlxDisplay;
struct IAdlxDisplay3DLut;

// Verbatim ISystem.h IADLXSystemVtbl (note: does NOT inherit Acquire/Release; QueryInterface is slot 2).
struct IAdlxSystemVtbl {
    AdlxResult (__stdcall* GetHybridGraphicsType)(IAdlxSystem* pThis, int32_t* hgType);
    AdlxResult (__stdcall* GetGPUs)(IAdlxSystem* pThis, void** ppGPUs);
    AdlxResult (__stdcall* QueryInterface)(IAdlxSystem* pThis, const wchar_t* interfaceId, void** ppInterface);
    AdlxResult (__stdcall* GetDisplaysServices)(IAdlxSystem* pThis, IAdlxDisplayServices** ppDispServices);
    void* _reserved[8];
};
struct IAdlxSystem {
    const IAdlxSystemVtbl* pVtbl;
};

// Verbatim IDisplays.h IADLXDisplayServicesVtbl.
struct IAdlxDisplayServicesVtbl {
    long (__stdcall* Acquire)(IAdlxDisplayServices* pThis);
    long (__stdcall* Release)(IAdlxDisplayServices* pThis);
    AdlxResult (__stdcall* QueryInterface)(IAdlxDisplayServices* pThis, const wchar_t* interfaceId, void** ppInterface);
    AdlxResult (__stdcall* GetNumberOfDisplays)(IAdlxDisplayServices* pThis, uint32_t* numDisplays);
    AdlxResult (__stdcall* GetDisplays)(IAdlxDisplayServices* pThis, IAdlxDisplayList** ppDisplays);
    AdlxResult (__stdcall* Get3DLUT)(IAdlxDisplayServices* pThis, IAdlxDisplay* pDisplay, IAdlxDisplay3DLut** ppDisp3DLUT);
    void* _reserved[14];
};
struct IAdlxDisplayServices {
    const IAdlxDisplayServicesVtbl* pVtbl;
};

// Verbatim IDisplays.h IADLXDisplayListVtbl.
struct IAdlxDisplayListVtbl {
    long (__stdcall* Acquire)(IAdlxDisplayList* pThis);
    long (__stdcall* Release)(IAdlxDisplayList* pThis);
    AdlxResult (__stdcall* QueryInterface)(IAdlxDisplayList* pThis, const wchar_t* interfaceId, void** ppInterface);
    uint32_t (__stdcall* Size)(IAdlxDisplayList* pThis);
    uint8_t (__stdcall* Empty)(IAdlxDisplayList* pThis);
    uint32_t (__stdcall* Begin)(IAdlxDisplayList* pThis);
    uint32_t (__stdcall* End)(IAdlxDisplayList* pThis);
    AdlxResult (__stdcall* At)(IAdlxDisplayList* pThis, uint32_t location, void** ppItem);
    AdlxResult (__stdcall* Clear)(IAdlxDisplayList* pThis);
    AdlxResult (__stdcall* Remove_Back)(IAdlxDisplayList* pThis);
    AdlxResult (__stdcall* Add_Back)(IAdlxDisplayList* pThis, void* pItem);
    AdlxResult (__stdcall* At_DisplayList)(IAdlxDisplayList* pThis, uint32_t location, IAdlxDisplay** ppItem);
    AdlxResult (__stdcall* Add_Back_DisplayList)(IAdlxDisplayList* pThis, IAdlxDisplay* pItem);
};
struct IAdlxDisplayList {
    const IAdlxDisplayListVtbl* pVtbl;
};

// Verbatim IDisplays.h IADLXDisplayVtbl.
struct IAdlxDisplayVtbl {
    long (__stdcall* Acquire)(IAdlxDisplay* pThis);
    long (__stdcall* Release)(IAdlxDisplay* pThis);
    AdlxResult (__stdcall* QueryInterface)(IAdlxDisplay* pThis, const wchar_t* interfaceId, void** ppInterface);
    AdlxResult (__stdcall* ManufacturerID)(IAdlxDisplay* pThis, uint32_t* manufacturerID);
    AdlxResult (__stdcall* DisplayType)(IAdlxDisplay* pThis, int32_t* displayType);
    AdlxResult (__stdcall* ConnectorType)(IAdlxDisplay* pThis, int32_t* connectType);
    AdlxResult (__stdcall* Name)(IAdlxDisplay* pThis, const char** displayName);
    AdlxResult (__stdcall* EDID)(IAdlxDisplay* pThis, const char** edid);
    AdlxResult (__stdcall* NativeResolution)(IAdlxDisplay* pThis, int32_t* maxHRes, int32_t* maxVRes);
    AdlxResult (__stdcall* RefreshRate)(IAdlxDisplay* pThis, double* refreshRate);
    AdlxResult (__stdcall* PixelClock)(IAdlxDisplay* pThis, uint32_t* pixelClock);
    AdlxResult (__stdcall* ScanType)(IAdlxDisplay* pThis, int32_t* scanType);
    AdlxResult (__stdcall* GetGPU)(IAdlxDisplay* pThis, void** ppGPU);
    AdlxResult (__stdcall* UniqueId)(IAdlxDisplay* pThis, size_t* uniqueId);
};
struct IAdlxDisplay {
    const IAdlxDisplayVtbl* pVtbl;
};

// Verbatim IDisplay3DLUT.h IADLXDisplay3DLUTVtbl.
struct IAdlxDisplay3DLutVtbl {
    long (__stdcall* Acquire)(IAdlxDisplay3DLut* pThis);
    long (__stdcall* Release)(IAdlxDisplay3DLut* pThis);
    AdlxResult (__stdcall* QueryInterface)(IAdlxDisplay3DLut* pThis, const wchar_t* interfaceId, void** ppInterface);
    AdlxResult (__stdcall* IsSupportedSCE)(IAdlxDisplay3DLut* pThis, uint8_t* supported);
    AdlxResult (__stdcall* IsSupportedSCEVividGaming)(IAdlxDisplay3DLut* pThis, uint8_t* supported);
    AdlxResult (__stdcall* IsCurrentSCEDisabled)(IAdlxDisplay3DLut* pThis, uint8_t* sceDisabled);
    AdlxResult (__stdcall* IsCurrentSCEVividGaming)(IAdlxDisplay3DLut* pThis, uint8_t* vividGaming);
    AdlxResult (__stdcall* SetSCEDisabled)(IAdlxDisplay3DLut* pThis);
    AdlxResult (__stdcall* SetSCEVividGaming)(IAdlxDisplay3DLut* pThis);
    AdlxResult (__stdcall* IsSupportedSCEDynamicContrast)(IAdlxDisplay3DLut* pThis, uint8_t* supported);
    AdlxResult (__stdcall* IsCurrentSCEDynamicContrast)(IAdlxDisplay3DLut* pThis, uint8_t* dynamicContrast);
    AdlxResult (__stdcall* GetSCEDynamicContrastRange)(IAdlxDisplay3DLut* pThis, void* range);
    AdlxResult (__stdcall* GetSCEDynamicContrast)(IAdlxDisplay3DLut* pThis, int32_t* contrast);
    AdlxResult (__stdcall* SetSCEDynamicContrast)(IAdlxDisplay3DLut* pThis, int32_t contrast);
    AdlxResult (__stdcall* IsSupportedUser3DLUT)(IAdlxDisplay3DLut* pThis, uint8_t* supported);
    AdlxResult (__stdcall* ClearUser3DLUT)(IAdlxDisplay3DLut* pThis);
    AdlxResult (__stdcall* GetSDRUser3DLUT)(IAdlxDisplay3DLut* pThis, Adlx3DLutTransferFunction* tf, Adlx3DLutColorSpace* cs, int32_t* pointsNumber, Adlx3DLutData* data);
    AdlxResult (__stdcall* SetSDRUser3DLUT)(IAdlxDisplay3DLut* pThis, Adlx3DLutTransferFunction tf, Adlx3DLutColorSpace cs, int32_t pointsNumber, const Adlx3DLutData* data);
    AdlxResult (__stdcall* GetHDRUser3DLUT)(IAdlxDisplay3DLut* pThis, Adlx3DLutTransferFunction* tf, Adlx3DLutColorSpace* cs, int32_t* pointsNumber, Adlx3DLutData* data);
    AdlxResult (__stdcall* SetHDRUser3DLUT)(IAdlxDisplay3DLut* pThis, Adlx3DLutTransferFunction tf, Adlx3DLutColorSpace cs, int32_t pointsNumber, const Adlx3DLutData* data);
    AdlxResult (__stdcall* GetAllUser3DLUT)(IAdlxDisplay3DLut* pThis, Adlx3DLutTransferFunction* tf, Adlx3DLutColorSpace* cs, int32_t* pointsNumber, Adlx3DLutData* data);
    AdlxResult (__stdcall* SetAllUser3DLUT)(IAdlxDisplay3DLut* pThis, Adlx3DLutTransferFunction tf, Adlx3DLutColorSpace cs, int32_t pointsNumber, const Adlx3DLutData* data);
    AdlxResult (__stdcall* GetUser3DLUTIndex)(IAdlxDisplay3DLut* pThis, int32_t lutSize, const AdlxUint16Rgb* rgbCoord, int32_t* index);
};
struct IAdlxDisplay3DLut {
    const IAdlxDisplay3DLutVtbl* pVtbl;
};

static_assert(offsetof(IAdlxSystemVtbl, GetDisplaysServices) == 3 * sizeof(void*), "IADLXSystem::GetDisplaysServices slot");
static_assert(offsetof(IAdlxDisplayServicesVtbl, Get3DLUT) == 5 * sizeof(void*), "IADLXDisplayServices::Get3DLUT slot");
static_assert(offsetof(IAdlxDisplayListVtbl, At_DisplayList) == 11 * sizeof(void*), "IADLXDisplayList::At_DisplayList slot");
static_assert(offsetof(IAdlxDisplayVtbl, UniqueId) == 13 * sizeof(void*), "IADLXDisplay::UniqueId slot");
static_assert(offsetof(IAdlxDisplay3DLutVtbl, IsSupportedUser3DLUT) == 14 * sizeof(void*), "IADLXDisplay3DLUT::IsSupportedUser3DLUT slot");
static_assert(offsetof(IAdlxDisplay3DLutVtbl, GetUser3DLUTIndex) == 22 * sizeof(void*), "IADLXDisplay3DLUT::GetUser3DLUTIndex slot");

typedef AdlxResult (__cdecl* PFN_ADLXQueryFullVersion)(uint64_t* fullVersion);
typedef AdlxResult (__cdecl* PFN_ADLXQueryVersion)(const char** version);
typedef AdlxResult (__cdecl* PFN_ADLXInitialize)(uint64_t version, IAdlxSystem** ppSystem);
typedef AdlxResult (__cdecl* PFN_ADLXTerminate)();

struct AdlxRuntimeOps {
    PFN_ADLXQueryFullVersion queryFullVersion = nullptr;
    PFN_ADLXQueryVersion queryVersion = nullptr;
    PFN_ADLXInitialize initialize = nullptr;
    PFN_ADLXTerminate terminate = nullptr;
};

// Testable factory accepting synthetic C-ABI ops (never loads amdadlx64.dll when ops are supplied).
std::unique_ptr<IHwLutSink> CreateAdlxHwLutSinkWithOps(const AdlxRuntimeOps& ops);

}  // namespace dlut_adlx
