// Hooks on the NGX calls Red Dead Redemption 2 makes for its own DLSS. Probe stage: everything is
// logged, nothing is changed.
//
// RDR2.exe links NVIDIA's NGX library statically (it even exports NVSDK_NGX_D3D12_*), and that
// library calls into the driver's _nvngx.dll, which exports the same functions. The exe's code is
// encrypted on disk and checked at run time, so the hooks go on _nvngx.dll's exports, installed
// from a DLL load notification the moment it is mapped (before the game's first NGX call).
// ReShade.ini [RDR2FG] HookExe=1 also hooks the exe's exports (at device creation, after it has
// unpacked), in case the game turns out to bypass the driver's exports.
//
// The game passes its command lists to NGX, and those are ReShade's proxies, so NGX's own commands
// show up as ReShade events on this thread while EvaluateFeature runs: main.cpp asks
// NgxEventOnThisThread() from those events, and the capture gets a "DLSS EVALUATE" line exactly
// where the game's DLSS call is.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <d3d12.h>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <MinHook.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common.hpp"
#include "version.h"

using namespace reshade::api;

namespace {

// ---------------------------------------------------------------- state

std::mutex g_mutex;  // guards everything below that isn't atomic
device* g_device = nullptr;
bool g_driverHooked = false, g_exeHooked = false;
std::string g_driverPath, g_hookError, g_initInfo;

struct Feature {
    unsigned int id = 0;   // NVSDK_NGX_Handle::Id
    int feature = 0;       // NVSDK_NGX_Feature
    int flags = 0;         // DLSS.Feature.Create.Flags
    unsigned w = 0, h = 0, outW = 0, outH = 0;
    int quality = -1;
    std::string caller;
    uint64_t evaluates = 0;
};
std::unordered_map<unsigned int, Feature> g_features;

std::atomic<uint64_t> g_evaluates{0};
std::string g_lastSignature, g_lastSummary;
std::vector<std::string> g_jitterSeq;  // first jitter values, to see the sequence
float g_jitterX = 0, g_jitterY = 0;
uint32_t g_renderW = 0, g_renderH = 0;
bool g_haveJitter = false;
std::vector<rd::Jitter> g_recentJitters;

thread_local int t_depth = 0;         // our detours nest when the exe's hook calls the driver's
thread_local bool t_inEvaluate = false;
thread_local std::string t_marker;    // the capture line waiting for NGX's first command
thread_local command_list* t_evalList = nullptr;  // ReShade's handle of the list NGX records into

// Whether <ret> is in RDR2.exe: Streamline's DLSS-G calls the same driver NGX, and only the game's
// own DLSS calls are inputs.
bool FromExe(void* ret) {
    static uintptr_t base = 0, end = 0;
    if (!base) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(GetModuleHandleW(nullptr));
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const char*>(dos) + dos->e_lfanew);
        end = reinterpret_cast<uintptr_t>(dos) + nt->OptionalHeader.SizeOfImage;
        base = reinterpret_cast<uintptr_t>(dos);
    }
    const uintptr_t a = reinterpret_cast<uintptr_t>(ret);
    return a >= base && a < end;
}
std::atomic<uint64_t> g_otherEvaluates{0};  // NGX calls from elsewhere (Streamline's DLSS-G)

// ---------------------------------------------------------------- helpers

// NVSDK_NGX_Handle is opaque in the SDK headers; its first member is the feature's id.
unsigned HandleId(const NVSDK_NGX_Handle* h) { return h ? *reinterpret_cast<const unsigned*>(h) : 0; }

std::string CallerModule(void* ret) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(ret), &m) || !m)
        return rd::Format("%p (no module)", ret);
    char path[MAX_PATH] = {};
    GetModuleFileNameA(m, path, MAX_PATH);
    const char* name = strrchr(path, '\\');
    return rd::Format("%s+0x%llx", name ? name + 1 : path,
                      static_cast<unsigned long long>(static_cast<char*>(ret) - reinterpret_cast<char*>(m)));
}

const char* FeatureName(int f) {
    switch (f) {
        case NVSDK_NGX_Feature_SuperSampling: return "DLSS SuperSampling";
        case NVSDK_NGX_Feature_FrameGeneration: return "DLSS FrameGeneration";
        case NVSDK_NGX_Feature_RayReconstruction: return "DLSS RayReconstruction";
        default: return "other";
    }
}

