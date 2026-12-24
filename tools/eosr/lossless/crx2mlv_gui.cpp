// crx2mlv-gui: Windows front end for the EOS R lossless converter (crx2mlv_core).
// Drop lossless MLV clips (or the card / a folder) on the window, pick an output folder, press Convert.
#ifndef WINVER
#define WINVER 0x0A00
#endif
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "crx2mlv_core.h"

enum {
    ID_LIST = 100, ID_ADDFILES, ID_ADDFOLDER, ID_REMOVE, ID_CLEAR, ID_OUTDIR, ID_BROWSE, ID_VERIFY, ID_CONVERT,
    ID_OPENOUT, ID_PROGRESS, ID_STATUS, ID_LOG, ID_HINT, ID_OUTLABEL,
};
enum { WM_APP_PROGRESS = WM_APP + 1, WM_APP_LOG, WM_APP_CLIPDONE, WM_APP_ALLDONE };

struct Item {
    std::wstring path;
    Crx2MlvInfo info;
    int probe_rc = 0;
    std::wstring status;
};

static HINSTANCE g_inst;
static HWND g_wnd, g_list, g_addfiles, g_addfolder, g_remove, g_clear, g_outlabel, g_outdir, g_browse, g_verify,
    g_convert, g_openout, g_progress, g_status, g_log, g_hint;
static HFONT g_font;
static UINT g_dpi = 96;
static std::vector<Item> g_items;
static std::thread g_worker;
static std::atomic<bool> g_cancel{false};
static bool g_running = false;
static std::wstring g_ini;
static std::wstring out_path(const Item &x);

// ---- strings ---------------------------------------------------------------------------------------------------
static std::string u8(const std::wstring &w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring w16(const std::string &s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring fmt(const wchar_t *f, ...)
{
    wchar_t b[1024];
    va_list ap; va_start(ap, f); _vsnwprintf(b, 1023, f, ap); va_end(ap);
    b[1023] = 0;
    return b;
}
static std::wstring file_name(const std::wstring &p) { size_t k = p.find_last_of(L"\\/"); return k == std::wstring::npos ? p : p.substr(k + 1); }
static std::wstring dir_name(const std::wstring &p) { size_t k = p.find_last_of(L"\\/"); return k == std::wstring::npos ? L"." : p.substr(0, k); }
static bool ends_with_ci(const std::wstring &s, const wchar_t *e)
{
    size_t n = wcslen(e);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, e) == 0;
}
static std::wstring get_text(HWND h)
{
    int n = GetWindowTextLengthW(h);
    std::wstring s(n + 1, 0);
    GetWindowTextW(h, &s[0], n + 1);
    s.resize(n);
    return s;
}
static std::wstring human_size(unsigned long long b)
{
    if (b >= (1ull << 30)) return fmt(L"%.1f GB", b / 1073741824.0);
    return fmt(L"%.0f MB", b / 1048576.0);
}

// ---- settings --------------------------------------------------------------------------------------------------
static void load_settings()
{
    wchar_t *appdata = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata) == S_OK) {
        std::wstring d = std::wstring(appdata) + L"\\crx2mlv";
        CreateDirectoryW(d.c_str(), nullptr);
        g_ini = d + L"\\settings.ini";
        CoTaskMemFree(appdata);
    }
    wchar_t buf[MAX_PATH * 2] = L"";
    GetPrivateProfileStringW(L"crx2mlv", L"outdir", L"", buf, MAX_PATH * 2, g_ini.c_str());
    std::wstring out = buf;
    if (out.empty()) {
        wchar_t *vid = nullptr;
        if (SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &vid) == S_OK) {
            out = std::wstring(vid) + L"\\MLV converted";
            CoTaskMemFree(vid);
        }
    }
    SetWindowTextW(g_outdir, out.c_str());
    int v = GetPrivateProfileIntW(L"crx2mlv", L"verify", 1, g_ini.c_str());
    SendMessageW(g_verify, BM_SETCHECK, v ? BST_CHECKED : BST_UNCHECKED, 0);
}
static void save_settings()
{
    if (g_ini.empty()) return;
    WritePrivateProfileStringW(L"crx2mlv", L"outdir", get_text(g_outdir).c_str(), g_ini.c_str());
    bool v = SendMessageW(g_verify, BM_GETCHECK, 0, 0) == BST_CHECKED;
    WritePrivateProfileStringW(L"crx2mlv", L"verify", v ? L"1" : L"0", g_ini.c_str());
}

