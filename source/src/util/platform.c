#include "util/platform.h"

#include <stdlib.h>
#include <string.h>

#define VF_AUTOSTART_NAME "mic thingy"
#define VF_AUTOSTART_ARGS "--autostart --minimized"

/* ======================================================================= Windows */
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>

static int to_w(const char *s, wchar_t *w, int n)
{
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) > 0 ? 0 : -1;
}
static int to_u8(const wchar_t *w, char *s, int n)
{
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) > 0 ? 0 : -1;
}

FILE *vf_fopen(const char *path, const char *mode)
{
    wchar_t wp[VF_PATH_MAX], wm[16];
    if (to_w(path, wp, VF_PATH_MAX) || to_w(mode, wm, 16)) return NULL;
    return _wfopen(wp, wm);
}

int vf_mkdir_p(const char *path)
{
    if (!path || !path[0]) return -1;
    wchar_t wp[VF_PATH_MAX];
    if (to_w(path, wp, VF_PATH_MAX)) return -1;
    for (wchar_t *p = wp + 1; *p; p++) {
        if ((*p == L'\\' || *p == L'/') && p[-1] != L':') {
            wchar_t c = *p;
            *p = 0;
            CreateDirectoryW(wp, NULL);
            *p = c;
        }
    }
    if (!CreateDirectoryW(wp, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;
    return 0;
}

int vf_remove(const char *path)
{
    wchar_t wp[VF_PATH_MAX];
    if (to_w(path, wp, VF_PATH_MAX)) return -1;
    return DeleteFileW(wp) ? 0 : -1;
}

int vf_replace_file(const char *tmp, const char *dst)
{
    wchar_t a[VF_PATH_MAX], b[VF_PATH_MAX];
    if (to_w(tmp, a, VF_PATH_MAX) || to_w(dst, b, VF_PATH_MAX)) return -1;
    return MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}

/* Puts `newf` in place of `target`, which may be the running program: Windows lets a running .exe be renamed but not
 * overwritten, so the old file goes to <target>.old first (deleted by the next start) and is restored if the move fails. */
int vf_swap_file(const char *newf, const char *target)
{
    wchar_t a[VF_PATH_MAX], b[VF_PATH_MAX], old[VF_PATH_MAX + 8];
    if (to_w(newf, a, VF_PATH_MAX) || to_w(target, b, VF_PATH_MAX)) return -1;
    if ((size_t)swprintf(old, VF_PATH_MAX + 8, L"%ls.old", b) >= VF_PATH_MAX + 8) return -1;
    DeleteFileW(old);
    const int had = GetFileAttributesW(b) != INVALID_FILE_ATTRIBUTES;
    if (had && !MoveFileExW(b, old, MOVEFILE_REPLACE_EXISTING)) return -1;
    if (!MoveFileExW(a, b, 0)) {
        if (had) MoveFileExW(old, b, MOVEFILE_REPLACE_EXISTING);
        return -1;
    }
    return 0;
}

unsigned long vf_current_pid(void) { return (unsigned long)GetCurrentProcessId(); }

int vf_wait_pid(unsigned long pid, int timeout_ms)
{
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) return 0;                                   /* already gone */
    const DWORD r = WaitForSingleObject(h, (DWORD)timeout_ms);
    CloseHandle(h);
    return r == WAIT_OBJECT_0 ? 0 : -1;
}

int vf_spawn_after_update(const char *exe, unsigned long wait_pid)
{
    wchar_t w[VF_PATH_MAX], dir[VF_PATH_MAX], cmd[VF_PATH_MAX + 48];
    if (to_w(exe, w, VF_PATH_MAX)) return -1;
    if ((size_t)swprintf(cmd, VF_PATH_MAX + 48, L"\"%ls\" --after-update %lu", w, wait_pid) >= VF_PATH_MAX + 48) return -1;
    wcscpy(dir, w);
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(w, cmd, NULL, NULL, FALSE, 0, NULL, slash ? dir : NULL, &si, &pi)) return -1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

int vf_config_dir(char *out, size_t n)
{
    const wchar_t *ov = _wgetenv(L"VF_CONFIG_DIR");
    const wchar_t *app = _wgetenv(L"APPDATA");
    char base[VF_PATH_MAX];
    if (ov && *ov) {
        if (to_u8(ov, out, (int)n)) return -1;
    } else {
        if (!app || to_u8(app, base, VF_PATH_MAX)) return -1;
        if ((size_t)snprintf(out, n, "%s\\mic thingy", base) >= n) return -1;
        /* the app was called VoiceFilter before: carry its settings and presets over once */
        wchar_t wnew[VF_PATH_MAX], wold[VF_PATH_MAX + 16];
        char old[VF_PATH_MAX + 16];
        snprintf(old, sizeof old, "%s\\VoiceFilter", base);
        if (!to_w(out, wnew, VF_PATH_MAX) && !to_w(old, wold, VF_PATH_MAX + 16) &&
            GetFileAttributesW(wnew) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(wold) != INVALID_FILE_ATTRIBUTES)
            MoveFileW(wold, wnew);
    }
    return vf_mkdir_p(out);
}

int vf_list_files(const char *dir, const char *ext, void (*fn)(const char *, void *), void *user)
{
    char pat[VF_PATH_MAX];
    wchar_t wpat[VF_PATH_MAX];
    snprintf(pat, sizeof pat, "%s\\*%s", dir, ext);
    if (to_w(pat, wpat, VF_PATH_MAX)) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int count = 0;
    const size_t el = strlen(ext);
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char name[512];
        if (to_u8(fd.cFileName, name, sizeof name)) continue;
        size_t l = strlen(name);
        if (l <= el || _stricmp(name + l - el, ext) != 0) continue;
        name[l - el] = '\0';
        fn(name, user);
        count++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return count;
}

int vf_executable_path(char *out, size_t n)
{
    wchar_t w[VF_PATH_MAX];
    DWORD l = GetModuleFileNameW(NULL, w, VF_PATH_MAX);
    if (l == 0 || l >= VF_PATH_MAX) return -1;
    return to_u8(w, out, (int)n);
}

#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#ifndef LOAD_LIBRARY_SEARCH_USER_DIRS
#define LOAD_LIBRARY_SEARCH_USER_DIRS 0x00000400
#endif

void vf_harden_process(void)
{
    SetDllDirectoryW(L"");                 /* no DLLs from the current directory */
    SetSearchPathMode(BASE_SEARCH_PATH_ENABLE_SAFE_SEARCHMODE | BASE_SEARCH_PATH_PERMANENT);
    /* Every later LoadLibrary("name.dll") - ours, GLFW's (xinput, dinput8, dwmapi...), miniaudio's - searches System32
     * only, not the folder the .exe sits in: a DLL dropped next to a downloaded mic-thingy.exe is never loaded.
     * Looked up at run time so the program still starts on a Windows without the function (pre-KB2533623). */
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    BOOL (WINAPI *set_dirs)(DWORD) = k32 ? (BOOL (WINAPI *)(DWORD))(void (*)(void))GetProcAddress(k32, "SetDefaultDllDirectories") : NULL;
    if (set_dirs) set_dirs(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS);
}

void *vf_load_system_library(const char *name)
{
    wchar_t w[64];
    if (!name || strchr(name, '\\') || strchr(name, '/') || strchr(name, ':') || to_w(name, w, 64)) return NULL;   /* bare names only */
    return (void *)LoadLibraryExW(w, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

int vf_autostart_get_named(const char *name)
{
    wchar_t wn[256];
    if (to_w(name, wn, 256)) return 0;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return 0;
    LONG r = RegQueryValueExW(k, wn, NULL, NULL, NULL, NULL);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static int installed_exe(const wchar_t *self, wchar_t *out, size_t n);      /* stable copy, see the Start menu section */

int vf_autostart_set_named(const char *name, int enable)
{
    wchar_t wn[256];
    if (to_w(name, wn, 256)) return -1;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return -1;
    LONG r;
    if (enable) {
        wchar_t exe[VF_PATH_MAX], cmd[VF_PATH_MAX + 64];
        DWORD l = GetModuleFileNameW(NULL, exe, VF_PATH_MAX);
        if (l == 0 || l >= VF_PATH_MAX) { RegCloseKey(k); return -1; }
        wchar_t inst[MAX_PATH];                      /* start the stable copy, so deleting a build folder cannot break autostart */
        if (l < MAX_PATH && installed_exe(exe, inst, MAX_PATH) == 0 && GetFileAttributesW(inst) != INVALID_FILE_ATTRIBUTES)
            wcscpy(exe, inst);
        wcscpy(cmd, L"\"");
        wcscat(cmd, exe);
        wcscat(cmd, L"\" --autostart --minimized");     /* = VF_AUTOSTART_ARGS */
        r = RegSetValueExW(k, wn, 0, REG_SZ, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, wn);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS ? 0 : -1;
}

/* ---- Start menu shortcut (Windows search finds programs by their Start menu entries) ---- */
#define COBJMACROS
#include <objbase.h>
#include <shlobj.h>

static int startmenu_lnk(wchar_t *out, size_t n)
{
    wchar_t dir[MAX_PATH];
    if (SHGetFolderPathW(NULL, CSIDL_PROGRAMS, NULL, 0, dir) != S_OK) return -1;
    return (size_t)swprintf(out, n, L"%ls\\mic thingy.lnk", dir) < n ? 0 : -1;
}

int vf_startmenu_exists(void)
{
    wchar_t p[MAX_PATH + 32];
    return startmenu_lnk(p, MAX_PATH + 32) == 0 && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

/* The shortcut must not break when a build folder is moved or deleted, so it points at a private copy:
 * %LOCALAPPDATA%\Programs\mic thingy\mic-thingy.exe. Running any newer mic-thingy.exe refreshes that copy
 * (only if the running file is newer; a copy that is in use is renamed aside first, which Windows allows). */
static int installed_exe(const wchar_t *self, wchar_t *out, size_t n)
{
    wchar_t base[MAX_PATH], dir[MAX_PATH + 40];
    const wchar_t *name = wcsrchr(self, L'\\');
    if (_wcsicmp(name ? name + 1 : self, L"mic-thingy.exe") != 0) return -1;     /* only the GUI is ever copied (not test programs, not the CLI) */
    if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) != S_OK) return -1;
    if ((size_t)swprintf(dir, MAX_PATH + 40, L"%ls\\Programs\\mic thingy", base) >= MAX_PATH + 40) return -1;
    if ((size_t)swprintf(out, n, L"%ls\\mic-thingy.exe", dir) >= n) return -1;
    if (_wcsicmp(self, out) == 0) return 0;                              /* already running from there */

    WIN32_FILE_ATTRIBUTE_DATA src, dst;
    if (!GetFileAttributesExW(self, GetFileExInfoStandard, &src)) return -1;
    const int have = GetFileAttributesExW(out, GetFileExInfoStandard, &dst) != 0;
    /* current = same size and not older; a different size (another version, even with an older timestamp, e.g. an
     * unzipped release) replaces it too */
    if (have && src.nFileSizeLow == dst.nFileSizeLow && src.nFileSizeHigh == dst.nFileSizeHigh
        && CompareFileTime(&src.ftLastWriteTime, &dst.ftLastWriteTime) <= 0) return 0;

    wchar_t *p = wcschr(dir + 3, L'\\');                                  /* create Programs\mic thingy step by step */
    while (p) { *p = 0; CreateDirectoryW(dir, NULL); *p = L'\\'; p = wcschr(p + 1, L'\\'); }
    CreateDirectoryW(dir, NULL);
    wchar_t old[MAX_PATH + 40];
    swprintf(old, MAX_PATH + 40, L"%ls.old", out);
    DeleteFileW(old);
    if (have) MoveFileExW(out, old, MOVEFILE_REPLACE_EXISTING);           /* works even while that copy runs */
    if (!CopyFileW(self, out, FALSE)) {
        if (have) MoveFileExW(old, out, MOVEFILE_REPLACE_EXISTING);       /* put the previous copy back */
        return have ? 0 : -1;
    }
    DeleteFileW(old);                                                     /* fails while the old copy runs: harmless */
    return 0;
}

int vf_startmenu_set(int enable)
{
    wchar_t lnk[MAX_PATH + 32], self[MAX_PATH], exe[MAX_PATH];
    if (startmenu_lnk(lnk, MAX_PATH + 32)) return -1;
    if (!enable) return (DeleteFileW(lnk) || GetLastError() == ERROR_FILE_NOT_FOUND) ? 0 : -1;
    const DWORD el = GetModuleFileNameW(NULL, self, MAX_PATH);
    if (el == 0 || el >= MAX_PATH) return -1;
    wcscpy(exe, self);
    wchar_t inst[MAX_PATH];
    if (installed_exe(self, inst, MAX_PATH) == 0 && GetFileAttributesW(inst) != INVALID_FILE_ATTRIBUTES) wcscpy(exe, inst);

    const HRESULT ci = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    const int own = SUCCEEDED(ci);                      /* RPC_E_CHANGED_MODE: COM already up in another mode - still usable */
    int rc = -1;
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl)) &&
        SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
        wchar_t cur[MAX_PATH] = L"";
        if (SUCCEEDED(pf->lpVtbl->Load(pf, lnk, STGM_READ)) &&
            SUCCEEDED(IShellLinkW_GetPath(sl, cur, MAX_PATH, NULL, 0)) && _wcsicmp(cur, exe) == 0) {
            rc = 0;                                     /* already there and pointing at this program */
        } else {
            wchar_t wd[MAX_PATH];
            wcscpy(wd, exe);
            wchar_t *slash = wcsrchr(wd, L'\\');
            if (slash) *slash = 0;
            IShellLinkW_SetPath(sl, exe);
            IShellLinkW_SetWorkingDirectory(sl, wd);
            IShellLinkW_SetDescription(sl, L"Real-time microphone noise filter");
            IShellLinkW_SetIconLocation(sl, exe, 0);
            rc = SUCCEEDED(pf->lpVtbl->Save(pf, lnk, TRUE)) ? 0 : -1;
        }
    }
    if (pf) pf->lpVtbl->Release(pf);
    if (sl) IShellLinkW_Release(sl);
    if (own) CoUninitialize();
    return rc;
}

/* ======================================================================= POSIX */
#else
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

FILE *vf_fopen(const char *path, const char *mode) { return fopen(path, mode); }

int vf_mkdir_p(const char *path)
{
    if (!path || !path[0]) return -1;
    char tmp[VF_PATH_MAX];
    if (strlen(path) >= sizeof tmp) return -1;
    strcpy(tmp, path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

void vf_harden_process(void) {}
void *vf_load_system_library(const char *name) { (void)name; return NULL; }
int vf_startmenu_set(int enable) { (void)enable; return -1; }   /* Linux: packaging/linux/install.sh */
int vf_startmenu_exists(void) { return 0; }
int vf_remove(const char *path) { return remove(path); }
int vf_replace_file(const char *tmp, const char *dst) { return rename(tmp, dst); }

/* rename() over a running executable is fine on Linux (the old inode lives on until the process exits) */
int vf_swap_file(const char *newf, const char *target)
{
    chmod(newf, 0755);
    return rename(newf, target) == 0 ? 0 : -1;
}

unsigned long vf_current_pid(void) { return (unsigned long)getpid(); }

int vf_wait_pid(unsigned long pid, int timeout_ms)
{
    if (pid == 0 || pid > (unsigned long)INT_MAX) return -1;
    for (int waited = 0; waited <= timeout_ms; waited += 50) {
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) return 0;
        usleep(50 * 1000);
    }
    return -1;
}

int vf_spawn_after_update(const char *exe, unsigned long wait_pid)
{
    char pid[24];
    snprintf(pid, sizeof pid, "%lu", wait_pid);
    const pid_t c = fork();
    if (c < 0) return -1;
    if (c == 0) {
        setsid();
        execl(exe, exe, "--after-update", pid, (char *)NULL);
        _exit(127);
    }
    return 0;
}

static int xdg_config_home(char *out, size_t n)
{
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) return (size_t)snprintf(out, n, "%s", x) < n ? 0 : -1;
    if (!h || !*h) return -1;
    return (size_t)snprintf(out, n, "%s/.config", h) < n ? 0 : -1;
}

int vf_config_dir(char *out, size_t n)
{
    const char *ov = getenv("VF_CONFIG_DIR");
    if (ov && *ov) {
        if ((size_t)snprintf(out, n, "%s", ov) >= n) return -1;
    } else {
        char base[VF_PATH_MAX], old[VF_PATH_MAX + 16];
        if (xdg_config_home(base, sizeof base)) return -1;
        if ((size_t)snprintf(out, n, "%s/mic-thingy", base) >= n) return -1;
        /* the app was called VoiceFilter before: carry its settings and presets over once */
        snprintf(old, sizeof old, "%s/voicefilter", base);
        if (access(out, F_OK) != 0 && access(old, F_OK) == 0) rename(old, out);
    }
    return vf_mkdir_p(out);
}

int vf_list_files(const char *dir, const char *ext, void (*fn)(const char *, void *), void *user)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int count = 0;
    const size_t el = strlen(ext);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char name[512], full[VF_PATH_MAX];
        snprintf(name, sizeof name, "%s", e->d_name);
        size_t l = strlen(name);
        if (name[0] == '.' || l <= el || strcasecmp(name + l - el, ext) != 0) continue;
        if ((size_t)snprintf(full, sizeof full, "%s/%s", dir, e->d_name) >= sizeof full) continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        name[l - el] = '\0';
        fn(name, user);
        count++;
    }
    closedir(d);
    return count;
}

