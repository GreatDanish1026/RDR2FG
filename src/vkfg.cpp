// DLSS Frame Generation on Vulkan (vulkan branch): NVIDIA Streamline 2.14 with manual hooking.
//
// Streamline must be started before the game creates its Vulkan device, and the device needs the
// extensions, features and queues Streamline asks for (slGetFeatureRequirements). vkprobe.cpp's hooks
// call in here: the first vkGetInstanceProcAddr call from RDR2.exe (the instance exists, the device
// doesn't yet) starts Streamline; the game's vkCreateDevice gets Streamline's additions, and then
// slSetVulkanInfo. The swapchain functions Streamline intercepts (sl_hooks.h) are handed to the game
// as wrappers that call Streamline's proxies, and the game's vkQueuePresentKHR is where each frame's
// markers and frame token are set.
//
// Stage 1 (vkfg1): all of that, with frame generation left off: the game must run through
// Streamline's present path. Stage 2 tags the inputs and turns frame generation on.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <reshade.hpp>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_helpers_vk.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "common.hpp"
#include "version.h"

namespace {

constexpr const char* kProjectId = "3c9b7e41-8a2d-4f60-b5e8-1d7a6c2f9e03";

struct SlApi {
    HMODULE mod = nullptr;
    PFun_slInit* init = nullptr;
    PFun_slShutdown* shutdown = nullptr;
    PFun_slGetFeatureRequirements* requirements = nullptr;
    PFun_slSetVulkanInfo* setVulkanInfo = nullptr;
    PFun_slIsFeatureSupported* isFeatureSupported = nullptr;
    PFun_slGetFeatureFunction* getFeatureFunction = nullptr;
    PFun_slGetNewFrameToken* getNewFrameToken = nullptr;
    PFun_slDLSSGSetOptions* dlssgSetOptions = nullptr;
    PFun_slDLSSGGetState* dlssgGetState = nullptr;
    PFun_slReflexSetOptions* reflexSetOptions = nullptr;
    PFun_slReflexGetState* reflexGetState = nullptr;
    PFun_slReflexSleep* reflexSleep = nullptr;
    PFun_slPCLSetMarker* pclSetMarker = nullptr;
    PFun_slSetTagForFrame* setTagForFrame = nullptr;
    PFun_slSetConstants* setConstants = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;    // Streamline's proxies
    PFN_vkGetInstanceProcAddr gipa = nullptr;
} g_sl;

std::recursive_mutex g_mutex;
int g_mode = 1;                  // ReShade.ini FrameGenMode (0 off)
bool g_slTried = false, g_slInited = false, g_ready = false;
std::string g_status = "waiting for the game's Vulkan instance";

VkInstance g_inst = VK_NULL_HANDLE;
VkPhysicalDevice g_phys = VK_NULL_HANDLE;
VkDevice g_device = VK_NULL_HANDLE;
sl::VulkanInfo g_vkInfo{};
bool g_deviceModified = false;
bool g_deviceTried = false;  // Streamline's additions went to a device once: never to another one

std::set<VkSwapchainKHR> g_swapchains;  // created through Streamline
sl::FrameToken* g_token = nullptr;
uint32_t g_frame = 0;
uint64_t g_presents = 0;
sl::DLSSGState g_state{};

// Stage 2: inputs, constants and the DLSS-G mode.
uint32_t g_bbWidth = 0, g_bbHeight = 0, g_bbFormat = 0;  // the game's swapchain (through Streamline)
struct Tagged {
    uint32_t last = UINT32_MAX, previous = UINT32_MAX;
    bool Has(uint32_t frame) const { return last == frame || previous == frame; }
    void Set(uint32_t frame) { previous = last, last = frame; }
} g_inputs;
uint64_t g_tagged = 0;
std::map<std::string, uint32_t> g_tagWhy;  // why a DLSS call gave no inputs (counts)
int g_appliedMode = -1, g_appliedReflex = -1;
uint32_t g_maxFrames = 1;
bool g_dynamicSupported = false, g_capsKnown = false, g_fgOn = false;
// Depth-only views of the game's depth images; dropped when the game destroys the image (W_DestroyImage),
// and made again when the image's format or size changes.
struct DepthView {
    VkImageView view = VK_NULL_HANDLE;
    uint32_t format = 0, w = 0, h = 0;
};
std::map<VkImage, DepthView> g_depthViews;
Tagged g_hudFrames;                        // frames given a HUD-less frame
uint64_t g_hudTagged = 0;
std::map<std::string, uint32_t> g_hudWhy;  // why a scene draw gave no HUD-less frame (counts)

// The layout the back buffer is left in by the render pass the scene was drawn in (its final layout),
// for the HUD-less tag: render pass -> final layout of the last subpass's first colour attachment,
// and command buffer -> the render pass begun last on it.
std::mutex g_passMutex;
std::map<VkRenderPass, VkImageLayout> g_passLayout;
std::map<VkCommandBuffer, VkRenderPass> g_cmdPass;  // depth-only views of the game's depth images

// ---------------------------------------------------------------- helpers

HMODULE ModuleOf(const void* p) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(p), &m);
    return m;
}
bool FromExe(const void* ret) { return ModuleOf(ret) == GetModuleHandleW(nullptr); }

void OnSlLog(sl::LogType type, const char* msg) {
    if (type == sl::LogType::eInfo || !msg) return;
    static std::mutex m;
    static std::map<std::string, uint32_t> seen;
    std::string key(msg);
    const size_t s = key.find(']', key.find("[tid"));
    key = s == std::string::npos ? key : key.substr(s + 1);
    std::string k;
    for (char c : key) if (c < '0' || c > '9') k += c;
    uint32_t n;
    {
        std::lock_guard<std::mutex> lock(m);
        n = ++seen[k];
    }
    if (n > 3 && n % 500 != 0) return;
    std::string line(msg);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    rd::Log("vkfg streamline %s: %s%s", type == sl::LogType::eError ? "error" : "warning", line.c_str(),
            n > 3 ? rd::Format(" (x%u)", n).c_str() : "");
}

template <typename T>
bool Proc(T*& out, const char* name) {
    out = reinterpret_cast<T*>(GetProcAddress(g_sl.mod, name));
    return out != nullptr;
}

template <typename T>
void Feature(sl::Feature f, T*& out, const char* name) {
    void* fn = nullptr;
    if (g_sl.getFeatureFunction(f, name, fn) == sl::Result::eOk) out = reinterpret_cast<T*>(fn);
    else rd::Log("vkfg: %s not available", name);
}

// ---------------------------------------------------------------- Streamline start (before the device)

