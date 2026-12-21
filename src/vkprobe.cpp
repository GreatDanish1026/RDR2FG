// Vulkan probe (vulkan branch, not in releases yet): records what the game does on Vulkan, so frame
// generation can be ported there. Active only when the game's settings say Vulkan.
//
// - RDR2FG.log: the game's Vulkan instance and device (extensions, queues), and (ngx.cpp) its DLSS calls.
// - F10 in game: one frame, Present to Present, into RDR2FG-vk-frame.txt: pipelines bound (shader
//   hashes), render passes and their targets, draws, dispatches, barriers, copies, descriptor sets with
//   their uniform buffers, submits, the DLSS call, and where the camera block is in the game's mapped
//   memory. The shaders of the pipelines bound go to RDR2FG-vk\ as .spv.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <shlobj.h>

#include <MinHook.h>
#include <reshade.hpp>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common.hpp"
#include "version.h"
#include "../third_party/reshade/utils/descriptor_tracking.hpp"

namespace {

using namespace reshade::api;

// ---------------------------------------------------------------- minimal Vulkan types (ABI)

using VkResult = int32_t;
struct VkAppInfo {
    uint32_t sType;
    const void* pNext;
    const char* appName;
    uint32_t appVersion;
    const char* engineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};
struct VkInstInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    const VkAppInfo* app;
    uint32_t layerCount;
    const char* const* layers;
    uint32_t extCount;
    const char* const* exts;
};
struct VkQueueInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t family;
    uint32_t count;
    const float* prio;
};
struct VkDevInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t queueInfoCount;
    const VkQueueInfo* queues;
    uint32_t layerCount;
    const char* const* layers;
    uint32_t extCount;
    const char* const* exts;
    const void* features;
};
struct VkBaseIn {
    uint32_t sType;
    const VkBaseIn* pNext;
};
struct VkQFamily {
    uint32_t flags, count, tsBits, gw, gh, gd;
};
struct VkAllocInfo {
    uint32_t sType;
    const void* pNext;
    uint64_t size;
    uint32_t typeIndex;
};
struct VkBindBufInfo {
    uint32_t sType;
    const void* pNext;
    uint64_t buffer;
    uint64_t memory;
    uint64_t offset;
};

using CreateInstanceFn = VkResult(__stdcall*)(const VkInstInfo*, const void*, void**);
using CreateDeviceFn = VkResult(__stdcall*)(void*, const VkDevInfo*, const void*, void**);
using GetQFamiliesFn = void(__stdcall*)(void*, uint32_t*, VkQFamily*);
using GetDeviceProcFn = void*(__stdcall*)(void*, const char*);
using AllocateMemoryFn = VkResult(__stdcall*)(void*, const VkAllocInfo*, const void*, uint64_t*);
using FreeMemoryFn = void(__stdcall*)(void*, uint64_t, const void*);
using MapMemoryFn = VkResult(__stdcall*)(void*, uint64_t, uint64_t, uint64_t, uint32_t, void**);
using UnmapMemoryFn = void(__stdcall*)(void*, uint64_t);
using BindBufferMemoryFn = VkResult(__stdcall*)(void*, uint64_t, uint64_t, uint64_t);
using BindBufferMemory2Fn = VkResult(__stdcall*)(void*, uint32_t, const VkBindBufInfo*);
using CmdBindSetsFn = void(__stdcall*)(void*, uint32_t, uint64_t, uint32_t, uint32_t, const uint64_t*, uint32_t, const uint32_t*);

// ---------------------------------------------------------------- state

bool g_vkGame = false;  // the game's settings say Vulkan
void* g_dllCookie = nullptr;
std::atomic<bool> g_loaderHooked{false}, g_deviceHooked{false};
device* g_dev = nullptr;

// Hooks may chain (a vulkan-1.dll export calling the hooked driver function): only the outer call counts.
thread_local int t_depth = 0;
struct Outer {
    bool first;
    Outer() : first(t_depth++ == 0) {}
    ~Outer() { --t_depth; }
};

CreateInstanceFn o_CreateInstance = nullptr;
CreateDeviceFn o_CreateDevice = nullptr;
struct DeviceHooks {
    AllocateMemoryFn alloc = nullptr;
    FreeMemoryFn free = nullptr;
    MapMemoryFn map = nullptr;
    UnmapMemoryFn unmap = nullptr;
    BindBufferMemoryFn bind = nullptr;
    BindBufferMemory2Fn bind2 = nullptr;
    CmdBindSetsFn sets = nullptr;
};
DeviceHooks o_dev[2];  // [0] the driver's (from vkGetDeviceProcAddr), [1] vulkan-1.dll's exports

// The game's device memory: size, and where it's mapped (vkMapMemory).
struct Mem {
    uint64_t size = 0;
    uint8_t* mapped = nullptr;
    uint64_t mapOffset = 0, mapSize = 0;
};
std::mutex g_memMutex;
std::unordered_map<uint64_t, Mem> g_mems;
std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> g_buffers;  // buffer -> memory, offset

// Shaders by pipeline, and their SPIR-V (kept for dumping, up to 256 MB).
std::mutex g_pipeMutex;

// Steady HUD (frame generation): vs1892a7f5 ps6d475d0b draws the finished scene into the back buffer,
// then the HUD goes on top in a later render pass (docs/FINDINGS.md section 13). The back buffer is
// handed over (copied by Streamline) when the next render pass on that command buffer begins.
constexpr uint32_t kScenePs = 0x6d475d0b;
std::unordered_set<uint64_t> g_scenePipes;  // g_pipeMutex
thread_local uint64_t t_sceneCmd = 0;        // command buffer with the scene pipeline bound
thread_local uint64_t t_rtCmd = 0, t_rtView = 0;  // the render pass begun last on this thread, its first target
std::mutex g_hudMutex;
std::unordered_map<uint64_t, uint64_t> g_hudPending;  // command buffer -> back buffer view drawn by ps6d475d0b
std::atomic<int> g_hudPendingCount{0};
std::unordered_map<uint64_t, std::string> g_pipeNames;
std::unordered_map<uint64_t, std::vector<uint32_t>> g_pipeHashes;
std::unordered_map<uint32_t, std::pair<char, std::vector<uint8_t>>> g_spirv;
size_t g_spirvBytes = 0;

