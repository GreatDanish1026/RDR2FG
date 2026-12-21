// DLSS Frame Generation for Red Dead Redemption 2 through NVIDIA Streamline 2.14.16 (manual hooking),
// ported from CallistoDLSS's framegen.cpp (DLSS-G only), plus HUD-less frames for a steady HUD.
//
// Swapchain: when a D3D12 device is created, the system DXGI factory's CreateSwapChain /
// CreateSwapChainForHwnd are hooked. When the game creates its swapchain, Streamline is loaded from
// streamline\ next to RDR2.exe (signature checked) for that queue's device, and the game gets
// Streamline's proxy swapchain. Its Present is hooked: each game frame ends there (Reflex latency
// markers, frame tokens, frame generation on or off). RDR2's swapchain is HDR10 (rgb10a2, ST.2084)
// in HDR, which DLSS-G takes as is.
//
// Inputs, per frame, from the game's own DLSS call (ngx.cpp calls FrameGenOnDlss right after it):
// - depth and motion vectors: copied right after the game's DLSS call (CopyInputs: the game may
//   submit the next frame, which rewrites them, before presenting this one), and the copies tagged
//   valid until the Present.
// - camera: RAGE's per-pass camera buffer, read when cse029bbaa (an early compute pass) binds it,
//   kept by its jitter, and matched to the DLSS call by that call's jitter (the game records frames
//   ahead, so the buffer read last is usually for a later frame).
// They're handed to Streamline when the command list holding the DLSS call is submitted: lists are
// submitted in the order frames are presented, so they belong to the frame the next Present shows.
//
// The game's own Reflex must be off (system.xml ReflexSettings): Streamline runs Reflex itself.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <shlobj.h>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

#include "common.hpp"
#include "version.h"
#include "../third_party/reshade/utils/descriptor_tracking.hpp"
#include "hudless_cs.h"

using namespace reshade::api;

