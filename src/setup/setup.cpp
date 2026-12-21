// NYMR Owl Setup
// One installer for both kinds of PC, styled like Owl Manager (its screen is setup.html in
// a WebView2). It runs as administrator once (its manifest asks Windows for that) and
// installs for every user of the PC:
//
//  * Host Owl: a meeting-room PC. Installs NYMR Owl Room Check by running the embedded
//    OwlRoomCheck.exe --install with the room key and Owl Manager's PC name, which only an
//    Owl Setup made by Owl Manager ("Set up room PCs") carries.
//  * Manage Owls: installs Owl Manager to C:\Program Files\NYMR Owl Manager, with Start menu
//    (and optional desktop) shortcuts for all users and a Windows Firewall rule so the room
//    PCs can reach it.
//
// Both are listed in Settings > Apps; removing them runs "Owl Setup.exe --remove manager|host".
//
// The programs it installs are resources inside it, added after the build by owlpack
// (pack.cpp) and, for Owl Setups made by Owl Manager, by Owl Manager itself:
//   201 RCDATA  OwlManager.exe        202 RCDATA  OwlRoomCheck.exe
//   300 RCDATA  room PC settings (UTF-8 lines: manager=, port=, key=, updatekey=, room=)

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shldisp.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <netfw.h>
#include <tlhelp32.h>
#include <wrl.h>

#include <string>
#include <thread>
#include <vector>

#include "WebView2.h"
#include "version.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

const wchar_t kTitle[] = L"NYMR Owl Setup";
const wchar_t kManagerDirName[] = L"NYMR Owl Manager";
const wchar_t kHostDirName[] = L"NYMR Owl Room Check";
const wchar_t kSetupName[] = L"Owl Setup.exe";
const wchar_t kArpManager[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\NYMR Owl Manager";
const wchar_t kArpHost[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\NYMR Owl Room Check";
const wchar_t kFirewallRule[] = L"NYMR Owl Manager (room PC checks)";
const int kRoomPort = 48620;
const WORD kResManager = 201, kResRoomCheck = 202, kResConfig = 300, kResHtml = 101;
const UINT WM_APP_POST = WM_APP + 1;

HWND g_main = nullptr;
ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_web;
std::wstring g_mode = L"install";  // install, remove-manager, remove-host
bool g_busy = false;

struct Config {
  std::wstring manager, key, updateKey;
  int port = kRoomPort;
  std::vector<std::wstring> rooms;
};
Config g_cfg;
bool g_hasCfg = false;

// ---------------------------------------------------------------- small helpers

std::wstring Widen(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

std::wstring Json(const std::wstring& s) {
  std::wstring o = L"\"";
  for (wchar_t c : s) {
    switch (c) {
      case L'"': o += L"\\\""; break;
      case L'\\': o += L"\\\\"; break;
      case L'\n': o += L"\\n"; break;
      case L'\r': break;
      case L'\t': o += L"\\t"; break;
      default:
        if (c < 0x20) {
          wchar_t b[8];
          swprintf_s(b, L"\\u%04x", c);
          o += b;
        } else {
          o += c;
        }
    }
  }
  return o + L"\"";
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR p = nullptr;
  std::wstring r;
  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = p;
  CoTaskMemFree(p);
  return r;
}

std::wstring SelfPath() {
  wchar_t buf[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  return std::wstring(buf, n);
}

std::wstring ManagerDir() { return KnownFolder(FOLDERID_ProgramFiles) + L"\\" + kManagerDirName; }
std::wstring HostDir() { return KnownFolder(FOLDERID_ProgramFiles) + L"\\" + kHostDirName; }

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring ErrorText(DWORD e) {
  wchar_t* buf = nullptr;
  FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0,
                 reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
  std::wstring s = buf ? buf : L"";
  LocalFree(buf);
  while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ' || s.back() == L'.')) s.pop_back();
  return s.empty() ? L"error " + std::to_wstring(e) : s;
}

// The version in an installed program's Properties, e.g. "1.3.0".
std::wstring FileVersion(const std::wstring& path) {
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
  if (!size) return L"";
  std::vector<BYTE> data(size);
  VS_FIXEDFILEINFO* info = nullptr;
  UINT len = 0;
  if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) {
    return L"";
  }
  return std::to_wstring(HIWORD(info->dwFileVersionMS)) + L"." + std::to_wstring(LOWORD(info->dwFileVersionMS)) + L"." +
         std::to_wstring(HIWORD(info->dwFileVersionLS));
}

bool Resource(WORD id, const BYTE*& data, DWORD& size) {
  HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
  HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
  data = g ? static_cast<const BYTE*>(LockResource(g)) : nullptr;
  size = r ? SizeofResource(nullptr, r) : 0;
  return data && size;
}

bool WriteFileBytes(const std::wstring& path, const BYTE* data, DWORD size, DWORD& error) {
  const std::wstring temp = path + L".new";
  HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    error = GetLastError();
    return false;
  }
  DWORD written = 0;
  const BOOL ok = WriteFile(f, data, size, &written, nullptr) && written == size;
  error = GetLastError();
  CloseHandle(f);
  if (!ok) {
    DeleteFileW(temp.c_str());
    return false;
  }
  if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    error = GetLastError();
    DeleteFileW(temp.c_str());
    return false;
  }
  return true;
}

// A copy of this Owl Setup without the room key, kept in the install folder so Settings >
// Apps can remove the program later.
bool CopySetupWithoutKey(const std::wstring& dest, DWORD& error) {
  if (_wcsicmp(SelfPath().c_str(), dest.c_str()) == 0) return true;  // running the kept copy
  if (!CopyFileW(SelfPath().c_str(), dest.c_str(), FALSE)) {
    error = GetLastError();
    return false;
  }
  if (g_hasCfg) {
    HANDLE u = BeginUpdateResourceW(dest.c_str(), FALSE);
    if (u) {
      UpdateResourceW(u, RT_RCDATA, MAKEINTRESOURCEW(kResConfig), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL), nullptr, 0);
      EndUpdateResourceW(u, FALSE);
    }
  }
  return true;
}