// Capture: 0 idle, 1 armed (starts at the next Present), 2 capturing.
std::atomic<int> g_capture{0};
std::mutex g_capMutex;
FILE* g_cap = nullptr;
uint64_t g_capLines = 0;
std::set<uint32_t> g_capShaders;
bool g_keyDown = false;
std::string g_probeStatus = "Vulkan probe: waiting for the game's Vulkan device";
bool g_captureOn = false;  // ReShade.ini [RDR2FG] VulkanCapture=1: the frame capture (F10) for development

uint32_t Fnv(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

void Cap(const char* fmt, ...) {
    if (g_capture.load(std::memory_order_relaxed) != 2) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(g_capMutex);
    if (!g_cap || g_capLines >= 400000) return;
    ++g_capLines;
    fprintf(g_cap, "%5lu %s\n", GetCurrentThreadId() % 100000, buf);
}

std::string List(uint32_t n, const char* const* names) {
    std::string s;
    for (uint32_t i = 0; i < n; ++i) s += std::string(i ? ", " : "") + (names[i] ? names[i] : "?");
    return s.empty() ? "none" : s;
}

std::string Chain(const void* p) {
    std::string s;
    for (const VkBaseIn* b = static_cast<const VkBaseIn*>(p); b && s.size() < 600; b = b->pNext) s += rd::Format(" %u", b->sType);
    return s.empty() ? " none" : s;
}

// ---------------------------------------------------------------- instance and device creation

VkResult __stdcall D_CreateInstance(const VkInstInfo* ci, const void* alloc, void** out) {
    Outer o;
    if (o.first && ci) {
        rd::Log("vk: vkCreateInstance: api %u.%u.%u, app \"%s\" engine \"%s\"; layers: %s; extensions: %s; pNext:%s",
                ci->app ? (ci->app->apiVersion >> 22) & 0x7f : 0, ci->app ? (ci->app->apiVersion >> 12) & 0x3ff : 0,
                ci->app ? ci->app->apiVersion & 0xfff : 0, ci->app && ci->app->appName ? ci->app->appName : "",
                ci->app && ci->app->engineName ? ci->app->engineName : "", List(ci->layerCount, ci->layers).c_str(),
                List(ci->extCount, ci->exts).c_str(), Chain(ci->pNext).c_str());
    }
    void* ret = _ReturnAddress();
    const VkResult r = o_CreateInstance(ci, alloc, out);
    if (o.first && r == 0 && out) rd::VkFgOnCreateInstance(*out, ret);
    if (o.first) rd::Log("vk: vkCreateInstance -> %d, instance %p", r, out ? *out : nullptr);
    return r;
}

VkResult __stdcall D_CreateDevice(void* phys, const VkDevInfo* ci, const void* alloc, void** out) {
    Outer o;
    if (o.first && ci) {
        std::string q;
        for (uint32_t i = 0; i < ci->queueInfoCount; ++i)
            q += rd::Format(" [family %u x%u flags 0x%x prio %.2f]", ci->queues[i].family, ci->queues[i].count, ci->queues[i].flags,
                            ci->queues[i].prio && ci->queues[i].count ? ci->queues[i].prio[0] : -1.0f);
        rd::Log("vk: vkCreateDevice on %p: queues%s; extensions: %s; features %s; pNext:%s", phys, q.c_str(),
                List(ci->extCount, ci->exts).c_str(), ci->features ? "given" : "none", Chain(ci->pNext).c_str());
        if (auto get = reinterpret_cast<GetQFamiliesFn>(GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"),
                                                                        "vkGetPhysicalDeviceQueueFamilyProperties"))) {
            uint32_t n = 0;
            get(phys, &n, nullptr);
            std::vector<VkQFamily> f(n);
            if (n) get(phys, &n, f.data());
            std::string s;
            for (uint32_t i = 0; i < n; ++i) s += rd::Format(" [%u: flags 0x%x x%u]", i, f[i].flags, f[i].count);
            rd::Log("vk: queue families:%s", s.c_str());
        }
    }
    const VkDevInfo* use = o.first ? static_cast<const VkDevInfo*>(rd::VkFgBeforeCreateDevice(phys, ci)) : ci;
    VkResult r = o_CreateDevice(phys, use, alloc, out);
    if (use != ci && r != 0) {
        rd::Log("vk: vkCreateDevice with Streamline's additions -> %d; trying again without them", r);
        rd::VkFgAfterCreateDevice(nullptr, r);
        r = o_CreateDevice(phys, ci, alloc, out);
    } else if (use != ci) {
        rd::VkFgAfterCreateDevice(out ? *out : nullptr, r);
    }
    if (o.first) rd::Log("vk: vkCreateDevice -> %d, device %p", r, out ? *out : nullptr);
    return r;
}

void HookProcAddr(HMODULE vk);

void HookLoader(HMODULE vk) {
    if (g_loaderHooked.exchange(true)) return;
    void* ci = reinterpret_cast<void*>(GetProcAddress(vk, "vkCreateInstance"));
    void* cd = reinterpret_cast<void*>(GetProcAddress(vk, "vkCreateDevice"));
    int ok = 0;
    if (ci && MH_CreateHook(ci, reinterpret_cast<void*>(&D_CreateInstance), reinterpret_cast<void**>(&o_CreateInstance)) == MH_OK &&
        MH_EnableHook(ci) == MH_OK)
        ++ok;
    if (cd && MH_CreateHook(cd, reinterpret_cast<void*>(&D_CreateDevice), reinterpret_cast<void**>(&o_CreateDevice)) == MH_OK &&
        MH_EnableHook(cd) == MH_OK)
        ++ok;
    rd::Log("vk: hooked %d of 2 vulkan-1.dll creation functions", ok);
    HookProcAddr(vk);
}

// ---------------------------------------------------------------- memory and descriptor sets

template <int K>
VkResult __stdcall D_Allocate(void* dev, const VkAllocInfo* ai, const void* alloc, uint64_t* mem) {
    Outer o;
    const VkResult r = o_dev[K].alloc(dev, ai, alloc, mem);
    if (o.first && r == 0 && ai && mem) {
        std::lock_guard<std::mutex> lock(g_memMutex);
        g_mems[*mem].size = ai->size;
    }
    return r;
}

template <int K>
void __stdcall D_Free(void* dev, uint64_t mem, const void* alloc) {
    Outer o;
    if (o.first) {
        std::lock_guard<std::mutex> lock(g_memMutex);
        g_mems.erase(mem);
    }
    o_dev[K].free(dev, mem, alloc);
}