namespace rd {
bool SignedByNvidia(const wchar_t* path) { return sl::security::verifyEmbeddedSignature(path); }  // for vkfg.cpp
namespace {

constexpr const char* kProjectId = "3c9b7e41-8a2d-4f60-b5e8-1d7a6c2f9e03";
const ImVec4 kWarn(1.0f, 0.7f, 0.3f, 1.0f);

// The compute pass whose camera buffer is read (the first one in the frame to bind it).
constexpr uint32_t kCameraPass = 0xe029bbaa;
// Camera buffer layout (docs/FINDINGS.md), in floats.
constexpr int kRot = 16, kProj = 32, kPos = 64;
constexpr size_t kCameraBytes = 512;

enum Mode : int { kOff, k2x, k3x, k4x, kDynamic, kModeCount };
const char* const kModeNames[kModeCount] = {"Off", "2x", "3x", "4x", "Dynamic"};

struct Settings {
    int mode = k2x;  // ReShade.ini FrameGenMode; on by default (Streamline only starts when it is on at launch)
    bool enabled = false;  // mode != kOff at launch (Streamline is only loaded then)
    float separation = 40;  // sl::Constants::minRelativeLinearDepthObjectSeparation
    bool hudless = true;    // also give DLSS-G the frame without the HUD
    int reflex = 0;         // kReflexNames
} g_set;
const char* const kReflexNames[] = {"Reflex", "Reflex + Boost"};
void ApplyReflex();

uint32_t g_maxFrames = 1;
bool g_dynamicSupported = false, g_capsKnown = false;
int g_appliedMode = -1;

struct SlApi {
    HMODULE mod = nullptr;
    PFun_slInit* init = nullptr;
    PFun_slShutdown* shutdown = nullptr;
    PFun_slIsFeatureSupported* isFeatureSupported = nullptr;
    PFun_slSetTagForFrame* setTagForFrame = nullptr;
    PFun_slSetConstants* setConstants = nullptr;
    PFun_slGetFeatureFunction* getFeatureFunction = nullptr;
    PFun_slGetNewFrameToken* getNewFrameToken = nullptr;
    PFun_slSetD3DDevice* setD3DDevice = nullptr;
    PFun_slUpgradeInterface* upgradeInterface = nullptr;
    PFun_slDLSSGSetOptions* dlssgSetOptions = nullptr;
    PFun_slDLSSGGetState* dlssgGetState = nullptr;
    PFun_slReflexSetOptions* reflexSetOptions = nullptr;
    PFun_slReflexGetState* reflexGetState = nullptr;
    PFun_slReflexSleep* reflexSleep = nullptr;
    PFun_slPCLSetMarker* pclSetMarker = nullptr;
} g_sl;

// Recursive: Streamline calls made under it come back into this add-on through ReShade's events on
// the same thread (CallistoDLSS 0.6.0 aborted at exit with a plain mutex).
std::recursive_mutex g_mutex;
bool g_initTried = false, g_ready = false;
std::atomic<bool> g_upgraded{false};
std::string g_status = "off";
bool g_slSwapchainFailed = false;

sl::FrameToken* g_token = nullptr;
uint32_t g_frame = 0;
struct Tagged {
    uint32_t last = UINT32_MAX, previous = UINT32_MAX;
    bool Has(uint32_t frame) const { return last == frame || previous == frame; }
    void Set(uint32_t frame) { previous = last, last = frame; }
} g_inputs;

struct PendingInputs {
    sl::Constants constants{};
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    uint32_t rw = 0, rh = 0;
};
std::map<uint64_t, PendingInputs> g_pending;  // by native command list

// Our copies of the game's depth (plane 0) and motion vectors, made right after its DLSS call: the game
// may submit the next frame (which rewrites both) before presenting this one, and Streamline reads them
// at the Present. Three sets, in turn; kept in the shader-resource state.
constexpr D3D12_RESOURCE_STATES kSrvState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
// Our depth copies keep the game's depth-stencil flag (as CallistoDLSS's did) and rest in this state.
constexpr D3D12_RESOURCE_STATES kDepthCopyState = D3D12_RESOURCE_STATE_DEPTH_READ | kSrvState;
struct CopySet {
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
};
CopySet g_copies[3];
int g_copyNext = 0;
D3D12_RESOURCE_DESC g_copyDepthDesc{}, g_copyMotionDesc{};

// Textures replaced while the game may still use them (a submitted list can still copy into them, and
// Streamline can hold them as a frame's inputs): released 8 presents later, or when the device goes.
std::mutex g_retireMutex;
std::vector<std::pair<IUnknown*, uint64_t>> g_retired;
uint64_t RetireClock();  // g_presents

void Retire(IUnknown* r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(g_retireMutex);
    g_retired.push_back({r, RetireClock() + 8});
}

void ReleaseRetired(bool all) {
    std::lock_guard<std::mutex> lock(g_retireMutex);
    const uint64_t now = RetireClock();
    for (size_t i = 0; i < g_retired.size();) {
        if (all || now >= g_retired[i].second) g_retired[i].first->Release(), g_retired.erase(g_retired.begin() + i);
        else ++i;
    }
}

void ReleaseCopies() {
    for (CopySet& c : g_copies) {
        Retire(c.depth), Retire(c.motion);
        c.depth = c.motion = nullptr;
    }
    g_copyDepthDesc = {}, g_copyMotionDesc = {};
}

bool SameDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format && a.Flags == b.Flags &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels;
}

ID3D12Resource* MakeCopy(ID3D12Resource* like, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state) {
    ID3D12Device* dev = nullptr;
    if (FAILED(like->GetDevice(IID_PPV_ARGS(&dev)))) return nullptr;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource* r = nullptr;
    const HRESULT hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    dev->Release();
    if (FAILED(hr)) {
        Log("frame generation: couldn't create a %llux%u copy (format %u): 0x%08lx", d.Width, d.Height, static_cast<unsigned>(d.Format),
            static_cast<unsigned long>(hr));
        return nullptr;
    }
    return r;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = sub;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

// Records the copies on <list> right after the game's DLSS call. There the game's depth plane 0 is in
// DEPTH_READ (its stencil plane in DEPTH_WRITE, left alone) and the motion vectors are shader
// resources (docs/FINDINGS.md, capture around the DLSS call).
bool CopyInputs(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, ID3D12Resource* motion, CopySet* out) {
    const D3D12_RESOURCE_DESC dd = depth->GetDesc(), md = motion->GetDesc();
    if (!SameDesc(dd, g_copyDepthDesc) || !SameDesc(md, g_copyMotionDesc)) {
        ReleaseCopies();
        g_pending.clear();  // inputs not yet handed over point at the old copies
        g_copyDepthDesc = dd, g_copyMotionDesc = md;
        D3D12_RESOURCE_DESC cd = dd;
        cd.MipLevels = 1, cd.DepthOrArraySize = 1;
        D3D12_RESOURCE_DESC cm = md;
        cm.MipLevels = 1, cm.DepthOrArraySize = 1;
        cm.Flags = D3D12_RESOURCE_FLAG_NONE;
        for (CopySet& c : g_copies) {
            c.depth = MakeCopy(depth, cd, kDepthCopyState);
            c.motion = MakeCopy(motion, cm, kSrvState);
            if (!c.depth || !c.motion) {
                ReleaseCopies();
                return false;
            }
        }
        Log("frame generation: created 3 copies of depth %llux%u (format %u) and motion vectors (format %u)", dd.Width, dd.Height,
            static_cast<unsigned>(dd.Format), static_cast<unsigned>(md.Format));
    }
    CopySet& c = g_copies[g_copyNext];
    g_copyNext = (g_copyNext + 1) % 3;
    const D3D12_RESOURCE_BARRIER before[4] = {
        Transition(depth, 0, D3D12_RESOURCE_STATE_DEPTH_READ, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(motion, 0, kSrvState, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(c.depth, 0, kDepthCopyState, D3D12_RESOURCE_STATE_COPY_DEST),
        Transition(c.motion, 0, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST)};
    const D3D12_RESOURCE_BARRIER after[4] = {
        Transition(depth, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_READ),
        Transition(motion, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, kSrvState),
        Transition(c.depth, 0, D3D12_RESOURCE_STATE_COPY_DEST, kDepthCopyState),
        Transition(c.motion, 0, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState)};
    list->ResourceBarrier(4, before);
    D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
    dst.Type = src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = src.SubresourceIndex = 0;  // depth plane 0, motion mip 0
    dst.pResource = c.depth, src.pResource = depth;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    dst.pResource = c.motion, src.pResource = motion;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    list->ResourceBarrier(4, after);
    *out = c;
    return true;
}

// The frame a set of inputs is for: the one the next Present shows, or the one after it when that one
// has its inputs already (the game submits a frame before presenting the previous one).
uint32_t TargetFrame();
sl::FrameToken* TokenFor(uint32_t frame);

uint32_t g_bbWidth = 0, g_bbHeight = 0;
format g_bbFormat = format::unknown;

bool g_fgOn = false;
std::atomic<uint64_t> g_presents{0}, g_tagged{0};
uint64_t RetireClock() { return g_presents.load(); }
std::map<std::string, uint32_t> g_tagWhy;
uint32_t g_missingHistory = ~0u, g_untagged = 0, g_pauseLogs = 0;
bool g_inputsSteady = false;
sl::DLSSGState g_state{};
std::atomic<bool> g_diag{false};  // crash diagnostics on (see OnException)
// HUD-less colour (its section below): the HUD copy and final encode passes.
constexpr uint32_t kHudCopyPs = 0x1af8e6ca, kEncodePs = 0x8405e2ef;
// The game builds several pipelines from one shader (0.2.0 saw ps1af8e6ca in three and kept only the last).
struct PipeSet {
    std::atomic<uint64_t> h[16] = {};
    void Add(uint64_t p) {
        for (auto& x : h) {
            uint64_t zero = 0;
            if (x.load() == p || x.compare_exchange_strong(zero, p)) return;
        }
    }
    void Remove(uint64_t p) {
        for (auto& x : h) {
            uint64_t v = p;
            x.compare_exchange_strong(v, 0);
        }
    }
    bool Has(uint64_t p) const {
        if (!p) return false;
        for (const auto& x : h)
            if (x.load(std::memory_order_relaxed) == p) return true;
        return false;
    }
};
PipeSet g_hudCopyPipes, g_encodePipes, g_cameraPipes;
void HudBindPipeline(reshade::api::command_list* cl, reshade::api::pipeline pipe);
void HudBeforePresent();
void HudResetList(reshade::api::command_list* cl);
void HudSetQueue(IUnknown* queue);
void ReleaseHud();
struct HudCopy {
    int slot;
    uint32_t gen;
};
std::map<uint64_t, HudCopy>& HudCopied();
void HudSubmitted(command_queue* q, const HudCopy& c);
std::atomic<bool> g_holdWindow{false};  // see HoldWindow
void ReleaseWindow(const char* why);
bool g_gameReflexOn = false;  // system.xml says the game's own Reflex is on

// Frame generation pauses when 4 of the last 16 presents had no inputs and resumes after 8 in a row
// with them (CallistoDLSS 1.0.2). When it pauses again within 240 presents of resuming (loading and
// quitting screens that render the world now and then: 0.4.0 switched several times a second), it
// waits for 120 in a row before resuming, until it has run for 600 presents.
uint32_t g_hitRun = 0, g_resumeNeed = 8;
uint64_t g_resumedAt = 0;

bool InputsSteady(bool has) {
    g_untagged = has ? 0 : g_untagged + 1;
    g_hitRun = has ? g_hitRun + 1 : 0;
    g_missingHistory = (g_missingHistory << 1) | (has ? 0u : 1u);
    const uint32_t missing16 = static_cast<uint32_t>(__popcnt(g_missingHistory & 0xffffu));
    const uint64_t now = g_presents.load();
    if (g_inputsSteady && missing16 >= 4) {
        g_inputsSteady = false;
        if (now - g_resumedAt < 240) g_resumeNeed = 120;
        if (g_pauseLogs++ < 20)
            Log("frame generation: %u of the last 16 presents without inputs: paused until %u in a row have them", missing16,
                g_resumeNeed);
    } else if (!g_inputsSteady && g_hitRun >= g_resumeNeed) {
        g_inputsSteady = true;
        g_missingHistory = 0;
        g_resumedAt = now;
        if (g_pauseLogs < 20) Log("frame generation: inputs steady, running");
    } else if (g_inputsSteady && g_resumeNeed != 8 && now - g_resumedAt >= 600) {
        g_resumeNeed = 8;
    }
    return g_inputsSteady;
}

// ---------------------------------------------------------------- camera

struct Camera {
    float d[kCameraBytes / 4];
    uint64_t present;  // g_presents when read
};
std::mutex g_camMutex;
std::vector<Camera> g_cameras;  // the last few, newest last
std::atomic<int> g_camWanted{0};        // lists that bound kCameraPass and haven't read the buffer yet
std::map<uint64_t, bool> g_camLists;    // native list -> kCameraPass bound (g_camMutex)
std::atomic<uint64_t> g_cameraReads{0};
bool g_cameraLogged = false;

bool CameraLayout(const float* d) {
    return d[kProj] > 0.1f && d[kProj + 5] > 0.1f && d[kProj + 11] == -1.0f && d[kProj + 1] == 0 && d[kProj + 2] == 0 &&
           d[kProj + 4] == 0 && d[kRot + 15] == 1.0f && d[kPos + 3] == 1.0f;
}

uint32_t Fnv(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

void OnInitPipeline(device*, pipeline_layout, uint32_t count, const pipeline_subobject* so, pipeline pipe) {
    for (uint32_t i = 0; i < count; ++i) {
        if (!so[i].data) continue;
        const shader_desc& s = *static_cast<const shader_desc*>(so[i].data);
        if (!s.code || !s.code_size) continue;
        if (so[i].type == pipeline_subobject_type::compute_shader && Fnv(s.code, s.code_size) == kCameraPass) {
            g_cameraPipes.Add(pipe.handle);
            Log("frame generation: camera pass cs%08x loaded", kCameraPass);
        } else if (so[i].type == pipeline_subobject_type::pixel_shader) {
            const uint32_t h = Fnv(s.code, s.code_size);
            if (h == kHudCopyPs) g_hudCopyPipes.Add(pipe.handle), Log("frame generation: HUD copy pass ps%08x loaded", h);
            if (h == kEncodePs) g_encodePipes.Add(pipe.handle), Log("frame generation: final encode pass ps%08x loaded", h);
        }
    }
}

// A list wants the camera while cse029bbaa is its bound compute pipeline and no camera was read from it.
void SetCamWanted(command_list* cl, bool want) {
    std::lock_guard<std::mutex> lock(g_camMutex);
    if (!want) {
        auto it = g_camLists.find(cl->get_native());
        if (it != g_camLists.end() && it->second) it->second = false, --g_camWanted;
        return;
    }
    bool& w = g_camLists[cl->get_native()];
    if (!w) w = true, ++g_camWanted;
}

void OnDestroyPipelineFg(device*, pipeline pipe) {
    g_hudCopyPipes.Remove(pipe.handle), g_encodePipes.Remove(pipe.handle), g_cameraPipes.Remove(pipe.handle);
}

void OnBindPipelineCam(command_list* cl, pipeline_stage stages, pipeline pipe) {
    NgxSeeList(cl);
    if (!g_ready || !pipe.handle) return;
    if (g_set.hudless && g_set.mode != kOff) HudBindPipeline(cl, pipe);
    if (g_cameraPipes.Has(pipe.handle)) SetCamWanted(cl, true);
    else if (g_camWanted.load(std::memory_order_relaxed) > 0 && (stages & pipeline_stage::compute_shader) != 0)
        SetCamWanted(cl, false);
}

void OnBindTablesCam(command_list* cl, shader_stage stages, pipeline_layout layout, uint32_t first, uint32_t count,
                     const descriptor_table* tables, uint32_t, const uint32_t*) {
    if (g_camWanted.load(std::memory_order_relaxed) == 0 || (stages & shader_stage::compute) == 0) return;
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        auto it = g_camLists.find(cl->get_native());
        if (it == g_camLists.end() || !it->second) return;
    }
    device* dev = cl->get_device();
    descriptor_tracking* dt = dev->get_private_data<descriptor_tracking>();
    if (!dt) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (!tables[i].handle) continue;
        const pipeline_layout_param p = dt->get_pipeline_layout_param(layout, first + i);
        if (p.type != pipeline_layout_param_type::descriptor_table || !p.descriptor_table.ranges) continue;
        for (uint32_t r = 0; r < p.descriptor_table.count; ++r) {
            const descriptor_range& range = p.descriptor_table.ranges[r];
            if (range.type != descriptor_type::constant_buffer) continue;
            for (uint32_t k = 0; k < range.count && k < 16; ++k) {
                descriptor_heap heap = {0};
                uint32_t offset = 0;
                dev->get_descriptor_heap_offset(tables[i], range.binding + k, 0, &heap, &offset);
                const buffer_range b = dt->get_buffer_range(heap, offset);
                Camera cam;
                if (!b.buffer.handle || !ReadUpload(dev, b.buffer.handle, b.offset, kCameraBytes, cam.d)) continue;
                if (!CameraLayout(cam.d)) {
                    static int logged = 0;
                    if (logged++ < 4)
                        Log("camera: param %u b%u isn't the camera: [32] %.4f [37] %.4f [43] %.4f [31] %.4f [67] %.4f",
                            first + i, range.dx_register_index + k, cam.d[kProj], cam.d[kProj + 5], cam.d[kProj + 11],
                            cam.d[kRot + 15], cam.d[kPos + 3]);
                    continue;
                }
                cam.present = g_presents;
                ++g_cameraReads;
                {
                    std::lock_guard<std::mutex> lock(g_camMutex);
                    g_cameras.push_back(cam);
                    if (g_cameras.size() > 8) g_cameras.erase(g_cameras.begin());
                }
                SetCamWanted(cl, false);
                if (!g_cameraLogged) {
                    g_cameraLogged = true;
                    Log("frame generation: camera buffer found (table param %u, b%u): position %.2f %.2f %.2f, projection %.4f %.4f, "
                        "jitter %.6f %.6f",
                        first + i, range.dx_register_index + k, cam.d[kPos], cam.d[kPos + 1], cam.d[kPos + 2], cam.d[kProj],
                        cam.d[kProj + 5], cam.d[kProj + 8], cam.d[kProj + 9]);
                }
                return;
            }
        }
    }
}

// The camera whose projection carries this DLSS call's jitter (clip x = -2 jx / w, y = +2 jy / h).
bool FindCamera(float jx, float jy, uint32_t w, uint32_t h, Camera* out) {
    const float cx = -2 * jx / w, cy = 2 * jy / h;
    std::lock_guard<std::mutex> lock(g_camMutex);
    for (size_t i = g_cameras.size(); i-- > 0;) {
        const float* d = g_cameras[i].d;
        if (std::fabs(d[kProj + 8] - cx) <= 1e-6f + std::fabs(cx) * 1e-3f && std::fabs(d[kProj + 9] - cy) <= 1e-6f + std::fabs(cy) * 1e-3f) {
            *out = g_cameras[i];
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- matrices (row-major, row vector * matrix)

void Mul(const double* a, const double* b, double* o) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double s = 0;
            for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c];
            o[r * 4 + c] = s;
        }
}

bool Inv(const double* m, double* out) {
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (det == 0 || !std::isfinite(det)) return false;
    for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
    return true;
}

void ToSl(sl::float4x4& d, const double* s) {
    for (uint32_t r = 0; r < 4; ++r)
        d.setRow(r, sl::float4(static_cast<float>(s[r * 4]), static_cast<float>(s[r * 4 + 1]), static_cast<float>(s[r * 4 + 2]),
                               static_cast<float>(s[r * 4 + 3])));
}

// Unjittered projection and the view rotation of a camera buffer, as doubles.
void Projection(const float* d, double* p) {
    for (int i = 0; i < 16; ++i) p[i] = d[kProj + i];
    p[8] = p[9] = 0;  // the jitter
}
void Rotation(const float* d, double* r) {
    for (int i = 0; i < 16; ++i) r[i] = d[kRot + i];
}

Camera g_prevCam{};
bool g_havePrev = false;

// Streamline's camera constants for <cur> (and the previous frame's camera).
bool BuildConstants(const Camera& cur, float jx, float jy, uint32_t rw, uint32_t rh, bool reset, sl::Constants& c) {
    double P[16], R[16], iP[16], iR[16], VPc[16], iVPc[16];
    Projection(cur.d, P);
    Rotation(cur.d, R);
    Mul(R, P, VPc);  // camera-relative view-projection: world - camera position -> clip
    if (!Inv(P, iP) || !Inv(R, iR) || !Inv(VPc, iVPc)) return false;
    // Previous frame: translate by (current - previous) camera position, then its view-projection.
    const Camera& prev = g_havePrev && !reset ? g_prevCam : cur;
    double Pp[16], Rp[16], T[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, TR[16], VPp[16], c2p[16], p2c[16];
    Projection(prev.d, Pp);
    Rotation(prev.d, Rp);
    T[12] = static_cast<double>(cur.d[kPos]) - prev.d[kPos];
    T[13] = static_cast<double>(cur.d[kPos + 1]) - prev.d[kPos + 1];
    T[14] = static_cast<double>(cur.d[kPos + 2]) - prev.d[kPos + 2];
    Mul(T, Rp, TR);
    Mul(TR, Pp, VPp);
    Mul(iVPc, VPp, c2p);
    if (!Inv(c2p, p2c)) return false;
    const double I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    ToSl(c.cameraViewToClip, P);
    ToSl(c.clipToCameraView, iP);
    ToSl(c.clipToLensClip, I);
    ToSl(c.clipToPrevClip, c2p);
    ToSl(c.prevClipToClip, p2c);
    c.jitterOffset = sl::float2(jx, jy);
    c.mvecScale = sl::float2(1.0f / rw, 1.0f / rh);  // the game's motion vectors are in render pixels
    c.cameraPinholeOffset = sl::float2(0, 0);
    c.cameraPos = sl::float3(cur.d[kPos], cur.d[kPos + 1], cur.d[kPos + 2]);
    // View axes in world space: the columns of the view rotation (view x right, y up, looking down -z).
    c.cameraRight = sl::float3(cur.d[kRot + 0], cur.d[kRot + 4], cur.d[kRot + 8]);
    c.cameraUp = sl::float3(cur.d[kRot + 1], cur.d[kRot + 5], cur.d[kRot + 9]);
    c.cameraFwd = sl::float3(-cur.d[kRot + 2], -cur.d[kRot + 6], -cur.d[kRot + 10]);
    // Reverse Z, right-handed: z = n / (f - n), w-term = f n / (f - n).
    const double a = P[10], b = P[14];
    const double farP = a != 0 ? b / a : 1e6;
    const double nearP = a != 0 ? a * farP / (1 + a) : b;
    c.cameraNear = static_cast<float>(nearP);
    c.cameraFar = static_cast<float>(farP);
    c.cameraFOV = static_cast<float>(2 * std::atan(1 / P[5]));
    c.cameraAspectRatio = static_cast<float>(P[5] / P[0]);
    c.depthInverted = sl::Boolean::eTrue;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;  // the game's DLSS flags have no MVJittered
    c.minRelativeLinearDepthObjectSeparation = g_set.separation;
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("frame generation: camera near %.4f far %.1f, vertical FOV %.2f deg, aspect %.4f, position %.2f %.2f %.2f, forward %.3f %.3f %.3f",
            c.cameraNear, c.cameraFar, c.cameraFOV * 57.29578f, c.cameraAspectRatio, c.cameraPos.x, c.cameraPos.y, c.cameraPos.z,
            c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z);
    }
    g_prevCam = cur;
    g_havePrev = true;
    return true;
}

// ---------------------------------------------------------------- frames, Reflex and DLSS-G options

void Marker(sl::PCLMarker m) {
    if (g_sl.pclSetMarker && g_token) g_sl.pclSetMarker(m, *g_token);
}

int EffectiveMode(int mode) {
    if (mode == kDynamic && !g_dynamicSupported) return k2x;
    if (mode >= k2x && mode <= k4x && static_cast<uint32_t>(mode) > g_maxFrames) return static_cast<int>(g_maxFrames);
    return mode;
}

void SetFrameGeneration(bool on) {
    if (!g_sl.dlssgSetOptions) return;
    if (!g_capsKnown && g_sl.dlssgGetState) {
        sl::DLSSGState st{};
        if (g_sl.dlssgGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) {
            g_capsKnown = true;
            g_maxFrames = st.numFramesToGenerateMax ? st.numFramesToGenerateMax : 1;
            g_dynamicSupported = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
            Log("frame generation: up to %u generated frames per rendered frame, Dynamic %s", g_maxFrames,
                g_dynamicSupported ? "supported" : "not supported");
        }
    }
    const int mode = on ? EffectiveMode(g_set.mode) : kOff;
    if (mode == g_appliedMode) return;
    sl::DLSSGOptions o{};
    o.mode = mode == kOff ? sl::DLSSGMode::eOff : mode == kDynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
    o.numFramesToGenerate = mode >= k2x && mode <= k4x ? static_cast<uint32_t>(mode) : 1;
    o.dynamicTargetFrameRate = 0;
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    o.colorWidth = g_bbWidth, o.colorHeight = g_bbHeight;
    o.colorBufferFormat = static_cast<uint32_t>(g_bbFormat);
    const sl::Result r = g_sl.dlssgSetOptions(sl::ViewportHandle(0), o);
    static int switches = 0;
    if (r != sl::Result::eOk) Log("frame generation: slDLSSGSetOptions(%s) failed: %d", kModeNames[mode], static_cast<int>(r));
    else if (switches++ < 40) Log("frame generation %s (back buffers %ux%u format %u)", mode == kOff ? "paused" : kModeNames[mode], g_bbWidth,
             g_bbHeight, static_cast<uint32_t>(g_bbFormat));
    g_appliedMode = mode;
    g_fgOn = mode != kOff;
}

void BeforePresent() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready) return;
    if (g_holdWindow) ReleaseWindow("first frame presented");
    ++g_presents;
    ReleaseRetired(false);
    static uint64_t diagOffAt = 0;
    if (g_diag && g_tagged > 0 && diagOffAt == 0) diagOffAt = g_presents + 600;
    if (g_diag && diagOffAt && g_presents >= diagOffAt) {
        g_diag = false;
        Log("frame generation: 600 frames with inputs presented, exception logging off");
    }
    Marker(sl::PCLMarker::eRenderSubmitEnd);
    SetFrameGeneration(g_set.mode != kOff && g_tagged > 0 && InputsSteady(g_inputs.Has(g_frame)));
    if (g_tagged > 0 && g_presents % 6000 == 0) {
        std::string why;
        for (const auto& [w, n] : g_tagWhy) why += Format("; %s %u", w.c_str(), n);
        Log("frame generation: %llu presents, %llu sets of inputs%s", static_cast<unsigned long long>(g_presents.load()),
            static_cast<unsigned long long>(g_tagged.load()), why.c_str());
    }
    if (g_sl.dlssgGetState && g_presents % 30 == 0) {
        sl::DLSSGState st{};
        if (g_sl.dlssgGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) {
            if (st.status != g_state.status || st.numFramesActuallyPresented != g_state.numFramesActuallyPresented || g_presents == 30) {
                sl::ReflexState rs{};
                const bool reflex = g_sl.reflexGetState && g_sl.reflexGetState(rs) == sl::Result::eOk;
                const unsigned s = static_cast<unsigned>(st.status);
                Log("frame generation state: %s, %u frame(s) presented per game frame, status 0x%x%s%s%s%s%s, max generated %u; "
                    "Reflex low latency %s",
                    g_fgOn ? "on" : "off", st.numFramesActuallyPresented, s, (s & 1) ? " resolution-too-low" : "",
                    (s & 2) ? " reflex-not-detected" : "", (s & 4) ? " hdr-format-not-supported" : "",
                    (s & 8) ? " constants-invalid" : "", (s & 16) ? " GetCurrentBackBufferIndex-not-called" : "",
                    st.numFramesToGenerateMax, !reflex ? "unknown" : rs.lowLatencyAvailable ? "available" : "NOT available");
            }
            g_state = st;
        }
    }
    HudBeforePresent();
    Marker(sl::PCLMarker::ePresentStart);
}

void AfterPresent() {
    sl::FrameToken* token = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (!g_ready) return;
        Marker(sl::PCLMarker::ePresentEnd);
        const uint32_t next = g_frame + 1;
        if (g_sl.getNewFrameToken(token, &next) != sl::Result::eOk || !token) return;
        g_token = token, g_frame = next;
    }
    if (g_sl.reflexSleep) g_sl.reflexSleep(*token);
    g_sl.pclSetMarker(sl::PCLMarker::eSimulationStart, *token);
    g_sl.pclSetMarker(sl::PCLMarker::eSimulationEnd, *token);
    g_sl.pclSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);
}

