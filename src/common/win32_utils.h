#pragma once
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace dr {

// Renames src -> dst, retrying transient OS sharing/access locks (e.g. AV scan on freshly closed files).
inline bool rename_with_retry(const std::filesystem::path& src,
                              const std::filesystem::path& dst,
                              std::error_code& ec,
                              int max_attempts = 20) {
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        ec.clear();
        std::filesystem::rename(src, dst, ec);
        if (!ec) return true;
        const bool transient =
#ifdef _WIN32
            (ec.value() == 5 || ec.value() == 32 || ec.value() == 33) ||
#endif
            (ec == std::errc::permission_denied || ec == std::errc::device_or_resource_busy);
        if (!transient || attempt + 1 >= max_attempts) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(500, 50 * (attempt + 1))));
    }
    return false;
}

#ifdef _WIN32
// Spawns a hidden child process inheriting ONLY the valid, inheritable standard handles explicitly passed in.
// Prevents leaking unrelated parent file handles (e.g. MSVC CRT std::ofstream handles) into child processes.
inline bool spawn_process_with_handles(std::wstring& cmdline,
                                       DWORD create_flags,
                                       HANDLE std_in,
                                       HANDLE std_out,
                                       HANDLE std_err,
                                       PROCESS_INFORMATION& pi) {
    pi = {};
    auto is_inheritable = [](HANDLE h) -> bool {
        if (!h || h == INVALID_HANDLE_VALUE) return false;
        DWORD flags = 0;
        return GetHandleInformation(h, &flags) && (flags & HANDLE_FLAG_INHERIT) != 0;
    };

    HANDLE inherit_list[3]{};
    DWORD inherit_count = 0;
    auto bind_std = [&](HANDLE h) -> HANDLE {
        if (!is_inheritable(h)) return nullptr;
        for (DWORD i = 0; i < inherit_count; ++i) {
            if (inherit_list[i] == h) return h; // deduplicate (e.g. stdout == stderr)
        }
        inherit_list[inherit_count++] = h;
        return h;
    };

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = bind_std(std_in);
    si.StartupInfo.hStdOutput = bind_std(std_out);
    si.StartupInfo.hStdError = bind_std(std_err);

    if (inherit_count == 0) {
        si.StartupInfo.cb = sizeof(STARTUPINFOW);
        return CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                              create_flags, nullptr, nullptr, &si.StartupInfo, &pi) != FALSE;
    }

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    if (attr_size == 0) return false;
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) return false;

    BOOL ok = UpdateProcThreadAttribute(
        attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        inherit_list, inherit_count * sizeof(HANDLE), nullptr, nullptr);
    DWORD err = ok ? 0 : GetLastError();
    if (ok) {
        si.lpAttributeList = attr_list;
        ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                            create_flags | EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, nullptr, &si.StartupInfo, &pi);
        if (!ok) err = GetLastError();
    }
    DeleteProcThreadAttributeList(attr_list);
    if (!ok) SetLastError(err);
    return ok != FALSE;
}
#endif

} // namespace dr