// ---- log / list ------------------------------------------------------------------------------------------------
static void log_line(const std::wstring &s)
{
    std::wstring t = s + L"\r\n";
    int n = GetWindowTextLengthW(g_log);
    if (n > 200000) { SendMessageW(g_log, EM_SETSEL, 0, n / 2); SendMessageW(g_log, EM_REPLACESEL, 0, (LPARAM)L""); n = GetWindowTextLengthW(g_log); }
    SendMessageW(g_log, EM_SETSEL, n, n);
    SendMessageW(g_log, EM_REPLACESEL, 0, (LPARAM)t.c_str());
}

static void list_set(int i, int col, const std::wstring &s)
{
    LVITEMW it = {};
    it.iSubItem = col;
    it.pszText = (LPWSTR)s.c_str();
    SendMessageW(g_list, LVM_SETITEMTEXTW, i, (LPARAM)&it);
}

static void list_refresh()
{
    SendMessageW(g_list, LVM_DELETEALLITEMS, 0, 0);
    for (size_t i = 0; i < g_items.size(); i++) {
        Item &x = g_items[i];
        LVITEMW it = {};
        it.mask = LVIF_TEXT;
        it.iItem = (int)i;
        std::wstring name = file_name(x.path);
        it.pszText = (LPWSTR)name.c_str();
        SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
        std::wstring fmtcol, frames;
        if (x.probe_rc == CRX2MLV_OK || x.probe_rc == CRX2MLV_NOTLOSSLESS) {
            fmtcol = fmt(L"%dx%d %d-bit%s", x.info.width, x.info.height, x.info.bpp, x.info.parts > 1 ? fmt(L", %d parts", x.info.parts).c_str() : L"");
            frames = fmt(L"%d", x.info.frames);
        }
        list_set((int)i, 1, fmtcol);
        list_set((int)i, 2, frames);
        list_set((int)i, 3, x.status);
    }
}

static void add_path(const std::wstring &p)
{
    if (!ends_with_ci(p, L".MLV")) return;
    for (auto &x : g_items) if (_wcsicmp(x.path.c_str(), p.c_str()) == 0) return;
    Item x;
    x.path = p;
    std::string err;
    x.probe_rc = crx2mlv_probe(u8(p), x.info, err);
    if (x.probe_rc == CRX2MLV_OK) x.status = GetFileAttributesW(out_path(x).c_str()) != INVALID_FILE_ATTRIBUTES ? L"Ready (already converted once)" : L"Ready";
    else if (x.probe_rc == CRX2MLV_NOTLOSSLESS) x.status = L"Not lossless: opens in MLV App as it is";
    else x.status = L"Can't read: " + w16(err);
    g_items.push_back(x);
}

static void add_folder(const std::wstring &dir, int depth)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> files, dirs;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth > 0) dirs.push_back(dir + L"\\" + n); }
        else if (ends_with_ci(n, L".MLV")) files.push_back(dir + L"\\" + n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (auto &f : files) add_path(f);
    for (auto &d : dirs) add_folder(d, depth - 1);
}

static void add_any(const std::wstring &p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return;
    if (a & FILE_ATTRIBUTE_DIRECTORY) add_folder(p, 1);   // the card root + one level (e.g. DCIM-less cards)
    else add_path(p);
}

static std::wstring out_dir_clean()
{
    std::wstring d = get_text(g_outdir);
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    return d;
}
static std::wstring out_path(const Item &x)
{
    return out_dir_clean() + L"\\" + file_name(w16(crx2mlv_default_out(u8(x.path))));
}
static unsigned long long out_bytes(const Item &x)
{
    return (unsigned long long)x.info.frames * ((unsigned long long)x.info.width * x.info.height * x.info.bpp / 8 + 32);
}
static bool is_sel(int i) { return (SendMessageW(g_list, LVM_GETITEMSTATE, i, LVIS_SELECTED) & LVIS_SELECTED) != 0; }
// clips Convert would take: the selected ready ones, or every ready one when none of them is selected
static std::vector<int> targets()
{
    std::vector<int> sel, all;
    for (int i = 0; i < (int)g_items.size(); i++)
        if (g_items[i].probe_rc == CRX2MLV_OK) { all.push_back(i); if (is_sel(i)) sel.push_back(i); }
    return sel.empty() ? all : sel;
}

