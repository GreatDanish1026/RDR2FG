// Shared between main.cpp (log, upload-buffer tracking, overlay), ngx.cpp (hooks on the NGX calls the
// game makes for its own DLSS) and framegen.cpp (DLSS Frame Generation through Streamline).
#pragma once

#include <cstdint>
#include <string>

struct ID3D12Resource;
namespace sl {
struct Constants;
}

namespace reshade::api {
struct command_list;
struct device;
}  // namespace reshade::api

namespace rd {

// main.cpp
void Log(const char* fmt, ...);
std::string Format(const char* fmt, ...);
const std::wstring& ExeDir();
// Reads <size> bytes of an upload-heap buffer if it is alive (never one being freed meanwhile).
bool ReadUpload(reshade::api::device* dev, uint64_t buffer, uint64_t offset, size_t size, void* out);

// vkprobe.cpp (vulkan branch): records the game on Vulkan
void RegisterVkProbe();  // before InstallNgxHooks: reads the game's API setting
void UnregisterVkProbe();
bool VkProbeOn();  // the game is on Vulkan
bool VkCaptureOn();  // and the development frame capture is on (ReShade.ini VulkanCapture=1)
void VkProbeArm();  // capture the next frame
std::string VkProbeStatus();
void VkProbeDlss(void* cmd, const std::string& summary);  // the game's DLSS call on Vulkan

// vkfg.cpp (Streamline on Vulkan)
bool SignedByNvidia(const wchar_t* path);  // framegen.cpp (sl_security.h defines non-inline functions)
void VkFgRegister();
int FgMode();  // 0 off, 1-3 = 2x-4x, 4 Dynamic
int FgReflex();
const char* FgModeName(int mode);
const char* FgReflexName(int reflex);
void CameraSeen(const float* d);
bool ConstantsForDlss(float jx, float jy, uint32_t rw, uint32_t rh, bool reset, sl::Constants& c, const char** why);
bool FgInputsSteady(bool has);
bool VkFgWantsCamera();
bool VkFgWantsHudless();
void VkFgOnHudless(uint64_t cmd, uint64_t view);
uint64_t VkProbeTakeHud(uint64_t cmd);  // the back buffer view the scene was drawn into on <cmd>, if not yet handed over
reshade::api::device* VkProbeDevice();
bool FgHudless();  // the Steady HUD setting
void VkFgOnDlss(void* cmd, const void* depth, const void* motion, uint32_t rw, uint32_t rh, float jx, float jy, bool reset);
void PinAndLogCrashes();  // framegen.cpp
std::string VkFgStatus();
void VkFgOnInstance(void* instance, void* ret);
void VkFgOnCreateInstance(void* instance, void* ret);
const void* VkFgBeforeCreateDevice(void* phys, const void* createInfo);
void VkFgAfterCreateDevice(void* device, int result);
void* VkFgWrap(const char* name, void* fn, void* ret);
void* VkFgCoreFallback(const char* name, void* fn, void* ret, void* (*lookup)(void* h, const char* n), void* handle);

// ngx.cpp
void InstallNgxHooks();  // add-on load: watches for _nvngx.dll (the driver's NGX)
void RemoveNgxHooks();
// From ReShade's command list events: while the game's DLSS call runs on this thread, remembers the
// command list it records into (the game passes ReShade's proxy to NGX, not ReShade's handle).
void NgxSeeList(reshade::api::command_list* cl);
void DrawNgxStatus();
std::string NgxHeadline();

// framegen.cpp
void RegisterFrameGen();
void UnregisterFrameGen();
// Right after the game's DLSS call: its depth and motion vectors, render size, jitter (pixels).
void FrameGenOnDlss(reshade::api::command_list* cl, ID3D12Resource* depth, ID3D12Resource* motion, uint32_t rw, uint32_t rh,
                    float jx, float jy, bool reset);
std::string FrameGenHeadline(bool* warn);
bool IsCameraBlock(const float* d);  // 512 bytes shaped like the game's camera block
void DrawFrameGenSettings();
void DrawFrameGenStatus();

}  // namespace rd