bool StartStreamline(std::string& error) {
    const std::wstring dir = rd::ExeDir() + L"streamline\\";
    const std::wstring interposer = dir + L"sl.interposer.dll";
    if (GetFileAttributesW(interposer.c_str()) == INVALID_FILE_ATTRIBUTES) return error = "streamline\\sl.interposer.dll missing", false;
    if (!rd::SignedByNvidia(interposer.c_str())) return error = "sl.interposer.dll isn't signed by NVIDIA", false;
    {  // Streamline starts NGX with streamline\ as its feature path: the game's DLSS has to be there too
        const std::wstring game = rd::ExeDir() + L"nvngx_dlss.dll", ours = dir + L"nvngx_dlss.dll";
        WIN32_FILE_ATTRIBUTE_DATA a = {}, b = {};
        if (GetFileAttributesExW(game.c_str(), GetFileExInfoStandard, &a) &&
            (!GetFileAttributesExW(ours.c_str(), GetFileExInfoStandard, &b) || a.nFileSizeLow != b.nFileSizeLow ||
             a.nFileSizeHigh != b.nFileSizeHigh || CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) != 0))
            rd::Log("vkfg: %s the game's nvngx_dlss.dll into streamline\\", CopyFileW(game.c_str(), ours.c_str(), FALSE) ? "copied" : "couldn't copy");
    }
    g_sl.mod = LoadLibraryW(interposer.c_str());
    if (!g_sl.mod || !Proc(g_sl.init, "slInit") || !Proc(g_sl.shutdown, "slShutdown") ||
        !Proc(g_sl.requirements, "slGetFeatureRequirements") || !Proc(g_sl.setVulkanInfo, "slSetVulkanInfo") ||
        !Proc(g_sl.isFeatureSupported, "slIsFeatureSupported") || !Proc(g_sl.getFeatureFunction, "slGetFeatureFunction") ||
        !Proc(g_sl.getNewFrameToken, "slGetNewFrameToken") || !Proc(g_sl.setTagForFrame, "slSetTagForFrame") ||
        !Proc(g_sl.setConstants, "slSetConstants"))
        return error = "sl.interposer.dll couldn't be loaded", false;
    g_sl.gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(g_sl.mod, "vkGetDeviceProcAddr"));
    g_sl.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(g_sl.mod, "vkGetInstanceProcAddr"));
    if (!g_sl.gdpa || !g_sl.gipa) return error = "sl.interposer.dll has no Vulkan proxies", false;

    static std::wstring pathStore;
    pathStore = dir;
    static const wchar_t* paths[] = {pathStore.c_str()};
    sl::Preferences pref{};
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = pathStore.c_str();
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
    pref.renderAPI = sl::RenderAPI::eVulkan;
    rd::PinAndLogCrashes();
    rd::Log("vkfg: slInit (Vulkan)");
    const sl::Result r = g_sl.init(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) return error = "slInit failed (" + std::to_string(static_cast<int>(r)) + ")", false;
    rd::Log("vkfg: Streamline started, before the game's Vulkan device");
    return true;
}

// ---------------------------------------------------------------- the game's device

