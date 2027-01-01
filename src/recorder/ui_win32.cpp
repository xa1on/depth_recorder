#include "ui_win32.h"
#include "settings_ini.h"
#include "vulkan_layer_reg.h"
#include "injector.h"
#include "common/depth_math.h"
#include "common/frame_extent.h"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <filesystem>
#include <shellapi.h>
#include <shlobj.h>
#include <vector>

namespace dr {

namespace {

enum ControlId : int {
    IDC_PROC_COMBO = 101,
    IDC_BTN_ATTACH = 103,
    IDC_BTN_LAUNCH = 104,
    IDC_EDIT_OUTDIR = 105,
    IDC_BTN_BROWSE = 106,
    IDC_MODE_COMBO = 107,
    IDC_CHK_DEPTH = 108,
    IDC_CHK_LINEAR = 109,
    IDC_CHK_REVZ = 110,
    IDC_CHK_OVERLAY = 111,
    IDC_CORNER_COMBO = 112,
    IDC_BTN_RECORD = 113,
    IDC_BTN_CYCLE_DEPTH = 114,
    IDC_LBL_STATUS = 115,
    IDC_TAB_MAIN = 116,
    IDC_HK_RECORD = 117,
    IDC_BTN_APPLY_HK = 119,
    IDC_EDIT_ZNEAR = 120,
    IDC_EDIT_ZFAR = 121,
    IDC_PREVIEW_BOX = 122,
    IDC_CHK_PREVIEW = 123,
    IDC_SLIDER_ZNEAR = 124,
    IDC_SLIDER_ZFAR = 125,
    IDC_BTN_AUTOCONFIG = 126,
    IDC_BTN_DETACH = 127,
    IDC_SWAP_COMBO = 128,
    IDC_SLIDER_QUAL = 129,
    IDC_LBL_QUAL = 130,
    IDC_RECFPS_COMBO = 132,
    IDC_BTN_OPEN = 133,
    IDC_LBL_STATS = 134,
    IDC_CHK_DROP_DEAD = 135,
    IDC_EDIT_FFMPEG = 136,
    IDC_CHK_VK_LAYER = 137,
    IDC_EDIT_LOG = 138,
    IDC_BTN_LOG_CLEAR = 139,
    IDC_BTN_LOG_COPY = 140,
    IDC_BTN_LOG_OPEN = 141,
    IDC_CHK_DEV_MODE = 142,
    IDC_LBL_DEV_WARN = 143,
    IDC_EDIT_SHARDS_DIR = 144,
    IDC_BTN_BROWSE_SHARDS = 145,
    IDC_CHK_AUTOPACK = 146,
    IDC_PRG_AUTOPACK = 147,
    IDC_LBL_PACK_STATUS = 148,
    IDC_CHK_AUTODELETE_RAW = 149,
    IDC_CHK_FLIP_Y = 150,
    IDC_CHK_AUTO_ALL_PASSES = 151,
    IDC_BTN_CANCEL_PACK = 152,
    IDC_CHK_ML_NVENC = 153,
};

constexpr int kHotkeyRecordId = 1;
constexpr UINT_PTR kTimerId = 1;
constexpr UINT_PTR kScanTimerId = 2;

struct TargetWindow {
    SwapchainTarget target;
    LONG index;
    uint32_t width;
    uint32_t height;

    bool operator==(const TargetWindow&) const = default;
};

struct UiContext {
    RecorderAppState* app = nullptr;
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT bold_font = nullptr;
    std::vector<ProcessEntry> procs;
    std::vector<HWND> capture_ctrls;
    std::vector<HWND> settings_ctrls;
    std::vector<HWND> dev_ctrls;
    std::vector<HWND> log_ctrls;
    std::vector<TargetWindow> listed_windows;
    SwapchainTarget manual_target;
    SwapchainTarget selected_target;
    ULONGLONG attached_at = 0;
    LONG auto_configured_backend = 0;
    uint32_t committed_quality = 85;
    bool vulkan_layer_missing = false;
    uint64_t log_version = 0;
    int last_pack_pct = -1;
    std::wstring last_pack_status;

    struct AutoConfigScan {
        bool active = false;
        bool multi_pass = false;
        bool forced_raw_linearize = false;
        bool prev_linearize = true;
        LONG total_steps = 1;
        LONG step = 0;
        LONG wait_gen = -1;
        uint64_t wait_prev_seq = 0;
        ULONGLONG step_started_ms = 0;
        LONG best_depth_index = 0;
        AutoDepthSearchResult best{};
    } scan;
};

void populate_processes(UiContext* ctx) {
    HWND combo = GetDlgItem(ctx->hwnd, IDC_PROC_COMBO);
    DWORD prev_pid = 0;
    const LRESULT cur = SendMessageW(combo, CB_GETCURSEL, 0, 0);
    if (cur >= 0 && static_cast<size_t>(cur) < ctx->procs.size()) {
        prev_pid = ctx->procs[cur].pid;
    }
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    ctx->procs = list_processes();
    int sel = -1;
    for (size_t i = 0; i < ctx->procs.size(); ++i) {
        const auto& p = ctx->procs[i];
        if (p.pid == prev_pid) sel = static_cast<int>(i);
        std::wstring label = p.name + L"  (PID " + std::to_wstring(p.pid) + L")";
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    SendMessageW(combo, CB_SETCURSEL, sel, 0);
}

void switch_tab(UiContext* ctx, int tab_idx);

void refresh_log_box(UiContext* ctx, bool force_bottom = false) {
    if (!ctx || !ctx->app) return;
    ctx->app->log.drain_shared(ctx->app->config_view.get());
    HWND tab = GetDlgItem(ctx->hwnd, IDC_TAB_MAIN);
    if (!tab || TabCtrl_GetCurSel(tab) != 3) return;
    HWND edit = GetDlgItem(ctx->hwnd, IDC_EDIT_LOG);
    if (!edit) return;

    DWORD sel_start = 0, sel_end = 0;
    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_start), reinterpret_cast<LPARAM>(&sel_end));
    if (!force_bottom && sel_start != sel_end) return; // Don't clobber active text selection while the user is copying.

    std::wstring text;
    if (!ctx->app->log.snapshot(ctx->log_version, text)) {
        if (force_bottom) SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
        return;
    }

    SCROLLINFO si{sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS};
    bool at_bottom = true;
    if (GetScrollInfo(edit, SB_VERT, &si)) {
        at_bottom = (si.nMax <= static_cast<int>(si.nPage)) ||
                    (si.nPos + static_cast<int>(si.nPage) >= si.nMax - 2);
    }
    const int top_line = static_cast<int>(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0));

    SendMessageW(edit, WM_SETREDRAW, FALSE, 0);
    SetWindowTextW(edit, text.c_str());
    SendMessageW(edit, WM_SETREDRAW, TRUE, 0);
    if (force_bottom || at_bottom) {
        SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
    } else if (top_line > 0) {
        SendMessageW(edit, EM_LINESCROLL, 0, top_line);
    }
    InvalidateRect(edit, nullptr, FALSE);
}

void switch_tab(UiContext* ctx, int tab_idx) {
    for (HWND h : ctx->capture_ctrls) ShowWindow(h, tab_idx == 0 ? SW_SHOW : SW_HIDE);
    for (HWND h : ctx->settings_ctrls) ShowWindow(h, tab_idx == 1 ? SW_SHOW : SW_HIDE);
    for (HWND h : ctx->dev_ctrls) ShowWindow(h, tab_idx == 2 ? SW_SHOW : SW_HIDE);
    for (HWND h : ctx->log_ctrls) ShowWindow(h, tab_idx == 3 ? SW_SHOW : SW_HIDE);
    if (tab_idx == 3) refresh_log_box(ctx, true);
}

void rebuild_depth_mode_combo(UiContext* ctx) {
    HWND mode_cb = GetDlgItem(ctx->hwnd, IDC_MODE_COMBO);
    if (!mode_cb) return;
    SharedConfig* cfg = ctx->app->config_view.get();
    LONG cur = cfg ? cfg->depth_mode : 0;
    if (!ctx->app->dev_mode && cur == static_cast<LONG>(DepthMode::RawFloat32)) cur = 0;
    SendMessageW(mode_cb, CB_RESETCONTENT, 0, 0);
    SendMessageW(mode_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Gray8 (H.264 MP4)"));
    SendMessageW(mode_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"ColorPhase (H.264 MP4, Lossy-Safe)"));
    SendMessageW(mode_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"RGB24 Lossless (UtVideo MKV, 16.7M)"));
    if (ctx->app->dev_mode) {
        SendMessageW(mode_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Raw Float32 ML (Zstd DRD + 4:4:4 MKV)"));
    }
    const LONG max_idx = ctx->app->dev_mode ? 3 : 2;
    SendMessageW(mode_cb, CB_SETCURSEL, std::clamp<LONG>(cur, 0, max_idx), 0);
}

UINT hk_mods_to_win32(BYTE hk_mods) {
    UINT m = 0;
    if (hk_mods & HOTKEYF_ALT) m |= MOD_ALT;
    if (hk_mods & HOTKEYF_CONTROL) m |= MOD_CONTROL;
    if (hk_mods & HOTKEYF_SHIFT) m |= MOD_SHIFT;
    return m;
}

BYTE win32_mods_to_hk(UINT mods) {
    BYTE m = 0;
    if (mods & MOD_ALT) m |= HOTKEYF_ALT;
    if (mods & MOD_CONTROL) m |= HOTKEYF_CONTROL;
    if (mods & MOD_SHIFT) m |= HOTKEYF_SHIFT;
    return m;
}

float slider_to_znear(int pos) {
    return 0.01f * std::pow(1000.0f, static_cast<float>(pos) / 1000.0f);
}

int znear_to_slider(float zn) {
    zn = std::clamp(zn, 0.01f, 10.0f);
    return static_cast<int>(std::lround(1000.0f * (std::log10(zn / 0.01f) / 3.0f)));
}

float slider_to_zfar(int pos) {
    return 10.0f * std::pow(1000.0f, static_cast<float>(pos) / 1000.0f);
}

