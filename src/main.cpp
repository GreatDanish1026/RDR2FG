// RDR2FG: a ReShade add-on for Red Dead Redemption 2 (RAGE, DirectX 12) that is to add DLSS frame
// generation on top of the game's own DLSS. Probe stage (0.0.x): nothing is changed in the game.
//
// ngx.cpp hooks the NGX calls the game makes for DLSS and logs their inputs (depth, motion vectors,
// jitter, sizes, flags). This file is the log, the overlay and the frame capture (F10): two frames
// of GPU work (pipelines by a stable id of their shaders, draws grouped by pixel shader, dispatches,
// render target binds, copies, barriers, root constant buffers, which queue each list ran on, and
// where the game's DLSS call sits), written to RDR2FG-frame-N.txt next to the game exe, for finding
// where the HUD is drawn (frame generation needs the frame without it) and which constant buffer
// holds the camera (its projection carries the DLSS jitter, which the capture searches for).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_6.h>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common.hpp"
#include "version.h"
#include "../third_party/reshade/utils/descriptor_tracking.hpp"

extern "C" __declspec(dllexport) const char* NAME = RD_PRODUCT;
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Frame generation for " RD_GAME " (in development: probe, changes nothing).";

namespace {

using namespace reshade::api;

constexpr int kCaptureHotkey = VK_F10;
constexpr int kCaptureFrames = 3;

// ---------------------------------------------------------------- logging

std::mutex g_logMutex;
FILE* g_log = nullptr;
ULONGLONG g_loadTick = 0;
std::wstring g_exeDir;

void VLog(const char* fmt, va_list ap) {
    char buf[4096];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02u:%02u:%02u.%03u [+%6.1f s] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            (GetTickCount64() - g_loadTick) / 1000.0, buf);
    fflush(g_log);
}

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VLog(fmt, ap);
    va_end(ap);
}

void OpenLog() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    g_exeDir.assign(path, n);
    g_exeDir.resize(g_exeDir.find_last_of(L"\\/") + 1);
    // ReShade loads add-ons again when the game recreates its device: the same process appends.
    wchar_t pid[32] = {}, mine[32] = {};
    swprintf(mine, 32, L"%lu", GetCurrentProcessId());
    const bool again = GetEnvironmentVariableW(L"RDR2FG_LOG_PID", pid, 32) && wcscmp(pid, mine) == 0;
    SetEnvironmentVariableW(L"RDR2FG_LOG_PID", mine);
    g_log = _wfopen((g_exeDir + L"RDR2FG.log").c_str(), again ? L"a" : L"w");
    Log(RD_PRODUCT " " RD_VERSION " loaded%s", again ? " again (same game session)" : "");
}