std::string FlagNames(int f) {
    std::string s = rd::Format("0x%x", f);
    if (f & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) s += " IsHDR";
    if (f & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) s += " MVLowRes";
    if (f & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) s += " MVJittered";
    if (f & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) s += " DepthInverted";
    if (f & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) s += " AutoExposure";
    if (f & NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling) s += " AlphaUpscaling";
    return s;
}

template <typename T>
bool Get(const NVSDK_NGX_Parameter* p, const char* name, T* out) {
    if (!p) return false;
    return NVSDK_NGX_SUCCEED(p->Get(name, out));
}

std::string Res(const NVSDK_NGX_Parameter* p, const char* name) {
    ID3D12Resource* r = nullptr;
    if (!Get(p, name, &r) || !r) return "none";
    device* dev;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        dev = g_device;
    }
    if (dev) return rd::Describe(dev, reinterpret_cast<uint64_t>(r));
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    return rd::Format("%p %llux%u fmt%u", r, d.Width, d.Height, static_cast<unsigned>(d.Format));
}

// Same as Res() without the resource's short id, for noticing a change of inputs (the id changes
// every frame when the game ping-pongs textures).
std::string ResShape(const NVSDK_NGX_Parameter* p, const char* name) {
    ID3D12Resource* r = nullptr;
    if (!Get(p, name, &r) || !r) return "none";
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    return rd::Format("%llux%u fmt%u", d.Width, d.Height, static_cast<unsigned>(d.Format));
}

// ---------------------------------------------------------------- detours

using GenericFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using CreateFn = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvaluateFn = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
using ReleaseFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);

// [0] driver, [1] exe
GenericFn o_Init[2], o_InitExt[2], o_InitProject[2], o_Shutdown[2], o_Shutdown1[2];
CreateFn o_Create[2];
EvaluateFn o_Evaluate[2];
ReleaseFn o_Release[2];

const char* Where(int k) { return k ? "exe" : "driver"; }

// Which device NGX was first initialized with: 1 ReShade's proxy (the game's, as without frame
// generation), 2 a native one (Streamline's, which starts NGX before the game when frame generation
// is on). With a native device, NGX's DLSS creates its descriptor heaps natively, and their GPU
// handles crash ReShade's command list proxy (0.1.4: dxgi.dll+0x124f15 decoding a handle it never
// made). Then the game's DLSS calls get the native command list behind ReShade's proxy.
std::atomic<int> g_ngxDevice{0};
std::atomic<uint64_t> g_unwrapped{0};

bool InReShade(const void* obj) {
    if (!obj) return false;
    HMODULE mod = nullptr;
    const void* vtable = *static_cast<const void* const*>(obj);
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(vtable), &mod) &&
           mod == reshade::internal::get_reshade_module_handle();
}

void NoteInitDevice(uintptr_t device) {
    if (!device || g_ngxDevice != 0) return;
    int expected = 0;
    const int kind = InReShade(reinterpret_cast<void*>(device)) ? 1 : 2;
    if (g_ngxDevice.compare_exchange_strong(expected, kind))
        rd::Log("NGX first initialized with %s device: %s", kind == 1 ? "ReShade's" : "a native",
                kind == 1 ? "the game's DLSS calls go through ReShade" : "the game's DLSS calls get native command lists");
}

// ReShade's D3D12GraphicsCommandList proxy: ID3D12GraphicsCommandList10 at +0, then
// reshade::d3d12::command_list_impl at +8 (whose vtable is in ReShade too).
ID3D12GraphicsCommandList* Unwrap(ID3D12GraphicsCommandList* cl, command_list** api) {
    if (api) *api = nullptr;
    if (g_ngxDevice != 2 || !InReShade(cl)) return cl;
    command_list* impl = reinterpret_cast<command_list*>(reinterpret_cast<char*>(cl) + 8);
    if (!InReShade(impl)) {
        static bool logged = false;
        if (!logged) logged = true, rd::Log("NGX: ReShade's command list layout isn't as expected: not unwrapped");
        return cl;
    }
    auto* native = reinterpret_cast<ID3D12GraphicsCommandList*>(impl->get_native());
    if (!native || native == cl || InReShade(native)) return cl;
    if (g_unwrapped++ == 0) rd::Log("NGX: first game DLSS call on the native command list %p (ReShade's %p)", native, cl);
    if (api) *api = impl;
    return native;
}

