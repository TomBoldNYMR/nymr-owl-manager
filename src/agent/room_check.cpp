// NYMR Owl Room Check
// Runs on each meeting-room PC that hosts a Meeting Owl. It starts with the PC (a
// scheduled task that runs as the system), checks the PC and its Owl every 15 minutes,
// and sends the day's results to NYMR Owl Manager on the IT PC, which puts them in
// that day of the weekly report.
//
// What it does, so IT can review it:
//  * It only READS: connected devices, who is signed in, whether Windows is waiting
//    to restart, sleep and power-button settings, Windows Update history, the Teams
//    version, whether TeamViewer is running, free disk space, and when apps last used
//    the camera (Windows records this under Settings > Privacy > Camera).
//  * It never changes a setting, never downloads or runs anything, and never listens
//    on the network. Its only network use is one connection to the Owl Manager PC
//    named at install, to send a small text report.
//  * Results for days the Owl Manager PC was off are kept in
//    C:\ProgramData\NYMR Owl Room Check\days and sent later.
//  * "OwlRoomCheck.exe --uninstall" removes the scheduled task and the program.
//
// Command line:
//   --install --manager <PC> --key <key> --room "<room>" [--port 48620]   (as administrator)
//   --uninstall                                                            (as administrator)
//   --run          what the scheduled task runs: check every 15 minutes
//   --once [--manager <PC> --key <key> --room "<room>"]   check once, print the report,
//                  and send it if a manager is given (for testing)
//   --test-task    register and remove a test scheduled task for the current user

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <wtsapi32.h>
#include <powrprof.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <taskschd.h>
#include <wuapi.h>
#include <wrl/client.h>
#include <bcrypt.h>
#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <map>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "wuguid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "bcrypt.lib")

using Microsoft::WRL::ComPtr;

namespace {

const wchar_t kTaskName[] = L"NYMR Owl Room Check";
const wchar_t kTestTaskName[] = L"NYMR Owl Room Check (test)";
const wchar_t kFolderName[] = L"NYMR Owl Room Check";
const int kDefaultPort = 48620;
const DWORD kCheckEveryMs = 15 * 60 * 1000;
const DWORD kRetryEveryMs = 60 * 1000;
const DWORD kPollEveryMs = 30 * 1000;  // short check-in: checks asked for, updates

// Power settings (from winnt.h), spelled out so no GUID library is needed.
const GUID kSleepSubgroup = {0x238c9fa8, 0x0aad, 0x41ed, {0x83, 0xf4, 0x97, 0xbe, 0x24, 0x2c, 0x8f, 0x20}};
const GUID kStandbyTimeout = {0x29f6c1db, 0x86da, 0x48c5, {0x9f, 0xdb, 0xf2, 0xb6, 0x7b, 0x1f, 0x44, 0xda}};
const GUID kHibernateTimeout = {0x9d7815a6, 0x7ee4, 0x497e, {0x88, 0x88, 0x51, 0x5a, 0x05, 0xf0, 0x23, 0x64}};
const GUID kButtonSubgroup = {0x4f971e89, 0xeebd, 0x4455, {0xa8, 0xde, 0x9e, 0x59, 0x04, 0x0e, 0x73, 0x47}};
const GUID kPowerButtonAction = {0x7648efa3, 0xdd9c, 0x4e3e, {0xb5, 0x66, 0x50, 0xf9, 0x29, 0x38, 0x62, 0x80}};

struct Config {
  std::wstring manager, key, room, pubkey;
  int port = kDefaultPort;
};

std::wstring AgentVersion();

struct Check {
  bool ok = false;
  std::wstring detail;
};

// ---------------------------------------------------------------- text helpers

std::wstring Lower(std::wstring s) {
  std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return s;
}

bool Contains(const std::wstring& s, const std::wstring& part) { return Lower(s).find(Lower(part)) != std::wstring::npos; }

std::wstring Fmt(const wchar_t* format, ...) {
  wchar_t buf[1024];
  va_list args;
  va_start(args, format);
  _vsnwprintf_s(buf, _TRUNCATE, format, args);
  va_end(args);
  return buf;
}

std::string Utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring Wide(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

std::wstring Json(const std::wstring& s) {
  std::wstring out = L"\"";
  for (wchar_t c : s) {
    switch (c) {
      case L'"': out += L"\\\""; break;
      case L'\\': out += L"\\\\"; break;
      case L'\n': out += L"\\n"; break;
      case L'\r': out += L"\\r"; break;
      case L'\t': out += L"\\t"; break;
      default:
        if (c < 0x20) out += Fmt(L"\\u%04x", static_cast<unsigned>(c));
        else out += c;
    }
  }
  return out + L"\"";
}

std::wstring CheckJson(const Check& c) {
  return L"{\"ok\":" + std::wstring(c.ok ? L"true" : L"false") + L",\"detail\":" + Json(c.detail) + L"}";
}

// ---------------------------------------------------------------- time helpers

std::wstring IsoDate(const SYSTEMTIME& t) { return Fmt(L"%04u-%02u-%02u", t.wYear, t.wMonth, t.wDay); }
std::wstring HhMm(const SYSTEMTIME& t) { return Fmt(L"%02u:%02u", t.wHour, t.wMinute); }

SYSTEMTIME LocalNow() {
  SYSTEMTIME t;
  GetLocalTime(&t);
  return t;
}

ULONGLONG NowFileTime() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

bool LocalFromFileTime(ULONGLONG value, SYSTEMTIME& out) {
  if (value == 0) return false;
  FILETIME ft = {static_cast<DWORD>(value & 0xffffffff), static_cast<DWORD>(value >> 32)};
  SYSTEMTIME utc;
  return FileTimeToSystemTime(&ft, &utc) && SystemTimeToTzSpecificLocalTime(nullptr, &utc, &out);
}

int DaysAgo(ULONGLONG fileTime) {
  if (fileTime == 0 || fileTime > NowFileTime()) return 0;
  return static_cast<int>((NowFileTime() - fileTime) / (10000000ULL * 60 * 60 * 24));
}

std::wstring ShortDate(ULONGLONG fileTime) {
  SYSTEMTIME t;
  if (!LocalFromFileTime(fileTime, t)) return L"?";
  static const wchar_t* months[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                    L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
  return Fmt(L"%u %s %04u", t.wDay, months[(t.wMonth + 11) % 12], t.wYear);
}

std::wstring AgoText(int days) {
  if (days <= 0) return L"today";
  if (days == 1) return L"yesterday";
  return Fmt(L"%d days ago", days);
}

// ---------------------------------------------------------------- files and folders

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR p = nullptr;
  std::wstring result;
  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) result = p;
  if (p) CoTaskMemFree(p);
  return result;
}

std::wstring ExePath() {
  wchar_t buf[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  return std::wstring(buf, n);
}

std::wstring InstallDir() { return KnownFolder(FOLDERID_ProgramFiles) + L"\\" + kFolderName; }
std::wstring DataDir() { return KnownFolder(FOLDERID_ProgramData) + L"\\" + kFolderName; }

std::wstring TestDataDir() {
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  return std::wstring(tmp) + L"OwlRoomCheckTest";
}

void MakeDirs(const std::wstring& path) { SHCreateDirectoryExW(nullptr, path.c_str(), nullptr); }

bool WriteText(const std::wstring& path, const std::wstring& text) {
  const std::string bytes = Utf8(text);
  const std::wstring temp = path + L".tmp";
  HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool ok = WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) != FALSE;
  CloseHandle(f);
  if (!ok) {
    DeleteFileW(temp.c_str());
    return false;
  }
  return MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

std::wstring ReadText(const std::wstring& path) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return L"";
  LARGE_INTEGER size = {};
  std::string bytes;
  if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < 4 * 1024 * 1024) {
    bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) read = 0;
    bytes.resize(read);
  }
  CloseHandle(f);
  return Wide(bytes);
}

std::wstring g_logPath;