std::string Format(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

// ---------------------------------------------------------------- shader ids
//
// Pipeline handles change every run; a hash of the shader bytecode doesn't, so captures from
// different runs can be compared. Compute shaders, and pixel shaders of graphics pipelines (with
// the vertex shader's when there is no pixel shader).

uint32_t Fnv(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

struct PipeInfo {
    char kind = '?';  // 'c' compute, 'p' pixel shader, 'v' vertex shader only
    uint32_t id = 0;
};

std::mutex g_pipeMutex;
std::unordered_map<uint64_t, PipeInfo> g_pipes;

// Bytecode of the passes around the HUD, written once next to the exe for reading their maths:
// ps8405e2ef (HUD target -> PQ back buffer), ps1af8e6ca (scene -> HUD target), psa8b56269 (before it).
const uint32_t kDumpShaders[] = {0x8405e2ef, 0x1af8e6ca, 0xa8b56269};
std::unordered_set<uint32_t> g_dumpedShaders;

void DumpShader(const PipeInfo& info, const pipeline_subobject* subobjects, uint32_t count) {
    bool want = false;
    for (uint32_t id : kDumpShaders) want |= id == info.id;
    if (!want || info.kind != 'p') return;
    {
        std::lock_guard<std::mutex> lock(g_pipeMutex);
        if (!g_dumpedShaders.insert(info.id).second) return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const pipeline_subobject& so = subobjects[i];
        if (!so.data || !so.count) continue;
        const char* kind = so.type == pipeline_subobject_type::pixel_shader ? "ps" : so.type == pipeline_subobject_type::vertex_shader ? "vs" : nullptr;
        if (!kind) continue;
        const shader_desc& d = *static_cast<const shader_desc*>(so.data);
        if (!d.code || !d.code_size) continue;
        wchar_t name[64];
        swprintf(name, 64, L"RDR2FG-ps%08x-%hs.bin", info.id, kind);
        if (FILE* f = _wfopen((g_exeDir + name).c_str(), L"wb")) {
            fwrite(d.code, 1, d.code_size, f);
            fclose(f);
            Log("dumped %ls (%zu bytes)", name, d.code_size);
        }
    }
}
std::atomic<uint64_t> g_pipeCount{0};

void OnInitPipeline(device*, pipeline_layout, uint32_t count, const pipeline_subobject* subobjects, pipeline pipe) {
    PipeInfo info;
    for (uint32_t i = 0; i < count; ++i) {
        const pipeline_subobject& s = subobjects[i];
        if (!s.data || !s.count) continue;
        const shader_desc& d = *static_cast<const shader_desc*>(s.data);
        if (!d.code || !d.code_size) continue;
        if (s.type == pipeline_subobject_type::compute_shader) info = {'c', Fnv(d.code, d.code_size)};
        else if (s.type == pipeline_subobject_type::pixel_shader) info = {'p', Fnv(d.code, d.code_size)};
        else if (s.type == pipeline_subobject_type::vertex_shader && info.kind == '?') info = {'v', Fnv(d.code, d.code_size)};
    }
    if (info.kind == '?') return;
    ++g_pipeCount;
    DumpShader(info, subobjects, count);
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    g_pipes[pipe.handle] = info;
}

void OnDestroyPipeline(device*, pipeline pipe) {
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    g_pipes.erase(pipe.handle);
}

PipeInfo Pipe(pipeline pipe) {
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    auto it = g_pipes.find(pipe.handle);
    return it == g_pipes.end() ? PipeInfo{} : it->second;
}

std::string PipeName(const PipeInfo& p) {
    switch (p.kind) {
        case 'c': return Format("cs%08x", p.id);
        case 'p': return Format("ps%08x", p.id);
        case 'v': return Format("vs%08x", p.id);
        default: return "unknown";
    }
}

// ---------------------------------------------------------------- resource descriptions

const char* FormatName(format f) {
    switch (static_cast<uint32_t>(f)) {
        case 2: return "rgba32f";
        case 9: return "rgba16_typeless";
        case 10: return "rgba16f";
        case 11: return "rgba16unorm";
        case 16: return "rg32f";
        case 19: return "r32g8x24_typeless";
        case 20: return "d32s8";
        case 23: return "rgb10a2_typeless";
        case 24: return "rgb10a2unorm";
        case 26: return "r11g11b10f";
        case 27: return "rgba8_typeless";
        case 28: return "rgba8unorm";
        case 29: return "rgba8srgb";
        case 33: return "rg16_typeless";
        case 34: return "rg16f";
        case 35: return "rg16unorm";
        case 37: return "rg16snorm";
        case 39: return "r32_typeless";
        case 40: return "d32f";
        case 41: return "r32f";
        case 42: return "r32uint";
        case 44: return "r24g8_typeless";
        case 45: return "d24s8";
        case 49: return "rg8unorm";
        case 54: return "r16f";
        case 56: return "r16unorm";
        case 57: return "r16uint";
        case 61: return "r8unorm";
        case 62: return "r8uint";
        case 87: return "bgra8unorm";
        case 91: return "bgra8srgb";
        default: return nullptr;
    }
}

std::string Describe(device* dev, resource r) {
    if (!r.handle) return "null";
    resource_desc d = dev->get_resource_desc(r);
    std::string id = Format("#%05llx", (r.handle >> 4) & 0xfffff);  // short, enough to follow one resource
    if (d.type == resource_type::buffer) return id + Format(" buf %llu", d.buffer.size);
    const char* fn = FormatName(d.texture.format);
    std::string fmt = fn ? fn : Format("fmt%u", static_cast<uint32_t>(d.texture.format));
    std::string s = id + Format(" tex %ux%u %s", d.texture.width, d.texture.height, fmt.c_str());
    if (d.texture.depth_or_layers > 1) s += Format(" x%u", d.texture.depth_or_layers);
    if (d.texture.levels > 1) s += Format(" mips%u", d.texture.levels);
    return s;
}

const char* UsageName(resource_usage u) {
    switch (u) {
        case resource_usage::undefined: return "undef";
        case resource_usage::general: return "general";
        case resource_usage::depth_stencil: return "ds";
        case resource_usage::indirect_argument: return "indirect";
        case resource_usage::constant_buffer: return "cbv";
        case resource_usage::render_target: return "rt";
        case resource_usage::depth_stencil_write: return "dsv";
        case resource_usage::depth_stencil_read: return "dsv_ro";
        case resource_usage::unordered_access: return "uav";
        case resource_usage::shader_resource_pixel: return "srv_ps";
        case resource_usage::shader_resource_non_pixel: return "srv_cs";
        case resource_usage::shader_resource: return "srv";
        case resource_usage::copy_dest: return "copy_dst";
        case resource_usage::copy_source: return "copy_src";
        case resource_usage::present: return "present";
        default: return nullptr;
    }
}

std::string Usage(resource_usage u) {
    const char* n = UsageName(u);
    return n ? n : Format("0x%x", static_cast<uint32_t>(u));
}

// ---------------------------------------------------------------- capture

enum class Capture { Idle, Recording, Writing };
std::atomic<Capture> g_capture{Capture::Idle};
int g_framesLeft = 0;
int g_frameIndex = 0;  // within the capture
int g_captureCount = 0;
std::string g_status;

struct ListLog {
    std::vector<std::string> lines;
    bool partial = false;  // reset before the capture began: its first events are missing
    uint32_t draws = 0;    // consecutive draws not yet written
    std::string drawPipe;  // the pipeline those draws used
    std::string pipe;      // pipeline bound now
};

// Constant buffer contents read during the capture (upload heap, at bind time: the game wrote them
// before binding), searched at present for the frame's DLSS jitter.
struct CbCopy {
    int frame;
    uint64_t list;  // native command list
    std::string where;  // "#buffer +offset", stage, root param
    std::vector<float> data;
};

std::mutex g_capMutex;
std::unordered_map<uint64_t, ListLog> g_lists;  // command list -> events since its reset
std::vector<std::string> g_frame;                // executed lists in order, with frame boundaries
std::unordered_map<uint64_t, uint64_t> g_listIds;
uint64_t g_nextListId = 1;
std::unordered_set<std::string> g_cbSeen;  // buffer+offset read this frame
std::vector<CbCopy> g_cbs;
size_t g_cbBytes = 0;
constexpr size_t kCbBytesMax = 64u << 20;
constexpr uint64_t kCbReadMax = 4096;

bool Recording() { return g_capture.load(std::memory_order_relaxed) == Capture::Recording; }

// Upload-heap buffers alive now: descriptor tables keep descriptors of freed buffers, and reading
// a freed one would crash, so only these are read.
std::mutex g_liveMutex;
std::unordered_set<uint64_t> g_liveUpload;

void OnInitResource(device*, const resource_desc& d, const subresource_data*, resource_usage, resource r) {
    if (d.type != resource_type::buffer || d.heap != memory_heap::upload) return;
    std::lock_guard<std::mutex> lock(g_liveMutex);
    g_liveUpload.insert(r.handle);
}

void OnDestroyResource(device*, resource r) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    g_liveUpload.erase(r.handle);
}

bool LiveUpload(resource r) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    return g_liveUpload.count(r.handle) != 0;
}