// Device creation info with Streamline's additions; kept alive until vkCreateDevice returns.
struct DeviceAdditions {
    std::vector<const char*> exts;
    std::vector<std::string> extStore;
    std::vector<VkDeviceQueueCreateInfo> queues;
    std::vector<std::vector<float>> priorities;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceBufferDeviceAddressFeatures bda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeatures dynRendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceMaintenance4Features maint4{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features f16i8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDeviceHostQueryResetFeatures queryReset{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES};
    VkPhysicalDeviceDescriptorIndexingFeatures indexing{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
    VkPhysicalDeviceOpticalFlowFeaturesNV opticalFlow{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV};
    VkPhysicalDevicePrivateDataFeatures privateData{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES};
    VkDeviceCreateInfo info{};
} g_add;

bool HasExt(const std::vector<const char*>& exts, const char* e) {
    for (const char* x : exts)
        if (x && strcmp(x, e) == 0) return true;
    return false;
}
void AddExt(const char* e) {
    if (HasExt(g_add.exts, e)) return;
    g_add.extStore.emplace_back(e);
    g_add.exts.push_back(nullptr);  // pointers fixed up once all are added (the vector may move)
}

// A feature struct already in the game's chain, or null.
VkBaseOutStructure* FindInChain(const void* chain, VkStructureType type) {
    for (auto* b = static_cast<VkBaseOutStructure*>(const_cast<void*>(chain)); b; b = b->pNext)
        if (b->sType == type) return b;
    return nullptr;
}

// Turns a feature on: in the game's own struct when it has one, else in ours (chained).
template <typename S>
S* FeatureStruct(const void* chain, S& ours, VkStructureType type, const char* ext, std::vector<VkBaseOutStructure*>& added) {
    if (auto* b = FindInChain(chain, type)) return reinterpret_cast<S*>(b);
    for (auto* a : added)
        if (a == reinterpret_cast<VkBaseOutStructure*>(&ours)) return &ours;
    added.push_back(reinterpret_cast<VkBaseOutStructure*>(&ours));
    if (ext) AddExt(ext);
    return &ours;
}

bool EnableFeature(const char* name, const void* chain, const std::vector<const char*>& gameExts, std::vector<VkBaseOutStructure*>& added) {
    auto is = [&](const char* n) { return strcmp(name, n) == 0; };
    if (is("timelineSemaphore"))
        return FeatureStruct(chain, g_add.timeline, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, "VK_KHR_timeline_semaphore", added)
                   ->timelineSemaphore = VK_TRUE;
    if (is("bufferDeviceAddress")) {
        if (auto* e = FindInChain(chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT))
            return reinterpret_cast<VkPhysicalDeviceBufferDeviceAddressFeaturesEXT*>(e)->bufferDeviceAddress = VK_TRUE;
        if (HasExt(gameExts, "VK_EXT_buffer_device_address")) return false;  // can't add the KHR one next to it
        return FeatureStruct(chain, g_add.bda, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, "VK_KHR_buffer_device_address", added)
                   ->bufferDeviceAddress = VK_TRUE;
    }
    if (is("synchronization2"))
        return FeatureStruct(chain, g_add.sync2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, "VK_KHR_synchronization2", added)
                   ->synchronization2 = VK_TRUE;
    if (is("dynamicRendering"))
        return FeatureStruct(chain, g_add.dynRendering, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, "VK_KHR_dynamic_rendering", added)
                   ->dynamicRendering = VK_TRUE;
    if (is("maintenance4"))
        return FeatureStruct(chain, g_add.maint4, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, "VK_KHR_maintenance4", added)
                   ->maintenance4 = VK_TRUE;
    if (is("shaderFloat16") || is("shaderInt8")) {
        auto* s = FeatureStruct(chain, g_add.f16i8, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, "VK_KHR_shader_float16_int8", added);
        (is("shaderFloat16") ? s->shaderFloat16 : s->shaderInt8) = VK_TRUE;
        return true;
    }
    if (is("hostQueryReset"))
        return FeatureStruct(chain, g_add.queryReset, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, "VK_EXT_host_query_reset", added)
                   ->hostQueryReset = VK_TRUE;
#define RD_INDEXING(field)                                                                                                          \
    if (is(#field))                                                                                                                 \
        return FeatureStruct(chain, g_add.indexing, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,                   \
                             "VK_EXT_descriptor_indexing", added)                                                                   \
                   ->field = VK_TRUE;
    RD_INDEXING(shaderSampledImageArrayNonUniformIndexing)
    RD_INDEXING(shaderStorageImageArrayNonUniformIndexing)
    RD_INDEXING(shaderStorageBufferArrayNonUniformIndexing)
    RD_INDEXING(shaderUniformBufferArrayNonUniformIndexing)
    RD_INDEXING(descriptorBindingPartiallyBound)
    RD_INDEXING(descriptorBindingVariableDescriptorCount)
    RD_INDEXING(descriptorBindingUpdateUnusedWhilePending)
    RD_INDEXING(descriptorBindingSampledImageUpdateAfterBind)
    RD_INDEXING(descriptorBindingStorageImageUpdateAfterBind)
    RD_INDEXING(descriptorBindingStorageBufferUpdateAfterBind)
    RD_INDEXING(runtimeDescriptorArray)
#undef RD_INDEXING
    return false;
}

std::string Join(uint32_t n, const char* const* names) {
    std::string s;
    for (uint32_t i = 0; i < n; ++i) s += std::string(i ? ", " : "") + (names[i] ? names[i] : "?");
    return s.empty() ? "none" : s;
}

}  // namespace

namespace rd {

void VkFgRegister() {
    reshade::get_config_value(nullptr, RD_PRODUCT, "FrameGenMode", g_mode);
    if (g_mode == 0) g_status = "off (FrameGenMode=0)";
}

std::string VkFgStatus() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return "Vulkan frame generation: " + g_status;
}

// The game makes several instances at start (the device goes on the last one before it): the newest
// one RDR2.exe created is the one given to Streamline.
void VkFgOnCreateInstance(void* instance, void* ret) {
    if (!instance || !FromExe(ret)) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_device) return;
    g_inst = static_cast<VkInstance>(instance);
    Log("vkfg: the game created Vulkan instance %p", instance);
}

// vkGetInstanceProcAddr called by RDR2.exe with an instance: the first one starts Streamline.
void VkFgOnInstance(void* instance, void* ret) {
    if (!instance || g_slTried || !FromExe(ret)) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_device) return;
    if (!g_inst) g_inst = static_cast<VkInstance>(instance);
    Log("vkfg: first Vulkan instance seen from the game: %p", instance);
    // Streamline starts now, before the game makes its window surface: Streamline's surface function
    // records which window the surface belongs to, and its swapchain function needs that.
    if (g_slTried || g_mode == 0) return;
    g_slTried = true;
    std::string err;
    g_slInited = StartStreamline(err);
    g_status = g_slInited ? "Streamline started, waiting for the game's device" : "not running: " + err;
    if (!g_slInited) Log("vkfg: %s", err.c_str());
}

// The game's vkCreateDevice: returns the create info to use (with Streamline's additions).
const void* VkFgBeforeCreateDevice(void* phys, const void* ciIn) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_device || g_deviceModified || g_deviceTried || g_mode == 0) return ciIn;
    if (!g_slTried) {
        g_slTried = true;
        if (!g_inst) {
            Log("vkfg: the game's Vulkan instance wasn't seen before its device: Streamline not started");
            g_status = "not running: the game's Vulkan instance wasn't seen";
            return ciIn;
        }
        std::string err;
        g_slInited = StartStreamline(err);
        g_status = g_slInited ? "Streamline started, creating the game's device" : "not running: " + err;
        if (!g_slInited) Log("vkfg: %s", err.c_str());
    }
    if (!g_slInited) return ciIn;
    // The first device after the instance is the game's; if it can't take Streamline, later ones (such
    // as ScriptHookRDR2's) don't get it either.
    g_deviceTried = true;
    const auto* ci = static_cast<const VkDeviceCreateInfo*>(ciIn);
    g_phys = static_cast<VkPhysicalDevice>(phys);

    sl::FeatureRequirements req[3]{};
    const sl::Feature feats[3] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    const char* names[3] = {"DLSS-G", "Reflex", "PCL"};
    uint32_t gfxQueues = 0, computeQueues = 0, ofQueues = 0;
    std::vector<const char*> gameExts(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    g_add = DeviceAdditions{};
    g_add.exts = gameExts;
    std::vector<VkBaseOutStructure*> added;
    std::string unmapped;
    for (int i = 0; i < 3; ++i) {
        const sl::Result r = g_sl.requirements(feats[i], req[i]);
        if (r != sl::Result::eOk) {
            Log("vkfg: slGetFeatureRequirements(%s) failed: %d", names[i], static_cast<int>(r));
            continue;
        }
        Log("vkfg: %s needs: flags 0x%x, queues graphics %u compute %u optical flow %u; instance extensions: %s; device extensions: %s; "
            "1.2 features: %s; 1.3 features: %s",
            names[i], static_cast<unsigned>(req[i].flags), req[i].vkNumGraphicsQueuesRequired, req[i].vkNumComputeQueuesRequired,
            req[i].vkNumOpticalFlowQueuesRequired, Join(req[i].vkNumInstanceExtensions, req[i].vkInstanceExtensions).c_str(),
            Join(req[i].vkNumDeviceExtensions, req[i].vkDeviceExtensions).c_str(), Join(req[i].vkNumFeatures12, req[i].vkFeatures12).c_str(),
            Join(req[i].vkNumFeatures13, req[i].vkFeatures13).c_str());
        gfxQueues += req[i].vkNumGraphicsQueuesRequired;
        computeQueues += req[i].vkNumComputeQueuesRequired;
        ofQueues += req[i].vkNumOpticalFlowQueuesRequired;
        for (uint32_t k = 0; k < req[i].vkNumDeviceExtensions; ++k) {
            const char* e = req[i].vkDeviceExtensions[k];
            if (strcmp(e, "VK_KHR_buffer_device_address") == 0 && HasExt(gameExts, "VK_EXT_buffer_device_address")) continue;
            AddExt(e);
        }
        for (uint32_t k = 0; k < req[i].vkNumFeatures12; ++k)
            if (!EnableFeature(req[i].vkFeatures12[k], ci->pNext, gameExts, added)) unmapped += std::string(" ") + req[i].vkFeatures12[k];
        for (uint32_t k = 0; k < req[i].vkNumFeatures13; ++k)
            if (!EnableFeature(req[i].vkFeatures13[k], ci->pNext, gameExts, added)) unmapped += std::string(" ") + req[i].vkFeatures13[k];
    }
    // Streamline's swapchain bookkeeping uses private data slots (Vulkan 1.3 core).
    FeatureStruct(ci->pNext, g_add.privateData, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES, "VK_EXT_private_data", added)->privateData = VK_TRUE;
    if (!unmapped.empty()) Log("vkfg: features not enabled (unmapped or not addable):%s", unmapped.c_str());

    // Queues: Streamline's graphics and compute queues after the game's in the graphics family (it has 16;
    // the game takes 1, and all 8 of the compute family), optical flow in its own family.
    auto getFamilies = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (!getFamilies) return ciIn;
    uint32_t nFam = 0;
    getFamilies(g_phys, &nFam, nullptr);
    std::vector<VkQueueFamilyProperties> fam(nFam);
    getFamilies(g_phys, &nFam, fam.data());
    uint32_t gfxFamily = UINT32_MAX, ofFamily = UINT32_MAX;
    for (uint32_t f = 0; f < nFam; ++f) {
        if (gfxFamily == UINT32_MAX && (fam[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (fam[f].queueFlags & VK_QUEUE_COMPUTE_BIT)) gfxFamily = f;
        if (ofFamily == UINT32_MAX && (fam[f].queueFlags & VK_QUEUE_OPTICAL_FLOW_BIT_NV)) ofFamily = f;
    }
    g_add.queues.assign(ci->pQueueCreateInfos, ci->pQueueCreateInfos + ci->queueCreateInfoCount);
    g_add.priorities.resize(g_add.queues.size() + 1);
    int gfxEntry = -1;
    for (size_t q = 0; q < g_add.queues.size(); ++q)
        if (g_add.queues[q].queueFamilyIndex == gfxFamily) gfxEntry = static_cast<int>(q);
    uint32_t gameGfx = gfxEntry >= 0 ? g_add.queues[gfxEntry].queueCount : 0;
    if (gfxFamily == UINT32_MAX || gameGfx + gfxQueues + computeQueues > fam[gfxFamily].queueCount) {
        Log("vkfg: no room for Streamline's queues in the graphics family");
        g_status = "not running: no room for Streamline's queues";
        return ciIn;
    }
    if (gfxQueues + computeQueues) {
        if (gfxEntry < 0) {
            VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            q.queueFamilyIndex = gfxFamily;
            g_add.queues.push_back(q);
            g_add.priorities.resize(g_add.queues.size() + 1);
            gfxEntry = static_cast<int>(g_add.queues.size() - 1);
        }
        VkDeviceQueueCreateInfo& q = g_add.queues[gfxEntry];
        std::vector<float>& p = g_add.priorities[gfxEntry];
        p.assign(q.pQueuePriorities, q.pQueuePriorities + q.queueCount);
        p.resize(gameGfx + gfxQueues + computeQueues, 1.0f);
        q.queueCount = static_cast<uint32_t>(p.size());
        q.pQueuePriorities = p.data();
    }
    g_vkInfo = sl::VulkanInfo{};
    g_vkInfo.graphicsQueueFamily = gfxFamily, g_vkInfo.graphicsQueueIndex = gameGfx;
    g_vkInfo.computeQueueFamily = gfxFamily, g_vkInfo.computeQueueIndex = gameGfx + gfxQueues;
    if (ofQueues) {
        if (ofFamily == UINT32_MAX) {
            Log("vkfg: no optical flow queue family");
        } else {
            VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            q.queueFamilyIndex = ofFamily;
            q.queueCount = ofQueues;
            g_add.queues.push_back(q);
            g_add.priorities.resize(g_add.queues.size() + 1);
            g_add.priorities[g_add.queues.size() - 1].assign(ofQueues, 1.0f);
            g_add.queues.back().pQueuePriorities = g_add.priorities[g_add.queues.size() - 1].data();
            g_vkInfo.opticalFlowQueueFamily = ofFamily, g_vkInfo.opticalFlowQueueIndex = 0, g_vkInfo.useNativeOpticalFlowMode = true;
            FeatureStruct(ci->pNext, g_add.opticalFlow, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV, "VK_NV_optical_flow", added)
                ->opticalFlow = VK_TRUE;
            AddExt("VK_KHR_format_feature_flags2");
            AddExt("VK_KHR_synchronization2");
            FeatureStruct(ci->pNext, g_add.sync2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, "VK_KHR_synchronization2", added)
                ->synchronization2 = VK_TRUE;
        }
    }
    // Extension name pointers into extStore (stable now).
    size_t s = 0;
    for (auto& e : g_add.exts)
        if (!e) e = g_add.extStore[s++].c_str();

    g_add.info = *ci;
    const void* chain = ci->pNext;
    for (auto it = added.rbegin(); it != added.rend(); ++it) {
        (*it)->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(chain));
        chain = *it;
    }
    g_add.info.pNext = chain;
    g_add.info.enabledExtensionCount = static_cast<uint32_t>(g_add.exts.size());
    g_add.info.ppEnabledExtensionNames = g_add.exts.data();
    g_add.info.queueCreateInfoCount = static_cast<uint32_t>(g_add.queues.size());
    g_add.info.pQueueCreateInfos = g_add.queues.data();
    g_deviceModified = true;
    std::string q;
    for (auto& x : g_add.queues) q += Format(" [family %u x%u]", x.queueFamilyIndex, x.queueCount);
    Log("vkfg: creating the game's device with Streamline's additions: %u extensions (%u the game's), %zu feature structs added, queues%s",
        g_add.info.enabledExtensionCount, ci->enabledExtensionCount, added.size(), q.c_str());
    return &g_add.info;
}

void VkFgAfterCreateDevice(void* device, int result) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_deviceModified || g_device) return;
    if (result != VK_SUCCESS || !device) {
        Log("vkfg: the game's device creation with Streamline's additions failed: %d", result);
        g_status = Format("not running: device creation failed (%d)", result);
        g_deviceModified = false;
        return;
    }
    g_device = static_cast<VkDevice>(device);
    g_vkInfo.device = g_device, g_vkInfo.instance = g_inst, g_vkInfo.physicalDevice = g_phys;
    sl::Result r = g_sl.setVulkanInfo(g_vkInfo);
    if (r != sl::Result::eOk) {
        Log("vkfg: slSetVulkanInfo failed: %d", static_cast<int>(r));
        g_status = Format("not running: slSetVulkanInfo failed (%d)", static_cast<int>(r));
        return;
    }
    sl::AdapterInfo adapter{};
    adapter.vkPhysicalDevice = g_phys;
    r = g_sl.isFeatureSupported(sl::kFeatureDLSS_G, adapter);
    if (r != sl::Result::eOk) {
        Log("vkfg: DLSS-G not supported on Vulkan here: %d", static_cast<int>(r));
        g_status = Format("not running: DLSS-G not supported (%d)", static_cast<int>(r));
        return;
    }
    Feature(sl::kFeatureDLSS_G, g_sl.dlssgSetOptions, "slDLSSGSetOptions");
    Feature(sl::kFeatureDLSS_G, g_sl.dlssgGetState, "slDLSSGGetState");
    Feature(sl::kFeatureReflex, g_sl.reflexSetOptions, "slReflexSetOptions");
    Feature(sl::kFeatureReflex, g_sl.reflexSleep, "slReflexSleep");
    Feature(sl::kFeatureReflex, g_sl.reflexGetState, "slReflexGetState");
    Feature(sl::kFeaturePCL, g_sl.pclSetMarker, "slPCLSetMarker");
    if (!g_sl.pclSetMarker || !g_sl.dlssgSetOptions) {
        g_status = "not running: Streamline functions missing";
        return;
    }
    sl::DLSSGOptions off{};
    off.mode = sl::DLSSGMode::eOff;
    g_sl.dlssgSetOptions(sl::ViewportHandle(0), off);
    g_ready = true;
    g_status = "Streamline set up on the game's device; waiting for its swapchain";
    g_appliedMode = -1, g_appliedReflex = -1;
    Log("vkfg: Streamline set up on the game's Vulkan device %p (graphics queue %u/%u, compute %u/%u, optical flow %u/%u)", device,
        g_vkInfo.graphicsQueueFamily, g_vkInfo.graphicsQueueIndex, g_vkInfo.computeQueueFamily, g_vkInfo.computeQueueIndex,
        g_vkInfo.opticalFlowQueueFamily, g_vkInfo.opticalFlowQueueIndex);
}

}  // namespace rd