template <int K>
VkResult __stdcall D_Map(void* dev, uint64_t mem, uint64_t offset, uint64_t size, uint32_t flags, void** data) {
    Outer o;
    const VkResult r = o_dev[K].map(dev, mem, offset, size, flags, data);
    if (o.first && r == 0 && data && *data) {
        std::lock_guard<std::mutex> lock(g_memMutex);
        Mem& m = g_mems[mem];
        m.mapped = static_cast<uint8_t*>(*data), m.mapOffset = offset;
        m.mapSize = size == ~0ull ? (m.size > offset ? m.size - offset : 0) : size;
    }
    return r;
}

template <int K>
void __stdcall D_Unmap(void* dev, uint64_t mem) {
    Outer o;
    if (o.first) {
        std::lock_guard<std::mutex> lock(g_memMutex);
        auto it = g_mems.find(mem);
        if (it != g_mems.end()) it->second.mapped = nullptr, it->second.mapSize = 0;
    }
    o_dev[K].unmap(dev, mem);
}

template <int K>
VkResult __stdcall D_Bind(void* dev, uint64_t buffer, uint64_t mem, uint64_t offset) {
    Outer o;
    if (o.first) {
        std::lock_guard<std::mutex> lock(g_memMutex);
        g_buffers[buffer] = {mem, offset};
    }
    return o_dev[K].bind(dev, buffer, mem, offset);
}

template <int K>
VkResult __stdcall D_Bind2(void* dev, uint32_t n, const VkBindBufInfo* infos) {
    Outer o;
    if (o.first && infos) {
        std::lock_guard<std::mutex> lock(g_memMutex);
        for (uint32_t i = 0; i < n; ++i) g_buffers[infos[i].buffer] = {infos[i].memory, infos[i].offset};
    }
    return o_dev[K].bind2(dev, n, infos);
}

// Where a buffer's bytes are in the game's mapped memory (null if not mapped).
const uint8_t* Mapped(uint64_t buffer, uint64_t offset, uint64_t size) {
    std::lock_guard<std::mutex> lock(g_memMutex);
    auto b = g_buffers.find(buffer);
    if (b == g_buffers.end()) return nullptr;
    auto m = g_mems.find(b->second.first);
    if (m == g_mems.end() || !m->second.mapped) return nullptr;
    const uint64_t at = b->second.second + offset;
    if (at < m->second.mapOffset || at + size > m->second.mapOffset + m->second.mapSize) return nullptr;
    return m->second.mapped + (at - m->second.mapOffset);
}

template <int K>
void __stdcall D_BindSets(void* cmd, uint32_t point, uint64_t layout, uint32_t first, uint32_t count, const uint64_t* sets,
                          uint32_t dynCount, const uint32_t* dyn) {
    Outer o;
    // Frame generation: the game's camera block, bound in compute passes before its DLSS call
    // (docs/FINDINGS.md section 13), read from its mapped uniform ring.
    if (o.first && point == 1 && sets && g_dev && rd::VkFgWantsCamera()) {
        if (descriptor_tracking* dt = g_dev->get_private_data<descriptor_tracking>()) {
            thread_local uint64_t lastBuffer = 0, lastOffset = ~0ull;
            for (uint32_t s = 0; s < count; ++s) {
                descriptor_heap heap = {0};
                uint32_t off = 0;
                g_dev->get_descriptor_heap_offset(descriptor_table{sets[s]}, 0, 0, &heap, &off);
                if (!heap.handle) continue;
                const buffer_range r = dt->get_buffer_range(heap, off);
                if (!r.buffer.handle || r.size < 272 || r.size > 4096) continue;
                if (r.buffer.handle == lastBuffer && r.offset == lastOffset) continue;
                lastBuffer = r.buffer.handle, lastOffset = r.offset;
                const uint8_t* m = Mapped(r.buffer.handle, r.offset, 512);
                if (m && rd::IsCameraBlock(reinterpret_cast<const float*>(m))) rd::CameraSeen(reinterpret_cast<const float*>(m));
            }
        }
    }
    if (o.first && g_capture.load(std::memory_order_relaxed) == 2 && g_dev && sets) {
        std::string dyns;
        for (uint32_t i = 0; i < dynCount && dyn; ++i) dyns += rd::Format(" %u", dyn[i]);
        Cap("cmd %p sets %s layout %llx first %u count %u dynamic offsets:%s", cmd, point == 1 ? "compute" : "graphics",
            static_cast<unsigned long long>(layout), first, count, dyns.empty() ? " none" : dyns.c_str());
        descriptor_tracking* dt = g_dev->get_private_data<descriptor_tracking>();
        uint32_t dynIndex = 0;
        for (uint32_t s = 0; s < count && dt; ++s) {
            for (uint32_t b = 0; b < 16; ++b) {
                descriptor_heap heap = {0};
                uint32_t off = 0;
                g_dev->get_descriptor_heap_offset(descriptor_table{sets[s]}, b, 0, &heap, &off);
                if (!heap.handle) continue;
                const buffer_range r = dt->get_buffer_range(heap, off);
                if (!r.buffer.handle) continue;
                // Dynamic offsets go to the dynamic buffers in binding order; which bindings are dynamic
                // isn't known here, so the camera test below tries the plain offset and the next dynamic one.
                const uint32_t d = dyn && dynIndex < dynCount ? dyn[dynIndex] : 0;
                std::string cam;
                for (uint64_t extra : {uint64_t(0), uint64_t(d)}) {
                    if (extra == 0 && !cam.empty()) break;
                    const uint8_t* p = Mapped(r.buffer.handle, r.offset + extra, 512);
                    if (p && rd::IsCameraBlock(reinterpret_cast<const float*>(p))) {
                        const float* f = reinterpret_cast<const float*>(p);
                        cam += rd::Format(" CAMERA at +%llu (jitter %.6f %.6f)", static_cast<unsigned long long>(extra), f[40], f[41]);
                    }
                }
                Cap("    set %u (%llx) binding %u: buffer %llx offset %llu size %llu (next dynamic offset %u)%s", first + s,
                    static_cast<unsigned long long>(sets[s]), b, static_cast<unsigned long long>(r.buffer.handle),
                    static_cast<unsigned long long>(r.offset), static_cast<unsigned long long>(r.size), d, cam.c_str());
                ++dynIndex;
            }
        }
    }
    o_dev[K].sets(cmd, point, layout, first, count, sets, dynCount, dyn);
}

