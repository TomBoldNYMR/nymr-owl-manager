// NYMR Owl Setup
// One installer for both kinds of PC, styled like Owl Manager (its screen is setup.html in
// a WebView2). The screen runs as the person signed in to Windows; pressing Install or Remove
// starts a second copy as administrator (--work), which does the work without a window and
// reports back over a pipe. (Edge can't draw the screen for a different administrator account:
// it runs as the person signed in, who can't use that account's folders.) Opened with "Run as
// administrator" under another account, it reopens itself as the person signed in.
// It installs for every user of the PC:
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
// Updates (Manage Owls): installing also sets up the "NYMR Owl Manager Updater" task, which
// runs as the system account whenever Owl Manager asks it to (any signed-in user may start
// it, nothing else). It runs "Owl Setup.exe --self-update": that downloads the newest GitHub
// release (src/github.h), checks its signature against the release key built in here, and
// runs the new Owl Setup with --apply-update, which installs the new files, closes Owl Manager
// and opens it again for whoever had it open. No window is shown; progress
// goes to <install folder>\update\status.txt for Owl Manager to show.
//
// If the styled screen can't start (it needs Microsoft Edge's WebView2), the same install and
// removal run from plain Windows boxes instead; --plain goes straight to those.
//
// The programs it installs are resources inside it, added after the build by owlpack
// (pack.cpp) and, for Owl Setups made by Owl Manager, by Owl Manager itself:
//   201 RCDATA  OwlManager.exe        202 RCDATA  OwlRoomCheck.exe
//   300 RCDATA  room PC settings (UTF-8 lines: manager=, port=, key=, updatekey=, room=)

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shldisp.h>
#include <shobjidl.h>
#include <exdisp.h>
#define SECURITY_WIN32
#include <security.h>
#include <netfw.h>
#include <taskschd.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <wtsapi32.h>
#include <wrl.h>

#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"
#include "github.h"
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
const UINT WM_APP_POST = WM_APP + 1, WM_APP_PLAIN = WM_APP + 2;
const UINT_PTR kScreenTimer = 1;
const UINT kScreenWaitMs = 20000;  // the styled screen gets this long to appear

HWND g_main = nullptr;
ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_web;
std::wstring g_mode = L"install";  // install, remove-manager, remove-host
bool g_busy = false;
bool g_screenReady = false;     // the styled screen is up
HANDLE g_pipe = nullptr;         // the administrator copy reports here
bool g_plain = false;           // using plain Windows boxes instead
std::wstring g_webDataFolder;   // this run's own folder for the styled screen

// What the work is doing, for the plain boxes.
struct PlainState {
  std::mutex lock;
  std::wstring step, log, title, message;
  bool done = false, ok = false, open = false;
};
PlainState g_state;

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

// The administrator copy sends each message as one pipe write: a letter for what it is, then
// its parts, separated by character 31. If the screen has gone, the work still finishes.
bool ToPipe(const std::wstring& message) {
  if (!g_pipe) return false;
  DWORD n = 0;
  WriteFile(g_pipe, message.data(), static_cast<DWORD>(message.size() * sizeof(wchar_t)), &n, nullptr);
  return true;
}

void Step(const std::wstring& text) {
  if (ToPipe(L"s\x1f" + text)) return;  if (g_plain) {
    std::lock_guard<std::mutex> hold(g_state.lock);
    g_state.step = text;
    return;
  }
  Post(L"{\"type\":\"step\",\"text\":" + Json(text) + L"}");
}
void Log(const std::wstring& text) {
  if (ToPipe(L"l\x1f" + text)) return;
  if (g_plain) {
    std::lock_guard<std::mutex> hold(g_state.lock);
    g_state.log += text + L"\n";
    return;
  }
  Post(L"{\"type\":\"log\",\"text\":" + Json(text) + L"}");
}
void Done(bool ok, const std::wstring& title, const std::wstring& message, bool open = false) {
  if (ToPipe(std::wstring(L"d\x1f") + (ok ? L"1" : L"0") + (open ? L"1" : L"0") + L"\x1f" + title + L"\x1f" + message)) return;
  if (g_plain) {
    std::lock_guard<std::mutex> hold(g_state.lock);
    g_state.title = title;
    g_state.message = message;
    g_state.ok = ok;
    g_state.open = open;
    g_state.done = true;
    return;
  }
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
bool OpenAsDesktopUser(const std::wstring& exe, const std::wstring& arguments = L"") {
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
  VARIANT none = {}, args = {};
  if (!arguments.empty()) {
    args.vt = VT_BSTR;
    args.bstrVal = SysAllocString(arguments.c_str());
  }
  const HRESULT hr = shell->ShellExecute(file, args, none, none, none);
  VariantClear(&args);
  SysFreeString(file);
  return SUCCEEDED(hr);
}

// ---------------------------------------------------------------- the updater task

// Who may do what with the task: the system account and administrators everything, any
// signed-in user only see it and start it (which is all Owl Manager does).
const wchar_t kUpdaterSddl[] = L"D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;AU)";

std::wstring XmlEscape(const std::wstring& s) {
  std::wstring o;
  for (wchar_t c : s) {
    if (c == L'&') o += L"&amp;";
    else if (c == L'<') o += L"&lt;";
    else if (c == L'>') o += L"&gt;";
    else if (c == L'"') o += L"&quot;";
    else o += c;
  }
  return o;
}

HRESULT TaskFolder(ComPtr<ITaskFolder>& folder) {
  ComPtr<ITaskService> service;
  HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service));
  if (FAILED(hr)) return hr;
  VARIANT empty;
  VariantInit(&empty);
  hr = service->Connect(empty, empty, empty, empty);
  if (FAILED(hr)) return hr;
  BSTR root = SysAllocString(L"\\");
  hr = service->GetFolder(root, &folder);
  SysFreeString(root);
  return hr;
}

