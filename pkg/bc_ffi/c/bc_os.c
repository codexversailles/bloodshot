#include "bc_internal.h"
#include <wincrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <security.h>
#include <schannel.h>

static SRWLOCK g_err_lock = SRWLOCK_INIT;
static char g_last_error[512] = {0};

static SRWLOCK g_mutex_lock = SRWLOCK_INIT;
static HANDLE g_instance_mutex = NULL;

static SRWLOCK g_cpu_lock = SRWLOCK_INIT;
static bool g_cpu_has_prev = false;
static uint64_t g_prev_proc = 0;
static uint64_t g_prev_wall = 0;
static uint32_t g_last_cpu_tenths = 0;

void bc_set_last_error(const char *msg) {
    AcquireSRWLockExclusive(&g_err_lock);
    if (msg) {
        snprintf(g_last_error, sizeof(g_last_error), "%s", msg);
    } else {
        g_last_error[0] = '\0';
    }
    ReleaseSRWLockExclusive(&g_err_lock);
}

uint32_t bc_abi_version(void) {
    return BC_ABI_VERSION;
}

int32_t bc_query_version(BcVersion *out) {
    if (!out) return BC_ERR_NULL;
    out->abi = BC_ABI_VERSION;
    out->major = 0;
    out->minor = 1;
    out->patch = 0;
    return 0;
}

uint32_t bc_last_error_utf8(uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    AcquireSRWLockShared(&g_err_lock);
    size_t len = strlen(g_last_error);
    if (len > out_cap) len = out_cap;
    if (len > 0) memcpy(out_ptr, g_last_error, len);
    ReleaseSRWLockShared(&g_err_lock);
    return (uint32_t)len;
}

int32_t bc_dpapi_protect(const uint8_t *in_ptr, size_t in_len, uint8_t *out_ptr, size_t out_cap) {
    if (!in_ptr || !out_ptr) return BC_ERR_NULL;
    DATA_BLOB in_blob = { .cbData = (DWORD)in_len, .pbData = (BYTE *)in_ptr };
    DATA_BLOB out_blob = {0};
    if (!CryptProtectData(&in_blob, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
        bc_set_last_error("CryptProtectData failed");
        return BC_ERR_FAILED;
    }
    int32_t rc = BC_ERR_FAILED;
    if (out_blob.cbData <= out_cap) {
        memcpy(out_ptr, out_blob.pbData, out_blob.cbData);
        rc = (int32_t)out_blob.cbData;
    }
    LocalFree(out_blob.pbData);
    return rc;
}

int32_t bc_dpapi_unprotect(const uint8_t *in_ptr, size_t in_len, uint8_t *out_ptr, size_t out_cap) {
    if (!in_ptr || !out_ptr) return BC_ERR_NULL;
    DATA_BLOB in_blob = { .cbData = (DWORD)in_len, .pbData = (BYTE *)in_ptr };
    DATA_BLOB out_blob = {0};
    if (!CryptUnprotectData(&in_blob, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
        bc_set_last_error("CryptUnprotectData failed");
        return BC_ERR_FAILED;
    }
    int32_t rc = BC_ERR_FAILED;
    if (out_blob.cbData <= out_cap) {
        memcpy(out_ptr, out_blob.pbData, out_blob.cbData);
        rc = (int32_t)out_blob.cbData;
    }
    LocalFree(out_blob.pbData);
    return rc;
}

bool bc_shell_single_instance(const uint8_t *name_ptr, size_t name_len) {
    if (!name_ptr || name_len == 0) return false;
    AcquireSRWLockExclusive(&g_mutex_lock);
    if (g_instance_mutex) {
        ReleaseSRWLockExclusive(&g_mutex_lock);
        return true;
    }
    wchar_t wname[256];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)name_ptr, (int)name_len, wname, 255);
    if (n <= 0) {
        ReleaseSRWLockExclusive(&g_mutex_lock);
        return false;
    }
    wname[n] = L'\0';
    HANDLE h = CreateMutexW(NULL, FALSE, wname);
    if (!h) {
        ReleaseSRWLockExclusive(&g_mutex_lock);
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        ReleaseSRWLockExclusive(&g_mutex_lock);
        return false;
    }
    g_instance_mutex = h;
    ReleaseSRWLockExclusive(&g_mutex_lock);
    return true;
}

void bc_shell_release_instance(void) {
    AcquireSRWLockExclusive(&g_mutex_lock);
    if (g_instance_mutex) {
        CloseHandle(g_instance_mutex);
        g_instance_mutex = NULL;
    }
    ReleaseSRWLockExclusive(&g_mutex_lock);
}

bool bc_shell_open_folder(const uint8_t *path_ptr, size_t path_len) {
    if (!path_ptr || path_len == 0) return false;
    wchar_t wpath[512];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path_ptr, (int)path_len, wpath, 511);
    if (n <= 0) return false;
    wpath[n] = L'\0';
    HINSTANCE res = ShellExecuteW(NULL, L"open", L"explorer.exe", wpath, NULL, SW_SHOWNORMAL);
    return (uintptr_t)res > 32;
}

static uint32_t wide_to_utf8_buf(const wchar_t *ws, uint8_t *out_ptr, size_t out_cap) {
    if (!ws || !out_ptr || out_cap == 0) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, (char *)out_ptr, (int)out_cap, NULL, NULL);
    if (n <= 1) return 0;
    return (uint32_t)(n - 1);
}

uint32_t bc_os_exe_dir(uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    wchar_t wpath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, wpath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return 0;
    while (len > 0 && wpath[len - 1] != L'\\' && wpath[len - 1] != L'/') {
        len--;
    }
    if (len > 0) wpath[len - 1] = L'\0';
    return wide_to_utf8_buf(wpath, out_ptr, out_cap);
}