// ---------------------------------------------------------------- vtable hooks

struct PatchRecord {
    void** entry;
    void* hook;
    void* original;
};
PatchRecord g_patches[8];
int g_patchCount = 0;

void Write(void** entry, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return;
    *entry = value;
    VirtualProtect(entry, sizeof(void*), old, &old);
}

bool Patch(void* object, int slot, void* hook, void** original) {
    void** entry = &(*static_cast<void***>(object))[slot];
    for (int i = 0; i < g_patchCount; ++i)
        if (g_patches[i].entry == entry && *entry == hook) return true;
    if (g_patchCount == 8) return false;
    *original = *entry;
    g_patches[g_patchCount++] = {entry, hook, *original};
    Write(entry, hook);
    return true;
}

void Unpatch() {
    for (int i = g_patchCount - 1; i >= 0; --i)
        if (*g_patches[i].entry == g_patches[i].hook) Write(g_patches[i].entry, g_patches[i].original);
    g_patchCount = 0;
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
PresentFn g_present = nullptr;
Present1Fn g_present1 = nullptr;
CreateSwapChainFn g_createSwapChain = nullptr;
CreateForHwndFn g_createForHwnd = nullptr;

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    const bool frame = (flags & DXGI_PRESENT_TEST) == 0;
    if (frame) BeforePresent();
    const HRESULT hr = g_present(sc, sync, flags);
    if (frame) AfterPresent();
    return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    const bool frame = (flags & DXGI_PRESENT_TEST) == 0;
    if (frame) BeforePresent();
    const HRESULT hr = g_present1(sc, sync, flags, p);
    if (frame) AfterPresent();
    return hr;
}

bool CalledFromStreamline(void* ret) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(ret), &mod))
        return false;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(mod, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsnicmp(name, L"sl.", 3) == 0 || _wcsnicmp(name, L"nvngx", 5) == 0;
}

thread_local bool t_creating = false;

bool InitStreamline(ID3D12Device* device, std::string& error);

bool EnsureStreamline(IUnknown* queueOrDevice) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_initTried) return g_ready;
    ID3D12CommandQueue* queue = nullptr;
    if (!queueOrDevice || FAILED(queueOrDevice->QueryInterface(IID_PPV_ARGS(&queue)))) return ReleaseWindow("no command queue"), false;
    g_initTried = true;
    ID3D12Device* device = nullptr;
    const HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&device));
    queue->Release();
    std::string err;
    if (FAILED(hr) || !device) err = "couldn't get the swapchain's device";
    else if (!InitStreamline(device, err)) device->Release(), device = nullptr;
    if (!device) {
        g_status = err;
        Log("frame generation: %s", err.c_str());
        ReleaseWindow("Streamline didn't start");
        return false;
    }
    device->Release();
    g_ready = true;
    g_status = "ready";
    Log("frame generation: Streamline 2.14 started for the game's swapchain");
    return true;
}

void* UpgradeFactory(IUnknown* factory) {
    factory->AddRef();
    void* p = factory;
    const sl::Result r = g_sl.upgradeInterface(&p);
    if (r != sl::Result::eOk || !p || p == factory) {
        factory->Release();
        Log("frame generation: slUpgradeInterface(factory) failed: %d", static_cast<int>(r));
        return nullptr;
    }
    return p;
}

void HookProxyPresent(IDXGISwapChain* sc) {
    const bool hooked = Patch(sc, 8, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_present)) &&
                        Patch(sc, 22, reinterpret_cast<void*>(&HookPresent1), reinterpret_cast<void**>(&g_present1));
    g_upgraded = hooked;
    Log("frame generation: swapchain created through Streamline%s", hooked ? "" : " (present hook FAILED)");
}