ListLog& List(command_list* cl) {  // g_capMutex held
    auto it = g_lists.find(cl->get_native());
    if (it != g_lists.end()) return it->second;
    ListLog& l = g_lists[cl->get_native()];
    l.partial = true;
    return l;
}

void FlushDraws(ListLog& l) {
    if (!l.draws) return;
    l.lines.push_back(Format("  draw x%u (%s)", l.draws, l.drawPipe.c_str()));
    l.draws = 0;
}

void Add(command_list* cl, const std::string& line) {
    const bool ngx = rd::NgxEventOnThisThread(cl);
    std::lock_guard<std::mutex> lock(g_capMutex);
    ListLog& l = List(cl);
    FlushDraws(l);
    l.lines.push_back((ngx ? "  [ngx] " : "  ") + line);
}

// Every event: writes the DLSS marker into this list first when NGX is recording on this thread.
void Touch(command_list* cl) {
    if (Recording()) rd::NgxEventOnThisThread(cl);
}

void OnReset(command_list* cl) {
    if (!Recording()) return;
    std::lock_guard<std::mutex> lock(g_capMutex);
    g_lists[cl->get_native()] = {};
}

void OnExecute(command_queue* q, command_list* cl) {
    if (!Recording()) return;
    std::lock_guard<std::mutex> lock(g_capMutex);
    auto it = g_lists.find(cl->get_native());
    uint64_t& id = g_listIds[cl->get_native()];
    if (!id) id = g_nextListId++;
    const command_queue_type t = q->get_type();
    const char* qn = (t & command_queue_type::graphics) != 0  ? "graphics"
                     : (t & command_queue_type::compute) != 0 ? "compute"
                                                              : "copy";
    if (it == g_lists.end()) {
        g_frame.push_back(Format("EXECUTE list L%llu on %s queue %p (not recorded)", id, qn, q));
        return;
    }
    FlushDraws(it->second);
    g_frame.push_back(Format("EXECUTE list L%llu (%p) on %s queue %p, %zu events%s", id, reinterpret_cast<void*>(cl->get_native()),
                             qn, q, it->second.lines.size(), it->second.partial ? " (started before the capture: partial)" : ""));
    for (std::string& s : it->second.lines) g_frame.push_back(std::move(s));
    g_lists.erase(it);
}

void OnBarrier(command_list* cl, uint32_t count, const resource* res, const resource_usage* from, const resource_usage* to) {
    rd::NgxSeeList(cl);
    if (!Recording()) return;
    device* dev = cl->get_device();
    for (uint32_t i = 0; i < count; ++i)
        Add(cl, Format("barrier %s: %s -> %s", Describe(dev, res[i]).c_str(), Usage(from[i]).c_str(), Usage(to[i]).c_str()));
}