HRESULT RegisterUpdaterTask(const std::wstring& setupExe) {
  const std::wstring xml =
      L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>"
      L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">"
      L"<RegistrationInfo><Author>NYMR IT</Author><Description>NYMR Owl Manager Updater: when Owl Manager asks, "
      L"downloads the newest Owl Manager from GitHub, installs it only if it carries the NYMR release signature, and "
      L"reopens Owl Manager. Remove Owl Manager in Settings &gt; Apps to remove this too.</Description></RegistrationInfo>"
      L"<Principals><Principal id=\"Author\"><UserId>S-1-5-18</UserId><RunLevel>HighestAvailable</RunLevel></Principal></Principals>"
      L"<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><AllowStartOnDemand>true</AllowStartOnDemand>"
      L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
      L"<ExecutionTimeLimit>PT30M</ExecutionTimeLimit><Priority>7</Priority></Settings>"
      L"<Actions Context=\"Author\"><Exec><Command>\"" + XmlEscape(setupExe) + L"\"</Command><Arguments>--self-update</Arguments></Exec></Actions>"
      L"</Task>";
  ComPtr<ITaskFolder> folder;
  HRESULT hr = TaskFolder(folder);
  if (FAILED(hr)) return hr;
  VARIANT empty, sddl;
  VariantInit(&empty);
  VariantInit(&sddl);
  sddl.vt = VT_BSTR;
  sddl.bstrVal = SysAllocString(kUpdaterSddl);
  BSTR name = SysAllocString(owl::kUpdateTask), body = SysAllocString(xml.c_str());
  ComPtr<IRegisteredTask> task;
  hr = folder->RegisterTask(name, body, TASK_CREATE_OR_UPDATE, empty, empty, TASK_LOGON_SERVICE_ACCOUNT, sddl, &task);
  SysFreeString(name);
  SysFreeString(body);
  VariantClear(&sddl);
  return hr;
}

void DeleteUpdaterTask() {
  ComPtr<ITaskFolder> folder;
  if (FAILED(TaskFolder(folder))) return;
  BSTR name = SysAllocString(owl::kUpdateTask);
  folder->DeleteTask(name, 0);
  SysFreeString(name);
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

  Step(L"Setting up updates from GitHub");
  const HRESULT task = RegisterUpdaterTask(dir + L"\\" + kSetupName);
  if (FAILED(task)) {
    Log(L"Couldn't set up the updater (" + ErrorText(static_cast<DWORD>(task)) + L"). Owl Manager will still say when "
        L"there's a new version, and you can install it with Owl Setup.");
  } else if (!owl::HaveReleaseKey()) {
    Log(L"This Owl Setup has no release key built in, so the updater won't install anything until a version that has one is installed.");
  } else {
    Log(L"Owl Manager will offer new versions from github.com/" + std::wstring(owl::kRepo) +
        L" and install them without an administrator, only if they carry the NYMR release signature.");
  }

  Done(true, L"Owl Manager is installed",
       L"Everyone on this PC can open it from the Start menu. Each person signs in to the Nest with their own account; "
       L"from then on it remembers them. New versions install themselves when you say yes.",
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
  Step(L"Removing the shortcuts, firewall rule and updater");
  DeleteFileW(StartMenuLink().c_str());
  DeleteFileW(DesktopLink().c_str());
  FirewallRule(exe, false);
  DeleteUpdaterTask();
  Step(L"Removing Owl Manager from " + dir);
  RemoveFile(exe);
  RemoveFile(dir + L"\\OwlRoomCheck.exe");
  RemoveFile(dir + L"\\" + kSetupName);
  for (const wchar_t* old : {L"\\OwlManager.exe.old", L"\\OwlRoomCheck.exe.old", L"\\Owl Setup.exe.old"}) RemoveFile(dir + old);
  RemoveFile(dir + L"\\update\\OwlSetup.exe");
  RemoveFile(dir + L"\\update\\status.txt");
  RemoveDir(dir + L"\\update");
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

// ---------------------------------------------------------------- updating from GitHub
// Run by the updater task as the system account; no window. See the top of this file.

std::wstring UpdateDir() { return ManagerDir() + L"\\update"; }

// What the updater is doing, for Owl Manager to show (lines: state=, version=, message=, percent=).
// "installing" tells every open Owl Manager to close, so it comes last. Versions before 1.5
// ignore percent= and the "applying" state.
void WriteStatus(const std::wstring& state, const std::wstring& version, std::wstring message = L"", int percent = -1) {
  for (wchar_t& c : message) {
    if (c == L'\n' || c == L'\r') c = L' ';
  }
  SHCreateDirectoryExW(nullptr, UpdateDir().c_str(), nullptr);
  const std::wstring text = L"state=" + state + L"\nversion=" + version + L"\nmessage=" + message + L"\npercent=" + std::to_wstring(percent) + L"\n";
  const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string utf8(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), n, nullptr, nullptr);
  DWORD error = 0;
  // Owl Manager may be reading the last one at this moment, so try again if it's in the way.
  for (int i = 0; i < 20; ++i) {
    if (WriteFileBytes(UpdateDir() + L"\\status.txt", reinterpret_cast<const BYTE*>(utf8.data()), static_cast<DWORD>(utf8.size()), error)) return;
    Sleep(25);
  }
}

std::wstring Megabytes(size_t bytes) {
  wchar_t b[32];
  swprintf_s(b, L"%.1f", static_cast<double>(bytes) / (1024 * 1024));
  return b;
}

std::string ReadAll(const std::wstring& path) {
  std::string data;
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return data;
  LARGE_INTEGER size = {};
  if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < 64 * 1024 * 1024) {
    data.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(f, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) || read != data.size()) data.clear();
  }
  CloseHandle(f);
  return data;
}

