// ==WindhawkMod==
// @id              refilebrowser-explorer-redirect
// @name            Redirect Explorer folder launches to ReFileBrowser
// @description     Redirects explorer.exe launches, SHOpenFolderAndSelectItems, and ShellExecuteExW folder opens to ReFileBrowser
// @version         1.3
// @author          stone
// @include         *
// @exclude         ReFileBrowser.exe
// @exclude         conhost.exe
// @exclude         csrss.exe
// @exclude         smss.exe
// @exclude         lsass.exe
// @exclude         winlogon.exe
// @exclude         services.exe
// @exclude         windhawk.exe
// @exclude         windhawk-ui.exe
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Redirect Explorer folder launches to ReFileBrowser

Intercepts all common ways Windows applications open folders or reveal files in
Explorer, without waiting for a system Explorer window to spawn:

1. `CreateProcessInternalW` — catches direct `explorer.exe <folder>`,
   `explorer.exe /select,<file>`, `/select=<file>`, `file:///...`, `\\?\...`,
   `shell:...`, `::{CLSID}`, and `/idlist,:handle:pid`.
2. `SHOpenFolderAndSelectItems` — catches Chrome, Edge, VS Code, Electron, QQ,
   WeChat, Steam, Everything, 7-Zip, JetBrains, etc. ("Show in folder" /
   "Reveal in File Explorer") directly with `--select`, avoiding `E_ABORT`
   timeouts or fallbacks to system Explorer.
3. `ShellExecuteExW` — catches `ShellExecute("open" / "explore" /
   "opennewwindow" / "opennewprocess", ...)` for `explorer.exe`, `file:///...`,
   `shell:...`, directories, and folder IDLists.

Left to Explorer: Control Panel (`::{26EE0668-...}` / `::{21EC2020-...}`),
non-folder shell items (links, archives, apps, URLs), COM launches
(`/factory`, `-Embedding`), unknown switches, and shell start-up (no taskbar).

Windhawk does not inject into elevated processes or into paths it treats as games
(for example `*\steamapps\common\*`). To cover such a program, add its exe to
Windhawk's process inclusion list.

Optional decision log: `%TEMP%\refilebrowser-redirect.log`.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- exePath: ""
  $name: ReFileBrowser.exe path
  $description: Leave empty to use the path registered by "ReFileBrowser.exe --register"
- redirectPlainLaunch: true
  $name: Also redirect "explorer.exe" with no arguments
  $description: While the shell is running, a plain explorer.exe opens a new Explorer window
- log: false
  $name: Log decisions to %TEMP%\refilebrowser-redirect.log
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <atomic>
#include <cwctype>
#include <string>
#include <vector>

namespace {

SRWLOCK g_settingsLock = SRWLOCK_INIT;
std::wstring g_exe;
std::atomic<bool> g_plainLaunch{true};
std::atomic<bool> g_log{false};

std::wstring GetExePath() {
    AcquireSRWLockShared(&g_settingsLock);
    std::wstring copy = g_exe;
    ReleaseSRWLockShared(&g_settingsLock);
    return copy;
}

thread_local bool g_inHook = false;

struct HookGuard {
    bool active = false;
    HookGuard() {
        if (!g_inHook) {
            g_inHook = true;
            active = true;
        }
    }
    ~HookGuard() {
        if (active) g_inHook = false;
    }
};

std::wstring Trim(const std::wstring& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == L' ' || s[b] == L'\t')) b++;
    while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t')) e--;
    return s.substr(b, e - b);
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool StartsWithI(const std::wstring& s, const wchar_t* prefix) {
    size_t n = wcslen(prefix);
    if (s.size() < n) return false;
    return _wcsnicmp(s.c_str(), prefix, n) == 0;
}