void OnBindPipeline(command_list* cl, pipeline_stage stages, pipeline pipe) {
    if (!Recording()) return;
    Touch(cl);
    const PipeInfo p = Pipe(pipe);
    const std::string name = PipeName(p);
    const bool compute = p.kind == 'c' || (p.kind == '?' && stages == pipeline_stage::compute_shader);
    std::lock_guard<std::mutex> lock(g_capMutex);
    ListLog& l = List(cl);
    if (compute) {
        FlushDraws(l);
        l.lines.push_back("  compute pipeline " + name);
    }
    l.pipe = name;  // graphics: written with the draws that use it
}

bool OnDispatch(command_list* cl, uint32_t x, uint32_t y, uint32_t z) {
    rd::NgxSeeList(cl);
    if (!Recording()) return false;
    std::string pipe;
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        pipe = List(cl).pipe;
    }
    Add(cl, Format("DISPATCH %u x %u x %u (%s)", x, y, z, pipe.c_str()));
    return false;
}

bool OnDraw(command_list* cl, uint32_t, uint32_t, uint32_t, uint32_t) {
    if (!Recording()) return false;
    const bool ngx = rd::NgxEventOnThisThread(cl);
    std::lock_guard<std::mutex> lock(g_capMutex);
    ListLog& l = List(cl);
    if (l.draws && l.drawPipe != l.pipe) FlushDraws(l);
    l.drawPipe = ngx ? "[ngx] " + l.pipe : l.pipe;
    ++l.draws;
    return false;
}

bool OnDrawIndexed(command_list* cl, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) { return OnDraw(cl, 0, 0, 0, 0); }

bool OnDispatchMesh(command_list* cl, uint32_t x, uint32_t y, uint32_t z) {
    if (Recording()) Add(cl, Format("dispatch_mesh %u x %u x %u", x, y, z));
    return false;
}

bool OnExecuteIndirect(command_list* cl, indirect_command type, resource, uint64_t, uint32_t count, uint32_t) {
    if (!Recording()) return false;
    std::string pipe;
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        pipe = List(cl).pipe;
    }
    Add(cl, Format("indirect type %u count %u (%s)", static_cast<uint32_t>(type), count, pipe.c_str()));
    return false;
}

// Reads a root constant buffer once per frame (by buffer and offset) for the jitter search.
void CopyConstants(command_list* cl, const char* stage, uint32_t param, const buffer_range& b) {
    device* dev = cl->get_device();
    if (!b.buffer.handle || !LiveUpload(b.buffer)) return;
    const resource_desc d = dev->get_resource_desc(b.buffer);
    if (d.type != resource_type::buffer || b.offset >= d.buffer.size || d.heap != memory_heap::upload) return;
    const std::string key = Format("%llx+%llu", b.buffer.handle, b.offset);
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        if (g_cbBytes > kCbBytesMax || !g_cbSeen.insert(key).second) return;
    }
    uint64_t size = d.buffer.size - b.offset;
    if (b.size != UINT64_MAX && b.size && b.size < size) size = b.size;
    if (size > kCbReadMax) size = kCbReadMax;
    void* data = nullptr;
    if (!dev->map_buffer_region(b.buffer, b.offset, size, map_access::read_only, &data) || !data) return;
    CbCopy c;
    c.data.resize(static_cast<size_t>(size / 4));
    memcpy(c.data.data(), data, c.data.size() * 4);
    dev->unmap_buffer_region(b.buffer);
    c.list = cl->get_native();
    std::lock_guard<std::mutex> lock(g_capMutex);
    c.where = Format("%s +%llu (%s param %u, %s)", Describe(dev, b.buffer).c_str(), b.offset, stage, param, List(cl).pipe.c_str());
    c.frame = g_frameIndex;
    g_cbBytes += c.data.size() * 4;
    g_cbs.push_back(std::move(c));
}

void OnPushDescriptors(command_list* cl, shader_stage stages, pipeline_layout, uint32_t param, const descriptor_table_update& u) {
    if (!Recording()) return;
    device* dev = cl->get_device();
    const char* st = (stages & shader_stage::compute) != 0 ? "cs" : "gfx";
    std::string s = Format("push %s param %u:", st, param);
    for (uint32_t i = 0; i < u.count && i < 8; ++i) {
        switch (u.type) {
            case descriptor_type::constant_buffer: {
                const buffer_range& b = static_cast<const buffer_range*>(u.descriptors)[i];
                s += Format(" cbv(%s +%llu)", Describe(dev, b.buffer).c_str(), b.offset);
                CopyConstants(cl, st, param, b);
                break;
            }
            case descriptor_type::shader_resource_view:
            case descriptor_type::unordered_access_view: {
                resource_view v = static_cast<const resource_view*>(u.descriptors)[i];
                s += Format(" %s(%s)", u.type == descriptor_type::unordered_access_view ? "uav" : "srv",
                            v.handle ? Describe(dev, dev->get_resource_from_view(v)).c_str() : "null");
                break;
            }
            case descriptor_type::buffer_shader_resource_view:
            case descriptor_type::buffer_unordered_access_view: {
                const buffer_range& b = static_cast<const buffer_range*>(u.descriptors)[i];
                s += Format(" %s(%s +%llu)", u.type == descriptor_type::buffer_unordered_access_view ? "buav" : "bsrv",
                            Describe(dev, b.buffer).c_str(), b.offset);
                break;
            }
            default:
                s += Format(" type%u", static_cast<uint32_t>(u.type));
                break;
        }
    }
    Add(cl, s);
}