void LoadConfig() {
  const BYTE* data = nullptr;
  DWORD size = 0;
  if (!Resource(kResConfig, data, size)) return;
  const std::wstring text = Widen(std::string(reinterpret_cast<const char*>(data), size));
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find(L'\n', start);
    if (end == std::wstring::npos) end = text.size();
    std::wstring line = text.substr(start, end - start);
    if (!line.empty() && line.back() == L'\r') line.pop_back();
    const size_t eq = line.find(L'=');
    if (eq != std::wstring::npos) {
      const std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
      if (k == L"manager") g_cfg.manager = v;
      else if (k == L"key") g_cfg.key = v;
      else if (k == L"updatekey") g_cfg.updateKey = v;
      else if (k == L"port") g_cfg.port = _wtoi(v.c_str());
      else if (k == L"room" && !v.empty()) g_cfg.rooms.push_back(v);
    }
    start = end + 1;
  }
  g_hasCfg = !g_cfg.manager.empty() && !g_cfg.key.empty() && !g_cfg.rooms.empty();
}

std::wstring RegValue(const wchar_t* key, const wchar_t* name) {
  wchar_t buf[512];
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return L"";
  return buf;
}

void WriteArp(const wchar_t* key, const std::wstring& name, const std::wstring& dir, const std::wstring& icon,
              const std::wstring& what, const std::wstring& room) {
  HKEY k = nullptr;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
  auto str = [&](const wchar_t* n, const std::wstring& v) {
    RegSetValueExW(k, n, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
  };
  auto num = [&](const wchar_t* n, DWORD v) { RegSetValueExW(k, n, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v)); };
  str(L"DisplayName", name);
  str(L"DisplayVersion", OWL_VERSION_WSTR);
  str(L"Publisher", L"North Yorkshire Moors Railway");
  str(L"DisplayIcon", icon);
  str(L"InstallLocation", dir);
  str(L"UninstallString", L"\"" + dir + L"\\" + kSetupName + L"\" --remove " + what);
  if (!room.empty()) str(L"Room", room);
  num(L"NoModify", 1);
  num(L"NoRepair", 1);
  num(L"EstimatedSize", 2048);
  RegCloseKey(k);
}