void FileLog(const std::wstring& line) {
    if (!g_log.load(std::memory_order_relaxed)) return;
    wchar_t path[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, path);
    if (n == 0 || n > MAX_PATH - 32) return;
    wcscat_s(path, L"refilebrowser-redirect.log");
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA | FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 1024 * 1024) {
        LARGE_INTEGER zero{};
        SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
    }
    LARGE_INTEGER endOff{};
    SetFilePointerEx(h, endOff, nullptr, FILE_END);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t self[MAX_PATH] = L"?";
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const wchar_t* base = wcsrchr(self, L'\\');
    wchar_t prefix[MAX_PATH + 64];
    swprintf_s(prefix, L"%02d:%02d:%02d.%03d %s(%u) ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
               base ? base + 1 : self, GetCurrentProcessId());
    std::wstring w = prefix + line + L"\r\n";
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string u(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), u.data(), len, nullptr, nullptr);
    DWORD written;
    WriteFile(h, u.data(), (DWORD)u.size(), &written, nullptr);
    CloseHandle(h);
}

bool ShellRunning() { return FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr; }
bool ReFileBrowserReady(std::wstring* outExe = nullptr) {
    std::wstring exe = GetExePath();
    if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    if (outExe) *outExe = std::move(exe);
    return true;
}

// Quote one argument for CommandLineToArgvW / .NET; a trailing backslash ("E:\") must be doubled.
std::wstring Quote(const std::wstring& s) {
    std::wstring q = L"\"" + s;
    if (!s.empty() && s.back() == L'\\') q += L'\\';
    return q + L"\"";
}

// Dynamic shell32/ole32/shlwapi helpers so we don't add static link dependencies or force-load shell32 into CLI apps.
using ILCombine_t = PIDLIST_ABSOLUTE(WINAPI*)(PCIDLIST_ABSOLUTE, PCUIDLIST_RELATIVE);
using ILFree_t = void(WINAPI*)(PIDLIST_RELATIVE);
using SHGetNameFromIDList_t = HRESULT(WINAPI*)(PCIDLIST_ABSOLUTE, SIGDN, PWSTR*);
using SHParseDisplayName_t = HRESULT(WINAPI*)(PCWSTR, IBindCtx*, PIDLIST_ABSOLUTE*, SFGAOF, SFGAOF*);
using SHGetFileInfoW_t = DWORD_PTR(WINAPI*)(LPCWSTR, DWORD, SHFILEINFOW*, UINT, UINT);
using CoTaskMemFree_t = void(WINAPI*)(LPVOID);
using SHLockShared_t = void*(WINAPI*)(HANDLE, DWORD);
using SHUnlockShared_t = BOOL(WINAPI*)(void*);

void FreeCoMem(void* p) {
    if (!p) return;
    HMODULE ole = GetModuleHandleW(L"ole32.dll");
    if (!ole) ole = LoadLibraryW(L"ole32.dll");
    if (auto fn = ole ? (CoTaskMemFree_t)GetProcAddress(ole, "CoTaskMemFree") : nullptr) fn(p);
}

bool IsControlPanelName(const std::wstring& name) {
    std::wstring s = name;
    if (StartsWithI(s, L"shell:")) s = s.substr(6);
    return StartsWithI(s, L"::{26EE0668-A00A-44D7-9371-BEB064C98683}") ||
           StartsWithI(s, L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
}

// Virtual shell folders known to host cleanly inside ReFileBrowser (ExplorerBrowser).
bool IsKnownHostableVirtual(const std::wstring& parsing) {
    std::wstring s = parsing;
    if (StartsWithI(s, L"shell:")) s = s.substr(6);
    static const wchar_t* kHostable[] = {
        L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}",  // This PC
        L"::{645FF040-5081-101B-9F08-00AA002F954E}",  // Recycle Bin
        L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}",  // Network
        L"::{031E4825-7B94-4DC3-B131-E946B44C8DD5}",  // Libraries
        L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}",  // Home / Quick Access
        L"::{E88865EA-0E1C-4E20-9AA6-EDCD0212C87C}",  // Gallery
    };
    for (auto p : kHostable) {
        if (StartsWithI(s, p)) return true;
    }
    return false;
}