template <int K>
void HookSet(void* const* targets) {
    void* detours[7] = {reinterpret_cast<void*>(&D_Allocate<K>), reinterpret_cast<void*>(&D_Free<K>), reinterpret_cast<void*>(&D_Map<K>),
                        reinterpret_cast<void*>(&D_Unmap<K>), reinterpret_cast<void*>(&D_Bind<K>), reinterpret_cast<void*>(&D_Bind2<K>),
                        reinterpret_cast<void*>(&D_BindSets<K>)};
    void** originals[7] = {reinterpret_cast<void**>(&o_dev[K].alloc), reinterpret_cast<void**>(&o_dev[K].free),
                           reinterpret_cast<void**>(&o_dev[K].map), reinterpret_cast<void**>(&o_dev[K].unmap),
                           reinterpret_cast<void**>(&o_dev[K].bind), reinterpret_cast<void**>(&o_dev[K].bind2),
                           reinterpret_cast<void**>(&o_dev[K].sets)};
    int ok = 0;
    for (int i = 0; i < 7; ++i) {
        if (!targets[i]) continue;
        if (MH_CreateHook(targets[i], detours[i], originals[i]) == MH_OK && MH_EnableHook(targets[i]) == MH_OK) ++ok;
    }
    rd::Log("vk: hooked %d device functions (%s)", ok, K == 0 ? "driver" : "vulkan-1.dll exports");
}

const char* kDeviceFns[7] = {"vkAllocateMemory", "vkFreeMemory",       "vkMapMemory",           "vkUnmapMemory",
                             "vkBindBufferMemory", "vkBindBufferMemory2", "vkCmdBindDescriptorSets"};

// The game asks for its device functions after vkCreateDevice returns (at init_device the loader can't
// give them yet): each one we want is hooked the first time vkGetDeviceProcAddr/vkGetInstanceProcAddr
// hands it out, before the game can call it.
std::mutex g_lateMutex;
bool g_lateHooked[7] = {};
GetDeviceProcFn o_GetDeviceProcAddr = nullptr, o_GetInstanceProcAddr = nullptr;

void* LateHook(const char* name, void* fn) {
    if (!fn || !name || !g_vkGame) return fn;
    for (int i = 0; i < 7; ++i) {
        if (strcmp(name, kDeviceFns[i]) != 0) continue;
        std::lock_guard<std::mutex> lock(g_lateMutex);
        if (g_lateHooked[i]) return fn;
        if (fn == reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), kDeviceFns[i]))) return fn;  // the export: hooked
        g_lateHooked[i] = true;
        void* detours[7] = {reinterpret_cast<void*>(&D_Allocate<0>), reinterpret_cast<void*>(&D_Free<0>), reinterpret_cast<void*>(&D_Map<0>),
                            reinterpret_cast<void*>(&D_Unmap<0>), reinterpret_cast<void*>(&D_Bind<0>), reinterpret_cast<void*>(&D_Bind2<0>),
                            reinterpret_cast<void*>(&D_BindSets<0>)};
        void** originals[7] = {reinterpret_cast<void**>(&o_dev[0].alloc), reinterpret_cast<void**>(&o_dev[0].free),
                               reinterpret_cast<void**>(&o_dev[0].map), reinterpret_cast<void**>(&o_dev[0].unmap),
                               reinterpret_cast<void**>(&o_dev[0].bind), reinterpret_cast<void**>(&o_dev[0].bind2),
                               reinterpret_cast<void**>(&o_dev[0].sets)};
        const bool ok = MH_CreateHook(fn, detours[i], originals[i]) == MH_OK && MH_EnableHook(fn) == MH_OK;
        rd::Log("vk: %s %s (%p, handed out to the game)", ok ? "hooked" : "couldn't hook", name, fn);
        return fn;
    }
    return fn;
}

void* __stdcall D_GetDeviceProcAddr(void* dev, const char* name) {
    void* ret = _ReturnAddress();
    void* fn = rd::VkFgCoreFallback(name, o_GetDeviceProcAddr(dev, name), ret, [](void* h, const char* n) { return o_GetDeviceProcAddr(h, n); }, dev);
    return rd::VkFgWrap(name, LateHook(name, fn), ret);
}
void* __stdcall D_GetInstanceProcAddr(void* inst, const char* name) {
    void* ret = _ReturnAddress();
    rd::VkFgOnInstance(inst, ret);
    void* fn = inst ? rd::VkFgCoreFallback(name, o_GetInstanceProcAddr(inst, name), ret, [](void* h, const char* n) { return o_GetInstanceProcAddr(h, n); }, inst)
                    : o_GetInstanceProcAddr(inst, name);
    return rd::VkFgWrap(name, LateHook(name, fn), ret);
}

void HookDevice(device* dev) {
    if (g_deviceHooked.exchange(true)) return;
    HMODULE vk = GetModuleHandleW(L"vulkan-1.dll");
    auto gdpa = vk ? reinterpret_cast<GetDeviceProcFn>(GetProcAddress(vk, "vkGetDeviceProcAddr")) : nullptr;
    if (!gdpa) return rd::Log("vk: no vkGetDeviceProcAddr: device functions not hooked");
    void* native = reinterpret_cast<void*>(dev->get_native());
    void* exp[7] = {};
    for (int i = 0; i < 7; ++i) {
        exp[i] = reinterpret_cast<void*>(GetProcAddress(vk, kDeviceFns[i]));
        LateHook(kDeviceFns[i], gdpa(native, kDeviceFns[i]));  // usually null this early
    }
    HookSet<1>(exp);
}

void HookProcAddr(HMODULE vk) {
    void* gd = reinterpret_cast<void*>(GetProcAddress(vk, "vkGetDeviceProcAddr"));
    void* gi = reinterpret_cast<void*>(GetProcAddress(vk, "vkGetInstanceProcAddr"));
    int ok = 0;
    if (gd && MH_CreateHook(gd, reinterpret_cast<void*>(&D_GetDeviceProcAddr), reinterpret_cast<void**>(&o_GetDeviceProcAddr)) == MH_OK &&
        MH_EnableHook(gd) == MH_OK)
        ++ok;
    if (gi && MH_CreateHook(gi, reinterpret_cast<void*>(&D_GetInstanceProcAddr), reinterpret_cast<void**>(&o_GetInstanceProcAddr)) == MH_OK &&
        MH_EnableHook(gi) == MH_OK)
        ++ok;
    rd::Log("vk: hooked %d of 2 vulkan-1.dll proc-address functions", ok);
}