// Is an installed copy of this program running (for any user)?
bool IsRunning(const std::wstring& exePath) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  const std::wstring name = exePath.substr(exePath.find_last_of(L'\\') + 1);
  PROCESSENTRY32W pe = {sizeof(pe)};
  bool found = false;
  for (BOOL more = Process32FirstW(snap, &pe); more && !found; more = Process32NextW(snap, &pe)) {
    if (_wcsicmp(pe.szExeFile, name.c_str()) != 0) continue;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
    if (!p) continue;
    wchar_t path[MAX_PATH * 2];
    DWORD n = static_cast<DWORD>(std::size(path));
    if (QueryFullProcessImageNameW(p, 0, path, &n) && _wcsicmp(path, exePath.c_str()) == 0) found = true;
    CloseHandle(p);
  }
  CloseHandle(snap);
  return found;
}

// ---------------------------------------------------------------- messages to the screen
// The install runs on a worker thread; it hands each message to the window, which passes
// it to the screen.

void Post(const std::wstring& json) {
  PostMessageW(g_main, WM_APP_POST, 0, reinterpret_cast<LPARAM>(new std::wstring(json)));
}
void Step(const std::wstring& text) { Post(L"{\"type\":\"step\",\"text\":" + Json(text) + L"}"); }
void Log(const std::wstring& text) { Post(L"{\"type\":\"log\",\"text\":" + Json(text) + L"}"); }
void Done(bool ok, const std::wstring& title, const std::wstring& message, bool open = false) {
  Post(L"{\"type\":\"done\",\"ok\":" + std::wstring(ok ? L"true" : L"false") + L",\"open\":" + (open ? L"true" : L"false") +
       L",\"title\":" + Json(title) + L",\"message\":" + Json(message) + L"}");
}

void SendInit() {
  std::wstring installed = L"{\"manager\":";
  const std::wstring mgrExe = ManagerDir() + L"\\OwlManager.exe";
  installed += Exists(mgrExe) ? Json(FileVersion(mgrExe)) : L"null";
  installed += L",\"host\":";
  const std::wstring hostExe = HostDir() + L"\\OwlRoomCheck.exe";
  if (Exists(hostExe)) {
    installed += L"{\"version\":" + Json(FileVersion(hostExe)) + L",\"room\":" + Json(RegValue(kArpHost, L"Room")) + L"}";
  } else {
    installed += L"null";
  }
  installed += L"}";

  const BYTE* d = nullptr;
  DWORD s = 0;
  const bool complete = Resource(kResManager, d, s) && Resource(kResRoomCheck, d, s);

  std::wstring cfg = L"null";
  if (g_hasCfg) {
    cfg = L"{\"manager\":" + Json(g_cfg.manager) + L",\"rooms\":[";
    for (size_t i = 0; i < g_cfg.rooms.size(); ++i) cfg += (i ? L"," : L"") + Json(g_cfg.rooms[i]);
    cfg += L"]}";
  }
  const std::wstring json = L"{\"type\":\"init\",\"version\":\"" OWL_VERSION_WSTR L"\",\"mode\":" + Json(g_mode) +
                            L",\"complete\":" + (complete ? L"true" : L"false") + L",\"config\":" + cfg +
                            L",\"installed\":" + installed + L"}";
  g_web->PostWebMessageAsJson(json.c_str());
}

// ---------------------------------------------------------------- shortcuts and firewall

