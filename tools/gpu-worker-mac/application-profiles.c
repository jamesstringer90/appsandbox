#include "application-profiles.h"
#include <strings.h>

const ASBApplicationProfile asb_default_application_profile =
    {"", 0, {0x0, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}};

static const ASBApplicationProfile overrides[] = {
    {"SOTTR.exe", 9, {0x900000001, 0x100000001000001, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"ELEX2.exe", 9, {0x900000002, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"Prey.exe", 8, {0x900000003, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"VRally4.exe", 11, {0x900000004, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"tll.exe", 7, {0xc00000014, 0x100010001000000, 0x10000000000, 0x0, 0x101, 0x1002}},
    {"tll-l.exe", 9, {0xc00000014, 0x100010001000000, 0x10000000000, 0x0, 0x101, 0x1002}},
    {"u4.exe", 6, {0xc00000014, 0x100010001000000, 0x10000000000, 0x0, 0x101, 0x1002}},
    {"u4-l.exe", 8, {0xc00000014, 0x100010001000000, 0x10000000000, 0x0, 0x101, 0x1002}},
    {"tlou-i.exe", 10, {0xc00000015, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"tlou-i-l.exe", 12, {0xc00000015, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"tlou-ii.exe", 11, {0xc00000015, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"tlou-ii-l.exe", 13, {0xc00000015, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"GhostOfTsushima.exe", 19, {0x900000016, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"HorizonForbiddenWest.exe", 24, {0xe00000017, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"GoWR.exe", 8, {0x900000018, 0x100000001010100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"DS2.exe", 7, {0x900000019, 0x100000001010100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"AshesEscalation_DX12.exe", 24, {0x90000001a, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"AshesEscalation_DX11.exe", 24, {0x90000001a, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"AraHistoryUntold.exe", 20, {0x90000001d, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"witcher3.exe", 12, {0xd00000032, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"APlagueTaleRequiem_x64.exe", 26, {0x900000005, 0x100010001000000, 0x10000010000, 0x100000000, 0x101, 0x1002}},
    {"bf1.exe", 7, {0x300000006, 0x100000101000000, 0x10000000000, 0x100000000, 0x101, 0x106b}},
    {"bfv.exe", 7, {0x300000007, 0x100000101000000, 0x10000000000, 0x100000000, 0x101, 0x106b}},
    {"starwarsbattlefrontii.exe", 25, {0x300000008, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x106b}},
    {"MassEffectAndromeda.exe", 23, {0x300000028, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x106b}},
    {"Control_DX12.exe", 16, {0x40000000b, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"CONTROLResonant.exe", 19, {0x40000003b, 0x100000001000000, 0x10000000100, 0x100000000, 0x101, 0x1002}},
    {"MetroExodus.exe", 15, {0x90000000c, 0x101000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"Deathloop.exe", 13, {0x60000001e, 0x100000001000000, 0x10000000001, 0x100000000, 0x101, 0x106b}},
    {"PlanetCoaster2.exe", 18, {0x70000001f, 0x100000001000000, 0x10100000001, 0x100000000, 0x101, 0x1002}},
    {"JWE2.exe", 8, {0x700000020, 0x100000001000000, 0x10000000001, 0x100000000, 0x101, 0x1002}},
    {"JWE3.exe", 8, {0x700000020, 0x100000001000000, 0x10100000001, 0x100000000, 0x101, 0x1002}},
    {"MonsterHunterWorld.exe", 22, {0x800000021, 0x100000001000000, 0x10000000001, 0x100000000, 0x101, 0x1002}},
    {"Starfield.exe", 13, {0x900000022, 0x100000001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"afop.exe", 8, {0xa00000023, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"Outlaws.exe", 11, {0xa00000024, 0x100000001000100, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"ff7rebirth_.exe", 15, {0x100000025, 0x100000001000000, 0x1000000000000, 0x100000000, 0x101, 0x1002}},
    {"Wreckfest2.exe", 14, {0x900000026, 0x100000001000000, 0x10001000000, 0x100000000, 0x101, 0x1002}},
    {"AssettoCorsaEVO.exe", 19, {0x900000027, 0x100000001000000, 0x10100000000, 0x100000000, 0x101, 0x1002}},
    {"SWORN.exe", 9, {0x20000002b, 0x100000001000000, 0x10000000000, 0x100000001, 0x101, 0x1002}},
    {"HorizonZeroDawn.exe", 19, {0xe0000002c, 0x100000001000000, 0x10000000000, 0x100000100, 0x101, 0x1002}},
    {"SpaceEngineers2.exe", 19, {0x90000002d, 0x100000001000000, 0x10000000000, 0x100010000, 0x101, 0x10de}},
    {"tennis23.exe", 12, {0x90000002e, 0x1000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"Sunset.exe", 10, {0x100000002f, 0x1000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"Justice_rtx_demo.exe", 20, {0x100000031, 0x100010001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"Warhammer 40000 Space Marine 2 - Retail.exe", 43, {0x900000033, 0x100000001000000, 0x100010000000000, 0x100000000, 0x101, 0x1002}},
    {"Anno117.exe", 11, {0xf00000034, 0x100000001000000, 0x10000000000, 0x10100000000, 0x101, 0x1002}},
    {"CrimsonDesert.exe", 17, {0x900000035, 0x100000001000000, 0x10000000000, 0x100000000, 0x100, 0x1002}},
    {"RelicCardinal.exe", 17, {0x900000036, 0x100000001000000, 0x10000000000, 0x100000000, 0x1, 0x1002}},
    {"Spider-Man.exe", 14, {0x1000000037, 0x100000001000000, 0x10000000000, 0x100000000, 0x10101, 0x1002}},
    {"MilesMorales.exe", 16, {0x1000000038, 0x100000001000000, 0x10000000000, 0x100000000, 0x10101, 0x1002}},
    {"Spider-Man2.exe", 15, {0x1000000039, 0x100010001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
    {"PathOfExileSteam.exe", 20, {0x90000003a, 0x100000001000000, 0x10000000000, 0x100000000, 0x1, 0x1002}},
    {"MonsterHunterWilds.exe", 22, {0x50000003c, 0x100010001000000, 0x10000000000, 0x100000000, 0x101, 0x1002}},
};

const ASBApplicationProfile *asb_application_profile(const char *name,size_t size)
{
    if(size){
        for(size_t i=0;i<sizeof(overrides)/sizeof(overrides[0]);++i){
            const ASBApplicationProfile *entry=&overrides[i];
            if(size==entry->length&&strncasecmp(name,entry->name,size)==0)return entry;
        }
    }
    return &asb_default_application_profile;
}

static void set_marker_0(ASBApplicationProfile *profile)
{
    profile->properties[0]=(profile->properties[0]&~UINT64_C(0xffffffff00000000))|UINT64_C(0x500000000);
}

static void set_marker_1(ASBApplicationProfile *profile)
{
    profile->properties[0]=(profile->properties[0]&~UINT64_C(0xffffffff00000000))|UINT64_C(0x200000000);
}

static void set_marker_2(ASBApplicationProfile *profile)
{
    profile->properties[0]=(profile->properties[0]&~UINT64_C(0xffffffff00000000))|UINT64_C(0x200000000);
}

static void set_marker_3(ASBApplicationProfile *profile)
{
    profile->properties[0]=(profile->properties[0]&~UINT64_C(0xffffffff00000000))|UINT64_C(0xb00000000);
}

static void set_marker_4(ASBApplicationProfile *profile)
{
    profile->properties[0]=(profile->properties[0]&~UINT64_C(0xffffffff00000000))|UINT64_C(0xb00000000);
}

static void set_marker_5(ASBApplicationProfile *profile)
{
    profile->properties[0]=(profile->properties[0]&~UINT64_C(0xffffffff00000000))|UINT64_C(0xb00000000);
}

static void set_marker_6(ASBApplicationProfile *profile)
{
    profile->properties[3]=(profile->properties[3]&~UINT64_C(0xff000000000000))|UINT64_C(0x1000000000000);
}

static void set_marker_7(ASBApplicationProfile *profile)
{
    profile->properties[3]=(profile->properties[3]&~UINT64_C(0xff00000000000000))|UINT64_C(0x100000000000000);
}

static const struct {
    const char *name;
    uint64_t length,mode;
    void (*apply)(ASBApplicationProfile *);
} file_markers[] __attribute__((used)) = {
    {"re_chunk_000.pak", 16, 0, set_marker_0},
    {"UnityPlayer.dll", 15, 0, set_marker_1},
    {"UnityEngine.dll", 15, 0, set_marker_2},
    {"ShaderDataDX12.bin", 18, 0, set_marker_3},
    {"uplay_", 6, 0, set_marker_4},
    {"upc_", 4, 0, set_marker_5},
    {"nvngx_dlssg.dll", 15, 1, set_marker_6},
    {"nvngx_dlssd.dll", 15, 1, set_marker_7},
};