uint32_t bc_os_appdata_dir(uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    wchar_t wpath[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"APPDATA", wpath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return 0;
    return wide_to_utf8_buf(wpath, out_ptr, out_cap);
}

uint32_t bc_os_videos_dir(uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    PWSTR wptr = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Videos, 0, NULL, &wptr)) && wptr) {
        uint32_t n = wide_to_utf8_buf(wptr, out_ptr, out_cap);
        CoTaskMemFree(wptr);
        if (n > 0) return n;
    }
    wchar_t wpath[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", wpath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 8) return 0;
    wcscat_s(wpath, MAX_PATH, L"\\Videos");
    return wide_to_utf8_buf(wpath, out_ptr, out_cap);
}

bool bc_os_file_exists(const uint8_t *path_ptr, size_t path_len) {
    if (!path_ptr || path_len == 0) return false;
    wchar_t wpath[512];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path_ptr, (int)path_len, wpath, 511);
    if (n <= 0) return false;
    wpath[n] = L'\0';
    DWORD attr = GetFileAttributesW(wpath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static void ensure_parent_dir(const wchar_t *wpath) {
    wchar_t dir[512];
    size_t len = wcslen(wpath);
    if (len >= 512) return;
    wcscpy(dir, wpath);
    for (size_t i = 0; i < len; i++) {
        if (dir[i] == L'\\' || dir[i] == L'/') {
            wchar_t saved = dir[i];
            if (i > 0 && dir[i - 1] != L':') {
                dir[i] = L'\0';
                CreateDirectoryW(dir, NULL);
            }
            dir[i] = saved;
        }
    }
}

bool bc_os_write_atomic(const uint8_t *path_ptr, size_t path_len, const uint8_t *data_ptr, size_t data_len) {
    if (!path_ptr || path_len == 0 || (!data_ptr && data_len > 0)) return false;
    wchar_t wpath[512];
    wchar_t wtmp[520];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path_ptr, (int)path_len, wpath, 511);
    if (n <= 0) return false;
    wpath[n] = L'\0';
    ensure_parent_dir(wpath);
    if (swprintf(wtmp, 520, L"%ls.tmp", wpath) <= 0) return false;
    HANDLE h = CreateFileW(wtmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    bool ok = true;
    while (off < data_len) {
        DWORD chunk = (data_len - off) > 0x100000u ? 0x100000u : (DWORD)(data_len - off);
        DWORD written = 0;
        if (!WriteFile(h, data_ptr + off, chunk, &written, NULL) || written == 0) {
            ok = false;
            break;
        }
        off += written;
    }
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(wtmp);
        return false;
    }
    if (!MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(wtmp);
        return false;
    }
    return true;
}

uint32_t bc_os_list_mp4(const uint8_t *dir_ptr, size_t dir_len, uint8_t *out_ptr, size_t out_cap) {
    if (!dir_ptr || dir_len == 0 || !out_ptr || out_cap == 0) return 0;
    wchar_t wdir[480];
    wchar_t wpat[512];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)dir_ptr, (int)dir_len, wdir, 479);
    if (n <= 0) return 0;
    wdir[n] = L'\0';
    if (swprintf(wpat, 512, L"%ls\\*.mp4", wdir) <= 0) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    size_t pos = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char utf8[260];
        int bl = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, utf8, sizeof(utf8), NULL, NULL);
        if (bl <= 1) continue;
        size_t slen = (size_t)(bl - 1);
        size_t need = slen + (pos > 0 ? 1 : 0);
        if (pos + need > out_cap) break;
        if (pos > 0) out_ptr[pos++] = '\n';
        memcpy(out_ptr + pos, utf8, slen);
        pos += slen;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return (uint32_t)pos;
}

typedef struct FindMainCtx {
    DWORD pid;
    HWND hwnd;
} FindMainCtx;

static BOOL CALLBACK enum_proc_win_cb(HWND hwnd, LPARAM lparam) {
    FindMainCtx *ctx = (FindMainCtx *)lparam;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != NULL) return TRUE;
    if (GetWindowTextLengthW(hwnd) == 0) return TRUE;
    ctx->hwnd = hwnd;
    return FALSE;
}

static HWND find_process_main_window(void) {
    FindMainCtx ctx = { .pid = GetCurrentProcessId(), .hwnd = NULL };
    EnumWindows(enum_proc_win_cb, (LPARAM)&ctx);
    return ctx.hwnd;
}

bool bc_shell_apply_window_icon(void) {
    HWND hwnd = find_process_main_window();
    if (!hwnd) return false;
    HINSTANCE inst = GetModuleHandleW(NULL);
    HICON hsmall = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    HICON hbig = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    if (hsmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hsmall);
    if (hbig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)hbig);
    return hsmall != NULL || hbig != NULL;
}

bool bc_shell_get_window_rect(int32_t *out_x, int32_t *out_y, uint32_t *out_w, uint32_t *out_h, bool *out_max) {
    if (!out_x || !out_y || !out_w || !out_h || !out_max) return false;
    HWND hwnd = find_process_main_window();
    if (!hwnd) return false;
    WINDOWPLACEMENT wp = {0};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return false;
    RECT r = wp.rcNormalPosition;
    int32_t w = r.right - r.left;
    int32_t h = r.bottom - r.top;
    if (w < 640 || h < 480) return false;
    *out_x = r.left;
    *out_y = r.top;
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    *out_max = wp.showCmd == SW_SHOWMAXIMIZED;
    return true;
}