bool MakeShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& description) {
  ComPtr<IShellLinkW> link;
  ComPtr<IPersistFile> file;
  if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
  link->SetPath(target.c_str());
  link->SetWorkingDirectory(target.substr(0, target.find_last_of(L'\\')).c_str());
  link->SetDescription(description.c_str());
  link->SetIconLocation(target.c_str(), 0);
  return SUCCEEDED(link.As(&file)) && SUCCEEDED(file->Save(lnk.c_str(), TRUE));
}

HRESULT FirewallRule(const std::wstring& exe, bool add) {
  ComPtr<INetFwPolicy2> policy;
  ComPtr<INetFwRules> rules;
  HRESULT hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy));
  if (SUCCEEDED(hr)) hr = policy->get_Rules(&rules);
  if (FAILED(hr)) return hr;
  BSTR name = SysAllocString(kFirewallRule);
  rules->Remove(name);  // an older rule from an earlier install
  if (add) {
    ComPtr<INetFwRule> rule;
    hr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule));
    if (SUCCEEDED(hr)) {
      BSTR app = SysAllocString(exe.c_str());
      BSTR desc = SysAllocString(L"Lets the meeting-room PCs send their checks to Owl Manager.");
      BSTR port = SysAllocString(std::to_wstring(kRoomPort).c_str());
      BSTR group = SysAllocString(L"NYMR Owl Manager");
      rule->put_Name(name);
      rule->put_Description(desc);
      rule->put_ApplicationName(app);
      rule->put_Protocol(NET_FW_IP_PROTOCOL_TCP);
      rule->put_LocalPorts(port);
      rule->put_Direction(NET_FW_RULE_DIR_IN);
      rule->put_Action(NET_FW_ACTION_ALLOW);
      rule->put_Profiles(NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE);
      rule->put_Grouping(group);
      rule->put_Enabled(VARIANT_TRUE);
      hr = rules->Add(rule.Get());
      SysFreeString(app);
      SysFreeString(desc);
      SysFreeString(port);
      SysFreeString(group);
    }
  }
  SysFreeString(name);
  return hr;
}

std::wstring StartMenuLink() { return KnownFolder(FOLDERID_CommonPrograms) + L"\\NYMR Owl Manager.lnk"; }
std::wstring DesktopLink() { return KnownFolder(FOLDERID_PublicDesktop) + L"\\NYMR Owl Manager.lnk"; }

// Starts Owl Manager as the person signed in to Windows, not as the administrator this
// setup runs as (their Owl Manager keeps its keys and reports in their own account). It
// asks the desktop (Explorer) to start it.
bool OpenAsDesktopUser(const std::wstring& exe) {
  ComPtr<IShellWindows> windows;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows)))) return false;
  VARIANT empty = {};
  long hwnd = 0;
  ComPtr<IDispatch> disp;
  if (windows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp) != S_OK || !disp) return false;
  ComPtr<IServiceProvider> sp;
  ComPtr<IShellBrowser> browser;
  ComPtr<IShellView> view;
  ComPtr<IDispatch> bg;
  ComPtr<IShellFolderViewDual> folderView;
  ComPtr<IDispatch> app;
  ComPtr<IShellDispatch2> shell;
  if (FAILED(disp.As(&sp)) || FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
      FAILED(browser->QueryActiveShellView(&view)) || FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&bg))) ||
      FAILED(bg.As(&folderView)) || FAILED(folderView->get_Application(&app)) || FAILED(app.As(&shell))) {
    return false;
  }
  BSTR file = SysAllocString(exe.c_str());
  VARIANT none = {};
  const HRESULT hr = shell->ShellExecute(file, none, none, none, none);
  SysFreeString(file);
  return SUCCEEDED(hr);
}

// ---------------------------------------------------------------- the work