int zfar_to_slider(float zf) {
    zf = std::clamp(zf, 10.0f, 10000.0f);
    return static_cast<int>(std::lround(1000.0f * (std::log10(zf / 10.0f) / 3.0f)));
}

void set_z_controls(HWND hwnd, float zn, float zf) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"%.3f", zn);
    SetWindowTextW(GetDlgItem(hwnd, IDC_EDIT_ZNEAR), buf);
    SendMessageW(GetDlgItem(hwnd, IDC_SLIDER_ZNEAR), TBM_SETPOS, TRUE, znear_to_slider(zn));

    swprintf_s(buf, L"%.1f", zf);
    SetWindowTextW(GetDlgItem(hwnd, IDC_EDIT_ZFAR), buf);
    SendMessageW(GetDlgItem(hwnd, IDC_SLIDER_ZFAR), TBM_SETPOS, TRUE, zfar_to_slider(zf));
}

void sync_ui_to_config(UiContext* ctx);

void clear_preview_locked(RecorderAppState& app) {
    app.preview_bgra.clear();
    app.preview_raw_depth.clear();
    app.preview_raw_w = 0;
    app.preview_raw_h = 0;
    app.preview_raw_is_linearized = false;
}

void apply_auto_config_result(UiContext* ctx, const AutoDepthConfig& next) {
    CheckDlgButton(ctx->hwnd, IDC_CHK_LINEAR, next.linearize ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(ctx->hwnd, IDC_CHK_REVZ, next.reversed_z ? BST_CHECKED : BST_UNCHECKED);
    set_z_controls(ctx->hwnd, next.z_near, next.z_far);
    sync_ui_to_config(ctx);
}

void cancel_auto_config_scan(UiContext* ctx, bool log_cancel = false) {
    if (!ctx || !ctx->scan.active) return;
    KillTimer(ctx->hwnd, kScanTimerId);
    auto* cfg = ctx->app ? ctx->app->config_view.get() : nullptr;
    if (ctx->scan.forced_raw_linearize && cfg) {
        CheckDlgButton(ctx->hwnd, IDC_CHK_LINEAR, ctx->scan.prev_linearize ? BST_CHECKED : BST_UNCHECKED);
        InterlockedExchange(&cfg->linearize, ctx->scan.prev_linearize ? 1 : 0);
        InterlockedIncrement(&cfg->capture_generation);
    }
    ctx->scan = {};
    SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_BTN_AUTOCONFIG), L"Auto Config");
    if (log_cancel && ctx->app) ctx->app->log.write("UI", "Auto-config scan cancelled");
}

bool evaluate_current_preview(UiContext* ctx, AutoDepthSearchResult& out_res) {
    std::vector<float> raw;
    uint32_t rw = 0, rh = 0;
    bool is_lin = false;
    float clear_d = std::numeric_limits<float>::quiet_NaN();
    {
        std::lock_guard lock(ctx->app->preview_mutex);
        if (ctx->app->preview_raw_depth.empty() || ctx->app->preview_raw_w == 0 || ctx->app->preview_raw_h == 0) {
            return false;
        }
        raw = ctx->app->preview_raw_depth;
        rw = ctx->app->preview_raw_w;
        rh = ctx->app->preview_raw_h;
        is_lin = ctx->app->preview_raw_is_linearized;
        if (ctx->app->preview_has_clear_depth) clear_d = ctx->app->preview_clear_depth;
    }
    if (is_lin) return false;
    if (!std::isfinite(clear_d)) clear_d = read_observed_clear_depth(ctx->app->config_view.get());
    out_res = search_best_depth_config(raw.data(), rw, rh, clear_d);
    return true;
}

void finish_auto_config_scan(UiContext* ctx) {
    auto* cfg = ctx->app->config_view.get();
    const auto best = ctx->scan.best;
    const LONG best_idx = ctx->scan.best_depth_index;
    const bool multi = ctx->scan.multi_pass;
    const LONG total = ctx->scan.total_steps;
    const bool forced_raw = ctx->scan.forced_raw_linearize;
    const bool prev_lin = ctx->scan.prev_linearize;

    KillTimer(ctx->hwnd, kScanTimerId);
    ctx->scan = {};
    SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_BTN_AUTOCONFIG), L"Auto Config");

    if (!cfg) return;
    bool cycled = false;
    if (multi && best.score > 0.0f) {
        const LONG cnt = std::max<LONG>(1L, static_cast<LONG>(cfg->candidate_depth_count));
        const LONG cur_idx = static_cast<LONG>(cfg->selected_depth_index) % cnt;
        const LONG target_idx = best_idx % cnt;
        const LONG delta = (target_idx - cur_idx + cnt) % cnt;
        if (delta > 0) {
            InterlockedExchangeAdd(&cfg->cycle_depth_seq, delta);
            cycled = true;
        }
    }

    if (best.score > 0.0f) {
        apply_auto_config_result(ctx, best);
        if (cycled) {
            InterlockedIncrement(&cfg->capture_generation);
            std::lock_guard lock(ctx->app->preview_mutex);
            clear_preview_locked(*ctx->app);
        }
        save_settings_ini(*ctx->app, cfg);
        const std::string pass_tag = multi
            ? (" (pass " + std::to_string(best_idx + 1) + "/" + std::to_string(total) + ")")
            : "";
        ctx->app->log.write("UI", "Auto-config winner%s: score=%.2f lin=%d rev=%d near=%.3f far=%.1f (spread=%.0f%% active=%.0f%%)",
                            pass_tag.c_str(), best.score, best.linearize ? 1 : 0, best.reversed_z ? 1 : 0,
                            best.z_near, best.z_far, best.spread * 100.0f, best.active_frac * 100.0f);
    } else {
        if (forced_raw) {
            CheckDlgButton(ctx->hwnd, IDC_CHK_LINEAR, prev_lin ? BST_CHECKED : BST_UNCHECKED);
            sync_ui_to_config(ctx);
        }
        ctx->app->log.write("UI", "Auto-config found no valid 3D depth spread across %ld pass(es)", total);
    }
}

void tick_auto_config_scan(UiContext* ctx) {
    if (!ctx || !ctx->scan.active) return;
    auto* cfg = ctx->app->config_view.get();
    if (!cfg || !ctx->app->show_preview.load() || cfg->depth_enabled == 0) {
        cancel_auto_config_scan(ctx, true);
        return;
    }

    uint64_t seq = 0;
    LONG pgen = -1;
    bool is_lin = true;
    bool has_raw = false;
    {
        std::lock_guard lock(ctx->app->preview_mutex);
        seq = ctx->app->preview_seq;
        pgen = ctx->app->preview_generation;
        is_lin = ctx->app->preview_raw_is_linearized;
        has_raw = !ctx->app->preview_raw_depth.empty();
    }

    const ULONGLONG now_ms = GetTickCount64();
    const bool ready = has_raw && !is_lin && seq != ctx->scan.wait_prev_seq && pgen == ctx->scan.wait_gen;
    const bool timed_out = (now_ms - ctx->scan.step_started_ms) >= 650;
    if (!ready && !timed_out) return;

    const LONG cnt = std::max<LONG>(1L, static_cast<LONG>(cfg->candidate_depth_count));
    const LONG cur_idx = static_cast<LONG>(cfg->selected_depth_index) % cnt;
    if (ready) {
        AutoDepthSearchResult res{};
        if (evaluate_current_preview(ctx, res)) {
            if (ctx->scan.multi_pass) {
                ctx->app->log.write("UI", "Auto-config pass [%ld/%ld]: score=%.2f lin=%d rev=%d near=%.3f far=%.1f (spread=%.0f%% active=%.0f%%)",
                                    cur_idx + 1, cnt, res.score, res.linearize ? 1 : 0, res.reversed_z ? 1 : 0,
                                    res.z_near, res.z_far, res.spread * 100.0f, res.active_frac * 100.0f);
            }
            if (res.score > ctx->scan.best.score) {
                ctx->scan.best = res;
                ctx->scan.best_depth_index = cur_idx;
            }
        }
    } else if (ctx->scan.multi_pass) {
        ctx->app->log.write("UI", "Auto-config pass [%ld/%ld]: timed out waiting for preview", cur_idx + 1, cnt);
    }

    ctx->scan.step++;
    if (ctx->scan.step >= ctx->scan.total_steps) {
        finish_auto_config_scan(ctx);
        return;
    }

    InterlockedIncrement(&cfg->cycle_depth_seq);
    const LONG next_gen = InterlockedIncrement(&cfg->capture_generation);
    uint64_t prev_seq = 0;
    {
        std::lock_guard lock(ctx->app->preview_mutex);
        prev_seq = ctx->app->preview_seq;
        clear_preview_locked(*ctx->app);
    }
    ctx->scan.wait_gen = next_gen;
    ctx->scan.wait_prev_seq = prev_seq;
    ctx->scan.step_started_ms = now_ms;
    wchar_t label[32]{};
    swprintf_s(label, L"Scan %ld/%ld", ctx->scan.step + 1, ctx->scan.total_steps);
    SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_BTN_AUTOCONFIG), label);
}