bool bc_shell_set_window_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, bool maximized) {
    HWND hwnd = find_process_main_window();
    if (!hwnd) return false;
    if (w < 900) w = 900;
    if (h < 620) h = 620;
    RECT rc = { x, y, x + (LONG)w, y + (LONG)h };
    if (MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) != NULL) {
        SetWindowPos(hwnd, NULL, x, y, (int)w, (int)h, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (maximized) {
        ShowWindow(hwnd, SW_MAXIMIZE);
    }
    return true;
}

bool bc_shell_set_capture_excluded(bool excluded) {
    HWND hwnd = find_process_main_window();
    if (!hwnd) return false;
    return SetWindowDisplayAffinity(hwnd, excluded ? 0x00000011u : 0x00000000u) != 0;
}

#define BC_TRAY_CB_MSG (WM_APP + 20)
#define BC_TRAY_MSG_NOTIFY (WM_APP + 21)
#define BC_TRAY_MSG_QUIT (WM_APP + 22)
#define BC_TRAY_ID 1u
#define BC_TRAY_CMD_SHOW 1001u
#define BC_TRAY_CMD_REC 1002u
#define BC_TRAY_CMD_REPLAY 1003u
#define BC_TRAY_CMD_EXIT 1004u
#define BC_TRAY_Q_CAP 32

static SRWLOCK g_tray_lock = SRWLOCK_INIT;
static HANDLE g_tray_thread = NULL;
static HWND g_tray_hwnd = NULL;
static HANDLE g_tray_ready = NULL;
static NOTIFYICONDATAW g_tray_nid = {0};
static bool g_tray_added = false;
static uint32_t g_tray_q[BC_TRAY_Q_CAP];
static uint32_t g_tray_qh = 0;
static uint32_t g_tray_qt = 0;
static wchar_t g_tray_title[64] = L"vein";
static wchar_t g_tray_body[256] = {0};
static bool g_tray_err = false;

static void tray_push(uint32_t code) {
    AcquireSRWLockExclusive(&g_tray_lock);
    uint32_t next = (g_tray_qt + 1) % BC_TRAY_Q_CAP;
    if (next != g_tray_qh) {
        g_tray_q[g_tray_qt] = code;
        g_tray_qt = next;
    }
    ReleaseSRWLockExclusive(&g_tray_lock);
}

static void tray_show_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, BC_TRAY_CMD_SHOW, L"Show / Hide vein");
    AppendMenuW(menu, MF_STRING, BC_TRAY_CMD_REC, L"Start / Stop Recording");
    AppendMenuW(menu, MF_STRING, BC_TRAY_CMD_REPLAY, L"Save Replay");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, BC_TRAY_CMD_EXIT, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd == BC_TRAY_CMD_SHOW) tray_push(1u);
    else if (cmd == BC_TRAY_CMD_REC) tray_push(2u);
    else if (cmd == BC_TRAY_CMD_REPLAY) tray_push(3u);
    else if (cmd == BC_TRAY_CMD_EXIT) tray_push(4u);
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == BC_TRAY_CB_MSG) {
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            tray_show_menu(hwnd);
        } else if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
            tray_push(1u);
        }
        return 0;
    }
    if (msg == BC_TRAY_MSG_NOTIFY) {
        if (g_tray_added) {
            AcquireSRWLockShared(&g_tray_lock);
            g_tray_nid.uFlags = NIF_INFO;
            wcsncpy(g_tray_nid.szInfoTitle, g_tray_title, 63);
            g_tray_nid.szInfoTitle[63] = L'\0';
            wcsncpy(g_tray_nid.szInfo, g_tray_body, 255);
            g_tray_nid.szInfo[255] = L'\0';
            g_tray_nid.dwInfoFlags = g_tray_err ? NIIF_ERROR : NIIF_INFO;
            ReleaseSRWLockShared(&g_tray_lock);
            Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid);
        }
        return 0;
    }
    if (msg == BC_TRAY_MSG_QUIT) {
        if (g_tray_added) {
            Shell_NotifyIconW(NIM_DELETE, &g_tray_nid);
            g_tray_added = false;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI tray_thread_main(LPVOID param) {
    (void)param;
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"VeinTrayMsgWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, inst, NULL);
    g_tray_hwnd = hwnd;
    if (hwnd) {
        memset(&g_tray_nid, 0, sizeof(g_tray_nid));
        g_tray_nid.cbSize = sizeof(g_tray_nid);
        g_tray_nid.hWnd = hwnd;
        g_tray_nid.uID = BC_TRAY_ID;
        g_tray_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_tray_nid.uCallbackMessage = BC_TRAY_CB_MSG;
        HICON hicon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
        g_tray_nid.hIcon = hicon ? hicon : LoadIconW(NULL, IDI_APPLICATION);
        wcsncpy(g_tray_nid.szTip, L"vein", 127);
        g_tray_added = Shell_NotifyIconW(NIM_ADD, &g_tray_nid) != FALSE;
    }
    if (g_tray_ready) SetEvent(g_tray_ready);
    if (!hwnd) return 0;
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DestroyWindow(hwnd);
    g_tray_hwnd = NULL;
    return 0;
}

bool bc_tray_init(void) {
    AcquireSRWLockExclusive(&g_tray_lock);
    if (g_tray_thread && g_tray_hwnd) {
        ReleaseSRWLockExclusive(&g_tray_lock);
        return true;
    }
    if (!g_tray_ready) g_tray_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    ResetEvent(g_tray_ready);
    g_tray_thread = CreateThread(NULL, 0, tray_thread_main, NULL, 0, NULL);
    HANDLE ev = g_tray_ready;
    ReleaseSRWLockExclusive(&g_tray_lock);
    if (!g_tray_thread) return false;
    WaitForSingleObject(ev, 2000);
    return g_tray_added;
}

uint32_t bc_tray_poll(void) {
    AcquireSRWLockExclusive(&g_tray_lock);
    uint32_t out = 0;
    if (g_tray_qh != g_tray_qt) {
        out = g_tray_q[g_tray_qh];
        g_tray_qh = (g_tray_qh + 1) % BC_TRAY_Q_CAP;
    }
    ReleaseSRWLockExclusive(&g_tray_lock);
    return out;
}

bool bc_tray_notify(const uint8_t *title_ptr, size_t title_len, const uint8_t *body_ptr, size_t body_len, bool is_error) {
    if (!g_tray_hwnd || !g_tray_added) return false;
    AcquireSRWLockExclusive(&g_tray_lock);
    if (title_ptr && title_len > 0) {
        int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)title_ptr, (int)title_len, g_tray_title, 63);
        g_tray_title[n > 0 ? n : 0] = L'\0';
    } else {
        wcscpy(g_tray_title, L"vein");
    }
    if (body_ptr && body_len > 0) {
        int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)body_ptr, (int)body_len, g_tray_body, 255);
        g_tray_body[n > 0 ? n : 0] = L'\0';
    } else {
        g_tray_body[0] = L'\0';
    }
    g_tray_err = is_error;
    ReleaseSRWLockExclusive(&g_tray_lock);
    return PostMessageW(g_tray_hwnd, BC_TRAY_MSG_NOTIFY, 0, 0) != FALSE;
}