void InstallManager(bool desktop) {
  const std::wstring dir = ManagerDir(), exe = dir + L"\\OwlManager.exe";
  Step(L"Checking Owl Manager isn't open");
  if (IsRunning(exe)) {
    Done(false, L"Owl Manager is open", L"Close Owl Manager (for everyone signed in to this PC), then press Back and Install again.");
    return;
  }
  Step(L"Copying Owl Manager to " + dir);
  SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
  const BYTE* data = nullptr;
  DWORD size = 0, error = 0;
  if (!Resource(kResManager, data, size) || !WriteFileBytes(exe, data, size, error)) {
    Done(false, L"Couldn't install Owl Manager", L"Couldn't write OwlManager.exe: " + ErrorText(error) + L".");
    return;
  }
  if (!Resource(kResRoomCheck, data, size) || !WriteFileBytes(dir + L"\\OwlRoomCheck.exe", data, size, error)) {
    Done(false, L"Couldn't install Owl Manager", L"Couldn't write OwlRoomCheck.exe: " + ErrorText(error) + L".");
    return;
  }
  if (!CopySetupWithoutKey(dir + L"\\" + kSetupName, error)) {
    Done(false, L"Couldn't install Owl Manager", L"Couldn't copy Owl Setup: " + ErrorText(error) + L".");
    return;
  }
  Log(L"Installed version " OWL_VERSION_WSTR L" in " + dir);

  Step(L"Adding it to the Start menu" + std::wstring(desktop ? L" and desktop" : L""));
  if (!MakeShortcut(StartMenuLink(), exe, L"See and update the NYMR Meeting Owls")) Log(L"Couldn't add the Start menu shortcut.");
  if (desktop) {
    if (!MakeShortcut(DesktopLink(), exe, L"See and update the NYMR Meeting Owls")) Log(L"Couldn't add the desktop shortcut.");
  } else {
    DeleteFileW(DesktopLink().c_str());
  }

  Step(L"Letting the room PCs reach it through Windows Firewall");
  const HRESULT hr = FirewallRule(exe, true);
  if (FAILED(hr)) Log(L"Couldn't add the firewall rule (" + ErrorText(static_cast<DWORD>(hr)) + L"). Windows may ask the first time Owl Manager opens.");
  else Log(L"Firewall: room PCs can reach Owl Manager on port " + std::to_wstring(kRoomPort) + L" (work and private networks).");

  Step(L"Listing it in Settings > Apps");
  WriteArp(kArpManager, L"NYMR Owl Manager", dir, exe, L"manager", L"");

  Done(true, L"Owl Manager is installed",
       L"Everyone on this PC can open it from the Start menu. Each person signs in to the Nest with their own account; "
       L"from then on it remembers them.",
       true);
}

// Runs a program, waits for it and sends each line it prints to the log.
DWORD RunAndLog(const std::wstring& cmdLine) {
  SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
  HANDLE read = nullptr, write = nullptr;
  if (!CreatePipe(&read, &write, &sa, 0)) return GetLastError();
  SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = si.hStdError = write;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi = {};
  std::wstring cmd = cmdLine;
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    const DWORD e = GetLastError();
    CloseHandle(read);
    CloseHandle(write);
    return e;
  }
  CloseHandle(write);
  std::string pending;
  char buf[1024];
  DWORD n = 0;
  while (ReadFile(read, buf, sizeof(buf), &n, nullptr) && n) {
    pending.append(buf, n);
    size_t nl;
    while ((nl = pending.find('\n')) != std::string::npos) {
      std::string line = pending.substr(0, nl);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) Log(Widen(line));
      pending.erase(0, nl + 1);
    }
  }
  if (!pending.empty()) Log(Widen(pending));
  CloseHandle(read);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return code;
}

std::wstring Quote(const std::wstring& s) {
  std::wstring o = L"\"";
  for (wchar_t c : s) o += c == L'"' ? L'\'' : c;
  return o + L"\"";
}