static void update_buttons()
{
    std::vector<int> t = targets();
    int nsel = 0;
    for (int i = 0; i < (int)g_items.size(); i++) if (g_items[i].probe_rc == CRX2MLV_OK && is_sel(i)) nsel++;
    EnableWindow(g_convert, g_running || !t.empty());
    SetWindowTextW(g_convert, g_running ? L"Cancel" : nsel ? fmt(L"Convert selected (%d)", nsel).c_str() : L"Convert all");
    for (HWND h : {g_addfiles, g_addfolder, g_remove, g_clear, g_browse, g_outdir, g_verify}) EnableWindow(h, !g_running);
    if (g_running) return;
    if (g_items.empty()) { SetWindowTextW(g_status, L"Add lossless MLV clips: drag them (or the card) onto the list."); return; }
    unsigned long long need = 0;
    for (int i : t) need += out_bytes(g_items[i]);
    int other = (int)g_items.size() - (int)std::count_if(g_items.begin(), g_items.end(), [](const Item &x) { return x.probe_rc == CRX2MLV_OK; });
    std::wstring s = t.empty() ? L"No lossless clips in the list."
                   : fmt(L"%d clip(s) to convert, about %s of output. Select clips to convert only those.", (int)t.size(), human_size(need).c_str());
    if (other) s += fmt(L"  (%d not lossless / unreadable: skipped)", other);
    SetWindowTextW(g_status, s.c_str());
}

// ---- dialogs ---------------------------------------------------------------------------------------------------
static void pick_files()
{
    IFileOpenDialog *d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return;
    COMDLG_FILTERSPEC f[] = {{L"MLV clips", L"*.MLV"}, {L"All files", L"*.*"}};
    d->SetFileTypes(2, f);
    DWORD o; d->GetOptions(&o); d->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST);
    d->SetTitle(L"Add lossless MLV clips");
    if (SUCCEEDED(d->Show(g_wnd))) {
        IShellItemArray *arr = nullptr;
        if (SUCCEEDED(d->GetResults(&arr))) {
            DWORD n = 0; arr->GetCount(&n);
            for (DWORD i = 0; i < n; i++) {
                IShellItem *it; PWSTR p;
                if (SUCCEEDED(arr->GetItemAt(i, &it))) {
                    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { add_path(p); CoTaskMemFree(p); }
                    it->Release();
                }
            }
            arr->Release();
        }
    }
    d->Release();
}

static bool pick_folder(const wchar_t *title, std::wstring &out)
{
    IFileOpenDialog *d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return false;
    DWORD o; d->GetOptions(&o); d->SetOptions(o | FOS_PICKFOLDERS);
    d->SetTitle(title);
    bool ok = false;
    if (SUCCEEDED(d->Show(g_wnd))) {
        IShellItem *it;
        if (SUCCEEDED(d->GetResult(&it))) {
            PWSTR p;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out = p; ok = true; CoTaskMemFree(p); }
            it->Release();
        }
    }
    d->Release();
    return ok;
}

// ---- conversion thread -----------------------------------------------------------------------------------------
struct Job { int idx; std::wstring src, out; int check; };
struct ProgressMsg { int idx, done, total; };

static void post_log(const std::wstring &s) { PostMessageW(g_wnd, WM_APP_LOG, 0, (LPARAM) new std::wstring(s)); }

static void run_jobs(std::vector<Job> jobs)
{
    for (size_t k = 0; k < jobs.size() && !g_cancel; k++) {
        Job &j = jobs[k];
        post_log(fmt(L"%s -> %s", file_name(j.src).c_str(), j.out.c_str()));
        Crx2MlvOpts o;
        o.check = j.check;
        o.cancel = &g_cancel;
        o.log = [](const std::string &s) { post_log(L"  " + w16(s)); };
        std::atomic<int> last{-1};
        int idx = j.idx;
        o.progress = [idx, &last](int d, int n) {
            int l = last.load();
            if (d - l >= 4 || d == n) {
                if (last.compare_exchange_strong(l, d)) PostMessageW(g_wnd, WM_APP_PROGRESS, 0, (LPARAM) new ProgressMsg{idx, d, n});
            }
        };
        int rc = crx2mlv_convert(u8(j.src), u8(j.out), o);
        PostMessageW(g_wnd, WM_APP_CLIPDONE, j.idx, rc);
    }
    PostMessageW(g_wnd, WM_APP_ALLDONE, 0, 0);
}