// RAGE binds its constant buffers through descriptor tables: every CBV in the bound tables is read
// (once per frame per buffer and offset) for the jitter search.
void OnBindTables(command_list* cl, shader_stage stages, pipeline_layout layout, uint32_t first, uint32_t count,
                  const descriptor_table* tables, uint32_t, const uint32_t*) {
    if (!Recording()) return;
    Touch(cl);
    device* dev = cl->get_device();
    descriptor_tracking* dt = dev->get_private_data<descriptor_tracking>();
    if (!dt) return;
    const char* st = (stages & shader_stage::compute) != 0 ? "cs table" : "gfx table";
    for (uint32_t i = 0; i < count; ++i) {
        if (!tables[i].handle) continue;
        const pipeline_layout_param p = dt->get_pipeline_layout_param(layout, first + i);
        if (p.type != pipeline_layout_param_type::descriptor_table || !p.descriptor_table.ranges) continue;
        for (uint32_t r = 0; r < p.descriptor_table.count; ++r) {
            const descriptor_range& range = p.descriptor_table.ranges[r];
            if (range.type != descriptor_type::constant_buffer) continue;
            const uint32_t n = range.count > 16 ? 16 : range.count;
            for (uint32_t k = 0; k < n; ++k) {
                descriptor_heap heap = {0};
                uint32_t offset = 0;
                dev->get_descriptor_heap_offset(tables[i], range.binding + k, 0, &heap, &offset);
                const buffer_range b = dt->get_buffer_range(heap, offset);
                if (b.buffer.handle) CopyConstants(cl, st, (first + i) * 100 + range.dx_register_index + k, b);
            }
        }
    }
}

void OnPushConstants(command_list* cl, shader_stage stages, pipeline_layout, uint32_t param, uint32_t first, uint32_t count,
                     const void* values) {
    if (!Recording()) return;
    std::string s = Format("root constants %s param %u [%u..%u]:", (stages & shader_stage::compute) != 0 ? "cs" : "gfx", param,
                           first, first + count - 1);
    const uint32_t* v = static_cast<const uint32_t*>(values);
    for (uint32_t i = 0; i < count && i < 16; ++i) s += Format(" %08x", v[i]);
    Add(cl, s);
}

void OnBindRenderTargets(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    if (!Recording()) return;
    device* dev = cl->get_device();
    std::string s = "render targets:";
    for (uint32_t i = 0; i < count; ++i)
        s += " " + (rtvs[i].handle ? Describe(dev, dev->get_resource_from_view(rtvs[i])) : std::string("null"));
    if (dsv.handle) s += " depth " + Describe(dev, dev->get_resource_from_view(dsv));
    Add(cl, s);
}

void OnViewports(command_list* cl, uint32_t first, uint32_t count, const viewport* vp) {
    if (!Recording() || !count) return;
    Add(cl, Format("viewport %u: %.0f,%.0f %.0fx%.0f", first, vp[0].x, vp[0].y, vp[0].width, vp[0].height));
}

bool OnClearRtv(command_list* cl, resource_view rtv, const float c[4], uint32_t, const rect*) {
    if (!Recording()) return false;
    device* dev = cl->get_device();
    Add(cl, Format("clear %s to %g,%g,%g,%g", Describe(dev, dev->get_resource_from_view(rtv)).c_str(), c[0], c[1], c[2], c[3]));
    return false;
}

bool OnCopyResource(command_list* cl, resource src, resource dst) {
    if (Recording()) {
        device* dev = cl->get_device();
        Add(cl, Format("copy %s -> %s", Describe(dev, src).c_str(), Describe(dev, dst).c_str()));
    }
    return false;
}

bool OnCopyTexture(command_list* cl, resource src, uint32_t, const subresource_box*, resource dst, uint32_t, const subresource_box*,
                   filter_mode) {
    if (Recording()) {
        device* dev = cl->get_device();
        Add(cl, Format("copy region %s -> %s", Describe(dev, src).c_str(), Describe(dev, dst).c_str()));
    }
    return false;
}

bool OnResolve(command_list* cl, resource src, uint32_t, const subresource_box*, resource dst, uint32_t, uint32_t, uint32_t,
               uint32_t, format) {
    if (Recording()) {
        device* dev = cl->get_device();
        Add(cl, Format("resolve %s -> %s", Describe(dev, src).c_str(), Describe(dev, dst).c_str()));
    }
    return false;
}