template <int K>
uintptr_t D_Init(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    if (t_depth == 0) {
        char path[MAX_PATH] = {};
        if (b) WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(b), -1, path, MAX_PATH, nullptr, nullptr);
        rd::Log("NGX D3D12_Init (%s): app id %llu, data path \"%s\", device %p, from %s", Where(K),
                static_cast<unsigned long long>(a), path, reinterpret_cast<void*>(c), CallerModule(_ReturnAddress()).c_str());
    }
    NoteInitDevice(c);
    ++t_depth;
    const uintptr_t r = o_Init[K](a, b, c, d, e, f);
    --t_depth;
    if (t_depth == 0) rd::Log("NGX D3D12_Init -> 0x%llx", static_cast<unsigned long long>(r));
    return r;
}

template <int K>
uintptr_t D_InitExt(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    if (t_depth == 0) {
        char path[MAX_PATH] = {};
        if (b) WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(b), -1, path, MAX_PATH, nullptr, nullptr);
        rd::Log("NGX D3D12_Init_Ext (%s): app id %llu, data path \"%s\", device %p, sdk 0x%llx, from %s", Where(K),
                static_cast<unsigned long long>(a), path, reinterpret_cast<void*>(c), static_cast<unsigned long long>(d),
                CallerModule(_ReturnAddress()).c_str());
        std::lock_guard<std::mutex> lock(g_mutex);
        g_initInfo = rd::Format("Init_Ext app id %llu, SDK 0x%llx", static_cast<unsigned long long>(a), static_cast<unsigned long long>(d));
    }
    NoteInitDevice(c);
    ++t_depth;
    const uintptr_t r = o_InitExt[K](a, b, c, d, e, f);
    --t_depth;
    if (t_depth == 0) rd::Log("NGX D3D12_Init_Ext -> 0x%llx", static_cast<unsigned long long>(r));
    return r;
}

template <int K>
uintptr_t D_InitProject(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    if (t_depth == 0) {
        rd::Log("NGX D3D12_Init_ProjectID (%s): project \"%s\", engine %llu \"%s\", from %s", Where(K),
                a ? reinterpret_cast<const char*>(a) : "", static_cast<unsigned long long>(b),
                c ? reinterpret_cast<const char*>(c) : "", CallerModule(_ReturnAddress()).c_str());
        std::lock_guard<std::mutex> lock(g_mutex);
        g_initInfo = rd::Format("Init_ProjectID \"%s\"", a ? reinterpret_cast<const char*>(a) : "");
    }
    NoteInitDevice(e);
    ++t_depth;
    const uintptr_t r = o_InitProject[K](a, b, c, d, e, f);
    --t_depth;
    if (t_depth == 0) rd::Log("NGX D3D12_Init_ProjectID -> 0x%llx", static_cast<unsigned long long>(r));
    return r;
}

template <int K>
uintptr_t D_Shutdown(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    if (t_depth == 0) rd::Log("NGX D3D12_Shutdown (%s) from %s", Where(K), CallerModule(_ReturnAddress()).c_str());
    ++t_depth;
    const uintptr_t r = o_Shutdown[K](a, b, c, d, e, f);
    --t_depth;
    return r;
}

template <int K>
uintptr_t D_Shutdown1(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    if (t_depth == 0) rd::Log("NGX D3D12_Shutdown1 (%s) from %s", Where(K), CallerModule(_ReturnAddress()).c_str());
    ++t_depth;
    const uintptr_t r = o_Shutdown1[K](a, b, c, d, e, f);
    --t_depth;
    return r;
}