// Streamline refused the swapchain: shut it down, and the game gets its own swapchain (CallistoDLSS 1.0.4).
void StreamlineSwapchainFailed(const char* call, HRESULT hr) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_slSwapchainFailed = true;
    Log("frame generation: %s through Streamline failed: 0x%08lx; the game's own swapchain is used", call,
        static_cast<unsigned long>(hr));
    if (g_ready) {
        g_ready = false;
        g_token = nullptr;
        g_upgraded = false;
        g_fgOn = false;
        g_sl.shutdown();
        Log("frame generation: Streamline shut down");
    }
    g_status = "Streamline couldn't create the game's swapchain (see the log)";
    ReleaseWindow("the game's own swapchain is used");
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    if (t_creating || CalledFromStreamline(_ReturnAddress()) || g_slSwapchainFailed || !EnsureStreamline(dev))
        return g_createSwapChain(f, dev, desc, out);
    void* proxy = UpgradeFactory(f);
    if (!proxy) return g_createSwapChain(f, dev, desc, out);
    t_creating = true;
    const HRESULT hr = static_cast<IDXGIFactory*>(proxy)->CreateSwapChain(dev, desc, out);
    t_creating = false;
    static_cast<IUnknown*>(proxy)->Release();
    if (SUCCEEDED(hr) && out && *out) {
        HookProxyPresent(*out);
        HudSetQueue(dev);
        return hr;
    }
    StreamlineSwapchainFailed("CreateSwapChain", hr);
    if (out) *out = nullptr;
    return g_createSwapChain(f, dev, desc, out);
}

HRESULT STDMETHODCALLTYPE HookCreateForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* output, IDXGISwapChain1** out) {
    if (t_creating || CalledFromStreamline(_ReturnAddress()) || g_slSwapchainFailed || !EnsureStreamline(dev))
        return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
    Log("frame generation: slUpgradeInterface(factory)");
    void* proxy = UpgradeFactory(f);
    if (!proxy) return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
    Log("frame generation: CreateSwapChainForHwnd through Streamline");
    t_creating = true;
    const HRESULT hr = static_cast<IDXGIFactory2*>(proxy)->CreateSwapChainForHwnd(dev, hwnd, desc, fs, output, out);
    t_creating = false;
    static_cast<IUnknown*>(proxy)->Release();
    if (SUCCEEDED(hr) && out && *out) {
        HookProxyPresent(*out);
        HudSetQueue(dev);
        return hr;
    }
    StreamlineSwapchainFailed("CreateSwapChainForHwnd", hr);
    if (out) *out = nullptr;
    return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
}

bool HookFactory(std::string& error) {
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    HMODULE dxgi = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
    using CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
    auto create = dxgi ? reinterpret_cast<CreateFactory2>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
    IDXGIFactory2* factory = nullptr;
    if (!create || FAILED(create(0, IID_PPV_ARGS(&factory)))) {
        error = "couldn't create a DXGI factory";
        return false;
    }
    const bool ok = Patch(factory, 10, reinterpret_cast<void*>(&HookCreateSwapChain), reinterpret_cast<void**>(&g_createSwapChain)) &&
                    Patch(factory, 15, reinterpret_cast<void*>(&HookCreateForHwnd), reinterpret_cast<void**>(&g_createForHwnd));
    factory->Release();
    if (!ok) error = "couldn't hook swapchain creation";
    return ok;
}

// ---------------------------------------------------------------- HUD-less colour

// DLSS-G keeps the HUD steady when it also gets the frame without the HUD. RDR2 (docs/FINDINGS.md):
// ps1af8e6ca copies the finished scene (r11g11b10f) into the 4K HUD target, the HUD is drawn on it, and
// ps8405e2ef encodes it to the back buffer (optional decode, BT.709 -> 2020, nits scale, PQ). We copy the
// HUD target at the first command after ps1af8e6ca's draw, read ps8405e2ef's constants (CB1 at b18) when
// its tables are bound, and at the Present encode the copy the same way on our own command list
// (hudless.hlsl) into a back-buffer-format texture tagged as kBufferTypeHUDLessColor.
struct HudList {
    bool copyPipe = false, encodePipe = false;
    ID3D12Resource* rt = nullptr;  // render target 0
};
std::mutex g_hudMutex;
std::unordered_map<uint64_t, HudList> g_hudLists;  // by native command list
std::map<uint64_t, HudCopy> g_hudCopied;           // native list -> copy recorded in it (g_mutex)

struct EncodeConstants {
    uint32_t flags[4];
    float c0[4], c2[4], c3[4];
};
std::mutex g_encMutex;
bool g_encKnown = false, g_lutOn = false;
EncodeConstants g_enc{};
std::atomic<bool> g_encWanted{true};  // read the constants (asked again at every Present)

struct HudPass {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;  // the swapchain's (native)
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    UINT inc = 0;
    ID3D12CommandAllocator* alloc[2] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    uint64_t fenceValue = 0, slotFence[2] = {};
    ID3D12Resource* copy[2] = {};
    ID3D12Resource* out[2] = {};
    D3D12_RESOURCE_DESC copyDesc{};
    uint32_t outW = 0, outH = 0;
    DXGI_FORMAT outFormat = DXGI_FORMAT_UNKNOWN;
    bool failed = false;
    uint32_t gen = 0;  // texture generation
} g_hud;
std::mutex g_hudPassMutex;  // g_hud
int g_hudNext = 0;
// Copies submitted, by the frame they belong to (g_mutex): the game submits frame N+1 before presenting N,
// so a copy goes to the frame whose inputs were handed over last (the HUD pass follows the DLSS call).
std::map<uint32_t, HudCopy> g_hudReady;
std::atomic<uint64_t> g_hudTagged{0};
std::string g_hudStatus = "waiting for the game's HUD pass";

template <typename T>
void SafeRelease(T*& p) {
    if (p) p->Release(), p = nullptr;
}

void ReleaseHudTextures() {
    for (int i = 0; i < 2; ++i) Retire(g_hud.copy[i]), Retire(g_hud.out[i]), g_hud.copy[i] = g_hud.out[i] = nullptr;
    ++g_hud.gen;  // copies queued for a Present refer to the old textures
    g_hud.copyDesc = {}, g_hud.outW = g_hud.outH = 0;
}

void ReleaseHud() {
    std::lock_guard<std::mutex> lock(g_hudPassMutex);
    if (g_hud.queue && g_hud.fence && g_hud.event) {
        g_hud.queue->Signal(g_hud.fence, ++g_hud.fenceValue);
        if (g_hud.fence->GetCompletedValue() < g_hud.fenceValue) {
            g_hud.fence->SetEventOnCompletion(g_hud.fenceValue, g_hud.event);
            WaitForSingleObject(g_hud.event, 1000);
        }
    }
    ReleaseHudTextures();
    SafeRelease(g_hud.list);
    for (auto& a : g_hud.alloc) SafeRelease(a);
    SafeRelease(g_hud.heap), SafeRelease(g_hud.pso), SafeRelease(g_hud.rs), SafeRelease(g_hud.fence);
    SafeRelease(g_hud.queue), SafeRelease(g_hud.dev);
    if (g_hud.event) CloseHandle(g_hud.event), g_hud.event = nullptr;
    g_hud.failed = false;
}

bool HudFail(const char* what, HRESULT hr) {
    g_hud.failed = true;
    g_hudStatus = Format("off: %s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    Log("HUD-less frames: %s", g_hudStatus.c_str());
    return false;
}

// Root signature, pipeline, descriptor heap, command list and fence on the swapchain's device.
bool HudPassObjects() {  // g_hudPassMutex held
    if (g_hud.pso) return true;
    if (g_hud.failed || !g_hud.queue) return false;
    HRESULT hr = g_hud.queue->GetDevice(IID_PPV_ARGS(&g_hud.dev));
    if (FAILED(hr)) return HudFail("GetDevice", hr);
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV, ranges[1].NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = sizeof(EncodeConstants) / 4;
    for (int i = 0; i < 2; ++i) {
        params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
    }
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 3, rsd.pParameters = params;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (err) err->Release();
    if (FAILED(hr)) return HudFail("D3D12SerializeRootSignature", hr);
    hr = g_hud.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_hud.rs));
    blob->Release();
    if (FAILED(hr)) return HudFail("CreateRootSignature", hr);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_hud.rs;
    pd.CS = {g_hudlessCS, sizeof(g_hudlessCS)};
    hr = g_hud.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_hud.pso));
    if (FAILED(hr)) return HudFail("CreateComputePipelineState", hr);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, hd.NumDescriptors = 4, hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = g_hud.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_hud.heap));
    if (FAILED(hr)) return HudFail("CreateDescriptorHeap", hr);
    g_hud.inc = g_hud.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto& a : g_hud.alloc) {
        hr = g_hud.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        if (FAILED(hr)) return HudFail("CreateCommandAllocator", hr);
    }
    hr = g_hud.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_hud.alloc[0], nullptr, IID_PPV_ARGS(&g_hud.list));
    if (FAILED(hr)) return HudFail("CreateCommandList", hr);
    g_hud.list->Close();
    hr = g_hud.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_hud.fence));
    if (FAILED(hr)) return HudFail("CreateFence", hr);
    g_hud.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Log("HUD-less frames: encode pass ready");
    return true;
}

// Two copies of the HUD target (its format) and two outputs in the back buffer's format, all resting in
// the shader-resource state, with their descriptors.
bool HudTextures(ID3D12Resource* target) {  // g_hudPassMutex held
    const D3D12_RESOURCE_DESC td = target->GetDesc();
    const DXGI_FORMAT outFormat = static_cast<DXGI_FORMAT>(g_bbFormat);
    if (SameDesc(td, g_hud.copyDesc) && g_hud.outW == g_bbWidth && g_hud.outH == g_bbHeight && g_hud.outFormat == outFormat)
        return g_hud.copy[0] != nullptr;
    ReleaseHudTextures();
    g_hud.copyDesc = td, g_hud.outW = g_bbWidth, g_hud.outH = g_bbHeight, g_hud.outFormat = outFormat;
    if (!g_bbWidth || td.Width != g_bbWidth || td.Height != g_bbHeight) {
        g_hudStatus = Format("off: HUD target %llux%u isn't the back buffer's size", td.Width, td.Height);
        Log("HUD-less frames: %s", g_hudStatus.c_str());
        return false;
    }
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC cd = td;
    cd.Flags = D3D12_RESOURCE_FLAG_NONE, cd.MipLevels = 1, cd.DepthOrArraySize = 1;
    D3D12_RESOURCE_DESC od = cd;
    od.Format = outFormat;
    od.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_hud.heap->GetCPUDescriptorHandleForHeapStart();
    const bool direct = cd.Format == outFormat;  // SDR: the copy is the HUD-less frame
    for (int i = 0; i < 2; ++i) {
        HRESULT hr = g_hud.dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &cd, kSrvState, nullptr, IID_PPV_ARGS(&g_hud.copy[i]));
        if (direct && SUCCEEDED(hr)) continue;
        if (SUCCEEDED(hr))
            hr = g_hud.dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &od, kSrvState, nullptr, IID_PPV_ARGS(&g_hud.out[i]));
        if (FAILED(hr)) {
            ReleaseHudTextures();
            return HudFail("creating the HUD-less textures", hr);
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = cd.Format, sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, sv.Texture2D.MipLevels = 1;
        g_hud.dev->CreateShaderResourceView(g_hud.copy[i], &sv, {cpu.ptr + (2 * i) * g_hud.inc});
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
        uv.Format = outFormat, uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_hud.dev->CreateUnorderedAccessView(g_hud.out[i], nullptr, &uv, {cpu.ptr + (2 * i + 1) * g_hud.inc});
    }
    Log("HUD-less frames: copies of the %llux%u HUD target (format %u), output format %u%s", td.Width, td.Height,
        static_cast<unsigned>(td.Format), static_cast<unsigned>(outFormat), direct ? " (used as they are)" : " (encoded)");
    g_hudStatus = "running";
    return true;
}