void Log(const std::wstring& line) {
  if (g_logPath.empty()) return;
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > 256 * 1024) {
    MoveFileExW(g_logPath.c_str(), (g_logPath + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
  }
  HANDLE f = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  const SYSTEMTIME t = LocalNow();
  const std::string bytes = Utf8(Fmt(L"%s %02u:%02u:%02u  ", IsoDate(t).c_str(), t.wHour, t.wMinute, t.wSecond) + line + L"\r\n");
  DWORD written = 0;
  WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
  CloseHandle(f);
}

void Print(const std::wstring& text) {
  const std::string bytes = Utf8(text + L"\n");
  DWORD written = 0;
  WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
}

// ---------------------------------------------------------------- registry helpers

std::wstring RegString(HKEY root, const wchar_t* path, const wchar_t* name) {
  wchar_t buf[512];
  DWORD size = sizeof(buf);
  if (RegGetValueW(root, path, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return L"";
  return buf;
}

bool RegDword(HKEY root, const wchar_t* path, const wchar_t* name, DWORD& value) {
  DWORD size = sizeof(value);
  return RegGetValueW(root, path, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
}

bool RegKeyExists(HKEY root, const wchar_t* path) {
  HKEY k;
  if (RegOpenKeyExW(root, path, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
  RegCloseKey(k);
  return true;
}

std::vector<std::wstring> SubKeys(HKEY key) {
  std::vector<std::wstring> names;
  wchar_t name[512];
  for (DWORD i = 0;; ++i) {
    DWORD len = static_cast<DWORD>(std::size(name));
    if (RegEnumKeyExW(key, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
    names.emplace_back(name, len);
  }
  return names;
}

// ---------------------------------------------------------------- the checks

// Kit in place: the Meeting Owl / Owl Bar show up as connected devices, with no problem.
Check CheckOwlDevices() {
  Check c;
  HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
  if (set == INVALID_HANDLE_VALUE) {
    c.detail = L"Could not list the PC's devices";
    return c;
  }
  std::set<std::wstring> found, faulty;
  SP_DEVINFO_DATA dev = {sizeof(dev)};
  for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
    wchar_t name[256] = L"";
    if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_FRIENDLYNAME, nullptr, reinterpret_cast<BYTE*>(name), sizeof(name), nullptr) &&
        !SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, nullptr, reinterpret_cast<BYTE*>(name), sizeof(name), nullptr)) {
      continue;
    }
    std::wstring n = name;
    if (!Contains(n, L"owl")) continue;
    // Keep the Owl's own name: "Echo Cancelling Speakerphone (Meeting Owl 4+)" -> "Meeting Owl 4+".
    const size_t open = n.find(L'('), close = n.rfind(L')');
    if (open != std::wstring::npos && close != std::wstring::npos && close > open && Contains(n.substr(open), L"owl")) {
      n = n.substr(open + 1, close - open - 1);
    }
    ULONG status = 0, problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS && (status & DN_HAS_PROBLEM)) faulty.insert(n);
    found.insert(n);
  }
  SetupDiDestroyDeviceInfoList(set);

  if (found.empty()) {
    c.detail = L"No Meeting Owl or Owl Bar connected to this PC";
    return c;
  }
  std::wstring names;
  for (const auto& n : found) names += (names.empty() ? L"" : L", ") + n;
  if (!faulty.empty()) {
    std::wstring bad;
    for (const auto& n : faulty) bad += (bad.empty() ? L"" : L", ") + n;
    c.detail = L"Connected: " + names + L". Windows reports a problem with: " + bad;
    return c;
  }
  c.ok = true;
  c.detail = L"Connected: " + names;
  return c;
}

// The user signed in at the PC (the console session), if any.
Check CheckSignedIn() {
  Check c;
  PWTS_SESSION_INFOW sessions = nullptr;
  DWORD count = 0;
  if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
    for (DWORD i = 0; i < count; ++i) {
      if (sessions[i].State != WTSActive) continue;
      LPWSTR user = nullptr;
      DWORD bytes = 0;
      if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessions[i].SessionId, WTSUserName, &user, &bytes) && user) {
        if (*user) {
          c.ok = true;
          c.detail = std::wstring(L"Signed in as ") + user;
        }
        WTSFreeMemory(user);
      }
      if (c.ok) break;
    }
    WTSFreeMemory(sessions);
  }
  if (!c.ok) c.detail = L"Nobody is signed in";
  return c;
}

Check CheckPendingRestart() {
  Check c;
  std::vector<std::wstring> why;
  if (RegKeyExists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\RebootPending")) {
    why.push_back(L"Windows component servicing");
  }
  if (RegKeyExists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Auto Update\\RebootRequired")) {
    why.push_back(L"Windows Update");
  }
  if (why.empty()) {
    c.ok = true;
    c.detail = L"No restart waiting";
  } else {
    c.detail = L"Restart waiting for ";
    for (size_t i = 0; i < why.size(); ++i) c.detail += (i ? L" and " : L"") + why[i];
  }
  return c;
}

// Power-off locked: the PC never sleeps or hibernates, and the power button does nothing
// or the Start menu's shut-down option is hidden.
Check CheckPowerLocked() {
  Check c;
  GUID* scheme = nullptr;
  DWORD sleep = 1, hibernate = 1, button = 1;
  if (PowerGetActiveScheme(nullptr, &scheme) == ERROR_SUCCESS && scheme) {
    PowerReadACValueIndex(nullptr, scheme, &kSleepSubgroup, &kStandbyTimeout, &sleep);
    PowerReadACValueIndex(nullptr, scheme, &kSleepSubgroup, &kHibernateTimeout, &hibernate);
    PowerReadACValueIndex(nullptr, scheme, &kButtonSubgroup, &kPowerButtonAction, &button);
    LocalFree(scheme);
  } else {
    c.detail = L"Could not read the power plan";
    return c;
  }
  DWORD noClose = 0;
  RegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoClose", noClose);

  std::vector<std::wstring> problems;
  if (sleep != 0) problems.push_back(Fmt(L"sleeps after %lu min", sleep / 60));
  if (hibernate != 0) problems.push_back(Fmt(L"hibernates after %lu min", hibernate / 60));
  if (button != 0 && noClose == 0) problems.push_back(L"power button and Start menu can shut it down");
  if (problems.empty()) {
    c.ok = true;
    c.detail = std::wstring(L"Never sleeps; ") + (button == 0 ? L"power button does nothing" : L"shut down hidden from Start");
  } else {
    c.detail = L"Not locked on: ";
    for (size_t i = 0; i < problems.size(); ++i) c.detail += (i ? L", " : L"") + problems[i];
  }
  return c;
}

// Windows up to date: the last successful update install, from Windows Update history.
Check CheckWindowsUpdates() {
  Check c;
  const std::wstring nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
  DWORD ubr = 0;
  RegDword(HKEY_LOCAL_MACHINE, nt.c_str(), L"UBR", ubr);
  const std::wstring build = RegString(HKEY_LOCAL_MACHINE, nt.c_str(), L"DisplayVersion") + L" build " +
                             RegString(HKEY_LOCAL_MACHINE, nt.c_str(), L"CurrentBuild") + Fmt(L".%lu", ubr);

  ULONGLONG lastInstall = 0;
  ComPtr<IUpdateSession> session;
  ComPtr<IUpdateSearcher> searcher;
  LONG total = 0;
  if (SUCCEEDED(CoCreateInstance(__uuidof(UpdateSession), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&session))) &&
      SUCCEEDED(session->CreateUpdateSearcher(&searcher)) && SUCCEEDED(searcher->GetTotalHistoryCount(&total)) && total > 0) {
    ComPtr<IUpdateHistoryEntryCollection> history;
    if (SUCCEEDED(searcher->QueryHistory(0, std::min<LONG>(total, 60), &history))) {
      LONG n = 0;
      history->get_Count(&n);
      for (LONG i = 0; i < n; ++i) {
        ComPtr<IUpdateHistoryEntry> e;
        if (FAILED(history->get_Item(i, &e))) continue;
        UpdateOperation op;
        OperationResultCode rc;
        DATE when = 0;
        if (FAILED(e->get_Operation(&op)) || op != uoInstallation) continue;
        if (FAILED(e->get_ResultCode(&rc)) || (rc != orcSucceeded && rc != orcSucceededWithErrors)) continue;
        if (FAILED(e->get_Date(&when))) continue;
        SYSTEMTIME st;
        FILETIME ft;
        if (VariantTimeToSystemTime(when, &st) && SystemTimeToFileTime(&st, &ft)) {
          const ULONGLONG v = (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
          lastInstall = std::max(lastInstall, v);
        }
      }
    }
  }
  if (lastInstall == 0) {
    c.detail = L"Windows " + build + L"; no successful update found in the history";
    return c;
  }
  const int days = DaysAgo(lastInstall);
  c.ok = days <= 40;
  c.detail = L"Windows " + build + L"; last update installed " + ShortDate(lastInstall) + L" (" + AgoText(days) + L")";
  return c;
}