struct RunningCopy {
  DWORD pid, session;
};

// Each running copy of an installed program, for any user, and the Windows session it's in.
std::vector<RunningCopy> RunningCopies(const std::wstring& exePath) {
  std::vector<RunningCopy> out;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return out;
  const std::wstring name = exePath.substr(exePath.find_last_of(L'\\') + 1);
  PROCESSENTRY32W pe = {sizeof(pe)};
  for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe)) {
    if (_wcsicmp(pe.szExeFile, name.c_str()) != 0) continue;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
    if (!p) continue;
    wchar_t path[MAX_PATH * 2];
    DWORD n = static_cast<DWORD>(std::size(path));
    DWORD session = 0;
    if (QueryFullProcessImageNameW(p, 0, path, &n) && _wcsicmp(path, exePath.c_str()) == 0 &&
        ProcessIdToSessionId(pe.th32ProcessID, &session)) {
      out.push_back({pe.th32ProcessID, session});
    }
    CloseHandle(p);
  }
  CloseHandle(snap);
  return out;
}

// Writes a program file even if the old one is still running: Windows lets a running
// program be renamed, so it's moved aside and removed (now, or at the next restart).
bool PutProgram(const std::wstring& path, const BYTE* data, DWORD size, DWORD& error) {
  if (WriteFileBytes(path, data, size, error)) return true;
  const std::wstring old = path + L".old";
  DeleteFileW(old.c_str());
  if (!MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    error = GetLastError();
    return false;
  }
  if (!WriteFileBytes(path, data, size, error)) {
    MoveFileExW(old.c_str(), path.c_str(), 0);  // put the old one back
    return false;
  }
  if (!DeleteFileW(old.c_str())) MoveFileExW(old.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
  return true;
}

// Opens Owl Manager again for the person signed in to a Windows session, as them.
void OpenForSession(DWORD session, const std::wstring& exe) {
  HANDLE token = nullptr;
  if (!WTSQueryUserToken(session, &token)) return;
  void* env = nullptr;
  if (!CreateEnvironmentBlock(&env, token, FALSE)) env = nullptr;
  STARTUPINFOW si = {sizeof(si)};
  wchar_t desktop[] = L"winsta0\\default";
  si.lpDesktop = desktop;
  const std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
  PROCESS_INFORMATION pi = {};
  // Out of the updater task's job if Windows allows, so closing the task can't close it.
  for (DWORD extra : {static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB), 0ul}) {
    std::wstring cmd = Quote(exe) + L" --updated";
    if (CreateProcessAsUserW(token, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | extra, env,
                             dir.c_str(), &si, &pi)) {
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      break;
    }
  }
  if (env) DestroyEnvironmentBlock(env);
  CloseHandle(token);
}