void run_auto_config(UiContext* ctx, bool use_preview = true, bool allow_multi_pass = true) {
    auto* cfg = ctx->app->config_view.get();
    if (!cfg) return;

    if (ctx->scan.active) {
        cancel_auto_config_scan(ctx, true);
        return;
    }

    const bool want_multi = allow_multi_pass && ctx->app->auto_config_all_passes &&
                            cfg->candidate_depth_count > 1 && ctx->app->show_preview.load() &&
                            cfg->depth_enabled != 0;

    // Fast path: single pass with raw depth already in memory -> instant CPU permutation search (<0.5 ms).
    if (use_preview && !want_multi) {
        AutoDepthSearchResult res{};
        if (evaluate_current_preview(ctx, res)) {
            if (res.score > 0.0f) {
                apply_auto_config_result(ctx, res);
                save_settings_ini(*ctx->app, cfg);
                ctx->app->log.write("UI", "Auto-config (permutation search): score=%.2f lin=%d rev=%d near=%.3f far=%.1f (spread=%.0f%% active=%.0f%%)",
                                    res.score, res.linearize ? 1 : 0, res.reversed_z ? 1 : 0,
                                    res.z_near, res.z_far, res.spread * 100.0f, res.active_frac * 100.0f);
                return;
            }
            ctx->app->log.write("UI", "Auto-config: current depth buffer has no valid spread (score=0)");
            return;
        }
    }

    // Multi-pass sweep OR 1-frame raw read when Gray8/ColorPhase is currently linearized.
    const auto mode = static_cast<DepthMode>(cfg->depth_mode);
    const bool need_raw_mode = (mode == DepthMode::Gray8 || mode == DepthMode::ColorPhase) && (cfg->linearize != 0);
    if (use_preview && ctx->app->show_preview.load() && cfg->depth_enabled != 0 && (want_multi || need_raw_mode)) {
        ctx->scan = {};
        ctx->scan.active = true;
        ctx->scan.multi_pass = want_multi;
        const LONG cand_cnt = std::max<LONG>(1L, static_cast<LONG>(cfg->candidate_depth_count));
        ctx->scan.total_steps = want_multi ? std::clamp<LONG>(cand_cnt, 1L, 32L) : 1L;
        ctx->scan.step = 0;
        ctx->scan.best_depth_index = static_cast<LONG>(cfg->selected_depth_index) % cand_cnt;
        ctx->scan.step_started_ms = GetTickCount64();

        if (need_raw_mode) {
            ctx->scan.forced_raw_linearize = true;
            ctx->scan.prev_linearize = true;
            InterlockedExchange(&cfg->linearize, 0);
            const LONG next_gen = InterlockedIncrement(&cfg->capture_generation);
            uint64_t prev_seq = 0;
            {
                std::lock_guard lock(ctx->app->preview_mutex);
                prev_seq = ctx->app->preview_seq;
                clear_preview_locked(*ctx->app);
            }
            ctx->scan.wait_gen = next_gen;
            ctx->scan.wait_prev_seq = prev_seq;
        } else {
            // Raw depth is already available on the current pass; evaluate immediately on first tick.
            std::lock_guard lock(ctx->app->preview_mutex);
            ctx->scan.wait_gen = cfg->capture_generation;
            ctx->scan.wait_prev_seq = ctx->app->preview_seq ? (ctx->app->preview_seq - 1) : UINT64_MAX;
        }

        wchar_t label[32]{};
        if (want_multi) swprintf_s(label, L"Scan 1/%ld", ctx->scan.total_steps);
        else wcscpy_s(label, L"Scanning...");
        SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_BTN_AUTOCONFIG), label);
        SetTimer(ctx->hwnd, kScanTimerId, 50, nullptr);
        if (want_multi) {
            ctx->app->log.write("UI", "Auto-config scanning all %ld depth passes...", ctx->scan.total_steps);
        }
        tick_auto_config_scan(ctx);
        return;
    }

    // Fallback when no live preview is enabled/available yet.
    const auto next = default_auto_depth_config(cfg->active_backend, read_observed_clear_depth(cfg));
    apply_auto_config_result(ctx, next);
    ctx->app->log.write("UI", "Auto-config (fallback backend=%ld): linearize=%d rev_z=%d near=%.3f far=%.1f",
                        cfg->active_backend, next.linearize ? 1 : 0, next.reversed_z ? 1 : 0,
                        next.z_near, next.z_far);
}

void sync_ui_to_config(UiContext* ctx) {
    SharedConfig* cfg = ctx->app->config_view.get();
    if (!cfg) return;

    const LONG old_mode = cfg->depth_mode;
    const auto old_quality = ctx->app->h264_quality.load();
    const LONG old_depth = cfg->depth_enabled;
    const LONG old_linearize = cfg->linearize;
    const LONG old_reversed_z = cfg->reversed_z;
    const LONG old_flip_y = cfg->flip_depth_y;
    const float old_near = read_z_near(cfg), old_far = read_z_far(cfg);

    wchar_t dir_buf[MAX_PATH]{};
    GetWindowTextW(GetDlgItem(ctx->hwnd, IDC_EDIT_OUTDIR), dir_buf, MAX_PATH);
    wchar_t shards_buf[MAX_PATH]{};
    GetWindowTextW(GetDlgItem(ctx->hwnd, IDC_EDIT_SHARDS_DIR), shards_buf, MAX_PATH);
    wchar_t ff_buf[512]{};
    GetWindowTextW(GetDlgItem(ctx->hwnd, IDC_EDIT_FFMPEG), ff_buf, 512);

    const bool drop_dead = IsDlgButtonChecked(ctx->hwnd, IDC_CHK_DROP_DEAD) == BST_CHECKED;
    const bool dev_mode = IsDlgButtonChecked(ctx->hwnd, IDC_CHK_DEV_MODE) == BST_CHECKED;
    const bool auto_pack = IsDlgButtonChecked(ctx->hwnd, IDC_CHK_AUTOPACK) == BST_CHECKED;
    const bool auto_del = IsDlgButtonChecked(ctx->hwnd, IDC_CHK_AUTODELETE_RAW) == BST_CHECKED;
    const bool ml_nvenc = IsDlgButtonChecked(ctx->hwnd, IDC_CHK_ML_NVENC) == BST_CHECKED;
    const bool auto_all_passes = IsDlgButtonChecked(ctx->hwnd, IDC_CHK_AUTO_ALL_PASSES) == BST_CHECKED;
    wchar_t fpsbuf[16]{};
    GetWindowTextW(GetDlgItem(ctx->hwnd, IDC_RECFPS_COMBO), fpsbuf, 16);
    uint32_t new_fps = 0;
    if (fpsbuf[0]) {
        const uint32_t f = static_cast<uint32_t>(_wtoi(fpsbuf));
        if (f >= 1 && f <= 240) new_fps = f;
    }

    uint32_t old_fps = 0;
    bool extra_changed = false;
    {
        std::lock_guard lock(ctx->app->recording.mutex);
        old_fps = ctx->app->recording_fps;
        if (dir_buf[0]) ctx->app->output_dir = dir_buf;
        if (shards_buf[0]) ctx->app->shards_dir = shards_buf;
        extra_changed = (ctx->app->extra_ffmpeg_flags != ff_buf) || (ctx->app->prefer_ml_nvenc != ml_nvenc);
        ctx->app->extra_ffmpeg_flags = ff_buf;
        ctx->app->drop_dead_frames = drop_dead;
        ctx->app->dev_mode = dev_mode;
        ctx->app->auto_pack_ml = auto_pack;
        ctx->app->auto_delete_raw_clip = auto_del;
        ctx->app->prefer_ml_nvenc = ml_nvenc;
        ctx->app->auto_config_all_passes = auto_all_passes;
        if (new_fps) ctx->app->recording_fps = new_fps;
    }
    if (new_fps) InterlockedExchange(&cfg->target_rec_fps, static_cast<LONG>(new_fps));

    LRESULT mode_idx = SendMessageW(GetDlgItem(ctx->hwnd, IDC_MODE_COMBO), CB_GETCURSEL, 0, 0);
    if (!dev_mode && mode_idx == static_cast<LRESULT>(DepthMode::RawFloat32)) mode_idx = 0;
    if (mode_idx >= 0 && mode_idx <= 3) {
        InterlockedExchange(&cfg->depth_mode, static_cast<LONG>(mode_idx));
        InterlockedExchange(&cfg->ml_capture_mode, mode_idx == static_cast<LRESULT>(DepthMode::RawFloat32) ? 1 : 0);
    }
    const bool depth_en = (IsDlgButtonChecked(ctx->hwnd, IDC_CHK_DEPTH) == BST_CHECKED);
    const bool prev_en = (IsDlgButtonChecked(ctx->hwnd, IDC_CHK_PREVIEW) == BST_CHECKED);
    InterlockedExchange(&cfg->depth_enabled, depth_en ? 1 : 0);
    InterlockedExchange(&cfg->linearize, IsDlgButtonChecked(ctx->hwnd, IDC_CHK_LINEAR) == BST_CHECKED ? 1 : 0);
    InterlockedExchange(&cfg->reversed_z, IsDlgButtonChecked(ctx->hwnd, IDC_CHK_REVZ) == BST_CHECKED ? 1 : 0);
    InterlockedExchange(&cfg->flip_depth_y, IsDlgButtonChecked(ctx->hwnd, IDC_CHK_FLIP_Y) == BST_CHECKED ? 1 : 0);
    InterlockedExchange(&cfg->overlay_enabled, IsDlgButtonChecked(ctx->hwnd, IDC_CHK_OVERLAY) == BST_CHECKED ? 1 : 0);
    ctx->app->show_preview.store(depth_en && prev_en);
    if (!depth_en || !prev_en) {
        std::lock_guard lock(ctx->app->preview_mutex);
        clear_preview_locked(*ctx->app);
    }

    const LRESULT corner_idx = SendMessageW(GetDlgItem(ctx->hwnd, IDC_CORNER_COMBO), CB_GETCURSEL, 0, 0);
    if (corner_idx >= 0 && corner_idx <= 3) {
        InterlockedExchange(&cfg->overlay_corner, static_cast<LONG>(corner_idx));
    }

    wchar_t zbuf[32]{};
    GetWindowTextW(GetDlgItem(ctx->hwnd, IDC_EDIT_ZNEAR), zbuf, 32);
    if (zbuf[0]) {
        const float zn = static_cast<float>(_wtof(zbuf));
        if (zn > 0.0f) write_z_near(cfg, zn);
    }
    GetWindowTextW(GetDlgItem(ctx->hwnd, IDC_EDIT_ZFAR), zbuf, 32);
    if (zbuf[0]) {
        const float zf = static_cast<float>(_wtof(zbuf));
        if (zf > read_z_near(cfg)) write_z_far(cfg, zf);
    }

    const uint32_t slider_quality = static_cast<uint32_t>(SendMessageW(GetDlgItem(ctx->hwnd, IDC_SLIDER_QUAL), TBM_GETPOS, 0, 0));
    ctx->app->h264_quality = slider_quality;
    ctx->committed_quality = slider_quality;
    const bool profile_changed =
        cfg->depth_mode != old_mode || cfg->depth_enabled != old_depth ||
        cfg->linearize != old_linearize || cfg->reversed_z != old_reversed_z ||
        cfg->flip_depth_y != old_flip_y ||
        read_z_near(cfg) != old_near || read_z_far(cfg) != old_far ||
        (new_fps && new_fps != old_fps) ||
        slider_quality != old_quality ||
        extra_changed;
    if (profile_changed) {
        InterlockedIncrement(&cfg->capture_generation);
        std::lock_guard lock(ctx->app->preview_mutex);
        clear_preview_locked(*ctx->app);
    }
}