std::wstring FileVersion(const std::wstring& path) {
  DWORD handle = 0;
  const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
  if (!size) return L"";
  std::vector<BYTE> data(size);
  VS_FIXEDFILEINFO* info = nullptr;
  UINT len = 0;
  if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) {
    return L"";
  }
  return Fmt(L"%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
             HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
}

// Teams up to date: the installed Teams version and when it was last updated.
Check CheckTeams() {
  Check c;
  std::wstring version;
  ULONGLONG updated = 0;
  // New Teams is a Windows app: one folder per installed version.
  WIN32_FIND_DATAW fd;
  const std::wstring apps = KnownFolder(FOLDERID_ProgramFiles) + L"\\WindowsApps\\";
  HANDLE h = FindFirstFileW((apps + L"MSTeams_*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
      const ULONGLONG made = (static_cast<ULONGLONG>(fd.ftCreationTime.dwHighDateTime) << 32) | fd.ftCreationTime.dwLowDateTime;
      if (made > updated) {
        updated = made;
        std::wstring n = fd.cFileName;  // MSTeams_25290.205.4069.4894_x64__8wekyb3d8bbwe
        const size_t a = n.find(L'_'), b = n.find(L'_', a + 1);
        version = a != std::wstring::npos && b != std::wstring::npos ? n.substr(a + 1, b - a - 1) : n;
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  // The WindowsApps folder is closed to normal users (it is open to the system account the
  // check runs as), so also look in the list of app packages installed for all users.
  if (version.empty()) {
    HKEY store;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Appx\\AppxAllUserStore\\Applications",
                      0, KEY_READ, &store) == ERROR_SUCCESS) {
      wchar_t name[256];
      for (DWORD i = 0;; ++i) {
        DWORD len = static_cast<DWORD>(std::size(name));
        FILETIME written = {};
        if (RegEnumKeyExW(store, i, name, &len, nullptr, nullptr, nullptr, &written) != ERROR_SUCCESS) break;
        const std::wstring n(name, len);
        if (n.rfind(L"MSTeams_", 0) != 0) continue;
        const ULONGLONG made = (static_cast<ULONGLONG>(written.dwHighDateTime) << 32) | written.dwLowDateTime;
        if (made > updated || version.empty()) {
          updated = made;
          const size_t a = n.find(L'_'), b = n.find(L'_', a + 1);
          version = b != std::wstring::npos ? n.substr(a + 1, b - a - 1) : n;
        }
      }
      RegCloseKey(store);
    }
  }
  // Classic Teams, installed for each user.
  if (version.empty()) {
    const std::wstring users = KnownFolder(FOLDERID_UserProfiles);
    h = FindFirstFileW((users + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        const std::wstring exe = users + L"\\" + fd.cFileName + L"\\AppData\\Local\\Microsoft\\Teams\\current\\Teams.exe";
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(exe.c_str(), GetFileExInfoStandard, &a)) continue;
        const ULONGLONG made = (static_cast<ULONGLONG>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
        if (made > updated) {
          updated = made;
          version = L"classic " + FileVersion(exe);
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  if (version.empty()) {
    c.detail = L"Teams not found on this PC";
    return c;
  }
  const int days = DaysAgo(updated);
  c.ok = days <= 45;
  c.detail = L"Teams " + version + L", updated " + ShortDate(updated) + L" (" + AgoText(days) + L")";
  return c;
}

// TeamViewer: its service is running and it has an ID, so a session can be started.
Check CheckTeamViewer() {
  Check c;
  bool running = false, installed = false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (scm) {
    SC_HANDLE svc = OpenServiceW(scm, L"TeamViewer", SERVICE_QUERY_STATUS);
    if (svc) {
      installed = true;
      SERVICE_STATUS s;
      running = QueryServiceStatus(svc, &s) && s.dwCurrentState == SERVICE_RUNNING;
      CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
  }
  DWORD id = 0;
  if (!RegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\TeamViewer", L"ClientID", id)) {
    RegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\TeamViewer", L"ClientID", id);
  }
  if (!installed) {
    c.detail = L"TeamViewer is not installed";
  } else if (!running) {
    c.detail = L"TeamViewer is installed but its service is not running";
  } else {
    c.ok = true;
    c.detail = id ? Fmt(L"TeamViewer running, ID %lu", id) : std::wstring(L"TeamViewer running");
  }
  return c;
}

Check CheckDisk() {
  Check c;
  ULARGE_INTEGER freeBytes, total;
  if (!GetDiskFreeSpaceExW(L"C:\\", &freeBytes, &total, nullptr)) {
    c.detail = L"Could not read drive C:";
    return c;
  }
  const double gbFree = static_cast<double>(freeBytes.QuadPart) / (1024.0 * 1024 * 1024);
  const double gbTotal = static_cast<double>(total.QuadPart) / (1024.0 * 1024 * 1024);
  c.ok = gbFree >= 10.0;
  c.detail = Fmt(L"C: %.0f GB free of %.0f GB", gbFree, gbTotal);
  return c;
}

// ---------------------------------------------------------------- was the Owl used today?

// Windows records, for each app, when it last started and stopped using the camera
// (Settings > Privacy > Camera). Each start today is one use of the room's camera.
struct Use {
  std::wstring app;
  ULONGLONG start = 0, stop = 0;
};

std::wstring AppName(const std::wstring& key) {
  std::wstring n = key;
  const size_t hash = n.rfind(L'#');
  if (hash != std::wstring::npos) n = n.substr(hash + 1);  // C:#Program Files#Zoom#bin#Zoom.exe
  if (Contains(n, L"teams")) return L"Teams";
  if (Contains(n, L"zoom")) return L"Zoom";
  if (Contains(n, L"WindowsCamera")) return L"Camera app";
  if (Contains(n, L"msedge") || Contains(n, L"chrome")) return L"Web browser";
  const size_t under = n.find(L'_');
  if (under != std::wstring::npos) n = n.substr(0, under);
  if (Lower(n).size() > 4 && Lower(n).substr(n.size() - 4) == L".exe") n = n.substr(0, n.size() - 4);
  const size_t dot = n.rfind(L'.');
  if (dot != std::wstring::npos && dot + 1 < n.size()) n = n.substr(dot + 1);
  return n;
}

void ReadUses(HKEY store, std::vector<Use>& out) {
  for (const std::wstring& sub : SubKeys(store)) {
    HKEY k;
    if (RegOpenKeyExW(store, sub.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
    if (sub == L"NonPackaged") {
      ReadUses(k, out);
    } else {
      ULONGLONG start = 0, stop = 0;
      DWORD size = sizeof(start);
      RegGetValueW(k, nullptr, L"LastUsedTimeStart", RRF_RT_REG_QWORD, nullptr, &start, &size);
      size = sizeof(stop);
      RegGetValueW(k, nullptr, L"LastUsedTimeStop", RRF_RT_REG_QWORD, nullptr, &stop, &size);
      if (start) out.push_back({AppName(sub), start, stop});
    }
    RegCloseKey(k);
  }
}

// Camera and microphone (an audio-only call still uses the Owl's microphone).
std::vector<Use> CameraUsesToday(const std::wstring& today) {
  std::vector<Use> all;
  for (const wchar_t* kind : {L"webcam", L"microphone"}) {
    const std::wstring path =
        std::wstring(L"\\Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\") + kind;
    // Each signed-in user's record (the task runs as the system, so it sees them all).
    HKEY users;
    if (RegOpenKeyExW(HKEY_USERS, nullptr, 0, KEY_READ, &users) == ERROR_SUCCESS) {
      for (const std::wstring& sid : SubKeys(users)) {
        if (sid.rfind(L"S-1-5-21-", 0) != 0 || Contains(sid, L"_Classes")) continue;
        HKEY store;
        if (RegOpenKeyExW(HKEY_USERS, (sid + path).c_str(), 0, KEY_READ, &store) == ERROR_SUCCESS) {
          ReadUses(store, all);
          RegCloseKey(store);
        }
      }
      RegCloseKey(users);
    }
    HKEY machine;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, (L"SOFTWARE" + path.substr(9)).c_str(), 0, KEY_READ, &machine) == ERROR_SUCCESS) {
      ReadUses(machine, all);
      RegCloseKey(machine);
    }
  }
  std::vector<Use> today_;
  for (const Use& u : all) {
    SYSTEMTIME t;
    if (LocalFromFileTime(u.start, t) && IsoDate(t) == today) today_.push_back(u);
  }
  return today_;
}

// ---------------------------------------------------------------- the day's record

// Kept between checks (and restarts) in days\<date>.state, so uses earlier in the
// day are not forgotten when an app uses the camera again.
struct DayState {
  std::set<std::wstring> boots;                                  // HH:MM the PC started
  std::map<std::pair<std::wstring, ULONGLONG>, ULONGLONG> uses;  // (app, start) -> stop
  std::vector<std::pair<std::wstring, std::wstring>> events;     // (HH:MM, "Signed out") in order
};

DayState LoadDay(const std::wstring& path) {
  DayState d;
  const std::wstring text = ReadText(path);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find(L'\n', pos);
    if (end == std::wstring::npos) end = text.size();
    const std::wstring line = text.substr(pos, end - pos);
    pos = end + 1;
    if (line.rfind(L"boot\t", 0) == 0) {
      d.boots.insert(line.substr(5));
    } else if (line.rfind(L"event\t", 0) == 0) {
      const size_t a = line.find(L'\t', 6);
      if (a != std::wstring::npos && d.events.size() < 200) d.events.push_back({line.substr(6, a - 6), line.substr(a + 1)});
    } else if (line.rfind(L"use\t", 0) == 0) {
      const size_t a = line.find(L'\t', 4), b = line.find(L'\t', a + 1);
      if (a == std::wstring::npos || b == std::wstring::npos) continue;
      d.uses[{line.substr(4, a - 4), _wcstoui64(line.substr(a + 1, b - a - 1).c_str(), nullptr, 10)}] =
          _wcstoui64(line.substr(b + 1).c_str(), nullptr, 10);
    }
  }
  return d;
}

void SaveDay(const std::wstring& path, const DayState& d) {
  std::wstring text;
  for (const auto& b : d.boots) text += L"boot\t" + b + L"\n";
  for (const auto& u : d.uses) text += Fmt(L"use\t%s\t%llu\t%llu\n", u.first.first.c_str(), u.first.second, u.second);
  for (const auto& e : d.events) text += L"event\t" + e.first + L"\t" + e.second + L"\n";
  WriteText(path, text);
}

// Notes something that happened today (e.g. "Signed out"), with the time, for the report.
void AddDayEvent(const std::wstring& dataDir, const std::wstring& what) {
  const SYSTEMTIME now = LocalNow();
  const std::wstring path = dataDir + L"\\days\\" + IsoDate(now) + L".state";
  DayState d = LoadDay(path);
  d.events.push_back({HhMm(now), what});
  SaveDay(path, d);
}

std::wstring PcName() {
  wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD n = static_cast<DWORD>(std::size(name));
  GetComputerNameW(name, &n);
  return std::wstring(name, n);
}

// Checks the PC now and returns the day's report (JSON), updating the day's state.
std::wstring g_asOf;  // test only (--once --as-of <date>): report on an earlier day

std::wstring BuildReport(const Config& cfg, const std::wstring& dataDir) {
  const SYSTEMTIME now = LocalNow();
  const std::wstring today = g_asOf.empty() ? IsoDate(now) : g_asOf;
  const std::wstring dayPath = dataDir + L"\\days\\" + today + L".state";
  DayState day = LoadDay(dayPath);

  // When the PC started, if that was today.
  const ULONGLONG bootFt = NowFileTime() - GetTickCount64() * 10000ULL;
  SYSTEMTIME boot;
  if (LocalFromFileTime(bootFt, boot) && IsoDate(boot) == today) day.boots.insert(HhMm(boot));

  for (const Use& u : CameraUsesToday(today)) {
    auto& stop = day.uses[{u.app, u.start}];
    stop = std::max(stop, u.stop);
    if (u.stop == 0) stop = 0;  // still in use
  }
  SaveDay(dayPath, day);

  const Check kit = CheckOwlDevices(), signedIn = CheckSignedIn(), restart = CheckPendingRestart(),
              power = CheckPowerLocked(), windows = CheckWindowsUpdates(), teams = CheckTeams(),
              teamviewer = CheckTeamViewer(), disk = CheckDisk();

  // Join camera and microphone uses that overlap (or are within 5 minutes) into sessions.
  struct Session {
    ULONGLONG start, stop;
    bool open;
    std::set<std::wstring> apps;
  };
  std::vector<Session> sessions;
  {
    std::vector<std::pair<ULONGLONG, std::pair<ULONGLONG, std::wstring>>> list;
    for (const auto& u : day.uses) list.push_back({u.first.second, {u.second, u.first.first}});
    std::sort(list.begin(), list.end());
    const ULONGLONG gap = 5ULL * 60 * 10000000ULL;
    for (const auto& item : list) {
      const ULONGLONG start = item.first, stop = item.second.first;
      const bool open = stop == 0 || stop < start;
      if (!sessions.empty() && (sessions.back().open || start <= sessions.back().stop + gap)) {
        Session& s = sessions.back();
        s.open = s.open || open;
        if (!open) s.stop = std::max(s.stop, stop);
        s.apps.insert(item.second.second);
      } else {
        sessions.push_back({start, open ? start : stop, open, {item.second.second}});
      }
    }
  }
  std::wstring uses, appsUsed;
  std::set<std::wstring> apps;
  int count = 0;
  for (const Session& se : sessions) {
    SYSTEMTIME s, e;
    LocalFromFileTime(se.start, s);
    const std::wstring end = se.open ? L"" : (LocalFromFileTime(se.stop, e) ? HhMm(e) : L"");
    std::wstring names;
    for (const auto& a : se.apps) names += (names.empty() ? L"" : L", ") + a;
    uses += std::wstring(count ? L"," : L"") + L"{\"app\":" + Json(names) + L",\"start\":" + Json(HhMm(s)) +
            L",\"end\":" + Json(end) + L",\"inUse\":" + (se.open ? L"true" : L"false") + L"}";
    apps.insert(se.apps.begin(), se.apps.end());
    ++count;
  }
  for (const auto& a : apps) appsUsed += (appsUsed.empty() ? L"" : L", ") + a;
  std::wstring boots;
  for (const auto& b : day.boots) boots += std::wstring(boots.empty() ? L"" : L",") + Json(b);
  std::wstring events;
  for (const auto& e : day.events) {
    events += std::wstring(events.empty() ? L"" : L",") + L"{\"time\":" + Json(e.first) + L",\"what\":" + Json(e.second) + L"}";
  }

  std::wstring j = L"{\"v\":1,\"agent\":" + Json(AgentVersion()) + L",\"pc\":" + Json(PcName()) + L",\"room\":" + Json(cfg.room) +
                   L",\"date\":" + Json(today) + L",\"time\":" + Json(HhMm(now)) + L",\"boots\":[" + boots + L"],\"events\":[" + events + L"]" +
                   L",\"checks\":{" +
                   L"\"kit\":" + CheckJson(kit) + L",\"signedIn\":" + CheckJson(signedIn) +
                   L",\"restart\":" + CheckJson(restart) + L",\"power\":" + CheckJson(power) +
                   L",\"windows\":" + CheckJson(windows) + L",\"teams\":" + CheckJson(teams) +
                   L",\"teamviewer\":" + CheckJson(teamviewer) + L",\"disk\":" + CheckJson(disk) + L"}" +
                   L",\"usage\":{\"used\":" + (count ? L"true" : L"false") + L",\"apps\":" + Json(appsUsed) +
                   L",\"sessions\":[" + uses + L"]}}";
  WriteText(dataDir + L"\\days\\" + today + L".json", j);
  return j;
}

// ---------------------------------------------------------------- version and fingerprint

// The version in this program's own details (src/agent/room_check.rc).
std::wstring AgentVersion() {
  const std::wstring v = FileVersion(ExePath());
  return v.empty() ? L"0.0.0.0" : v;
}

std::vector<BYTE> Sha256(const void* data, size_t size) {
  std::vector<BYTE> hash(32);
  if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(data)),
                                 static_cast<ULONG>(size), hash.data(), 32))) {
    hash.clear();
  }
  return hash;
}

// A fingerprint of this program's file, so Owl Manager can tell whether it has a different one.
std::wstring AgentHash() {
  static std::wstring cached;  // the file doesn't change while this copy runs
  if (!cached.empty()) return cached;
  HANDLE f = CreateFileW(ExePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return L"";
  LARGE_INTEGER size = {};
  std::string bytes;
  if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < 64 * 1024 * 1024) {
    bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) read = 0;
    bytes.resize(read);
  }
  CloseHandle(f);
  std::wstring hex;
  for (BYTE b : Sha256(bytes.data(), bytes.size())) hex += Fmt(L"%02x", b);
  cached = hex;
  return hex;
}

// ---------------------------------------------------------------- checks on request
// "Check now" in Owl Manager: it queues the checks you asked for, this PC picks them up
// when it next checks in (every 30 seconds), runs them and sends just those results.

std::wstring RunChecksJson(const Config& cfg, const std::string& list) {
  std::wstring out;
  auto add = [&](const wchar_t* name, const Check& c) {
    out += std::wstring(out.empty() ? L"" : L",") + Json(name) + L":" + CheckJson(c);
  };
  std::set<std::string> want;
  size_t pos = 0;
  while (pos <= list.size()) {
    size_t comma = list.find(',', pos);
    if (comma == std::string::npos) comma = list.size();
    want.insert(list.substr(pos, comma - pos));
    pos = comma + 1;
  }
  const bool all = want.count("all") > 0;
  if (all || want.count("kit")) add(L"kit", CheckOwlDevices());
  if (all || want.count("signedIn")) add(L"signedIn", CheckSignedIn());
  if (all || want.count("restart")) add(L"restart", CheckPendingRestart());
  if (all || want.count("power")) add(L"power", CheckPowerLocked());
  if (all || want.count("windows")) add(L"windows", CheckWindowsUpdates());
  if (all || want.count("teams")) add(L"teams", CheckTeams());
  if (all || want.count("teamviewer")) add(L"teamviewer", CheckTeamViewer());
  if (all || want.count("disk")) add(L"disk", CheckDisk());
  const SYSTEMTIME now = LocalNow();
  return L"{\"v\":1,\"agent\":" + Json(AgentVersion()) + L",\"pc\":" + Json(PcName()) + L",\"room\":" + Json(cfg.room) +
         L",\"date\":" + Json(IsoDate(now)) + Fmt(L",\"time\":\"%02u:%02u:%02u\"", now.wHour, now.wMinute, now.wSecond) +
         L",\"checks\":{" + out + L"}}";
}

// ---------------------------------------------------------------- sending to Owl Manager

// Connects to Owl Manager, sends one message and reads the whole answer (up to maxReply bytes).
bool Exchange(const Config& cfg, const std::string& message, std::string& reply, std::wstring& error, size_t maxReply) {
  ADDRINFOW hints = {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  ADDRINFOW* list = nullptr;
  if (GetAddrInfoW(cfg.manager.c_str(), std::to_wstring(cfg.port).c_str(), &hints, &list) != 0 || !list) {
    error = L"Could not find " + cfg.manager + L" on the network";
    return false;
  }
  bool sent = false;
  error = L"Could not connect to " + cfg.manager + Fmt(L" on port %d (is Owl Manager open?)", cfg.port);
  for (ADDRINFOW* a = list; a && !sent; a = a->ai_next) {
    SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (s == INVALID_SOCKET) continue;
    // Connect with a 5-second limit.
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    connect(s, a->ai_addr, static_cast<int>(a->ai_addrlen));
    fd_set w;
    FD_ZERO(&w);
    FD_SET(s, &w);
    timeval tv = {5, 0};
    int soError = 1, len = sizeof(soError);
    if (select(0, nullptr, &w, nullptr, &tv) == 1 &&
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &len) == 0 && soError == 0) {
      nonBlocking = 0;
      ioctlsocket(s, FIONBIO, &nonBlocking);
      DWORD timeout = 10000;
      setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
      setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
      size_t off = 0;
      while (off < message.size()) {
        const int n = send(s, message.data() + off, static_cast<int>(message.size() - off), 0);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
      }
      if (off == message.size()) {
        shutdown(s, SD_SEND);
        reply.clear();
        std::vector<char> buf(64 * 1024);
        int n;
        bool tooBig = false;
        while ((n = recv(s, buf.data(), static_cast<int>(buf.size()), 0)) > 0) {
          reply.append(buf.data(), static_cast<size_t>(n));
          if (reply.size() > maxReply) { tooBig = true; break; }
        }
        if (tooBig) {
          error = L"Owl Manager's answer was too large";
        } else if (reply.rfind("OK", 0) == 0) {
          sent = true;
        } else {
          error = L"Owl Manager refused: " + Wide(reply.substr(0, 200));
        }
      }
    }
    closesocket(s);
  }
  FreeAddrInfoW(list);
  return sent;
}

// The value of "name: value" in a reply's header block.
std::string HeaderValue(const std::string& reply, const std::string& name) {
  const size_t end = reply.find("\n\n");
  const std::string head = "\n" + reply.substr(0, end == std::string::npos ? reply.size() : end) + "\n";
  const size_t at = head.find("\n" + name + ": ");
  if (at == std::string::npos) return "";
  const size_t from = at + name.size() + 3;
  return head.substr(from, head.find('\n', from) - from);
}

// Sends one day's report. Protocol (text): a header block, a blank line, then the JSON.
// Owl Manager answers "OK" once it has saved it, and "update: yes" if it has a newer
// version of this program for the room PC.
bool SendReport(const Config& cfg, const std::wstring& date, const std::wstring& json, std::wstring& error,
                bool* updateWaiting = nullptr) {
  const std::string body = Utf8(json);
  const std::string message = "NYMR-OWL-CHECK 1\nkey: " + Utf8(cfg.key) + "\npc: " + Utf8(PcName()) +
                              "\nagent: " + Utf8(AgentVersion()) + "\nhash: " + Utf8(AgentHash()) +
                              "\ndate: " + Utf8(date) + "\nlength: " + std::to_string(body.size()) + "\n\n" + body;
  std::string reply;
  if (!Exchange(cfg, message, reply, error, 4096)) return false;
  if (updateWaiting) *updateWaiting = HeaderValue(reply, "update") == "yes";
  return true;
}

// The short check-in every 30 seconds: "anything for me?" Owl Manager may answer with
// checks to run now ("run: kit,power") and whether an update is waiting.
bool Poll(const Config& cfg, std::string& run, bool& updateWaiting) {
  const std::string message = "NYMR-OWL-POLL 1\nkey: " + Utf8(cfg.key) + "\npc: " + Utf8(PcName()) +
                              "\nagent: " + Utf8(AgentVersion()) + "\nhash: " + Utf8(AgentHash()) + "\n\n";
  std::string reply;
  std::wstring error;
  if (!Exchange(cfg, message, reply, error, 4096)) return false;
  run = HeaderValue(reply, "run");
  updateWaiting = HeaderValue(reply, "update") == "yes";
  return true;
}

bool SendResult(const Config& cfg, const std::wstring& json) {
  const std::string body = Utf8(json);
  const std::string message = "NYMR-OWL-RESULT 1\nkey: " + Utf8(cfg.key) + "\npc: " + Utf8(PcName()) +
                              "\nlength: " + std::to_string(body.size()) + "\n\n" + body;
  std::string reply;
  std::wstring error;
  return Exchange(cfg, message, reply, error, 4096);
}

// ---------------------------------------------------------------- updates
// Owl Manager keeps the newest OwlRoomCheck.exe. It signs it with a private key that
// only it holds (ECDSA P-256); the matching public key is in this PC's settings from the
// install. An update is only used if its signature checks out, so nobody else on the
// network can send this PC a program to run.

std::vector<BYTE> FromHex(const std::string& hex) {
  std::vector<BYTE> out;
  if (hex.size() % 2) return out;
  for (size_t i = 0; i < hex.size(); i += 2) {
    const int v = std::stoi(hex.substr(i, 2), nullptr, 16);
    out.push_back(static_cast<BYTE>(v));
  }
  return out;
}

bool IsHex(const std::string& s) {
  return !s.empty() && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

bool VerifySignature(const std::wstring& publicKeyHex, const std::string& data, const std::string& signatureHex) {
  const std::string pk = Utf8(publicKeyHex);
  if (!IsHex(pk) || !IsHex(signatureHex)) return false;
  const std::vector<BYTE> blob = FromHex(pk), sig = FromHex(signatureHex);
  if (blob.size() != sizeof(BCRYPT_ECCKEY_BLOB) + 64 || sig.size() != 64) return false;
  const std::vector<BYTE> hash = Sha256(data.data(), data.size());
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_KEY_HANDLE key = nullptr;
  bool ok = false;
  if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)) &&
      BCRYPT_SUCCESS(BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, const_cast<BYTE*>(blob.data()),
                                         static_cast<ULONG>(blob.size()), 0))) {
    ok = BCRYPT_SUCCESS(BCryptVerifySignature(key, nullptr, const_cast<BYTE*>(hash.data()), static_cast<ULONG>(hash.size()),
                                              const_cast<BYTE*>(sig.data()), static_cast<ULONG>(sig.size()), 0));
  }
  if (key) BCryptDestroyKey(key);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  return ok;
}