// --self-update: the installed Owl Setup looks for a newer, signed release and hands over to it.
int SelfUpdate() {
  const std::wstring dir = ManagerDir(), upd = UpdateDir();
  SHCreateDirectoryExW(nullptr, upd.c_str(), nullptr);
  for (const wchar_t* old : {L"\\OwlManager.exe.old", L"\\OwlRoomCheck.exe.old", L"\\Owl Setup.exe.old"}) {
    DeleteFileW((dir + old).c_str());  // left from the last update, if it couldn't go then
  }
  WriteStatus(L"checking", L"", L"Looking for the newest version on GitHub", 3);
  if (!owl::HaveReleaseKey()) {
    WriteStatus(L"failed", L"", L"This copy of Owl Manager was built without the NYMR release key, so it can't install updates. "
                                L"Install the newest Owl Setup from GitHub on this PC once.");
    return 2;
  }
  owl::Release release;
  std::wstring error;
  if (!owl::LatestRelease(release, error)) {
    WriteStatus(L"failed", L"", L"Couldn't check GitHub: " + error + L". Check this PC can reach github.com, then try again.");
    return 3;
  }
  const std::wstring version = release.tag.size() > 1 && (release.tag[0] == L'v' || release.tag[0] == L'V') ? release.tag.substr(1) : release.tag;
  if (owl::VersionNumber(release.tag) <= owl::VersionNumber(OWL_VERSION_WSTR)) {
    WriteStatus(L"current", OWL_VERSION_WSTR, L"This PC already has Owl Manager " OWL_VERSION_WSTR L", the newest version. "
                                              L"If Owl Manager shows an older one, close it and open it again.");
    return 0;
  }
  WriteStatus(L"downloading", version, L"Downloading Owl Manager " + version, 6);
  std::string exe, sig;
  std::wstring e1, e2;
  ULONGLONG told = 0;
  const auto progress = [&](size_t got, size_t total) {
    const ULONGLONG now = GetTickCount64();
    if (now - told < 200 && got != total) return;
    told = now;
    const int percent = total ? 6 + static_cast<int>(54.0 * static_cast<double>(got) / static_cast<double>(total)) : 30;
    WriteStatus(L"downloading", version, L"Downloading Owl Manager " + version + L": " + Megabytes(got) +
                                             (total ? L" of " + Megabytes(total) : std::wstring()) + L" MB", percent);
  };
  if (!owl::HttpGet(owl::AssetUrl(release.tag, owl::kSetupAsset), exe, e1, 64 * 1024 * 1024, progress) ||
      !owl::HttpGet(owl::AssetUrl(release.tag, std::wstring(owl::kSetupAsset) + L".sig"), sig, e2, 4096)) {
    WriteStatus(L"failed", version, L"Couldn't download Owl Manager " + version + L" from GitHub: " + e1 + e2 + L".");
    return 4;
  }
  WriteStatus(L"ready", version, L"Checking it's a genuine NYMR release", 64);
  if (!owl::VerifyRelease(exe, owl::Widen(sig))) {
    WriteStatus(L"failed", version, L"The download of Owl Manager " + version +
                                        L" isn't signed with the NYMR release key, so it wasn't installed.");
    return 5;
  }
  const std::wstring next = upd + L"\\OwlSetup.exe";
  DWORD werr = 0;
  if (!WriteFileBytes(next, reinterpret_cast<const BYTE*>(exe.data()), static_cast<DWORD>(exe.size()), werr)) {
    WriteStatus(L"failed", version, L"Couldn't save the download: " + ErrorText(werr) + L".");
    return 6;
  }
  // Never go back to an older version, even a signed one.
  const std::wstring inside = FileVersion(next);
  if (owl::VersionNumber(inside) <= owl::VersionNumber(OWL_VERSION_WSTR)) {
    DeleteFileW(next.c_str());
    WriteStatus(L"failed", version, L"The download is version " + inside + L", which isn't newer than this one, so it wasn't installed.");
    return 7;
  }
  WriteStatus(L"ready", version, L"Signature checked. Starting the installer", 68);

  STARTUPINFOW si = {sizeof(si)};
  PROCESS_INFORMATION pi = {};
  std::wstring cmd = Quote(next) + L" --apply-update";
  if (!CreateProcessW(next.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, upd.c_str(), &si, &pi)) {
    WriteStatus(L"failed", version, L"Couldn't start the new Owl Setup: " + ErrorText(GetLastError()) + L".");
    return 8;
  }
  WaitForSingleObject(pi.hProcess, 25 * 60 * 1000);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  DeleteFileW(next.c_str());
  return static_cast<int>(code);
}

// --apply-update: the new Owl Setup (from update\OwlSetup.exe) installs itself over the old one.
int ApplyUpdate() {
  const std::wstring dir = ManagerDir(), exe = dir + L"\\OwlManager.exe";
  // The files are put in place while Owl Manager is still open (PutProgram moves a running
  // program aside), so it can show the progress and is only closed for a moment at the end.
  // Owl Manager is replaced last: if anything before it fails, the old one still runs.
  const BYTE* data = nullptr;
  DWORD size = 0, error = 0;
  std::wstring failed;
  const auto step = [](const wchar_t* what, int percent) {
    WriteStatus(L"applying", OWL_VERSION_WSTR, what, percent);
    Sleep(500);  // long enough to read
  };
  step(L"Installing the room check for your meeting-room PCs", 74);
  if (!Resource(kResRoomCheck, data, size) || !PutProgram(dir + L"\\OwlRoomCheck.exe", data, size, error)) {
    failed = L"OwlRoomCheck.exe";
  } else {
    step(L"Installing Owl Setup", 80);
    const std::string self = ReadAll(SelfPath());
    const std::wstring setup = dir + L"\\" + kSetupName;
    if (self.empty() || !PutProgram(setup, reinterpret_cast<const BYTE*>(self.data()), static_cast<DWORD>(self.size()), error)) {
      failed = kSetupName;
    } else if (g_hasCfg) {  // never leave a room key in the install folder
      HANDLE u = BeginUpdateResourceW(setup.c_str(), FALSE);
      if (u) {
        UpdateResourceW(u, RT_RCDATA, MAKEINTRESOURCEW(kResConfig), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL), nullptr, 0);
        EndUpdateResourceW(u, FALSE);
      }
    }
  }

  // Note who has Owl Manager open, to open it for them again afterwards. Hold on to each copy
  // from before its file is moved aside: Windows gives a moved program's new name after that.
  std::set<DWORD> sessions;
  std::vector<HANDLE> open;
  for (const RunningCopy& r : RunningCopies(exe)) {
    sessions.insert(r.session);
    HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, r.pid);
    if (p) open.push_back(p);
  }
  if (failed.empty()) {
    step(L"Installing Owl Manager " OWL_VERSION_WSTR, 86);
    if (!Resource(kResManager, data, size) || !PutProgram(exe, data, size, error)) failed = L"OwlManager.exe";
  }
  if (!failed.empty()) {
    for (HANDLE p : open) CloseHandle(p);
    WriteStatus(L"failed", OWL_VERSION_WSTR, L"Couldn't replace " + failed + L" (" + ErrorText(error) +
                                                 L"). Run Owl Setup on this PC as an administrator to finish the update.");
    return 3;  // Owl Manager is still open, and says so
  }

  step(L"Finishing off: firewall rule and updater", 93);
  FirewallRule(exe, true);
  WriteArp(kArpManager, L"NYMR Owl Manager", dir, exe, L"manager", L"");
  RegisterUpdaterTask(dir + L"\\" + kSetupName);  // in case this version changed it
  // Owl Manager closes itself when it sees this. Give it a minute, then close it.
  WriteStatus(L"installing", OWL_VERSION_WSTR, L"Opening the new Owl Manager", 98);
  const ULONGLONG until = GetTickCount64() + 60 * 1000;
  for (HANDLE p : open) {
    const ULONGLONG now = GetTickCount64();
    if (WaitForSingleObject(p, now < until ? static_cast<DWORD>(until - now) : 0) != WAIT_OBJECT_0) {
      TerminateProcess(p, 0);
      WaitForSingleObject(p, 5000);
    }
    CloseHandle(p);
  }
  DeleteFileW((exe + L".old").c_str());
  WriteStatus(L"done", OWL_VERSION_WSTR, L"Owl Manager " OWL_VERSION_WSTR L" is installed.", 100);
  for (DWORD s : sessions) OpenForSession(s, exe);
  return 0;
}

