#include "common/config.h"
#include "common/ipc_ring.h"
#include "dx11_hook.h"
#include "dx12_hook.h"
#include "gl_hook.h"
#include "hook_common.h"
#include <MinHook.h>
#include <atomic>
#include <windows.h>

namespace dr {
SharedConfigView g_config_view;
IpcRing g_ipc_ring;
} // namespace dr

namespace {

HMODULE g_self_module = nullptr;
std::atomic<bool> g_detaching{false};
std::atomic<bool> g_cleaned_up{false};

DWORD WINAPI init_thread(LPVOID) {
    if (MH_Initialize() != MH_OK) return 1;

    bool dx11_installed = false;
    bool dx12_installed = false;
    bool gl_installed = false;
    bool has_start_unload = false;
    LONG start_unload = 0;

    auto poll_and_install = [&] {
        if (!dx11_installed && GetModuleHandleW(L"d3d11.dll")) {
            dx11_installed = dr::install_dx11_hooks();
        }
        if (!dx12_installed && GetModuleHandleW(L"d3d12.dll")) {
            dx12_installed = dr::install_dx12_hooks();
        }
        if (!gl_installed && GetModuleHandleW(L"opengl32.dll")) {
            gl_installed = dr::install_gl_hooks();
        }
    };

    // Poll faster during startup so newly-loaded graphics modules are hooked promptly.
    for (int i = 0; i < 50 && !g_detaching.load(std::memory_order_acquire); ++i) {
        poll_and_install();
        if (dx11_installed || dx12_installed || gl_installed) break;
        Sleep(50);
    }

    while (!g_detaching.load(std::memory_order_acquire)) {
        poll_and_install();

        bool should_unload = false;
        {
            std::lock_guard lock(dr::ipc_mutex());
            if (!dr::g_config_view.get()) dr::g_config_view.open_or_create(false);
            if (auto* cfg = dr::g_config_view.get()) {
                if (!has_start_unload) {
                    start_unload = cfg->unload_seq;
                    has_start_unload = true;
                } else if (cfg->unload_seq != start_unload) {
                    should_unload = true;
                }
            }
        }
        // Also unload if depth_recorder.exe exited abnormally (crash/kill) without incrementing unload_seq.
        if (!should_unload && has_start_unload) {
            HANDLE inst = OpenMutexW(SYNCHRONIZE, FALSE, LR"(Local\DepthRecorderInstance)");
            if (inst) {
                CloseHandle(inst);
            } else if (GetLastError() == ERROR_FILE_NOT_FOUND) {
                should_unload = true;
            }
        }

        if (should_unload) {
            dr::unload_requested().store(true, std::memory_order_release);

            // Allow OpenGL/DX11 render threads a brief window to release resources on their own thread
            // (required for GL contexts and D3D11_CREATE_DEVICE_SINGLETHREADED devices).
            if (gl_installed || dx11_installed) {
                for (int i = 0; i < 15 && ((gl_installed && !dr::gl_cleanup_finished()) ||
                                           (dx11_installed && !dr::dx11_cleanup_finished())); ++i) {
                    Sleep(10);
                }
            }

            {
                // Serialize against late hook installations (e.g. hkWglGetProcAddress) so no hook
                // can be re-enabled after MH_DisableHook(MH_ALL_HOOKS).
                std::lock_guard hook_lock(dr::hook_lifecycle_mutex());
                MH_DisableHook(MH_ALL_HOOKS);
            }

            // Never unmap IPC or the DLL while any thread is still inside a detour. Wait until fully quiesced,
            // waking periodically so process termination exits promptly.
            while (!g_detaching.load(std::memory_order_acquire) &&
                   dr::active_detour_count() > 0) {
                Sleep(10);
            }
            if (g_detaching.load(std::memory_order_acquire)) return 0;

            {
                std::lock_guard lock(dr::ipc_mutex());
                dr::g_ipc_ring.close();
                dr::g_config_view.close();
            }

            if (dx12_installed) dr::remove_dx12_hooks();
            if (dx11_installed) dr::remove_dx11_hooks();
            if (gl_installed) dr::remove_gl_hooks();
            MH_Uninitialize();

            g_cleaned_up.store(true, std::memory_order_release);
            FreeLibraryAndExitThread(g_self_module, 0);
        }
        Sleep(100);
    }
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_module = hModule;
        DisableThreadLibraryCalls(hModule);
        if (HANDLE t = CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr)) {
            CloseHandle(t);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        g_detaching.store(true, std::memory_order_release);
        dr::unload_requested().store(true, std::memory_order_release);
        // Never run MinHook/D3D/GL teardown under the OS loader lock during process termination
        // or after init_thread already completed cleanup before FreeLibraryAndExitThread.
        if (lpvReserved == nullptr && !g_cleaned_up.load(std::memory_order_acquire)) {
            dr::g_ipc_ring.close();
            dr::g_config_view.close();
        }
    }
    return TRUE;
}