bool GetPidlPath(HMODULE s32, PCIDLIST_ABSOLUTE pidl, bool allowVirtual, std::wstring* outTarget, bool* outIsFs) {
    if (!s32 || !pidl) return false;
    auto fnGetName = (SHGetNameFromIDList_t)GetProcAddress(s32, "SHGetNameFromIDList");
    if (!fnGetName) return false;

    PWSTR fs = nullptr;
    if (SUCCEEDED(fnGetName(pidl, SIGDN_FILESYSPATH, &fs)) && fs && *fs) {
        *outTarget = fs;
        if (outIsFs) *outIsFs = true;
        FreeCoMem(fs);
        return true;
    }
    if (fs) FreeCoMem(fs);
    if (!allowVirtual) return false;

    PWSTR parse = nullptr;
    if (SUCCEEDED(fnGetName(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parse)) && parse && *parse) {
        std::wstring s(parse);
        FreeCoMem(parse);
        if (IsControlPanelName(s)) return false;
        if (!IsKnownHostableVirtual(s)) return false;
        *outTarget = s;
        if (outIsFs) *outIsFs = false;
        return true;
    }
    if (parse) FreeCoMem(parse);
    return false;
}

int HexVal(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

std::wstring DecodeFileUri(const std::wstring& uri) {
    if (!StartsWithI(uri, L"file://")) return L"";
    std::wstring body = uri.substr(7);
    // Strip query/fragment if any
    size_t cut = body.find_first_of(L"?#");
    if (cut != std::wstring::npos) body.resize(cut);

    // Percent-decode UTF-8 bytes
    std::string utf8;
    utf8.reserve(body.size() * 2);
    for (size_t i = 0; i < body.size(); i++) {
        if (body[i] == L'%' && i + 2 < body.size()) {
            int hi = HexVal(body[i + 1]), lo = HexVal(body[i + 2]);
            if (hi >= 0 && lo >= 0) {
                utf8.push_back((char)((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        wchar_t wc = body[i];
        char tmp[8];
        int n = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, tmp, sizeof(tmp), nullptr, nullptr);
        if (n > 0) utf8.append(tmp, n);
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
    if (wlen <= 0) return L"";
    std::wstring decoded(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), decoded.data(), wlen);

    // file:///E:/dir -> E:\dir; file://localhost/E:/dir -> E:\dir; file://server/share -> \\server\share
    if (StartsWithI(decoded, L"localhost/")) decoded = decoded.substr(9);
    if (decoded.size() >= 3 && decoded[0] == L'/' && iswalpha(decoded[1]) && decoded[2] == L':') {
        decoded.erase(0, 1);
    } else if (!decoded.empty() && decoded[0] != L'/') {
        decoded = L"\\\\" + decoded;
    }
    for (auto& c : decoded) {
        if (c == L'/') c = L'\\';
    }
    return decoded;
}

std::wstring StripExtendedPrefix(const std::wstring& s) {
    if (StartsWithI(s, L"\\\\?\\UNC\\")) return L"\\\\" + s.substr(8);
    if (StartsWithI(s, L"\\\\?\\")) return s.substr(4);
    return s;
}

// First token of a command line (the program), and a pointer to what follows it.
std::wstring FirstToken(const wchar_t* cmd, const wchar_t** rest) {
    const wchar_t* p = cmd;
    while (*p == L' ' || *p == L'\t') p++;
    std::wstring tok;
    if (*p == L'"') {
        p++;
        while (*p && *p != L'"') tok.push_back(*p++);
        if (*p) p++;
    } else {
        while (*p && *p != L' ' && *p != L'\t') tok.push_back(*p++);
    }
    if (rest) *rest = p;
    return tok;
}

bool IsExplorerImage(const std::wstring& path) {
    std::wstring l = Lower(path);
    size_t slash = l.find_last_of(L"\\/");
    std::wstring base = slash == std::wstring::npos ? l : l.substr(slash + 1);
    return base == L"explorer.exe" || base == L"explorer";
}

// Explorer's own syntax: switches and the path are separated by commas, quotes protect commas.
std::vector<std::wstring> SplitExplorerArgs(const wchar_t* p) {
    std::vector<std::wstring> out;
    std::wstring cur;
    bool quoted = false;
    auto flush = [&] {
        std::wstring t = Trim(cur);
        cur.clear();
        while (!t.empty() && (t[0] == L'/' || t[0] == L'-')) {  // "/n /select C:\x" written with spaces
            size_t sp = t.find_first_of(L" \t");
            if (sp == std::wstring::npos) break;
            out.push_back(t.substr(0, sp));
            t = Trim(t.substr(sp));
        }
        if (!t.empty()) out.push_back(t);
    };
    for (; *p; p++) {
        if (*p == L'"') { quoted = !quoted; continue; }
        if (*p == L',' && !quoted) { flush(); continue; }
        cur.push_back(*p);
    }
    flush();
    return out;
}

std::wstring FullPath(const std::wstring& raw, const wchar_t* cwd) {
    wchar_t expanded[MAX_PATH * 4];
    DWORD n = ExpandEnvironmentStringsW(raw.c_str(), expanded, ARRAYSIZE(expanded));
    std::wstring s = (n > 0 && n <= ARRAYSIZE(expanded)) ? std::wstring(expanded) : raw;
    s = StripExtendedPrefix(s);
    for (auto& c : s) {
        if (c == L'/') c = L'\\';
    }
    bool rooted = (s.size() >= 2 && s[1] == L':') || (s.size() >= 2 && s[0] == L'\\' && s[1] == L'\\');
    if (!rooted && cwd && *cwd) {
        s = std::wstring(cwd) + (cwd[wcslen(cwd) - 1] == L'\\' ? L"" : L"\\") + s;
    }
    wchar_t full[MAX_PATH * 4];
    DWORD m = GetFullPathNameW(s.c_str(), ARRAYSIZE(full), full, nullptr);
    return (m > 0 && m < ARRAYSIZE(full)) ? std::wstring(full) : s;
}

bool TryResolveShellName(const std::wstring& raw, std::wstring* outTarget, bool* outIsFs) {
    if (IsControlPanelName(raw)) return false;
    HMODULE s32 = GetModuleHandleW(L"shell32.dll");
    if (!s32) s32 = LoadLibraryW(L"shell32.dll");
    if (!s32) return false;
    auto fnParse = (SHParseDisplayName_t)GetProcAddress(s32, "SHParseDisplayName");
    auto fnFree = (ILFree_t)GetProcAddress(s32, "ILFree");
    if (!fnParse || !fnFree) return false;

    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(fnParse(raw.c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) return false;
    bool ok = GetPidlPath(s32, pidl, true, outTarget, outIsFs);
    fnFree(pidl);
    return ok;
}

bool TryResolveSharedIdList(const std::wstring& token, std::wstring* outTarget, bool* outIsFs) {
    // Format: :<handle>:<pid>
    if (token.size() < 4 || token[0] != L':') return false;
    size_t colon2 = token.find(L':', 1);
    if (colon2 == std::wstring::npos) return false;
    uintptr_t hVal = (uintptr_t)_wcstoui64(token.substr(1, colon2 - 1).c_str(), nullptr, 10);
    DWORD pid = (DWORD)_wcstoui64(token.substr(colon2 + 1).c_str(), nullptr, 10);
    if (!hVal || !pid) return false;

    HMODULE shlw = GetModuleHandleW(L"shlwapi.dll");
    if (!shlw) shlw = LoadLibraryW(L"shlwapi.dll");
    HMODULE s32 = GetModuleHandleW(L"shell32.dll");
    if (!s32) s32 = LoadLibraryW(L"shell32.dll");
    if (!shlw || !s32) return false;
    auto fnLock = (SHLockShared_t)GetProcAddress(shlw, "SHLockShared");
    auto fnUnlock = (SHUnlockShared_t)GetProcAddress(shlw, "SHUnlockShared");
    if (!fnLock || !fnUnlock) return false;

    void* ptr = fnLock((HANDLE)hVal, pid);
    if (!ptr) return false;
    bool ok = GetPidlPath(s32, (PCIDLIST_ABSOLUTE)ptr, true, outTarget, outIsFs);
    fnUnlock(ptr);
    return ok;
}

// Builds the ReFileBrowser command line, or returns false to let Explorer handle the launch.
bool BuildRedirect(const std::wstring& exe, const wchar_t* argsText, const wchar_t* cwd, std::wstring* cmd, std::wstring* why) {
    bool select = false;
    bool expectIdList = false;
    std::wstring target;
    std::wstring idListToken;

    for (const auto& a : SplitExplorerArgs(argsText ? argsText : L"")) {
        if (expectIdList) {
            idListToken = a;
            expectIdList = false;
            continue;
        }
        if (a[0] == L'/' || a[0] == L'-') {
            std::wstring sw = Lower(a);
            if (sw == L"/n" || sw == L"/e" || sw == L"/open" || sw == L"/separate" || sw == L"/root") continue;
            if (sw == L"/select") { select = true; continue; }
            if (StartsWithI(a, L"/select=") || StartsWithI(a, L"-select=")) {
                select = true;
                std::wstring rhs = Trim(a.substr(8));
                if (!rhs.empty()) {
                    if (!target.empty()) { *why = L"two targets"; return false; }
                    target = rhs;
                }
                continue;
            }
            if (sw == L"/idlist") { expectIdList = true; continue; }
            *why = L"switch " + a;
            return false;
        }
        if (!target.empty()) { *why = L"two targets"; return false; }
        target = a;
    }

    if (!idListToken.empty() && target.empty()) {
        std::wstring resolved;
        bool isFs = false;
        if (!TryResolveSharedIdList(idListToken, &resolved, &isFs)) {
            *why = L"unresolvable /idlist";
            return false;
        }
        *cmd = Quote(exe) + (select ? L" --select " : L" ") + Quote(resolved);
        return true;
    }

    if (target.empty()) {
        if (select || !g_plainLaunch.load(std::memory_order_relaxed)) { *why = L"no target"; return false; }
        *cmd = Quote(exe);
        return true;
    }

    // Handle file:// URI
    if (StartsWithI(target, L"file://")) {
        std::wstring dec = DecodeFileUri(target);
        if (dec.empty()) { *why = L"bad file uri: " + target; return false; }
        target = dec;
    }

    // Handle shell:... and ::{CLSID}
    if (StartsWithI(target, L"shell:") || StartsWithI(target, L"::{")) {
        std::wstring resolved;
        bool isFs = false;
        if (!TryResolveShellName(target, &resolved, &isFs)) {
            *why = L"non-hostable shell target: " + target;
            return false;
        }
        if (isFs) {
            DWORD attr = GetFileAttributesW(resolved.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) { *why = L"does not exist: " + resolved; return false; }
            bool isDir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (!select && !isDir) { *why = L"shell target is file without /select"; return false; }
        }
        *cmd = Quote(exe) + (select ? L" --select " : L" ") + Quote(resolved);
        return true;
    }

    std::wstring full = FullPath(target, cwd);
    bool fsPath = (full.size() >= 3 && full[1] == L':' && full[2] == L'\\') ||
                  (full.size() >= 3 && full[0] == L'\\' && full[1] == L'\\' && full[2] != L'?' && full[2] != L'.');
    if (!fsPath) { *why = L"not a file-system path: " + target; return false; }

    DWORD attr = GetFileAttributesW(full.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) { *why = L"does not exist: " + full; return false; }
    bool isDir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!select && !isDir) { *why = L"file without /select (opens the file)"; return false; }

    *cmd = Quote(exe) + (select ? L" --select " : L" ") + Quote(full);
    return true;
}

using CreateProcessInternalW_t = BOOL(WINAPI*)(HANDLE, LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                                               BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION,
                                               PHANDLE);
CreateProcessInternalW_t CreateProcessInternalW_Original;

bool LaunchReFileBrowser(const std::wstring& exe, const std::wstring& fullCmd, PROCESS_INFORMATION* outPi = nullptr) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(fullCmd.begin(), fullCmd.end());
    buf.push_back(0);
    BOOL ok = CreateProcessInternalW_Original(nullptr, exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                              nullptr, &si, &pi, nullptr);
    if (!ok) return false;
    AllowSetForegroundWindow(pi.dwProcessId);
    if (outPi) {
        *outPi = pi;
    } else {
        if (pi.hThread) CloseHandle(pi.hThread);
        if (pi.hProcess) CloseHandle(pi.hProcess);
    }
    return true;
}

BOOL WINAPI CreateProcessInternalW_Hook(HANDLE token, LPCWSTR app, LPWSTR cmdLine, LPSECURITY_ATTRIBUTES pa,
                                        LPSECURITY_ATTRIBUTES ta, BOOL inherit, DWORD flags, LPVOID env,
                                        LPCWSTR cwd, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi, PHANDLE newToken) {
    std::wstring exe;
    if (!g_inHook && (app || cmdLine) && ReFileBrowserReady(&exe)) {
        HookGuard guard;
        const wchar_t* rest = L"";
        std::wstring first = cmdLine ? FirstToken(cmdLine, &rest) : L"";
        std::wstring image = app ? std::wstring(app) : first;
        if (IsExplorerImage(image) && ShellRunning()) {
            const wchar_t* args = (cmdLine && IsExplorerImage(first)) ? rest : (cmdLine ? cmdLine : L"");
            std::wstring newCmd, why;
            if (BuildRedirect(exe, args, cwd, &newCmd, &why)) {
                FileLog(L"cp-redirect: " + std::wstring(cmdLine ? cmdLine : app) + L"  ->  " + newCmd);
                std::vector<wchar_t> buf(newCmd.begin(), newCmd.end());
                buf.push_back(0);
                BOOL ok = CreateProcessInternalW_Original(token, exe.c_str(), buf.data(), pa, ta, inherit, flags, env,
                                                          nullptr, si, pi, newToken);
                if (ok) {
                    AllowSetForegroundWindow(pi->dwProcessId);
                    return ok;
                }
                FileLog(L"cp-redirect failed, error " + std::to_wstring(GetLastError()) + L"; falling back to Explorer");
            } else {
                FileLog(L"cp-pass: " + std::wstring(cmdLine ? cmdLine : app) + L"  (" + why + L")");
            }
        }
    }
    return CreateProcessInternalW_Original(token, app, cmdLine, pa, ta, inherit, flags, env, cwd, si, pi, newToken);
}

// Path written by "ReFileBrowser.exe --register":
// HKCU\Software\Classes\Folder\shell\ReFileBrowser\command = "C:\...\ReFileBrowser.exe" "%1"
std::wstring RegisteredExe() {
    wchar_t buf[MAX_PATH * 2];
    DWORD cb = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Classes\\Folder\\shell\\ReFileBrowser\\command", nullptr,
                     RRF_RT_REG_SZ, nullptr, buf, &cb) != ERROR_SUCCESS) {
        return L"";
    }
    return FirstToken(buf, nullptr);
}

using SHOpenFolderAndSelectItems_t = HRESULT(WINAPI*)(PCIDLIST_ABSOLUTE, UINT, PCUITEMID_CHILD_ARRAY, DWORD);
SHOpenFolderAndSelectItems_t SHOpenFolderAndSelectItems_Original;

HRESULT WINAPI SHOpenFolderAndSelectItems_Hook(PCIDLIST_ABSOLUTE pidlFolder, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
                                               DWORD dwFlags) {
    std::wstring exe;
    if (!g_inHook && pidlFolder && ReFileBrowserReady(&exe) && ShellRunning()) {
        HookGuard guard;
        HMODULE s32 = GetModuleHandleW(L"shell32.dll");
        auto fnCombine = s32 ? (ILCombine_t)GetProcAddress(s32, "ILCombine") : nullptr;
        auto fnFree = s32 ? (ILFree_t)GetProcAddress(s32, "ILFree") : nullptr;

        PIDLIST_ABSOLUTE owned = nullptr;
        PCIDLIST_ABSOLUTE targetPidl = pidlFolder;
        bool wantSelect = false;

        if (cidl > 0 && apidl && apidl[0] && apidl[0]->mkid.cb != 0 && fnCombine && fnFree) {
            owned = fnCombine(pidlFolder, apidl[0]);
            if (owned) {
                targetPidl = owned;
                wantSelect = true;
            }
        }

        std::wstring target;
        bool isFs = false;
        bool ok = GetPidlPath(s32, targetPidl, true, &target, &isFs);
        if (owned && fnFree) fnFree(owned);

        if (ok && !target.empty()) {
            if (!wantSelect && isFs) {
                DWORD attr = GetFileAttributesW(target.c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    wantSelect = true;
                }
            }
            std::wstring newCmd = Quote(exe) + (wantSelect ? L" --select " : L" ") + Quote(target);
            FileLog(L"shopen-redirect: " + newCmd);
            if (LaunchReFileBrowser(exe, newCmd)) {
                return S_OK;
            }
            FileLog(L"shopen-redirect failed, error " + std::to_wstring(GetLastError()));
        }
    }
    return SHOpenFolderAndSelectItems_Original(pidlFolder, cidl, apidl, dwFlags);
}

using ShellExecuteExW_t = BOOL(WINAPI*)(SHELLEXECUTEINFOW*);
ShellExecuteExW_t ShellExecuteExW_Original;

bool IsFolderOpenVerb(LPCWSTR verb) {
    if (!verb || !*verb) return true;
    return _wcsicmp(verb, L"open") == 0 || _wcsicmp(verb, L"explore") == 0 ||
           _wcsicmp(verb, L"opennewwindow") == 0 || _wcsicmp(verb, L"opennewprocess") == 0;
}

BOOL WINAPI ShellExecuteExW_Hook(SHELLEXECUTEINFOW* sei) {
    std::wstring exe;
    if (!g_inHook && sei && sei->cbSize >= sizeof(SHELLEXECUTEINFOW) && IsFolderOpenVerb(sei->lpVerb) &&
        ReFileBrowserReady(&exe) && ShellRunning()) {
        HookGuard guard;
        std::wstring newCmd;
        bool matched = false;

        if (sei->lpFile && *sei->lpFile) {
            std::wstring file = Trim(sei->lpFile);
            // Strip surrounding quotes if caller passed them
            if (file.size() >= 2 && file.front() == L'"' && file.back() == L'"') {
                file = file.substr(1, file.size() - 2);
            }

            if (IsExplorerImage(file)) {
                std::wstring why;
                if (BuildRedirect(exe, sei->lpParameters ? sei->lpParameters : L"", sei->lpDirectory, &newCmd, &why)) {
                    matched = true;
                } else {
                    FileLog(L"se-explorer-pass: " + file + L" " + (sei->lpParameters ? sei->lpParameters : L"") +
                            L" (" + why + L")");
                }
            } else if (StartsWithI(file, L"file://")) {
                std::wstring dec = DecodeFileUri(file);
                if (!dec.empty()) {
                    DWORD attr = GetFileAttributesW(dec.c_str());
                    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        newCmd = Quote(exe) + L" " + Quote(dec);
                        matched = true;
                    }
                }
            } else if (StartsWithI(file, L"shell:") || StartsWithI(file, L"::{")) {
                std::wstring resolved;
                bool isFs = false;
                if (TryResolveShellName(file, &resolved, &isFs)) {
                    if (!isFs) {
                        newCmd = Quote(exe) + L" " + Quote(resolved);
                        matched = true;
                    } else {
                        DWORD attr = GetFileAttributesW(resolved.c_str());
                        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                            newCmd = Quote(exe) + L" " + Quote(resolved);
                            matched = true;
                        }
                    }
                }
            } else if (file.find(L"://") == std::wstring::npos &&
                       (!sei->lpParameters || !*sei->lpParameters) &&
                       (file == L"." || file == L".." || file.find_first_of(L"\\/:") != std::wstring::npos)) {
                // Only intercept explicit directory paths (never bare command names like "code"/"python" that might collide with a CWD subfolder)
                std::wstring full = FullPath(file, sei->lpDirectory);
                bool fsPath = (full.size() >= 3 && full[1] == L':' && full[2] == L'\\') ||
                              (full.size() >= 3 && full[0] == L'\\' && full[1] == L'\\' && full[2] != L'?' && full[2] != L'.');
                if (fsPath) {
                    DWORD attr = GetFileAttributesW(full.c_str());
                    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        newCmd = Quote(exe) + L" " + Quote(full);
                        matched = true;
                    }
                }
            }
        } else if ((sei->fMask & SEE_MASK_IDLIST) && sei->lpIDList) {
            HMODULE s32 = GetModuleHandleW(L"shell32.dll");
            auto fnGetInfo = s32 ? (SHGetFileInfoW_t)GetProcAddress(s32, "SHGetFileInfoW") : nullptr;
            if (fnGetInfo) {
                SHFILEINFOW sfi{};
                sfi.dwAttributes = SFGAO_FOLDER | SFGAO_STREAM | SFGAO_LINK;
                fnGetInfo((LPCWSTR)sei->lpIDList, 0, &sfi, sizeof(sfi), SHGFI_PIDL | SHGFI_ATTRIBUTES | SHGFI_ATTR_SPECIFIED);
                bool isPureFolder = (sfi.dwAttributes & SFGAO_FOLDER) != 0 &&
                                    (sfi.dwAttributes & SFGAO_STREAM) == 0 &&
                                    (sfi.dwAttributes & SFGAO_LINK) == 0;
                if (isPureFolder) {
                    std::wstring resolved;
                    bool isFs = false;
                    if (GetPidlPath(s32, (PCIDLIST_ABSOLUTE)sei->lpIDList, true, &resolved, &isFs)) {
                        // Let Win+E (opennewwindow on This PC / Home) go through HKLM opennewwindow so existing window just activates
                        bool isWinE = sei->lpVerb && _wcsicmp(sei->lpVerb, L"opennewwindow") == 0 && !isFs;
                        if (!isWinE) {
                            newCmd = Quote(exe) + L" " + Quote(resolved);
                            matched = true;
                        }
                    }
                }
            }
        }

        if (matched) {
            FileLog(L"se-redirect: " + newCmd);
            PROCESS_INFORMATION pi{};
            if (LaunchReFileBrowser(exe, newCmd, &pi)) {
                if (pi.hThread) CloseHandle(pi.hThread);
                if (sei->fMask & SEE_MASK_NOCLOSEPROCESS) {
                    sei->hProcess = pi.hProcess;
                } else {
                    if (pi.hProcess) CloseHandle(pi.hProcess);
                    sei->hProcess = nullptr;
                }
                sei->hInstApp = (HINSTANCE)42;
                return TRUE;
            }
            FileLog(L"se-redirect failed, error " + std::to_wstring(GetLastError()));
        }
    }
    return ShellExecuteExW_Original(sei);
}