// Fetches the newest OwlRoomCheck.exe from Owl Manager and checks its signature.
bool DownloadUpdate(const Config& cfg, std::string& exe, std::wstring& version, std::wstring& error) {
  if (cfg.pubkey.empty()) {
    error = L"No update key in the settings: reinstall with new files from Set up room PCs";
    return false;
  }
  const std::string message = "NYMR-OWL-UPDATE 1\nkey: " + Utf8(cfg.key) + "\npc: " + Utf8(PcName()) + "\n\n";
  std::string reply;
  if (!Exchange(cfg, message, reply, error, 32 * 1024 * 1024)) return false;
  const size_t end = reply.find("\n\n");
  const size_t length = strtoul(HeaderValue(reply, "length").c_str(), nullptr, 10);
  if (end == std::string::npos || length == 0 || reply.size() != end + 2 + length) {
    error = L"The update did not arrive whole";
    return false;
  }
  exe = reply.substr(end + 2);
  version = Wide(HeaderValue(reply, "version"));
  if (exe.size() < 2 || exe[0] != 'M' || exe[1] != 'Z') {
    error = L"The update is not a Windows program";
    return false;
  }
  if (!VerifySignature(cfg.pubkey, exe, HeaderValue(reply, "signature"))) {
    error = L"The update's signature is wrong, so it was not used";
    return false;
  }
  return true;
}