int vf_executable_path(char *out, size_t n)
{
    if (!out || n < 2) return -1;
    ssize_t l = readlink("/proc/self/exe", out, n - 1);
    if (l <= 0 || (size_t)l >= n - 1) return -1;
    out[l] = '\0';
    return 0;
}

static int desktop_path(const char *name, char *out, size_t n)
{
    char base[VF_PATH_MAX], file[128];
    if (xdg_config_home(base, sizeof base)) return -1;
    snprintf(file, sizeof file, "%s", name);
    for (char *c = file; *c; c++) if (*c == ' ') *c = '-';   /* "mic thingy" -> mic-thingy.desktop */
    return (size_t)snprintf(out, n, "%s/autostart/%s.desktop", base, file) < n ? 0 : -1;
}

int vf_autostart_get_named(const char *name)
{
    char p[VF_PATH_MAX];
    return desktop_path(name, p, sizeof p) == 0 && access(p, F_OK) == 0;
}

int vf_autostart_set_named(const char *name, int enable)
{
    char p[VF_PATH_MAX];
    if (desktop_path(name, p, sizeof p)) return -1;
    if (!enable) return (remove(p) == 0 || errno == ENOENT) ? 0 : -1;
    char dir[VF_PATH_MAX], exe[VF_PATH_MAX];
    snprintf(dir, sizeof dir, "%s", p);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0';
    if (vf_mkdir_p(dir) || vf_executable_path(exe, sizeof exe)) return -1;
    /* Exec= is parsed twice (string escapes, then quoting): inside the double quotes " ` $ and \ need a backslash,
     * which itself is written doubled, and % starts a field code. A path with a line break cannot be written. */
    char q[2 * VF_PATH_MAX + 8];
    size_t o = 0;
    for (const char *c = exe; *c; c++) {
        if (o + 6 >= sizeof q) return -1;
        if ((unsigned char)*c < 0x20) return -1;
        if (*c == '\\') { memcpy(q + o, "\\\\\\\\", 4); o += 4; }
        else if (*c == '"' || *c == '`' || *c == '$') { q[o++] = '\\'; q[o++] = '\\'; q[o++] = *c; }
        else if (*c == '%') { q[o++] = '%'; q[o++] = '%'; }
        else q[o++] = *c;
    }
    q[o] = '\0';
    FILE *f = fopen(p, "w");
    if (!f) return -1;
    fprintf(f, "[Desktop Entry]\nType=Application\nName=mic thingy\n"
               "Comment=Real-time microphone noise filter\n"
               "Exec=\"%s\" " VF_AUTOSTART_ARGS "\nTerminal=false\nX-GNOME-Autostart-enabled=true\n", q);
    return fclose(f) == 0 ? 0 : -1;
}
#endif