static ULONGLONG g_t0;
static int g_clip_n, g_clip_k;

static void start_convert()
{
    std::wstring outdir = out_dir_clean();
    if (outdir.empty()) { MessageBoxW(g_wnd, L"Choose an output folder first.", L"crx2mlv", MB_ICONINFORMATION); return; }
    int r = SHCreateDirectoryExW(g_wnd, outdir.c_str(), nullptr);
    if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS) {
        MessageBoxW(g_wnd, (L"Can't create the output folder:\n" + outdir).c_str(), L"crx2mlv", MB_ICONERROR);
        return;
    }
    save_settings();
    int check = SendMessageW(g_verify, BM_GETCHECK, 0, 0) == BST_CHECKED ? 5 : 0;
    std::vector<Job> jobs;
    unsigned long long need = 0;
    int exist = 0;
    for (int i : targets()) {
        Item &x = g_items[i];
        std::wstring out = out_path(x);
        if (_wcsicmp(out.c_str(), x.path.c_str()) == 0) continue;
        if (GetFileAttributesW(out.c_str()) != INVALID_FILE_ATTRIBUTES) exist++;
        need += out_bytes(x);
        jobs.push_back({(int)i, x.path, out, check});
    }
    if (jobs.empty()) return;
    if (exist) {
        int a = MessageBoxW(g_wnd, fmt(L"%d converted file(s) already exist in the output folder.\n\nOverwrite them?", exist).c_str(),
                            L"crx2mlv", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (a == IDCANCEL) return;
        if (a == IDNO) {
            std::vector<Job> keep;
            for (auto &j : jobs) if (GetFileAttributesW(j.out.c_str()) == INVALID_FILE_ATTRIBUTES) keep.push_back(j);
                else { g_items[j.idx].status = L"Skipped (already converted)"; }
            jobs.swap(keep);
            need = 0;
            for (auto &j : jobs) need += out_bytes(g_items[j.idx]);
            list_refresh();
            if (jobs.empty()) return;
        }
    }
    ULARGE_INTEGER freeb;
    if (GetDiskFreeSpaceExW(outdir.c_str(), &freeb, nullptr, nullptr) && freeb.QuadPart < need + (64ull << 20)) {
        int a = MessageBoxW(g_wnd, fmt(L"The converted clips need about %s, but the output drive has %s free.\n\nStart anyway?",
                                       human_size(need).c_str(), human_size(freeb.QuadPart).c_str()).c_str(),
                            L"crx2mlv", MB_YESNO | MB_ICONWARNING);
        if (a != IDYES) return;
    }
    for (auto &j : jobs) { g_items[j.idx].status = L"Waiting"; list_set(j.idx, 3, L"Waiting"); }
    g_cancel = false;
    g_running = true;
    g_clip_n = (int)jobs.size();
    g_clip_k = 0;
    g_t0 = GetTickCount64();
    SendMessageW(g_progress, PBM_SETRANGE32, 0, 1000);
    SendMessageW(g_progress, PBM_SETPOS, 0, 0);
    update_buttons();
    log_line(fmt(L"Converting %d clip(s), about %s of output, into %s", (int)jobs.size(), human_size(need).c_str(), outdir.c_str()));
    g_worker = std::thread(run_jobs, jobs);
}

// ---- layout ----------------------------------------------------------------------------------------------------
static int S(int v) { return MulDiv(v, (int)g_dpi, 96); }

static void make_font()
{
    NONCLIENTMETRICSW m = {};
    m.cbSize = sizeof m;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0, g_dpi);
    if (g_font) DeleteObject(g_font);
    g_font = CreateFontIndirectW(&m.lfMessageFont);
    EnumChildWindows(g_wnd, [](HWND h, LPARAM f) -> BOOL { SendMessageW(h, WM_SETFONT, f, TRUE); return TRUE; }, (LPARAM)g_font);
}