// ---------------------------------------------------------------- the wrappers the game gets

namespace {

struct Originals {
    PFN_vkCreateWin32SurfaceKHR createSurface = nullptr;
    PFN_vkDestroySurfaceKHR destroySurface = nullptr;
    PFN_vkCreateSwapchainKHR createSwapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroySwapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR getImages = nullptr;
    PFN_vkAcquireNextImageKHR acquire = nullptr;
    PFN_vkAcquireNextImage2KHR acquire2 = nullptr;
    PFN_vkEndCommandBuffer endCmd = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkCreateRenderPass createPass = nullptr;
    PFN_vkCreateRenderPass2 createPass2 = nullptr, createPass2KHR = nullptr;
    PFN_vkCmdBeginRenderPass beginPass = nullptr;
    PFN_vkCmdBeginRenderPass2 beginPass2 = nullptr, beginPass2KHR = nullptr;
    PFN_vkQueuePresentKHR present = nullptr;
    PFN_vkDeviceWaitIdle waitIdle = nullptr;
} o;

std::map<std::string, void*> g_proxies;
std::mutex g_proxyMutex;
template <typename T>
T DeviceProxy(const char* name) {
    if (!g_ready) return nullptr;
    std::lock_guard<std::mutex> lock(g_proxyMutex);
    auto it = g_proxies.find(name);
    if (it == g_proxies.end()) {
        void* p = reinterpret_cast<void*>(g_sl.gdpa(g_device, name));
        rd::Log("vkfg: Streamline's %s: %p", name, p);
        it = g_proxies.emplace(name, p).first;
    }
    return reinterpret_cast<T>(it->second);
}
template <typename T>
T InstanceProxy(VkInstance inst, const char* name) {
    return g_slInited ? reinterpret_cast<T>(g_sl.gipa(inst, name)) : nullptr;
}

void Marker(sl::PCLMarker m) {
    if (g_token && g_sl.pclSetMarker) g_sl.pclSetMarker(m, *g_token);
}

void ApplyReflex() {
    const int want = rd::FgReflex();
    if (want == g_appliedReflex || !g_sl.reflexSetOptions) return;
    sl::ReflexOptions o{};
    o.mode = want == 1 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
    const sl::Result r = g_sl.reflexSetOptions(o);
    rd::Log("vkfg: %s -> %d", rd::FgReflexName(want), static_cast<int>(r));
    g_appliedReflex = want;
}

// Settings' mode (1-3 = 2x-4x, 4 Dynamic) limited to what the GPU can do.
int EffectiveMode(int mode) {
    if (mode == 4 && !g_dynamicSupported) return 1;
    if (mode >= 1 && mode <= 3 && static_cast<uint32_t>(mode) > g_maxFrames) return static_cast<int>(g_maxFrames);
    return mode;
}

void SetFrameGeneration(bool on) {
    if (!g_sl.dlssgSetOptions || !g_bbWidth) return;
    if (!g_capsKnown && g_sl.dlssgGetState) {
        sl::DLSSGState st{};
        if (g_sl.dlssgGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) {
            g_capsKnown = true;
            g_maxFrames = st.numFramesToGenerateMax ? st.numFramesToGenerateMax : 1;
            g_dynamicSupported = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
            rd::Log("vkfg: up to %u generated frames per rendered frame, Dynamic %s", g_maxFrames,
                    g_dynamicSupported ? "supported" : "not supported");
        }
    }
    const int mode = on ? EffectiveMode(rd::FgMode()) : 0;
    if (mode == g_appliedMode) return;
    sl::DLSSGOptions o{};
    o.mode = mode == 0 ? sl::DLSSGMode::eOff : mode == 4 ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
    o.numFramesToGenerate = mode >= 1 && mode <= 3 ? static_cast<uint32_t>(mode) : 1;
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    o.colorWidth = g_bbWidth, o.colorHeight = g_bbHeight;
    o.colorBufferFormat = g_bbFormat;
    const sl::Result r = g_sl.dlssgSetOptions(sl::ViewportHandle(0), o);
    static int switches = 0;
    if (r != sl::Result::eOk) rd::Log("vkfg: slDLSSGSetOptions(%s) failed: %d", rd::FgModeName(mode), static_cast<int>(r));
    else if (switches++ < 40)
        rd::Log("vkfg: frame generation %s (swapchain %ux%u format %u)", mode == 0 ? "paused" : rd::FgModeName(mode), g_bbWidth, g_bbHeight,
                g_bbFormat);
    g_appliedMode = mode;
    g_fgOn = mode != 0;
    g_status = mode == 0 ? "running through Streamline; frame generation paused (no inputs: menu or loading)"
                         : std::string("frame generation ") + rd::FgModeName(mode);
}

// Streamline's vkCreateWin32SurfaceKHR goes through its instance table, which is only set once
// slSetVulkanInfo has run (after the game's device): called earlier it crashes. So the game's surfaces
// are made as usual and remembered; at the game's swapchain, Streamline makes a second surface for
// the same window (that is how it learns the window) and the swapchain is made on that one.
struct GameSurface {
    VkInstance inst;
    VkWin32SurfaceCreateInfoKHR ci;
    VkSurfaceKHR sl = VK_NULL_HANDLE;  // Streamline's surface for the same window
};
std::map<VkSurfaceKHR, GameSurface> g_gameSurfaces;

VKAPI_ATTR VkResult VKAPI_CALL W_CreateSurface(VkInstance inst, const VkWin32SurfaceCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                               VkSurfaceKHR* out) {
    const VkResult r = o.createSurface(inst, ci, a, out);
    if (r == VK_SUCCESS && ci && out) {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        GameSurface g{inst, *ci};
        g.ci.pNext = nullptr;
        g_gameSurfaces[*out] = g;
        rd::Log("vkfg: the game made window surface %p (instance %p, window %p)", reinterpret_cast<void*>(*out), inst, ci->hwnd);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL W_DestroySurface(VkInstance inst, VkSurfaceKHR s, const VkAllocationCallbacks* a) {
    VkSurfaceKHR sl = VK_NULL_HANDLE;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        auto it = g_gameSurfaces.find(s);
        if (it != g_gameSurfaces.end()) sl = it->second.sl, g_gameSurfaces.erase(it);
    }
    if (sl)
        if (auto p = InstanceProxy<PFN_vkDestroySurfaceKHR>(inst, "vkDestroySurfaceKHR")) p(inst, sl, nullptr);
    o.destroySurface(inst, s, a);
}
VKAPI_ATTR VkResult VKAPI_CALL W_CreateSwapchain(VkDevice dev, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                                 VkSwapchainKHR* out) {
    if (dev == g_device && ci)
        if (auto p = DeviceProxy<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")) {
            VkSurfaceKHR sl = VK_NULL_HANDLE;
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                auto it = g_gameSurfaces.find(ci->surface);
                if (it == g_gameSurfaces.end()) {
                    rd::Log("vkfg: swapchain on a surface the game didn't make through its own calls: made without Streamline");
                } else if (it->second.inst != g_inst) {
                    rd::Log("vkfg: swapchain on a surface of another instance (%p, Streamline has %p): made without Streamline", it->second.inst, g_inst);
                } else {
                    if (!it->second.sl) {
                        auto cs = InstanceProxy<PFN_vkCreateWin32SurfaceKHR>(g_inst, "vkCreateWin32SurfaceKHR");
                        const VkResult r = cs ? cs(g_inst, &it->second.ci, nullptr, &it->second.sl) : VK_ERROR_INITIALIZATION_FAILED;
                        rd::Log("vkfg: Streamline's surface for window %p -> %d", it->second.ci.hwnd, r);
                        if (r != VK_SUCCESS) it->second.sl = VK_NULL_HANDLE;
                    }
                    sl = it->second.sl;
                }
            }
            if (sl) {
                VkSwapchainCreateInfoKHR c = *ci;
                c.surface = sl;
                const VkResult r = p(dev, &c, a, out);
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                rd::Log("vkfg: swapchain %p: %ux%u format %d, %u images, old swapchain %p, present mode %d, created through Streamline -> %d",
                        r == VK_SUCCESS ? reinterpret_cast<void*>(*out) : nullptr, ci->imageExtent.width, ci->imageExtent.height,
                        ci->imageFormat, ci->minImageCount, reinterpret_cast<void*>(ci->oldSwapchain), ci->presentMode, r);
                if (r == VK_SUCCESS) {
                    g_swapchains.insert(*out);
                    g_bbWidth = ci->imageExtent.width, g_bbHeight = ci->imageExtent.height, g_bbFormat = ci->imageFormat;
                    g_appliedMode = -1;
                    g_status = "running through Streamline";
                    return r;
                }
                g_status = rd::Format("not running: Streamline couldn't create the swapchain (%d)", r);
            } else {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_status = "not running: no Streamline surface for the game's window";
            }
        }
    return o.createSwapchain(dev, ci, a, out);
}
bool Ours(VkSwapchainKHR sc) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_swapchains.count(sc) > 0;
}
VKAPI_ATTR void VKAPI_CALL W_DestroySwapchain(VkDevice dev, VkSwapchainKHR sc, const VkAllocationCallbacks* a) {
    bool ours;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        ours = g_swapchains.erase(sc) > 0;
    }
    if (ours && dev == g_device)
        if (auto p = DeviceProxy<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")) return p(dev, sc, a);
    o.destroySwapchain(dev, sc, a);
}
VKAPI_ATTR VkResult VKAPI_CALL W_GetImages(VkDevice dev, VkSwapchainKHR sc, uint32_t* n, VkImage* images) {
    if (dev == g_device && Ours(sc))
        if (auto p = DeviceProxy<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR")) {
            const uint32_t asked = n ? *n : 0;
            const VkResult r = p(dev, sc, n, images);
            std::string list;
            if (images && n)
                for (uint32_t i = 0; i < *n && i < 8; ++i) list += rd::Format(" %p", reinterpret_cast<void*>(images[i]));
            rd::Log("vkfg: swapchain %p images: %s, room for %u -> %u images%s; result %d", reinterpret_cast<void*>(sc),
                    images ? "filled" : "count", asked, n ? *n : 0, list.c_str(), r);
            return r;
        }
    return o.getImages(dev, sc, n, images);
}
VKAPI_ATTR VkResult VKAPI_CALL W_Acquire(VkDevice dev, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index) {
    if (dev == g_device && Ours(sc))
        if (auto p = DeviceProxy<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")) {
            return p(dev, sc, timeout, sem, fence, index);
        }
    return o.acquire(dev, sc, timeout, sem, fence, index);
}
// The game acquires with vkAcquireNextImage2KHR, which Streamline doesn't intercept: on its swapchains
// it goes to Streamline's vkAcquireNextImageKHR (the real swapchain has more images than the game's).
VKAPI_ATTR VkResult VKAPI_CALL W_Acquire2(VkDevice dev, const VkAcquireNextImageInfoKHR* info, uint32_t* index) {
    if (dev == g_device && info && Ours(info->swapchain))
        if (auto p = DeviceProxy<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")) {
            return p(dev, info->swapchain, info->timeout, info->semaphore, info->fence, index);
        }
    return o.acquire2(dev, info, index);
}
// The game ends the command buffer it drew the finished scene in (the HUD comes in another one):
// the HUD-less frame is handed over here, after its render pass.
VKAPI_ATTR VkResult VKAPI_CALL W_EndCommandBuffer(VkCommandBuffer cmd) {
    if (const uint64_t view = rd::VkProbeTakeHud(reinterpret_cast<uint64_t>(cmd))) rd::VkFgOnHudless(reinterpret_cast<uint64_t>(cmd), view);
    return o.endCmd(cmd);
}
// The game destroying a depth image: the view made of it goes too.
VKAPI_ATTR void VKAPI_CALL W_DestroyImage(VkDevice dev, VkImage img, const VkAllocationCallbacks* a) {
    if (dev == g_device && img) {
        VkImageView v = VK_NULL_HANDLE;
        {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            auto it = g_depthViews.find(img);
            if (it != g_depthViews.end()) v = it->second.view, g_depthViews.erase(it);
        }
        if (v)
            if (auto d = DeviceProxy<PFN_vkDestroyImageView>("vkDestroyImageView")) d(dev, v, nullptr);
    }
    o.destroyImage(dev, img, a);
}

