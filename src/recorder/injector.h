#pragma once
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

namespace dr {

struct ProcessEntry {
    DWORD pid = 0;
    std::wstring name;
};

struct SameArchInjectResult {
    bool ok = false;
    const wchar_t* step = nullptr;
    DWORD error = 0;
    bool load_returned_null = false;
};

inline bool process_has_module_path(HANDLE proc, const std::wstring& dll_path) {
    DWORD needed = 0;
    std::vector<HMODULE> mods(512);
    if (!EnumProcessModulesEx(proc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL)) {
        return false;
    }
    if (needed > mods.size() * sizeof(HMODULE)) {
        mods.resize(needed / sizeof(HMODULE));
        if (!EnumProcessModulesEx(proc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL)) {
            return false;
        }
    }
    const DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), static_cast<DWORD>(mods.size()));
    wchar_t mod_path[MAX_PATH]{};
    for (DWORD i = 0; i < count; ++i) {
        if (GetModuleFileNameExW(proc, mods[i], mod_path, MAX_PATH)) {
            std::error_code ec;
            if (std::filesystem::equivalent(mod_path, dll_path, ec) ||
                (ec && _wcsicmp(mod_path, dll_path.c_str()) == 0)) {
                return true;
            }
        }
    }
    return false;
}

inline SameArchInjectResult inject_dll_same_arch(HANDLE proc, const std::wstring& dll_path) {
    SameArchInjectResult res{};
    // Wait briefly if an earlier detach is still unloading the DLL; calling LoadLibraryW while still
    // mapped bumps the loader refcount to 2 and permanently strands the DLL after FreeLibraryAndExitThread.
    for (int i = 0; i < 30 && process_has_module_path(proc, dll_path); ++i) {
        Sleep(25);
    }
    if (process_has_module_path(proc, dll_path)) {
        res.step = L"Waiting for previous capture DLL to unload";
        res.error = ERROR_BUSY;
        return res;
    }
    const size_t bytes = (dll_path.size() + 1) * sizeof(wchar_t);
    void* remote_mem = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_mem) {
        res.step = L"VirtualAllocEx";
        res.error = GetLastError();
        return res;
    }

    if (!WriteProcessMemory(proc, remote_mem, dll_path.c_str(), bytes, nullptr)) {
        res.step = L"WriteProcessMemory";
        res.error = GetLastError();
    } else {
        auto load_lib = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE thread = CreateRemoteThread(proc, nullptr, 0, load_lib, remote_mem, 0, nullptr);
        if (thread) {
            const DWORD wait = WaitForSingleObject(thread, 5000);
            if (wait != WAIT_OBJECT_0) {
                res.step = L"Waiting for the capture DLL to load";
                res.error = wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
                // The loader thread may still be reading the remote path.
                remote_mem = nullptr;
            } else {
                DWORD remote_ret = 0;
                if (!GetExitCodeThread(thread, &remote_ret)) {
                    res.step = L"GetExitCodeThread";
                    res.error = GetLastError();
                } else if (remote_ret == 0 && !process_has_module_path(proc, dll_path)) {
                    res.error = ERROR_MOD_NOT_FOUND;
                    res.load_returned_null = true;
                } else {
                    res.ok = true;
                }
            }
            CloseHandle(thread);
        } else {
            res.step = L"CreateRemoteThread";
            res.error = GetLastError();
        }
    }

    if (remote_mem) VirtualFreeEx(proc, remote_mem, 0, MEM_RELEASE);
    return res;
}

std::vector<ProcessEntry> list_processes();
bool process_has_vulkan_without_layer(DWORD pid);
bool inject_dll(DWORD pid, const std::wstring& dll_path, std::wstring* out_error = nullptr);
bool launch_and_inject(const std::wstring& exe_path, const std::wstring& dll_path, DWORD& out_pid, std::wstring* out_error = nullptr);

} // namespace dr
