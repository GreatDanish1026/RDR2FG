// Shared between main.cpp (log, frame capture, overlay) and ngx.cpp (hooks on the NGX calls the
// game makes for its own DLSS).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace reshade::api {
struct device;
struct command_list;
}  // namespace reshade::api

namespace rd {

void Log(const char* fmt, ...);
std::string Format(const char* fmt, ...);
const std::wstring& ExeDir();

// "#xxxxx tex WxH format" for a resource handle (the ID3D12Resource pointer on D3D12): the same text
// the frame capture uses, so the log and the capture can be matched.
std::string Describe(reshade::api::device* dev, uint64_t resource);

// Frame capture: whether it is recording, and a line for the command list being recorded on this
// thread (ngx.cpp marks where the game's DLSS call sits among the commands).
bool CaptureRecording();
void CaptureNote(reshade::api::command_list* cl, const std::string& line);
void CaptureFrameNote(const std::string& line);  // straight into the frame, between lists

// ngx.cpp
void InstallNgxHooks();         // add-on load: watches for _nvngx.dll (the driver's NGX)
void OnDeviceForNgx(reshade::api::device* dev);  // first D3D12 device: optional hooks in the exe
void RemoveNgxHooks();
// Called from main.cpp's events with the command list being recorded: when the game's DLSS call is
// running on this thread, writes the pending marker into the capture first. Returns whether the
// event comes from inside NGX (its own dispatches).
bool NgxEventOnThisThread(reshade::api::command_list* cl);
void DrawNgxStatus();
std::string NgxHeadline();
// The last DLSS jitter, in pixels, and render size: the frame capture looks for them in constant
// buffers (the camera's projection matrix carries the jitter).
bool NgxLastJitter(float* x, float* y, uint32_t* w, uint32_t* h);
struct Jitter {
    uint64_t call;
    float x, y;
    uint32_t w, h;
};
std::vector<Jitter> NgxRecentJitters();  // the last 8 DLSS calls' jitter

}  // namespace rd