void RecordPass(VkRenderPass pass, VkImageLayout layout) {
    std::lock_guard<std::mutex> lock(g_passMutex);
    g_passLayout[pass] = layout;
}
VKAPI_ATTR VkResult VKAPI_CALL W_CreatePass(VkDevice dev, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* out) {
    const VkResult r = o.createPass(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out && ci->subpassCount && ci->pSubpasses) {
        const VkSubpassDescription& sp = ci->pSubpasses[ci->subpassCount - 1];
        if (sp.colorAttachmentCount && sp.pColorAttachments && sp.pColorAttachments[0].attachment < ci->attachmentCount)
            RecordPass(*out, ci->pAttachments[sp.pColorAttachments[0].attachment].finalLayout);
    }
    return r;
}
VkResult CreatePass2(PFN_vkCreateRenderPass2 fn, VkDevice dev, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a,
                     VkRenderPass* out) {
    const VkResult r = fn(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out && ci->subpassCount && ci->pSubpasses) {
        const VkSubpassDescription2& sp = ci->pSubpasses[ci->subpassCount - 1];
        if (sp.colorAttachmentCount && sp.pColorAttachments && sp.pColorAttachments[0].attachment < ci->attachmentCount)
            RecordPass(*out, ci->pAttachments[sp.pColorAttachments[0].attachment].finalLayout);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL W_CreatePass2(VkDevice dev, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out) {
    return CreatePass2(o.createPass2, dev, ci, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL W_CreatePass2KHR(VkDevice dev, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a,
                                                VkRenderPass* out) {
    return CreatePass2(o.createPass2KHR, dev, ci, a, out);
}
// The render pass is noted after the call: a HUD-less frame handed over as this one begins (vkprobe.cpp,
// from ReShade's begin_render_pass event inside the call) still sees the previous one.
void NotePass(VkCommandBuffer cmd, VkRenderPass pass) {
    std::lock_guard<std::mutex> lock(g_passMutex);
    g_cmdPass[cmd] = pass;
}
VKAPI_ATTR void VKAPI_CALL W_BeginPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* bi, VkSubpassContents c) {
    o.beginPass(cmd, bi, c);
    if (bi) NotePass(cmd, bi->renderPass);
}
VKAPI_ATTR void VKAPI_CALL W_BeginPass2(VkCommandBuffer cmd, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sb) {
    o.beginPass2(cmd, bi, sb);
    if (bi) NotePass(cmd, bi->renderPass);
}
VKAPI_ATTR void VKAPI_CALL W_BeginPass2KHR(VkCommandBuffer cmd, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sb) {
    o.beginPass2KHR(cmd, bi, sb);
    if (bi) NotePass(cmd, bi->renderPass);
}

VKAPI_ATTR VkResult VKAPI_CALL W_WaitIdle(VkDevice dev) {
    if (dev == g_device)
        if (auto p = DeviceProxy<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")) return p(dev);
    return o.waitIdle(dev);
}

VKAPI_ATTR VkResult VKAPI_CALL W_Present(VkQueue queue, const VkPresentInfoKHR* info) {
    bool ours = false;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        ours = g_ready && info && info->swapchainCount == 1 && g_swapchains.count(info->pSwapchains[0]);
        if (ours) {
            ++g_presents;
            Marker(sl::PCLMarker::eRenderSubmitEnd);
            ApplyReflex();
            SetFrameGeneration(rd::FgMode() != 0 && g_tagged > 0 && rd::FgInputsSteady(g_inputs.Has(g_frame)));
            if (g_tagged > 0 && g_presents % 6000 == 0) {
                std::string why;
                for (const auto& [w, n] : g_tagWhy) why += rd::Format("; %s %u", w.c_str(), n);
                why += rd::Format("; HUD-less frames %llu", static_cast<unsigned long long>(g_hudTagged));
                for (const auto& [w, n] : g_hudWhy) why += rd::Format("; HUD-less: %s %u", w.c_str(), n);
                rd::Log("vkfg: %llu presents, %llu sets of inputs%s", static_cast<unsigned long long>(g_presents),
                        static_cast<unsigned long long>(g_tagged), why.c_str());
            }
            if (g_sl.dlssgGetState && g_presents % 300 == 1) {
                sl::DLSSGState st{};
                if (g_sl.dlssgGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk &&
                    (st.status != g_state.status || st.numFramesToGenerateMax != g_state.numFramesToGenerateMax || g_presents == 1)) {
                    sl::ReflexState rs{};
                    const bool reflex = g_sl.reflexGetState && g_sl.reflexGetState(rs) == sl::Result::eOk;
                    rd::Log("vkfg: present #%llu: DLSS-G status 0x%x, max generated %u, frames presented %u; Reflex low latency %s",
                            static_cast<unsigned long long>(g_presents), static_cast<unsigned>(st.status), st.numFramesToGenerateMax,
                            st.numFramesActuallyPresented, !reflex ? "unknown" : rs.lowLatencyAvailable ? "available" : "NOT available");
                    g_state = st;
                }
            }
            Marker(sl::PCLMarker::ePresentStart);
        }
    }
    VkResult r;
    if (ours) {
        auto p = DeviceProxy<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
        r = p ? p(queue, info) : o.present(queue, info);
    } else {
        r = o.present(queue, info);
    }
    if (!ours) return r;
    sl::FrameToken* token = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        Marker(sl::PCLMarker::ePresentEnd);
        const uint32_t next = g_frame + 1;
        if (g_sl.getNewFrameToken(token, &next) != sl::Result::eOk || !token) return r;
        g_token = token, g_frame = next;
    }
    if (g_sl.reflexSleep) g_sl.reflexSleep(*token);
    g_sl.pclSetMarker(sl::PCLMarker::eSimulationStart, *token);
    g_sl.pclSetMarker(sl::PCLMarker::eSimulationEnd, *token);
    g_sl.pclSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);
    return r;
}

}  // namespace