static void set_columns()
{
    RECT r; GetClientRect(g_list, &r);
    int w = r.right - r.left;
    int c1 = S(170), c2 = S(70), c0 = S(170);
    int c3 = std::max(S(120), w - c0 - c1 - c2 - S(4));
    int cw[4] = {c0, c1, c2, c3};
    for (int i = 0; i < 4; i++) SendMessageW(g_list, LVM_SETCOLUMNWIDTH, i, cw[i]);
}

static void layout()
{
    RECT rc; GetClientRect(g_wnd, &rc);
    int W = rc.right, H = rc.bottom, m = S(12), bh = S(28), g = S(8);
    int y = m;
    MoveWindow(g_hint, m, y, W - 2 * m, S(20), TRUE); y += S(24);
    int bottom_block = bh + g + bh + g + S(18) + g + S(20) + g + S(96) + g + bh + m;
    int lh = std::max(S(80), H - y - bottom_block);
    MoveWindow(g_list, m, y, W - 2 * m, lh, TRUE); y += lh + g;
    int bw = S(110), x = m;
    MoveWindow(g_addfiles, x, y, bw, bh, TRUE); x += bw + g;
    MoveWindow(g_addfolder, x, y, bw + S(20), bh, TRUE); x += bw + S(20) + g;
    MoveWindow(g_remove, x, y, S(90), bh, TRUE); x += S(90) + g;
    MoveWindow(g_clear, x, y, S(90), bh, TRUE);
    y += bh + g;
    int lw = S(92);
    MoveWindow(g_outlabel, m, y + S(5), lw, S(20), TRUE);
    MoveWindow(g_outdir, m + lw, y + S(2), W - 2 * m - lw - S(100) - g, bh - S(4), TRUE);
    MoveWindow(g_browse, W - m - S(100), y, S(100), bh, TRUE);
    y += bh + g;
    MoveWindow(g_progress, m, y, W - 2 * m, S(18), TRUE); y += S(18) + g;
    MoveWindow(g_status, m, y, W - 2 * m, S(20), TRUE); y += S(20) + g;
    MoveWindow(g_log, m, y, W - 2 * m, S(96), TRUE); y += S(96) + g;
    MoveWindow(g_verify, m, y + S(4), S(300), S(22), TRUE);
    MoveWindow(g_openout, W - m - S(130) - g - S(170), y, S(170), bh, TRUE);
    MoveWindow(g_convert, W - m - S(130), y, S(130), bh, TRUE);
    set_columns();
}

static HWND mk(const wchar_t *cls, const wchar_t *text, DWORD style, int id, DWORD ex = 0)
{
    return CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, g_wnd, (HMENU)(INT_PTR)id, g_inst, nullptr);
}