bool bc_tray_set_window_visible(bool visible) {
    HWND hwnd = find_process_main_window();
    if (!hwnd && visible) {
        DWORD my_pid = GetCurrentProcessId();
        HWND cur = FindWindowExW(NULL, NULL, NULL, NULL);
        while (cur) {
            DWORD pid = 0;
            GetWindowThreadProcessId(cur, &pid);
            if (pid == my_pid && GetWindow(cur, GW_OWNER) == NULL && GetWindowTextLengthW(cur) > 0) {
                hwnd = cur;
                break;
            }
            cur = FindWindowExW(NULL, cur, NULL, NULL);
        }
    }
    if (!hwnd) return false;
    if (visible) {
        ShowWindow(hwnd, SW_SHOW);
        ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
    } else {
        ShowWindow(hwnd, SW_HIDE);
    }
    return true;
}

void bc_tray_shutdown(void) {
    HANDLE th = NULL;
    AcquireSRWLockExclusive(&g_tray_lock);
    if (g_tray_hwnd) {
        PostMessageW(g_tray_hwnd, BC_TRAY_MSG_QUIT, 0, 0);
    }
    th = g_tray_thread;
    g_tray_thread = NULL;
    g_tray_qh = 0;
    g_tray_qt = 0;
    ReleaseSRWLockExclusive(&g_tray_lock);
    if (th) {
        WaitForSingleObject(th, 1500);
        CloseHandle(th);
    }
}

uint64_t bc_file_open(const uint8_t *path_ptr, size_t path_len) {
    if (!path_ptr || path_len == 0) return 0;
    wchar_t wpath[512];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path_ptr, (int)path_len, wpath, 511);
    if (n <= 0) return 0;
    wpath[n] = L'\0';
    ensure_parent_dir(wpath);
    HANDLE h = CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    return (uint64_t)(uintptr_t)h;
}

bool bc_file_write(uint64_t handle, const uint8_t *data_ptr, size_t data_len) {
    if (handle == 0) return false;
    if (!data_ptr || data_len == 0) return true;
    HANDLE h = (HANDLE)(uintptr_t)handle;
    size_t off = 0;
    while (off < data_len) {
        DWORD chunk = (data_len - off) > 0x400000u ? 0x400000u : (DWORD)(data_len - off);
        DWORD written = 0;
        if (!WriteFile(h, data_ptr + off, chunk, &written, NULL) || written == 0) return false;
        off += written;
    }
    return true;
}

void bc_file_close(uint64_t handle) {
    if (handle != 0) CloseHandle((HANDLE)(uintptr_t)handle);
}

bool bc_os_alt_down(void) {
    return (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
}

#include <commdlg.h>
#include <shlobj.h>

uint32_t bc_os_pick_image_file(uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    static const GUID k_clsid_fod = { 0xDC1C5A9C, 0xE88A, 0x4DDE, { 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7 } };
    static const GUID k_iid_fod = { 0x42F85136, 0xDB7E, 0x439C, { 0x85, 0xF1, 0xE4, 0x07, 0x5D, 0x13, 0x5F, 0xC8 } };
    IFileDialog *dlg = NULL;
    uint32_t ret = 0;
    bool shown = false;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_fod, NULL, CLSCTX_INPROC_SERVER, &k_iid_fod, (void **)&dlg)) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->lpVtbl->GetOptions(dlg, &opts))) {
            dlg->lpVtbl->SetOptions(dlg, opts | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        }
        static const COMDLG_FILTERSPEC k_specs[2] = {
            { L"Images (*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif)", L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif" },
            { L"All Files (*.*)", L"*.*" },
        };
        dlg->lpVtbl->SetFileTypes(dlg, 2, k_specs);
        dlg->lpVtbl->SetFileTypeIndex(dlg, 1);
        dlg->lpVtbl->SetTitle(dlg, L"Select Image");
        shown = true;
        if (SUCCEEDED(dlg->lpVtbl->Show(dlg, GetForegroundWindow()))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(dlg->lpVtbl->GetResult(dlg, &item)) && item) {
                PWSTR path = NULL;
                if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, (char *)out_ptr, (int)out_cap, NULL, NULL);
                    if (n > 1) ret = (uint32_t)(n - 1);
                    CoTaskMemFree(path);
                }
                item->lpVtbl->Release(item);
            }
        }
        dlg->lpVtbl->Release(dlg);
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();
    if (shown) return ret;

    wchar_t path[512] = {0};
    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetForegroundWindow();
    ofn.lpstrFilter = L"Images (*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif)\0*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = 511;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, (char *)out_ptr, (int)out_cap, NULL, NULL);
    if (n <= 1) return 0;
    return (uint32_t)(n - 1);
}