HudList* HudFind(command_list* cl) {  // g_hudMutex held
    auto it = g_hudLists.find(cl->get_native());
    return it == g_hudLists.end() ? nullptr : &it->second;
}

// Right after ps1af8e6ca's draw (which this add-on records itself, see OnDrawHud): copy the HUD target,
// a render target there for sure.
void HudCopyTarget(command_list* cl, ID3D12Resource* target) {
    int slot = 0;
    uint32_t gen = 0;
    ID3D12Resource* copy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_hudPassMutex);
        if (!HudPassObjects() || !HudTextures(target)) return;
        slot = g_hudNext;
        g_hudNext ^= 1;
        copy = g_hud.copy[slot], gen = g_hud.gen;
    }
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native());
    const D3D12_RESOURCE_BARRIER before[2] = {
        Transition(target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(copy, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST)};
    const D3D12_RESOURCE_BARRIER after[2] = {
        Transition(target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
        Transition(copy, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState)};
    list->ResourceBarrier(2, before);
    list->CopyResource(copy, target);
    list->ResourceBarrier(2, after);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_hudCopied[cl->get_native()] = {slot, gen};
}

void HudBindPipeline(command_list* cl, pipeline pipe) {
    const bool copy = g_hudCopyPipes.Has(pipe.handle);
    const bool encode = g_encodePipes.Has(pipe.handle);
    std::lock_guard<std::mutex> lock(g_hudMutex);
    HudList* l = HudFind(cl);
    if (!l) {
        if (!copy && !encode) return;
        l = &g_hudLists[cl->get_native()];
    }
    l->copyPipe = copy, l->encodePipe = encode;
}

// The output the HUD-less frames are made for. HDR10 (PQ into rgb10a2): ps1af8e6ca copies the scene into
// a separate r11g11b10f HUD target and ps8405e2ef encodes that to the back buffer, so our copy is encoded
// the same way (hudless.hlsl). SDR (8-bit): ps1af8e6ca draws the finished scene straight into the back
// buffer and the HUD goes on top (0.3.3 probe), so our copy is the HUD-less frame as it is.
enum OutKind : int { kOutOther, kOutHdr10, kOutSdr };
std::atomic<int> g_outKind{kOutOther};

std::atomic<uint64_t> g_presentQueue{0};  // native queue the game presents on

// Whether <q> is the queue the game presents on (or that isn't known yet): our encode runs there, and
// Streamline reads the inputs there, after the lists submitted before the Present.
bool OnPresentQueue(command_queue* q) {
    const uint64_t p = g_presentQueue.load(std::memory_order_relaxed);
    return !p || q->get_native() == p;
}

// A list holding a HUD copy was submitted.
void HudSubmitted(command_queue* q, const HudCopy& c) {  // g_mutex held
    if (!OnPresentQueue(q)) {
        static bool logged = false;
        if (!logged) logged = true, Log("HUD-less frames: HUD pass submitted on another queue than the Present's: not used");
        return;
    }
    const uint32_t frame = g_inputs.last != UINT32_MAX && g_inputs.last - g_frame < 2 ? g_inputs.last : g_frame;
    g_hudReady[frame] = c;
    while (g_hudReady.size() > 3) g_hudReady.erase(g_hudReady.begin());
}

void OnPresentHdr(command_queue* queue, swapchain* sc, const rect*, const rect*, uint32_t, const rect*) {
    if (queue) g_presentQueue = queue->get_native();
    const resource bb = sc->get_current_back_buffer();
    const format f = bb.handle ? sc->get_device()->get_resource_desc(bb).texture.format : format::unknown;
    const color_space cs = sc->get_color_space();
    int kind = kOutOther;
    if (cs == color_space::hdr10_st2084 && f == format::r10g10b10a2_unorm) kind = kOutHdr10;
    else if ((cs == color_space::srgb_nonlinear || cs == color_space::unknown) &&
             (f == format::b8g8r8a8_unorm || f == format::r8g8b8a8_unorm || f == format::b8g8r8a8_unorm_srgb ||
              f == format::r8g8b8a8_unorm_srgb))
        kind = kOutSdr;
    if (kind != g_outKind.exchange(kind))
        Log("HUD-less frames: %s", kind == kOutHdr10 ? "HDR10 output" : kind == kOutSdr ? "SDR output" : "output not supported: off");
}

bool HudOn() { return g_ready && g_set.hudless && g_set.mode != kOff && g_outKind.load(std::memory_order_relaxed) != kOutOther; }

void HudSetQueue(IUnknown* queue) {
    ID3D12CommandQueue* q = nullptr;
    if (!queue || FAILED(queue->QueryInterface(IID_PPV_ARGS(&q)))) return;
    std::lock_guard<std::mutex> lock(g_hudPassMutex);
    SafeRelease(g_hud.queue);
    g_hud.queue = q;
}

void OnBindRenderTargetsHud(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view) {
    if (!HudOn()) return;
    ID3D12Resource* rt = nullptr;
    if (count && rtvs[0].handle) rt = reinterpret_cast<ID3D12Resource*>(cl->get_device()->get_resource_from_view(rtvs[0]).handle);
    std::lock_guard<std::mutex> lock(g_hudMutex);
    HudList* l = HudFind(cl);
    if (!l) {
        if (!rt) return;
        l = &g_hudLists[cl->get_native()];
    }
    l->rt = rt;
}

// The HUD target when this draw is ps1af8e6ca's.
ID3D12Resource* HudCopyDrawTarget(command_list* cl) {
    if (!HudOn()) return nullptr;
    std::lock_guard<std::mutex> lock(g_hudMutex);
    HudList* l = HudFind(cl);
    return l && l->copyPipe ? l->rt : nullptr;
}

// ps1af8e6ca's draw is recorded here on the native list, then the copy right after it (returning true
// skips ReShade's own call of the draw).
bool OnDrawHud(command_list* cl, uint32_t vertices, uint32_t instances, uint32_t firstVertex, uint32_t firstInstance) {
    ID3D12Resource* target = HudCopyDrawTarget(cl);
    if (!target) return false;
    reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native())->DrawInstanced(vertices, instances, firstVertex, firstInstance);
    HudCopyTarget(cl, target);
    return true;
}

bool OnDrawIndexedHud(command_list* cl, uint32_t indices, uint32_t instances, uint32_t firstIndex, int32_t vertexOffset,
                      uint32_t firstInstance) {
    ID3D12Resource* target = HudCopyDrawTarget(cl);
    if (!target) return false;
    reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native())
        ->DrawIndexedInstanced(indices, instances, firstIndex, vertexOffset, firstInstance);
    HudCopyTarget(cl, target);
    return true;
}

void HudResetList(command_list* cl) {
    {
        std::lock_guard<std::mutex> lock(g_hudMutex);
        auto it = g_hudLists.find(cl->get_native());
        if (it != g_hudLists.end()) g_hudLists.erase(it);
    }
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_hudCopied.erase(cl->get_native());
}

// ps8405e2ef's constants: CB1 at b18 (5 float4).
void OnBindTablesHud(command_list* cl, shader_stage stages, pipeline_layout layout, uint32_t first, uint32_t count,
                     const descriptor_table* tables, uint32_t, const uint32_t*) {
    if (!g_encWanted.load(std::memory_order_relaxed) || (stages & shader_stage::pixel) == 0 || !HudOn()) return;
    {
        std::lock_guard<std::mutex> lock(g_hudMutex);
        HudList* l = HudFind(cl);
        if (!l || !l->encodePipe) return;
    }
    device* dev = cl->get_device();
    descriptor_tracking* dt = dev->get_private_data<descriptor_tracking>();
    if (!dt) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (!tables[i].handle) continue;
        const pipeline_layout_param p = dt->get_pipeline_layout_param(layout, first + i);
        if (p.type != pipeline_layout_param_type::descriptor_table || !p.descriptor_table.ranges) continue;
        for (uint32_t r = 0; r < p.descriptor_table.count; ++r) {
            const descriptor_range& range = p.descriptor_table.ranges[r];
            if (range.type != descriptor_type::constant_buffer || range.dx_register_space != 0) continue;
            if (range.dx_register_index > 18 || range.dx_register_index + range.count <= 18) continue;
            descriptor_heap heap = {0};
            uint32_t offset = 0;
            dev->get_descriptor_heap_offset(tables[i], range.binding + (18 - range.dx_register_index), 0, &heap, &offset);
            const buffer_range b = dt->get_buffer_range(heap, offset);
            float f[20];
            if (!b.buffer.handle || !ReadUpload(dev, b.buffer.handle, b.offset, sizeof(f), f)) continue;
            uint32_t u[20];
            memcpy(u, f, sizeof(u));
            EncodeConstants e{};
            e.flags[0] = (u[3] != 0 && u[2] == 0) ? 1u : 0u;  // [0].w != 0 && [0].z == 0: the input is linear
            memcpy(e.c0, f + 0, 16), memcpy(e.c2, f + 8, 16), memcpy(e.c3, f + 12, 16);
            const bool lut = u[16] != 0;  // [4].x
            g_encWanted = false;
            std::lock_guard<std::mutex> lock(g_encMutex);
            const bool changed = !g_encKnown || memcmp(&e, &g_enc, sizeof(e)) != 0 || lut != g_lutOn;
            g_enc = e, g_lutOn = lut, g_encKnown = true;
            static int logs = 0;
            if (changed && logs++ < 20)
                Log("HUD-less frames: encode constants: scale %.3f, PQ normalization %.1f, %s input (decode %.4f %.4f %.4f %.4f), LUT %s",
                    e.c0[0], e.c3[3], e.flags[0] ? "linear" : "encoded", e.c2[3], e.c3[0], e.c3[1], e.c3[2],
                    lut ? "ON: HUD-less frames off" : "off");
            return;
        }
    }
}

// At the Present: encode this frame's copy on our command list (the swapchain's queue runs it after the
// game's work) and tag it for the frame being presented.
void TagHudless(ID3D12Resource* frame);