// The DLSS jitter in the constant buffers read during the capture: the camera's projection matrix
// (or a jitter vector next to it) carries it, in pixels or in clip space. The game records a frame
// while the one before is still being drawn, so every jitter of the last few DLSS calls is tried.
void SearchJitter() {  // g_capMutex held
    std::vector<rd::Jitter> js = rd::NgxRecentJitters();
    if (js.empty()) {
        g_frame.push_back("---- jitter search: no DLSS call seen");
        return;
    }
    struct Cand {
        float v;
        std::string what;
    };
    std::vector<Cand> cands;
    for (size_t j = 0; j < js.size(); ++j) {
        const rd::Jitter& J = js[j];
        if (!J.w || !J.h) continue;
        g_frame.push_back(Format("---- jitter J%zu (DLSS call %llu): %.6f,%.6f px at %ux%u, clip %.8f,%.8f", j,
                                 static_cast<unsigned long long>(J.call), J.x, J.y, J.w, J.h, 2 * J.x / J.w, 2 * J.y / J.h));
        const float vals[] = {J.x, J.y, 2 * J.x / J.w, 2 * J.y / J.h, J.x / J.w, J.y / J.h};
        const char* names[] = {"x px", "y px", "x clip", "y clip", "x uv", "y uv"};
        for (int k = 0; k < 6; ++k) {
            cands.push_back({vals[k], Format("J%zu %s", j, names[k])});
            cands.push_back({-vals[k], Format("J%zu -%s", j, names[k])});
        }
    }
    size_t hits = 0;
    for (const CbCopy& c : g_cbs) {
        std::string found;
        size_t firstHit = SIZE_MAX;
        for (size_t i = 0; i < c.data.size(); ++i) {
            const float v = c.data[i];
            if (!std::isfinite(v) || v == 0) continue;
            for (const Cand& k : cands) {
                if (std::fabs(k.v) < 1e-6f) continue;
                if (std::fabs(v - k.v) <= std::fabs(k.v) * 1e-3f) {
                    found += Format(" [%zu bytes: %s]", i * 4, k.what.c_str());
                    if (firstHit == SIZE_MAX) firstHit = i;
                }
            }
        }
        if (found.empty()) continue;
        ++hits;
        uint64_t lid = 0;
        auto it = g_listIds.find(c.list);
        if (it != g_listIds.end()) lid = it->second;
        g_frame.push_back(Format("  frame %d %s, list L%llu, %zu bytes:%s", c.frame, c.where.c_str(), lid, c.data.size() * 4, found.c_str()));
        // The 64-byte block holding the first hit and the one before (a 4x4 matrix), as floats.
        const size_t start = firstHit >= 16 ? (firstHit / 16) * 16 - 16 : 0;
        for (size_t r = start; r < start + 32 && r < c.data.size(); r += 4) {
            std::string line = Format("    %5zu:", r * 4);
            for (size_t k = r; k < r + 4 && k < c.data.size(); ++k) line += Format(" %14.7g", c.data[k]);
            g_frame.push_back(line);
        }
        if (hits >= 300) {
            g_frame.push_back("  (stopped at 300 buffers)");
            break;
        }
    }
    g_frame.push_back(Format("---- %zu of %zu constant buffers read hold a jitter", hits, g_cbs.size()));
}

// The camera buffer found by 0.0.2's jitter search: 512 bytes in table param 28/29, a reverse-Z
// projection at byte 128 (x scale, y scale, then jitter at 160/164 and -1 at 172). Every distinct
// content is written whole (up to 12), in the order read, for mapping the rest of it.
void DumpCameraBuffers() {  // g_capMutex held
    std::unordered_set<uint32_t> seen;
    int dumped = 0;
    g_frame.push_back("---- camera buffers (byte 128 > 0, 148 > 0, 172 == -1), distinct contents in order:");
    for (const CbCopy& c : g_cbs) {
        if (c.data.size() < 64) continue;
        const float* d = c.data.data();
        if (!(d[32] > 0 && d[37] > 0 && d[43] == -1.0f && d[33] == 0 && d[34] == 0 && d[36] == 0)) continue;
        if (!seen.insert(Fnv(d, c.data.size() * 4)).second) continue;
        uint64_t lid = 0;
        auto it = g_listIds.find(c.list);
        if (it != g_listIds.end()) lid = it->second;
        g_frame.push_back(Format("  CAMERA frame %d %s, list L%llu, %zu bytes:", c.frame, c.where.c_str(), lid, c.data.size() * 4));
        for (size_t r = 0; r < c.data.size(); r += 4) {
            std::string line = Format("    %5zu:", r * 4);
            for (size_t k = r; k < r + 4 && k < c.data.size(); ++k) {
                uint32_t u;
                memcpy(&u, &d[k], 4);
                const uint32_t e = (u >> 23) & 0xff;
                if (u == 0) line += "              0";
                else if (e > 60 && e < 200) line += Format(" %14.7g", d[k]);
                else line += Format("     0x%08x", u);
            }
            g_frame.push_back(line);
        }
        if (++dumped >= 12) break;
    }
    g_frame.push_back(Format("---- %d camera buffers written", dumped));
}

