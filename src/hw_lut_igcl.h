// DesktopLUT - src/hw_lut_igcl.h
// Verbatim Intel Graphics Control Library (IGCL) C-ABI declarations (verified against official MIT
// intel/drivers.gpu.control-library include/igcl_api.h).
// Zero static link dependency on ControlLib.dll; supports runtime LoadLibraryExW and synthetic mock ops for tests.
#pragma once

#include "hw_lut_sink.h"
#include <cstdint>
#include <cstddef>

namespace dlut_igcl {

constexpr uint32_t CtlMakeVersion(uint32_t major, uint32_t minor) {
    return (major << 16) | (minor & 0xFFFFu);
}
constexpr uint32_t kCtlImplVersion = CtlMakeVersion(1u, 0u);

enum CtlResult : uint32_t {
    CTL_RESULT_SUCCESS = 0x00000000u,
    CTL_RESULT_SUCCESS_STILL_OPEN_BY_ANOTHER_CALLER = 0x00000001u,
    CTL_RESULT_ERROR_UNSUPPORTED_FEATURE = 0x4000000Au,
    CTL_RESULT_ERROR_INVALID_ARGUMENT = 0x4000000Bu,
    CTL_RESULT_ERROR_3DLUT_INVALID_PIPE = 0x4800000Eu,
    CTL_RESULT_ERROR_3DLUT_INVALID_DATA = 0x4800000Fu,
    CTL_RESULT_ERROR_3DLUT_NOT_SUPPORTED_IN_HDR = 0x48000010u,
};

inline bool CtlSucceeded(CtlResult r) {
    return r <= 0x0000FFFFu;
}

typedef void* CtlApiHandle;
typedef void* CtlDeviceAdapterHandle;
typedef void* CtlDisplayOutputHandle;

struct CtlApplicationId {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
};
static_assert(sizeof(CtlApplicationId) == 16, "ctl_application_id_t ABI layout");

struct CtlInitArgs {
    uint32_t Size;
    uint8_t  Version;
    uint32_t AppVersion;
    uint32_t flags;
    uint32_t SupportedVersion;
    CtlApplicationId ApplicationUID;
};
static_assert(sizeof(CtlInitArgs) == 36, "ctl_init_args_t ABI layout");

enum CtlPixTxBlockType : uint32_t {
    CTL_PIXTX_BLOCK_TYPE_1D_LUT = 1u,
    CTL_PIXTX_BLOCK_TYPE_3D_LUT = 2u,
    CTL_PIXTX_BLOCK_TYPE_3X3_MATRIX = 3u,
    CTL_PIXTX_BLOCK_TYPE_3X3_MATRIX_AND_OFFSETS = 4u,
};

enum CtlPixTxConfigOperationType : uint32_t {
    CTL_PIXTX_CONFIG_OPERATION_TYPE_RESTORE_DEFAULT = 1u,
    CTL_PIXTX_CONFIG_OPERATION_TYPE_SET_CUSTOM = 2u,
};

enum CtlPixTxConfigQueryType : uint32_t {
    CTL_PIXTX_CONFIG_QUERY_TYPE_CAPABILITY = 0u,
    CTL_PIXTX_CONFIG_QUERY_TYPE_CURRENT = 1u,
};

// igcl_api.h: normalized [0.0, 1.0] double RGB sample, stored R outer, G middle, B inner.
struct CtlPixTx3DLutSample {
    double Red;
    double Green;
    double Blue;
};
static_assert(sizeof(CtlPixTx3DLutSample) == 24, "ctl_pixtx_3dlut_sample_t ABI layout");

struct CtlPixTx3DLutConfig {
    uint32_t Size;
    uint8_t  Version;
    uint32_t NumSamplesPerChannel;
    CtlPixTx3DLutSample* pSampleValues;
};
static_assert(sizeof(CtlPixTx3DLutConfig) == 24, "ctl_pixtx_3dlut_config_t ABI layout");

struct CtlPixTx1DLutConfig {
    uint32_t Size;
    uint8_t  Version;
    uint32_t SamplingType;
    uint32_t NumSamplesPerChannel;
    uint32_t NumChannels;
    double*  pSampleValues;
    double*  pSamplePositions;
};
static_assert(sizeof(CtlPixTx1DLutConfig) == 40, "ctl_pixtx_1dlut_config_t ABI layout");

struct CtlPixTxMatrixConfig {
    uint32_t Size;
    uint8_t  Version;
    double   PreOffsets[3];
    double   PostOffsets[3];
    double   Matrix[3][3];
};
static_assert(sizeof(CtlPixTxMatrixConfig) == 128, "ctl_pixtx_matrix_config_t ABI layout");

union CtlPixTxConfig {
    CtlPixTx1DLutConfig  OneDLutConfig;
    CtlPixTx3DLutConfig  ThreeDLutConfig;
    CtlPixTxMatrixConfig MatrixConfig;
};

struct CtlPixTxBlockConfig {
    uint32_t Size;
    uint8_t  Version;
    uint32_t BlockId;
    CtlPixTxBlockType BlockType;
    CtlPixTxConfig Config;
};
static_assert(sizeof(CtlPixTxBlockConfig) == 144, "ctl_pixtx_block_config_t ABI layout");

struct CtlPixTxColorPrimaries {
    uint32_t Size;
    uint8_t  Version;
    double   xR, yR, xG, yG, xB, yB, xW, yW;
};
static_assert(sizeof(CtlPixTxColorPrimaries) == 72, "ctl_pixtx_color_primaries_t ABI layout");

struct CtlPixTxPixelFormat {
    uint32_t Size;
    uint8_t  Version;
    uint32_t BitsPerColor;
    bool     IsFloat;
    uint32_t EncodingType;
    uint32_t ColorSpace;
    uint32_t ColorModel;
    CtlPixTxColorPrimaries ColorPrimaries;
    double   MaxBrightness;
    double   MinBrightness;
};
static_assert(sizeof(CtlPixTxPixelFormat) == 120, "ctl_pixtx_pixel_format_t ABI layout");

struct CtlPixTxPipeGetConfig {
    uint32_t Size;
    uint8_t  Version;
    CtlPixTxConfigQueryType QueryType;
    CtlPixTxPixelFormat InputPixelFormat;
    CtlPixTxPixelFormat OutputPixelFormat;
    uint32_t NumBlocks;
    CtlPixTxBlockConfig* pBlockConfigs;
};
static_assert(sizeof(CtlPixTxPipeGetConfig) == 272, "ctl_pixtx_pipe_get_config_t ABI layout");

struct CtlPixTxPipeSetConfig {
    uint32_t Size;
    uint8_t  Version;
    CtlPixTxConfigOperationType OperationType;  // igcl_api.h spelling: OpertaionType (same offset/size)
    uint32_t Flags;   // 0 = transient (safe for testing/calibration; never persists past power event)
    uint32_t NumBlocks;
    CtlPixTxBlockConfig* pBlockConfigs;
};
static_assert(sizeof(CtlPixTxPipeSetConfig) == 32, "ctl_pixtx_pipe_set_config_t ABI layout");

typedef CtlResult (__cdecl* PFN_ctlInit)(CtlInitArgs* pInitDesc, CtlApiHandle* phAPIHandle);
typedef CtlResult (__cdecl* PFN_ctlClose)(CtlApiHandle hAPIHandle);
typedef CtlResult (__cdecl* PFN_ctlEnumerateDevices)(CtlApiHandle hAPIHandle, uint32_t* pCount, CtlDeviceAdapterHandle* phDevices);
typedef CtlResult (__cdecl* PFN_ctlEnumerateDisplayOutputs)(CtlDeviceAdapterHandle hAdapter, uint32_t* pCount, CtlDisplayOutputHandle* phOutputs);
typedef CtlResult (__cdecl* PFN_ctlPixelTransformationGetConfig)(CtlDisplayOutputHandle hOutput, CtlPixTxPipeGetConfig* pArgs);
typedef CtlResult (__cdecl* PFN_ctlPixelTransformationSetConfig)(CtlDisplayOutputHandle hOutput, CtlPixTxPipeSetConfig* pArgs);

struct IgclRuntimeOps {
    PFN_ctlInit init = nullptr;
    PFN_ctlClose close = nullptr;
    PFN_ctlEnumerateDevices enumDevices = nullptr;
    PFN_ctlEnumerateDisplayOutputs enumOutputs = nullptr;
    PFN_ctlPixelTransformationGetConfig pixTxGet = nullptr;
    PFN_ctlPixelTransformationSetConfig pixTxSet = nullptr;
};

std::unique_ptr<IHwLutSink> CreateIgclHwLutSinkWithOps(const IgclRuntimeOps& ops);

}  // namespace dlut_igcl