void HudBeforePresent() {  // g_mutex held
    g_encWanted = true;  // read the encode constants every frame: the game switches them in transitions
    auto ready = g_hudReady.find(g_frame);
    if (ready == g_hudReady.end()) return void(g_hudReady.erase(g_hudReady.begin(), g_hudReady.upper_bound(g_frame)));
    const HudCopy copy = ready->second;
    g_hudReady.erase(g_hudReady.begin(), g_hudReady.upper_bound(g_frame));
    const int slot = copy.slot;
    if (!HudOn() || !g_token) return;
    std::lock_guard<std::mutex> lock(g_hudPassMutex);
    if (copy.gen != g_hud.gen || !g_hud.pso || !g_hud.copy[slot]) return;
    const bool sdr = g_outKind == kOutSdr;
    if (sdr != (g_hud.copyDesc.Format == g_hud.outFormat)) return void(++g_tagWhy["HUD-less: copy doesn't match the output"]);
    if (sdr) return TagHudless(g_hud.copy[slot]);
    if (!g_hud.out[slot]) return;
    EncodeConstants e;
    {
        std::lock_guard<std::mutex> lock(g_encMutex);
        if (!g_encKnown || g_lutOn) return void(++g_tagWhy[g_lutOn ? "HUD-less: game LUT on" : "HUD-less: no encode constants yet"]);
        e = g_enc;
    }
    if (g_hud.fence->GetCompletedValue() < g_hud.slotFence[slot]) {
        g_hud.fence->SetEventOnCompletion(g_hud.slotFence[slot], g_hud.event);
        WaitForSingleObject(g_hud.event, 100);
        if (g_hud.fence->GetCompletedValue() < g_hud.slotFence[slot])
            return void(++g_tagWhy["HUD-less: GPU behind, frame skipped"]);  // the allocator is still in use
    }
    if (FAILED(g_hud.alloc[slot]->Reset()) || FAILED(g_hud.list->Reset(g_hud.alloc[slot], g_hud.pso))) {
        HudFail("resetting the command list", E_FAIL);
        return;
    }
    ID3D12GraphicsCommandList* l = g_hud.list;
    const D3D12_RESOURCE_BARRIER toUav =
        Transition(g_hud.out[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    l->ResourceBarrier(1, &toUav);
    l->SetDescriptorHeaps(1, &g_hud.heap);
    l->SetComputeRootSignature(g_hud.rs);
    l->SetComputeRoot32BitConstants(0, sizeof(e) / 4, &e, 0);
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_hud.heap->GetGPUDescriptorHandleForHeapStart();
    l->SetComputeRootDescriptorTable(1, {gpu.ptr + (2 * slot) * g_hud.inc});
    l->SetComputeRootDescriptorTable(2, {gpu.ptr + (2 * slot + 1) * g_hud.inc});
    l->Dispatch((g_hud.outW + 7) / 8, (g_hud.outH + 7) / 8, 1);
    const D3D12_RESOURCE_BARRIER toSrv =
        Transition(g_hud.out[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState);
    l->ResourceBarrier(1, &toSrv);
    l->Close();
    ID3D12CommandList* lists[] = {l};
    g_hud.queue->ExecuteCommandLists(1, lists);
    g_hud.queue->Signal(g_hud.fence, ++g_hud.fenceValue);
    g_hud.slotFence[slot] = g_hud.fenceValue;
    TagHudless(g_hud.out[slot]);
}

// The HUD-less frame for the frame being presented (in the shader-resource state).
void TagHudless(ID3D12Resource* frame) {
    sl::Resource res(sl::ResourceType::eTex2d, frame, nullptr, nullptr, kSrvState);
    const sl::Extent extent{0, 0, g_hud.outW, g_hud.outH};
    const sl::ResourceTag tag(&res, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent);
    const sl::Result r = g_sl.setTagForFrame(*g_token, sl::ViewportHandle(0), &tag, 1, nullptr);
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 5) Log("HUD-less frames: slSetTagForFrame failed: %d", static_cast<int>(r));
        return;
    }
    if (++g_hudTagged == 1) Log("HUD-less frames: first HUD-less frame tagged");
}

std::map<uint64_t, HudCopy>& HudCopied() { return g_hudCopied; }

// ---------------------------------------------------------------- holding back the game window

// RDR2FG-WindowHold.dll (src/windowhold.cpp) hides the game window from other mods' FindWindow from the
// first load until the first frame is presented: ScriptHookRDR2 reads the game's swapchain pointer as
// soon as it finds the window, and Streamline's start leaves it null for seconds (docs/FINDINGS.md 6).
// It's a separate DLL because ReShade unloads this add-on between the game's startup test devices.
using HoldFn = int (*)(unsigned int);
using ReleaseFn = int (*)();
ReleaseFn g_releaseWindow = nullptr;

void HoldWindow() {
    HMODULE m = LoadLibraryW((ExeDir() + L"RDR2FG-WindowHold.dll").c_str());
    auto hold = m ? reinterpret_cast<HoldFn>(GetProcAddress(m, "HoldGameWindow")) : nullptr;
    g_releaseWindow = m ? reinterpret_cast<ReleaseFn>(GetProcAddress(m, "ReleaseGameWindow")) : nullptr;
    if (!hold || !g_releaseWindow) {
        Log("frame generation: RDR2FG-WindowHold.dll missing: mods like ScriptHookRDR2 may crash while Streamline starts");
        return;
    }
    const int r = hold(120000);
    if (r >= 0) Log("frame generation: game window hidden from other mods until the first frame (%d of 4 hooks)", r);
    g_holdWindow = true;
}

void ReleaseWindow(const char* why) {
    if (!g_holdWindow.exchange(false) || !g_releaseWindow) return;
    Log("frame generation: game window visible to other mods again (%s; %d lookups held back)", why, g_releaseWindow());
}

// ---------------------------------------------------------------- crash diagnostics

// While Streamline starts and for the first 600 frames with frame generation inputs, faults are logged
// with a stack (module + offset) before the game's own crash handler sees them: startup is where
// conflicts with other mods show up (0.1.0 crashed inside RDR2.exe during slInit), and the game's
// handler often leaves no report.

std::atomic<int> g_diagLogs{0};
PVOID g_veh = nullptr;

void Where(DWORD64 addr, char* out, size_t n) {
    HMODULE mod = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &mod))
        GetModuleFileNameA(mod, path, MAX_PATH);
    const char* name = strrchr(path, '\\');
    snprintf(out, n, "%s+0x%llx", name ? name + 1 : path, static_cast<unsigned long long>(addr - reinterpret_cast<DWORD64>(mod)));
}

int Unwind(CONTEXT* ctx, DWORD64* frames, int max) {
    int n = 0;
    __try {
        for (; n < max && ctx->Rip; ++n) {
            frames[n] = ctx->Rip;
            DWORD64 base = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx->Rip, &base, nullptr);
            if (!fe) {
                ctx->Rip = *reinterpret_cast<DWORD64*>(ctx->Rsp);
                ctx->Rsp += 8;
            } else {
                PVOID handler = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx->Rip, fe, ctx, &handler, &frame, nullptr);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

LONG CALLBACK OnException(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!g_diag || code < 0xc0000000u || code == 0xe06d7363u) return EXCEPTION_CONTINUE_SEARCH;
    if (g_diagLogs++ >= 12) return EXCEPTION_CONTINUE_SEARCH;
    char where[160];
    Where(reinterpret_cast<DWORD64>(ep->ExceptionRecord->ExceptionAddress), where, sizeof(where));
    std::string s;
    if (code == 0xc0000005u && ep->ExceptionRecord->NumberParameters >= 2) {
        char buf[64];
        snprintf(buf, sizeof(buf), " (%s 0x%llx)", ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                 static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1]));
        s = buf;
    }
    CONTEXT ctx = *ep->ContextRecord;
    DWORD64 frames[20];
    const int n = Unwind(&ctx, frames, 20);
    for (int i = 0; i < n; ++i) {
        char w[160];
        Where(frames[i], w, sizeof(w));
        s += i ? " <- " : "; stack: ";
        s += w;
    }
    Log("exception 0x%08lx at %s thread %lu%s", code, where, GetCurrentThreadId(), s.c_str());
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---------------------------------------------------------------- Streamline

// Streamline's warnings and errors: the first 3 of each message, then every 500th with a count. A frame
// without inputs (entering a menu, before frame generation pauses) makes DLSS-G report the missing
// depth and motion vectors on every frame.
void OnSlLog(sl::LogType type, const char* msg) {
    if (type == sl::LogType::eInfo) return;
    std::string s = msg ? msg : "";
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    const size_t text = s.rfind(']');  // after "[time][streamline][error][tid][time]file:line[function]"
    std::string key;
    for (char c : text == std::string::npos ? s : s.substr(text + 1))
        if (c < '0' || c > '9') key += c;  // frame numbers differ per message
    static std::mutex m;
    static std::map<std::string, uint32_t> seen;
    uint32_t n;
    {
        std::lock_guard<std::mutex> lock(m);
        n = ++seen[key];
    }
    if (n > 3 && n % 500 != 0) return;
    Log("streamline %s: %s%s", type == sl::LogType::eError ? "error" : "warning", s.c_str(),
        n > 3 ? Format(" (%u times)", n).c_str() : "");
}

// The GPU behind <luid>, by name, and whether it is NVIDIA's.
std::string AdapterName(LUID luid, bool* nvidia) {
    *nvidia = false;
    IDXGIFactory4* f = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return "unknown GPU";
    IDXGIAdapter1* a = nullptr;
    std::string name = "unknown GPU";
    if (SUCCEEDED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a)))) {
        DXGI_ADAPTER_DESC1 d = {};
        if (SUCCEEDED(a->GetDesc1(&d))) {
            char buf[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, buf, sizeof(buf), nullptr, nullptr);
            name = buf;
            *nvidia = d.VendorId == 0x10de;
        }
        a->Release();
    }
    f->Release();
    return name;
}

// What a Streamline support check's result means for the player.
std::string NotSupported(sl::Result r, const std::string& gpu, bool nvidia) {
    if (!nvidia) return "needs an NVIDIA RTX 40 or 50 series GPU (this is " + gpu + ")";
    switch (r) {
        case sl::Result::eErrorDriverOutOfDate: return "the NVIDIA driver is too old: update it";
        case sl::Result::eErrorOSOutOfDate: return "Windows is too old: needs Windows 10 20H1 or later";
        case sl::Result::eErrorOSDisabledHWS:
            return "turn on Hardware-accelerated GPU scheduling (Windows Settings > Display > Graphics), then restart Windows";
        case sl::Result::eErrorAdapterNotSupported:
        case sl::Result::eErrorNoSupportedAdapterFound:
            return "needs an RTX 40 or 50 series GPU (this is " + gpu + ")";
        default:
            return "DLSS Frame Generation isn't available on " + gpu + " (Streamline result " + std::to_string(static_cast<int>(r)) +
                   "): needs an RTX 40/50, a recent driver and Hardware-accelerated GPU scheduling";
    }
}

template <typename T>
bool Proc(T*& fn, const char* name) {
    fn = reinterpret_cast<T*>(GetProcAddress(g_sl.mod, name));
    return fn != nullptr;
}

template <typename T>
void Feature(sl::Feature f, T*& fn, const char* name) {
    void* p = nullptr;
    fn = g_sl.getFeatureFunction(f, name, p) == sl::Result::eOk ? reinterpret_cast<T*>(p) : nullptr;
    if (!fn) Log("frame generation: %s not available", name);
}

// For vkfg.cpp: never unload this add-on (Streamline keeps pointers into it) and log crashes.
void PinAndLogCrashesImpl() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&PinAndLogCrashesImpl), &self);
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, &OnException);
    g_diag = true;
}