void DoWork(const std::wstring& cmd) {
  if (cmd.rfind(L"install:manage:", 0) == 0) InstallManager(cmd.back() == L'1');
  else if (cmd.rfind(L"install:host:", 0) == 0) InstallHost(cmd.substr(13));
  else if (cmd == L"remove:manager") RemoveManager();
  else if (cmd == L"remove:host") RemoveHost();
}

// ---------------------------------------------------------------- the administrator copy

bool IsElevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  TOKEN_ELEVATION e = {};
  DWORD n = 0;
  const bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
  CloseHandle(token);
  return ok;
}

// Is this running as a different account from the person signed in to Windows?
bool IsOtherAccount() {
  auto session = [](WTS_INFO_CLASS what) {
    LPWSTR p = nullptr;
    DWORD n = 0;
    std::wstring v;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, what, &p, &n) && p) v = p;
    if (p) WTSFreeMemory(p);
    return v;
  };
  const std::wstring user = session(WTSUserName), domain = session(WTSDomainName);
  wchar_t me[512];
  ULONG n = static_cast<ULONG>(std::size(me));
  if (user.empty() || !GetUserNameExW(NameSamCompatible, me, &n)) return false;
  return _wcsicmp(me, (domain + L"\\" + user).c_str()) != 0;
}

const wchar_t kPipePrefix[] = L"\\\\.\\pipe\\NYMR-Owl-Setup-";

// Runs in the administrator copy: does the work, reporting to the screen's pipe.
int WorkForScreen(const std::wstring& cmd, const std::wstring& pipe) {
  if (pipe.rfind(kPipePrefix, 0) != 0) return 2;
  g_pipe = CreateFileW(pipe.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
  if (g_pipe == INVALID_HANDLE_VALUE) {
    g_pipe = nullptr;
    return 3;
  }
  std::thread([cmd] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DoWork(cmd);
    CoUninitialize();
  }).join();
  FlushFileBuffers(g_pipe);
  CloseHandle(g_pipe);
  g_pipe = nullptr;
  return 0;
}

// Waits for a pipe operation; false if it failed or the administrator copy ended first.
bool WaitPipe(HANDLE pipe, OVERLAPPED& o, HANDLE process, DWORD& got) {
  HANDLE waits[] = {o.hEvent, process};
  if (WaitForMultipleObjects(process ? 2 : 1, waits, FALSE, process ? INFINITE : 60000) != WAIT_OBJECT_0) {
    // It ended (or never came): give anything already sent a moment to arrive.
    if (WaitForSingleObject(o.hEvent, 500) != WAIT_OBJECT_0) {
      CancelIoEx(pipe, &o);
      GetOverlappedResult(pipe, &o, &got, TRUE);
      return false;
    }
  }
  return GetOverlappedResult(pipe, &o, &got, TRUE) != FALSE;
}

// Runs in the screen: starts the administrator copy and passes on what it reports.
void WorkAsAdministrator(const std::wstring& cmd) {
  Step(L"Waiting for an administrator to sign in");
  GUID id = {};
  wchar_t guid[64] = L"";
  if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, static_cast<int>(std::size(guid)))) {
    Done(false, L"Couldn't start", L"Windows couldn't start the administrator part of Owl Setup. Nothing was changed.");
    return;
  }
  const std::wstring name = std::wstring(kPipePrefix) + guid;
  HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 65536, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    Done(false, L"Couldn't start", L"Owl Setup couldn't get ready: " + ErrorText(GetLastError()) + L". Nothing was changed.");
    return;
  }
  const std::wstring self = SelfPath(), args = L"--work " + Quote(cmd) + L" --pipe " + Quote(name);
  SHELLEXECUTEINFOW x = {sizeof(x)};
  x.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  x.hwnd = g_main;
#ifndef OWL_TEST_NO_ELEVATE
  x.lpVerb = L"runas";