// ---------------------------------------------------------------- capture

void ScanCamera(const char* when) {
    if (g_capture.load() != 2) return;
    const ULONGLONG t0 = GetTickCount64();
    std::vector<std::pair<uint64_t, Mem>> mems;
    {
        std::lock_guard<std::mutex> lock(g_memMutex);
        for (auto& m : g_mems)
            if (m.second.mapped && m.second.mapSize >= 512 && m.second.mapSize <= (256ull << 20)) mems.push_back(m);
    }
    uint64_t scanned = 0;
    int found = 0;
    for (auto& [mem, m] : mems) {
        scanned += m.mapSize;
        for (uint64_t at = 0; at + 512 <= m.mapSize && found < 64; at += 16) {
            const float* f = reinterpret_cast<const float*>(m.mapped + at);
            if (f[43] != -1.0f || !rd::IsCameraBlock(f)) continue;
            ++found;
            std::string bufs;
            {
                std::lock_guard<std::mutex> lock(g_memMutex);
                for (auto& b : g_buffers)
                    if (b.second.first == mem && b.second.second <= m.mapOffset + at && bufs.size() < 300)
                        bufs += rd::Format(" %llx@%llu", static_cast<unsigned long long>(b.first),
                                           static_cast<unsigned long long>(b.second.second));
            }
            Cap("CAMERA BLOCK (%s): memory %llx (size %llu) mapped +%llu, block at mapped +%llu: proj %.4f %.4f jitter %.6f %.6f "
                "position %.2f %.2f %.2f; buffers in this memory starting before it:%s",
                when, static_cast<unsigned long long>(mem), static_cast<unsigned long long>(m.size),
                static_cast<unsigned long long>(m.mapOffset), static_cast<unsigned long long>(at), f[32], f[37], f[40], f[41], f[64],
                f[65], f[66], bufs.c_str());
        }
    }
    Cap("camera scan (%s): %d block(s) in %zu mapped memories, %llu MB, %llu ms", when, found, mems.size(),
        static_cast<unsigned long long>(scanned >> 20), static_cast<unsigned long long>(GetTickCount64() - t0));
}

std::wstring Dir() { return rd::ExeDir(); }

void StartCapture() {
    std::lock_guard<std::mutex> lock(g_capMutex);
    g_cap = _wfopen((Dir() + L"RDR2FG-vk-frame.txt").c_str(), L"w");
    g_capLines = 0;
    g_capShaders.clear();
    if (g_cap) fprintf(g_cap, "RDR2FG Vulkan frame capture. Columns: thread id, event.\n");
}

void EndCapture() {
    std::set<uint32_t> shaders;
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        if (g_cap) fclose(g_cap), g_cap = nullptr;
        shaders.swap(g_capShaders);
    }
    const std::wstring dir = Dir() + L"RDR2FG-vk\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    int written = 0;
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    for (uint32_t h : shaders) {
        auto it = g_spirv.find(h);
        if (it == g_spirv.end()) continue;
        wchar_t name[64];
        swprintf(name, 64, L"%cs%08x.spv", static_cast<wchar_t>(it->second.first), h);
        if (FILE* f = _wfopen((dir + name).c_str(), L"wb")) {
            fwrite(it->second.second.data(), 1, it->second.second.size(), f);
            fclose(f);
            ++written;
        }
    }
    rd::Log("vk: frame captured to RDR2FG-vk-frame.txt (%llu lines), %d shaders to RDR2FG-vk\\", static_cast<unsigned long long>(g_capLines),
            written);
    g_probeStatus = rd::Format("Vulkan probe: frame captured (%llu lines, %d shaders)", static_cast<unsigned long long>(g_capLines), written);
}

const char* StageChar(pipeline_subobject_type t) {
    switch (t) {
        case pipeline_subobject_type::vertex_shader: return "v";
        case pipeline_subobject_type::pixel_shader: return "p";
        case pipeline_subobject_type::compute_shader: return "c";
        case pipeline_subobject_type::geometry_shader: return "g";
        default: return nullptr;
    }
}

void OnInitPipeline(device* dev, pipeline_layout, uint32_t count, const pipeline_subobject* so, pipeline pipe) {
    if (dev->get_api() != device_api::vulkan || !pipe.handle) return;
    std::string names;
    std::vector<uint32_t> hashes;
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    for (uint32_t i = 0; i < count; ++i) {
        const char* c = StageChar(so[i].type);
        if (!c || !so[i].data) continue;
        for (uint32_t k = 0; k < so[i].count; ++k) {
            const shader_desc& s = static_cast<const shader_desc*>(so[i].data)[k];
            if (!s.code || !s.code_size) continue;
            const uint32_t h = Fnv(s.code, s.code_size);
            names += rd::Format("%s%ss%08x", names.empty() ? "" : " ", c, h);
            hashes.push_back(h);
            if (g_captureOn && !g_spirv.count(h) && g_spirvBytes + s.code_size <= (256u << 20)) {
                const uint8_t* b = static_cast<const uint8_t*>(s.code);
                g_spirv[h] = {c[0], std::vector<uint8_t>(b, b + s.code_size)};
                g_spirvBytes += s.code_size;
            }
        }
    }
    g_pipeNames[pipe.handle] = names.empty() ? "(no shaders)" : names;
    for (uint32_t h : hashes)
        if (h == kScenePs && g_scenePipes.insert(pipe.handle).second && g_scenePipes.size() <= 4)
            rd::Log("vkfg: the game's scene-to-back-buffer pipeline %llx (%s)", static_cast<unsigned long long>(pipe.handle), names.c_str());
    g_pipeHashes[pipe.handle] = hashes;
}

void OnDestroyPipeline(device* dev, pipeline pipe) {
    if (dev->get_api() != device_api::vulkan) return;
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    g_pipeNames.erase(pipe.handle), g_pipeHashes.erase(pipe.handle), g_scenePipes.erase(pipe.handle);
}