namespace rd {

bool VkFgWantsCamera() { return g_ready && g_bbWidth && FgMode() != 0; }
bool VkFgWantsHudless() { return g_ready && g_bbWidth && FgMode() != 0 && FgHudless() && g_tagged > 0; }

// Steady HUD: the back buffer right after the game drew the finished scene into it, before the HUD
// (vkprobe.cpp finds that point). Streamline copies it there (eOnlyValidNow), for the frame the
// last DLSS inputs went to.
void VkFgOnHudless(uint64_t cmd, uint64_t viewHandle) {
    reshade::api::device* dev = VkProbeDevice();
    if (!dev) return;
    const reshade::api::resource res = dev->get_resource_from_view(reshade::api::resource_view{viewHandle});
    if (!res.handle) return;
    const reshade::api::resource_desc d = dev->get_resource_desc(res);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready || !g_bbWidth || !FgHudless() || g_inputs.last == UINT32_MAX) return;
    if (d.texture.width != g_bbWidth || d.texture.height != g_bbHeight) {
        static int logged = 0;
        if (logged++ < 3) Log("vkfg: the scene draw went to a %ux%u target, not the %ux%u back buffer: no HUD-less frame", d.texture.width,
                              d.texture.height, g_bbWidth, g_bbHeight);
        return;
    }
    uint32_t frame = g_inputs.last;
    if (frame != g_frame && frame != g_frame + 1) return void(++g_hudWhy["inputs' frame already presented"]);
    if (g_hudFrames.Has(frame)) return void(++g_hudWhy["second scene draw in a frame"]);
    sl::FrameToken* token = g_token;
    if (frame != g_frame && (g_sl.getNewFrameToken(token, &frame) != sl::Result::eOk || !token)) return void(++g_hudWhy["no frame token"]);
    // The back buffer is in the final layout of the render pass the scene was drawn in.
    VkImageLayout layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock2(g_passMutex);
        auto c = g_cmdPass.find(reinterpret_cast<VkCommandBuffer>(cmd));
        if (c != g_cmdPass.end()) {
            auto l = g_passLayout.find(c->second);
            if (l != g_passLayout.end()) layout = l->second, known = true;
        }
    }
    static bool layoutLogged = false;
    if (!layoutLogged) {
        layoutLogged = true;
        Log("vkfg: the scene's render pass leaves the back buffer in layout %d%s", static_cast<int>(layout),
            known ? "" : " (render pass not seen: assumed colour attachment)");
    }
    sl::Resource hud(sl::ResourceType::eTex2d, reinterpret_cast<void*>(res.handle), nullptr, reinterpret_cast<void*>(viewHandle), layout);
    hud.width = g_bbWidth, hud.height = g_bbHeight, hud.nativeFormat = g_bbFormat;
    hud.mipLevels = 1, hud.arrayLayers = 1, hud.flags = 0;
    hud.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const sl::Extent extent{0, 0, g_bbWidth, g_bbHeight};
    const sl::ResourceTag tag(&hud, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eOnlyValidNow, &extent);
    const sl::Result r = g_sl.setTagForFrame(*token, sl::ViewportHandle(0), &tag, 1, reinterpret_cast<sl::CommandBuffer*>(cmd));
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("vkfg: slSetTagForFrame(HUD-less) failed: %d", static_cast<int>(r));
        return void(++g_hudWhy["slSetTagForFrame failed"]);
    }
    g_hudFrames.Set(frame);
    if (++g_hudTagged == 1) Log("vkfg: first HUD-less frame tagged (back buffer image %p, frame %u)", reinterpret_cast<void*>(res.handle), frame);
}