void InstallHost(const std::wstring& room) {
  if (!g_hasCfg) {
    Done(false, L"No room key", L"Use the Owl Setup that Owl Manager makes (Weekly report > Set up room PCs).");
    return;
  }
  Step(L"Getting the room check ready");
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  const std::wstring work = std::wstring(tmp) + L"NYMR Owl Setup";
  SHCreateDirectoryExW(nullptr, work.c_str(), nullptr);
  const std::wstring agent = work + L"\\OwlRoomCheck.exe";
  const BYTE* data = nullptr;
  DWORD size = 0, error = 0;
  if (!Resource(kResRoomCheck, data, size) || !WriteFileBytes(agent, data, size, error)) {
    Done(false, L"Couldn't set up the room check", L"Couldn't unpack OwlRoomCheck.exe: " + ErrorText(error) + L".");
    return;
  }

  Step(L"Installing it for " + room + L" and checking the room once");
  const DWORD code = RunAndLog(Quote(agent) + L" --install --manager " + Quote(g_cfg.manager) + L" --port " +
                               std::to_wstring(g_cfg.port) + L" --key " + g_cfg.key +
                               (g_cfg.updateKey.empty() ? L"" : L" --updatekey " + g_cfg.updateKey) + L" --room " + Quote(room));
  DeleteFileW(agent.c_str());
  if (code != 0) {
    Done(false, L"Couldn't set up the room check", L"The room check stopped with code " + std::to_wstring(code) + L". The log above says why.");
    return;
  }

  Step(L"Listing it in Settings > Apps");
  const std::wstring dir = HostDir();
  if (!CopySetupWithoutKey(dir + L"\\" + kSetupName, error)) Log(L"Couldn't keep a copy of Owl Setup for removing it later.");
  WriteArp(kArpHost, L"NYMR Owl Room Check (" + room + L")", dir, dir + L"\\OwlRoomCheck.exe", L"host", room);

  Done(true, L"This PC is a Host Owl",
       L"The room check starts with this PC, whoever signs in, and sends its checks to Owl Manager on " + g_cfg.manager +
           L". Nobody needs to be an administrator from now on. It updates itself from Owl Manager.");
}

// Removes a file now, or when the PC next restarts if it's in use (like this setup).
void RemoveFile(const std::wstring& path) {
  if (!DeleteFileW(path.c_str()) && Exists(path)) MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
}
void RemoveDir(const std::wstring& dir) {
  if (!RemoveDirectoryW(dir.c_str()) && Exists(dir)) MoveFileExW(dir.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
}

void RemoveManager() {
  const std::wstring dir = ManagerDir(), exe = dir + L"\\OwlManager.exe";
  Step(L"Checking Owl Manager isn't open");
  if (IsRunning(exe)) {
    Done(false, L"Owl Manager is open", L"Close Owl Manager (for everyone signed in to this PC), then press Back and Remove again.");
    return;
  }
  Step(L"Removing the shortcuts and firewall rule");
  DeleteFileW(StartMenuLink().c_str());
  DeleteFileW(DesktopLink().c_str());
  FirewallRule(exe, false);
  Step(L"Removing Owl Manager from " + dir);
  RemoveFile(exe);
  RemoveFile(dir + L"\\OwlRoomCheck.exe");
  RemoveFile(dir + L"\\" + kSetupName);
  RemoveDir(dir);
  RegDeleteTreeW(HKEY_LOCAL_MACHINE, kArpManager);
  Done(true, L"Owl Manager has been removed", L"Saved reports in each person's Documents\\Owl Reports folder are still there.");
}

void RemoveHost() {
  const std::wstring dir = HostDir(), agent = dir + L"\\OwlRoomCheck.exe";
  Step(L"Stopping and removing the room check");
  if (Exists(agent)) {
    const DWORD code = RunAndLog(Quote(agent) + L" --uninstall");
    if (code != 0) {
      Done(false, L"Couldn't remove the room check", L"The room check stopped with code " + std::to_wstring(code) + L".");
      return;
    }
  }
  RemoveFile(dir + L"\\" + kSetupName);
  RemoveDir(dir);
  RegDeleteTreeW(HKEY_LOCAL_MACHINE, kArpHost);
  Done(true, L"The room check has been removed", L"This PC no longer checks the room or sends results to Owl Manager.");
}

void RunWork(std::wstring cmd) {
  std::thread([cmd] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (cmd.rfind(L"install:manage:", 0) == 0) InstallManager(cmd.back() == L'1');
    else if (cmd.rfind(L"install:host:", 0) == 0) InstallHost(cmd.substr(13));
    else if (cmd == L"remove:manager") RemoveManager();
    else if (cmd == L"remove:host") RemoveHost();
    CoUninitialize();
    PostMessageW(g_main, WM_APP_POST, 1, 0);  // finished
  }).detach();
}

