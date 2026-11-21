// ConvictionTinnitus - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe:
// retail 1.04 and the Ubisoft Connect 2015 build; the addresses in comments are retail).
//
// Gunfire you hear (yours, your partner's, the guards') builds up a ringing in your ears and muffles the
// rest of the game's sound. Each shot adds to it, less the further away it is; silenced shots add little,
// explosions a lot. Once the shooting stops it fades away.
//
// Hearing (see notes\tinnitus.md):
//   * Gunfire: the weapon's MakeNoise call at 0x5409FA (call [edx+0x314]; radius, event, location*,
//     instigator, source). Silenced = the weapon's IsSilenced (0x53ED04): guards' shots are always event
//     0x33, silencer or not, so the event alone misses them. Explosions: the MakeNoise call at 0x51DDF0, event 0x31.
//     Both calls are redirected through a thunk that reads the arguments and then calls MakeNoise as before.
//   * The listener is the local player's pawn (UGameEngine local controller +0x388, location +0x94).
// Sound (XAudio2 2.4, created by the game with CoCreateInstance):
//   * CoCreateInstance is hooked in the exe's import table to catch the engine and patch its vtable.
//   * Right after the game's mastering voice is created the mod adds a submix voice with a low-pass filter
//     ("world") in front of it, and a looping source voice for the ringing that goes straight to the
//     mastering voice. Every game voice that would send to the mastering voice sends to "world" instead.
//   * The ringing is a synthesized tone, or ConvictionTinnitus.wav next to the ASI (PCM 16-bit) if present.
//     The game's own ear-ringing event (Play_sfx_S3_EarShred) has no audio in the shipped sound banks.
//
// Co-op: the mod only reads noises and positions and changes this PC's audio output, never the simulation,
// so it is safe in co-op and each player can set it differently.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SCC_LOG_LOCK
#include "scc.h"

using scc::g_log;
using scc::g_ini;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;
using scc::CheckBytes;
using scc::PatchSlot;
using scc::WriteCodeAtomic;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR). Comments give retail 1.04
// addresses; ResolveAddresses picks the running build's (0 = unknown build).
// ---------------------------------------------------------------------------------------------
DWORD CALL_GunNoise = 0;                        // call [edx+0x314] (MakeNoise), ecx = weapon
DWORD CALL_BlastNoise = 0;                      // call [eax+0x314] (MakeNoise), event 0x31 / 0x32
DWORD VT_GameEngine = 0;
constexpr DWORD SLOT_Tick = 0x5C;               // void __thiscall(engine, float dt), ret 4
DWORD FN_Tick = 0;
constexpr DWORD SLOT_LocalController = 0x128;   // APlayerController* __thiscall(engine)
DWORD FN_LocalController = 0;
DWORD FN_GetAIManager = 0;                      // AEAIManager* __cdecl()
DWORD FN_IsSilenced = 0;                        // BOOL __thiscall(weapon)
constexpr DWORD AIM_LevelInfo = 0x130;
constexpr DWORD LI_TimeSeconds = 0x688;
constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ACTOR_Flags64 = 0x64;           // 0x100000 player pawn
constexpr DWORD ACTOR_Location = 0x94;
DWORD IAT_CoCreateInstance = 0;
DWORD SIG_GunArgs = 0, SIG_BlastArgs = 0, SIG_GunSilenced = 0;

void ResolveAddresses() {  //                retail 1.04   Ubisoft 2015
    CALL_GunNoise = scc::VA(0x005409FA, 0x00541109);
    CALL_BlastNoise = scc::VA(0x0051DDF0, 0x0051E4BD);
    VT_GameEngine = scc::VA(0x010B7FEC, 0x010B8044);
    FN_Tick = scc::VA(0x0079F0D9, 0x0079F601);
    FN_LocalController = scc::VA(0x00796F8A, 0x00797210);
    FN_GetAIManager = scc::VA(0x005817C7, 0x00581D3F);
    FN_IsSilenced = scc::VA(0x0053ED04, 0x0053F433);
    IAT_CoCreateInstance = scc::VA(0x00F29C0C, 0x00F29C10);
    SIG_GunArgs = scc::VA(0x005409E1, 0x005410F0);
    SIG_BlastArgs = scc::VA(0x0051DDE4, 0x0051E4B1);
    SIG_GunSilenced = scc::VA(0x00540995, 0x005410A4);
}

constexpr int EV_Silenced = 0x35;
constexpr int EV_Explosion = 0x31;