void HookShell32InInit() {
    HMODULE s32 = GetModuleHandleW(L"shell32.dll");
    // Only load shell32.dll into GUI processes (user32 already loaded) so we never drag it into CLI tools,
    // and never call Wh_ApplyHookOperations() at runtime from LoadLibraryExW.
    if (!s32 && GetModuleHandleW(L"user32.dll")) {
        s32 = LoadLibraryW(L"shell32.dll");
    }
    if (!s32) return;

    if (void* fn = (void*)GetProcAddress(s32, "SHOpenFolderAndSelectItems")) {
        Wh_SetFunctionHook(fn, (void*)SHOpenFolderAndSelectItems_Hook, (void**)&SHOpenFolderAndSelectItems_Original);
    }
    if (void* fn = (void*)GetProcAddress(s32, "ShellExecuteExW")) {
        Wh_SetFunctionHook(fn, (void*)ShellExecuteExW_Hook, (void**)&ShellExecuteExW_Original);
    }
}

void LoadSettings() {
    PCWSTR exe = Wh_GetStringSetting(L"exePath");
    std::wstring nextExe = exe ? exe : L"";
    Wh_FreeStringSetting(exe);
    if (nextExe.empty()) nextExe = RegisteredExe();
    AcquireSRWLockExclusive(&g_settingsLock);
    g_exe = std::move(nextExe);
    ReleaseSRWLockExclusive(&g_settingsLock);
    g_plainLaunch.store(Wh_GetIntSetting(L"redirectPlainLaunch") != 0, std::memory_order_relaxed);
    g_log.store(Wh_GetIntSetting(L"log") != 0, std::memory_order_relaxed);
}

}  // namespace

BOOL Wh_ModInit() {
    LoadSettings();
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    void* cpTarget = kb ? (void*)GetProcAddress(kb, "CreateProcessInternalW") : nullptr;
    if (!cpTarget) return FALSE;
    if (!Wh_SetFunctionHook(cpTarget, (void*)CreateProcessInternalW_Hook, (void**)&CreateProcessInternalW_Original))
        return FALSE;

    HookShell32InInit();
    return TRUE;
}

void Wh_ModSettingsChanged() { LoadSettings(); }