HRESULT TaskFolder(Microsoft::WRL::ComPtr<ITaskFolder>& folder);

// Swaps the new program in and asks Task Scheduler to start it once this one exits
// (the task queues new runs). Only for the installed copy, running as the system.
bool ApplyUpdate(const std::string& exe, const std::wstring& version) {
  const std::wstring dir = InstallDir(), current = dir + L"\\OwlRoomCheck.exe";
  if (_wcsicmp(ExePath().c_str(), current.c_str()) != 0) return false;
  const std::wstring fresh = dir + L"\\OwlRoomCheck.new.exe", old = dir + L"\\OwlRoomCheck.old.exe";
  HANDLE f = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool wrote = WriteFile(f, exe.data(), static_cast<DWORD>(exe.size()), &written, nullptr) && written == exe.size();
  CloseHandle(f);
  if (!wrote) {
    DeleteFileW(fresh.c_str());
    return false;
  }
  DeleteFileW(old.c_str());
  if (!MoveFileExW(current.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {  // a running program can be renamed
    DeleteFileW(fresh.c_str());
    return false;
  }
  if (!MoveFileExW(fresh.c_str(), current.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    MoveFileExW(old.c_str(), current.c_str(), MOVEFILE_REPLACE_EXISTING);  // put the old one back
    return false;
  }
  Microsoft::WRL::ComPtr<ITaskFolder> folder;
  Microsoft::WRL::ComPtr<IRegisteredTask> task;
  BSTR name = SysAllocString(kTaskName);
  bool queued = false;
  if (SUCCEEDED(TaskFolder(folder)) && SUCCEEDED(folder->GetTask(name, &task)) && task) {
    VARIANT empty;
    VariantInit(&empty);
    Microsoft::WRL::ComPtr<IRunningTask> running;
    queued = SUCCEEDED(task->Run(empty, &running));
  }
  SysFreeString(name);
  if (!queued) {
    // Fallback: start the new copy directly, so the room PC is never left unchecked.
    std::wstring cmd = L"\"" + current + L"\" --run";
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(current.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(),
                        &si, &pi)) {
      // Couldn't start it: put the old copy back and keep running this one.
      MoveFileExW(current.c_str(), fresh.c_str(), MOVEFILE_REPLACE_EXISTING);
      MoveFileExW(old.c_str(), current.c_str(), MOVEFILE_REPLACE_EXISTING);
      DeleteFileW(fresh.c_str());
      return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  Log(L"Updated to version " + version + L"; restarting");
  return true;
}

// Sends today's report and any earlier days that never got through.
bool SendPending(const Config& cfg, const std::wstring& dataDir, const std::wstring& today, bool& updateWaiting) {
  bool allSent = true;
  updateWaiting = false;
  const std::wstring days = dataDir + L"\\days\\";
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((days + L"*.json").c_str(), &fd);
  std::vector<std::wstring> dates;
  if (h != INVALID_HANDLE_VALUE) {
    do {
      std::wstring n = fd.cFileName;
      if (n.size() == 15) dates.push_back(n.substr(0, 10));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  std::sort(dates.begin(), dates.end());
  for (const std::wstring& date : dates) {
    const std::wstring json = ReadText(days + date + L".json");
    std::wstring error;
    bool update = false;
    if (SendReport(cfg, date, json, error, &update)) {
      updateWaiting = updateWaiting || update;
      Log(L"Sent " + date + L" to " + cfg.manager);
      if (date != today) {
        DeleteFileW((days + date + L".json").c_str());
        DeleteFileW((days + date + L".state").c_str());
      }
    } else {
      Log(L"Not sent (" + date + L"): " + error);
      allSent = false;
      break;  // the manager isn't reachable; try again later
    }
  }
  // Give up on days more than two weeks old, so the folder never grows.
  SYSTEMTIME cutoff = LocalNow();
  FILETIME ft;
  SystemTimeToFileTime(&cutoff, &ft);
  ULARGE_INTEGER u = {{ft.dwLowDateTime, ft.dwHighDateTime}};
  u.QuadPart -= 14ULL * 24 * 60 * 60 * 10000000ULL;
  ft = {u.LowPart, u.HighPart};
  FileTimeToSystemTime(&ft, &cutoff);
  for (const std::wstring& date : dates) {
    if (date < IsoDate(cutoff)) {
      DeleteFileW((days + date + L".json").c_str());
      DeleteFileW((days + date + L".state").c_str());
    }
  }
  return allSent;
}

// ---------------------------------------------------------------- configuration

std::wstring ConfigPath() { return DataDir() + L"\\config.ini"; }

bool LoadConfig(Config& cfg) {
  const std::wstring path = ConfigPath();
  wchar_t buf[512];
  GetPrivateProfileStringW(L"OwlManager", L"manager", L"", buf, 512, path.c_str());
  cfg.manager = buf;
  GetPrivateProfileStringW(L"OwlManager", L"key", L"", buf, 512, path.c_str());
  cfg.key = buf;
  GetPrivateProfileStringW(L"OwlManager", L"room", L"", buf, 512, path.c_str());
  cfg.room = buf;
  GetPrivateProfileStringW(L"OwlManager", L"updatekey", L"", buf, 512, path.c_str());
  cfg.pubkey = buf;
  cfg.port = static_cast<int>(GetPrivateProfileIntW(L"OwlManager", L"port", kDefaultPort, path.c_str()));
  return !cfg.manager.empty() && !cfg.key.empty();
}

bool SaveConfig(const Config& cfg) {
  const std::wstring path = ConfigPath();
  // Start the file as UTF-16 so room names with any characters are kept.
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  const wchar_t header[] = L"\xFEFF; NYMR Owl Room Check: where to send this PC's check results.\r\n";
  DWORD written = 0;
  WriteFile(f, header, static_cast<DWORD>(wcslen(header) * sizeof(wchar_t)), &written, nullptr);
  CloseHandle(f);
  return WritePrivateProfileStringW(L"OwlManager", L"manager", cfg.manager.c_str(), path.c_str()) &&
         WritePrivateProfileStringW(L"OwlManager", L"port", std::to_wstring(cfg.port).c_str(), path.c_str()) &&
         WritePrivateProfileStringW(L"OwlManager", L"key", cfg.key.c_str(), path.c_str()) &&
         WritePrivateProfileStringW(L"OwlManager", L"room", cfg.room.c_str(), path.c_str()) &&
         WritePrivateProfileStringW(L"OwlManager", L"updatekey", cfg.pubkey.c_str(), path.c_str());
}

// Only the system account (which the check runs as) and administrators can open the
// settings and results folder: staff accounts can't read the key or change the settings.
bool LockDataFolder(const std::wstring& dir) {
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd,
                                                            nullptr)) {
    return false;
  }
  BOOL present = FALSE, defaulted = FALSE;
  PACL dacl = nullptr;
  bool ok = GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present &&
            SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.c_str()), SE_FILE_OBJECT,
                                  DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                  dacl, nullptr) == ERROR_SUCCESS;
  LocalFree(sd);
  return ok;
}

// ---------------------------------------------------------------- scheduled task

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

// Runs as the system at start-up (after a minute, so the network is up), keeps going
// all day, and restarts itself if it ever stops. forCurrentUser makes a harmless test
// version that runs as you, at sign-in, and is removed straight away.
std::wstring TaskXml(const std::wstring& exe, bool forCurrentUser) {
  const std::wstring trigger = forCurrentUser ? L"<LogonTrigger><Enabled>false</Enabled></LogonTrigger>"
                                              : L"<BootTrigger><Enabled>true</Enabled><Delay>PT1M</Delay></BootTrigger>";
  const std::wstring principal = forCurrentUser
      ? L"<Principal id=\"Author\"><LogonType>InteractiveToken</LogonType><RunLevel>LeastPrivilege</RunLevel></Principal>"
      : L"<Principal id=\"Author\"><UserId>S-1-5-18</UserId><RunLevel>HighestAvailable</RunLevel></Principal>";
  return L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>"
         L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">"
         L"<RegistrationInfo><Author>NYMR IT</Author><Description>NYMR Owl Room Check: checks this meeting room PC and its "
         L"Meeting Owl every 15 minutes and sends the results to NYMR Owl Manager. Read-only; remove with "
         L"OwlRoomCheck.exe --uninstall.</Description></RegistrationInfo>"
         L"<Triggers>" + trigger + L"</Triggers>"
         L"<Principals>" + principal + L"</Principals>"
         L"<Settings><MultipleInstancesPolicy>Queue</MultipleInstancesPolicy>"
         L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
         L"<StartWhenAvailable>true</StartWhenAvailable><ExecutionTimeLimit>PT0S</ExecutionTimeLimit>"
         L"<RestartOnFailure><Interval>PT5M</Interval><Count>99</Count></RestartOnFailure><Priority>7</Priority></Settings>"
         L"<Actions Context=\"Author\"><Exec><Command>\"" + XmlEscape(exe) + L"\"</Command><Arguments>--run</Arguments></Exec></Actions>"
         L"</Task>";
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

HRESULT RegisterTask(const wchar_t* name, const std::wstring& xml, bool forCurrentUser, bool runNow) {
  ComPtr<ITaskFolder> folder;
  HRESULT hr = TaskFolder(folder);
  if (FAILED(hr)) return hr;
  VARIANT empty;
  VariantInit(&empty);
  BSTR bName = SysAllocString(name), bXml = SysAllocString(xml.c_str());
  ComPtr<IRegisteredTask> task;
  hr = folder->RegisterTask(bName, bXml, TASK_CREATE_OR_UPDATE, empty, empty,
                            forCurrentUser ? TASK_LOGON_INTERACTIVE_TOKEN : TASK_LOGON_SERVICE_ACCOUNT, empty, &task);
  SysFreeString(bName);
  SysFreeString(bXml);
  if (SUCCEEDED(hr) && runNow && task) {
    ComPtr<IRunningTask> running;
    task->Run(empty, &running);
  }
  return hr;
}

void StopAndDeleteTask(const wchar_t* name, bool deleteIt) {
  ComPtr<ITaskFolder> folder;
  if (FAILED(TaskFolder(folder))) return;
  BSTR bName = SysAllocString(name);
  ComPtr<IRegisteredTask> task;
  if (SUCCEEDED(folder->GetTask(bName, &task)) && task) task->Stop(0);
  if (deleteIt) folder->DeleteTask(bName, 0);
  SysFreeString(bName);
}

bool IsAdmin() {
  SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
  PSID admins = nullptr;
  BOOL member = FALSE;
  if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
    CheckTokenMembership(nullptr, admins, &member);
    FreeSid(admins);
  }
  return member != FALSE;
}

std::wstring HrText(HRESULT hr) { return Fmt(L"error 0x%08X", static_cast<unsigned>(hr)); }

// ---------------------------------------------------------------- commands

std::wstring Arg(int argc, wchar_t** argv, const wchar_t* name) {
  for (int i = 1; i + 1 < argc; ++i) {
    if (_wcsicmp(argv[i], name) == 0) return argv[i + 1];
  }
  return L"";
}

bool HasFlag(int argc, wchar_t** argv, const wchar_t* name) {
  for (int i = 1; i < argc; ++i) {
    if (_wcsicmp(argv[i], name) == 0) return true;
  }
  return false;
}

int Install(int argc, wchar_t** argv) {
  Config cfg;
  cfg.manager = Arg(argc, argv, L"--manager");
  cfg.key = Arg(argc, argv, L"--key");
  cfg.room = Arg(argc, argv, L"--room");
  cfg.pubkey = Arg(argc, argv, L"--updatekey");
  const std::wstring port = Arg(argc, argv, L"--port");
  if (!port.empty()) cfg.port = _wtoi(port.c_str());
  if (cfg.manager.empty() || cfg.key.empty() || cfg.room.empty()) {
    Print(L"Missing details. Use the Owl Setup.exe that Owl Manager makes (Weekly report > Set up room PCs).");
    return 2;
  }
  if (!IsAdmin()) {
    Print(L"Please run this as administrator: use Owl Setup.exe, which asks Windows for an administrator.");
    return 5;
  }
  Print(L"Installing NYMR Owl Room Check for " + cfg.room + L"...");
  StopAndDeleteTask(kTaskName, false);  // an older copy may be running
  Sleep(1500);

  const std::wstring dir = InstallDir(), exe = dir + L"\\OwlRoomCheck.exe";
  MakeDirs(dir);
  MakeDirs(DataDir() + L"\\days");
  if (!LockDataFolder(DataDir())) Print(L"Warning: could not limit " + DataDir() + L" to administrators.");
  DeleteFileW((dir + L"\\OwlRoomCheck.old.exe").c_str());
  if (_wcsicmp(ExePath().c_str(), exe.c_str()) != 0 && !CopyFileW(ExePath().c_str(), exe.c_str(), FALSE)) {
    Print(Fmt(L"Could not copy the program to %s (error %lu).", dir.c_str(), GetLastError()));
    return 1;
  }
  if (!SaveConfig(cfg)) {
    Print(L"Could not save the settings to " + ConfigPath());
    return 1;
  }
  const HRESULT hr = RegisterTask(kTaskName, TaskXml(exe, false), false, true);
  if (FAILED(hr)) {
    Print(L"Could not create the scheduled task (" + HrText(hr) + L").");
    return 1;
  }
  Print(L"Done. It runs now and every time this PC starts, as the system account, so nobody needs to be");
  Print(L"an administrator from now on. It sends its checks to " + cfg.manager + L" and updates itself from there.");
  Print(L"Checking once now so you can see it works:");
  g_logPath = DataDir() + L"\\log.txt";
  const std::wstring date = IsoDate(LocalNow());
  BuildReport(cfg, DataDir());
  std::wstring error;
  const std::wstring json = ReadText(DataDir() + L"\\days\\" + date + L".json");
  if (SendReport(cfg, date, json, error)) {
    Print(L"  Sent to Owl Manager on " + cfg.manager + L". It will show in this week's report.");
  } else {
    Print(L"  Not sent yet: " + error + L". It will keep trying every minute.");
  }
  return 0;
}

int Uninstall() {
  if (!IsAdmin()) {
    Print(L"Please run this as administrator.");
    return 5;
  }
  StopAndDeleteTask(kTaskName, true);
  Sleep(1500);
  const std::wstring dir = InstallDir(), exe = dir + L"\\OwlRoomCheck.exe";
  if (_wcsicmp(ExePath().c_str(), exe.c_str()) == 0) {
    MoveFileExW(exe.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);  // can't delete itself while running
  } else {
    DeleteFileW(exe.c_str());
  }
  RemoveDirectoryW(dir.c_str());
  SHFILEOPSTRUCTW op = {};
  const std::wstring data = DataDir() + L'\0';
  op.wFunc = FO_DELETE;
  op.pFrom = data.c_str();
  op.fFlags = FOF_NO_UI;
  SHFileOperationW(&op);
  Print(L"NYMR Owl Room Check has been removed from this PC.");
  return 0;
}

int RunLoop() {
  const std::wstring dataDir = DataDir();
  MakeDirs(dataDir + L"\\days");
  g_logPath = dataDir + L"\\log.txt";
  Config cfg;
  if (!LoadConfig(cfg)) {
    Log(L"No settings in " + ConfigPath() + L"; reinstall with the file Owl Manager made.");
    return 1;
  }
  Log(std::wstring(L"Started (version ") + AgentVersion() + L"), sending to " + cfg.manager);
  DeleteFileW((InstallDir() + L"\\OwlRoomCheck.old.exe").c_str());  // left by the last update

  ULONGLONG nextReport = 0, nextUpdateTry = 0;
  // Returns true if this program was replaced and should stop so the new one can start.
  auto tryUpdate = [&]() {
    if (GetTickCount64() < nextUpdateTry) return false;
    nextUpdateTry = GetTickCount64() + 6ULL * 60 * 60 * 1000;  // after a failure, wait 6 hours
    std::string exe;
    std::wstring version, error;
    if (!DownloadUpdate(cfg, exe, version, error)) {
      Log(L"Update not used: " + error);
      return false;
    }
    if (!ApplyUpdate(exe, version)) {
      Log(L"Update to " + version + L" could not be installed");
      return false;
    }
    return true;
  };

  // Sign-ins and sign-outs: noticed within 10 seconds, noted in the day's report, and
  // sent to Owl Manager straight away.
  std::wstring signedInAs;
  {
    const Check first = CheckSignedIn();
    if (first.ok) signedInAs = first.detail;
  }
  // Calls: a camera or microphone in use. Owl Manager holds back Owl updates while one
  // is on, so it hears about a call starting or ending straight away, not 15 minutes later.
  auto callOn = [&]() {
    for (const Use& u : CameraUsesToday(IsoDate(LocalNow()))) {
      if (u.stop == 0 || u.stop < u.start) return true;
    }
    return false;
  };
  bool inCall = callOn();
  auto watchSignIn = [&]() {
    const bool call = callOn();
    if (call != inCall) {
      inCall = call;
      AddDayEvent(dataDir, call ? L"Call started" : L"Call ended");
      Log(call ? L"Call started" : L"Call ended");
      nextReport = 0;  // tell Owl Manager now
    }
    const Check now = CheckSignedIn();
    const std::wstring as = now.ok ? now.detail : L"";
    if (as == signedInAs) return;
    if (!signedInAs.empty()) AddDayEvent(dataDir, L"Signed out (" + signedInAs.substr(signedInAs.find(L" as ") + 4) + L")");
    if (!as.empty()) AddDayEvent(dataDir, as);
    Log(as.empty() ? L"Signed out" : as);
    signedInAs = as;
    nextReport = 0;  // tell Owl Manager now
  };

  for (;;) {
    watchSignIn();
    if (GetTickCount64() >= nextReport) {
      const std::wstring today = IsoDate(LocalNow());
      BuildReport(cfg, dataDir);
      bool update = false;
      const bool sent = SendPending(cfg, dataDir, today, update);
      nextReport = GetTickCount64() + (sent ? kCheckEveryMs : kRetryEveryMs);
      if (update && tryUpdate()) return 0;
    }
    std::string run;
    bool update = false;
    if (Poll(cfg, run, update)) {
      if (!run.empty() && run.size() < 200) {
        Log(L"Checks asked for by Owl Manager: " + Wide(run));
        SendResult(cfg, RunChecksJson(cfg, run));
      }
      if (update && tryUpdate()) return 0;
    }
    for (int i = 0; i < 3 && GetTickCount64() < nextReport; ++i) {
      Sleep(kPollEveryMs / 3);
      watchSignIn();
    }
  }
}

// Test only: checks in like the installed copy would, and fetches and verifies an update
// without installing it.
int TestUpdate(int argc, wchar_t** argv) {
  Config cfg;
  cfg.manager = Arg(argc, argv, L"--manager");
  cfg.key = Arg(argc, argv, L"--key");
  cfg.room = Arg(argc, argv, L"--room");
  cfg.pubkey = Arg(argc, argv, L"--updatekey");
  std::string run;
  bool update = false;
  if (!Poll(cfg, run, update)) {
    Print(L"Check-in failed");
    return 1;
  }
  Print(L"Checked in. Checks asked for: " + (run.empty() ? std::wstring(L"none") : Wide(run)) +
        L". Update waiting: " + (update ? L"yes" : L"no"));
  if (!run.empty()) Print(SendResult(cfg, RunChecksJson(cfg, run)) ? L"Results sent" : L"Results NOT sent");
  std::string exe;
  std::wstring version, error;
  if (!DownloadUpdate(cfg, exe, version, error)) {
    Print(L"Update: " + error);
    return 1;
  }
  Print(Fmt(L"Update: version %s, %zu bytes, signature verified", version.c_str(), exe.size()));
  return 0;
}

int Once(int argc, wchar_t** argv) {
  Config cfg;
  cfg.manager = Arg(argc, argv, L"--manager");
  cfg.key = Arg(argc, argv, L"--key");
  cfg.room = Arg(argc, argv, L"--room");
  const std::wstring port = Arg(argc, argv, L"--port");
  if (!port.empty()) cfg.port = _wtoi(port.c_str());
  if (cfg.room.empty()) cfg.room = L"(test)";
  g_asOf = Arg(argc, argv, L"--as-of");
  if (!g_asOf.empty()) cfg.manager.clear();  // a test of an earlier day is shown, never sent
  const std::wstring dataDir = TestDataDir();
  MakeDirs(dataDir + L"\\days");
  const std::wstring json = BuildReport(cfg, dataDir);
  Print(json);
  if (cfg.manager.empty()) return 0;
  std::wstring error;
  if (SendReport(cfg, IsoDate(LocalNow()), json, error)) {
    Print(L"SENT to " + cfg.manager);
    return 0;
  }
  Print(L"NOT SENT: " + error);
  return 1;
}

// Asks Task Scheduler to check the real (system, start-up) task without creating it.
int TestTask() {
  ComPtr<ITaskFolder> folder;
  HRESULT hr = TaskFolder(folder);
  if (SUCCEEDED(hr)) {
    VARIANT empty;
    VariantInit(&empty);
    BSTR bName = SysAllocString(kTestTaskName);
    const std::wstring xml = TaskXml(InstallDir() + L"\\OwlRoomCheck.exe", false);
    BSTR bXml = SysAllocString(xml.c_str());
    ComPtr<IRegisteredTask> task;
    hr = folder->RegisterTask(bName, bXml, TASK_VALIDATE_ONLY, empty, empty, TASK_LOGON_SERVICE_ACCOUNT, empty, &task);
    SysFreeString(bName);
    SysFreeString(bXml);
  }
  if (FAILED(hr)) {
    Print(L"Scheduled task NOT valid: " + HrText(hr));
    return 1;
  }
  Print(L"Scheduled task definition is valid (checked only, nothing was created).");
  return 0;
}

void Usage() {
  Print(std::wstring(L"NYMR Owl Room Check ") + AgentVersion() + L"\n"
        L"Checks this meeting room PC and its Meeting Owl and sends the results to NYMR Owl Manager.\n\n"
        L"  --install --manager <PC> --key <key> --room \"<room>\"   install (as administrator)\n"
        L"  --uninstall                                            remove (as administrator)\n"
        L"  --once                                                 check once and show the results");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
  CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE,
                       nullptr, EOAC_NONE, nullptr);
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);

  int rc = 0;
  if (HasFlag(argc, argv, L"--install")) rc = Install(argc, argv);
  else if (HasFlag(argc, argv, L"--uninstall")) rc = Uninstall();
  else if (HasFlag(argc, argv, L"--run")) rc = RunLoop();
  else if (HasFlag(argc, argv, L"--once")) rc = Once(argc, argv);
  else if (HasFlag(argc, argv, L"--test-task")) rc = TestTask();
  else if (HasFlag(argc, argv, L"--test-update")) rc = TestUpdate(argc, argv);
  else Usage();

  WSACleanup();
  CoUninitialize();
  return rc;
}