#endif
  x.lpFile = self.c_str();
  x.lpParameters = args.c_str();
  x.nShow = SW_HIDE;
  if (!ShellExecuteExW(&x)) {
    const DWORD e = GetLastError();
    CloseHandle(pipe);
    if (e == ERROR_CANCELLED) {
      Done(false, L"An administrator is needed", L"The administrator sign-in was cancelled, so nothing was changed. Press Back to try again.");
    } else {
      Done(false, L"Couldn't start", L"Windows couldn't start the administrator part of Owl Setup: " + ErrorText(e) + L". Nothing was changed.");
    }
    return;
  }
  OVERLAPPED o = {};
  o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  DWORD got = 0;
  bool connected = ConnectNamedPipe(pipe, &o) != FALSE, finished = false;
  if (!connected) {
    const DWORD e = GetLastError();
    connected = e == ERROR_PIPE_CONNECTED || (e == ERROR_IO_PENDING && WaitPipe(pipe, o, x.hProcess, got));
  }
  std::vector<wchar_t> buf(32768);
  while (connected && !finished) {
    ResetEvent(o.hEvent);
    got = 0;
    if (!ReadFile(pipe, buf.data(), static_cast<DWORD>(buf.size() * sizeof(wchar_t)), nullptr, &o) && GetLastError() != ERROR_IO_PENDING) break;
    if (!WaitPipe(pipe, o, x.hProcess, got)) break;
    const std::wstring line(buf.data(), got / sizeof(wchar_t));
    if (line.size() < 2) continue;
    const std::wstring rest = line.substr(2);
    if (line[0] == L's') {
      Step(rest);
    } else if (line[0] == L'l') {
      Log(rest);
    } else if (line[0] == L'd' && rest.size() >= 3) {
      const size_t cut = rest.find(L'\x1f', 3);
      if (cut == std::wstring::npos) continue;
      Done(rest[0] == L'1', rest.substr(3, cut - 3), rest.substr(cut + 1), rest[1] == L'1');
      finished = true;
    }
  }
  if (!finished) {
    Done(false, connected ? L"Owl Setup stopped before it finished" : L"Couldn't start the administrator part",
         connected ? L"The administrator part ended early. Security software may have stopped it. Press Back to try again."
                   : L"It didn't answer. Security software may have stopped it. Press Back to try again.");
  }
  CloseHandle(o.hEvent);
  CloseHandle(pipe);
  if (x.hProcess) CloseHandle(x.hProcess);
}

void RunWork(std::wstring cmd) {
  std::thread([cmd] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (IsElevated()) DoWork(cmd);
    else WorkAsAdministrator(cmd);
    CoUninitialize();
    PostMessageW(g_main, WM_APP_POST, 1, 0);  // finished
  }).detach();
}