struct Sig {
    const DWORD* va;
    const char* hex;     // retail 1.04
    const char* hexUbi;  // Ubisoft 2015 (rel32 / absolute operands differ), null = same as retail
    const char* what;
};
const Sig kSigs[] = {
    {&SIG_GunArgs, "D9 83 48 08 00 00 8B 13 53 50 8D 84 24 C8 00 00 00 50 51 51 8B CB D9 1C 24", nullptr,
     "gunfire noise args"},
    {&SIG_BlastArgs, "D9 05 DC 7A 00 01 8B 01 51 D9 1C 24", "D9 05 14 7B 00 01 8B 01 51 D9 1C 24", "explosion noise args"},
    {&FN_Tick, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", nullptr, "UGameEngine::Tick"},
    {&FN_LocalController, "8B 81 9C 01 00 00 56 33 F6 3B C6 75", nullptr, "GetLocalController"},
    {&FN_GetAIManager, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "E8 65 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3",
     "AIManager accessor"},
    {&FN_IsSilenced, "56 8B F1 F6 86 54 08 00 00 10 74 05 33 C0 40 5E C3", nullptr, "IsSilenced"},
    {&SIG_GunSilenced, "8B CB E8 68 E3 FF FF", "8B CB E8 88 E3 FF FF", "gunfire noise: IsSilenced(weapon)"},
};

// ---------------------------------------------------------------------------------------------
// XAudio2 2.4 (the 2.4-2.7 voice layout: send descriptors and output filters). Own minimal declarations:
// the SDK's xaudio2.h is 2.8+, whose engine vtable differs.
// ---------------------------------------------------------------------------------------------
const GUID CLSID_XAudio2_4 = {0x03219e78, 0x5bc3, 0x44d1, {0xb9, 0x2e, 0xf6, 0x3d, 0x89, 0xcc, 0x65, 0x26}};
const GUID IID_IXAudio2_ = {0x8bcf1f58, 0x9fe7, 0x4583, {0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb}};

struct SendDesc {
    UINT32 flags;
    void* voice;
};
struct Sends {
    UINT32 count;
    SendDesc* sends;
};
struct FilterParams {
    int type;  // 0 low pass
    float frequency;
    float oneOverQ;
};
struct VoiceDetails {
    UINT32 flags, channels, rate;
};
struct XBuffer {
    UINT32 flags, bytes;
    const BYTE* data;
    UINT32 playBegin, playLength, loopBegin, loopLength, loopCount;
    void* context;
};

// IXAudio2
constexpr int E_Release = 2, E_CreateSource = 8, E_CreateSubmix = 9, E_CreateMaster = 10;
// IXAudio2Voice
constexpr int V_GetDetails = 0, V_SetOutputVoices = 1, V_SetFilter = 8, V_SetOutputFilter = 10,
              V_GetOutputFilter = 11, V_SetVolume = 12, V_SetOutputMatrix = 16, V_GetOutputMatrix = 17,
              V_Destroy = 18;
// IXAudio2SourceVoice
constexpr int S_Start = 19, S_Submit = 21;

constexpr UINT32 VOICE_USEFILTER = 0x8;
constexpr UINT32 LOOP_INFINITE = 255;
constexpr UINT32 kWorldStage = 0xFFFFFFF0u;  // after every submix the game makes
constexpr float kMaxFilterFreq = 1.0f;

inline void** Vt(void* obj) { return *reinterpret_cast<void***>(obj); }
template <class F> F Fn(void* obj, int slot) { return reinterpret_cast<F>(Vt(obj)[slot]); }

using CreateSourceFn = HRESULT(__stdcall*)(void*, void**, const WAVEFORMATEX*, UINT32, float, void*, const Sends*, const void*);
using CreateSubmixFn = HRESULT(__stdcall*)(void*, void**, UINT32, UINT32, UINT32, UINT32, const Sends*, const void*);
using CreateMasterFn = HRESULT(__stdcall*)(void*, void**, UINT32, UINT32, UINT32, UINT32, const void*);
using ReleaseFn = ULONG(__stdcall*)(void*);
using GetDetailsFn = void(__stdcall*)(void*, VoiceDetails*);
using SetOutputVoicesFn = HRESULT(__stdcall*)(void*, const Sends*);
using SetFilterFn = HRESULT(__stdcall*)(void*, const FilterParams*, UINT32);
using SetOutputFilterFn = HRESULT(__stdcall*)(void*, void*, const FilterParams*, UINT32);
using GetOutputFilterFn = void(__stdcall*)(void*, void*, FilterParams*);
using SetVolumeFn = HRESULT(__stdcall*)(void*, float, UINT32);
using SetOutputMatrixFn = HRESULT(__stdcall*)(void*, void*, UINT32, UINT32, const float*, UINT32);
using GetOutputMatrixFn = void(__stdcall*)(void*, void*, UINT32, UINT32, float*);
using DestroyFn = void(__stdcall*)(void*);
using StartFn = HRESULT(__stdcall*)(void*, UINT32, UINT32);
using SubmitFn = HRESULT(__stdcall*)(void*, const XBuffer*, const void*);
using CoCreateFn = HRESULT(__stdcall*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);

// ---------------------------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------------------------
struct Config {
    float sensitivity = 1.0f;  // x
    float fade = 12.0f;        // s from full ringing to silence
    float distance = 0.25f;    // how much distance weakens a shot
    float ringing = 100.0f;    // % volume of the ringing
    float muffle = 80.0f;      // % how much the game's sound is muffled at full ringing
    float silenced = 15.0f;    // % of a loud shot
    float explosions = 8.0f;   // x a loud shot
    float pitch = 4200.0f;     // Hz (start-up only)
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];

float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionTinnitus.ini", g_dir);
    g_cfg.sensitivity = Clamp(ReadFloat("MAIN", "Sensitivity", 1.0f), 0.0f, 10.0f);
    g_cfg.fade = Clamp(ReadFloat("MAIN", "Fade", 12.0f), 0.5f, 300.0f);
    g_cfg.distance = Clamp(ReadFloat("MAIN", "Distance", 0.25f), 0.0f, 4.0f);
    g_cfg.ringing = Clamp(ReadFloat("Sound", "Ringing", 100.0f), 0.0f, 300.0f);
    g_cfg.muffle = Clamp(ReadFloat("Sound", "Muffle", 80.0f), 0.0f, 100.0f);
    g_cfg.pitch = Clamp(ReadFloat("Sound", "Pitch", 4200.0f), 500.0f, 12000.0f);
    g_cfg.silenced = Clamp(ReadFloat("Shots", "Silenced", 15.0f), 0.0f, 400.0f);
    g_cfg.explosions = Clamp(ReadFloat("Shots", "Explosions", 8.0f), 0.0f, 100.0f);
    g_cfg.log = GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0;
}