template <int K>
NVSDK_NGX_Result D_Create(ID3D12GraphicsCommandList* cl, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* p,
                          NVSDK_NGX_Handle** out) {
    const bool outer = t_depth == 0;
    if (outer) cl = Unwrap(cl, nullptr);
    ++t_depth;
    const NVSDK_NGX_Result r = o_Create[K](cl, feature, p, out);
    --t_depth;
    if (!outer) return r;
    Feature f;
    f.feature = static_cast<int>(feature);
    f.id = NVSDK_NGX_SUCCEED(r) && out && *out ? HandleId(*out) : 0;
    Get(p, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &f.flags);
    Get(p, NVSDK_NGX_Parameter_Width, &f.w);
    Get(p, NVSDK_NGX_Parameter_Height, &f.h);
    Get(p, NVSDK_NGX_Parameter_OutWidth, &f.outW);
    Get(p, NVSDK_NGX_Parameter_OutHeight, &f.outH);
    Get(p, NVSDK_NGX_Parameter_PerfQualityValue, &f.quality);
    f.caller = CallerModule(_ReturnAddress());
    unsigned preset = 0;
    Get(p, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, &preset);
    rd::Log("NGX CreateFeature (%s) %s (%d) -> 0x%x, handle %u: render %ux%u -> %ux%u, quality %d, flags %s, "
            "preset hint (Quality) %u, cmd list %p, from %s",
            Where(K), FeatureName(f.feature), f.feature, static_cast<unsigned>(r), f.id, f.w, f.h, f.outW, f.outH, f.quality,
            FlagNames(f.flags).c_str(), preset, cl, f.caller.c_str());
    // Only the game's own features: Streamline's NGX context numbers its handles from 1 too (0.1.7: its
    // DLSS-G feature, handle 1, replaced the game's DLSS entry and tagging stopped).
    if (!FromExe(_ReturnAddress())) return r;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (f.id) g_features[f.id] = f;
    return r;
}

template <int K>
NVSDK_NGX_Result D_Release(NVSDK_NGX_Handle* h) {
    const bool outer = t_depth == 0;
    if (outer) {
        const unsigned id = HandleId(h);
        const bool game = FromExe(_ReturnAddress());
        uint64_t n = 0;
        if (game) {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_features.find(id);
            if (it != g_features.end()) {
                n = it->second.evaluates;
                g_features.erase(it);
            }
        }
        rd::Log("NGX ReleaseFeature (%s) handle %u after %llu evaluates, from %s", Where(K), id,
                static_cast<unsigned long long>(n), CallerModule(_ReturnAddress()).c_str());
    }
    ++t_depth;
    const NVSDK_NGX_Result r = o_Release[K](h);
    --t_depth;
    return r;
}

