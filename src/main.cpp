// RDR2FG: a ReShade add-on that adds DLSS Frame Generation to Red Dead Redemption 2 (RAGE, DirectX 12)
// on top of the game's own DLSS.
//
// ngx.cpp hooks the NGX calls the game makes for its DLSS and hands framegen.cpp the depth, motion
// vectors and jitter of each call; framegen.cpp runs NVIDIA Streamline's DLSS-G (proxy swapchain,
// Reflex, camera constants read from the game's camera buffer, HUD-less frames). This file is the
// log (RDR2FG.log next to RDR2.exe), the upload-buffer tracking the camera reader relies on, and the
// overlay. How the game was taken apart: docs/FINDINGS.md.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

#include "common.hpp"
#include "version.h"
#include "../third_party/reshade/utils/descriptor_tracking.hpp"

extern "C" __declspec(dllexport) const char* NAME = RD_PRODUCT;
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "DLSS Frame Generation for " RD_GAME ", on top of the game's own DLSS.";

namespace {

using namespace reshade::api;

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

void OpenLog() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    g_exeDir.assign(path, n);
    g_exeDir.resize(g_exeDir.find_last_of(L"\\/") + 1);
    // ReShade loads add-ons again for each device the game creates at start: the same process appends.
    wchar_t pid[32] = {}, mine[32] = {};
    swprintf(mine, 32, L"%lu", GetCurrentProcessId());
    const bool again = GetEnvironmentVariableW(L"RDR2FG_LOG_PID", pid, 32) && wcscmp(pid, mine) == 0;
    SetEnvironmentVariableW(L"RDR2FG_LOG_PID", mine);
    g_log = _wfopen((g_exeDir + L"RDR2FG.log").c_str(), again ? L"a" : L"w");
    if (!again) rd::Log(RD_PRODUCT " " RD_VERSION " loaded");
}

// ---------------------------------------------------------------- upload buffers

// Upload-heap buffers alive now: descriptor tables keep descriptors of freed buffers, and reading a
// freed one would crash, so the camera and encode-constant readers only map these.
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

// ---------------------------------------------------------------- command list events

// While the game's DLSS call runs, NGX records into the game's command list through ReShade: these
// events tell ngx.cpp ReShade's handle of that list.
void OnBarrier(command_list* cl, uint32_t, const resource*, const resource_usage*, const resource_usage*) { rd::NgxSeeList(cl); }

bool OnDispatch(command_list* cl, uint32_t, uint32_t, uint32_t) {
    rd::NgxSeeList(cl);
    return false;
}

// ---------------------------------------------------------------- overlay

void DrawOverlay(effect_runtime*) {
    ImGui::TextDisabled(RD_PRODUCT " " RD_VERSION);
    bool warn = false;
    const std::string fg = rd::FrameGenHeadline(&warn);
    if (warn) ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "%s", fg.c_str());
    else ImGui::TextUnformatted(fg.c_str());
    ImGui::TextUnformatted(rd::NgxHeadline().c_str());
    if (rd::VkProbeOn()) {
        ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f), "%s", rd::VkFgStatus().c_str());
        ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f), "%s", rd::VkProbeStatus().c_str());
        if (ImGui::Button("Capture a frame (Vulkan probe)")) rd::VkProbeArm();
    }
    ImGui::Spacing();
    rd::DrawFrameGenSettings();
    ImGui::Spacing();
    if (ImGui::CollapsingHeader("Status")) rd::DrawFrameGenStatus();
    if (ImGui::CollapsingHeader("Game DLSS")) rd::DrawNgxStatus();
    ImGui::TextDisabled("Log: RDR2FG.log next to RDR2.exe");
}

}  // namespace

namespace rd {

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

// Copies <size> bytes at <offset> of an upload buffer, holding the lock destroy_resource takes, so the
// buffer can't be freed between the check and the read.
bool ReadUpload(device* dev, uint64_t buffer, uint64_t offset, size_t size, void* out) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    if (!g_liveUpload.count(buffer)) return false;
    const resource r{buffer};
    const resource_desc d = dev->get_resource_desc(r);
    if (d.type != resource_type::buffer || offset + size > d.buffer.size) return false;
    void* data = nullptr;
    if (!dev->map_buffer_region(r, offset, size, map_access::read_only, &data) || !data) return false;
    memcpy(out, data, size);
    dev->unmap_buffer_region(r);
    return true;
}

}  // namespace rd

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            if (!reshade::register_addon(module)) return FALSE;
            g_loadTick = GetTickCount64();
            OpenLog();
            rd::RegisterVkProbe();  // needs MinHook: initialised here, InstallNgxHooks tolerates it
            rd::InstallNgxHooks();
            descriptor_tracking::register_events();
            reshade::register_event<reshade::addon_event::init_resource>(&OnInitResource);
            reshade::register_event<reshade::addon_event::destroy_resource>(&OnDestroyResource);
            reshade::register_event<reshade::addon_event::barrier>(&OnBarrier);
            reshade::register_event<reshade::addon_event::dispatch>(&OnDispatch);
            rd::RegisterFrameGen();
            reshade::register_overlay(RD_PRODUCT, &DrawOverlay);
            break;
        case DLL_PROCESS_DETACH:
            rd::UnregisterFrameGen();
            rd::UnregisterVkProbe();
            rd::RemoveNgxHooks();
            descriptor_tracking::unregister_events();
            reshade::unregister_addon(module);
            if (g_log) fclose(g_log);
            break;
    }
    return TRUE;
}
