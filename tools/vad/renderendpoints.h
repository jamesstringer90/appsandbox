#ifndef _APPSANDBOXVAD_RENDERENDPOINTS_H_
#define _APPSANDBOXVAD_RENDERENDPOINTS_H_

#include "topology.h"
#include "topofilter.h"
#include "wavefilter.h"

//=============================================================================
// Factory function declarations
//=============================================================================

NTSTATUS
CreateVadWaveMiniport
(
    _Out_       PUNKNOWN *,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN,
    _In_        POOL_FLAGS,
    _In_        PUNKNOWN,
    _In_opt_    PVOID,
    _In_        PENDPOINT_MINIPAIR
);

NTSTATUS
CreateVadTopologyMiniport
(
    _Out_       PUNKNOWN *,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN,
    _In_        POOL_FLAGS,
    _In_        PUNKNOWN,
    _In_opt_    PVOID,
    _In_        PENDPOINT_MINIPAIR
);

//=============================================================================
// Speaker physical connections (wave bridge → topology bridge)
//=============================================================================

/*********************************************************************
* Topology/Wave bridge connection for speaker (internal)             *
*                                                                    *
*              +------+                +------+                      *
*              | Wave |                | Topo |                      *
*              |      |                |      |                      *
* System   --->|0    1|--------------->|0    1|---> Line Out         *
*              |      |                |      |                      *
*              +------+                +------+                      *
*********************************************************************/

static
PHYSICALCONNECTIONTABLE SpeakerTopologyPhysicalConnections[] =
{
    {
        KSPIN_TOPO_WAVEOUT_SOURCE,
        KSPIN_WAVE_RENDER_SOURCE,
        CONNECTIONTYPE_WAVE_OUTPUT
    }
};

//=============================================================================
// Speaker endpoint miniport pair
//=============================================================================

static
ENDPOINT_MINIPAIR SpeakerEndpoint =
{
    eSpeakerDevice,
    L"TopologySpeaker",                                     // must match KSNAME_TopologySpeaker in INF
    CreateVadTopologyMiniport,
    &SpeakerTopoFilterDescriptor,
    0, NULL,                                                // interface properties
    L"WaveSpeaker",                                         // must match KSNAME_WaveSpeaker in INF
    CreateVadWaveMiniport,
    &SpeakerWaveFilterDescriptor,
    0,                                                      // interface properties
    NULL,
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

static PHYSICALCONNECTIONTABLE MicrophoneConnections[] = {
    { 1, 1, CONNECTIONTYPE_TOPOLOGY_OUTPUT }
};
static ENDPOINT_MINIPAIR MicrophoneEndpoint = {
    eMicrophoneDevice, L"TopologyMicrophone", CreateVadTopologyMiniport, &MicrophoneTopologyFilter,
    0, NULL, ASB_VAD_MIC_WAVE, CreateVadWaveMiniport, &MicrophoneWaveFilter, 0, NULL, 1,
    MicrophoneFormats, SIZEOF_ARRAY(MicrophoneFormats), MicrophoneConnections,
    SIZEOF_ARRAY(MicrophoneConnections), ENDPOINT_NO_FLAGS
};

static PENDPOINT_MINIPAIR g_Endpoints[] = { &SpeakerEndpoint, &MicrophoneEndpoint };
#define g_cEndpoints SIZEOF_ARRAY(g_Endpoints)
#define g_MaxMiniports (g_cEndpoints * 2)

#endif