bool InitStreamline(ID3D12Device* device, std::string& error) {
    // Streamline keeps pointers into this add-on (its log callback, the Present hooks): never unload it.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&InitStreamline), &self);
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, &OnException);
    g_diag = true;
    Log("frame generation: starting Streamline");
    static std::wstring dir;
    dir = ExeDir() + L"streamline\\";
    const std::wstring interposer = dir + L"sl.interposer.dll";
    if (GetFileAttributesW(interposer.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = "streamline\\sl.interposer.dll missing next to RDR2.exe";
        return false;
    }
    if (!sl::security::verifyEmbeddedSignature(interposer.c_str())) {
        error = "sl.interposer.dll isn't signed by NVIDIA";
        return false;
    }
    // Streamline starts NGX before the game does, with streamline\ as its feature path, so the game's
    // DLSS has to be there too (the same version the game runs): copied when missing or different.
    {
        const std::wstring game = ExeDir() + L"nvngx_dlss.dll", ours = dir + L"nvngx_dlss.dll";
        WIN32_FILE_ATTRIBUTE_DATA a = {}, b = {};
        if (GetFileAttributesExW(game.c_str(), GetFileExInfoStandard, &a) &&
            (!GetFileAttributesExW(ours.c_str(), GetFileExInfoStandard, &b) || a.nFileSizeLow != b.nFileSizeLow ||
             a.nFileSizeHigh != b.nFileSizeHigh || CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) != 0)) {
            if (CopyFileW(game.c_str(), ours.c_str(), FALSE)) Log("frame generation: copied the game's nvngx_dlss.dll into streamline\\");
            else Log("frame generation: couldn't copy the game's nvngx_dlss.dll into streamline\\ (error %lu)", GetLastError());
        }
    }
    g_sl.mod = LoadLibraryW(interposer.c_str());
    if (!g_sl.mod || !Proc(g_sl.init, "slInit") || !Proc(g_sl.shutdown, "slShutdown") ||
        !Proc(g_sl.isFeatureSupported, "slIsFeatureSupported") || !Proc(g_sl.setTagForFrame, "slSetTagForFrame") ||
        !Proc(g_sl.setConstants, "slSetConstants") || !Proc(g_sl.getFeatureFunction, "slGetFeatureFunction") ||
        !Proc(g_sl.getNewFrameToken, "slGetNewFrameToken") || !Proc(g_sl.setD3DDevice, "slSetD3DDevice") ||
        !Proc(g_sl.upgradeInterface, "slUpgradeInterface")) {
        error = "couldn't load sl.interposer.dll";
        return false;
    }
    sl::Preferences pref{};
    const wchar_t* paths[] = {dir.c_str()};
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = dir.c_str();  // sl.log
    pref.logLevel = sl::LogLevel::eDefault;
    pref.logMessageCallback = &OnSlLog;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    static const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 3;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "RAGE";
    pref.projectId = kProjectId;
    pref.renderAPI = sl::RenderAPI::eD3D12;
    Log("frame generation: slInit");
    sl::Result r = g_sl.init(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) {
        error = "slInit failed (" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }
    Log("frame generation: slSetD3DDevice");
    r = g_sl.setD3DDevice(device);
    if (r != sl::Result::eOk) {
        error = "slSetD3DDevice failed (" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }
    LUID luid = device->GetAdapterLuid();
    sl::AdapterInfo adapter{};
    adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
    adapter.deviceLUIDSizeInBytes = sizeof(luid);
    Log("frame generation: slIsFeatureSupported");
    r = g_sl.isFeatureSupported(sl::kFeatureDLSS_G, adapter);
    if (r != sl::Result::eOk) {
        bool nvidia = false;
        const std::string gpu = AdapterName(luid, &nvidia);
        error = NotSupported(r, gpu, nvidia);
        Log("frame generation: not supported on %s: Streamline result %d", gpu.c_str(), static_cast<int>(r));
        return false;
    }
    Feature(sl::kFeatureDLSS_G, g_sl.dlssgSetOptions, "slDLSSGSetOptions");
    Feature(sl::kFeatureDLSS_G, g_sl.dlssgGetState, "slDLSSGGetState");
    Feature(sl::kFeatureReflex, g_sl.reflexSetOptions, "slReflexSetOptions");
    Feature(sl::kFeatureReflex, g_sl.reflexSleep, "slReflexSleep");
    Feature(sl::kFeatureReflex, g_sl.reflexGetState, "slReflexGetState");
    Feature(sl::kFeaturePCL, g_sl.pclSetMarker, "slPCLSetMarker");
    if (!g_sl.dlssgSetOptions || !g_sl.reflexSetOptions || !g_sl.pclSetMarker) {
        error = "Streamline features missing (see the log)";
        return false;
    }
    ApplyReflex();  // DLSS-G requires Reflex
    const uint32_t first = 0;
    if (g_sl.getNewFrameToken(g_token, &first) != sl::Result::eOk) {
        error = "slGetNewFrameToken failed";
        return false;
    }
    g_frame = 0;
    return true;
}

// Reflex low latency, with Boost if chosen (keeps the GPU clocks up when the CPU limits the frame rate).
void ApplyReflex() {
    if (!g_sl.reflexSetOptions) return;
    sl::ReflexOptions reflex{};
    reflex.mode = g_set.reflex == 1 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
    const sl::Result r = g_sl.reflexSetOptions(reflex);
    if (r != sl::Result::eOk) Log("frame generation: slReflexSetOptions failed: %d", static_cast<int>(r));
    else Log("frame generation: %s", kReflexNames[g_set.reflex]);
}

// The game's own Reflex setting (Documents\Rockstar Games\Red Dead Redemption 2\Settings\system.xml):
// two Reflex controllers fight, so the overlay says to switch the game's off.
void ReadGameReflex() {
    PWSTR docs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) return;
    const std::wstring path = std::wstring(docs) + L"\\Rockstar Games\\Red Dead Redemption 2\\Settings\\system.xml";
    CoTaskMemFree(docs);
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return;
    std::string s;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f);
    const size_t at = s.find("<ReflexSettings>");
    if (at == std::string::npos) return;
    const std::string v = s.substr(at + 16, 40);
    g_gameReflexOn = v.rfind("kSettingReflex_Off", 0) != 0;
    Log("frame generation: game's own Reflex setting: %s", v.substr(0, v.find('<')).c_str());
}

bool g_factoryHooked = false;

void OnInitDevice(device* dev) {
    if (dev->get_api() == device_api::vulkan) {
        static bool logged = false;
        if (!logged) logged = true, Log("frame generation: the game is on Vulkan: the DirectX 12 path stays off");
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (!g_ready) g_status = "off: the game is on Vulkan (see the Vulkan line)";
        return;
    }
    if (dev->get_api() != device_api::d3d12) return;
    // On Vulkan the driver presents through a D3D12 device and DXGI swapchain of its own: not the game's.
    if (VkProbeOn()) {
        static bool logged = false;
        if (!logged) logged = true, Log("frame generation: a D3D12 device while the game is on Vulkan (the driver's): ignored");
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_factoryHooked || !g_set.enabled) return;
    std::string err;
    if (!HookFactory(err)) {
        g_status = err;
        Log("frame generation: %s", err.c_str());
        return;
    }
    g_factoryHooked = true;
    g_status = "waiting for the game's swapchain";
    Log("frame generation: swapchain creation hooked");
}

void OnDestroyDevice(device* dev) {
    if (dev->get_api() != device_api::d3d12) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_pending.clear();
    ReleaseCopies();
    ReleaseHud();
    ReleaseRetired(true);
    if (!g_ready) return;
    g_ready = false;
    g_status = "shut down";
    g_sl.shutdown();
    Log("frame generation: Streamline shut down");
}

void OnResetList(command_list* cl) {
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        auto it = g_camLists.find(cl->get_native());
        if (it != g_camLists.end()) {
            if (it->second) --g_camWanted;
            g_camLists.erase(it);
        }
    }
    HudResetList(cl);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_pending.erase(cl->get_native());
}

uint32_t TargetFrame() {
    if (!g_inputs.Has(g_frame)) return g_frame;
    if (!g_inputs.Has(g_frame + 1)) return g_frame + 1;
    return UINT32_MAX;
}

sl::FrameToken* TokenFor(uint32_t frame) {
    if (frame == g_frame) return g_token;
    sl::FrameToken* t = nullptr;
    return g_sl.getNewFrameToken(t, &frame) == sl::Result::eOk ? t : nullptr;
}

void GiveInputs(const PendingInputs& p) {
    const uint32_t frame = TargetFrame();
    if (frame == UINT32_MAX) return void(++g_tagWhy["third set before a Present, skipped"]);
    if (frame != g_frame) ++g_tagWhy["(given to the next frame)"];
    sl::FrameToken* token = TokenFor(frame);
    if (!token) return void(++g_tagWhy["no frame token"]);
    sl::Result r = g_sl.setConstants(p.constants, *token, sl::ViewportHandle(0));
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("frame generation: slSetConstants failed: %d", static_cast<int>(r));
        return;
    }
    // Our copies (CopyInputs), in the shader-resource state.
    sl::Resource depthRes(sl::ResourceType::eTex2d, p.depth, nullptr, nullptr, kDepthCopyState);
    sl::Resource motionRes(sl::ResourceType::eTex2d, p.motion, nullptr, nullptr, kSrvState);
    const sl::Extent extent{0, 0, p.rw, p.rh};
    const sl::Extent bbExtent{0, 0, g_bbWidth, g_bbHeight};
    const sl::ResourceTag tags[3] = {
        sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        sl::ResourceTag(&motionRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &bbExtent)};
    r = g_sl.setTagForFrame(*token, sl::ViewportHandle(0), tags, g_bbWidth ? 3 : 2, nullptr);
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("frame generation: slSetTagForFrame failed: %d", static_cast<int>(r));
        return;
    }
    g_inputs.Set(frame);
    if (++g_tagged == 1) Log("frame generation: first frame tagged (%ux%u)", p.rw, p.rh);
}

void OnExecute(command_queue* q, command_list* cl) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    std::map<uint64_t, HudCopy>& copied = HudCopied();
    if (!copied.empty()) {
        auto h = copied.find(cl->get_native());
        if (h != copied.end()) HudSubmitted(q, h->second), copied.erase(h);
    }
    if (g_pending.empty()) return;
    auto it = g_pending.find(cl->get_native());
    if (it == g_pending.end()) return;
    if (!OnPresentQueue(q)) {  // not seen in RDR2; Streamline would read the copies unsynchronized
        static bool logged = false;
        if (!logged) logged = true, Log("frame generation: the DLSS call was submitted on another queue than the Present's");
    }
    const PendingInputs p = it->second;
    g_pending.erase(it);
    if (g_ready && g_token) GiveInputs(p);
}

void OnInitSwapchain(swapchain* sc, bool) {
    const resource bb = sc->get_back_buffer(0);
    if (!bb.handle) return;
    const resource_desc d = sc->get_device()->get_resource_desc(bb);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (d.texture.width != g_bbWidth || d.texture.height != g_bbHeight || d.texture.format != g_bbFormat) {
        Log("frame generation: back buffers %ux%u format %u", d.texture.width, d.texture.height, static_cast<uint32_t>(d.texture.format));
        g_appliedMode = -1;
    }
    g_bbWidth = d.texture.width, g_bbHeight = d.texture.height, g_bbFormat = d.texture.format;
}

void OnDestroySwapchain(swapchain*, bool) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_bbWidth = 0;
}

void HelpMarker(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", text);
}

}  // namespace

void PinAndLogCrashes() { PinAndLogCrashesImpl(); }

// ---------------------------------------------------------------- shared with vkfg.cpp (the game on Vulkan)

int FgMode() { return g_set.mode; }
int FgReflex() { return g_set.reflex; }
bool FgHudless() { return g_set.hudless; }
const char* FgModeName(int mode) { return mode >= kOff && mode < kModeCount ? kModeNames[mode] : "?"; }
const char* FgReflexName(int r) { return kReflexNames[r == 1 ? 1 : 0]; }

// A camera block the game bound (vkprobe.cpp's descriptor-set hook), for the jitter match.
void CameraSeen(const float* d) {
    Camera cam;
    memcpy(cam.d, d, kCameraBytes);
    cam.present = g_presents;
    ++g_cameraReads;
    std::lock_guard<std::mutex> lock(g_camMutex);
    if (!g_cameras.empty() && memcmp(g_cameras.back().d, cam.d, kCameraBytes) == 0) return;
    g_cameras.push_back(cam);
    if (g_cameras.size() > 16) g_cameras.erase(g_cameras.begin());
    if (!g_cameraLogged) {
        g_cameraLogged = true;
        Log("vkfg: camera block seen: position %.2f %.2f %.2f, projection %.4f %.4f, jitter %.6f %.6f", cam.d[kPos], cam.d[kPos + 1],
            cam.d[kPos + 2], cam.d[kProj], cam.d[kProj + 5], cam.d[kProj + 8], cam.d[kProj + 9]);
    }
}