void OnBindPipeline(command_list* cl, pipeline_stage stages, pipeline pipe) {
    if ((stages & pipeline_stage::pixel_shader) != 0 && rd::VkFgWantsHudless()) {
        bool scene;
        {
            std::lock_guard<std::mutex> lock(g_pipeMutex);
            scene = g_scenePipes.count(pipe.handle) != 0;
        }
        t_sceneCmd = scene ? cl->get_native() : 0;
    }
    if (g_capture.load(std::memory_order_relaxed) != 2) return;
    std::string name = "?";
    {
        std::lock_guard<std::mutex> lock(g_pipeMutex);
        auto it = g_pipeNames.find(pipe.handle);
        if (it != g_pipeNames.end()) name = it->second;
        auto h = g_pipeHashes.find(pipe.handle);
        if (h != g_pipeHashes.end()) {
            std::lock_guard<std::mutex> lock2(g_capMutex);
            g_capShaders.insert(h->second.begin(), h->second.end());
        }
    }
    Cap("cmd %llx bind pipeline %llx (stages 0x%x): %s", static_cast<unsigned long long>(cl->get_native()),
        static_cast<unsigned long long>(pipe.handle), static_cast<uint32_t>(stages), name.c_str());
}

std::string ViewDesc(device* dev, resource_view v) {
    if (!v.handle) return "none";
    const resource r = dev->get_resource_from_view(v);
    if (!r.handle) return rd::Format("view %llx", static_cast<unsigned long long>(v.handle));
    const resource_desc d = dev->get_resource_desc(r);
    return rd::Format("image %llx %ux%u fmt %u", static_cast<unsigned long long>(r.handle), d.texture.width, d.texture.height,
                      static_cast<uint32_t>(d.texture.format));
}

std::string ResDesc(device* dev, resource r) {
    if (!r.handle) return "none";
    const resource_desc d = dev->get_resource_desc(r);
    if (d.type == resource_type::buffer)
        return rd::Format("buffer %llx (%llu bytes)", static_cast<unsigned long long>(r.handle), static_cast<unsigned long long>(d.buffer.size));
    return rd::Format("image %llx %ux%u fmt %u", static_cast<unsigned long long>(r.handle), d.texture.width, d.texture.height,
                      static_cast<uint32_t>(d.texture.format));
}

bool OnBeginRenderPass(command_list* cl, uint32_t count, const render_pass_render_target_desc* rts, const render_pass_depth_stencil_desc* ds,
                       render_pass_flags) {
    if (g_hudPendingCount.load(std::memory_order_relaxed) > 0) {
        uint64_t view = 0;
        {
            std::lock_guard<std::mutex> lock(g_hudMutex);
            auto it = g_hudPending.find(cl->get_native());
            if (it != g_hudPending.end()) view = it->second, g_hudPending.erase(it), --g_hudPendingCount;
        }
        if (view) rd::VkFgOnHudless(cl->get_native(), view);  // outside a render pass here: the previous one has ended
    }
    t_rtCmd = cl->get_native(), t_rtView = count ? rts[0].view.handle : 0;
    if (g_capture.load(std::memory_order_relaxed) != 2) return false;
    device* dev = cl->get_device();
    std::string s;
    for (uint32_t i = 0; i < count; ++i) s += rd::Format(" rt%u [%s]", i, ViewDesc(dev, rts[i].view).c_str());
    if (ds) s += rd::Format(" depth [%s]", ViewDesc(dev, ds->view).c_str());
    Cap("cmd %llx begin render pass:%s", static_cast<unsigned long long>(cl->get_native()), s.c_str());
    return false;
}

bool OnEndRenderPass(command_list* cl) {
    Cap("cmd %llx end render pass", static_cast<unsigned long long>(cl->get_native()));
    return false;
}

void OnBindTargets(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    if (g_capture.load(std::memory_order_relaxed) != 2) return;
    device* dev = cl->get_device();
    std::string s;
    for (uint32_t i = 0; i < count; ++i) s += rd::Format(" rt%u [%s]", i, ViewDesc(dev, rtvs[i]).c_str());
    s += rd::Format(" depth [%s]", ViewDesc(dev, dsv).c_str());
    Cap("cmd %llx render targets:%s", static_cast<unsigned long long>(cl->get_native()), s.c_str());
}

}  // namespace

namespace rd {
uint64_t VkProbeTakeHud(uint64_t cmd) {
    if (g_hudPendingCount.load(std::memory_order_relaxed) == 0) return 0;
    std::lock_guard<std::mutex> lock(g_hudMutex);
    auto it = g_hudPending.find(cmd);
    if (it == g_hudPending.end()) return 0;
    const uint64_t v = it->second;
    g_hudPending.erase(it), --g_hudPendingCount;
    return v;
}
device* VkProbeDevice() { return g_dev; }
}  // namespace rd