uint32_t bc_os_pick_folder(uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    static const GUID k_clsid_fod = { 0xDC1C5A9C, 0xE88A, 0x4DDE, { 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7 } };
    static const GUID k_iid_fod = { 0x42F85136, 0xDB7E, 0x439C, { 0x85, 0xF1, 0xE4, 0x07, 0x5D, 0x13, 0x5F, 0xC8 } };
    IFileDialog *dlg = NULL;
    uint32_t ret = 0;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_fod, NULL, CLSCTX_INPROC_SERVER, &k_iid_fod, (void **)&dlg)) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->lpVtbl->GetOptions(dlg, &opts))) {
            dlg->lpVtbl->SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        }
        dlg->lpVtbl->SetTitle(dlg, L"Select Recording Folder");
        if (SUCCEEDED(dlg->lpVtbl->Show(dlg, GetForegroundWindow()))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(dlg->lpVtbl->GetResult(dlg, &item)) && item) {
                PWSTR path = NULL;
                if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, (char *)out_ptr, (int)out_cap, NULL, NULL);
                    if (n > 1) ret = (uint32_t)(n - 1);
                    CoTaskMemFree(path);
                }
                item->lpVtbl->Release(item);
            }
        }
        dlg->lpVtbl->Release(dlg);
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();
    return ret;
}

static uint64_t ft_to_u64(FILETIME ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
}

#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

static PDH_HQUERY g_gpu_query = NULL;
static PDH_HCOUNTER g_gpu_counter = NULL;
static bool g_gpu_init_tried = false;
static uint32_t g_last_gpu_tenths = 0;

static uint32_t sample_gpu_tenths(void) {
    if (!g_gpu_init_tried) {
        g_gpu_init_tried = true;
        if (PdhOpenQueryW(NULL, 0, &g_gpu_query) == ERROR_SUCCESS) {
            if (PdhAddEnglishCounterW(g_gpu_query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &g_gpu_counter) == ERROR_SUCCESS) {
                (void)PdhCollectQueryData(g_gpu_query);
            } else {
                PdhCloseQuery(g_gpu_query);
                g_gpu_query = NULL;
                g_gpu_counter = NULL;
            }
        }
    }
    if (!g_gpu_query || !g_gpu_counter) return 0;
    if (PdhCollectQueryData(g_gpu_query) != ERROR_SUCCESS) return g_last_gpu_tenths;
    DWORD buf_size = 0, item_count = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayW(g_gpu_counter, PDH_FMT_DOUBLE, &buf_size, &item_count, NULL);
    if (st == PDH_MORE_DATA && buf_size > 0 && item_count > 0) {
        PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(buf_size);
        if (items) {
            if (PdhGetFormattedCounterArrayW(g_gpu_counter, PDH_FMT_DOUBLE, &buf_size, &item_count, items) == ERROR_SUCCESS) {
                double sum = 0.0;
                for (DWORD i = 0; i < item_count; i++) {
                    if (items[i].FmtValue.CStatus == ERROR_SUCCESS && items[i].FmtValue.doubleValue > 0.0) {
                        sum += items[i].FmtValue.doubleValue;
                    }
                }
                if (sum > 100.0) sum = 100.0;
                g_last_gpu_tenths = (uint32_t)(sum * 10.0 + 0.5);
            }
            free(items);
        }
    }
    return g_last_gpu_tenths;
}

static SRWLOCK g_tel_lock = SRWLOCK_INIT;
static BcTelemetry g_tel_snap = {0};
static volatile LONG g_tel_started = 0;

static void sample_telemetry_once(void) {
    BcTelemetry snap = {0};
    ULARGE_INTEGER free_avail = {0};
    GetDiskFreeSpaceExW(NULL, &free_avail, NULL, NULL);
    snap.disk_free_mb = free_avail.QuadPart / (1024ULL * 1024ULL);

    uint32_t cpu_tenths = 0;
    FILETIME create_ft, exit_ft, kern_ft, user_ft, now_ft;
    if (GetProcessTimes(GetCurrentProcess(), &create_ft, &exit_ft, &kern_ft, &user_ft)) {
        GetSystemTimeAsFileTime(&now_ft);
        uint64_t proc_u = ft_to_u64(kern_ft) + ft_to_u64(user_ft);
        uint64_t wall_u = ft_to_u64(now_ft);
        static uint64_t s_cpus = 0;
        if (s_cpus == 0) {
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            s_cpus = si.dwNumberOfProcessors > 0 ? (uint64_t)si.dwNumberOfProcessors : 1ULL;
        }
        AcquireSRWLockExclusive(&g_cpu_lock);
        if (g_cpu_has_prev && wall_u > g_prev_wall) {
            uint64_t d_wall = wall_u - g_prev_wall;
            if (d_wall >= 2000000ULL) {
                uint64_t d_proc = proc_u >= g_prev_proc ? (proc_u - g_prev_proc) : 0;
                uint64_t denom = d_wall * s_cpus;
                uint64_t pct = denom > 0 ? (d_proc * 1000ULL) / denom : 0;
                g_last_cpu_tenths = (uint32_t)(pct > 1000ULL ? 1000ULL : pct);
                g_prev_proc = proc_u;
                g_prev_wall = wall_u;
            }
            cpu_tenths = g_last_cpu_tenths;
        } else {
            g_prev_proc = proc_u;
            g_prev_wall = wall_u;
            g_cpu_has_prev = true;
            cpu_tenths = g_last_cpu_tenths;
        }
        ReleaseSRWLockExclusive(&g_cpu_lock);
    }
    snap.cpu_tenths_pct = cpu_tenths;
    snap.gpu_tenths_pct = sample_gpu_tenths();
    PROCESS_MEMORY_COUNTERS pmc = {0};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        snap.ram_mb = (uint32_t)(pmc.WorkingSetSize / (1024ULL * 1024ULL));
    }
    AcquireSRWLockExclusive(&g_tel_lock);
    g_tel_snap = snap;
    ReleaseSRWLockExclusive(&g_tel_lock);
}

static DWORD WINAPI telemetry_worker(LPVOID param) {
    (void)param;
    for (;;) {
        sample_telemetry_once();
        Sleep(1000);
    }
    return 0;
}