void OpenManager() {
  const std::wstring exe = ManagerDir() + L"\\OwlManager.exe";
  if (!IsElevated() || !OpenAsDesktopUser(exe)) ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void OnCommand(const std::wstring& cmd) {
  if (g_plain) return;
  if (cmd == L"ready") {
    g_screenReady = true;
    KillTimer(g_main, kScreenTimer);
    SendInit();
  } else if (cmd == L"close") {
    if (!g_busy) PostMessageW(g_main, WM_CLOSE, 0, 0);
  } else if (cmd == L"min") {
    ShowWindow(g_main, SW_MINIMIZE);
  } else if (cmd == L"open") {
    OpenManager();
    PostMessageW(g_main, WM_CLOSE, 0, 0);
  } else if (!g_busy && (cmd.rfind(L"install:", 0) == 0 || cmd.rfind(L"remove:", 0) == 0)) {
    g_busy = true;
    RunWork(cmd);
  }
}

// ---------------------------------------------------------------- plain Windows boxes
// The same choices and work without the styled screen.

// Shows a box and returns the button pressed (IDCANCEL if closed). radio gets the choice made.
int Box(const std::wstring& title, const std::wstring& text, const std::vector<TASKDIALOG_BUTTON>& buttons, bool links,
        const std::vector<TASKDIALOG_BUTTON>& radios = {}, int* radio = nullptr, PCWSTR icon = nullptr,
        const std::wstring& more = L"", bool shield = false) {
  TASKDIALOGCONFIG c = {sizeof(c)};
  c.hInstance = GetModuleHandleW(nullptr);
  c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT | (links ? TDF_USE_COMMAND_LINKS : 0);
  c.dwCommonButtons = shield ? TDCBF_CANCEL_BUTTON : 0;
  c.pszWindowTitle = kTitle;
  if (icon) {
    c.pszMainIcon = icon;
  } else {
    c.pszMainIcon = MAKEINTRESOURCEW(1);
  }
  c.pszMainInstruction = title.c_str();
  c.pszContent = text.c_str();
  c.pButtons = buttons.data();
  c.cButtons = static_cast<UINT>(buttons.size());
  c.pRadioButtons = radios.data();
  c.cRadioButtons = static_cast<UINT>(radios.size());
  if (!more.empty()) {
    c.pszExpandedInformation = more.c_str();
    c.pszCollapsedControlText = L"Show details";
    c.pszExpandedControlText = L"Hide details";
  }
  int pressed = IDCANCEL;
  if (FAILED(TaskDialogIndirect(&c, &pressed, radio, nullptr))) return IDCANCEL;
  return pressed;
}

const int kFinished = 900;

// While the work runs: keeps the text current, and closes the box when it's finished.
HRESULT CALLBACK WorkBox(HWND box, UINT msg, WPARAM wParam, LPARAM, LONG_PTR) {
  if (msg == TDN_CREATED) {
    SendMessageW(box, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
    SendMessageW(box, TDM_ENABLE_BUTTON, kFinished, FALSE);
  } else if (msg == TDN_TIMER) {
    std::wstring step;
    bool done;
    {
      std::lock_guard<std::mutex> hold(g_state.lock);
      step = g_state.step;
      done = g_state.done;
    }
    SendMessageW(box, TDM_UPDATE_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(step.c_str()));
    if (done) {
      SendMessageW(box, TDM_ENABLE_BUTTON, kFinished, TRUE);
      SendMessageW(box, TDM_CLICK_BUTTON, kFinished, 0);
    }
  } else if (msg == TDN_BUTTON_CLICKED) {
    std::lock_guard<std::mutex> hold(g_state.lock);
    return g_state.done && wParam == kFinished ? S_OK : S_FALSE;  // never stop half way through
  }
  return S_OK;
}

void PlainWork(const std::wstring& cmd, const std::wstring& title) {
  {
    std::lock_guard<std::mutex> hold(g_state.lock);
    g_state.step = L"Starting";
    g_state.log.clear();
    g_state.done = g_state.ok = g_state.open = false;
  }
  g_busy = true;
  RunWork(cmd);
  const TASKDIALOG_BUTTON finish = {kFinished, L"Please wait"};
  TASKDIALOGCONFIG c = {sizeof(c)};
  c.hInstance = GetModuleHandleW(nullptr);
  c.dwFlags = TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER;
  c.pszWindowTitle = kTitle;
  c.pszMainIcon = MAKEINTRESOURCEW(1);
  c.pszMainInstruction = title.c_str();
  c.pszContent = L"Starting";
  c.pButtons = &finish;
  c.cButtons = 1;
  c.cxWidth = 260;
  c.pfCallback = WorkBox;
  TaskDialogIndirect(&c, nullptr, nullptr, nullptr);
  for (;;) {  // only if that box couldn't be shown: the work must still finish
    {
      std::lock_guard<std::mutex> hold(g_state.lock);
      if (g_state.done) break;
    }
    Sleep(100);
  }
  std::vector<TASKDIALOG_BUTTON> buttons;
  if (g_state.open) buttons.push_back({101, L"Open Owl Manager"});
  buttons.push_back({102, L"Close"});
  const int pressed = Box(g_state.title, g_state.message, buttons, false, {}, nullptr, g_state.ok ? nullptr : TD_ERROR_ICON, g_state.log);
  if (pressed == 101) OpenManager();
}

void RunPlain() {
  const BYTE* d = nullptr;
  DWORD s = 0;
  if (g_mode != L"install") {
    const bool host = g_mode == L"remove-host";
    const int pressed =
        Box(host ? L"Remove the room check from this PC?" : L"Remove Owl Manager from this PC?",
            host ? L"This PC stops checking its room and sending results to Owl Manager."
                 : L"It's removed for everyone on this PC. Saved reports in each person's Documents\\Owl Reports folder are kept.",
            {{201, L"Remove"}}, false, {}, nullptr, TD_WARNING_ICON, L"", true);
    if (pressed == 201) PlainWork(host ? L"remove:host" : L"remove:manager", host ? L"Removing the room check" : L"Removing Owl Manager");
    return;
  }
  if (!Resource(kResManager, d, s) || !Resource(kResRoomCheck, d, s)) {
    Box(L"This Owl Setup is incomplete", L"Download OwlSetup.exe again and run the new copy.", {{102, L"Close"}}, false, {}, nullptr, TD_ERROR_ICON);
    return;
  }
  std::vector<TASKDIALOG_BUTTON> choices;
  if (g_hasCfg) choices.push_back({301, L"Host Owl\nThis PC is in a meeting room with an Owl. Installs the room check."});
  choices.push_back({302, L"Manage Owls\nInstalls Owl Manager for everyone on this PC."});
  const int what = Box(L"What is this PC for?",
                       g_hasCfg ? L"Owl Setup " OWL_VERSION_WSTR
                                : L"Owl Setup " OWL_VERSION_WSTR L". To set up a meeting-room PC, use the Owl Setup that Owl Manager makes: "
                                  L"Weekly report > Set up room PCs.",
                       choices, true, {}, nullptr, nullptr, L"", true);
  if (what == 301) {
    std::vector<TASKDIALOG_BUTTON> rooms;
    for (size_t i = 0; i < g_cfg.rooms.size(); ++i) rooms.push_back({static_cast<int>(1000 + i), g_cfg.rooms[i].c_str()});
    int room = 1000;
    if (Box(L"Which room is this PC in?", L"It sends its checks to Owl Manager on " + g_cfg.manager + L".", {{401, L"Install"}}, false, rooms, &room,
            nullptr, L"", true) == 401 &&
        room >= 1000 && room < 1000 + static_cast<int>(g_cfg.rooms.size())) {
      PlainWork(L"install:host:" + g_cfg.rooms[room - 1000], L"Setting up this PC as a Host Owl");
    }
  } else if (what == 302) {
    PlainWork(Exists(DesktopLink()) ? L"install:manage:1" : L"install:manage:0", L"Installing Owl Manager");  // keeps a desktop shortcut
  }
}

// Gives up on the styled screen and carries on with plain boxes.
void UsePlain() {
  if (g_plain || g_screenReady) return;
  g_plain = true;
  KillTimer(g_main, kScreenTimer);
  PostMessageW(g_main, WM_APP_PLAIN, 0, 0);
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

// A new, empty folder for the styled screen each time, so nothing left by an earlier run (or
// by another account) can get in its way. The temp folder's long name is used: Windows gives
// the short one (ADMINI~1.NYM) for some administrator accounts.
void MakeWebDataFolder() {
  wchar_t tmp[MAX_PATH], full[MAX_PATH * 2];
  GetTempPathW(MAX_PATH, tmp);
  const DWORD n = GetLongPathNameW(tmp, full, static_cast<DWORD>(std::size(full)));
  std::wstring base = n && n < std::size(full) ? full : tmp;
  if (!base.empty() && base.back() != L'\\') base += L'\\';
  base += L"NYMR Owl Setup";
  std::error_code ec;
  for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code skip;
    if (it->path().filename().wstring().rfind(L"WebView", 0) == 0) std::filesystem::remove_all(it->path(), skip);
  }
  g_webDataFolder = base + L"\\WebView-" + std::to_wstring(GetCurrentProcessId());
  SHCreateDirectoryExW(nullptr, g_webDataFolder.c_str(), nullptr);
}

void CreateWebView() {
  MakeWebDataFolder();
  // Edge otherwise restarts itself as the person signed in to Windows when an administrator
  // runs it, and that person can't use the administrator's folder.
  auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
  options->put_AdditionalBrowserArguments(L"--do-not-de-elevate");
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, g_webDataFolder.c_str(), options.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([](HRESULT r, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(r) || !env) {
          UsePlain();
          return S_OK;
        }
        if (g_plain) return S_OK;
        return env->CreateCoreWebView2Controller(
            g_main, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>([](HRESULT r2, ICoreWebView2Controller* c) -> HRESULT {
              if (FAILED(r2) || !c) {
                UsePlain();
                return S_OK;
              }
              if (g_plain) {  // too late: the plain boxes are up
                c->Close();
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
  if (FAILED(hr)) UsePlain();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE:
      g_main = hwnd;
      SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
      if (g_plain) {
        PostMessageW(hwnd, WM_APP_PLAIN, 0, 0);
      } else {
        SetTimer(hwnd, kScreenTimer, kScreenWaitMs, nullptr);
        CreateWebView();
      }
      return 0;
    case WM_TIMER:
      if (wParam == kScreenTimer) UsePlain();
      return 0;
    case WM_APP_PLAIN:
      ShowWindow(hwnd, SW_HIDE);
      RunPlain();
      g_busy = false;
      DestroyWindow(hwnd);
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
  bool selfUpdate = false, applyUpdate = false, reopened = false;
  std::wstring workCmd, pipe;
  for (int i = 1; i < argc; ++i) {
    if (i + 1 < argc && _wcsicmp(argv[i], L"--remove") == 0) {
      g_mode = _wcsicmp(argv[i + 1], L"host") == 0 ? L"remove-host" : L"remove-manager";
    }
    if (i + 1 < argc && _wcsicmp(argv[i], L"--work") == 0) workCmd = argv[i + 1];
    if (i + 1 < argc && _wcsicmp(argv[i], L"--pipe") == 0) pipe = argv[i + 1];
    if (_wcsicmp(argv[i], L"--reopened") == 0) reopened = true;
    if (_wcsicmp(argv[i], L"--plain") == 0) g_plain = true;
    if (_wcsicmp(argv[i], L"--self-update") == 0) selfUpdate = true;
    if (_wcsicmp(argv[i], L"--apply-update") == 0) applyUpdate = true;
  }
  LocalFree(argv);
  LoadConfig();

  // Updates from GitHub (run by the updater task): no window.
  if (selfUpdate || applyUpdate) {
    const int code = selfUpdate ? SelfUpdate() : ApplyUpdate();
    CoUninitialize();
    return code;
  }

  // The administrator copy the screen starts: no window.
  if (!workCmd.empty()) {
    const int code = WorkForScreen(workCmd, pipe);
    CoUninitialize();
    return code;
  }

  // Opened with "Run as administrator" under another account: the screen has to run as the
  // person signed in (see the top of this file), so open it again as them. If that can't be
  // done, plain boxes work under any account.
  if (!g_plain && !reopened && IsElevated() && IsOtherAccount()) {
    const std::wstring args = std::wstring(L"--reopened") + (g_mode == L"install" ? L"" : g_mode == L"remove-host" ? L" --remove host" : L" --remove manager");
    if (OpenAsDesktopUser(SelfPath(), args)) {
      CoUninitialize();
      return 0;
    }
    g_plain = true;
  }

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
  if (!g_plain) ShowWindow(hwnd, showCmd);
  UpdateWindow(hwnd);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  // Tidy up the screen's folder; Edge takes a moment to let go of it.
  g_web.Reset();
  g_controller.Reset();
  for (int i = 0; i < 15 && !g_webDataFolder.empty(); ++i) {
    std::error_code ec;
    std::filesystem::remove_all(g_webDataFolder, ec);
    if (!ec) break;
    Sleep(200);
  }
  if (once) CloseHandle(once);  CoUninitialize();
  return static_cast<int>(msg.wParam);
}