bool is_active(RecordingStatus status) {
    return status == RecordingStatus::Starting || status == RecordingStatus::Recording ||
           status == RecordingStatus::Saving;
}

RecordingStatus recording_status(RecorderAppState& app) {
    std::lock_guard lock(app.recording.mutex);
    return app.recording.status;
}

void toggle_recording(UiContext* ctx) {
    cancel_auto_config_scan(ctx);
    if (is_active(recording_status(*ctx->app))) {
        stop_recording(*ctx->app);
    } else {
        sync_ui_to_config(ctx);
        start_recording(*ctx->app);
    }
}

void set_target(UiContext* ctx, LONG pid, LONG window_index = -1) {
    cancel_auto_config_scan(ctx);
    auto* cfg = ctx->app->config_view.get();
    InterlockedExchange(&cfg->target_pid, -1);
    InterlockedIncrement(&cfg->capture_generation);
    InterlockedExchange(&cfg->hooked_pid, 0);
    InterlockedExchange(&cfg->active_backend, 0);
    InterlockedExchange(&cfg->candidate_depth_count, 0);
    InterlockedExchange(&cfg->swapchain_count, 0);
    InterlockedExchange(&cfg->selected_swapchain_index, window_index);
    write_observed_clear_depth(cfg, std::numeric_limits<float>::quiet_NaN());
    ctx->manual_target = {};
    ctx->selected_target = {};
    ctx->attached_at = pid >= 0 ? GetTickCount64() : 0;
    ctx->auto_configured_backend = 0;
    ctx->vulkan_layer_missing = false;
    InterlockedExchange(&cfg->target_pid, pid);
    {
        std::lock_guard lock(ctx->app->preview_mutex);
        clear_preview_locked(*ctx->app);
    }
    std::lock_guard lock(ctx->app->recording.mutex);
    ctx->app->recording.status = RecordingStatus::Idle;
    ctx->app->recording.message.clear();
    ctx->app->recording.folder.clear();
}

void update_status(UiContext* ctx) {
    auto& app = *ctx->app;
    auto* cfg = app.config_view.get();
    std::wstring message;
    RecordingStatus status;
    bool has_output_folder;
    {
        std::lock_guard lock(app.recording.mutex);
        status = app.recording.status;
        message = app.recording.message;
        has_output_folder = !app.recording.folder.empty();
    }
    if (!is_active(status) && cfg->active_backend != 0 && cfg->active_backend != ctx->auto_configured_backend && !ctx->scan.active) {
        bool has_preview_samples = false;
        {
            std::lock_guard lock(app.preview_mutex);
            has_preview_samples = !app.preview_raw_depth.empty();
        }
        if (has_preview_samples || !app.show_preview.load() || cfg->depth_enabled == 0) {
            ctx->auto_configured_backend = cfg->active_backend;
            run_auto_config(ctx, has_preview_samples, false);
        }
    }

    const int64_t now = qpc_now();
    const int64_t frequency = qpc_frequency();
    const bool valid_pair = cfg->selected_swapchain_index >= 0 && app.ready_generation == cfg->capture_generation &&
                       now - app.ready_qpc.load() < frequency;
    const bool ready = valid_pair && app.encoder_ready_generation == cfg->capture_generation;
    std::wstring label;
    switch (status) {
        case RecordingStatus::Starting: label = L"Starting\u2026"; break;
        case RecordingStatus::Recording:
            switch (static_cast<RecordingActivity>(cfg->recording_activity)) {
                case RecordingActivity::WaitingForCapture: label = L"Waiting for capture"; break;
                case RecordingActivity::EncoderStalled: label = L"Encoder stalled"; break;
                default: label = L"Recording"; break;
            }
            break;
        case RecordingStatus::Saving: label = L"Saving\u2026"; break;
        case RecordingStatus::Saved: label = L"Saved"; break;
        case RecordingStatus::Failed: label = L"Recording error"; break;
        default: {
            const wchar_t* bname = cfg->active_backend == 1 ? L"DX11" : cfg->active_backend == 2 ? L"OpenGL" : cfg->active_backend == 3 ? L"Vulkan" : cfg->active_backend == 4 ? L"DX12" : nullptr;
            if (ready) label = bname ? (std::wstring(L"Ready (") + bname + L")") : L"Ready";
            else if (valid_pair && app.encoder_failed_generation == cfg->capture_generation)
                label = L"The bundled encoder could not prepare this recording profile.";
            else if (valid_pair) label = L"Preparing encoder\u2026";
            else if (ctx->listed_windows.size() > 1 && cfg->selected_swapchain_index < 0) label = L"Choose a target window";
            else if (ctx->attached_at && ctx->listed_windows.empty() && ctx->vulkan_layer_missing) {
                label = is_vulkan_implicit_layer_registered()
                    ? L"Vulkan layer not loaded in target. Relaunch the game so it loads, or use Launch EXE."
                    : L"Vulkan layer not loaded. Enable 'Vulkan Implicit Layer (Attach)' in Settings & relaunch, or use Launch EXE.";
            } else if (ctx->attached_at && ctx->listed_windows.empty() && GetTickCount64() - ctx->attached_at > 6000) {
                label = is_vulkan_implicit_layer_registered()
                    ? L"No compatible window found. For Vulkan, relaunch the game or use Launch EXE."
                    : L"No compatible window found. For Vulkan, enable Implicit Layer in Settings & relaunch, or use Launch EXE.";
            } else if (ctx->attached_at) label = cfg->depth_enabled ? L"Waiting for color and depth" : L"Waiting for color";
            else label = L"Attach to a process";
            break;
        }
    }
    if (!message.empty()) label += L"  " + message;
    SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_LBL_STATUS), label.c_str());
    const bool active = is_active(status);
    const bool saving = status == RecordingStatus::Saving;
    SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_BTN_RECORD), saving ? L"Saving\u2026" : active ? L"Stop Recording" : L"Start Recording");
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_BTN_RECORD), !saving && (active || ready));
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_BTN_OPEN), has_output_folder &&
                 (status == RecordingStatus::Saved || status == RecordingStatus::Failed));
    const LONG cand_count = cfg->candidate_depth_count;
    const std::wstring cycle_label = (cfg->depth_enabled && cand_count > 0)
        ? L"Cycle Depth Buffer (" + std::to_wstring((cfg->selected_depth_index % cand_count) + 1) + L"/" + std::to_wstring(cand_count) + L")"
        : L"Cycle Depth Buffer";
    HWND cycle_btn = GetDlgItem(ctx->hwnd, IDC_BTN_CYCLE_DEPTH);
    wchar_t cur_cycle[64]{};
    GetWindowTextW(cycle_btn, cur_cycle, 64);
    if (cycle_label != cur_cycle) SetWindowTextW(cycle_btn, cycle_label.c_str());
    for (const int id : {IDC_PROC_COMBO, IDC_BTN_ATTACH, IDC_BTN_DETACH, IDC_BTN_LAUNCH, IDC_BTN_CYCLE_DEPTH,
                         IDC_CHK_LINEAR, IDC_CHK_REVZ, IDC_CHK_FLIP_Y, IDC_EDIT_ZNEAR, IDC_EDIT_ZFAR, IDC_SLIDER_ZNEAR,
                         IDC_SLIDER_ZFAR, IDC_BTN_AUTOCONFIG, IDC_CHK_AUTO_ALL_PASSES, IDC_RECFPS_COMBO, IDC_MODE_COMBO, IDC_CHK_DEPTH,
                         IDC_EDIT_OUTDIR, IDC_BTN_BROWSE, IDC_SLIDER_QUAL, IDC_CHK_OVERLAY, IDC_CORNER_COMBO,
                         IDC_CHK_PREVIEW, IDC_HK_RECORD, IDC_BTN_APPLY_HK, IDC_CHK_DROP_DEAD, IDC_EDIT_FFMPEG,
                         IDC_CHK_VK_LAYER, IDC_CHK_DEV_MODE}) {
        EnableWindow(GetDlgItem(ctx->hwnd, id), !active);
    }
    const bool dev_on = app.dev_mode;
    const bool autopack_on = dev_on && app.auto_pack_ml;
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_EDIT_SHARDS_DIR), !active && dev_on);
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_BTN_BROWSE_SHARDS), !active && dev_on);
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_CHK_AUTOPACK), !active && dev_on);
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_CHK_AUTODELETE_RAW), !active && autopack_on);
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_CHK_ML_NVENC), !active && dev_on);

    {
        int pct = 0;
        bool pack_busy = false;
        std::wstring pack_status;
        {
            std::lock_guard plock(app.autopack.mutex);
            pct = app.autopack.progress_pct;
            pack_busy = app.autopack.packing || !app.autopack.queue.empty();
            pack_status = app.autopack.status_text;
            if (app.autopack.paused_for_recording && pack_busy) {
                pack_status = L"Paused (recording) \u2014 " + pack_status;
            }
        }
        EnableWindow(GetDlgItem(ctx->hwnd, IDC_BTN_CANCEL_PACK), pack_busy);
        if (pct != ctx->last_pack_pct) {
            ctx->last_pack_pct = pct;
            SendMessageW(GetDlgItem(ctx->hwnd, IDC_PRG_AUTOPACK), PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            SendMessageW(GetDlgItem(ctx->hwnd, IDC_PRG_AUTOPACK), PBM_SETPOS, static_cast<WPARAM>(pct), 0);
        }
        if (pack_status != ctx->last_pack_status) {
            ctx->last_pack_status = pack_status;
            SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_LBL_PACK_STATUS), pack_status.c_str());
        }
    }
    const bool process_selected = SendMessageW(GetDlgItem(ctx->hwnd, IDC_PROC_COMBO), CB_GETCURSEL, 0, 0) >= 0;
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_BTN_ATTACH), !active && process_selected);
    EnableWindow(GetDlgItem(ctx->hwnd, IDC_SWAP_COMBO), !active && ctx->listed_windows.size() > 1);
    wchar_t stats[256]{};
    const LONG present_rate = status == RecordingStatus::Recording ? app.present_fps_x10.load() : cfg->current_fps_x10;
    swprintf_s(stats, L"Game %.0f FPS   |   Unique %.0f FPS   |   Received %llu   |   Unique %llu   |   Output %llu",
               present_rate / 10.0, cfg->actual_rec_fps_x10 / 10.0,
               static_cast<unsigned long long>(app.received_pairs.load()),
               static_cast<unsigned long long>(app.unique_written_pairs.load()),
               static_cast<unsigned long long>(app.written_pairs.load()));
    SetWindowTextW(GetDlgItem(ctx->hwnd, IDC_LBL_STATS), stats);
}