template <int K>
NVSDK_NGX_Result D_Evaluate(ID3D12GraphicsCommandList* cl, const NVSDK_NGX_Handle* h, const NVSDK_NGX_Parameter* p, void* cb) {
    if (t_depth > 0) return o_Evaluate[K](cl, h, p, cb);
    if (!FromExe(_ReturnAddress())) {
        ++g_otherEvaluates;
        return o_Evaluate[K](Unwrap(cl, nullptr), h, p, cb);
    }

    const unsigned id = HandleId(h);
    const uint64_t n = ++g_evaluates;
    float jx = 0, jy = 0, mvx = 0, mvy = 0, sharp = 0, preExp = 0, expScale = 0, dt = 0;
    int reset = 0;
    unsigned sw = 0, sh = 0, w = 0, h2 = 0, bx = 0;
    Get(p, NVSDK_NGX_Parameter_Jitter_Offset_X, &jx);
    Get(p, NVSDK_NGX_Parameter_Jitter_Offset_Y, &jy);
    Get(p, NVSDK_NGX_Parameter_MV_Scale_X, &mvx);
    Get(p, NVSDK_NGX_Parameter_MV_Scale_Y, &mvy);
    Get(p, NVSDK_NGX_Parameter_Reset, &reset);
    Get(p, NVSDK_NGX_Parameter_Sharpness, &sharp);
    Get(p, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &preExp);
    Get(p, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &expScale);
    Get(p, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, &dt);
    Get(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &sw);
    Get(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &sh);
    Get(p, NVSDK_NGX_Parameter_Width, &w);
    Get(p, NVSDK_NGX_Parameter_Height, &h2);
    Get(p, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, &bx);

    // Inputs that matter for frame generation, by shape (sizes and formats): a new line in the log
    // whenever one changes (mode or resolution switches).
    const std::string sig = ResShape(p, NVSDK_NGX_Parameter_Color) + " | " + ResShape(p, NVSDK_NGX_Parameter_Output) + " | " +
                            ResShape(p, NVSDK_NGX_Parameter_Depth) + " | " + ResShape(p, NVSDK_NGX_Parameter_MotionVectors) + " | " +
                            ResShape(p, NVSDK_NGX_Parameter_ExposureTexture) + " | " +
                            ResShape(p, NVSDK_NGX_Parameter_TransparencyMask) + " | " +
                            ResShape(p, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask) +
                            rd::Format(" | sub %ux%u mv %.4g,%.4g", sw, sh, mvx, mvy);
    bool changed;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        changed = sig != g_lastSignature;
        if (changed) g_lastSignature = sig;
        auto it = g_features.find(id);
        if (it != g_features.end()) ++it->second.evaluates;
        g_jitterX = jx;
        g_jitterY = jy;
        g_renderW = sw ? sw : w;
        g_renderH = sh ? sh : h2;
        g_haveJitter = true;
        g_recentJitters.push_back({n, jx, jy, g_renderW, g_renderH});
        if (g_recentJitters.size() > 8) g_recentJitters.erase(g_recentJitters.begin());
        if (g_jitterSeq.size() < 32) g_jitterSeq.push_back(rd::Format("%.4f,%.4f", jx, jy));
        if (g_jitterSeq.size() == 32) {
            std::string s;
            for (const std::string& j : g_jitterSeq) s += " " + j;
            rd::Log("first 32 jitter offsets (px):%s", s.c_str());
            g_jitterSeq.push_back("");  // logged
        }
        g_lastSummary = rd::Format("handle %u, render %ux%u, jitter %.3f,%.3f, mv scale %.4g,%.4g, reset %d, pre-exposure %.3g",
                                   id, g_renderW, g_renderH, jx, jy, mvx, mvy, reset, preExp);
    }
    std::string full;
    if (changed || n <= 3 || rd::CaptureRecording()) {
        full = rd::Format("handle %u: color %s -> output %s; depth %s; motion %s; exposure %s; transparency %s; bias %s; "
                          "subrect %ux%u base %u, Width/Height %ux%u; jitter %.4f,%.4f px; mv scale %.5g,%.5g; reset %d; "
                          "sharpness %.3g; pre-exposure %.4g; exposure scale %.4g; frame time %.3g ms; cmd list %p",
                          id, Res(p, NVSDK_NGX_Parameter_Color).c_str(), Res(p, NVSDK_NGX_Parameter_Output).c_str(),
                          Res(p, NVSDK_NGX_Parameter_Depth).c_str(), Res(p, NVSDK_NGX_Parameter_MotionVectors).c_str(),
                          Res(p, NVSDK_NGX_Parameter_ExposureTexture).c_str(), Res(p, NVSDK_NGX_Parameter_TransparencyMask).c_str(),
                          Res(p, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask).c_str(), sw, sh, bx, w, h2, jx, jy, mvx,
                          mvy, reset, sharp, preExp, expScale, dt, cl);
    }
    if (changed || n <= 3)
        rd::Log("NGX EvaluateFeature #%llu (%s) from %s%s: %s", static_cast<unsigned long long>(n), Where(K),
                CallerModule(_ReturnAddress()).c_str(), changed && n > 3 ? " (inputs changed)" : "", full.c_str());

    if (rd::CaptureRecording()) t_marker = "DLSS EVALUATE " + full;
    t_inEvaluate = true;
    t_evalList = nullptr;
    command_list* apiList = nullptr;
    ID3D12GraphicsCommandList* const useList = Unwrap(cl, &apiList);
    ++t_depth;
    const NVSDK_NGX_Result r = o_Evaluate[K](useList, h, p, cb);
    --t_depth;
    t_inEvaluate = false;
    if (NVSDK_NGX_SUCCEED(r)) {
        int feature = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_features.find(id);
            if (it != g_features.end()) feature = it->second.feature;
        }
        if (feature == NVSDK_NGX_Feature_SuperSampling) {
            ID3D12Resource* depth = nullptr;
            ID3D12Resource* motion = nullptr;
            Get(p, NVSDK_NGX_Parameter_Depth, &depth);
            Get(p, NVSDK_NGX_Parameter_MotionVectors, &motion);
            static bool once = false;
            if (!once) once = true, rd::Log("step: game's DLSS call returned 0x%x", static_cast<unsigned>(r));
            rd::FrameGenOnDlss(apiList ? apiList : t_evalList, depth, motion, sw ? sw : w, sh ? sh : h2, jx, jy, reset != 0);
        }
    }
    t_evalList = nullptr;
    if (!t_marker.empty()) {
        // NGX recorded nothing through ReShade's command list (or the capture began meanwhile).
        rd::CaptureFrameNote("(not in a list) " + t_marker);
        t_marker.clear();
    }
    if (!NVSDK_NGX_SUCCEED(r)) rd::Log("NGX EvaluateFeature #%llu failed: 0x%x", static_cast<unsigned long long>(n), static_cast<unsigned>(r));
    return r;
}

// ---------------------------------------------------------------- hook installation