void LogSettings(const char* what) {
    Log("%s: Sensitivity=%.2f Fade=%.1f Distance=%.2f Ringing=%.0f Muffle=%.0f Pitch=%.0f Silenced=%.0f "
        "Explosions=%.1f", what, g_cfg.sensitivity, g_cfg.fade, g_cfg.distance, g_cfg.ringing, g_cfg.muffle,
        g_cfg.pitch, g_cfg.silenced, g_cfg.explosions);
}

// ---------------------------------------------------------------------------------------------
// Ear state (game thread: the noise hooks and the engine tick)
// ---------------------------------------------------------------------------------------------
constexpr float kShotDose = 0.035f;  // a loud shot at your ear, Sensitivity 1
constexpr float kHold = 0.75f;       // s after the last shot before the ringing starts to fade
constexpr float kAttack = 0.12f;     // s for the heard level to catch up (no clicks)
constexpr float kMinCutoff = 350.0f; // Hz at full ringing, Muffle 100

float g_level = 0.0f;       // 0..1 ringing built up
float g_heard = 0.0f;       // g_level smoothed
float g_sinceShot = 1e9f;   // game seconds since the last shot that counted
bool g_haveEar = false;     // g_ear holds the local pawn's location this frame
float g_ear[3];
int g_shotLines = 0;
constexpr int kMaxShotLines = 300;

// One noise heard: event, location, the noise's radius (how far guards hear it).
void Heard(int ev, const float* at, float radius, bool blast, bool silenced = false) {
    if (!g_haveEar || !at) return;
    float dx = at[0] - g_ear[0], dy = at[1] - g_ear[1], dz = at[2] - g_ear[2];
    float d = sqrtf(dx * dx + dy * dy + dz * dz);
    // Ears reach further than the guards' hearing radius the noise carries.
    float reach = radius > 0.0f && radius < 1.0e6f ? radius : 4000.0f;
    silenced = !blast && (silenced || ev == EV_Silenced);
    reach = blast ? fmaxf(reach * 2.0f, 6000.0f) : silenced ? fmaxf(reach, 1500.0f) : fmaxf(reach * 1.5f, 4000.0f);
    if (d > reach) return;
    float weight = blast ? g_cfg.explosions : silenced ? g_cfg.silenced / 100.0f : 1.0f;
    float closeness = 1.0f / (1.0f + g_cfg.distance * d / 1000.0f);  // d in cm: Distance 1 halves it at 10 m
    float dose = Clamp(kShotDose * g_cfg.sensitivity * weight * closeness, 0.0f, 1.0f);
    if (dose <= 0.0f) return;
    g_level = 1.0f - (1.0f - g_level) * (1.0f - dose);
    g_sinceShot = 0.0f;
    if (g_shotLines < kMaxShotLines) {
        ++g_shotLines;
        Log("%s 0x%02X %.1f m away (radius %.0f): +%.3f -> %.2f", blast ? "Explosion" : silenced ? "Silenced shot" : "Shot", ev, d / 100.0f,
            radius, dose, g_level);
    }
}

// Thunk targets (pushad frame). args: radius, event, location*, instigator, source.
using IsSilencedFn = BOOL(__thiscall*)(void* weapon);