int vf_autostart_migrate(void)
{
#ifdef _WIN32
    const char *old = "VoiceFilter";
#else
    const char *old = "voicefilter";
#endif
    if (!vf_autostart_get_named(old)) return 0;
    vf_autostart_set_named(old, 0);
    vf_autostart_set_named(VF_AUTOSTART_NAME, 1);
    return 1;
}

int vf_autostart_get(void) { return vf_autostart_get_named(VF_AUTOSTART_NAME); }
int vf_autostart_set(int enable) { return vf_autostart_set_named(VF_AUTOSTART_NAME, enable); }

/* ---- documents folder, lock state ---- */
int vf_documents_dir(char *out, size_t n)
{
    char base[VF_PATH_MAX] = "";
#ifdef _WIN32
    wchar_t wdoc[MAX_PATH];
    char doc[VF_PATH_MAX] = "";
    if (SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, wdoc) == S_OK && to_u8(wdoc, doc, sizeof doc) == 0 && doc[0]) {
        if ((size_t)snprintf(base, sizeof base, "%s\\mic thingy", doc) >= sizeof base) base[0] = '\0';
    } else {
        const wchar_t *h = _wgetenv(L"USERPROFILE");
        if (h && h[0] && to_u8(h, doc, sizeof doc) == 0 && doc[0]) {
            if ((size_t)snprintf(base, sizeof base, "%s\\Documents\\mic thingy", doc) >= sizeof base) base[0] = '\0';
        }
    }
#else
    const char *h = getenv("HOME");
    if (h && h[0] && (size_t)snprintf(base, sizeof base, "%s/Documents/mic thingy", h) >= sizeof base) base[0] = '\0';
#endif
    if (base[0] && vf_mkdir_p(base) == 0) { return (size_t)snprintf(out, n, "%s", base) < n ? 0 : -1; }
    return vf_config_dir(out, n);
}

#ifdef _WIN32
int vf_screen_locked(void)
{
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP);   /* fails while the lock screen owns input */
    if (!d) return 1;
    CloseDesktop(d);
    return 0;
}
#else
int vf_screen_locked(void) { return 0; }
#endif