int32_t bc_query_telemetry(BcTelemetry *out) {
    if (!out) return BC_ERR_NULL;
    if (InterlockedCompareExchange(&g_tel_started, 1, 0) == 0) {
        ULARGE_INTEGER free_avail = {0};
        GetDiskFreeSpaceExW(NULL, &free_avail, NULL, NULL);
        AcquireSRWLockExclusive(&g_tel_lock);
        g_tel_snap.disk_free_mb = free_avail.QuadPart / (1024ULL * 1024ULL);
        ReleaseSRWLockExclusive(&g_tel_lock);
        HANDLE th = CreateThread(NULL, 0, telemetry_worker, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
    AcquireSRWLockShared(&g_tel_lock);
    *out = g_tel_snap;
    ReleaseSRWLockShared(&g_tel_lock);
    return 0;
}

#define BC_MAX_TLS 16

typedef struct BcTlsConn {
    bool in_use;
    uint64_t id;
    SOCKET sock;
    CredHandle cred;
    CtxtHandle ctx;
    SecPkgContext_StreamSizes sizes;
    bool has_cred;
    bool has_ctx;
    uint8_t enc_buf[32768];
    size_t enc_len;
    uint8_t dec_buf[32768];
    size_t dec_off;
    size_t dec_len;
    uint8_t *tx_buf;
    size_t tx_cap;
} BcTlsConn;

static SRWLOCK g_tls_lock = SRWLOCK_INIT;
static BcTlsConn g_tls_slots[BC_MAX_TLS] = {0};
static uint64_t g_next_tls_id = 1;
static bool g_wsa_init = false;

static void ensure_wsa(void) {
    if (!g_wsa_init) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            g_wsa_init = true;
        }
    }
}

static bool sock_send_all(SOCKET s, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int sent = send(s, (const char *)(buf + off), (int)(len - off), 0);
        if (sent <= 0) return false;
        off += (size_t)sent;
    }
    return true;
}

static void tls_cleanup_conn(BcTlsConn *c) {
    if (c->has_ctx) {
        DeleteSecurityContext(&c->ctx);
        c->has_ctx = false;
    }
    if (c->has_cred) {
        FreeCredentialsHandle(&c->cred);
        c->has_cred = false;
    }
    if (c->sock != INVALID_SOCKET && c->sock != 0) {
        closesocket(c->sock);
        c->sock = INVALID_SOCKET;
    }
    c->in_use = false;
    c->id = 0;
    c->enc_len = 0;
    c->dec_off = 0;
    c->dec_len = 0;
    free(c->tx_buf);
    c->tx_buf = NULL;
    c->tx_cap = 0;
}