// The NGX Vulkan resource the game passes (NVSDK_NGX_Resource_VK).
struct NgxResVk {
    uint64_t view, image;
    uint32_t aspect, baseMip, mips, baseLayer, layers;
    uint32_t format, w, h;
    uint32_t type;
    bool rw;
};

// Right after the game's DLSS call, on its command buffer: the camera constants and the depth and
// motion vectors for this frame. Streamline copies the two images there (eOnlyValidNow): the game
// reuses them for the next frame before this one is presented.
void VkFgOnDlss(void* cmd, const void* depthIn, const void* motionIn, uint32_t rw, uint32_t rh, float jx, float jy, bool reset) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready || !g_bbWidth || FgMode() == 0 || !g_token) return;
    const auto* depth = static_cast<const NgxResVk*>(depthIn);
    const auto* motion = static_cast<const NgxResVk*>(motionIn);
    if (!depth || !motion || depth->type != 0 || motion->type != 0 || !rw || !rh) return void(++g_tagWhy["no depth or motion"]);
    sl::Constants c{};
    const char* why = nullptr;
    if (!ConstantsForDlss(jx, jy, rw, rh, reset, c, &why)) return void(++g_tagWhy[why]);
    // The frame these inputs are for: the next Present's, or the one after it when that one has its inputs.
    uint32_t frame = g_frame;
    if (g_inputs.Has(frame)) frame = g_frame + 1;
    if (g_inputs.Has(frame)) return void(++g_tagWhy["third set before a Present, skipped"]);
    if (frame != g_frame) ++g_tagWhy["(given to the next frame)"];
    sl::FrameToken* token = g_token;
    if (frame != g_frame && (g_sl.getNewFrameToken(token, &frame) != sl::Result::eOk || !token)) return void(++g_tagWhy["no frame token"]);
    sl::Result r = g_sl.setConstants(c, *token, sl::ViewportHandle(0));
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("vkfg: slSetConstants failed: %d", static_cast<int>(r));
        return;
    }
    // A depth-only view of the game's depth/stencil image.
    const VkImage depthImage = reinterpret_cast<VkImage>(depth->image);
    DepthView& entry = g_depthViews[depthImage];
    if (entry.view && (entry.format != depth->format || entry.w != depth->w || entry.h != depth->h)) {
        // A new image under a handle we didn't see destroyed: the old view is left (it may still be in use).
        Log("vkfg: the game's depth image %p changed (format %u %ux%u): new view", reinterpret_cast<void*>(depthImage), depth->format, depth->w,
            depth->h);
        entry = DepthView{};
    }
    VkImageView& dv = entry.view;
    if (!dv) {
        entry.format = depth->format, entry.w = depth->w, entry.h = depth->h;
        static auto create = reinterpret_cast<PFN_vkCreateImageView>(g_sl.gdpa(g_device, "vkCreateImageView"));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = depthImage;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = static_cast<VkFormat>(depth->format);
        vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        const VkResult vr = create ? create(g_device, &vi, nullptr, &dv) : VK_ERROR_INITIALIZATION_FAILED;
        Log("vkfg: depth-only view of the game's depth image %p (format %u, %ux%u) -> %d", reinterpret_cast<void*>(depthImage), depth->format,
            depth->w, depth->h, vr);
        if (vr != VK_SUCCESS) dv = VK_NULL_HANDLE;
    }
    if (!dv) return void(++g_tagWhy["depth view"]);
    sl::Resource depthRes(sl::ResourceType::eTex2d, reinterpret_cast<void*>(depth->image), nullptr, reinterpret_cast<void*>(dv),
                          VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    depthRes.width = depth->w, depthRes.height = depth->h, depthRes.nativeFormat = depth->format;
    depthRes.mipLevels = 1, depthRes.arrayLayers = 1, depthRes.flags = 0;
    depthRes.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    sl::Resource motionRes(sl::ResourceType::eTex2d, reinterpret_cast<void*>(motion->image), nullptr, reinterpret_cast<void*>(motion->view),
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    motionRes.width = motion->w, motionRes.height = motion->h, motionRes.nativeFormat = motion->format;
    motionRes.mipLevels = 1, motionRes.arrayLayers = 1, motionRes.flags = 0;
    motionRes.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const sl::Extent extent{0, 0, rw, rh};
    const sl::Extent bbExtent{0, 0, g_bbWidth, g_bbHeight};
    const sl::ResourceTag tags[3] = {
        sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &extent),
        sl::ResourceTag(&motionRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &extent),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &bbExtent)};
    r = g_sl.setTagForFrame(*token, sl::ViewportHandle(0), tags, 3, static_cast<sl::CommandBuffer*>(cmd));
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("vkfg: slSetTagForFrame failed: %d", static_cast<int>(r));
        return void(++g_tagWhy["slSetTagForFrame failed"]);
    }
    g_inputs.Set(frame);
    if (++g_tagged == 1)
        Log("vkfg: first frame tagged (render %ux%u, depth format %u, motion format %u, frame %u, presents %llu)", rw, rh, depth->format,
            motion->format, frame, static_cast<unsigned long long>(g_presents));
}