static void create_controls()
{
    g_hint = mk(L"STATIC", L"Canon EOS R lossless clips (RAW video, HFR raw, 4K tall/wide) -> uncompressed MLV for MLV App. Drop clips or the card here.", SS_LEFT | SS_ENDELLIPSIS, ID_HINT);
    g_list = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SHOWSELALWAYS | WS_TABSTOP, ID_LIST, WS_EX_CLIENTEDGE);
    SendMessageW(g_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowTheme(g_list, L"Explorer", nullptr);
    const wchar_t *cols[] = {L"Clip", L"Format", L"Frames", L"Status"};
    for (int i = 0; i < 4; i++) {
        LVCOLUMNW c = {};
        c.mask = LVCF_TEXT | LVCF_WIDTH | (i == 2 ? LVCF_FMT : 0);
        c.fmt = LVCFMT_RIGHT;
        c.cx = 100; c.pszText = (LPWSTR)cols[i];
        SendMessageW(g_list, LVM_INSERTCOLUMNW, i, (LPARAM)&c);
    }
    g_addfiles = mk(L"BUTTON", L"Add clips...", BS_PUSHBUTTON | WS_TABSTOP, ID_ADDFILES);
    g_addfolder = mk(L"BUTTON", L"Add card / folder...", BS_PUSHBUTTON | WS_TABSTOP, ID_ADDFOLDER);
    g_remove = mk(L"BUTTON", L"Remove", BS_PUSHBUTTON | WS_TABSTOP, ID_REMOVE);
    g_clear = mk(L"BUTTON", L"Clear list", BS_PUSHBUTTON | WS_TABSTOP, ID_CLEAR);
    g_outlabel = mk(L"STATIC", L"Output folder:", SS_LEFT, ID_OUTLABEL);
    g_outdir = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, ID_OUTDIR, WS_EX_CLIENTEDGE);
    g_browse = mk(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, ID_BROWSE);
    g_progress = mk(PROGRESS_CLASSW, L"", PBS_SMOOTH, ID_PROGRESS);
    g_status = mk(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, ID_STATUS);
    g_log = mk(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, ID_LOG, WS_EX_CLIENTEDGE);
    g_verify = mk(L"BUTTON", L"Verify 5 frames of each converted clip", BS_AUTOCHECKBOX | WS_TABSTOP, ID_VERIFY);
    g_openout = mk(L"BUTTON", L"Open output folder", BS_PUSHBUTTON | WS_TABSTOP, ID_OPENOUT);
    g_convert = mk(L"BUTTON", L"Convert", BS_DEFPUSHBUTTON | WS_TABSTOP, ID_CONVERT);
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_wnd = h;
        g_dpi = GetDpiForWindow(h);
        create_controls();
        make_font();
        load_settings();
        DragAcceptFiles(h, TRUE);
        update_buttons();
        return 0;
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        RECT *r = (RECT *)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        make_font();
        layout();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = S(640); mm->ptMinTrackSize.y = S(480);
        return 0;
    }
    case WM_SIZE:
        layout();
        return 0;
    case WM_CTLCOLORSTATIC:
        if ((HWND)lp == g_log) { SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW)); return (LRESULT)GetSysColorBrush(COLOR_WINDOW); }
        break;
    case WM_DROPFILES: {
        if (g_running) { DragFinish((HDROP)wp); return 0; }
        HDROP d = (HDROP)wp;
        UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        for (UINT i = 0; i < n; i++) {
            wchar_t p[32768];
            if (DragQueryFileW(d, i, p, 32768)) add_any(p);
        }
        DragFinish(d);
        SetCursor(old);
        list_refresh();
        update_buttons();
        return 0;
    }
    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)lp;
        if (nh->idFrom == ID_LIST && nh->code == LVN_ITEMCHANGED && !g_running) update_buttons();
        if (nh->idFrom == ID_LIST && nh->code == LVN_KEYDOWN && ((NMLVKEYDOWN *)lp)->wVKey == 'A' && (GetKeyState(VK_CONTROL) & 0x8000))
            for (int i = 0; i < (int)g_items.size(); i++) ListView_SetItemState(g_list, i, LVIS_SELECTED, LVIS_SELECTED);
        if (nh->idFrom == ID_LIST && nh->code == LVN_KEYDOWN && ((NMLVKEYDOWN *)lp)->wVKey == VK_DELETE && !g_running)
            SendMessageW(h, WM_COMMAND, ID_REMOVE, 0);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_OUTDIR && HIWORD(wp) == EN_KILLFOCUS && !g_running) {
            for (auto &x : g_items) if (x.probe_rc == CRX2MLV_OK)
                x.status = GetFileAttributesW(out_path(x).c_str()) != INVALID_FILE_ATTRIBUTES ? L"Ready (already converted once)" : L"Ready";
            list_refresh(); update_buttons();
            return 0;
        }
        switch (LOWORD(wp)) {
        case ID_ADDFILES: pick_files(); list_refresh(); update_buttons(); break;
        case ID_ADDFOLDER: {
            std::wstring d;
            if (pick_folder(L"Add every MLV clip in a folder (e.g. the card)", d)) {
                HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
                add_folder(d, 1);
                SetCursor(old);
                list_refresh(); update_buttons();
            }
            break;
        }
        case ID_REMOVE: {
            for (int i = (int)g_items.size() - 1; i >= 0; i--)
                if (SendMessageW(g_list, LVM_GETITEMSTATE, i, LVIS_SELECTED) & LVIS_SELECTED) g_items.erase(g_items.begin() + i);
            list_refresh(); update_buttons();
            break;
        }
        case ID_CLEAR: g_items.clear(); list_refresh(); update_buttons(); break;
        case ID_BROWSE: {
            std::wstring d;
            if (pick_folder(L"Where should the converted clips go?", d)) {
                SetWindowTextW(g_outdir, d.c_str()); save_settings();
                SendMessageW(h, WM_COMMAND, MAKEWPARAM(ID_OUTDIR, EN_KILLFOCUS), 0);
            }
            break;
        }
        case ID_OPENOUT: {
            std::wstring d = get_text(g_outdir);
            if (GetFileAttributesW(d.c_str()) == INVALID_FILE_ATTRIBUTES)
                MessageBoxW(h, L"The output folder doesn't exist yet: it is created by the first conversion.", L"crx2mlv", MB_ICONINFORMATION);
            else ShellExecuteW(h, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case ID_CONVERT:
            if (g_running) { g_cancel = true; SetWindowTextW(g_status, L"Cancelling..."); EnableWindow(g_convert, FALSE); }
            else start_convert();
            break;
        }
        return 0;
    case WM_APP_LOG: {
        std::wstring *s = (std::wstring *)lp;
        log_line(*s);
        delete s;
        return 0;
    }
    case WM_APP_PROGRESS: {
        ProgressMsg *p = (ProgressMsg *)lp;
        Item &x = g_items[p->idx];
        x.status = fmt(L"Converting: %d / %d frames", p->done, p->total);
        list_set(p->idx, 3, x.status);
        double frac = (g_clip_k + (p->total ? (double)p->done / p->total : 1)) / g_clip_n;
        SendMessageW(g_progress, PBM_SETPOS, (int)(frac * 1000), 0);
        double el = (GetTickCount64() - g_t0) / 1000.0;
        std::wstring eta = frac > 0.02 ? fmt(L", about %.0f s left", el / frac - el) : L"";
        SetWindowTextW(g_status, fmt(L"Clip %d of %d: %s, frame %d of %d%s", g_clip_k + 1, g_clip_n,
                                     file_name(x.path).c_str(), p->done, p->total, eta.c_str()).c_str());
        delete p;
        return 0;
    }
    case WM_APP_CLIPDONE: {
        Item &x = g_items[wp];
        int rc = (int)lp;
        x.status = rc == CRX2MLV_OK ? L"Done" : rc == CRX2MLV_BADFRAMES ? L"Done, some frames FAILED (see log)"
                 : rc == CRX2MLV_CANCELLED ? L"Cancelled" : rc == CRX2MLV_NOTLOSSLESS ? L"Not lossless: skipped" : L"FAILED (see log)";
        list_set((int)wp, 3, x.status);
        g_clip_k++;
        return 0;
    }
    case WM_APP_ALLDONE: {
        if (g_worker.joinable()) g_worker.join();
        g_running = false;
        double el = (GetTickCount64() - g_t0) / 1000.0;
        bool cancelled = g_cancel;
        update_buttons();
        SetWindowTextW(g_status, cancelled ? L"Cancelled." : fmt(L"Finished in %.0f s. Open the _RAW.MLV files in MLV App.", el).c_str());
        if (!cancelled) SendMessageW(g_progress, PBM_SETPOS, 1000, 0);
        log_line(cancelled ? L"Cancelled." : fmt(L"Finished in %.0f s.", el));
        FLASHWINFO fi = {sizeof fi, h, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
        FlashWindowEx(&fi);
        return 0;
    }
    case WM_CLOSE:
        if (g_running) {
            if (MessageBoxW(h, L"A conversion is running. Stop it and quit?\n(The unfinished file is deleted.)", L"crx2mlv",
                            MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            g_cancel = true;
            if (g_worker.joinable()) g_worker.join();
        }
        save_settings();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    g_inst = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX ic = {sizeof ic, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&ic);
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"crx2mlv_gui";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);
    UINT dpi = GetDpiForSystem();
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"EOS R lossless -> MLV converter", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             MulDiv(820, dpi, 96), MulDiv(620, dpi, 96), nullptr, nullptr, inst, nullptr);
    // files given on the command line (e.g. dropped onto the .exe icon) go straight into the list
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) add_any(argv[i]);
    LocalFree(argv);
    list_refresh();
    update_buttons();
    ShowWindow(h, show);
    UpdateWindow(h);
    layout();
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        if (!IsDialogMessageW(h, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    CoUninitialize();
    return 0;
}