void __cdecl OnGunNoise(DWORD* args) {
    __try {
        // args[4] = the weapon (source). Ask it: the event is 0x33 for every guard's shot.
        int ev = static_cast<int>(args[1]);
        bool silenced = ev == EV_Silenced ||
                        (args[4] && reinterpret_cast<IsSilencedFn>(FN_IsSilenced)(reinterpret_cast<void*>(args[4])) != 0);
        Heard(ev, reinterpret_cast<const float*>(args[2]), *reinterpret_cast<float*>(&args[0]), false, silenced);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
void __cdecl OnBlastNoise(DWORD* args) {
    __try {
        if (static_cast<int>(args[1]) == EV_Explosion)
            Heard(EV_Explosion, reinterpret_cast<const float*>(args[2]), *reinterpret_cast<float*>(&args[0]), true);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

DWORD g_gunNext = 0;    // 0 = MakeNoise through the vtable, else another mod's hook at this call
DWORD g_blastNext = 0;

// call site: E8 thunk + 90. On entry [esp] = return, [esp+4] = the MakeNoise arguments; edx / eax = vtable.
__declspec(naked) void Thunk_GunNoise() {
    __asm {
        pushad
        lea eax, [esp + 36]
        push eax
        call OnGunNoise
        add esp, 4
        popad
        cmp dword ptr [g_gunNext], 0
        je vt
        jmp dword ptr [g_gunNext]
    vt:
        jmp dword ptr [edx + 0x314]
    }
}
__declspec(naked) void Thunk_BlastNoise() {
    __asm {
        pushad
        lea eax, [esp + 36]
        push eax
        call OnBlastNoise
        add esp, 4
        popad
        cmp dword ptr [g_blastNext], 0
        je vt
        jmp dword ptr [g_blastNext]
    vt:
        jmp dword ptr [eax + 0x314]
    }
}

// ---------------------------------------------------------------------------------------------
// Audio (game and audio threads: g_audio guards the voices)
// ---------------------------------------------------------------------------------------------
CRITICAL_SECTION g_audio;
void* g_engine = nullptr;
void* g_master = nullptr;
void* g_world = nullptr;  // filtered submix in front of the mastering voice
void* g_ring = nullptr;   // the ringing, straight to the mastering voice
UINT32 g_masterRate = 48000;
BYTE* g_pcm = nullptr;    // looping ringing buffer (never freed while a voice may play it)
UINT32 g_pcmBytes = 0;
WAVEFORMATEX g_pcmFmt = {};
float g_setVol = -1.0f, g_setRing = -1.0f, g_setFreq = -1.0f;

CoCreateFn g_coNext = nullptr;
// Method originals, one set per vtable: a recreated engine or voice can come with a new vtable (the
// XAudio2 DLL unloaded and loaded again elsewhere), or the same one with the hooks gone (loaded again
// at the same address). Entries are added under g_audio and never removed; the hooks read them
// without the lock (an entry is complete before its slots point at the hooks).
constexpr int kMaxVts = 8;
struct EngineVt {
    void** vt;
    ReleaseFn release;
    CreateSourceFn createSource;
    CreateSubmixFn createSubmix;
    CreateMasterFn createMaster;
};
EngineVt g_evts[kMaxVts] = {};
volatile LONG g_evtCount = 0;

struct MasterVt {
    void** vt;
    DestroyFn destroy;
};
MasterVt g_mvts[kMaxVts] = {};
volatile LONG g_mvtCount = 0;

struct VoiceVt {
    void** vt;
    SetOutputVoicesFn setOutputs;
    SetOutputFilterFn setOutFilter;
    GetOutputFilterFn getOutFilter;
    SetOutputMatrixFn setMatrix;
    GetOutputMatrixFn getMatrix;
};
VoiceVt g_vts[kMaxVts] = {};
volatile LONG g_vtCount = 0;

template <class T>
T* Entry(T* table, LONG count, void** vt) {
    for (LONG i = 0; i < count; ++i)
        if (table[i].vt == vt) return &table[i];
    return nullptr;
}
const VoiceVt* VtOf(void* voice) { return Entry(g_vts, g_vtCount, Vt(voice)); }
const EngineVt* EngineOf(void* engine) { return Entry(g_evts, g_evtCount, Vt(engine)); }
const MasterVt* MasterOf(void* master) { return Entry(g_mvts, g_mvtCount, Vt(master)); }

// The entry for vt to fill (re-)hooking it: the old one (stale originals) or a new one; null if full.
template <class T>
T* NewEntry(T* table, volatile LONG& count, void** vt) {
    if (T* e = Entry(table, count, vt)) return e;
    if (count >= kMaxVts) return nullptr;
    T* e = &table[count];
    memset(e, 0, sizeof(*e));
    e->vt = vt;
    return e;
}

bool Ours(void* v) { return v && (v == g_world || v == g_ring); }

// A game voice's destination: the mastering voice becomes "world".
void* Route(void* self, void* dest) { return g_world && dest == g_master && !Ours(self) ? g_world : dest; }

// Copy of a send list with the mastering voice (or the default, null list) replaced by "world".
struct RoutedSends {
    Sends s;
    SendDesc d[16];
};
const Sends* RouteSends(void* self, const Sends* in, RoutedSends& out) {
    if (!g_world || Ours(self)) return in;
    if (in && !in->count) return in;  // explicitly no outputs
    if (!in) {  // the default: the mastering voice
        out.d[0] = {0, g_world};
        out.s = {1, out.d};
        return &out.s;
    }
    if (in->count > 16) return in;
    for (UINT32 i = 0; i < in->count; ++i) {
        out.d[i] = in->sends[i];
        if (out.d[i].voice == g_master) out.d[i].voice = g_world;
    }
    out.s = {in->count, out.d};
    return &out.s;
}

HRESULT __stdcall Hook_SetOutputVoices(void* self, const Sends* s) {
    const VoiceVt* v = VtOf(self);
    RoutedSends r;
    return v->setOutputs(self, RouteSends(self, s, r));
}
HRESULT __stdcall Hook_SetOutputFilter(void* self, void* dest, const FilterParams* p, UINT32 op) {
    return VtOf(self)->setOutFilter(self, Route(self, dest), p, op);
}
void __stdcall Hook_GetOutputFilter(void* self, void* dest, FilterParams* p) {
    VtOf(self)->getOutFilter(self, Route(self, dest), p);
}
HRESULT __stdcall Hook_SetOutputMatrix(void* self, void* dest, UINT32 src, UINT32 dst, const float* m, UINT32 op) {
    return VtOf(self)->setMatrix(self, Route(self, dest), src, dst, m, op);
}
void __stdcall Hook_GetOutputMatrix(void* self, void* dest, UINT32 src, UINT32 dst, float* m) {
    VtOf(self)->getMatrix(self, Route(self, dest), src, dst, m);
}

HMODULE ModuleOf(const void* p) {
    HMODULE m = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCSTR>(p), &m);
    return m;
}

// Whether vt needs (re-)hooking at slot: not yet ours, and either new to us or holding the DLL's own
// function again (reloaded at the same address). A known vtable whose slot points elsewhere has a
// hook stacked on ours: leave it, it still calls ours.
template <class T>
bool NeedsHook(T* table, LONG count, void** vt, int slot, void* hook) {
    if (vt[slot] == hook) return false;
    if (!Entry(table, count, vt)) return true;
    HMODULE m = ModuleOf(vt);
    return m && ModuleOf(vt[slot]) == m;
}

void HookVoiceVt(void* voice, const char* what) {
    void** vt = Vt(voice);
    if (!NeedsHook(g_vts, g_vtCount, vt, V_SetOutputVoices, reinterpret_cast<void*>(&Hook_SetOutputVoices))) return;
    VoiceVt* e = NewEntry(g_vts, g_vtCount, vt);
    if (!e) {
        Log("%s voice vtable %p: too many vtables, not hooked", what, vt);
        return;
    }
    VoiceVt& v = *e;
    v.setOutputs = reinterpret_cast<SetOutputVoicesFn>(vt[V_SetOutputVoices]);
    v.setOutFilter = reinterpret_cast<SetOutputFilterFn>(vt[V_SetOutputFilter]);
    v.getOutFilter = reinterpret_cast<GetOutputFilterFn>(vt[V_GetOutputFilter]);
    v.setMatrix = reinterpret_cast<SetOutputMatrixFn>(vt[V_SetOutputMatrix]);
    v.getMatrix = reinterpret_cast<GetOutputMatrixFn>(vt[V_GetOutputMatrix]);
    if (e == &g_vts[g_vtCount]) InterlockedIncrement(&g_vtCount);  // visible before the slots point at the hooks
    DWORD b = reinterpret_cast<DWORD>(vt);
    bool ok = PatchSlot(b, V_SetOutputVoices * 4, reinterpret_cast<void*>(&Hook_SetOutputVoices)) &&
              PatchSlot(b, V_SetOutputFilter * 4, reinterpret_cast<void*>(&Hook_SetOutputFilter)) &&
              PatchSlot(b, V_GetOutputFilter * 4, reinterpret_cast<void*>(&Hook_GetOutputFilter)) &&
              PatchSlot(b, V_SetOutputMatrix * 4, reinterpret_cast<void*>(&Hook_SetOutputMatrix)) &&
              PatchSlot(b, V_GetOutputMatrix * 4, reinterpret_cast<void*>(&Hook_GetOutputMatrix));
    Log("%s voice vtable %p: %s", what, vt, ok ? "hooked" : "PATCH FAILED");
}

// ---- the ringing sound ----
bool LoadWav(const char* path) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD size = GetFileSize(f, nullptr), got = 0;
    BYTE* b = size > 44 && size < 64u * 1024 * 1024 ? static_cast<BYTE*>(malloc(size)) : nullptr;
    bool ok = b && ReadFile(f, b, size, &got, nullptr) && got == size;
    CloseHandle(f);
    if (!ok || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) {
        free(b);
        return false;
    }
    const BYTE* fmt = nullptr;
    const BYTE* data = nullptr;
    DWORD dataLen = 0;
    for (DWORD p = 12; p + 8 <= size;) {
        DWORD len = *reinterpret_cast<const DWORD*>(b + p + 4);
        if (len > size - p - 8) len = size - p - 8;
        if (!memcmp(b + p, "fmt ", 4) && len >= 16) fmt = b + p + 8;
        if (!memcmp(b + p, "data", 4)) data = b + p + 8, dataLen = len;
        p += 8 + len + (len & 1);
    }
    WAVEFORMATEX w = {};
    if (fmt) memcpy(&w, fmt, 16);
    if (!fmt || !data || w.wFormatTag != WAVE_FORMAT_PCM || w.wBitsPerSample != 16 || w.nChannels < 1 ||
        w.nChannels > 2 || w.nSamplesPerSec < 8000 || w.nSamplesPerSec > 192000 || dataLen < w.nBlockAlign * 100u) {
        free(b);
        Log("%s: not a 16-bit PCM WAV, using the built-in ringing", path);
        return false;
    }
    g_pcm = static_cast<BYTE*>(malloc(dataLen));
    memcpy(g_pcm, data, dataLen);
    g_pcmBytes = dataLen - dataLen % w.nBlockAlign;
    g_pcmFmt = w;
    g_pcmFmt.cbSize = 0;
    free(b);
    Log("Ringing from %s: %u Hz, %u ch, %.1f s", path, w.nSamplesPerSec, w.nChannels,
        static_cast<double>(g_pcmBytes) / w.nAvgBytesPerSec);
    return true;
}

// A 2 s seamless loop: the tone, a quieter one 2.5 Hz above it (slow beating), a faint octave.
void Synthesize() {
    const UINT32 rate = 44100, n = rate * 2;
    float f = floorf(g_cfg.pitch * 2.0f + 0.5f) / 2.0f;  // whole cycles in 2 s
    g_pcm = static_cast<BYTE*>(malloc(n * 2));
    short* s = reinterpret_cast<short*>(g_pcm);
    const double tau = 6.283185307179586;
    for (UINT32 i = 0; i < n; ++i) {
        double t = static_cast<double>(i) / rate;
        double v = 0.70 * sin(tau * f * t) + 0.22 * sin(tau * (f + 2.5) * t + 1.0) + 0.05 * sin(tau * 2.0 * f * t);
        s[i] = static_cast<short>(v * 32000.0);
    }
    g_pcmBytes = n * 2;
    g_pcmFmt = {WAVE_FORMAT_PCM, 1, rate, rate * 2, 2, 16, 0};
    Log("Ringing: built-in %.1f Hz tone", f);
}

void MakeRinging() {
    if (g_pcm) return;
    char p[MAX_PATH];
    snprintf(p, sizeof(p), "%s\\ConvictionTinnitus.wav", g_dir);
    if (!LoadWav(p)) Synthesize();
}

// After the game's mastering voice exists: "world" in front of it, the ringing beside it.
void BuildVoices(void* engine, void* master) {
    VoiceDetails md = {};
    Fn<GetDetailsFn>(master, V_GetDetails)(master, &md);
    g_masterRate = md.rate ? md.rate : 48000;
    const EngineVt* e = EngineOf(engine);
    if (!e) return;
    void* world = nullptr;
    HRESULT hr = e->createSubmix(engine, &world, md.channels, md.rate, VOICE_USEFILTER, kWorldStage, nullptr, nullptr);
    if (FAILED(hr) || !world) {
        Log("Mastering voice %p (%u ch, %u Hz): filter voice FAILED (%08lX), sound left alone", master, md.channels,
            md.rate, hr);
        return;
    }
    HookVoiceVt(world, "Submix");
    MakeRinging();
    void* ring = nullptr;
    hr = e->createSource(engine, &ring, &g_pcmFmt, 0, 2.0f, nullptr, nullptr, nullptr);
    if (SUCCEEDED(hr) && ring) {
        HookVoiceVt(ring, "Source");
        Fn<SetVolumeFn>(ring, V_SetVolume)(ring, 0.0f, 0);
        XBuffer xb = {0, g_pcmBytes, g_pcm, 0, 0, 0, 0, LOOP_INFINITE, nullptr};
        HRESULT h2 = Fn<SubmitFn>(ring, S_Submit)(ring, &xb, nullptr);
        HRESULT h3 = Fn<StartFn>(ring, S_Start)(ring, 0, 0);
        if (FAILED(h2) || FAILED(h3)) Log("Ringing voice: submit %08lX, start %08lX", h2, h3);
    } else {
        Log("Ringing voice FAILED (%08lX)", hr);
        ring = nullptr;
    }
    g_world = world;
    g_ring = ring;
    g_setVol = g_setRing = g_setFreq = -1.0f;
    Log("Mastering voice %p (%u ch, %u Hz): filter voice %p, ringing voice %p", master, md.channels, md.rate, world,
        ring);
}

void DropVoices(bool destroy) {
    if (destroy) {
        if (g_ring) Fn<DestroyFn>(g_ring, V_Destroy)(g_ring);
        if (g_world) Fn<DestroyFn>(g_world, V_Destroy)(g_world);
    }
    g_ring = g_world = g_master = nullptr;
}

void __stdcall Hook_DestroyMaster(void* self) {
    EnterCriticalSection(&g_audio);
    if (self == g_master) {
        Log("Mastering voice %p destroyed", self);
        DropVoices(true);
    }
    LeaveCriticalSection(&g_audio);
    MasterOf(self)->destroy(self);
}

HRESULT __stdcall Hook_CreateMaster(void* self, void** pp, UINT32 ch, UINT32 rate, UINT32 flags, UINT32 dev,
                                    const void* fx) {
    HRESULT hr = EngineOf(self)->createMaster(self, pp, ch, rate, flags, dev, fx);
    if (FAILED(hr) || !pp || !*pp) return hr;
    EnterCriticalSection(&g_audio);
    __try {
        void** vt = Vt(*pp);
        void* hook = reinterpret_cast<void*>(&Hook_DestroyMaster);
        if (NeedsHook(g_mvts, g_mvtCount, vt, V_Destroy, hook)) {
            if (MasterVt* m = NewEntry(g_mvts, g_mvtCount, vt)) {
                m->destroy = reinterpret_cast<DestroyFn>(vt[V_Destroy]);
                if (m == &g_mvts[g_mvtCount]) InterlockedIncrement(&g_mvtCount);
                if (!PatchSlot(reinterpret_cast<DWORD>(vt), V_Destroy * 4, hook))
                    Log("Mastering voice vtable %p: PATCH FAILED", vt);
            } else {
                Log("Mastering voice vtable %p: too many vtables, not hooked", vt);
            }
        }
        if (g_master) DropVoices(true);  // a second mastering voice: start over on the new one
        g_master = *pp;
        g_engine = self;
        BuildVoices(self, *pp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Fault while setting up the filter voice; sound left alone");
        g_world = g_ring = nullptr;
    }
    LeaveCriticalSection(&g_audio);
    return hr;
}

HRESULT __stdcall Hook_CreateSource(void* self, void** pp, const WAVEFORMATEX* fmt, UINT32 flags, float ratio,
                                    void* cb, const Sends* sends, const void* fx) {
    RoutedSends r;
    const Sends* s = RouteSends(nullptr, sends, r);
    CreateSourceFn create = EngineOf(self)->createSource;
    HRESULT hr = create(self, pp, fmt, flags, ratio, cb, s, fx);
    if (s != sends && FAILED(hr)) hr = create(self, pp, fmt, flags, ratio, cb, sends, fx);
    return hr;
}

HRESULT __stdcall Hook_CreateSubmix(void* self, void** pp, UINT32 ch, UINT32 rate, UINT32 flags, UINT32 stage,
                                    const Sends* sends, const void* fx) {
    RoutedSends r;
    const Sends* s = RouteSends(nullptr, sends, r);
    CreateSubmixFn create = EngineOf(self)->createSubmix;
    HRESULT hr = create(self, pp, ch, rate, flags, stage, s, fx);
    if (s != sends && FAILED(hr)) hr = create(self, pp, ch, rate, flags, stage, sends, fx);
    return hr;
}

ULONG __stdcall Hook_Release(void* self) {
    ULONG n = EngineOf(self)->release(self);
    if (n == 0 && self == g_engine) {
        EnterCriticalSection(&g_audio);
        DropVoices(false);  // the engine took them with it
        g_engine = nullptr;
        LeaveCriticalSection(&g_audio);
        Log("XAudio2 engine released");
    }
    return n;
}

// Every new engine: hooked again when its vtable is new or lost the hooks (g_audio held).
void HookEngine(void* engine) {
    void** vt = Vt(engine);
    if (!NeedsHook(g_evts, g_evtCount, vt, E_Release, reinterpret_cast<void*>(&Hook_Release))) return;
    EngineVt* e = NewEntry(g_evts, g_evtCount, vt);
    if (!e) {
        Log("XAudio2 engine %p (vtable %p): too many vtables, not hooked", engine, vt);
        return;
    }
    DWORD b = reinterpret_cast<DWORD>(vt);
    e->release = reinterpret_cast<ReleaseFn>(vt[E_Release]);
    e->createSource = reinterpret_cast<CreateSourceFn>(vt[E_CreateSource]);
    e->createSubmix = reinterpret_cast<CreateSubmixFn>(vt[E_CreateSubmix]);
    e->createMaster = reinterpret_cast<CreateMasterFn>(vt[E_CreateMaster]);
    if (e == &g_evts[g_evtCount]) InterlockedIncrement(&g_evtCount);
    bool ok = PatchSlot(b, E_Release * 4, reinterpret_cast<void*>(&Hook_Release)) &&
              PatchSlot(b, E_CreateSource * 4, reinterpret_cast<void*>(&Hook_CreateSource)) &&
              PatchSlot(b, E_CreateSubmix * 4, reinterpret_cast<void*>(&Hook_CreateSubmix)) &&
              PatchSlot(b, E_CreateMaster * 4, reinterpret_cast<void*>(&Hook_CreateMaster));
    Log("XAudio2 engine %p (vtable %p): %s", engine, vt, ok ? "hooked" : "PATCH FAILED");
}

HRESULT __stdcall Hook_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID* pv) {
    HRESULT hr = g_coNext(clsid, outer, ctx, iid, pv);
    if (SUCCEEDED(hr) && pv && *pv && IsEqualGUID(iid, IID_IXAudio2_) &&
        IsEqualGUID(clsid, CLSID_XAudio2_4)) {
        EnterCriticalSection(&g_audio);
        __try {
            g_engine = *pv;
            HookEngine(*pv);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("Fault while hooking XAudio2");
        }
        LeaveCriticalSection(&g_audio);
    }
    return hr;
}

// Low-pass coefficient for a cutoff (XAudio2 state-variable filter).
float FilterFreq(float hz) {
    float w = 2.0f * sinf(3.14159265f * Clamp(hz, 20.0f, g_masterRate / 2.0f) / g_masterRate);
    return Clamp(w, 0.0f, kMaxFilterFreq);
}

// Worth writing: moved by more than eps, or reached its resting value exactly (small steps toward it
// would otherwise leave the last write just short, e.g. a faint ringing that never stops).
bool Moved(float v, float last, float eps, float rest) {
    return fabsf(v - last) > eps || (v == rest && last != rest);
}

// Sets the voices (game thread and watchdog thread; takes g_audio).
void SetVoices(float freq, float vol, float ring) {
    EnterCriticalSection(&g_audio);
    __try {
        if (g_world) {
            if (Moved(freq, g_setFreq, 0.002f, kMaxFilterFreq)) {
                FilterParams p = {0, freq, 1.0f};
                Fn<SetFilterFn>(g_world, V_SetFilter)(g_world, &p, 0);
                g_setFreq = freq;
            }
            if (Moved(vol, g_setVol, 0.002f, 1.0f)) {
                Fn<SetVolumeFn>(g_world, V_SetVolume)(g_world, vol, 0);
                g_setVol = vol;
            }
        }
        if (g_ring && Moved(ring, g_setRing, 0.0005f, 0.0f)) {
            Fn<SetVolumeFn>(g_ring, V_SetVolume)(g_ring, ring, 0);
            g_setRing = ring;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    LeaveCriticalSection(&g_audio);
}

// Volume and filter from the heard level (game thread). active = playing, not paused, loading or in the
// background (the game's own sound stops there, so the ringing must too).
void ApplySound(bool active) {
    float h = active && scc::GameIsForeground() ? g_heard : 0.0f;
    float m = g_cfg.muffle / 100.0f;
    float ring = Clamp(g_cfg.ringing / 100.0f * 0.30f * powf(h, 1.5f), 0.0f, 1.0f);
    float vol = 1.0f - 0.5f * m * h;
    float cut = 20000.0f * powf(kMinCutoff / 20000.0f, m * powf(h, 0.8f));
    float freq = h > 0.001f && m > 0.0f ? FilterFreq(cut) : kMaxFilterFreq;
    SetVoices(freq, vol, ring);
}

// The engine tick stops while the game loads, blocks or sleeps (minimised): silence the ringing and lift the
// filter from here, or they would keep playing at their last level.
volatile LONG g_lastTickMs = 0;
volatile LONG g_stalled = 0;

DWORD WINAPI Watchdog(LPVOID) {
    for (;;) {
        Sleep(50);
        LONG last = g_lastTickMs;
        if (!last || g_stalled || static_cast<LONG>(GetTickCount()) - last < 150) continue;
        InterlockedExchange(&g_stalled, 1);
        SetVoices(kMaxFilterFreq, 1.0f, 0.0f);
    }
}

// ---------------------------------------------------------------------------------------------
// Engine tick (game thread)
// ---------------------------------------------------------------------------------------------
using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
using PtrFn = BYTE*(__fastcall*)(BYTE* self, void*);
using CdeclPtrFn = BYTE*(__cdecl*)();
TickFn g_origTick = nullptr;  // FN_Tick or another mod's hook (Install)
BYTE* g_lastLevel = nullptr;
float g_lastTime = -1.0f;
float g_loggedLevel = 0.0f;
DWORD g_lastAdvanceMs = 0;

inline DWORD U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline BYTE* PTR(BYTE* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }

void Update(BYTE* eng) {
    BYTE* li = nullptr;
    float now = -1.0f;
    g_haveEar = false;
    __try {
        BYTE* aim = reinterpret_cast<CdeclPtrFn>(FN_GetAIManager)();
        li = aim ? PTR(aim, AIM_LevelInfo) : nullptr;
        if (li) now = *reinterpret_cast<float*>(li + LI_TimeSeconds);
        BYTE* pc = reinterpret_cast<PtrFn>(FN_LocalController)(eng, nullptr);
        BYTE* pawn = pc ? PTR(pc, PC_Pawn) : nullptr;
        if (pawn && (U32(pawn, ACTOR_Flags64) & 0x100000)) {
            memcpy(g_ear, pawn + ACTOR_Location, sizeof(g_ear));
            g_haveEar = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        li = nullptr;
        g_haveEar = false;
    }
    if (li != g_lastLevel) {  // new map, main menu: ears clear
        g_lastLevel = li;
        g_lastTime = now;
        g_level = g_heard = 0.0f;
        g_sinceShot = 1e9f;
        ApplySound(false);
        return;
    }
    float dt = now - g_lastTime;
    g_lastTime = now;
    // A frame without a sim step (co-op lockstep) is not a pause: only 250 ms without game time is.
    DWORD ms = GetTickCount();
    bool advanced = li && dt > 0.0f && dt < 0.5f;
    if (advanced) g_lastAdvanceMs = ms;
    bool running = li && g_lastAdvanceMs && ms - g_lastAdvanceMs < 250;
    if (advanced) {
        g_sinceShot += dt;
        if (g_sinceShot > kHold) g_level = Clamp(g_level - dt / g_cfg.fade, 0.0f, 1.0f);
        float k = Clamp(dt / kAttack, 0.0f, 1.0f);
        g_heard += (g_level - g_heard) * k;
        if (g_heard < 0.0005f && g_level == 0.0f) g_heard = 0.0f;
        if (fabsf(g_level - g_loggedLevel) >= 0.1f || (g_level == 0.0f && g_loggedLevel != 0.0f)) {
            g_loggedLevel = g_level;
            Log("Ringing %.0f%%", g_level * 100.0f);
        }
    }
    ApplySound(running);
}

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    InterlockedExchange(&g_lastTickMs, static_cast<LONG>(GetTickCount()) | 1);
    if (g_stalled) {  // the watchdog set the voices: make the next apply rewrite them
        g_setVol = g_setRing = g_setFreq = -1.0f;
        InterlockedExchange(&g_stalled, 0);
    }
    __try {
        Update(eng);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origTick(eng, edx, dt);
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
// The call site holds the game's "call [reg+0x314]" or another mod's hook (chained, any load order).
bool PatchNoiseCall(DWORD site, const BYTE (&orig)[6], void* thunk, DWORD& next, const char* what) {
    void* to = nullptr;
    int r = scc::ChainCall6(reinterpret_cast<BYTE*>(site), orig, thunk, &to);
    if (r == 1) next = reinterpret_cast<DWORD>(to);
    if (r == 0) Log("%s call %08lX: unexpected bytes; left alone", what, site);
    else Log("%s noise hook at %08lX%s: %s", what, site, next ? " (chained)" : "", r > 0 ? "ok" : "FAILED");
    return r > 0;
}

bool Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    ResolveAddresses();
    if (!FN_Tick) {
        Log("Not available on %s", scc::BuildName(build));
        return false;
    }
    bool ubi = build == scc::BUILD_UBI2015;
    bool ok = true;
    for (const Sig& s : kSigs)
        if (!CheckBytes(*s.va, ubi && s.hexUbi ? s.hexUbi : s.hex)) {
            Log("Signature mismatch at %08lX (%s)", *s.va, s.what);
            ok = false;
        }
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_GameEngine);
    if (vt[SLOT_LocalController / 4] != FN_LocalController) {
        Log("UGameEngine vtable does not match");
        ok = false;
    }
    DWORD tick = vt[SLOT_Tick / 4];
    if (tick != FN_Tick && tick >= 0x400000 && tick < 0x1600000) {
        Log("UGameEngine::Tick slot holds %08lX, expected %08lX", tick, FN_Tick);
        ok = false;
    }
    FARPROC co = GetProcAddress(GetModuleHandleA("ole32.dll"), "CoCreateInstance");
    DWORD iat = *reinterpret_cast<const DWORD*>(IAT_CoCreateInstance);
    if (!co || (iat != reinterpret_cast<DWORD>(co) && iat >= 0x400000 && iat < 0x1600000)) {
        Log("CoCreateInstance import at %08lX holds %08lX", IAT_CoCreateInstance, iat);
        ok = false;
    }
    if (!ok) return false;

    if (iat != reinterpret_cast<DWORD>(co)) Log("CoCreateInstance already hooked (%08lX): chaining", iat);
    g_coNext = reinterpret_cast<CoCreateFn>(iat);
    if (!PatchSlot(IAT_CoCreateInstance, 0, reinterpret_cast<void*>(&Hook_CoCreateInstance))) {
        Log("Could not hook CoCreateInstance");
        return false;
    }
    if (tick != FN_Tick) Log("UGameEngine::Tick already wrapped by another plugin (%08lX): chaining", tick);
    g_origTick = reinterpret_cast<TickFn>(tick);
    if (!PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick))) {
        Log("Could not hook the engine tick");
        return false;
    }
    static const BYTE kGunCall[6] = {0xFF, 0x92, 0x14, 0x03, 0x00, 0x00};
    static const BYTE kBlastCall[6] = {0xFF, 0x90, 0x14, 0x03, 0x00, 0x00};
    PatchNoiseCall(CALL_GunNoise, kGunCall, reinterpret_cast<void*>(&Thunk_GunNoise), g_gunNext,
                   "Gunfire");
    PatchNoiseCall(CALL_BlastNoise, kBlastCall, reinterpret_cast<void*>(&Thunk_BlastNoise), g_blastNext,
                   "Explosion");
    return true;
}

}  // namespace

// Re-reads the INI (Conviction.Sync, game thread). Pitch and Log are start-up only.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    bool log = g_cfg.log;
    float pitch = g_cfg.pitch;
    LoadConfig();
    g_cfg.log = log;
    g_cfg.pitch = pitch;
    LogSettings("Settings reloaded (Conviction.Sync)");
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    if (!IsGameProcess()) return TRUE;

    InitializeCriticalSection(&scc::g_logLock);
    InitializeCriticalSection(&g_audio);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) g_log = OpenLog(g_dir, "ConvictionTinnitus");
    LogSettings("ConvictionTinnitus 2 loaded");
    scc::g_pid = GetCurrentProcessId();
    if (!Install()) Log("Unsupported game build; nothing was changed");
    else if (HANDLE t = CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr)) CloseHandle(t);
    return TRUE;
}