namespace {

// A reused command buffer: a scene draw never followed by a render pass doesn't carry over.
void OnResetCmd(command_list* cl) {
    if (g_hudPendingCount.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard<std::mutex> lock(g_hudMutex);
    if (g_hudPending.erase(cl->get_native())) {
        --g_hudPendingCount;
        static int logged = 0;
        if (logged++ < 3) rd::Log("vkfg: the scene draw's command buffer ended without another render pass: no HUD-less frame");
    }
}

bool OnDraw(command_list* cl, uint32_t v, uint32_t i, uint32_t, uint32_t) {
    if (t_sceneCmd && t_sceneCmd == cl->get_native()) {
        t_sceneCmd = 0;
        if (t_rtCmd == cl->get_native() && t_rtView) {
            std::lock_guard<std::mutex> lock(g_hudMutex);
            if (g_hudPending.emplace(cl->get_native(), t_rtView).second) ++g_hudPendingCount;
        }
    }
    Cap("cmd %llx draw %u x%u", static_cast<unsigned long long>(cl->get_native()), v, i);
    return false;
}
bool OnDrawIndexed(command_list* cl, uint32_t n, uint32_t i, uint32_t, int32_t, uint32_t) {
    Cap("cmd %llx draw indexed %u x%u", static_cast<unsigned long long>(cl->get_native()), n, i);
    return false;
}
bool OnDispatch(command_list* cl, uint32_t x, uint32_t y, uint32_t z) {
    Cap("cmd %llx dispatch %u %u %u", static_cast<unsigned long long>(cl->get_native()), x, y, z);
    return false;
}
bool OnIndirect(command_list* cl, indirect_command type, resource, uint64_t, uint32_t n, uint32_t) {
    Cap("cmd %llx indirect %u x%u", static_cast<unsigned long long>(cl->get_native()), static_cast<uint32_t>(type), n);
    return false;
}

void OnBarrier(command_list* cl, uint32_t count, const resource* res, const resource_usage* from, const resource_usage* to) {
    if (g_capture.load(std::memory_order_relaxed) != 2) return;
    device* dev = cl->get_device();
    for (uint32_t i = 0; i < count && i < 32; ++i)
        Cap("cmd %llx barrier %s: 0x%x -> 0x%x", static_cast<unsigned long long>(cl->get_native()), ResDesc(dev, res[i]).c_str(),
            static_cast<uint32_t>(from[i]), static_cast<uint32_t>(to[i]));
}

bool OnCopyResource(command_list* cl, resource src, resource dst) {
    if (g_capture.load(std::memory_order_relaxed) == 2)
        Cap("cmd %llx copy %s -> %s", static_cast<unsigned long long>(cl->get_native()), ResDesc(cl->get_device(), src).c_str(),
            ResDesc(cl->get_device(), dst).c_str());
    return false;
}
bool OnCopyTexture(command_list* cl, resource src, uint32_t, const subresource_box*, resource dst, uint32_t, const subresource_box*, filter_mode) {
    if (g_capture.load(std::memory_order_relaxed) == 2)
        Cap("cmd %llx copy/blit texture %s -> %s", static_cast<unsigned long long>(cl->get_native()), ResDesc(cl->get_device(), src).c_str(),
            ResDesc(cl->get_device(), dst).c_str());
    return false;
}
bool OnResolve(command_list* cl, resource src, uint32_t, const subresource_box*, resource dst, uint32_t, uint32_t, uint32_t, uint32_t, format) {
    if (g_capture.load(std::memory_order_relaxed) == 2)
        Cap("cmd %llx resolve %s -> %s", static_cast<unsigned long long>(cl->get_native()), ResDesc(cl->get_device(), src).c_str(),
            ResDesc(cl->get_device(), dst).c_str());
    return false;
}

void OnPushConstants(command_list* cl, shader_stage stages, pipeline_layout, uint32_t, uint32_t first, uint32_t count, const void* values) {
    if (g_capture.load(std::memory_order_relaxed) != 2) return;
    std::string s;
    const float* f = static_cast<const float*>(values);
    for (uint32_t i = 0; i < count && i < 16 && f; ++i) s += rd::Format(" %.4g", f[i]);
    Cap("cmd %llx push constants stages 0x%x first %u count %u:%s", static_cast<unsigned long long>(cl->get_native()),
        static_cast<uint32_t>(stages), first, count, s.c_str());
}

// Push descriptors (VK_KHR_push_descriptor): uniform and storage buffers handed to a draw directly.
void OnPushDescriptors(command_list* cl, shader_stage stages, pipeline_layout layout, uint32_t param, const descriptor_table_update& u) {
    if (g_capture.load(std::memory_order_relaxed) != 2) return;
    const bool cbv = u.type == descriptor_type::constant_buffer;
    if (!cbv && u.type != descriptor_type::shader_storage_buffer && u.type != descriptor_type::buffer_shader_resource_view) {
        Cap("cmd %llx push descriptors stages 0x%x param %u binding %u: %u of type %u", static_cast<unsigned long long>(cl->get_native()),
            static_cast<uint32_t>(stages), param, u.binding, u.count, static_cast<uint32_t>(u.type));
        return;
    }
    const buffer_range* r = static_cast<const buffer_range*>(u.descriptors);
    for (uint32_t i = 0; i < u.count && r; ++i) {
        std::string cam;
        const uint8_t* m = cbv ? Mapped(r[i].buffer.handle, r[i].offset, 512) : nullptr;
        if (m && rd::IsCameraBlock(reinterpret_cast<const float*>(m))) {
            const float* f = reinterpret_cast<const float*>(m);
            cam = rd::Format(" CAMERA (jitter %.6f %.6f, position %.2f %.2f %.2f)", f[40], f[41], f[64], f[65], f[66]);
        }
        Cap("cmd %llx push %s stages 0x%x layout %llx param %u binding %u: buffer %llx offset %llu size %llu%s%s",
            static_cast<unsigned long long>(cl->get_native()), cbv ? "uniform buffer" : "storage buffer", static_cast<uint32_t>(stages),
            static_cast<unsigned long long>(layout.handle), param, u.binding + i, static_cast<unsigned long long>(r[i].buffer.handle),
            static_cast<unsigned long long>(r[i].offset), static_cast<unsigned long long>(r[i].size), m ? " (mapped)" : "", cam.c_str());
    }
}

void OnExecute(command_queue* q, command_list* cl) {
    Cap("submit queue %llx cmd %llx", static_cast<unsigned long long>(q->get_native()), static_cast<unsigned long long>(cl->get_native()));
}

std::atomic<uint64_t> g_presentCount{0};

void OnPresent(command_queue* q, swapchain* sc, const rect*, const rect*, uint32_t, const rect*) {
    if (sc->get_device()->get_api() != device_api::vulkan) return;
    const uint64_t n = ++g_presentCount;
    if (n == 1)
        rd::Log("vk: Present #%llu seen (queue %llx, device %p)", static_cast<unsigned long long>(n), static_cast<unsigned long long>(q->get_native()),
                reinterpret_cast<void*>(sc->get_device()->get_native()));
    const int state = g_capture.load();
    if (state == 2) {
        Cap("PRESENT queue %llx (end of capture)", static_cast<unsigned long long>(q->get_native()));
        ScanCamera("at the Present");
        g_capture = 0;
        EndCapture();
        return;
    }
    if (state == 1) {
        StartCapture();
        g_capture = 2;
        const resource bb = sc->get_current_back_buffer();
        Cap("PRESENT queue %llx (start of capture); back buffer %s", static_cast<unsigned long long>(q->get_native()),
            ResDesc(sc->get_device(), bb).c_str());
        return;
    }
    if (!g_captureOn) return;
    const bool down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    if (down && !g_keyDown) {
        g_capture = 1;
        g_probeStatus = "Vulkan probe: capturing the next frame";
        rd::Log("vk: F10 pressed: capturing the next frame");
    }
    g_keyDown = down;
}

void OnInitDevice(device* dev) {
    if (dev->get_api() != device_api::vulkan) return;
    if (g_dev) return void(rd::Log("vk: another Vulkan device %p (not the game's renderer: ignored)", reinterpret_cast<void*>(dev->get_native())));
    g_dev = dev;
    rd::Log("vk: ReShade sees the game's Vulkan device %p", reinterpret_cast<void*>(dev->get_native()));
    g_probeStatus = "Vulkan probe: ready, press F10 in game (out of menus) to capture a frame";
    if (g_vkGame) HookDevice(dev);
}

void OnDestroyDevice(device* dev) {
    if (dev == g_dev) g_dev = nullptr;
}

// ---------------------------------------------------------------- setup

// The game's Graphics API: from its settings (system.xml); without them (first start, settings
// deleted), from how ReShade was loaded: as its Vulkan layer (ReShade64.dll) or as dxgi.dll.
bool GameOnVulkan(const char** source) {
    *source = "the game's settings";
    PWSTR docs = nullptr;
    std::string s;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
        const std::wstring path = std::wstring(docs) + L"\\Rockstar Games\\Red Dead Redemption 2\\Settings\\system.xml";
        if (FILE* f = _wfopen(path.c_str(), L"rb")) {
            s.assign(1 << 16, '\0');
            s.resize(fread(&s[0], 1, s.size(), f));
            fclose(f);
        }
    }
    CoTaskMemFree(docs);
    const size_t a = s.find("<API>"), e = a == std::string::npos ? a : s.find("</API>", a);
    if (a != std::string::npos && e != std::string::npos) return s.find("Vulkan", a) < e;
    *source = "ReShade's Vulkan layer (the game's settings weren't readable)";
    HMODULE layer = GetModuleHandleW(L"ReShade64.dll");
    if (layer && GetProcAddress(layer, "ReShadeRegisterAddon")) return true;
    rd::Log("vk: the game's settings (system.xml) weren't readable and ReShade isn't its Vulkan layer: DirectX 12 assumed");
    return false;
}

struct UnicodeStr {
    USHORT len, max;
    PWSTR buf;
};
struct DllNote {
    ULONG flags;
    const UnicodeStr* full;
    const UnicodeStr* base;
    void* dllBase;
    ULONG size;
};
VOID CALLBACK OnDll(ULONG reason, const DllNote* d, void*) {
    if (reason != 1 || !d || !d->base || !d->base->buf) return;
    if (_wcsnicmp(d->base->buf, L"vulkan-1.dll", d->base->len / 2) == 0 && d->base->len / 2 == 12) HookLoader(static_cast<HMODULE>(d->dllBase));
}

}  // namespace