void OnCommand(const std::wstring& cmd) {
  if (cmd == L"ready") {
    SendInit();
  } else if (cmd == L"close") {
    if (!g_busy) PostMessageW(g_main, WM_CLOSE, 0, 0);
  } else if (cmd == L"min") {
    ShowWindow(g_main, SW_MINIMIZE);
  } else if (cmd == L"open") {
    const std::wstring exe = ManagerDir() + L"\\OwlManager.exe";
    if (!OpenAsDesktopUser(exe)) ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    PostMessageW(g_main, WM_CLOSE, 0, 0);
  } else if (!g_busy && (cmd.rfind(L"install:", 0) == 0 || cmd.rfind(L"remove:", 0) == 0)) {
    g_busy = true;
    RunWork(cmd);
  }
}

// ---------------------------------------------------------------- window

int Scale(int v) { return MulDiv(v, GetDpiForWindow(g_main), 96); }

void Layout() {
  if (!g_controller) return;
  RECT rc;
  GetClientRect(g_main, &rc);
  g_controller->put_Bounds(rc);
}

std::wstring LoadHtml() {
  const BYTE* data = nullptr;
  DWORD size = 0;
  return Resource(kResHtml, data, size) ? Widen(std::string(reinterpret_cast<const char*>(data), size)) : L"";
}