int32_t bc_tls_connect_raw(const char *host, uint16_t port, uint64_t *out_handle) {
    if (!host || !out_handle) return BC_ERR_NULL;
    ensure_wsa();

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        bc_set_last_error("DNS lookup failed");
        return BC_ERR_FAILED;
    }

    SOCKET sock = INVALID_SOCKET;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        DWORD tv = 10000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
        BOOL nd = TRUE;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof(nd));
        int sndbuf = 524288;
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf, sizeof(sndbuf));
        int rcvbuf = 65536;
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
        if (connect(sock, ai->ai_addr, (int)ai->ai_addrlen) == 0) {
            break;
        }
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    if (sock == INVALID_SOCKET) {
        bc_set_last_error("TCP connect failed");
        return BC_ERR_FAILED;
    }

    SCHANNEL_CRED sc = {0};
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_AUTO_CRED_VALIDATION | SCH_USE_STRONG_CRYPTO;
    CredHandle cred = {0};
    TimeStamp ts = {0};
    SECURITY_STATUS st = AcquireCredentialsHandleA(
        NULL,
        UNISP_NAME_A,
        SECPKG_CRED_OUTBOUND,
        NULL,
        &sc,
        NULL,
        NULL,
        &cred,
        &ts
    );
    if (st != SEC_E_OK) {
        closesocket(sock);
        bc_set_last_error("Schannel AcquireCredentialsHandle failed");
        return BC_ERR_FAILED;
    }

    BcTlsConn temp = {0};
    temp.sock = sock;
    temp.cred = cred;
    temp.has_cred = true;

    DWORD req_flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                      ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
    DWORD out_flags = 0;

    SecBuffer out_buf = { .BufferType = SECBUFFER_TOKEN, .cbBuffer = 0, .pvBuffer = NULL };
    SecBufferDesc out_desc = { .ulVersion = SECBUFFER_VERSION, .cBuffers = 1, .pBuffers = &out_buf };

    st = InitializeSecurityContextA(
        &temp.cred,
        NULL,
        (SEC_CHAR *)host,
        req_flags,
        0,
        0,
        NULL,
        0,
        &temp.ctx,
        &out_desc,
        &out_flags,
        &ts
    );
    if (st != SEC_I_CONTINUE_NEEDED) {
        tls_cleanup_conn(&temp);
        bc_set_last_error("Schannel handshake init failed");
        return BC_ERR_FAILED;
    }
    temp.has_ctx = true;
    if (out_buf.cbBuffer > 0 && out_buf.pvBuffer) {
        bool ok = sock_send_all(temp.sock, (const uint8_t *)out_buf.pvBuffer, out_buf.cbBuffer);
        FreeContextBuffer(out_buf.pvBuffer);
        if (!ok) {
            tls_cleanup_conn(&temp);
            bc_set_last_error("TLS handshake send failed");
            return BC_ERR_FAILED;
        }
    }

    while (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE) {
        if (temp.enc_len == 0 || st == SEC_E_INCOMPLETE_MESSAGE) {
            if (temp.enc_len >= sizeof(temp.enc_buf)) {
                tls_cleanup_conn(&temp);
                bc_set_last_error("TLS handshake buffer overflow");
                return BC_ERR_FAILED;
            }
            int got = recv(temp.sock, (char *)(temp.enc_buf + temp.enc_len), (int)(sizeof(temp.enc_buf) - temp.enc_len), 0);
            if (got <= 0) {
                tls_cleanup_conn(&temp);
                bc_set_last_error("TLS handshake recv failed");
                return BC_ERR_FAILED;
            }
            temp.enc_len += (size_t)got;
        }
        SecBuffer in_bufs[2] = {
            { .BufferType = SECBUFFER_TOKEN, .cbBuffer = (ULONG)temp.enc_len, .pvBuffer = temp.enc_buf },
            { .BufferType = SECBUFFER_EMPTY, .cbBuffer = 0, .pvBuffer = NULL }
        };
        SecBufferDesc in_desc = { .ulVersion = SECBUFFER_VERSION, .cBuffers = 2, .pBuffers = in_bufs };
        out_buf.BufferType = SECBUFFER_TOKEN;
        out_buf.cbBuffer = 0;
        out_buf.pvBuffer = NULL;

        st = InitializeSecurityContextA(
            &temp.cred,
            &temp.ctx,
            (SEC_CHAR *)host,
            req_flags,
            0,
            0,
            &in_desc,
            0,
            NULL,
            &out_desc,
            &out_flags,
            &ts
        );
        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            continue;
        }
        if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED) {
            if (out_buf.pvBuffer) FreeContextBuffer(out_buf.pvBuffer);
            tls_cleanup_conn(&temp);
            bc_set_last_error("Schannel TLS handshake rejected");
            return BC_ERR_FAILED;
        }
        if (out_buf.cbBuffer > 0 && out_buf.pvBuffer) {
            bool ok = sock_send_all(temp.sock, (const uint8_t *)out_buf.pvBuffer, out_buf.cbBuffer);
            FreeContextBuffer(out_buf.pvBuffer);
            if (!ok) {
                tls_cleanup_conn(&temp);
                bc_set_last_error("TLS handshake write failed");
                return BC_ERR_FAILED;
            }
        }
        if (in_bufs[1].BufferType == SECBUFFER_EXTRA && in_bufs[1].cbBuffer > 0) {
            memmove(temp.enc_buf, temp.enc_buf + (temp.enc_len - in_bufs[1].cbBuffer), in_bufs[1].cbBuffer);
            temp.enc_len = in_bufs[1].cbBuffer;
        } else {
            temp.enc_len = 0;
        }
    }

    if (QueryContextAttributesA(&temp.ctx, SECPKG_ATTR_STREAM_SIZES, &temp.sizes) != SEC_E_OK) {
        tls_cleanup_conn(&temp);
        bc_set_last_error("TLS QueryContextAttributes failed");
        return BC_ERR_FAILED;
    }

    AcquireSRWLockExclusive(&g_tls_lock);
    int slot = -1;
    for (int i = 0; i < BC_MAX_TLS; i++) {
        if (!g_tls_slots[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        ReleaseSRWLockExclusive(&g_tls_lock);
        tls_cleanup_conn(&temp);
        bc_set_last_error("Too many TLS connections");
        return BC_ERR_FAILED;
    }
    uint64_t id = g_next_tls_id++;
    temp.in_use = true;
    temp.id = id;
    g_tls_slots[slot] = temp;
    ReleaseSRWLockExclusive(&g_tls_lock);
    *out_handle = id;
    return 0;
}

static BcTlsConn *find_tls_locked(uint64_t handle) {
    for (int i = 0; i < BC_MAX_TLS; i++) {
        if (g_tls_slots[i].in_use && g_tls_slots[i].id == handle) {
            return &g_tls_slots[i];
        }
    }
    return NULL;
}

int32_t bc_tls_connect(const uint8_t *host_ptr, size_t host_len, uint16_t port, uint64_t *out_handle) {
    if (!host_ptr || !out_handle || host_len == 0 || host_len >= 255) return BC_ERR_NULL;
    char host[256];
    memcpy(host, host_ptr, host_len);
    host[host_len] = '\0';
    return bc_tls_connect_raw(host, port, out_handle);
}

int32_t bc_tls_write(uint64_t handle, const uint8_t *ptr, size_t len) {
    if (!ptr) return BC_ERR_NULL;
    AcquireSRWLockExclusive(&g_tls_lock);
    BcTlsConn *c = find_tls_locked(handle);
    if (!c) {
        ReleaseSRWLockExclusive(&g_tls_lock);
        return BC_ERR_BAD_HANDLE;
    }
    size_t max_msg = c->sizes.cbMaximumMessage;
    if (max_msg == 0) max_msg = 16384;
    size_t chunk = len < max_msg ? len : max_msg;
    size_t total = c->sizes.cbHeader + chunk + c->sizes.cbTrailer;
    if (c->tx_cap < total) {
        uint8_t *nb = (uint8_t *)realloc(c->tx_buf, total);
        if (!nb) {
            ReleaseSRWLockExclusive(&g_tls_lock);
            return BC_ERR_FAILED;
        }
        c->tx_buf = nb;
        c->tx_cap = total;
    }
    uint8_t *pkt = c->tx_buf;
    memcpy(pkt + c->sizes.cbHeader, ptr, chunk);
    SecBuffer bufs[4] = {
        { .BufferType = SECBUFFER_STREAM_HEADER, .cbBuffer = c->sizes.cbHeader, .pvBuffer = pkt },
        { .BufferType = SECBUFFER_DATA, .cbBuffer = (ULONG)chunk, .pvBuffer = pkt + c->sizes.cbHeader },
        { .BufferType = SECBUFFER_STREAM_TRAILER, .cbBuffer = c->sizes.cbTrailer, .pvBuffer = pkt + c->sizes.cbHeader + chunk },
        { .BufferType = SECBUFFER_EMPTY, .cbBuffer = 0, .pvBuffer = NULL }
    };
    SecBufferDesc desc = { .ulVersion = SECBUFFER_VERSION, .cBuffers = 4, .pBuffers = bufs };
    SECURITY_STATUS st = EncryptMessage(&c->ctx, 0, &desc, 0);
    bool ok = false;
    if (st == SEC_E_OK) {
        size_t wire_len = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
        ok = sock_send_all(c->sock, pkt, wire_len);
    }
    ReleaseSRWLockExclusive(&g_tls_lock);
    if (!ok) {
        bc_set_last_error("TLS write failed");
        return BC_ERR_FAILED;
    }
    return (int32_t)chunk;
}

int32_t bc_tls_write_all(uint64_t handle, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int32_t n = bc_tls_write(handle, data + off, len - off);
        if (n <= 0) return BC_ERR_FAILED;
        off += (size_t)n;
    }
    return 0;
}

