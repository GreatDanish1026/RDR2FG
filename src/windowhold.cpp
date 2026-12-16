// RDR2FG-WindowHold.dll: keeps the game window hidden from other mods' FindWindow while Streamline
// starts (docs/FINDINGS.md section 6).
//
// ScriptHookRDR2 polls FindWindowA("sgaWindow", "Red Dead Redemption 2"), then reads the game's
// swapchain pointer straight away. Streamline's ~3 s start inside the swapchain creation leaves that
// pointer null, and ScriptHook crashes. The add-on can't hold the window itself: ReShade unloads and
// reloads it each time the game destroys one of its test devices at startup, and the game registers its
// window during one of those gaps (0.1.2). This DLL is loaded by the add-on and never unloaded, so its
// hooks stay through the gaps.
//
// Lookups of the game window from any module but RDR2.exe find nothing from HoldGameWindow until
// ReleaseGameWindow or the time limit. It holds only once per process.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>

#include <MinHook.h>

namespace {

volatile LONG g_state = 0;  // 0 never held, 1 holding, 2 released
volatile LONGLONG g_until = 0;
volatile LONG g_held = 0;

using FindWindowAFn = HWND(WINAPI*)(LPCSTR, LPCSTR);
using FindWindowWFn = HWND(WINAPI*)(LPCWSTR, LPCWSTR);
using FindWindowExAFn = HWND(WINAPI*)(HWND, HWND, LPCSTR, LPCSTR);
using FindWindowExWFn = HWND(WINAPI*)(HWND, HWND, LPCWSTR, LPCWSTR);
FindWindowAFn o_A = nullptr;
FindWindowWFn o_W = nullptr;
FindWindowExAFn o_ExA = nullptr;
FindWindowExWFn o_ExW = nullptr;

bool Holding() {
    if (g_state != 1) return false;
    if (static_cast<LONGLONG>(GetTickCount64()) > g_until) {
        InterlockedCompareExchange(&g_state, 2, 1);
        return false;
    }
    return true;
}

bool FromGameExe(void* ret) {
    HMODULE mod = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(ret), &mod) &&
           mod == GetModuleHandleW(nullptr);
}

template <typename C>
bool Eq(const C* a, const char* b) {
    if (!a || reinterpret_cast<uintptr_t>(a) <= 0xffff) return false;  // null or a class atom
    for (; *a && *b; ++a, ++b)
        if ((*a | 0x20) != (*b | 0x20)) return false;
    return *a == 0 && *b == 0;
}

template <typename C>
bool Hide(const C* cls, const C* name, void* ret) {
    if (!Holding() || !(Eq(cls, "sgaWindow") || Eq(name, "Red Dead Redemption 2")) || FromGameExe(ret)) return false;
    InterlockedIncrement(&g_held);
    SetLastError(ERROR_SUCCESS);
    return true;
}

HWND WINAPI D_A(LPCSTR cls, LPCSTR name) { return Hide(cls, name, _ReturnAddress()) ? nullptr : o_A(cls, name); }
HWND WINAPI D_W(LPCWSTR cls, LPCWSTR name) { return Hide(cls, name, _ReturnAddress()) ? nullptr : o_W(cls, name); }
HWND WINAPI D_ExA(HWND p, HWND a, LPCSTR cls, LPCSTR name) {
    return Hide(cls, name, _ReturnAddress()) ? nullptr : o_ExA(p, a, cls, name);
}
HWND WINAPI D_ExW(HWND p, HWND a, LPCWSTR cls, LPCWSTR name) {
    return Hide(cls, name, _ReturnAddress()) ? nullptr : o_ExW(p, a, cls, name);
}

}  // namespace

// Returns the number of FindWindow functions hooked (4), or -1 if it already held once.
extern "C" __declspec(dllexport) int HoldGameWindow(unsigned int ms) {
    if (InterlockedCompareExchange(&g_state, 1, 0) != 0) return -1;
    g_until = static_cast<LONGLONG>(GetTickCount64()) + ms;
    HMODULE self = nullptr;  // never unloaded: the hooks point here
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&HoldGameWindow), &self);
    HMODULE user32 = LoadLibraryW(L"user32.dll");
    if (!user32 || (MH_Initialize() != MH_OK)) return 0;
    const char* names[4] = {"FindWindowA", "FindWindowW", "FindWindowExA", "FindWindowExW"};
    void* detours[4] = {reinterpret_cast<void*>(&D_A), reinterpret_cast<void*>(&D_W), reinterpret_cast<void*>(&D_ExA),
                        reinterpret_cast<void*>(&D_ExW)};
    void** originals[4] = {reinterpret_cast<void**>(&o_A), reinterpret_cast<void**>(&o_W), reinterpret_cast<void**>(&o_ExA),
                           reinterpret_cast<void**>(&o_ExW)};
    int ok = 0;
    for (int i = 0; i < 4; ++i) {
        void* target = GetProcAddress(user32, names[i]);
        if (target && MH_CreateHook(target, detours[i], originals[i]) == MH_OK && MH_EnableHook(target) == MH_OK) ++ok;
    }
    return ok;
}

// Shows the window again; returns how many lookups were held back.
extern "C" __declspec(dllexport) int ReleaseGameWindow() {
    InterlockedExchange(&g_state, 2);
    return g_held;
}

extern "C" __declspec(dllexport) int HeldGameWindowLookups() { return g_held; }

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