void WriteCapture() {
    std::vector<std::string> frame;
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        DumpCameraBuffers();
        SearchJitter();
        frame.swap(g_frame);
        g_lists.clear();
        g_cbs.clear();
        g_cbSeen.clear();
        g_cbBytes = 0;
    }
    ++g_captureCount;
    std::wstring name = g_exeDir + L"RDR2FG-frame-" + std::to_wstring(g_captureCount) + L".txt";
    FILE* f = _wfopen(name.c_str(), L"w");
    if (!f) {
        g_status = "couldn't write the capture file";
        return;
    }
    size_t draws = 0, dlss = 0;
    for (const std::string& s : frame) {
        fputs(s.c_str(), f);
        fputc('\n', f);
        if (s.find("draw x") != std::string::npos) ++draws;
        if (s.find("DLSS EVALUATE") != std::string::npos) ++dlss;
    }
    fclose(f);
    g_status = Format("Capture %d: %zu lines, %zu draw groups, %zu DLSS calls -> RDR2FG-frame-%d.txt", g_captureCount, frame.size(),
                      draws, dlss, g_captureCount);
    Log("%s", g_status.c_str());
}

void StartCapture() {
    if (g_capture.load() != Capture::Idle) return;
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        g_lists.clear();
        g_frame.clear();
        g_cbs.clear();
        g_cbSeen.clear();
        g_cbBytes = 0;
        g_frameIndex = 0;
        g_frame.push_back("==== capture start (lists reset before this point are marked partial)");
    }
    g_framesLeft = kCaptureFrames;
    g_capture = Capture::Recording;
    Log("capture started");
}

// ---------------------------------------------------------------- swapchain and present

std::mutex g_scMutex;
std::string g_swapInfo = "no swapchain yet";
std::atomic<uint64_t> g_presents{0};

const char* ColorSpaceName(color_space c) {
    switch (c) {
        case color_space::srgb_nonlinear: return "sRGB";
        case color_space::extended_srgb_linear: return "scRGB (linear, HDR)";
        case color_space::hdr10_st2084: return "HDR10 ST.2084 (PQ)";
        case color_space::hdr10_hlg: return "HDR10 HLG";
        default: return "unknown";
    }
}

void DescribeSwapchain(swapchain* sc, const char* why) {
    device* dev = sc->get_device();
    std::string s = Format("%s: back buffer %s, %u buffers, colour space %s", why,
                           Describe(dev, sc->get_current_back_buffer()).c_str(), sc->get_back_buffer_count(),
                           ColorSpaceName(sc->get_color_space()));
    if (dev->get_api() == device_api::d3d12) {
        IDXGISwapChain1* native = reinterpret_cast<IDXGISwapChain1*>(sc->get_native());
        DXGI_SWAP_CHAIN_DESC1 d = {};
        BOOL fullscreen = FALSE;
        if (native && SUCCEEDED(native->GetDesc1(&d))) {
            native->GetFullscreenState(&fullscreen, nullptr);
            s += Format(", DXGI %ux%u fmt %u, swap effect %u, flags 0x%x, %s", d.Width, d.Height, static_cast<unsigned>(d.Format),
                        static_cast<unsigned>(d.SwapEffect), d.Flags, fullscreen ? "exclusive fullscreen" : "windowed/borderless");
        }
    }
    Log("swapchain %s", s.c_str());
    std::lock_guard<std::mutex> lock(g_scMutex);
    g_swapInfo = s;
}

void OnInitSwapchain(swapchain* sc, bool resize) { DescribeSwapchain(sc, resize ? "resized" : "created"); }

void OnInitDevice(device* dev) {
    Log("device created: api %u", static_cast<unsigned>(dev->get_api()));
    if (dev->get_api() == device_api::d3d12) rd::OnDeviceForNgx(dev);
}

bool g_keyWasDown = false;
color_space g_lastCs = color_space::unknown;

void OnPresent(command_queue*, swapchain* sc, const rect*, const rect*, uint32_t, const rect*) {
    ++g_presents;
    const color_space cs = sc->get_color_space();
    if (cs != g_lastCs) {
        g_lastCs = cs;
        DescribeSwapchain(sc, "colour space now");
    }
    if (g_capture.load() == Capture::Recording) {
        resource back = sc->get_current_back_buffer();
        {
            std::lock_guard<std::mutex> lock(g_capMutex);
            g_frame.push_back(Format("==== PRESENT (back buffer %s, %s), %d more", Describe(sc->get_device(), back).c_str(),
                                     ColorSpaceName(cs), g_framesLeft - 1));
            ++g_frameIndex;
        }
        if (--g_framesLeft <= 0) {
            g_capture = Capture::Writing;
            WriteCapture();
            g_capture = Capture::Idle;
        }
    }
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    bool down = pid == GetCurrentProcessId() && (GetAsyncKeyState(kCaptureHotkey) & 0x8000);
    if (down && !g_keyWasDown) StartCapture();
    g_keyWasDown = down;
}

// ---------------------------------------------------------------- overlay

