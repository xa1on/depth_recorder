#include "injector.h"
#include <cstdlib>
#include <string>
#include <windows.h>

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return 1;
    const DWORD pid = static_cast<DWORD>(std::wcstoul(argv[1], nullptr, 10));
    const std::wstring dll_path = argv[2];

    HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                              PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                              FALSE, pid);
    if (!proc) return static_cast<int>(GetLastError());

    const dr::SameArchInjectResult res = dr::inject_dll_same_arch(proc, dll_path);
    CloseHandle(proc);
    return res.ok ? 0 : static_cast<int>(res.error ? res.error : 1);
}