void CreateWebView() {
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  const std::wstring dataFolder = std::wstring(tmp) + L"NYMR Owl Setup\\WebView";
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, dataFolder.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([](HRESULT r, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(r) || !env) {
          MessageBoxW(g_main, L"Owl Setup needs the Microsoft Edge WebView2 Runtime, which comes with Windows 10 and 11. "
                              L"Install the \"Evergreen\" WebView2 Runtime from Microsoft, then run Owl Setup again.",
                      kTitle, MB_ICONERROR);
          PostMessageW(g_main, WM_CLOSE, 0, 0);
          return S_OK;
        }
        return env->CreateCoreWebView2Controller(
            g_main, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>([](HRESULT r2, ICoreWebView2Controller* c) -> HRESULT {
              if (FAILED(r2) || !c) {
                PostMessageW(g_main, WM_CLOSE, 0, 0);
                return S_OK;
              }
              g_controller = c;
              g_controller->get_CoreWebView2(&g_web);
              ComPtr<ICoreWebView2Controller2> c2;
              if (SUCCEEDED(g_controller.As(&c2))) c2->put_DefaultBackgroundColor({255, 91, 92, 246});
              ComPtr<ICoreWebView2Settings> settings;
              if (SUCCEEDED(g_web->get_Settings(&settings))) {
                settings->put_AreDevToolsEnabled(FALSE);
                settings->put_AreDefaultContextMenusEnabled(FALSE);
                settings->put_IsStatusBarEnabled(FALSE);
                settings->put_IsZoomControlEnabled(FALSE);
                ComPtr<ICoreWebView2Settings9> s9;
                if (SUCCEEDED(settings.As(&s9))) s9->put_IsNonClientRegionSupportEnabled(TRUE);  // drag by the purple bar
              }
              g_web->add_WebMessageReceived(
                  Callback<ICoreWebView2WebMessageReceivedEventHandler>([](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                    LPWSTR msg = nullptr;
                    if (SUCCEEDED(a->TryGetWebMessageAsString(&msg)) && msg) {
                      const std::wstring cmd = msg;
                      CoTaskMemFree(msg);
                      OnCommand(cmd);
                    }
                    return S_OK;
                  }).Get(),
                  nullptr);
              // Links never open inside the setup.
              g_web->add_NewWindowRequested(
                  Callback<ICoreWebView2NewWindowRequestedEventHandler>([](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* a) -> HRESULT {
                    a->put_Handled(TRUE);
                    return S_OK;
                  }).Get(),
                  nullptr);
              Layout();
              g_web->NavigateToString(LoadHtml().c_str());
              return S_OK;
            }).Get());
      }).Get());
  if (FAILED(hr)) {
    MessageBoxW(g_main, L"Owl Setup couldn't start the Microsoft Edge WebView2 Runtime.", kTitle, MB_ICONERROR);
    PostMessageW(g_main, WM_CLOSE, 0, 0);
  }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE:
      g_main = hwnd;
      SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
      CreateWebView();
      return 0;
    case WM_NCCALCSIZE:  // no Windows title bar: the purple bar is the title bar
      if (wParam) {
        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
        const LONG top = p->rgrc[0].top;
        const LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
        p->rgrc[0].top = top;
        return r;
      }
      break;
    case WM_NCHITTEST: {  // a fixed size: the edges don't resize it
      const LRESULT hit = DefWindowProcW(hwnd, msg, wParam, lParam);
      if (hit >= HTLEFT && hit <= HTBOTTOMRIGHT) return HTBORDER;
      return hit;
    }
    case WM_SIZE:
      Layout();
      return 0;
    case WM_MOVE:
      if (g_controller) g_controller->NotifyParentWindowPositionChanged();
      return 0;
    case WM_DPICHANGED: {
      const RECT* r = reinterpret_cast<const RECT*>(lParam);
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_APP_POST:
      if (wParam == 1) {
        g_busy = false;
      } else {
        std::wstring* json = reinterpret_cast<std::wstring*>(lParam);
        if (g_web) g_web->PostWebMessageAsJson(json->c_str());
        delete json;
      }
      return 0;
    case WM_CLOSE:
      if (g_busy) return 0;  // never stop half way through
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      if (g_controller) g_controller->Close();
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; i + 1 < argc; ++i) {
    if (_wcsicmp(argv[i], L"--remove") == 0) {
      g_mode = _wcsicmp(argv[i + 1], L"host") == 0 ? L"remove-host" : L"remove-manager";
    }
  }
  LocalFree(argv);
  LoadConfig();

  // Only one Owl Setup at a time.
  HANDLE once = CreateMutexW(nullptr, TRUE, L"Local\\NYMR Owl Setup");
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    HWND other = FindWindowW(L"NymrOwlSetupWindow", nullptr);
    if (other) SetForegroundWindow(other);
    return 0;
  }

  WNDCLASSEXW wc = {sizeof(wc)};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = CreateSolidBrush(RGB(91, 92, 246));
  wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                           GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
  wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                             GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
  wc.lpszClassName = L"NymrOwlSetupWindow";
  RegisterClassExW(&wc);

  // Centre a 760 x 560 window (at this screen's scale) on the main screen.
  const UINT dpi = GetDpiForSystem();
  const int w = MulDiv(760, dpi, 96), h = MulDiv(560, dpi, 96);
  RECT work;
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, kTitle, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME,
                              work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h,
                              nullptr, nullptr, instance, nullptr);
  if (!hwnd) return 1;
  ShowWindow(hwnd, showCmd);
  UpdateWindow(hwnd);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (once) CloseHandle(once);
  CoUninitialize();
  return static_cast<int>(msg.wParam);
}
