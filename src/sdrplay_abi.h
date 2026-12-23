// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The parts of the SDRplay API v3 (3.07 to 3.15) that the server uses, declared here with the same memory layout as in
// SDRplay's own headers. The library is loaded when the program runs, so a build does not need it.
#include <cstdint>

namespace oss::sdrplay_abi {

inline constexpr int kMaxDevices = 16;
inline constexpr int kMaxSerNoLen = 64;

// Hardware version identifiers (sdrplay_api.h)
inline constexpr unsigned char kHwRsp1    = 1;
inline constexpr unsigned char kHwRsp2    = 2;
inline constexpr unsigned char kHwRspDuo  = 3;
inline constexpr unsigned char kHwRspDx   = 4;
inline constexpr unsigned char kHwRsp1B   = 6;   // API v3.14+
inline constexpr unsigned char kHwRspDxR2 = 7;   // API v3.15+
inline constexpr unsigned char kHwRsp1A   = 255;

enum ErrT : int {
    Err_Success             = 0,
    Err_Fail                = 1,
    Err_InvalidParam        = 2,
    Err_OutOfRange          = 3,
    Err_GainUpdateError     = 4,
    Err_RfUpdateError       = 5,
    Err_FsUpdateError       = 6,
    Err_HwError             = 7,
    Err_AliasingError       = 8,
    Err_AlreadyInitialised  = 9,
    Err_NotInitialised      = 10,
    Err_NotEnabled          = 11,
    Err_HwVerError          = 12,
    Err_OutOfMemError       = 13,
    Err_ServiceNotResponding = 14,
    Err_StartPending        = 15,
    Err_StopPending         = 16,
    Err_InvalidModeForDevice = 17,
    Err_MasterTrackingError = 18,
};

enum TunerSelectT : int {
    Tuner_Neither = 0,
    Tuner_A       = 1,
    Tuner_B       = 2,
    Tuner_Both    = 3,
};

enum RspDuoModeT : int {
    RspDuoMode_Unknown      = 0,
    RspDuoMode_Single_Tuner = 1,
    RspDuoMode_Dual_Tuner   = 2,
    RspDuoMode_Master       = 4,
    RspDuoMode_Slave        = 8,
};

enum TransferModeT : int {
    ISOCH = 0,
    BULK  = 1,
};

enum Bw_MHzT : int {
    BW_Undefined = 0,
    BW_0_200     = 200,
    BW_0_300     = 300,
    BW_0_600     = 600,
    BW_1_536     = 1536,
    BW_5_000     = 5000,
    BW_6_000     = 6000,
    BW_7_000     = 7000,
    BW_8_000     = 8000,
};

enum If_kHzT : int {
    IF_Undefined = -1,
    IF_Zero      = 0,
    IF_0_450     = 450,
    IF_1_620     = 1620,
    IF_2_048     = 2048,
};

enum LoModeT : int {
    LO_Undefined = 0,
    LO_Auto      = 1,
    LO_120MHz    = 2,
    LO_144MHz    = 3,
    LO_168MHz    = 4,
};

enum MinGainReductionT : int {
    EXTENDED_MIN_GR = 0,
    NORMAL_MIN_GR   = 20,
};

enum AgcControlT : int {
    AGC_DISABLE = 0,
    AGC_100HZ   = 1,
    AGC_50HZ    = 2,
    AGC_5HZ     = 3,
    AGC_CTRL_EN = 4,
};

enum AdsbModeT : int {
    ADSB_DECIMATION                = 0,
    ADSB_NO_DECIMATION_LOWPASS     = 1,
    ADSB_NO_DECIMATION_BANDPASS_2MHZ = 2,
    ADSB_NO_DECIMATION_BANDPASS_3MHZ = 3,
};

enum Rsp2_AntennaSelectT : int {
    Rsp2_ANTENNA_A = 5,
    Rsp2_ANTENNA_B = 6,
};

enum Rsp2_AmPortSelectT : int {
    Rsp2_AMPORT_2 = 0,
    Rsp2_AMPORT_1 = 1,
};

enum RspDuo_AmPortSelectT : int {
    RspDuo_AMPORT_2 = 0,
    RspDuo_AMPORT_1 = 1,
};

enum RspDx_AntennaSelectT : int {
    RspDx_ANTENNA_A = 0,
    RspDx_ANTENNA_B = 1,
    RspDx_ANTENNA_C = 2,
};

enum RspDx_HdrModeBwT : int {
    RspDx_HDRMODE_BW_0_200 = 0,
    RspDx_HDRMODE_BW_0_500 = 1,
    RspDx_HDRMODE_BW_1_200 = 2,
    RspDx_HDRMODE_BW_1_700 = 3,
};

enum ReasonForUpdateT : uint32_t {
    Update_None                       = 0x00000000u,
    Update_Dev_Fs                     = 0x00000001u,
    Update_Dev_Ppm                    = 0x00000002u,
    Update_Dev_SyncUpdate             = 0x00000004u,
    Update_Dev_ResetFlags             = 0x00000008u,
    Update_Rsp1a_BiasTControl         = 0x00000010u,
    Update_Rsp1a_RfNotchControl       = 0x00000020u,
    Update_Rsp1a_RfDabNotchControl    = 0x00000040u,
    Update_Rsp2_BiasTControl          = 0x00000080u,
    Update_Rsp2_AmPortSelect          = 0x00000100u,
    Update_Rsp2_AntennaControl        = 0x00000200u,
    Update_Rsp2_RfNotchControl        = 0x00000400u,
    Update_Rsp2_ExtRefControl         = 0x00000800u,
    Update_RspDuo_ExtRefControl       = 0x00001000u,
    Update_Master_Initialised         = 0x00002000u,
    Update_Tuner_Gr                   = 0x00008000u,
    Update_Tuner_GrLimits             = 0x00010000u,
    Update_Tuner_Frf                  = 0x00020000u,
    Update_Tuner_BwType               = 0x00040000u,
    Update_Tuner_IfType               = 0x00080000u,
    Update_Tuner_DcOffset             = 0x00100000u,
    Update_Tuner_LoMode               = 0x00200000u,
    Update_Ctrl_DCoffsetIQimbalance   = 0x00400000u,
    Update_Ctrl_Decimation            = 0x00800000u,
    Update_Ctrl_Agc                   = 0x01000000u,
    Update_Ctrl_AdsbMode              = 0x02000000u,
    Update_Ctrl_OverloadMsgAck        = 0x04000000u,
    Update_RspDuo_BiasTControl        = 0x08000000u,
    Update_RspDuo_AmPortSelect        = 0x10000000u,
    Update_RspDuo_Tuner1AmNotchControl = 0x20000000u,
    Update_RspDuo_RfNotchControl      = 0x40000000u,
    Update_RspDuo_RfDabNotchControl   = 0x80000000u,
};

enum ReasonForUpdateExtension1T : uint32_t {
    Update_Ext1_None                  = 0x00000000u,
    Update_RspDx_HdrEnable            = 0x00000001u,
    Update_RspDx_BiasTControl         = 0x00000002u,
    Update_RspDx_AntennaControl       = 0x00000004u,
    Update_RspDx_RfNotchControl       = 0x00000008u,
    Update_RspDx_RfDabNotchControl    = 0x00000010u,
    Update_RspDx_HdrBw                = 0x00000020u,
};

enum EventT : int {
    Event_GainChange          = 0,
    Event_PowerOverloadChange = 1,
    Event_DeviceRemoved       = 2,
    Event_RspDuoModeChange    = 3,
    Event_DeviceFailure       = 4,
};

enum PowerOverloadCbEventIdT : int {
    Overload_Detected  = 0,
    Overload_Corrected = 1,
};

enum RspDuoModeCbEventIdT : int {
    RspDuoMode_MasterInitialised     = 0,
    RspDuoMode_SlaveAttached         = 1,
    RspDuoMode_SlaveDetached         = 2,
    RspDuoMode_SlaveInitialised      = 3,
    RspDuoMode_SlaveUninitialised    = 4,
    RspDuoMode_MasterDllDisappeared  = 5,
    RspDuoMode_SlaveDllDisappeared   = 6,
};

// Device-level parameter structs (sdrplay_api_dev.h, rsp1a/rsp2/rspDuo/rspDx.h)
struct FsFreqT {
    double fsHz;
    unsigned char syncUpdate;
    unsigned char reCal;
};

struct SyncUpdateT {
    unsigned int sampleNum;
    unsigned int period;
};

struct ResetFlagsT {
    unsigned char resetGainUpdate;
    unsigned char resetRfUpdate;
    unsigned char resetFsUpdate;
};

struct Rsp1aParamsT {
    unsigned char rfNotchEnable;
    unsigned char rfDabNotchEnable;
};

struct Rsp2ParamsT {
    unsigned char extRefOutputEn;
};

struct RspDuoParamsT {
    int extRefOutputEn;
};

struct RspDxParamsT {
    unsigned char hdrEnable;
    unsigned char biasTEnable;
    RspDx_AntennaSelectT antennaSel;
    unsigned char rfNotchEnable;
    unsigned char rfDabNotchEnable;
};

struct DevParamsT {
    double ppm;
    FsFreqT fsFreq;
    SyncUpdateT syncUpdate;
    ResetFlagsT resetFlags;
    TransferModeT mode;
    unsigned int samplesPerPkt;
    Rsp1aParamsT rsp1aParams;
    Rsp2ParamsT rsp2Params;
    RspDuoParamsT rspDuoParams;
    RspDxParamsT rspDxParams;
};

// Tuner & control structs (sdrplay_api_tuner.h, sdrplay_api_control.h, sdrplay_api_rx_channel.h)
struct GainValuesT {
    float curr;
    float max;
    float min;
};

struct GainT {
    int gRdB;
    unsigned char LNAstate;
    unsigned char syncUpdate;
    MinGainReductionT minGr;
    GainValuesT gainVals;
};

struct RfFreqT {
    double rfHz;
    unsigned char syncUpdate;
};

struct DcOffsetTunerT {
    unsigned char dcCal;
    unsigned char speedUp;
    int trackTime;
    int refreshRateTime;
};

struct TunerParamsT {
    Bw_MHzT bwType;
    If_kHzT ifType;
    LoModeT loMode;
    GainT gain;
    RfFreqT rfFreq;
    DcOffsetTunerT dcOffsetTuner;
};

struct DcOffsetT {
    unsigned char DCenable;
    unsigned char IQenable;
};

struct DecimationT {
    unsigned char enable;
    unsigned char decimationFactor;
    unsigned char wideBandSignal;
};

struct AgcT {
    AgcControlT enable;
    int setPoint_dBfs;
    unsigned short attack_ms;
    unsigned short decay_ms;
    unsigned short decay_delay_ms;
    unsigned short decay_threshold_dB;
    int syncUpdate;
};

struct ControlParamsT {
    DcOffsetT dcOffset;
    DecimationT decimation;
    AgcT agc;
    AdsbModeT adsbMode;
};

struct Rsp1aTunerParamsT {
    unsigned char biasTEnable;
};

struct Rsp2TunerParamsT {
    unsigned char biasTEnable;
    Rsp2_AmPortSelectT amPortSel;
    Rsp2_AntennaSelectT antennaSel;
    unsigned char rfNotchEnable;
};

struct RspDuoTunerParamsT {
    unsigned char biasTEnable;
    RspDuo_AmPortSelectT tuner1AmPortSel;
    unsigned char tuner1AmNotchEnable;
    unsigned char rfNotchEnable;
    unsigned char rfDabNotchEnable;
};

struct RspDxTunerParamsT {
    RspDx_HdrModeBwT hdrBw;
};

struct RxChannelParamsT {
    TunerParamsT tunerParams;
    ControlParamsT ctrlParams;
    Rsp1aTunerParamsT rsp1aTunerParams;
    Rsp2TunerParamsT rsp2TunerParams;
    RspDuoTunerParamsT rspDuoTunerParams;
    RspDxTunerParamsT rspDxTunerParams;
};

// Device & top-level params structs (sdrplay_api.h)
// On 64-bit ABIs, `valid` occupies byte 76 (inside the 4-byte alignment padding before `double rspDuoSampleFreq` at
// byte 80), so this layout is ABI-identical across SDRplay API 3.07 (no valid) and 3.08–3.15 (with valid).
struct DeviceT {
    char SerNo[kMaxSerNoLen];
    unsigned char hwVer;
    TunerSelectT tuner;
    RspDuoModeT rspDuoMode;
    unsigned char valid;
    double rspDuoSampleFreq;
    void* dev;
};

struct DeviceParamsT {
    DevParamsT* devParams;
    RxChannelParamsT* rxChannelA;
    RxChannelParamsT* rxChannelB;
};

// Callback structs (sdrplay_api_callback.h)
struct StreamCbParamsT {
    unsigned int firstSampleNum;
    int grChanged;
    int rfChanged;
    int fsChanged;
    unsigned int numSamples;
};

struct GainCbParamT {
    unsigned int gRdB;
    unsigned int lnaGRdB;
    double currGain;
};

struct PowerOverloadCbParamT {
    PowerOverloadCbEventIdT powerOverloadChangeType;
};

struct RspDuoModeCbParamT {
    RspDuoModeCbEventIdT modeChangeType;
};

union EventParamsT {
    GainCbParamT gainParams;
    PowerOverloadCbParamT powerOverloadParams;
    RspDuoModeCbParamT rspDuoModeParams;
};

using StreamCallback_t = void (*)(short* xi, short* xq, StreamCbParamsT* params,
                                  unsigned int numSamples, unsigned int reset, void* cbContext);
using EventCallback_t  = void (*)(EventT eventId, TunerSelectT tuner, EventParamsT* params, void* cbContext);

struct CallbackFnsT {
    StreamCallback_t StreamACbFn;
    StreamCallback_t StreamBCbFn;
    EventCallback_t EventCbFn;
};

// The library's functions, found by name when it is loaded.
struct ApiTable {
    ErrT (*Open)(void) = nullptr;
    ErrT (*Close)(void) = nullptr;
    ErrT (*ApiVersion)(float* apiVer) = nullptr;
    ErrT (*LockDeviceApi)(void) = nullptr;
    ErrT (*UnlockDeviceApi)(void) = nullptr;
    ErrT (*GetDevices)(DeviceT* devices, unsigned int* numDevs, unsigned int maxDevs) = nullptr;
    ErrT (*SelectDevice)(DeviceT* device) = nullptr;
    ErrT (*ReleaseDevice)(DeviceT* device) = nullptr;
    const char* (*GetErrorString)(ErrT err) = nullptr;
    ErrT (*GetDeviceParams)(void* dev, DeviceParamsT** deviceParams) = nullptr;
    ErrT (*Init)(void* dev, CallbackFnsT* callbackFns, void* cbContext) = nullptr;
    ErrT (*Uninit)(void* dev) = nullptr;
    ErrT (*Update)(void* dev, TunerSelectT tuner, ReasonForUpdateT reasonForUpdate,
                   ReasonForUpdateExtension1T reasonForUpdateExt1) = nullptr;

    bool complete() const
    {
        return Open && Close && ApiVersion && LockDeviceApi && UnlockDeviceApi && GetDevices && SelectDevice &&
               ReleaseDevice && GetErrorString && GetDeviceParams && Init && Uninit && Update;
    }
};

} // namespace oss::sdrplay_abi