// Streamline's constants for a DLSS call (its jitter picks the camera); false with <why> when there is none.
bool ConstantsForDlss(float jx, float jy, uint32_t rw, uint32_t rh, bool reset, sl::Constants& c, const char** why) {
    Camera cam;
    if (!FindCamera(jx, jy, rw, rh, &cam)) {
        static int logged = 0;
        if (logged++ < 3) {
            std::string js;
            {
                std::lock_guard<std::mutex> lock(g_camMutex);
                for (const Camera& k : g_cameras) js += Format(" %.6f,%.6f", k.d[kProj + 8], k.d[kProj + 9]);
            }
            Log("vkfg: no camera for DLSS jitter %.4f,%.4f px (clip %.6f,%.6f); cameras held:%s", jx, jy, -2 * jx / rw, 2 * jy / rh,
                js.empty() ? " none" : js.c_str());
        }
        *why = "no camera for this jitter";
        return false;
    }
    if (!BuildConstants(cam, jx, jy, rw, rh, reset, c)) {
        *why = "camera matrices";
        return false;
    }
    return true;
}

// Once per Present: whether frame generation should run (the same pause and resume rule as on D3D12).
bool FgInputsSteady(bool has) {
    ++g_presents;
    return InputsSteady(has);
}

void FrameGenOnDlss(command_list* cl, ID3D12Resource* depth, ID3D12Resource* motion, uint32_t rw, uint32_t rh, float jx, float jy,
                    bool reset) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready || g_set.mode == kOff || !g_token) return;
    if (!cl) return void(++g_tagWhy["no command list seen"]);
    if (!depth || !motion || !rw || !rh) return void(++g_tagWhy["no depth or motion"]);
    Camera cam;
    if (!FindCamera(jx, jy, rw, rh, &cam)) {
        static int logged = 0;
        if (logged++ < 3) {
            std::string js;
            {
                std::lock_guard<std::mutex> lock(g_camMutex);
                for (const Camera& c : g_cameras) js += Format(" %.6f,%.6f", c.d[kProj + 8], c.d[kProj + 9]);
            }
            Log("frame generation: no camera for DLSS jitter %.4f,%.4f px (clip %.6f,%.6f); cameras held:%s", jx, jy,
                -2 * jx / rw, 2 * jy / rh, js.empty() ? " none" : js.c_str());
        }
        return void(++g_tagWhy["no camera for this jitter"]);
    }
    PendingInputs p;
    if (!BuildConstants(cam, jx, jy, rw, rh, reset, p.constants)) return void(++g_tagWhy["camera matrices"]);
    CopySet copies;
    if (!CopyInputs(reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()), depth, motion, &copies))
        return void(++g_tagWhy["copies"]);
    p.depth = copies.depth, p.motion = copies.motion, p.rw = rw, p.rh = rh;
    if (g_pending.count(cl->get_native())) ++g_tagWhy["two DLSS calls in one list"];
    g_pending[cl->get_native()] = p;
}

bool IsCameraBlock(const float* d) { return CameraLayout(d); }

void RegisterFrameGen() {
    reshade::get_config_value(nullptr, RD_PRODUCT, "FrameGenMode", g_set.mode);
    if (g_set.mode < kOff || g_set.mode >= kModeCount) g_set.mode = kOff;
    reshade::get_config_value(nullptr, RD_PRODUCT, "ObjectSeparation", g_set.separation);
    if (!(g_set.separation >= 1 && g_set.separation <= 40)) g_set.separation = 40;  // the slider's range
    reshade::get_config_value(nullptr, RD_PRODUCT, "HudlessFrames", g_set.hudless);
    reshade::get_config_value(nullptr, RD_PRODUCT, "ReflexMode", g_set.reflex);
    if (g_set.reflex < 0 || g_set.reflex > 1) g_set.reflex = 0;
    g_set.enabled = g_set.mode != kOff;
    if (VkProbeOn()) {  // the game is on Vulkan: vkfg.cpp does frame generation, the DirectX 12 path stays off
        g_status = "off: the game is on Vulkan (see the Vulkan line)";
        return;
    }
    if (g_set.enabled) {
        Log("frame generation: DLSS %s", kModeNames[g_set.mode]);
        HoldWindow();
    }
    ReadGameReflex();
    reshade::register_event<reshade::addon_event::init_device>(&OnInitDevice);
    reshade::register_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
    reshade::register_event<reshade::addon_event::init_swapchain>(&OnInitSwapchain);
    reshade::register_event<reshade::addon_event::destroy_swapchain>(&OnDestroySwapchain);
    reshade::register_event<reshade::addon_event::execute_command_list>(&OnExecute);
    reshade::register_event<reshade::addon_event::reset_command_list>(&OnResetList);
    reshade::register_event<reshade::addon_event::init_pipeline>(&OnInitPipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(&OnDestroyPipelineFg);
    reshade::register_event<reshade::addon_event::bind_pipeline>(&OnBindPipelineCam);
    reshade::register_event<reshade::addon_event::bind_descriptor_tables>(&OnBindTablesCam);
    reshade::register_event<reshade::addon_event::bind_descriptor_tables>(&OnBindTablesHud);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnBindRenderTargetsHud);
    reshade::register_event<reshade::addon_event::draw>(&OnDrawHud);
    reshade::register_event<reshade::addon_event::draw_indexed>(&OnDrawIndexedHud);
    reshade::register_event<reshade::addon_event::present>(&OnPresentHdr);
}

void UnregisterFrameGen() {
    reshade::unregister_event<reshade::addon_event::init_device>(&OnInitDevice);
    reshade::unregister_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
    reshade::unregister_event<reshade::addon_event::init_swapchain>(&OnInitSwapchain);
    reshade::unregister_event<reshade::addon_event::destroy_swapchain>(&OnDestroySwapchain);
    reshade::unregister_event<reshade::addon_event::execute_command_list>(&OnExecute);
    reshade::unregister_event<reshade::addon_event::reset_command_list>(&OnResetList);
    reshade::unregister_event<reshade::addon_event::init_pipeline>(&OnInitPipeline);
    reshade::unregister_event<reshade::addon_event::destroy_pipeline>(&OnDestroyPipelineFg);
    reshade::unregister_event<reshade::addon_event::bind_pipeline>(&OnBindPipelineCam);
    reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(&OnBindTablesCam);
    reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(&OnBindTablesHud);
    reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnBindRenderTargetsHud);
    reshade::unregister_event<reshade::addon_event::draw>(&OnDrawHud);
    reshade::unregister_event<reshade::addon_event::draw_indexed>(&OnDrawIndexedHud);
    reshade::unregister_event<reshade::addon_event::present>(&OnPresentHdr);
    Unpatch();
}

std::string FrameGenHeadline(bool* warn) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    *warn = false;
    if (VkProbeOn()) {  // the game on Vulkan: vkfg.cpp
        const std::string s = VkFgStatus();
        *warn = s.find("not running") != std::string::npos;
        return s;
    }
    if (!g_set.enabled) return g_set.mode != kOff ? ((*warn = true), "Frame generation: restart the game to start it") : "Frame generation off";
    if (!g_ready) return (*warn = true), "Frame generation not running: " + g_status;
    if (!g_upgraded) return (*warn = true), "Frame generation not running: the game's swapchain wasn't handed over";
    if (!g_fgOn) return "Frame generation paused (DLSS off, menu or loading)";
    char buf[96];
    snprintf(buf, sizeof(buf), "Frame generation %s: %u frames per rendered frame",
             g_appliedMode >= 0 && g_appliedMode < kModeCount ? kModeNames[g_appliedMode] : "on", g_state.numFramesActuallyPresented);
    return buf;
}

void DrawFrameGenSettings() {
    ImGui::SeparatorText("Frame generation");
    int mode = g_set.mode;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (ImGui::Combo("DLSS Frame Generation", &mode, kModeNames, kModeCount)) {
        g_set.mode = mode;
        reshade::set_config_value(nullptr, RD_PRODUCT, "FrameGenMode", g_set.mode);
        Log("settings: frame generation %s", kModeNames[mode]);
    }
    HelpMarker("NVIDIA's frame generation (RTX 40 and 50 series). 2x, 3x and 4x add 1, 2 or 3 generated frames per rendered "
               "frame (3x and 4x need an RTX 50); Dynamic picks the multiplier to reach the display's refresh rate.\n\nNeeds "
               "the game's DLSS on. Switching it on takes a game restart; the multipliers and Off switch right away.");
    int reflexMode = g_set.reflex;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (ImGui::Combo("NVIDIA Reflex", &reflexMode, kReflexNames, 2)) {
        g_set.reflex = reflexMode;
        reshade::set_config_value(nullptr, RD_PRODUCT, "ReflexMode", g_set.reflex);
        Log("settings: %s", kReflexNames[g_set.reflex]);
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (g_ready) ApplyReflex();
    }
    HelpMarker("Frame generation always runs NVIDIA Reflex to keep latency down. Boost also keeps the GPU clocks up when the "
               "CPU limits the frame rate: slightly lower latency there, at the cost of more power.");
    if (g_gameReflexOn)
        ImGui::TextColored(kWarn, "Set the game's NVIDIA Reflex to Off (Graphics settings): frame generation runs Reflex itself.");
    float sep = g_set.separation;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (ImGui::SliderFloat("Object separation", &sep, 1, 40, "%.0f")) g_set.separation = sep;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "ObjectSeparation", g_set.separation);
        Log("settings: object separation %.0f", g_set.separation);
    }
    HelpMarker("How far apart in depth two things must be for frame generation to move them separately (NVIDIA's default 40). "
               "Lower it if people moving in front of walls ghost.");
    if (ImGui::Checkbox("Steady HUD", &g_set.hudless)) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "HudlessFrames", g_set.hudless);
        Log("settings: steady HUD %s", g_set.hudless ? "on" : "off");
    }
    HelpMarker("Also gives frame generation each frame without the HUD, so the HUD, minimap and prompts don't smear or "
               "wobble in generated frames.");
}

void DrawFrameGenStatus() {
    if (VkProbeOn()) {
        ImGui::TextWrapped("%s", VkFgStatus().c_str());
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready) {
        ImGui::TextDisabled("Streamline: %s", g_status.c_str());
        return;
    }
    const unsigned st = static_cast<unsigned>(g_state.status);
    ImGui::TextDisabled("Streamline 2.14: %s; up to %u generated frames, Dynamic %s",
                        g_fgOn && g_appliedMode >= 0 ? kModeNames[g_appliedMode] : "paused", g_maxFrames,
                        g_dynamicSupported ? "supported" : "not supported");
    if (st)
        ImGui::TextColored(kWarn, "DLSS-G status 0x%x%s%s%s%s%s", st, (st & 1) ? " resolution too low" : "",
                           (st & 2) ? " Reflex not detected" : "", (st & 4) ? " HDR format not supported" : "",
                           (st & 8) ? " constants invalid" : "", (st & 16) ? " back buffer index not queried" : "");
    ImGui::TextDisabled("Game frames %llu, with inputs %llu; camera reads %llu", static_cast<unsigned long long>(g_presents.load()),
                        static_cast<unsigned long long>(g_tagged.load()), static_cast<unsigned long long>(g_cameraReads.load()));
    ImGui::TextDisabled("Steady HUD: %s, %llu HUD-less frames",
                        !g_set.hudless ? "off" : g_outKind == kOutOther ? "off: output format not supported" : g_hudStatus.c_str(),
                        static_cast<unsigned long long>(g_hudTagged.load()));
    for (const auto& [why, n] : g_tagWhy) ImGui::TextDisabled("  not tagged: %s (%u)", why.c_str(), n);
}

}  // namespace rd