void DrawOverlay(effect_runtime*) {
    ImGui::TextDisabled(RD_PRODUCT " " RD_VERSION);
    bool warn = false;
    const std::string fg = rd::FrameGenHeadline(&warn);
    if (warn) ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "%s", fg.c_str());
    else ImGui::TextUnformatted(fg.c_str());
    ImGui::TextUnformatted(rd::NgxHeadline().c_str());
    ImGui::Spacing();
    rd::DrawFrameGenSettings();
    ImGui::Spacing();
    if (ImGui::CollapsingHeader("Frame generation status", ImGuiTreeNodeFlags_DefaultOpen)) rd::DrawFrameGenStatus();
    if (ImGui::CollapsingHeader("Game DLSS")) rd::DrawNgxStatus();
    if (ImGui::CollapsingHeader("Swapchain")) {
        std::lock_guard<std::mutex> lock(g_scMutex);
        ImGui::TextWrapped("%s", g_swapInfo.c_str());
    }
    ImGui::SeparatorText("Frame capture");
    ImGui::BeginDisabled(g_capture.load() != Capture::Idle);
    if (ImGui::Button("Capture frame (F10)")) StartCapture();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", g_capture.load() == Capture::Recording ? "recording..." : g_status.c_str());
    ImGui::TextDisabled("Writes two frames of GPU commands to RDR2FG-frame-N.txt; log: RDR2FG.log (both next to RDR2.exe)");
}

}  // namespace

namespace rd {

bool IsLiveUpload(uint64_t buffer) { return LiveUpload(resource{buffer}); }

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VLog(fmt, ap);
    va_end(ap);
}

std::string Format(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

const std::wstring& ExeDir() { return g_exeDir; }

std::string Describe(device* dev, uint64_t r) { return ::Describe(dev, resource{r}); }

bool CaptureRecording() { return Recording(); }

void CaptureNote(command_list* cl, const std::string& line) {
    if (!Recording()) return;
    std::lock_guard<std::mutex> lock(g_capMutex);
    ListLog& l = List(cl);
    FlushDraws(l);
    l.lines.push_back(">>>> " + line);
}

void CaptureFrameNote(const std::string& line) {
    if (!Recording()) return;
    std::lock_guard<std::mutex> lock(g_capMutex);
    g_frame.push_back(">>>> " + line);
}

}  // namespace rd

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            if (!reshade::register_addon(module)) return FALSE;
            g_loadTick = GetTickCount64();
            OpenLog();
            rd::InstallNgxHooks();
            descriptor_tracking::register_events();
            reshade::register_event<reshade::addon_event::init_resource>(&OnInitResource);
            reshade::register_event<reshade::addon_event::destroy_resource>(&OnDestroyResource);
            reshade::register_event<reshade::addon_event::bind_descriptor_tables>(&OnBindTables);
            rd::RegisterFrameGen();
            reshade::register_event<reshade::addon_event::init_device>(&OnInitDevice);
            reshade::register_event<reshade::addon_event::init_swapchain>(&OnInitSwapchain);
            reshade::register_event<reshade::addon_event::init_pipeline>(&OnInitPipeline);
            reshade::register_event<reshade::addon_event::destroy_pipeline>(&OnDestroyPipeline);
            reshade::register_event<reshade::addon_event::reset_command_list>(&OnReset);
            reshade::register_event<reshade::addon_event::execute_command_list>(&OnExecute);
            reshade::register_event<reshade::addon_event::barrier>(&OnBarrier);
            reshade::register_event<reshade::addon_event::bind_pipeline>(&OnBindPipeline);
            reshade::register_event<reshade::addon_event::dispatch>(&OnDispatch);
            reshade::register_event<reshade::addon_event::draw>(&OnDraw);
            reshade::register_event<reshade::addon_event::draw_indexed>(&OnDrawIndexed);
            reshade::register_event<reshade::addon_event::dispatch_mesh>(&OnDispatchMesh);
            reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(&OnExecuteIndirect);
            reshade::register_event<reshade::addon_event::push_descriptors>(&OnPushDescriptors);
            reshade::register_event<reshade::addon_event::push_constants>(&OnPushConstants);
            reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnBindRenderTargets);
            reshade::register_event<reshade::addon_event::bind_viewports>(&OnViewports);
            reshade::register_event<reshade::addon_event::clear_render_target_view>(&OnClearRtv);
            reshade::register_event<reshade::addon_event::copy_resource>(&OnCopyResource);
            reshade::register_event<reshade::addon_event::copy_texture_region>(&OnCopyTexture);
            reshade::register_event<reshade::addon_event::resolve_texture_region>(&OnResolve);
            reshade::register_event<reshade::addon_event::present>(&OnPresent);
            reshade::register_overlay(RD_PRODUCT, &DrawOverlay);
            break;
        case DLL_PROCESS_DETACH:
            rd::UnregisterFrameGen();
            rd::RemoveNgxHooks();
            descriptor_tracking::unregister_events();
            reshade::unregister_addon(module);
            if (g_log) fclose(g_log);
            break;
    }
    return TRUE;
}