int32_t bc_tls_read(uint64_t handle, uint8_t *ptr, size_t cap) {
    if (!ptr || cap == 0) return BC_ERR_NULL;
    AcquireSRWLockExclusive(&g_tls_lock);
    BcTlsConn *c = find_tls_locked(handle);
    if (!c) {
        ReleaseSRWLockExclusive(&g_tls_lock);
        return BC_ERR_BAD_HANDLE;
    }
    for (;;) {
        if (c->dec_off < c->dec_len) {
            size_t avail = c->dec_len - c->dec_off;
            size_t take = avail < cap ? avail : cap;
            memcpy(ptr, c->dec_buf + c->dec_off, take);
            c->dec_off += take;
            if (c->dec_off >= c->dec_len) {
                c->dec_off = 0;
                c->dec_len = 0;
            }
            ReleaseSRWLockExclusive(&g_tls_lock);
            return (int32_t)take;
        }
        if (c->enc_len > 0) {
            SecBuffer bufs[4] = {
                { .BufferType = SECBUFFER_DATA, .cbBuffer = (ULONG)c->enc_len, .pvBuffer = c->enc_buf },
                { .BufferType = SECBUFFER_EMPTY, .cbBuffer = 0, .pvBuffer = NULL },
                { .BufferType = SECBUFFER_EMPTY, .cbBuffer = 0, .pvBuffer = NULL },
                { .BufferType = SECBUFFER_EMPTY, .cbBuffer = 0, .pvBuffer = NULL }
            };
            SecBufferDesc desc = { .ulVersion = SECBUFFER_VERSION, .cBuffers = 4, .pBuffers = bufs };
            SECURITY_STATUS st = DecryptMessage(&c->ctx, &desc, 0, NULL);
            if (st == SEC_E_OK) {
                size_t extra_len = 0;
                uint8_t *extra_ptr = NULL;
                for (int i = 0; i < 4; i++) {
                    if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
                        size_t n = bufs[i].cbBuffer;
                        if (n > sizeof(c->dec_buf)) n = sizeof(c->dec_buf);
                        memcpy(c->dec_buf, bufs[i].pvBuffer, n);
                        c->dec_off = 0;
                        c->dec_len = n;
                    } else if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
                        extra_ptr = (uint8_t *)bufs[i].pvBuffer;
                        extra_len = bufs[i].cbBuffer;
                    }
                }
                if (extra_ptr && extra_len > 0) {
                    memmove(c->enc_buf, extra_ptr, extra_len);
                    c->enc_len = extra_len;
                } else {
                    c->enc_len = 0;
                }
                continue;
            } else if (st != SEC_E_INCOMPLETE_MESSAGE) {
                ReleaseSRWLockExclusive(&g_tls_lock);
                bc_set_last_error("TLS decrypt failed");
                return BC_ERR_FAILED;
            }
        }
        if (c->enc_len >= sizeof(c->enc_buf)) {
            ReleaseSRWLockExclusive(&g_tls_lock);
            return BC_ERR_FAILED;
        }
        int got = recv(c->sock, (char *)(c->enc_buf + c->enc_len), (int)(sizeof(c->enc_buf) - c->enc_len), 0);
        if (got <= 0) {
            ReleaseSRWLockExclusive(&g_tls_lock);
            bc_set_last_error("TLS read EOF/timeout");
            return BC_ERR_FAILED;
        }
        c->enc_len += (size_t)got;
    }
}

int32_t bc_tls_read_exact(uint64_t handle, uint8_t *out, size_t len) {
    size_t off = 0;
    while (off < len) {
        int32_t n = bc_tls_read(handle, out + off, len - off);
        if (n <= 0) return BC_ERR_FAILED;
        off += (size_t)n;
    }
    return 0;
}

void bc_tls_try_drain(uint64_t handle) {
    AcquireSRWLockExclusive(&g_tls_lock);
    BcTlsConn *c = find_tls_locked(handle);
    if (c) {
        DWORD tv = 150;
        setsockopt(c->sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    }
    ReleaseSRWLockExclusive(&g_tls_lock);
    uint8_t tmp[1024];
    (void)bc_tls_read(handle, tmp, sizeof(tmp));
}

void bc_tls_poll_drain(uint64_t handle) {
    SOCKET s = INVALID_SOCKET;
    bool has_dec = false;
    AcquireSRWLockShared(&g_tls_lock);
    BcTlsConn *c = find_tls_locked(handle);
    if (c) {
        s = c->sock;
        has_dec = (c->dec_off < c->dec_len);
    }
    ReleaseSRWLockShared(&g_tls_lock);
    if (s == INVALID_SOCKET) return;
    if (!has_dec) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        struct timeval tv = { 0, 0 };
        if (select(0, &rfds, NULL, NULL, &tv) <= 0) return;
    }
    uint8_t tmp[2048];
    (void)bc_tls_read(handle, tmp, sizeof(tmp));
}

int32_t bc_tls_close(uint64_t handle) {
    AcquireSRWLockExclusive(&g_tls_lock);
    BcTlsConn *c = find_tls_locked(handle);
    if (!c) {
        ReleaseSRWLockExclusive(&g_tls_lock);
        return BC_ERR_BAD_HANDLE;
    }
    tls_cleanup_conn(c);
    ReleaseSRWLockExclusive(&g_tls_lock);
    return 0;
}
