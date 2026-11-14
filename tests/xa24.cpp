// Checks the XAudio2 2.4 vtable slots ConvictionTinnitus uses, against the real XAudio2_4.dll.
// Silent: every voice plays at volume 0. Build (x86 tools): cl /nologo /EHsc xa24.cpp ole32.lib
#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <stdio.h>

const GUID CLSID_XAudio2_4 = {0x03219e78, 0x5bc3, 0x44d1, {0xb9, 0x2e, 0xf6, 0x3d, 0x89, 0xcc, 0x65, 0x26}};
const GUID IID_IXAudio2_ = {0x8bcf1f58, 0x9fe7, 0x4583, {0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb}};

struct SendDesc { UINT32 flags; void* voice; };
struct Sends { UINT32 count; SendDesc* sends; };
struct FilterParams { int type; float frequency; float oneOverQ; };
struct VoiceDetails { UINT32 flags, channels, rate; };
struct XBuffer { UINT32 flags, bytes; const BYTE* data; UINT32 pb, pl, lb, ll, lc; void* ctx; };
struct State { void* ctx; UINT32 queued; UINT64 played; };

void** Vt(void* o) { return *reinterpret_cast<void***>(o); }
#define CALL(obj, slot, T, ...) reinterpret_cast<T>(Vt(obj)[slot])(obj, __VA_ARGS__)

int g_fail = 0;
void Check(const char* what, HRESULT hr) {
    printf("%-34s %08lX %s\n", what, hr, SUCCEEDED(hr) ? "ok" : "FAIL");
    if (FAILED(hr)) ++g_fail;
}

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    void* xa = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_XAudio2_4, nullptr, CLSCTX_INPROC_SERVER, IID_IXAudio2_, &xa);
    Check("CoCreateInstance XAudio2 2.4", hr);
    if (FAILED(hr)) return 1;
    Check("Initialize (5)", CALL(xa, 5, HRESULT(__stdcall*)(void*, UINT32, UINT32), 0, 0xFFFFFFFFu /*any processor*/));

    void* master = nullptr;
    hr = CALL(xa, 10, HRESULT(__stdcall*)(void*, void**, UINT32, UINT32, UINT32, UINT32, const void*), &master, 0, 0, 0, 0, nullptr);
    Check("CreateMasteringVoice (10)", hr);
    if (FAILED(hr)) return 1;
    VoiceDetails md = {};
    CALL(master, 0, void(__stdcall*)(void*, VoiceDetails*), &md);
    printf("master details (0): flags %u, %u ch, %u Hz\n", md.flags, md.channels, md.rate);
    if (!md.channels || md.rate < 8000) ++g_fail;

    void* world = nullptr;
    hr = CALL(xa, 9, HRESULT(__stdcall*)(void*, void**, UINT32, UINT32, UINT32, UINT32, const Sends*, const void*),
              &world, md.channels, md.rate, 0x8, 0xFFFFFFF0u, nullptr, nullptr);
    Check("CreateSubmixVoice (9) USEFILTER", hr);
    FilterParams fp = {0, 0.1f, 1.0f};
    Check("submix SetFilterParameters (8)", CALL(world, 8, HRESULT(__stdcall*)(void*, const FilterParams*, UINT32), &fp, 0));
    Check("submix SetVolume (12)", CALL(world, 12, HRESULT(__stdcall*)(void*, float, UINT32), 0.5f, 0));
    float v = 0;
    CALL(world, 13, void(__stdcall*)(void*, float*), &v);
    printf("submix GetVolume (13): %.2f\n", v);
    if (v != 0.5f) ++g_fail;

    // A game-style source voice whose sends name the mastering voice, rerouted to world as the mod does.
    WAVEFORMATEX wf = {WAVE_FORMAT_PCM, 1, 44100, 88200, 2, 16, 0};
    SendDesc d = {0, world};
    Sends s = {1, &d};
    void* src = nullptr;
    hr = CALL(xa, 8, HRESULT(__stdcall*)(void*, void**, const WAVEFORMATEX*, UINT32, float, void*, const Sends*, const void*),
              &src, &wf, 0, 2.0f, nullptr, &s, nullptr);
    Check("CreateSourceVoice (8) -> submix", hr);
    Check("source SetVolume 0 (12)", CALL(src, 12, HRESULT(__stdcall*)(void*, float, UINT32), 0.0f, 0));
    float m[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    Check("source SetOutputMatrix (16) world", CALL(src, 16, HRESULT(__stdcall*)(void*, void*, UINT32, UINT32, const float*, UINT32),
                                                 world, 1, md.channels, m, 0));
    float mb[16] = {};
    CALL(src, 17, void(__stdcall*)(void*, void*, UINT32, UINT32, float*), world, 1, md.channels, mb);
    printf("source GetOutputMatrix (17): %.2f\n", mb[0]);
    if (mb[0] != 1.0f) ++g_fail;
    FilterParams of = {0, 1.0f, 1.0f};
    hr = CALL(src, 10, HRESULT(__stdcall*)(void*, void*, const FilterParams*, UINT32), world, &of, 0);
    printf("%-34s %08lX (no send filter on this send)\n", "source SetOutputFilterParameters (10)", hr);
    // SetOutputVoices back to the mastering voice and to world again.
    SendDesc dm = {0, master};
    Sends sm = {1, &dm};
    Check("source SetOutputVoices (1) master", CALL(src, 1, HRESULT(__stdcall*)(void*, const Sends*), &sm));
    Check("source SetOutputVoices (1) world", CALL(src, 1, HRESULT(__stdcall*)(void*, const Sends*), &s));

    static short pcm[44100] = {};
    XBuffer xb = {0, sizeof(pcm), reinterpret_cast<BYTE*>(pcm), 0, 0, 0, 0, 255, nullptr};
    Check("source SubmitSourceBuffer (21) loop", CALL(src, 21, HRESULT(__stdcall*)(void*, const XBuffer*, const void*), &xb, nullptr));
    Check("source Start (19)", CALL(src, 19, HRESULT(__stdcall*)(void*, UINT32, UINT32), 0, 0));
    Sleep(300);
    // Parameter changes apply on the next audio pass, so read the filter back after playing a while.
    FilterParams back = {};
    CALL(world, 9, void(__stdcall*)(void*, FilterParams*), &back);
    printf("submix GetFilterParameters (9): type %d freq %.3f q %.3f\n", back.type, back.frequency, back.oneOverQ);
    if (back.frequency < 0.099f || back.frequency > 0.101f) ++g_fail;
    State st = {};
    CALL(src, 25, void(__stdcall*)(void*, State*), &st);
    printf("source GetState (25): queued %u, played %llu samples\n", st.queued, st.played);
    if (st.queued != 1 || st.played < 4000) ++g_fail;

    CALL(src, 18, void(__stdcall*)(void*));
    CALL(world, 18, void(__stdcall*)(void*));
    CALL(master, 18, void(__stdcall*)(void*));
    printf("DestroyVoice (18) x3 returned\n");
    ULONG n = CALL(xa, 2, ULONG(__stdcall*)(void*));
    printf("Release (2): %lu\n", n);
    printf(g_fail ? "FAILED: %d\n" : "ALL OK\n", g_fail);
    return g_fail ? 1 : 0;
}