bool Hook(HMODULE m, const char* name, void* detour, void** original, std::string* err) {
    void* target = reinterpret_cast<void*>(GetProcAddress(m, name));
    if (!target) return false;  // not every NGX build has every entry point
    const unsigned char* b = static_cast<const unsigned char*>(target);
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK) s = MH_QueueEnableHook(target);
    rd::Log("  hook %s at %p (%02x %02x %02x %02x %02x %02x %02x %02x): %s", name, target, b[0], b[1], b[2], b[3], b[4], b[5],
            b[6], b[7], MH_StatusToString(s));
    if (s != MH_OK && err) *err += rd::Format("%s: %s; ", name, MH_StatusToString(s));
    return s == MH_OK;
}

template <int K>
bool HookModule(HMODULE m, std::string* err) {
    bool ok = Hook(m, "NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(&D_Evaluate<K>),
                   reinterpret_cast<void**>(&o_Evaluate[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(&D_Create<K>), reinterpret_cast<void**>(&o_Create[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_ReleaseFeature", reinterpret_cast<void*>(&D_Release<K>), reinterpret_cast<void**>(&o_Release[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_Init", reinterpret_cast<void*>(&D_Init<K>), reinterpret_cast<void**>(&o_Init[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_Init_Ext", reinterpret_cast<void*>(&D_InitExt<K>), reinterpret_cast<void**>(&o_InitExt[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_Init_ProjectID", reinterpret_cast<void*>(&D_InitProject<K>),
         reinterpret_cast<void**>(&o_InitProject[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_Shutdown", reinterpret_cast<void*>(&D_Shutdown<K>), reinterpret_cast<void**>(&o_Shutdown[K]), err);
    Hook(m, "NVSDK_NGX_D3D12_Shutdown1", reinterpret_cast<void*>(&D_Shutdown1<K>), reinterpret_cast<void**>(&o_Shutdown1[K]), err);
    const MH_STATUS s = MH_ApplyQueued();
    if (s != MH_OK) {
        if (err) *err += rd::Format("apply: %s; ", MH_StatusToString(s));
        return false;
    }
    return ok;
}

void HookDriver(HMODULE m, const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_driverHooked) return;
        g_driverHooked = true;  // one try
        g_driverPath = path;
    }
    rd::Log("_nvngx.dll mapped at %p: %s", m, path.c_str());
    std::string err;
    if (!HookModule<0>(m, &err)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_hookError = "driver: " + err;
        rd::Log("hooking _nvngx.dll failed: %s", err.c_str());
    }
}

// LdrRegisterDllNotification (ntdll; documented, no import library).
struct DllNotificationData {
    ULONG flags;
    const UNICODE_STRING* fullName;
    const UNICODE_STRING* baseName;
    void* base;
    ULONG size;
};
using DllNotificationFn = VOID(CALLBACK*)(ULONG reason, const DllNotificationData* data, void* ctx);
using LdrRegisterFn = LONG(NTAPI*)(ULONG flags, DllNotificationFn fn, void* ctx, void** cookie);
using LdrUnregisterFn = LONG(NTAPI*)(void* cookie);
void* g_cookie = nullptr;

std::string Narrow(const UNICODE_STRING* s) {
    if (!s || !s->Buffer) return {};
    char buf[MAX_PATH * 2] = {};
    WideCharToMultiByte(CP_UTF8, 0, s->Buffer, s->Length / 2, buf, sizeof(buf) - 1, nullptr, nullptr);
    return buf;
}

VOID CALLBACK OnDllNotification(ULONG reason, const DllNotificationData* d, void*) {
    if (reason != 1 || !d || !d->baseName || !d->baseName->Buffer) return;  // 1 = loaded
    const std::wstring name(d->baseName->Buffer, d->baseName->Length / 2);
    if (_wcsicmp(name.c_str(), L"_nvngx.dll") == 0) {
        // Mapped but not yet initialised, inside the loader lock: GetProcAddress and MinHook (which
        // only suspends threads and patches memory) are fine here, and the game can't have called
        // into it yet.
        HookDriver(static_cast<HMODULE>(d->base), Narrow(d->fullName));
    } else if (_wcsicmp(name.c_str(), L"nvngx_dlss.dll") == 0 || _wcsicmp(name.c_str(), L"nvngx_dlssg.dll") == 0 ||
               _wcsicmp(name.c_str(), L"nvngx.dll") == 0 || _wcsnicmp(name.c_str(), L"sl.", 3) == 0) {
        rd::Log("loaded %s", Narrow(d->fullName).c_str());
    }
}

}  // namespace

namespace rd {

void InstallNgxHooks() {
    const MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        Log("MinHook init failed: %s", MH_StatusToString(s));
        return;
    }
    if (HMODULE m = GetModuleHandleW(L"_nvngx.dll")) {
        wchar_t w[MAX_PATH] = {};
        GetModuleFileNameW(m, w, MAX_PATH);
        char path[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, path, MAX_PATH, nullptr, nullptr);
        Log("_nvngx.dll was already loaded");
        HookDriver(m, path);
        return;
    }
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto reg = reinterpret_cast<LdrRegisterFn>(GetProcAddress(ntdll, "LdrRegisterDllNotification"));
    if (!reg || reg(0, &OnDllNotification, nullptr, &g_cookie) != 0) Log("LdrRegisterDllNotification failed");
    else Log("watching for _nvngx.dll");
}

void OnDeviceForNgx(device* dev) {
    bool hookExe = false;
    reshade::get_config_value(nullptr, RD_PRODUCT, "HookExe", hookExe);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_device) return;
        g_device = dev;
        if (!hookExe || g_exeHooked) return;
        g_exeHooked = true;
    }
    Log("HookExe=1: hooking RDR2.exe's own NGX exports");
    std::string err;
    if (!HookModule<1>(GetModuleHandleW(nullptr), &err)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_hookError += "exe: " + err;
    }
}

void RemoveNgxHooks() {
    if (g_cookie) {
        auto unreg = reinterpret_cast<LdrUnregisterFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrUnregisterDllNotification"));
        if (unreg) unreg(g_cookie);
        g_cookie = nullptr;
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

void NgxSeeList(command_list* cl) {
    if (t_inEvaluate && !t_evalList) t_evalList = cl;
}

bool NgxEventOnThisThread(command_list* cl) {
    if (!t_inEvaluate) return false;
    if (!t_evalList) t_evalList = cl;
    if (!t_marker.empty()) {
        std::string m;
        m.swap(t_marker);
        CaptureNote(cl, m);
    }
    return true;
}

std::vector<Jitter> NgxRecentJitters() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_recentJitters;
}

bool NgxLastJitter(float* x, float* y, uint32_t* w, uint32_t* h) {
    std::lock_guard<std::mutex> lock(g_mutex);
    *x = g_jitterX;
    *y = g_jitterY;
    *w = g_renderW;
    *h = g_renderH;
    return g_haveJitter;
}

std::string NgxHeadline() {
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint64_t n = g_evaluates.load();
    if (!g_driverHooked && !g_exeHooked) return "NGX: not hooked yet (driver NGX not loaded)";
    if (!g_hookError.empty()) return "NGX: hook error: " + g_hookError;
    if (!n) return "NGX: hooked, no DLSS call seen yet (DLSS on in the game's settings?)";
    return Format("NGX: game DLSS seen, %llu calls", static_cast<unsigned long long>(n));
}

void DrawNgxStatus() {
    std::lock_guard<std::mutex> lock(g_mutex);
    ImGui::Text("Driver NGX: %s", g_driverHooked ? g_driverPath.c_str() : "not loaded yet");
    ImGui::Text("Exe hooks: %s", g_exeHooked ? "on (HookExe=1)" : "off");
    if (!g_initInfo.empty()) ImGui::Text("%s", g_initInfo.c_str());
    if (!g_hookError.empty()) ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1), "Hook error: %s", g_hookError.c_str());
    for (const auto& kv : g_features) {
        const Feature& f = kv.second;
        ImGui::Text("Feature %u: %s, %ux%u -> %ux%u, quality %d, flags %s, %llu calls", f.id, FeatureName(f.feature), f.w, f.h,
                    f.outW, f.outH, f.quality, FlagNames(f.flags).c_str(), static_cast<unsigned long long>(f.evaluates));
    }
    ImGui::TextWrapped("Last call: %s", g_lastSummary.empty() ? "none" : g_lastSummary.c_str());
    ImGui::TextWrapped("Inputs: %s", g_lastSignature.empty() ? "none" : g_lastSignature.c_str());
    ImGui::TextDisabled("Other NGX calls (Streamline): %llu", static_cast<unsigned long long>(g_otherEvaluates.load()));
}

}  // namespace rd