namespace rd {

void RegisterVkProbe() {
    const char* source = "";
    g_vkGame = GameOnVulkan(&source);
    if (!g_vkGame) return;
    reshade::get_config_value(nullptr, RD_PRODUCT, "VulkanCapture", g_captureOn);
    Log("vk: the game is on Vulkan (from %s)%s", source, g_captureOn ? ": frame capture on (F10)" : "");
    VkFgRegister();
    MH_Initialize();  // InstallNgxHooks, next, accepts MinHook already initialised
    if (HMODULE vk = GetModuleHandleW(L"vulkan-1.dll")) {
        HookLoader(vk);
    } else {
        using RegFn = LONG(NTAPI*)(ULONG, PVOID, void*, void**);
        auto reg = reinterpret_cast<RegFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
        if (reg) reg(0, reinterpret_cast<PVOID>(&OnDll), nullptr, &g_dllCookie);
    }
    reshade::register_event<reshade::addon_event::init_device>(&OnInitDevice);
    reshade::register_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
    reshade::register_event<reshade::addon_event::init_pipeline>(&OnInitPipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(&OnDestroyPipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(&OnBindPipeline);
    reshade::register_event<reshade::addon_event::begin_render_pass>(&OnBeginRenderPass);
    reshade::register_event<reshade::addon_event::draw>(&OnDraw);
    reshade::register_event<reshade::addon_event::reset_command_list>(&OnResetCmd);
    reshade::register_event<reshade::addon_event::present>(&OnPresent);
    if (!g_captureOn) return;  // the rest only record the capture
    reshade::register_event<reshade::addon_event::end_render_pass>(&OnEndRenderPass);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnBindTargets);
    reshade::register_event<reshade::addon_event::draw_indexed>(&OnDrawIndexed);
    reshade::register_event<reshade::addon_event::dispatch>(&OnDispatch);
    reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(&OnIndirect);
    reshade::register_event<reshade::addon_event::barrier>(&OnBarrier);
    reshade::register_event<reshade::addon_event::copy_resource>(&OnCopyResource);
    reshade::register_event<reshade::addon_event::copy_texture_region>(&OnCopyTexture);
    reshade::register_event<reshade::addon_event::resolve_texture_region>(&OnResolve);
    reshade::register_event<reshade::addon_event::push_constants>(&OnPushConstants);
    reshade::register_event<reshade::addon_event::push_descriptors>(&OnPushDescriptors);
    reshade::register_event<reshade::addon_event::execute_command_list>(&OnExecute);
}

void UnregisterVkProbe() {
    if (!g_vkGame) return;
    if (g_dllCookie) {
        using UnregFn = LONG(NTAPI*)(void*);
        auto unreg = reinterpret_cast<UnregFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrUnregisterDllNotification"));
        if (unreg) unreg(g_dllCookie);
        g_dllCookie = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        if (g_cap) fclose(g_cap), g_cap = nullptr;
    }
    // The hooks themselves go with RemoveNgxHooks (MinHook is shared).
}

bool VkProbeOn() { return g_vkGame; }
bool VkCaptureOn() { return g_vkGame && g_captureOn; }
void VkProbeArm() {
    if (g_capture.load() != 0) return;
    g_capture = 1;
    g_probeStatus = "Vulkan probe: capturing the next frame";
    Log("vk: capture asked from the overlay");
}
std::string VkProbeStatus() { return g_probeStatus; }

void VkProbeDlss(void* cmd, const std::string& summary) {
    if (g_capture.load() != 2) return;
    Cap("cmd %p DLSS EVALUATE: %s", cmd, summary.c_str());
    ScanCamera("at the DLSS call");
}

}  // namespace rd