void refresh_windows(UiContext* ctx) {
    auto* cfg = ctx->app->config_view.get();
    const LONG count = std::clamp<LONG>(static_cast<LONG>(cfg->swapchain_count), 0, kMaxSwapchains);
    std::vector<TargetWindow> windows;
    for (LONG i = 0; i < count; ++i) {
        SwapchainInfo entry{};
        if (!read_swapchain_info(cfg, i, entry) || !entry.id) continue;
        const auto window = reinterpret_cast<HWND>(static_cast<uintptr_t>(entry.window));
        if (window && !IsWindow(window)) continue;
        windows.push_back({swapchain_target(entry), i, entry.width, entry.height});
    }
    LONG selected = cfg->selected_swapchain_index;
    const LONG previous = selected;
    const auto previous_target = ctx->selected_target;
    if (!is_active(recording_status(*ctx->app))) {
        const auto manual = std::find_if(windows.begin(), windows.end(), [&](const auto& entry) {
            return entry.target == ctx->manual_target;
        });
        if (manual == windows.end()) ctx->manual_target = {};
        selected = ctx->manual_target ? manual->index : largest_swapchain_index(*cfg);
        const auto current = std::find_if(windows.begin(), windows.end(), [&](const auto& entry) {
            SwapchainInfo cur{};
            return entry.index == selected && read_swapchain_info(cfg, entry.index, cur) && swapchain_target(cur) == entry.target;
        });
        if (current == windows.end()) selected = -1;
        ctx->selected_target = current == windows.end() ? SwapchainTarget{} : current->target;
        if (selected != previous || ctx->selected_target != previous_target) {
            InterlockedExchange(&cfg->selected_swapchain_index, selected);
            InterlockedIncrement(&cfg->capture_generation);
            std::lock_guard lock(ctx->app->preview_mutex);
            clear_preview_locked(*ctx->app);
            if (selected >= 0 && current != windows.end()) {
                ctx->app->log.write("UI", "Target window selected: [%ld] %ux%u (windows=%zu)",
                                    selected, current->width, current->height, windows.size());
            }
        }
    }
    if (windows == ctx->listed_windows && selected == previous && ctx->selected_target == previous_target) return;

    ctx->listed_windows = std::move(windows);
    const HWND combo = GetDlgItem(ctx->hwnd, IDC_SWAP_COMBO);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < ctx->listed_windows.size(); ++i) {
        const auto& entry = ctx->listed_windows[i];
        wchar_t title[96]{}, label[144]{};
        const HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(entry.target.window));
        if (window) GetWindowTextW(window, title, static_cast<int>(std::size(title)));
        swprintf_s(label, L"%s  (%u x %u)", title[0] ? title : L"Untitled window", entry.width, entry.height);
        const LRESULT row = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        if (row < 0) continue;
        SendMessageW(combo, CB_SETITEMDATA, row, i);
        if (entry.index == selected && entry.target == ctx->selected_target) SendMessageW(combo, CB_SETCURSEL, row, 0);
    }
}
HWND add_ctrl(HWND parent, HFONT font, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND ctrl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                                parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return ctrl;
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ctx = reinterpret_cast<UiContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            ctx = static_cast<UiContext*>(cs->lpCreateParams);
            ctx->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));

            load_settings_ini(*ctx->app, ctx->app->config_view.get());
            ctx->committed_quality = ctx->app->h264_quality.load();
            SharedConfig* cfg = ctx->app->config_view.get();
            {
                wchar_t exe_buf[MAX_PATH]{};
                GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
                const auto exe_dir = std::filesystem::path(exe_buf).parent_path();
                std::error_code ec;
                const bool has_ffmpeg = !VideoEncoder::find_ffmpeg().empty();
                const bool has_packer = std::filesystem::is_regular_file(exe_dir / L"drd_packer.exe", ec);
                ctx->app->log.write("UI", "Config: dev=%d mode=%ld fps=%u depth=%ld qual=%u%% drop_dead=%d autopack=%d autodel=%d ml_nvenc=%d",
                                    ctx->app->dev_mode ? 1 : 0, cfg ? cfg->depth_mode : 0L, ctx->app->recording_fps,
                                    cfg ? cfg->depth_enabled : 1L, ctx->app->h264_quality.load(),
                                    ctx->app->drop_dead_frames ? 1 : 0, ctx->app->auto_pack_ml ? 1 : 0,
                                    ctx->app->auto_delete_raw_clip ? 1 : 0, ctx->app->prefer_ml_nvenc ? 1 : 0);
                ctx->app->log.write("UI", "Tools: ffmpeg=%s drd_packer=%s vk_implicit_layer=%d",
                                    has_ffmpeg ? "ok" : "MISSING", has_packer ? "ok" : "missing",
                                    is_vulkan_implicit_layer_registered() ? 1 : 0);
                ctx->app->log.write_w("UI", L"Output dir: " + ctx->app->output_dir);
                if (ctx->app->dev_mode) ctx->app->log.write_w("UI", L"Shards dir: " + ctx->app->shards_dir);
            }

            NONCLIENTMETRICSW ncm{sizeof(ncm)};
            SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
            ctx->font = CreateFontIndirectW(&ncm.lfMessageFont);
            LOGFONTW bold_lf = ncm.lfMessageFont;
            bold_lf.lfWeight = FW_BOLD;
            ctx->bold_font = CreateFontIndirectW(&bold_lf);

            HWND tab = add_ctrl(hwnd, ctx->font, WC_TABCONTROLW, L"", 0, 8, 6, 614, 280, IDC_TAB_MAIN);
            TCITEMW tie{};
            tie.mask = TCIF_TEXT;
            tie.pszText = const_cast<wchar_t*>(L"Capture");
            TabCtrl_InsertItem(tab, 0, &tie);
            tie.pszText = const_cast<wchar_t*>(L"Settings");
            TabCtrl_InsertItem(tab, 1, &tie);
            tie.pszText = const_cast<wchar_t*>(L"Dev");
            TabCtrl_InsertItem(tab, 2, &tie);
            tie.pszText = const_cast<wchar_t*>(L"Log");
            TabCtrl_InsertItem(tab, 3, &tie);

            auto cap = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
                HWND c = add_ctrl(hwnd, ctx->font, cls, text, style, x, y + 26, w, h, id);
                ctx->capture_ctrls.push_back(c);
                return c;
            };
            auto set = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
                HWND c = add_ctrl(hwnd, ctx->font, cls, text, style, x, y + 26, w, h, id);
                ctx->settings_ctrls.push_back(c);
                return c;
            };

            // --- Capture Tab ---
            cap(L"STATIC", L"Target Process:", 0, 12, 14, 100, 20, 0);
            cap(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 115, 10, 250, 240, IDC_PROC_COMBO);
            cap(L"BUTTON", L"Attach", 0, 372, 10, 68, 24, IDC_BTN_ATTACH);
            cap(L"BUTTON", L"Detach", 0, 446, 10, 68, 24, IDC_BTN_DETACH);
            cap(L"BUTTON", L"Launch EXE...", 0, 520, 10, 96, 24, IDC_BTN_LAUNCH);

            cap(L"STATIC", L"Target Window:", 0, 12, 48, 100, 20, 0);
            cap(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 115, 44, 501, 200, IDC_SWAP_COMBO);

            HWND c_lin = cap(L"BUTTON", L"Linearize (Gray8/Phase)", BS_AUTOCHECKBOX, 12, 82, 175, 22, IDC_CHK_LINEAR);
            HWND c_rev = cap(L"BUTTON", L"Reversed-Z", BS_AUTOCHECKBOX, 200, 82, 110, 22, IDC_CHK_REVZ);
            HWND c_fly = cap(L"BUTTON", L"Flip Depth Y", BS_AUTOCHECKBOX, 320, 82, 115, 22, IDC_CHK_FLIP_Y);
            SendMessageW(c_lin, BM_SETCHECK, BST_CHECKED, 0);
            SendMessageW(c_rev, BM_SETCHECK, BST_CHECKED, 0);
            SendMessageW(c_fly, BM_SETCHECK, (cfg && cfg->flip_depth_y) ? BST_CHECKED : BST_UNCHECKED, 0);

            cap(L"STATIC", L"Z-Near:", 0, 12, 116, 52, 20, 0);
            cap(L"EDIT", L"0.100", WS_BORDER | ES_AUTOHSCROLL, 66, 113, 80, 22, IDC_EDIT_ZNEAR);
            HWND s_zn = cap(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS, 12, 138, 190, 24, IDC_SLIDER_ZNEAR);
            SendMessageW(s_zn, TBM_SETRANGE, TRUE, MAKELONG(0, 1000));
            SendMessageW(s_zn, TBM_SETPOS, TRUE, znear_to_slider(0.1f));

            cap(L"STATIC", L"Z-Far:", 0, 220, 116, 46, 20, 0);
            cap(L"EDIT", L"500.0", WS_BORDER | ES_AUTOHSCROLL, 268, 113, 86, 22, IDC_EDIT_ZFAR);
            HWND s_zf = cap(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS, 220, 138, 190, 24, IDC_SLIDER_ZFAR);
            SendMessageW(s_zf, TBM_SETRANGE, TRUE, MAKELONG(0, 1000));
            SendMessageW(s_zf, TBM_SETPOS, TRUE, zfar_to_slider(500.0f));

            cap(L"BUTTON", L"Auto Config", 0, 422, 118, 108, 34, IDC_BTN_AUTOCONFIG);
            HWND c_allp = cap(L"BUTTON", L"All passes", BS_AUTOCHECKBOX | WS_TABSTOP, 536, 124, 80, 22, IDC_CHK_AUTO_ALL_PASSES);
            SendMessageW(c_allp, BM_SETCHECK, ctx->app->auto_config_all_passes ? BST_CHECKED : BST_UNCHECKED, 0);

            cap(L"BUTTON", L"Start Recording", BS_DEFPUSHBUTTON, 12, 194, 295, 34, IDC_BTN_RECORD);
            cap(L"BUTTON", L"Cycle Depth Buffer", 0, 321, 194, 160, 34, IDC_BTN_CYCLE_DEPTH);
            cap(L"STATIC", L"FPS", 0, 492, 202, 28, 22, 0);
            HWND fps_cb = cap(L"COMBOBOX", L"", CBS_DROPDOWN | WS_VSCROLL, 525, 198, 91, 130, IDC_RECFPS_COMBO);

            // --- Settings Tab (Persistent via depth_recorder.ini) ---
            set(L"STATIC", L"Output Folder:", 0, 14, 16, 100, 20, 0);
            set(L"EDIT", ctx->app->output_dir.c_str(), WS_BORDER | ES_AUTOHSCROLL, 125, 13, 412, 22, IDC_EDIT_OUTDIR);
            set(L"BUTTON", L"Browse...", 0, 544, 12, 70, 24, IDC_BTN_BROWSE);

            set(L"STATIC", L"Depth mode:", 0, 14, 48, 105, 20, 0);
            set(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 125, 44, 255, 120, IDC_MODE_COMBO);
            rebuild_depth_mode_combo(ctx);

            HWND c_vk = set(L"BUTTON", L"Vulkan Implicit Layer (Attach)", BS_AUTOCHECKBOX | WS_TABSTOP, 392, 46, 222, 22, IDC_CHK_VK_LAYER);
            SendMessageW(c_vk, BM_SETCHECK, is_vulkan_implicit_layer_registered() ? BST_CHECKED : BST_UNCHECKED, 0);
            EnableWindow(c_vk, !find_vulkan_layer_manifest().empty());

            for (const wchar_t* fopt : {L"24", L"30", L"60", L"120", L"144"}) {
                SendMessageW(fps_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(fopt));
            }
            SetWindowTextW(fps_cb, std::to_wstring(ctx->app->recording_fps).c_str());

            HWND c_dep = set(L"BUTTON", L"Enable Depth Pass", BS_AUTOCHECKBOX, 14, 80, 140, 22, IDC_CHK_DEPTH);
            HWND c_ovl = set(L"BUTTON", L"In-Game FPS Overlay", BS_AUTOCHECKBOX, 165, 80, 155, 22, IDC_CHK_OVERLAY);
            HWND c_prv = set(L"BUTTON", L"Live Depth Preview", BS_AUTOCHECKBOX, 330, 80, 145, 22, IDC_CHK_PREVIEW);
            SendMessageW(c_dep, BM_SETCHECK, (!cfg || cfg->depth_enabled) ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageW(c_ovl, BM_SETCHECK, (!cfg || cfg->overlay_enabled) ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageW(c_prv, BM_SETCHECK, ctx->app->show_preview ? BST_CHECKED : BST_UNCHECKED, 0);

            HWND corner_cb = set(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 480, 78, 134, 120, IDC_CORNER_COMBO);
            SendMessageW(corner_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Top-Left"));
            SendMessageW(corner_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Top-Right"));
            SendMessageW(corner_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Bottom-Left"));
            SendMessageW(corner_cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Bottom-Right"));
            SendMessageW(corner_cb, CB_SETCURSEL, cfg ? cfg->overlay_corner : 0, 0);

            set(L"STATIC", L"H.264 Quality:", 0, 14, 114, 100, 20, 0);
            HWND s_qual = set(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS, 125, 110, 200, 24, IDC_SLIDER_QUAL);
            SendMessageW(s_qual, TBM_SETRANGE, TRUE, MAKELONG(1, 100));
            SendMessageW(s_qual, TBM_SETPOS, TRUE, static_cast<LPARAM>(ctx->app->h264_quality));
            wchar_t qbuf[16]{};
            swprintf_s(qbuf, L"%u%%", ctx->app->h264_quality.load());
            set(L"STATIC", qbuf, 0, 330, 114, 50, 20, IDC_LBL_QUAL);

            HWND drop_dead = set(L"BUTTON", L"Drop dead frames", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 145, 150, 22, IDC_CHK_DROP_DEAD);
            SendMessageW(drop_dead, BM_SETCHECK, ctx->app->drop_dead_frames ? BST_CHECKED : BST_UNCHECKED, 0);
            set(L"STATIC", L"Skips missing frames in both videos. Playback may be shorter.", 0, 170, 147, 444, 20, 0);

            set(L"STATIC", L"Record Keybind:", 0, 14, 184, 105, 20, 0);
            HWND hk_rec = set(HOTKEY_CLASSW, L"", WS_BORDER, 125, 180, 180, 24, IDC_HK_RECORD);
            SendMessageW(hk_rec, HKM_SETHOTKEY,
                         MAKEWORD(ctx->app->hotkey_record_vk, win32_mods_to_hk(ctx->app->hotkey_record_mod)), 0);

            set(L"BUTTON", L"Apply & Save Settings", 0, 320, 178, 294, 28, IDC_BTN_APPLY_HK);

            set(L"STATIC", L"Extra FFmpeg:", 0, 14, 219, 105, 20, 0);
            set(L"EDIT", ctx->app->extra_ffmpeg_flags.c_str(), WS_BORDER | ES_AUTOHSCROLL, 125, 216, 489, 22, IDC_EDIT_FFMPEG);

            // --- Dev Tab (Persistent via depth_recorder.ini) ---
            auto dev = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
                HWND c = add_ctrl(hwnd, ctx->font, cls, text, style, x, y + 26, w, h, id);
                ctx->dev_ctrls.push_back(c);
                return c;
            };
            HWND c_dev = dev(L"BUTTON", L"Enable Developer Mode", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 16, 175, 22, IDC_CHK_DEV_MODE);
            SendMessageW(c_dev, BM_SETCHECK, ctx->app->dev_mode ? BST_CHECKED : BST_UNCHECKED, 0);
            HWND lbl_warn = dev(L"STATIC", L"TYPICAL USERS DO NOT NEED THIS", 0, 198, 18, 405, 20, IDC_LBL_DEV_WARN);
            if (ctx->bold_font) SendMessageW(lbl_warn, WM_SETFONT, reinterpret_cast<WPARAM>(ctx->bold_font), TRUE);

            dev(L"STATIC", L"Shards Folder:", 0, 14, 52, 100, 20, 0);
            dev(L"EDIT", ctx->app->shards_dir.c_str(), WS_BORDER | ES_AUTOHSCROLL, 125, 49, 412, 22, IDC_EDIT_SHARDS_DIR);
            dev(L"BUTTON", L"Browse...", 0, 544, 48, 70, 24, IDC_BTN_BROWSE_SHARDS);

            HWND c_ap = dev(L"BUTTON", L"Auto-pack ML clips after recording", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 88, 280, 22, IDC_CHK_AUTOPACK);
            SendMessageW(c_ap, BM_SETCHECK, ctx->app->auto_pack_ml ? BST_CHECKED : BST_UNCHECKED, 0);
            HWND prg = dev(PROGRESS_CLASSW, L"", PBS_SMOOTH, 14, 116, 518, 20, IDC_PRG_AUTOPACK);
            SendMessageW(prg, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            SendMessageW(prg, PBM_SETPOS, 0, 0);
            dev(L"BUTTON", L"Cancel", 0, 538, 114, 76, 24, IDC_BTN_CANCEL_PACK);
            dev(L"STATIC", L"Idle", 0, 14, 140, 600, 20, IDC_LBL_PACK_STATUS);

            HWND c_del = dev(L"BUTTON", L"Auto-delete raw clip folder once packing completes", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 174, 360, 22, IDC_CHK_AUTODELETE_RAW);
            SendMessageW(c_del, BM_SETCHECK, ctx->app->auto_delete_raw_clip ? BST_CHECKED : BST_UNCHECKED, 0);
            dev(L"STATIC", L"Deletes raw clip only after drd_packer exits cleanly with >= 1 valid micro-clip.", 0, 34, 196, 575, 18, 0);

            HWND c_nvenc = dev(L"BUTTON", L"Prefer GPU NVENC for ML (0% CPU; use for CPU-bound games, off for 100%-GPU games)", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 220, 595, 22, IDC_CHK_ML_NVENC);
            SendMessageW(c_nvenc, BM_SETCHECK, ctx->app->prefer_ml_nvenc ? BST_CHECKED : BST_UNCHECKED, 0);

            // --- Log Tab ---
            auto log_ctrl = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
                HWND c = add_ctrl(hwnd, ctx->font, cls, text, style, x, y + 26, w, h, id);
                ctx->log_ctrls.push_back(c);
                return c;
            };
            HWND log_edit = log_ctrl(
                L"EDIT", L"",
                WS_BORDER | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
                12, 10, 590, 206, IDC_EDIT_LOG);
            SendMessageW(log_edit, EM_SETLIMITTEXT, 262144, 0);
            log_ctrl(L"BUTTON", L"Clear", 0, 12, 222, 90, 24, IDC_BTN_LOG_CLEAR);
            log_ctrl(L"BUTTON", L"Copy All", 0, 110, 222, 100, 24, IDC_BTN_LOG_COPY);
            log_ctrl(L"BUTTON", L"Open Log File", 0, 218, 222, 120, 24, IDC_BTN_LOG_OPEN);
            refresh_log_box(ctx);

            // Shared Status Bar & Live Depth Preview
            add_ctrl(hwnd, ctx->font, L"STATIC", L"Attach to a process", SS_SUNKEN, 12, 294, 715, 42, IDC_LBL_STATUS);
            add_ctrl(hwnd, ctx->font, L"BUTTON", L"Open folder", 0, 738, 294, 133, 28, IDC_BTN_OPEN);
            add_ctrl(hwnd, ctx->font, L"STATIC", L"", 0, 12, 339, 859, 24, IDC_LBL_STATS);
            update_status(ctx);
            add_ctrl(hwnd, ctx->font, L"STATIC", L"Depth Preview:", 0, 632, 8, 240, 18, 0);
            add_ctrl(hwnd, ctx->font, L"STATIC", L"", SS_OWNERDRAW | WS_BORDER, 632, 30, 240, 240, IDC_PREVIEW_BOX);

            switch_tab(ctx, 0);
            populate_processes(ctx);
            if (!RegisterHotKey(hwnd, kHotkeyRecordId, ctx->app->hotkey_record_mod, ctx->app->hotkey_record_vk)) {
                ctx->app->log.write("WARN", "Failed to register global record hotkey (vk=0x%X mod=0x%X err=%lu — another app may own it)",
                                    ctx->app->hotkey_record_vk, ctx->app->hotkey_record_mod,
                                    static_cast<unsigned long>(GetLastError()));
            }
            SetTimer(hwnd, kTimerId, 200, nullptr);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            if (reinterpret_cast<HWND>(lp) == GetDlgItem(hwnd, IDC_LBL_DEV_WARN)) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, RGB(180, 30, 30));
                SetBkMode(hdc, TRANSPARENT);
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
            }
            break;
        }
        case WM_HSCROLL: {
            if (is_active(recording_status(*ctx->app))) return 0;
            HWND src = reinterpret_cast<HWND>(lp);
            if (src == GetDlgItem(hwnd, IDC_SLIDER_ZNEAR)) {
                const float zn = slider_to_znear(static_cast<int>(SendMessageW(src, TBM_GETPOS, 0, 0)));
                wchar_t buf[32]{};
                swprintf_s(buf, L"%.3f", zn);
                SetWindowTextW(GetDlgItem(hwnd, IDC_EDIT_ZNEAR), buf);
                sync_ui_to_config(ctx);
            } else if (src == GetDlgItem(hwnd, IDC_SLIDER_ZFAR)) {
                const float zf = slider_to_zfar(static_cast<int>(SendMessageW(src, TBM_GETPOS, 0, 0)));
                wchar_t buf[32]{};
                swprintf_s(buf, L"%.1f", zf);
                SetWindowTextW(GetDlgItem(hwnd, IDC_EDIT_ZFAR), buf);
                sync_ui_to_config(ctx);
            } else if (src == GetDlgItem(hwnd, IDC_SLIDER_QUAL)) {
                const int pos = static_cast<int>(SendMessageW(src, TBM_GETPOS, 0, 0));
                wchar_t buf[16]{};
                swprintf_s(buf, L"%d%%", pos);
                SetWindowTextW(GetDlgItem(hwnd, IDC_LBL_QUAL), buf);
                if (LOWORD(wp) == TB_ENDTRACK) {
                    const uint32_t q = static_cast<uint32_t>(pos);
                    if (q != ctx->committed_quality) {
                        ctx->committed_quality = q;
                        ctx->app->h264_quality.store(q);
                        if (auto* cfg = ctx->app->config_view.get()) {
                            InterlockedIncrement(&cfg->capture_generation);
                            std::lock_guard lock(ctx->app->preview_mutex);
                            clear_preview_locked(*ctx->app);
                        }
                        save_settings_ini(*ctx->app, ctx->app->config_view.get());
                    }
                }
            }
            return 0;
        }
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm->idFrom == IDC_TAB_MAIN && nm->code == TCN_SELCHANGE) {
                switch_tab(ctx, TabCtrl_GetCurSel(nm->hwndFrom));
            }
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (is_active(recording_status(*ctx->app)) && id != IDC_BTN_RECORD) return 0;
            if (id == IDC_PROC_COMBO && code == CBN_DROPDOWN) {
                populate_processes(ctx);
            } else if (id == IDC_BTN_ATTACH) {
                const LRESULT idx = SendMessageW(GetDlgItem(hwnd, IDC_PROC_COMBO), CB_GETCURSEL, 0, 0);
                if (idx >= 0 && static_cast<size_t>(idx) < ctx->procs.size() &&
                    ctx->app->config_view.get()->target_pid != static_cast<LONG>(ctx->procs[idx].pid)) {
                    if (ctx->app->config_view.get()->target_pid > 0) InterlockedIncrement(&ctx->app->config_view.get()->unload_seq);
                    set_target(ctx, static_cast<LONG>(ctx->procs[idx].pid));
                    std::wstring err;
                    if (!inject_dll(ctx->procs[idx].pid, ctx->app->hook_dll_path, &err)) {
                        ctx->app->log.write_w("UI", L"Attach failed for PID " + std::to_wstring(ctx->procs[idx].pid) +
                                              L": " + (err.empty() ? L"inject_dll failed" : err));
                        set_target(ctx, -1);
                        MessageBoxW(hwnd, err.empty() ? L"This process could not be attached." : err.c_str(), L"Depth Recorder", MB_ICONERROR);
                    } else {
                        ctx->vulkan_layer_missing = process_has_vulkan_without_layer(ctx->procs[idx].pid);
                        ctx->app->log.write("UI", "Attached to PID %lu (vulkan_layer_missing=%d implicit_reg=%d)",
                                            ctx->procs[idx].pid, ctx->vulkan_layer_missing ? 1 : 0,
                                            is_vulkan_implicit_layer_registered() ? 1 : 0);
                    }
                }
            } else if (id == IDC_BTN_DETACH) {
                ctx->app->log.write("UI", "Detached from target");
                InterlockedIncrement(&ctx->app->config_view.get()->unload_seq);
                set_target(ctx, -1);
            } else if (id == IDC_SWAP_COMBO && code == CBN_SELCHANGE && !is_active(recording_status(*ctx->app))) {
                const HWND combo = GetDlgItem(hwnd, IDC_SWAP_COMBO);
                const LRESULT row = SendMessageW(combo, CB_GETCURSEL, 0, 0);
                const LRESULT listed = row >= 0 ? SendMessageW(combo, CB_GETITEMDATA, row, 0) : CB_ERR;
                if (listed >= 0 && static_cast<size_t>(listed) < ctx->listed_windows.size()) {
                    ctx->manual_target = ctx->listed_windows[listed].target;
                    refresh_windows(ctx);
                }
            } else if (id == IDC_BTN_OPEN) {
                std::wstring folder;
                std::wstring shards;
                {
                    std::lock_guard lock(ctx->app->recording.mutex);
                    folder = ctx->app->recording.folder;
                    shards = ctx->app->shards_dir;
                }
                std::error_code ec;
                if (!folder.empty() && std::filesystem::exists(folder, ec)) {
                    ShellExecuteW(hwnd, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else if (!shards.empty() && std::filesystem::exists(shards, ec)) {
                    ShellExecuteW(hwnd, L"open", shards.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            } else if (id == IDC_BTN_LAUNCH) {
                wchar_t file[MAX_PATH]{};
                OPENFILENAMEW ofn{sizeof(ofn)};
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"Executables (*.exe)\0*.exe\0All Files\0*.*\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn)) {
                    DWORD pid = 0;
                    std::wstring err;
                    ctx->app->log.write_w("UI", L"Launching EXE: " + std::wstring(file));
                    if (ctx->app->config_view.get()->target_pid > 0) InterlockedIncrement(&ctx->app->config_view.get()->unload_seq);
                    set_target(ctx, 0);
                    if (!launch_and_inject(file, ctx->app->hook_dll_path, pid, &err)) {
                        ctx->app->log.write_w("UI", L"Launch failed: " + (err.empty() ? L"launch_and_inject failed" : err));
                        set_target(ctx, -1);
                        MessageBoxW(hwnd, err.empty() ? L"Failed to launch target executable." : err.c_str(), L"Depth Recorder", MB_ICONERROR);
                    } else {
                        ctx->app->log.write("UI", "Launched & injected PID %lu", pid);
                    }
                }
            } else if (id == IDC_BTN_BROWSE) {
                BROWSEINFOW bi{};
                bi.hwndOwner = hwnd;
                bi.lpszTitle = L"Select Output Folder";
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                if (PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi)) {
                    wchar_t path[MAX_PATH]{};
                    if (SHGetPathFromIDListW(pidl, path)) {
                        SetWindowTextW(GetDlgItem(hwnd, IDC_EDIT_OUTDIR), path);
                        sync_ui_to_config(ctx);
                        save_settings_ini(*ctx->app, ctx->app->config_view.get());
                    }
                    CoTaskMemFree(pidl);
                }
            } else if (id == IDC_BTN_BROWSE_SHARDS) {
                BROWSEINFOW bi{};
                bi.hwndOwner = hwnd;
                bi.lpszTitle = L"Select Shards Output Folder";
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                if (PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi)) {
                    wchar_t path[MAX_PATH]{};
                    if (SHGetPathFromIDListW(pidl, path)) {
                        SetWindowTextW(GetDlgItem(hwnd, IDC_EDIT_SHARDS_DIR), path);
                        sync_ui_to_config(ctx);
                        save_settings_ini(*ctx->app, ctx->app->config_view.get());
                    }
                    CoTaskMemFree(pidl);
                }
            } else if (id == IDC_CHK_DEV_MODE) {
                const bool dev_on = IsDlgButtonChecked(hwnd, IDC_CHK_DEV_MODE) == BST_CHECKED;
                {
                    std::lock_guard lock(ctx->app->recording.mutex);
                    ctx->app->dev_mode = dev_on;
                }
                rebuild_depth_mode_combo(ctx);
                sync_ui_to_config(ctx);
                save_settings_ini(*ctx->app, ctx->app->config_view.get());
                update_status(ctx);
                ctx->app->log.write("UI", "Developer Mode %s (depth_mode=%ld)",
                                    dev_on ? "enabled" : "disabled",
                                    ctx->app->config_view.get() ? ctx->app->config_view.get()->depth_mode : 0L);
            } else if (id == IDC_BTN_RECORD) {
                toggle_recording(ctx);
            } else if (id == IDC_BTN_CYCLE_DEPTH) {
                if (auto* cfg = ctx->app->config_view.get()) {
                    InterlockedIncrement(&cfg->cycle_depth_seq);
                    InterlockedIncrement(&cfg->capture_generation);
                    ctx->app->log.write("UI", "Cycle depth buffer requested (candidates=%ld)", cfg->candidate_depth_count);
                }
            } else if (id == IDC_BTN_APPLY_HK) {
                sync_ui_to_config(ctx);
                const LRESULT r_hk = SendMessageW(GetDlgItem(hwnd, IDC_HK_RECORD), HKM_GETHOTKEY, 0, 0);
                if (LOWORD(r_hk) != 0) {
                    UnregisterHotKey(hwnd, kHotkeyRecordId);
                    ctx->app->hotkey_record_vk = LOBYTE(LOWORD(r_hk));
                    ctx->app->hotkey_record_mod = hk_mods_to_win32(HIBYTE(LOWORD(r_hk)));
                    if (!RegisterHotKey(hwnd, kHotkeyRecordId, ctx->app->hotkey_record_mod, ctx->app->hotkey_record_vk)) {
                        ctx->app->log.write("WARN", "Failed to register global record hotkey (vk=0x%X mod=0x%X err=%lu — another app may own it)",
                                            ctx->app->hotkey_record_vk, ctx->app->hotkey_record_mod,
                                            static_cast<unsigned long>(GetLastError()));
                    }
                }
                save_settings_ini(*ctx->app, ctx->app->config_view.get());
            } else if (id == IDC_BTN_AUTOCONFIG) {
                run_auto_config(ctx, true, true);
            } else if (id == IDC_BTN_CANCEL_PACK) {
                cancel_autopack(*ctx->app);
                update_status(ctx);
            } else if ((id == IDC_EDIT_ZNEAR || id == IDC_EDIT_ZFAR) && code == EN_KILLFOCUS) {
                sync_ui_to_config(ctx);
                if (auto* cfg = ctx->app->config_view.get()) {
                    set_z_controls(hwnd, read_z_near(cfg), read_z_far(cfg));
                }
            } else if ((id == IDC_EDIT_OUTDIR || id == IDC_EDIT_SHARDS_DIR || id == IDC_EDIT_FFMPEG) && code == EN_KILLFOCUS) {
                sync_ui_to_config(ctx);
                save_settings_ini(*ctx->app, ctx->app->config_view.get());
            } else if (id == IDC_RECFPS_COMBO && code == CBN_SELCHANGE) {
                const LRESULT sel = SendMessageW(GetDlgItem(hwnd, IDC_RECFPS_COMBO), CB_GETCURSEL, 0, 0);
                if (sel >= 0) {
                    wchar_t fbuf[16]{};
                    SendMessageW(GetDlgItem(hwnd, IDC_RECFPS_COMBO), CB_GETLBTEXT, sel, reinterpret_cast<LPARAM>(fbuf));
                    SetWindowTextW(GetDlgItem(hwnd, IDC_RECFPS_COMBO), fbuf);
                }
                sync_ui_to_config(ctx);
                save_settings_ini(*ctx->app, ctx->app->config_view.get());
            } else if ((id == IDC_RECFPS_COMBO && code == CBN_KILLFOCUS) ||
                       ((id == IDC_MODE_COMBO || id == IDC_CORNER_COMBO) && code == CBN_SELCHANGE) ||
                       id == IDC_CHK_DEPTH || id == IDC_CHK_LINEAR ||
                       id == IDC_CHK_REVZ || id == IDC_CHK_FLIP_Y || id == IDC_CHK_AUTO_ALL_PASSES || id == IDC_CHK_OVERLAY || id == IDC_CHK_PREVIEW || id == IDC_CHK_DROP_DEAD ||
                       id == IDC_CHK_AUTOPACK || id == IDC_CHK_AUTODELETE_RAW || id == IDC_CHK_ML_NVENC) {
                sync_ui_to_config(ctx);
                save_settings_ini(*ctx->app, ctx->app->config_view.get());
                update_status(ctx);
                if (id == IDC_MODE_COMBO || id == IDC_CHK_AUTOPACK || id == IDC_CHK_AUTODELETE_RAW || id == IDC_CHK_ML_NVENC || id == IDC_CHK_DEPTH) {
                    auto* cfg = ctx->app->config_view.get();
                    ctx->app->log.write("UI", "Settings updated: mode=%ld depth=%ld autopack=%d autodel=%d ml_nvenc=%d",
                                        cfg ? cfg->depth_mode : 0L, cfg ? cfg->depth_enabled : 1L,
                                        ctx->app->auto_pack_ml ? 1 : 0, ctx->app->auto_delete_raw_clip ? 1 : 0,
                                        ctx->app->prefer_ml_nvenc ? 1 : 0);
                }
            } else if (id == IDC_CHK_VK_LAYER) {
                const bool want = IsDlgButtonChecked(hwnd, IDC_CHK_VK_LAYER) == BST_CHECKED;
                if (!set_vulkan_implicit_layer_registered(want)) {
                    ctx->app->log.write("UI", "Failed to set Vulkan Implicit Layer (%d)", want ? 1 : 0);
                    MessageBoxW(hwnd, L"Could not update the HKCU Vulkan ImplicitLayers registry key.", L"Depth Recorder", MB_ICONERROR);
                } else {
                    ctx->app->log.write("UI", "Vulkan Implicit Layer %s", want ? "enabled" : "disabled");
                }
                CheckDlgButton(hwnd, IDC_CHK_VK_LAYER, is_vulkan_implicit_layer_registered() ? BST_CHECKED : BST_UNCHECKED);
            } else if (id == IDC_BTN_LOG_CLEAR) {
                ctx->app->log.clear_display();
                refresh_log_box(ctx);
            } else if (id == IDC_BTN_LOG_COPY) {
                HWND edit = GetDlgItem(hwnd, IDC_EDIT_LOG);
                const int len = GetWindowTextLengthW(edit);
                if (len > 0 && OpenClipboard(hwnd)) {
                    EmptyClipboard();
                    if (HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(len + 1) * sizeof(wchar_t))) {
                        if (auto* dst = static_cast<wchar_t*>(GlobalLock(hmem))) {
                            GetWindowTextW(edit, dst, len + 1);
                            GlobalUnlock(hmem);
                            SetClipboardData(CF_UNICODETEXT, hmem);
                        } else {
                            GlobalFree(hmem);
                        }
                    }
                    CloseClipboard();
                }
            } else if (id == IDC_BTN_LOG_OPEN) {
                const auto path = ctx->app->log.path();
                if (!path.empty()) ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return 0;
        }
        case WM_HOTKEY: {
            if (wp == kHotkeyRecordId) toggle_recording(ctx);
            return 0;
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (dis->CtlID == IDC_PREVIEW_BOX && ctx && ctx->app) {
                std::lock_guard lock(ctx->app->preview_mutex);
                FillRect(dis->hDC, &dis->rcItem, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                const int box_w = dis->rcItem.right - dis->rcItem.left;
                const int box_h = dis->rcItem.bottom - dis->rcItem.top;
                if (!ctx->app->preview_bgra.empty() && box_w > 0 && box_h > 0) {
                    const auto fit = fit_frame(ctx->app->preview_source_w, ctx->app->preview_source_h,
                                               static_cast<uint32_t>(box_w), static_cast<uint32_t>(box_h));
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = static_cast<LONG>(ctx->app->preview_w);
                    bmi.bmiHeader.biHeight = -static_cast<LONG>(ctx->app->preview_h);
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;
                    SetStretchBltMode(dis->hDC, COLORONCOLOR);
                    StretchDIBits(dis->hDC, dis->rcItem.left + static_cast<int>(fit.left), dis->rcItem.top + static_cast<int>(fit.top),
                                  static_cast<int>(fit.width), static_cast<int>(fit.height),
                                  0, 0, static_cast<int>(ctx->app->preview_w), static_cast<int>(ctx->app->preview_h),
                                  ctx->app->preview_bgra.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
                }
                return TRUE;
            }
            return FALSE;
        }
        case WM_TIMER: {
            if (wp == kScanTimerId) {
                tick_auto_config_scan(ctx);
                return 0;
            }
            refresh_windows(ctx);
            update_status(ctx);
            refresh_log_box(ctx);
            if (HWND pv = GetDlgItem(hwnd, IDC_PREVIEW_BOX)) {
                InvalidateRect(pv, nullptr, FALSE);
            }
            return 0;
        }
        case WM_DESTROY: {
            cancel_auto_config_scan(ctx);
            sync_ui_to_config(ctx);
            stop_recording(*ctx->app);
            save_settings_ini(*ctx->app, ctx->app->config_view.get());
            KillTimer(hwnd, kTimerId);
            UnregisterHotKey(hwnd, kHotkeyRecordId);
            if (ctx->font) DeleteObject(ctx->font);
            if (ctx->bold_font) DeleteObject(ctx->bold_font);
            ctx->app->running.store(false);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int run_win32_ui(HINSTANCE hInstance, RecorderAppState& app) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_HOTKEY_CLASS | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInstance;
    wc.hIcon = reinterpret_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = reinterpret_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"DepthRecorderMainWnd";
    RegisterClassExW(&wc);

    UiContext ctx{&app};
    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Depth Recorder",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 895, 404,
        nullptr, nullptr, hInstance, &ctx);
    if (!hwnd) return 1;

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

} // namespace dr