// The game's device is Vulkan 1.1 when its instance was made before this add-on loaded: Vulkan 1.3
// core names (vkCreatePrivateDataSlot, vkCmdPipelineBarrier2, ...) give nothing there. Streamline
// asks for those, so it gets the extension's function (same signature) when the extension is on.
void* VkFgCoreFallback(const char* name, void* fn, void* ret, void* (*lookup)(void* h, const char* n), void* handle) {
    if (fn || !name || !lookup || g_mode == 0 || FromExe(ret) || strncmp(name, "vk", 2) != 0) return fn;
    const size_t n = strlen(name);
    if (n > 3 && (strcmp(name + n - 3, "KHR") == 0 || strcmp(name + n - 3, "EXT") == 0)) return fn;
    for (const char* suffix : {"KHR", "EXT"}) {
        const std::string alt = std::string(name) + suffix;
        if (void* f = lookup(handle, alt.c_str())) {
            static std::set<std::string> logged;
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            if (logged.insert(name).second) Log("vkfg: %s isn't on the game's Vulkan 1.1 device: Streamline gets %s", name, alt.c_str());
            return f;
        }
    }
    return fn;
}

// vkGetInstanceProcAddr / vkGetDeviceProcAddr handing out <fn> for <name> to the code at <ret>: the
// game (RDR2.exe) gets wrappers for the functions Streamline intercepts.
void* VkFgWrap(const char* name, void* fn, void* ret) {
    if (!fn || !name || g_mode == 0 || !FromExe(ret)) return fn;
    struct Entry {
        const char* name;
        void** original;
        void* wrapper;
    };
    static const Entry kEntries[] = {
        {"vkCreateWin32SurfaceKHR", reinterpret_cast<void**>(&o.createSurface), reinterpret_cast<void*>(&W_CreateSurface)},
        {"vkDestroySurfaceKHR", reinterpret_cast<void**>(&o.destroySurface), reinterpret_cast<void*>(&W_DestroySurface)},
        {"vkCreateSwapchainKHR", reinterpret_cast<void**>(&o.createSwapchain), reinterpret_cast<void*>(&W_CreateSwapchain)},
        {"vkDestroySwapchainKHR", reinterpret_cast<void**>(&o.destroySwapchain), reinterpret_cast<void*>(&W_DestroySwapchain)},
        {"vkGetSwapchainImagesKHR", reinterpret_cast<void**>(&o.getImages), reinterpret_cast<void*>(&W_GetImages)},
        {"vkAcquireNextImageKHR", reinterpret_cast<void**>(&o.acquire), reinterpret_cast<void*>(&W_Acquire)},
        {"vkAcquireNextImage2KHR", reinterpret_cast<void**>(&o.acquire2), reinterpret_cast<void*>(&W_Acquire2)},
        {"vkEndCommandBuffer", reinterpret_cast<void**>(&o.endCmd), reinterpret_cast<void*>(&W_EndCommandBuffer)},
        {"vkDestroyImage", reinterpret_cast<void**>(&o.destroyImage), reinterpret_cast<void*>(&W_DestroyImage)},
        {"vkCreateRenderPass", reinterpret_cast<void**>(&o.createPass), reinterpret_cast<void*>(&W_CreatePass)},
        {"vkCreateRenderPass2", reinterpret_cast<void**>(&o.createPass2), reinterpret_cast<void*>(&W_CreatePass2)},
        {"vkCreateRenderPass2KHR", reinterpret_cast<void**>(&o.createPass2KHR), reinterpret_cast<void*>(&W_CreatePass2KHR)},
        {"vkCmdBeginRenderPass", reinterpret_cast<void**>(&o.beginPass), reinterpret_cast<void*>(&W_BeginPass)},
        {"vkCmdBeginRenderPass2", reinterpret_cast<void**>(&o.beginPass2), reinterpret_cast<void*>(&W_BeginPass2)},
        {"vkCmdBeginRenderPass2KHR", reinterpret_cast<void**>(&o.beginPass2KHR), reinterpret_cast<void*>(&W_BeginPass2KHR)},
        {"vkQueuePresentKHR", reinterpret_cast<void**>(&o.present), reinterpret_cast<void*>(&W_Present)},
        {"vkDeviceWaitIdle", reinterpret_cast<void**>(&o.waitIdle), reinterpret_cast<void*>(&W_WaitIdle)},
    };
    for (const Entry& e : kEntries) {
        if (strcmp(name, e.name) != 0) continue;
        if (fn == e.wrapper) return fn;
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (!*e.original) {
            *e.original = fn;
            Log("vkfg: the game gets %s through Streamline", name);
        } else if (*e.original != fn) {
            Log("vkfg: %s asked again with a different function (%p, first %p): not wrapped", name, fn, *e.original);
            return fn;
        }
        return e.wrapper;
    }
    return fn;
}

}  // namespace rd
