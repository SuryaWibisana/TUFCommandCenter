// NVIDIA GPU temperature from the graphics driver, without waking a sleeping GPU.
#pragma once
#include <windows.h>
#include <cfgmgr32.h>
#include <string>
#include <vector>

namespace gpu {
enum class Power { Unknown, On, Asleep };

// Windows keeps the last power state itself, so asking does not touch the GPU.
inline Power power() {
    const wchar_t* display = L"{4d36e968-e325-11ce-bfc1-08002be10318}"; ULONG n = 0;
    const ULONG fl = 0x200 /* class */ | 0x100 /* present */;
    if (CM_Get_Device_ID_List_SizeW(&n, display, fl) != CR_SUCCESS || n < 2) return Power::Unknown;
    std::vector<wchar_t> ids(n + 1);
    if (CM_Get_Device_ID_ListW(display, ids.data(), n, fl) != CR_SUCCESS) return Power::Unknown;
    for (wchar_t* p = ids.data(); *p; p += wcslen(p) + 1) {
        if (!wcsstr(p, L"VEN_10DE")) continue;
        DEVINST d; if (CM_Locate_DevNodeW(&d, p, 0) != CR_SUCCESS) continue;
        const DEVPROPKEY key{{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 32};
        DWORD buf[64] = {}; ULONG size = sizeof buf; DEVPROPTYPE type;
        if (CM_Get_DevNode_PropertyW(d, &key, &type, (PBYTE)buf, &size, 0) != CR_SUCCESS || size < 8) return Power::Unknown;
        return buf[1] == 1 ? Power::On : buf[1] >= 2 && buf[1] <= 4 ? Power::Asleep : Power::Unknown; // 1 = D0, 4 = D3
    }
    return Power::Unknown;
}

// Opens and closes the driver library each time, so TUFCommandCenter never keeps the GPU awake by holding it.
inline int temperature(std::string& why, const wchar_t* dll = L"nvml.dll", DWORD flags = LOAD_LIBRARY_SEARCH_SYSTEM32) {
    static HMODULE m = LoadLibraryExW(dll, nullptr, flags);
    if (!m) { why = "nvml.dll not found"; return -1; }
    auto f = [&](const char* n) { return (void*)GetProcAddress(m, n); };
    static auto init = (int (*)())f("nvmlInit_v2"); static auto done = (int (*)())f("nvmlShutdown");
    static auto handle = (int (*)(unsigned, void**))f("nvmlDeviceGetHandleByIndex_v2");
    static auto temp = (int (*)(void*, int, unsigned*))f("nvmlDeviceGetTemperature");
    if (!init || !done || !handle || !temp) { why = "nvml.dll incomplete"; return -1; }
    int e = init(); if (e) { why = "nvml init " + std::to_string(e); return -1; }
    void* d = nullptr; unsigned t = 0;
    e = handle(0, &d); if (!e) e = temp(d, 0, &t);
    done();
    why = e ? "nvml error " + std::to_string(e) : "nvml ok";
    return !e && t > 0 && t < 125 ? int(t) : -1;
}
} // namespace gpu
