// NYMR Owl Manager
// A Windows desktop program for the NYMR meeting rooms' Meeting Owls.
//
//  * Sign-in: the app shows the REAL Owl Labs Nest sign-in page (nest.owllabs.com)
//    in an embedded Microsoft Edge (WebView2) view. Your password, MFA code or
//    Google/SSO sign-in goes straight to Owl Labs; the app never reads or stores it.
//    Edge's own password manager may offer to remember it (encrypted by Windows for
//    your user account); "Forget saved password" on the sign-in bar removes it.
//  * Nothing else works until the Nest itself shows that you are signed in.
//  * Owl Manager screen (src/ui.html, styled like the Nest Devices page): every Owl in
//    the Nest, with offline Owls in red and Owls with an update waiting marked in amber,
//    summary chips, search, sorting, a details panel per Owl, alerts for what changed
//    since the last check, Refresh and an automatic re-check every 15 minutes.
//    It is the app's own page in a second WebView2: it only shows what the app sends it
//    and sends back button presses; it never loads a website. Its purple bar is also
//    the window's title bar (drag, double-click, minimise/maximise/close).
//  * Weekly report (a page in ui.html): what needs attention, each room's health check
//    (filled in by the room PCs and the Nest, and kept in Documents\Owl Reports\Health
//    checks.json) and the report text, which writes itself. It saves itself every Friday.
//    "Save report" writes a styled .html report to Documents\Owl Reports
//    and opens it in your browser.
//  * Room PCs: OwlRoomCheck.exe (src/agent) runs on each meeting-room PC, checks it and
//    its Owl every 15 minutes and sends the day's results here (TCP port 48620, with a
//    key this app makes). They are saved in Documents\Owl Reports\Room checks and fill
//    in that day of the weekly report. "Set up room PCs" makes Owl Setup.exe for them.
//  * "Open in Nest" shows the Nest itself inside the app, for anything that changes
//    a device. "Update this Owl" presses the Nest's own Update button for that Owl out of
//    sight (never during a meeting) and follows it until the Owl is back online.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <taskschd.h>
#include <wrl.h>

#include <algorithm>
#include <cwctype>
#include <ctime>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "WebView2.h"
#include "github.h"
#include "version.h"

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

const wchar_t kAppTitle[]      = L"NYMR Owl Manager";
const wchar_t kNestOrigin[]    = L"https://nest.owllabs.com/";
const wchar_t kNestAppPrefix[] = L"https://nest.owllabs.com/app/";
const wchar_t kLoginUrl[]      = L"https://nest.owllabs.com/login";
const wchar_t kDevicesUrl[]    = L"https://nest.owllabs.com/app/devices";
// The weekly room health checks, kept beside the saved reports.
const wchar_t kHealthFile[]    = L"Health checks.json";

// The Owl Manager screen (src/ui.html), built into the .exe as a resource (src/app.rc).
const int kUiHtmlResource = 101;

// Purple title bar height and the thin strip above it used to resize the window
// from its top edge (both in 96-DPI pixels). Must match --bar in ui.html.
const int kBarHeight = 48;
const int kResizeStrip = 5;
const COLORREF kBarColour = RGB(91, 92, 246);

enum class View { SignIn, Manager, Nest };

// Room PC results: where OwlRoomCheck.exe sends them, and the message the receiving
// thread posts to the window when one arrives.
const int kRoomPort = 48620;
const UINT WM_APP_ROOMCHECK = WM_APP + 1;
const UINT WM_APP_LIVERESULT = WM_APP + 2;  // results of a "Check now" arrived
const wchar_t kSettingsKey[] = L"Software\\NYMR\\Owl Manager";

const UINT_PTR kRefreshTimeoutTimer = 1;
const UINT_PTR kAutoRefreshTimer = 2;
const UINT kAutoRefreshMs = 15 * 60 * 1000;

struct Device {
  std::wstring name, status, type, serial, software, location, ip, link;
  bool online = false;
  bool update = false;
};

HWND g_main = nullptr;
HBRUSH g_barBrush = nullptr;

ComPtr<ICoreWebView2Environment> g_env;
// The Nest itself: sign-in, reading the Devices page, and "Open in Nest".
ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_webview;
// The app's own screen and title bar. Shows only what the app sends it; never loads a website.
ComPtr<ICoreWebView2Controller> g_uiController;
ComPtr<ICoreWebView2> g_ui;
bool g_uiReady = false;

View g_view = View::SignIn;
bool g_signedIn = false;
bool g_refreshPending = false;
std::vector<Device> g_devices;
std::vector<std::wstring> g_changes;  // what changed at the last check
std::wstring g_lastChecked;
std::wstring g_statusText;
std::wstring g_notice;     // short message on the sign-in bar
std::wstring g_nestTitle;  // title on the bar above the Nest
std::wstring g_nestHint;   // guidance on the bar above the Nest
std::wstring g_updateTarget;  // Owl whose Update button to highlight in the Nest
bool g_updateScriptRun = false;

// Updates run from the app: the Nest's Update button is pressed out of sight, then the
// Owl is followed on the Devices list until it's back online on the new version.
const UINT_PTR kUpdatePollTimer = 3;
const UINT kUpdatePollMs = 30 * 1000;
const ULONGLONG kUpdateGiveUpMs = 30ULL * 60 * 1000;
struct OwlUpdate {
  std::wstring name, from, to, phase, message, at;  // phase: pressing, started, restarting, done, failed
  ULONGLONG started = 0;
  bool seenOffline = false;
};
std::vector<OwlUpdate> g_updates;
std::wstring g_pressing;       // Owl whose Nest page is loading to press Update
std::wstring g_pressQueued;    // waiting for a check of the Nest to finish first
bool g_pressScriptRun = false;
int g_overnight = 0;           // Owl updates due tonight or running (see SetOvernight)

bool g_keepSignedIn = true;  // Keep me signed in (see KeepSignInCookies)

// Owl Manager's own updates, from GitHub (see "Owl Manager updates" further down).
std::wstring g_appLatest;   // a newer version on GitHub, e.g. "1.4.0" ("" when this is the newest)
std::wstring g_appNotes;    // what's new in it
std::wstring g_appPhase;    // "", starting, downloading, ready, applying, installing, current, failed
std::wstring g_appMessage;  // what the update is doing, for the screen
int g_appPercent = -1;       // how far the update is, or -1 if the updater doesn't say
bool g_appAsked = false;        // the "update available" box has been shown for g_appLatest
bool g_canSelfUpdate = false;   // installed by Owl Setup, which set up the updater
bool g_appChecking = false;
bool g_justUpdated = false;     // the updater reopened this copy (--updated)

void PushState();
void KeepSignInCookies();
void FollowUpdates();
void StartUpdate(const std::wstring& name);
void Refresh();
struct Device;
const Device* FindDevice(const std::wstring& name);

// ---------------------------------------------------------------- helpers

std::wstring ToLower(std::wstring s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return s;
}

bool StartsWith(const std::wstring& s, const std::wstring& prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

int Scale(int px) { return MulDiv(px, g_main ? static_cast<int>(GetDpiForWindow(g_main)) : 96, 96); }

std::wstring CurrentUrl() {
  if (!g_webview) return L"";
  LPWSTR uri = nullptr;
  std::wstring result;
  if (SUCCEEDED(g_webview->get_Source(&uri)) && uri) {
    result = uri;
    CoTaskMemFree(uri);
  }
  return ToLower(result);
}

bool IsSignedInUrl(const std::wstring& lowerUrl) { return StartsWith(lowerUrl, kNestAppPrefix); }

std::vector<std::wstring> Split(const std::wstring& s, wchar_t sep) {
  std::vector<std::wstring> parts;
  std::wstring current;
  for (wchar_t c : s) {
    if (c == sep) {
      parts.push_back(current);
      current.clear();
    } else if (c != L'\r') {
      current.push_back(c);
    }
  }
  parts.push_back(current);
  return parts;
}

int FindColumn(const std::vector<std::wstring>& headers, const std::wstring& name) {
  const std::wstring want = ToLower(name);
  for (size_t i = 0; i < headers.size(); ++i) {
    if (ToLower(headers[i]).find(want) != std::wstring::npos) return static_cast<int>(i);
  }
  return -1;
}

std::wstring Cell(const std::vector<std::wstring>& row, int index) {
  if (index < 0 || index >= static_cast<int>(row.size())) return L"";
  return row[static_cast<size_t>(index)];
}

std::wstring Timestamp(bool forFileName) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  wchar_t buf[64];
  if (forFileName) {
    swprintf_s(buf, L"%04u-%02u-%02u %02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
  } else {
    static const wchar_t* days[] = {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"};
    static const wchar_t* months[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                      L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
    swprintf_s(buf, L"%s %u %s %04u, %02u:%02u", days[t.wDayOfWeek], t.wDay,
               months[(t.wMonth + 11) % 12], t.wYear, t.wHour, t.wMinute);
  }
  return buf;
}

void SetStatus(const std::wstring& text) {
  g_statusText = text;
  PushState();
}

// A JSON string literal for text that came from the Nest page.
std::wstring JsonString(const std::wstring& s) {
  std::wstring out = L"\"";
  for (wchar_t c : s) {
    switch (c) {
      case L'"': out += L"\\\""; break;
      case L'\\': out += L"\\\\"; break;
      case L'\n': out += L"\\n"; break;
      case L'\r': out += L"\\r"; break;
      case L'\t': out += L"\\t"; break;
      default:
        if (c < 0x20) {
          wchar_t buf[8];
          swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out + L"\"";
}

std::wstring LoadUiHtml() {
  HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(kUiHtmlResource), RT_RCDATA);
  if (!res) return L"";
  HGLOBAL data = LoadResource(nullptr, res);
  const DWORD size = SizeofResource(nullptr, res);
  const char* bytes = data ? static_cast<const char*>(LockResource(data)) : nullptr;
  if (!bytes || size == 0) return L"";
  int len = static_cast<int>(size);
  if (len >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF) { bytes += 3; len -= 3; }  // UTF-8 BOM
  const int wlen = MultiByteToWideChar(CP_UTF8, 0, bytes, len, nullptr, 0);
  std::wstring html(static_cast<size_t>(wlen), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, bytes, len, html.data(), wlen);
  return html;
}

void CopyToClipboard(const std::wstring& text) {
  if (!OpenClipboard(g_main)) return;
  EmptyClipboard();
  const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (mem) {
    void* dest = GlobalLock(mem);
    if (dest) {
      memcpy(dest, text.c_str(), bytes);
      GlobalUnlock(mem);
      if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    } else {
      GlobalFree(mem);
    }
  }
  CloseClipboard();
}

std::wstring ReportsFolder() {
  PWSTR docs = nullptr;
  std::wstring folder;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
    folder = std::wstring(docs) + L"\\Owl Reports";
    CoTaskMemFree(docs);
    CreateDirectoryW(folder.c_str(), nullptr);
  }
  return folder;
}

// Writes text as UTF-8 (with a byte-order mark). Writes to a temporary file first and
// then swaps it in, so a crash mid-write never leaves a half-written health log.
// withBom = false for .cmd files, which Windows can't run with a byte-order mark.
bool SaveUtf8(const std::wstring& path, const std::wstring& text, bool withBom = true) {
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  std::string utf8(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), utf8.data(), size,
                      nullptr, nullptr);
  const std::wstring temp = path + L".tmp";
  HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const unsigned char bom[] = {0xEF, 0xBB, 0xBF};
  DWORD written = 0;
  const bool ok = (!withBom || WriteFile(file, bom, sizeof(bom), &written, nullptr)) &&
                  WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
  CloseHandle(file);
  if (!ok) {
    DeleteFileW(temp.c_str());
    return false;
  }
  return MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

std::wstring ReadUtf8(const std::wstring& path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return L"";
  LARGE_INTEGER size = {};
  std::string bytes;
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 16 * 1024 * 1024) {
    bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) read = 0;
    bytes.resize(read);
  }
  CloseHandle(file);
  size_t start = bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF ? 3 : 0;
  const int len = static_cast<int>(bytes.size() - start);
  if (len <= 0) return L"";
  const int wlen = MultiByteToWideChar(CP_UTF8, 0, bytes.data() + start, len, nullptr, 0);
  std::wstring text(static_cast<size_t>(wlen), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, bytes.data() + start, len, text.data(), wlen);
  return text;
}

const Device* FindDevice(const std::wstring& name) {
  for (const Device& d : g_devices) {
    if (d.name == name) return &d;
  }
  return nullptr;
}

// ---------------------------------------------------------------- layout and views

// The app's screen always shows its purple bar at the top. In the Owl Manager view it
// fills the window; in the sign-in and Nest views only the bar shows, with the Nest below.
// Owl Manager is being updated: its progress screen covers the window.
bool AppUpdating() {
  return g_appPhase == L"starting" || g_appPhase == L"downloading" || g_appPhase == L"ready" || g_appPhase == L"applying" ||
         g_appPhase == L"installing";
}

void Layout() {
  if (!g_main) return;
  RECT rc;
  GetClientRect(g_main, &rc);
  const int top = IsZoomed(g_main) ? 0 : Scale(kResizeStrip);
  const int barBottom = std::min<int>(rc.bottom, top + Scale(kBarHeight));

  if (g_uiController) {
    RECT ui = rc;
    ui.top = top;
    if (g_view != View::Manager && !AppUpdating()) ui.bottom = barBottom;
    g_uiController->put_Bounds(ui);
  }
  if (g_controller) {
    RECT nest = rc;
    nest.top = barBottom;
    g_controller->put_Bounds(nest);
  }
}

void ApplyView(View v) {
  g_view = v;
  if (v != View::Nest) {
    g_updateTarget.clear();
    g_nestHint.clear();
    g_nestTitle.clear();
  }
  if (v != View::SignIn) g_notice.clear();
  if (g_controller) g_controller->put_IsVisible(v == View::Manager || AppUpdating() ? FALSE : TRUE);
  if (v == View::Manager) {
    SetTimer(g_main, kAutoRefreshTimer, kAutoRefreshMs, nullptr);
  } else {
    KillTimer(g_main, kAutoRefreshTimer);
  }
  SetWindowTextW(g_main, v == View::SignIn ? L"NYMR Owl Manager - sign in to the Owl Labs Nest"
                                           : kAppTitle);
  Layout();
  PushState();
  if (v == View::Manager && g_uiController) {
    g_uiController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  }
}

// ---------------------------------------------------------------- Owl Manager screen

// True when Owl Manager was started with "Run as administrator". Only then are the
// Owls' IP addresses shown.
bool RunningAsAdmin() {
  static int cached = -1;
  if (cached < 0) {
    cached = 0;
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
      TOKEN_ELEVATION e = {};
      DWORD size = 0;
      if (GetTokenInformation(token, TokenElevation, &e, sizeof(e), &size) && e.TokenIsElevated) cached = 1;
      CloseHandle(token);
    }
  }
  return cached == 1;
}

// Sends everything the app's screen shows. The screen counts online/offline/updates
// itself, and does its own searching and sorting.
void PushState() {
  if (!g_ui || !g_uiReady) return;
  const bool admin = RunningAsAdmin();
  const wchar_t* view = g_view == View::Manager ? L"manager" : (g_view == View::Nest ? L"nest" : L"signin");
  std::wstring json = L"{\"type\":\"state\",\"view\":\"";
  json += view;
  json += L"\",\"admin\":";
  json += admin ? L"true" : L"false";
  json += L",\"version\":\"" OWL_VERSION_WSTR L"\"";
  json += L",\"keepSignedIn\":";
  json += g_keepSignedIn ? L"true" : L"false";
  json += L",\"appUpdate\":{\"latest\":" + JsonString(g_appLatest) + L",\"notes\":" + JsonString(g_appNotes) +
          L",\"phase\":" + JsonString(g_appPhase) + L",\"message\":" + JsonString(g_appMessage) + L",\"percent\":" + std::to_wstring(g_appPercent) +
          L",\"canInstall\":" + (g_canSelfUpdate ? L"true" : L"false") + L",\"asked\":" + (g_appAsked ? L"true" : L"false") +
          L",\"checking\":" + (g_appChecking ? L"true" : L"false") + L"}";
  json += L",\"maximized\":";
  json += IsZoomed(g_main) ? L"true" : L"false";
  json += L",\"checking\":";
  json += g_refreshPending ? L"true" : L"false";
  json += L",\"status\":" + JsonString(g_statusText);
  json += L",\"lastChecked\":" + JsonString(g_lastChecked);
  json += L",\"notice\":" + JsonString(g_notice);
  json += L",\"nestTitle\":" + JsonString(g_nestTitle);
  json += L",\"nestHint\":" + JsonString(g_nestHint);
  json += L",\"changes\":[";
  for (size_t i = 0; i < g_changes.size(); ++i) {
    if (i) json += L",";
    json += JsonString(g_changes[i]);
  }
  json += L"],\"devices\":[";
  for (size_t i = 0; i < g_devices.size(); ++i) {
    const Device& d = g_devices[i];
    if (i) json += L",";
    json += L"{\"name\":" + JsonString(d.name) + L",\"status\":" + JsonString(d.status) +
            L",\"type\":" + JsonString(d.type) + L",\"serial\":" + JsonString(d.serial) +
            L",\"software\":" + JsonString(d.software) + L",\"location\":" + JsonString(d.location) +
            L",\"ip\":" + JsonString(admin ? d.ip : L"") + L",\"online\":" + (d.online ? L"true" : L"false") +
            L",\"update\":" + (d.update ? L"true" : L"false") + L"}";
  }
  json += L"],\"updates\":[";
  for (size_t i = 0; i < g_updates.size(); ++i) {
    const OwlUpdate& u = g_updates[i];
    if (i) json += L",";
    json += L"{\"name\":" + JsonString(u.name) + L",\"phase\":" + JsonString(u.phase) + L",\"from\":" + JsonString(u.from) +
            L",\"to\":" + JsonString(u.to) + L",\"message\":" + JsonString(u.message) + L",\"at\":" + JsonString(u.at) + L"}";
  }
  json += L"]}";
  g_ui->PostWebMessageAsJson(json.c_str());
}

// ---------------------------------------------------------------- reading the Nest

// Runs inside the Nest Devices page. Waits for the device table, then sends it back
// as tab-separated text: line 1 = headers, then one line per device, with two extra
// columns: the link to the Owl's own Nest page, and "1" when the software cell shows
// an update warning.
const wchar_t kScrapeScript[] = LR"JS(
(function () {
  var tries = 0, lastCount = -1;
  // Cell text without the Nest's hidden screen-reader text (", Link to device details" or
  // ", Link to device details page for OWLTHREE").
  function text(el) {
    return (el.innerText || el.textContent || '').replace(/\s+/g, ' ')
        .replace(/\s*,?\s*Link to device details?\b.*$/i, '').trim();
  }
  function all(root, sel) { return Array.prototype.slice.call(root.querySelectorAll(sel)); }
  function cellsOf(r) { return all(r, 'td, [role="cell"], [role="gridcell"]'); }
  // A real device row has at least two cells with text. Loading placeholders,
  // skeleton rows and "Loading..." rows do not, so they are ignored.
  function isReal(r) {
    return cellsOf(r).filter(function (c) { return text(c) !== ''; }).length >= 2;
  }
  function run() {
    tries++;
    var headers = all(document, 'table thead th, [role="columnheader"]').map(text);
    var rows = all(document, 'table tbody tr').filter(isReal);
    if (rows.length === 0) {
      rows = all(document, '[role="row"]').filter(isReal);
    }
    // Wait until device rows have appeared and their number has stopped changing.
    if ((rows.length === 0 || rows.length !== lastCount) && tries < 40) {
      lastCount = rows.length;
      setTimeout(run, 500);
      return;
    }
    var swIndex = headers.findIndex(function (h) { return /sw version|software/i.test(h); });
    var lines = [headers.join('\t')];
    rows.forEach(function (r) {
      var cells = cellsOf(r);
      if (cells.length < 2) return;
      var update = '0';
      var offset = cells.length - headers.length;
      var c = swIndex >= 0 ? cells[swIndex + Math.max(0, offset)] : null;
      if (c && c.querySelector('svg, img, [title*="pdate"], [aria-label*="pdate"], [class*="warn"], [class*="alert"]')) {
        update = '1';
      }
      var a = r.querySelector('a[href]');
      var link = a ? a.href : '';
      lines.push(cells.map(text).concat([link, update]).join('\t'));
    });
    window.chrome.webview.postMessage('OWL_DEVICES\n' + lines.join('\n'));
  }
  run();
})();
)JS";

// Runs on an Owl's own Nest page after "Update this Owl". Finds the Nest's Update
// button, scrolls to it and rings it in orange. It does NOT press it: you do.
const wchar_t kHighlightUpdateScript[] = LR"JS(
(function () {
  var tries = 0;
  function text(el) { return (el.innerText || el.textContent || '').replace(/\s+/g, ' ').trim(); }
  function find() {
    var els = Array.prototype.slice.call(
        document.querySelectorAll('button, [role="button"], a, [role="menuitem"]'));
    return els.find(function (e) {
      return e.offsetParent !== null &&
          /^(update( now| software| owl| device| firmware)?|install( update| now)?|start update)$/i.test(text(e));
    });
  }
  function run() {
    tries++;
    var b = find();
    if (!b) {
      if (tries < 30) { setTimeout(run, 500); return; }
      window.chrome.webview.postMessage('OWL_UPDATE_BUTTON\n0');
      return;
    }
    b.scrollIntoView({ block: 'center' });
    b.style.outline = '4px solid #f2994a';
    b.style.outlineOffset = '3px';
    if (b.animate) {
      b.animate([{ outlineColor: '#f2994a' }, { outlineColor: 'rgba(242,153,74,.25)' }],
                { duration: 800, iterations: Infinity, direction: 'alternate' });
    }
    window.chrome.webview.postMessage('OWL_UPDATE_BUTTON\n1');
  }
  run();
})();
)JS";

// Runs on one Owl's page in the Nest, after you chose Update now in Owl Manager. Presses
// the Update button, and the Update/Confirm button of a confirmation box if one opens.
// Answers OWL_UPDATE_PRESSED with: 1 pressed, 0 no Update button, 2 the button is greyed out.
const wchar_t kPressUpdateScript[] = LR"JS(
(function () {
  var tries = 0;
  function text(el) { return (el.innerText || el.textContent || '').replace(/\s+/g, ' ').trim(); }
  function visible(e) { return e.offsetParent !== null; }
  function find() {
    var els = Array.prototype.slice.call(
        document.querySelectorAll('button, [role="button"], a, [role="menuitem"]'));
    return els.find(function (e) {
      return visible(e) && /^(update( now| software| owl| device| firmware)?|install( update| now)?|start update)$/i.test(text(e));
    });
  }
  function confirmBox(started) {
    var boxes = Array.prototype.slice.call(document.querySelectorAll('[role="dialog"], [role="alertdialog"], .modal, [class*="Modal"], [class*="dialog"]'));
    for (var i = 0; i < boxes.length; i++) {
      if (!visible(boxes[i])) continue;
      var b = Array.prototype.slice.call(boxes[i].querySelectorAll('button, [role="button"]')).find(function (e) {
        return visible(e) && !e.disabled && /^(update|update now|confirm|yes|continue|ok|start update|install)$/i.test(text(e));
      });
      if (b) { b.click(); return true; }
    }
    return Date.now() - started > 6000 ? null : false;
  }
  function run() {
    tries++;
    var b = find();
    if (!b) {
      if (tries < 40) { setTimeout(run, 500); return; }
      window.chrome.webview.postMessage('OWL_UPDATE_PRESSED\n0');
      return;
    }
    if (b.disabled || b.getAttribute('aria-disabled') === 'true') {
      window.chrome.webview.postMessage('OWL_UPDATE_PRESSED\n2');
      return;
    }
    b.click();
    var started = Date.now();
    (function wait() {
      var r = confirmBox(started);
      if (r === false) { setTimeout(wait, 400); return; }
      window.chrome.webview.postMessage('OWL_UPDATE_PRESSED\n1');
    })();
  }
  run();
})();
)JS";

// Works out what changed since the last check, for the alert banner.
std::vector<std::wstring> Changes(const std::vector<Device>& before, const std::vector<Device>& after) {
  std::vector<std::wstring> changes;
  if (before.empty()) return changes;
  for (const Device& d : after) {
    const Device* old = nullptr;
    for (const Device& o : before) {
      if (o.name == d.name) { old = &o; break; }
    }
    if (!old) {
      changes.push_back(d.name + L" was added to the Nest");
      continue;
    }
    if (old->online && !d.online) changes.push_back(d.name + L" went offline");
    if (!old->online && d.online) changes.push_back(d.name + L" is back online");
    if (!old->update && d.update) changes.push_back(d.name + L" has an update waiting");
    if (old->update && !d.update) changes.push_back(d.name + L" is now up to date");
  }
  for (const Device& o : before) {
    const bool still = std::any_of(after.begin(), after.end(), [&](const Device& d) { return d.name == o.name; });
    if (!still) changes.push_back(o.name + L" is no longer in the Nest");
  }
  return changes;
}

void ParseDevices(const std::wstring& payload) {
  std::vector<std::wstring> lines = Split(payload, L'\n');
  if (lines.size() < 2) {
    SetStatus(L"Could not read the Nest device table. Try Refresh, or Open in Nest to check the page.");
    return;
  }
  const std::vector<std::wstring> headers = Split(lines[1], L'\t');
  const int colName = FindColumn(headers, L"name");
  const int colStatus = FindColumn(headers, L"status");
  const int colType = FindColumn(headers, L"device type");
  const int colSerial = FindColumn(headers, L"serial");
  const int colSoftware = FindColumn(headers, L"sw version");
  const int colLocation = FindColumn(headers, L"location");
  const int colIp = FindColumn(headers, L"ip");

  // True when the page gave real column headings (not none, or all blank).
  const bool haveHeaders = std::any_of(headers.begin(), headers.end(),
                                       [](const std::wstring& h) { return !h.empty(); });

  std::vector<Device> devices;
  size_t rowsRead = 0;
  for (size_t i = 2; i < lines.size(); ++i) {
    if (lines[i].empty()) continue;
    ++rowsRead;
    std::vector<std::wstring> row = Split(lines[i], L'\t');
    const bool update = !row.empty() && row.back() == L"1";
    if (!row.empty()) row.pop_back();
    std::wstring link;
    if (!row.empty()) {
      link = row.back();
      row.pop_back();
    }
    // Rows can start with a checkbox or icon column that has no header text.
    // Only line rows up with the headings when there are headings to line up with.
    if (haveHeaders && row.size() > headers.size()) {
      row.erase(row.begin(), row.begin() + static_cast<std::ptrdiff_t>(row.size() - headers.size()));
    }
    Device d;
    d.name = Cell(row, colName);
    d.status = Cell(row, colStatus);
    // Fallbacks for when the Nest's headings are missing or worded differently.
    if (d.name.empty() && colName < 0) {
      for (const std::wstring& c : row) {
        if (!c.empty()) { d.name = c; break; }
      }
    }
    if (d.status.empty() && colStatus < 0) {
      for (const std::wstring& c : row) {
        const std::wstring lc = ToLower(c);
        if (lc == L"online" || lc == L"offline") { d.status = c; break; }
      }
    }
    d.type = Cell(row, colType);
    d.serial = Cell(row, colSerial);
    d.software = Cell(row, colSoftware);
    d.location = Cell(row, colLocation);
    d.ip = Cell(row, colIp);
    // Only ever follow links that stay inside the signed-in Nest.
    if (StartsWith(ToLower(link), kNestAppPrefix)) d.link = link;
    d.online = ToLower(d.status).find(L"online") != std::wstring::npos;
    d.update = update;
    if (!d.name.empty()) devices.push_back(d);
  }

  if (devices.empty()) {
    // Say what the app did see, so a change to the Nest page can be diagnosed.
    std::wstring seen;
    for (const std::wstring& h : headers) {
      if (h.empty()) continue;
      if (!seen.empty()) seen += L" | ";
      seen += h;
    }
    SetStatus(L"The Nest Devices page showed no devices (" + std::to_wstring(rowsRead) +
              L" rows read; columns: " + (seen.empty() ? std::wstring(L"none found") : seen) +
              L"). Try Refresh, or Open in Nest to check the page.");
    return;
  }

  // Problems first, then by name.
  std::stable_sort(devices.begin(), devices.end(), [](const Device& a, const Device& b) {
    const int ra = !a.online ? 0 : (a.update ? 1 : 2);
    const int rb = !b.online ? 0 : (b.update ? 1 : 2);
    if (ra != rb) return ra < rb;
    return ToLower(a.name) < ToLower(b.name);
  });

  std::vector<std::wstring> changes = Changes(g_devices, devices);
  // An Owl that's updating goes offline while it restarts: that's expected, not news.
  changes.erase(std::remove_if(changes.begin(), changes.end(), [](const std::wstring& c) {
    for (const OwlUpdate& u : g_updates) {
      if ((u.phase == L"started" || u.phase == L"restarting") && StartsWith(c, u.name + L" ")) return true;
    }
    return false;
  }), changes.end());
  if (!changes.empty()) {
    g_changes = changes;
    // Flash the taskbar button when something got worse and the app isn't in front.
    const bool worse = std::any_of(changes.begin(), changes.end(), [](const std::wstring& c) {
      return c.find(L"went offline") != std::wstring::npos || c.find(L"update waiting") != std::wstring::npos;
    });
    if (worse && GetForegroundWindow() != g_main) {
      FLASHWINFO fw = {sizeof(fw), g_main, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
      FlashWindowEx(&fw);
    }
  }

  g_devices = devices;
  g_lastChecked = Timestamp(false);
  KeepSignInCookies();  // the Nest may have renewed them
  FollowUpdates();
  SetStatus(L"Last checked " + g_lastChecked + L". Checks again every 15 minutes while open.");
  if (!g_pressQueued.empty()) {
    const std::wstring name = g_pressQueued;
    g_pressQueued.clear();
    StartUpdate(name);
  }
}

// After each check of the Nest: how far each update has got.
void FollowUpdates() {
  bool active = false;
  for (OwlUpdate& u : g_updates) {
    if (u.phase != L"started" && u.phase != L"restarting") continue;
    const Device* d = FindDevice(u.name);
    if (d && !d->online) {
      u.seenOffline = true;
      u.phase = L"restarting";
      u.message = u.name + L" is restarting to install the update.";
    } else if (d && d->online && (d->software != u.from || !d->update)) {
      u.phase = L"done";
      u.to = d->software;
      SYSTEMTIME t;
      GetLocalTime(&t);
      wchar_t hm[8];
      swprintf_s(hm, L"%02u:%02u", t.wHour, t.wMinute);
      u.at = hm;
      u.message = u.name + L" is back online on " + d->software + L".";
      if (GetForegroundWindow() != g_main) {
        FLASHWINFO fw = {sizeof(fw), g_main, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&fw);
      }
      continue;
    } else if (d && d->online && u.seenOffline) {
      u.message = u.name + L" is back online. Waiting for the Nest to show the new version...";
    }
    if (GetTickCount64() - u.started > kUpdateGiveUpMs) {
      u.phase = L"failed";
      u.message = u.name + L" hasn't finished updating after 30 minutes. Open it in the Nest to see what's happening.";
      continue;
    }
    active = true;
  }
  if (!active) KillTimer(g_main, kUpdatePollTimer);
}

// "Update now": opens the Owl's page in the Nest out of sight and presses its Update button.
void StartUpdate(const std::wstring& name) {
  const Device* d = FindDevice(name);
  if (!d || !d->online || !d->update || !g_webview) return;
  for (const OwlUpdate& u : g_updates) {
    if (u.name == name && (u.phase == L"pressing" || u.phase == L"started" || u.phase == L"restarting")) return;
  }
  g_updates.erase(std::remove_if(g_updates.begin(), g_updates.end(), [&](const OwlUpdate& u) { return u.name == name; }),
                  g_updates.end());
  OwlUpdate u;
  u.name = d->name;
  u.from = d->software;
  u.phase = L"pressing";
  u.message = L"Starting the update in the Nest...";
  u.started = GetTickCount64();
  g_updates.push_back(u);
  PushState();
  if (d->link.empty()) {
    g_updates.back().phase = L"failed";
    g_updates.back().message = L"The Nest didn't give a page for " + d->name + L", so the update couldn't be started from here.";
    PushState();
    return;
  }
  if (g_refreshPending || !g_pressing.empty() || g_view != View::Manager) {
    g_pressQueued = name;  // started after the current check
    return;
  }
  g_pressing = d->name;
  g_pressScriptRun = false;
  SetTimer(g_main, kRefreshTimeoutTimer, 40000, nullptr);
  g_webview->Navigate(d->link.c_str());
}

// The answer from kPressUpdateScript.
void OnUpdatePressed(wchar_t result) {
  const std::wstring name = g_pressing;
  g_pressing.clear();
  KillTimer(g_main, kRefreshTimeoutTimer);
  for (OwlUpdate& u : g_updates) {
    if (u.name != name || u.phase != L"pressing") continue;
    if (result == L'1') {
      u.phase = L"started";
      u.started = GetTickCount64();
      u.message = L"Update started. " + name + L" will restart, which usually takes a few minutes.";
    } else {
      u.phase = L"failed";
      u.message = result == L'2' ? L"The Nest's Update button for " + name + L" is greyed out right now."
                                 : L"Couldn't find the Update button on " + name + L"'s page in the Nest.";
    }
  }
  SetTimer(g_main, kUpdatePollTimer, kUpdatePollMs, nullptr);
  Refresh();  // back to the Devices list, and follow it from there
}

void Refresh() {
  if (!g_signedIn || !g_webview) return;
  g_refreshPending = true;
  SetStatus(L"Checking the Owls in the Nest...");
  SetTimer(g_main, kRefreshTimeoutTimer, 30000, nullptr);
  g_webview->Navigate(kDevicesUrl);
}

// Shows the Nest in the app: the Devices page, or one Owl's own page. With forUpdate,
// the Nest's Update button on that page is highlighted for you to press.
void OpenInNest(const Device* d, bool forUpdate) {
  if (!g_webview) return;
  std::wstring url = kDevicesUrl;
  if (d && !d->link.empty()) url = d->link;
  g_nestTitle = d ? d->name : L"Owl Labs Nest";
  g_updateTarget.clear();
  g_nestHint.clear();
  g_updateScriptRun = false;
  if (forUpdate && d) {
    g_updateTarget = d->name;
    g_nestHint = L"Finding the Update button for " + d->name + L"...";
  }
  ApplyView(View::Nest);
  g_webview->Navigate(url.c_str());
}

// ---------------------------------------------------------------- weekly report
// The report page itself is in ui.html. The app keeps the room health checks in
// Documents\Owl Reports\Health checks.json and saves finished reports there as .html.

std::wstring HealthPath() {
  const std::wstring folder = ReportsFolder();
  return folder.empty() ? L"" : folder + L"\\" + kHealthFile;
}

// Sends the saved health checks to the screen once, when it starts.
void SendHealth() {
  if (!g_ui || !g_uiReady) return;
  const std::wstring path = HealthPath();
  const std::wstring json = path.empty() ? L"" : ReadUtf8(path);
  g_ui->PostWebMessageAsJson((L"{\"type\":\"health\",\"json\":" + JsonString(json) + L"}").c_str());
}

void SaveHealth(const std::wstring& json) {
  const std::wstring path = HealthPath();
  if (path.empty() || !SaveUtf8(path, json)) {
    SetStatus(L"Could not save the health check to Documents\\Owl Reports. Check the folder isn't read-only.");
  }
}

// Saves the finished report page and opens it in your browser, to read, print or send.
void SaveReport(const std::wstring& html) {
  const std::wstring folder = ReportsFolder();
  const std::wstring path = folder + L"\\Owl report " + Timestamp(true) + L".html";
  if (!folder.empty() && SaveUtf8(path, html)) {
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    SetStatus(L"Weekly report saved to Documents\\Owl Reports and opened in your browser.");
  } else {
    SetStatus(L"Could not save the weekly report to Documents\\Owl Reports.");
  }
}

// The report that saves itself at the end of the week: one file a week, nothing opened.
// arg is "<Monday, yyyy-mm-dd>\n<html>". The screen is told whether it worked.
void AutoSaveReport(const std::wstring& arg) {
  if (arg.size() < 12 || arg[10] != L'\n') return;
  const std::wstring week = arg.substr(0, 10);
  if (week.find_first_not_of(L"0123456789-") != std::wstring::npos) return;
  const std::wstring folder = ReportsFolder();
  const bool ok = !folder.empty() && SaveUtf8(folder + L"\\Owl report, week of " + week + L".html", arg.substr(11));
  if (!ok) SetStatus(L"Could not save this week's report to Documents\\Owl Reports.");
  if (g_ui && g_uiReady) {
    g_ui->PostWebMessageAsJson((L"{\"type\":\"autosaved\",\"week\":" + JsonString(week) + L",\"ok\":" + (ok ? L"true" : L"false") + L"}").c_str());
  }
}

// ---------------------------------------------------------------- room PC results
// OwlRoomCheck.exe on each meeting-room PC connects here and sends:
//   NYMR-OWL-CHECK 1\nkey: <key>\npc: <name>\ndate: <yyyy-mm-dd>\nlength: <n>\n\n<JSON>
// Reports with the right key are saved as Documents\Owl Reports\Room checks\<date> <pc>.json
// (the latest of the day replaces the earlier one) and passed to the screen.

SOCKET g_listenSocket = INVALID_SOCKET;
std::wstring g_roomKey;          // shared secret in the install files
std::wstring g_listenError;      // why results can't be received, if they can't

std::wstring RoomChecksFolder() {
  const std::wstring folder = ReportsFolder();
  if (folder.empty()) return L"";
  CreateDirectoryW((folder + L"\\Room checks").c_str(), nullptr);
  return folder + L"\\Room checks";
}

// The key the room PCs must send, made once and kept in the registry for this user.
std::wstring RoomKey() {
  wchar_t buf[128];
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"RoomKey", RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
      wcslen(buf) == 32) {
    return buf;
  }
  unsigned char bytes[16];
  if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return L"";
  std::wstring key;
  for (unsigned char b : bytes) {
    wchar_t hex[3];
    swprintf_s(hex, L"%02x", b);
    key += hex;
  }
  RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"RoomKey", REG_SZ, key.c_str(),
                  static_cast<DWORD>((key.size() + 1) * sizeof(wchar_t)));
  return key;
}

std::wstring ThisPcName() {
  wchar_t name[256];
  DWORD n = static_cast<DWORD>(std::size(name));
  if (GetComputerNameExW(ComputerNameDnsFullyQualified, name, &n) && n) return std::wstring(name, n);
  n = static_cast<DWORD>(std::size(name));
  GetComputerNameW(name, &n);
  return std::wstring(name, n);
}

std::wstring FromUtf8(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

bool IsIsoDate(const std::string& s) {
  if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
  for (size_t i : {0, 1, 2, 3, 5, 6, 8, 9}) {
    if (s[i] < '0' || s[i] > '9') return false;
  }
  return true;
}

// ---- updates for the room PCs
// The newest OwlRoomCheck.exe is the one next to OwlManager.exe. Room PCs fetch it from
// here, signed with a private key (ECDSA P-256) made once and kept in the registry,
// encrypted by Windows for your account. Their install files hold the public half, so
// they accept only updates signed by this Owl Manager.

BCRYPT_KEY_HANDLE g_signKey = nullptr;
std::wstring g_updateKeyHex;  // the public half, for the install files

std::wstring Hex(const BYTE* data, size_t size) {
  std::wstring out;
  for (size_t i = 0; i < size; ++i) {
    wchar_t h[3];
    swprintf_s(h, L"%02x", data[i]);
    out += h;
  }
  return out;
}

void LoadSigningKey() {
  BCRYPT_ALG_HANDLE alg = nullptr;
  if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0))) return;
  BCRYPT_KEY_HANDLE key = nullptr;
  // The saved private key, decrypted by Windows for this user.
  BYTE saved[1024];
  DWORD size = sizeof(saved);
  if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"UpdateSigningKey", RRF_RT_REG_BINARY, nullptr, saved, &size) ==
      ERROR_SUCCESS) {
    DATA_BLOB in = {size, saved}, out = {};
    if (CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
      BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &key, out.pbData, out.cbData, 0);
      SecureZeroMemory(out.pbData, out.cbData);
      LocalFree(out.pbData);
    }
  }
  if (!key) {  // first run: make one and save it
    if (BCRYPT_SUCCESS(BCryptGenerateKeyPair(alg, &key, 256, 0)) && BCRYPT_SUCCESS(BCryptFinalizeKeyPair(key, 0))) {
      BYTE priv[256];
      ULONG len = 0;
      if (BCRYPT_SUCCESS(BCryptExportKey(key, nullptr, BCRYPT_ECCPRIVATE_BLOB, priv, sizeof(priv), &len, 0))) {
        DATA_BLOB in = {len, priv}, out = {};
        if (CryptProtectData(&in, L"NYMR Owl Manager update signing key", nullptr, nullptr, nullptr,
                             CRYPTPROTECT_UI_FORBIDDEN, &out)) {
          RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"UpdateSigningKey", REG_BINARY, out.pbData, out.cbData);
          LocalFree(out.pbData);
        }
        SecureZeroMemory(priv, sizeof(priv));
      }
    } else if (key) {
      BCryptDestroyKey(key);
      key = nullptr;
    }
  }
  if (key) {
    BYTE pub[128];
    ULONG len = 0;
    if (BCRYPT_SUCCESS(BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, pub, sizeof(pub), &len, 0))) {
      g_updateKeyHex = Hex(pub, len);
      g_signKey = key;
    } else {
      BCryptDestroyKey(key);
    }
  }
  // The algorithm provider stays open for the life of the app, as the key needs it.
}

std::wstring AgentPath() {
  wchar_t exePath[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
  const std::wstring self(exePath, n);
  return self.substr(0, self.find_last_of(L'\\') + 1) + L"OwlRoomCheck.exe";
}

struct AgentFile {
  std::string bytes;
  std::string hash;  // SHA-256, hex
  std::string version;
  ULONGLONG versionNumber = 0;
};

ULONGLONG VersionNumber(const std::string& v) {
  unsigned a = 0, b = 0, c = 0, d = 0;
  sscanf_s(v.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d);
  return (static_cast<ULONGLONG>(a & 0xffff) << 48) | (static_cast<ULONGLONG>(b & 0xffff) << 32) |
         (static_cast<ULONGLONG>(c & 0xffff) << 16) | (d & 0xffff);
}

// The newest room check, read from disk (only again when the file changes).
bool ReadAgentFile(AgentFile& out) {
  static AgentFile cache;
  static FILETIME cachedTime = {};
  const std::wstring path = AgentPath();
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
  if (!cache.bytes.empty() && CompareFileTime(&a.ftLastWriteTime, &cachedTime) == 0) {
    out = cache;
    return true;
  }
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  AgentFile fresh;
  fresh.bytes.resize(a.nFileSizeLow);
  DWORD read = 0;
  const bool ok = a.nFileSizeHigh == 0 && a.nFileSizeLow > 0 && a.nFileSizeLow < 32 * 1024 * 1024 &&
                  ReadFile(f, fresh.bytes.data(), a.nFileSizeLow, &read, nullptr) && read == a.nFileSizeLow;
  CloseHandle(f);
  if (!ok) return false;
  BYTE hash[32];
  if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(fresh.bytes.data()),
                                 static_cast<ULONG>(fresh.bytes.size()), hash, 32))) {
    return false;
  }
  for (wchar_t c : Hex(hash, 32)) fresh.hash += static_cast<char>(c);
  DWORD handle = 0;
  const DWORD vsize = GetFileVersionInfoSizeW(path.c_str(), &handle);
  std::vector<BYTE> vdata(vsize);
  VS_FIXEDFILEINFO* info = nullptr;
  UINT len = 0;
  if (vsize && GetFileVersionInfoW(path.c_str(), 0, vsize, vdata.data()) &&
      VerQueryValueW(vdata.data(), L"\\", reinterpret_cast<void**>(&info), &len) && info) {
    char v[64];
    sprintf_s(v, "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
              HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
    fresh.version = v;
  }
  fresh.versionNumber = VersionNumber(fresh.version);
  cache = fresh;
  cachedTime = a.ftLastWriteTime;
  out = fresh;
  return true;
}

// A room PC should update if its copy differs from ours and ours isn't older.
bool NeedsUpdate(const std::string& theirHash, const std::string& theirVersion) {
  AgentFile mine;
  if (!g_signKey || theirHash.empty() || !ReadAgentFile(mine)) return false;
  return mine.hash != theirHash && mine.versionNumber >= VersionNumber(theirVersion);
}

std::string SignedUpdateReply() {
  AgentFile mine;
  if (!g_signKey || !ReadAgentFile(mine)) return "ERR no update available";
  BYTE hash[32], sig[64];
  ULONG len = 0;
  if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(mine.bytes.data()),
                                 static_cast<ULONG>(mine.bytes.size()), hash, 32)) ||
      !BCRYPT_SUCCESS(BCryptSignHash(g_signKey, nullptr, hash, 32, sig, sizeof(sig), &len, 0)) || len != 64) {
    return "ERR could not sign the update";
  }
  std::string sigHex;
  for (wchar_t c : Hex(sig, 64)) sigHex += static_cast<char>(c);
  return "OK\nversion: " + mine.version + "\nlength: " + std::to_string(mine.bytes.size()) + "\nsignature: " + sigHex +
         "\n\n" + mine.bytes;
}

// ---- "Check now": checks you asked for, waiting for each room PC's next check-in,
// and the results that came back, waiting for the screen.
std::mutex g_roomMutex;
std::map<std::string, std::string> g_pendingChecks;  // PC name (upper case) -> "kit,power"
std::vector<std::wstring> g_liveResults;

std::string UpperAscii(std::string s) {
  for (char& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  return s;
}

// Handles one room PC's connection. Messages (a header block, a blank line, then any body):
//   NYMR-OWL-CHECK 1   the day's report, saved to Room checks
//   NYMR-OWL-POLL 1    the 30-second check-in: answered with checks to run and update news
//   NYMR-OWL-RESULT 1  results of checks you asked for, passed to the screen
//   NYMR-OWL-UPDATE 1  asks for the signed newest OwlRoomCheck.exe
std::string ReceiveOne(SOCKET s, const std::string& key, const std::wstring& folder, UINT& notify) {
  notify = 0;
  DWORD timeout = 5000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
  std::string data;
  char buf[8192];
  const size_t kMax = 512 * 1024;
  for (;;) {
    const int n = recv(s, buf, sizeof(buf), 0);
    if (n <= 0) break;
    data.append(buf, static_cast<size_t>(n));
    if (data.size() > kMax) return "ERR too large";
    // Stop once the whole body has arrived.
    const size_t end = data.find("\n\n");
    const size_t lenAt = data.find("\nlength: ");
    if (end != std::string::npos && lenAt != std::string::npos && lenAt < end &&
        data.size() >= end + 2 + strtoul(data.c_str() + lenAt + 9, nullptr, 10)) {
      break;
    }
  }
  const size_t end = data.find("\n\n");
  const size_t firstLine = data.find('\n');
  const std::string kind = firstLine == std::string::npos ? "" : data.substr(0, firstLine);
  if (end == std::string::npos ||
      (kind != "NYMR-OWL-CHECK 1" && kind != "NYMR-OWL-POLL 1" && kind != "NYMR-OWL-RESULT 1" && kind != "NYMR-OWL-UPDATE 1")) {
    return "ERR not an Owl room check\n";
  }
  std::string gotKey, pc, date, agent, hash;
  size_t length = 0;
  size_t pos = 0;
  while (pos < end) {
    size_t nl = data.find('\n', pos);
    if (nl == std::string::npos || nl > end) nl = end;
    const std::string line = data.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.rfind("key: ", 0) == 0) gotKey = line.substr(5);
    else if (line.rfind("pc: ", 0) == 0) pc = line.substr(4);
    else if (line.rfind("date: ", 0) == 0) date = line.substr(6);
    else if (line.rfind("agent: ", 0) == 0) agent = line.substr(7);
    else if (line.rfind("hash: ", 0) == 0) hash = line.substr(6);
    else if (line.rfind("length: ", 0) == 0) length = strtoul(line.c_str() + 8, nullptr, 10);
  }
  if (key.empty() || gotKey != key) return "ERR wrong key: reinstall with the files from Set up room PCs\n";
  std::string safePc;
  for (char c : pc) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') safePc += c;
  }
  if (safePc.empty() || safePc.size() > 40) return "ERR bad PC name\n";
  const std::string update = NeedsUpdate(hash, agent) ? "update: yes\n" : "";

  if (kind == "NYMR-OWL-UPDATE 1") return SignedUpdateReply();

  if (kind == "NYMR-OWL-POLL 1") {
    std::string run;
    {
      std::lock_guard<std::mutex> lock(g_roomMutex);
      auto it = g_pendingChecks.find(UpperAscii(safePc));
      if (it != g_pendingChecks.end()) {
        run = it->second;
        g_pendingChecks.erase(it);
      }
    }
    return "OK\n" + (run.empty() ? std::string() : "run: " + run + "\n") + update;
  }

  const std::string body = data.substr(end + 2);
  if (body.size() != length || body.empty() || body[0] != '{') return "ERR incomplete report\n";

  if (kind == "NYMR-OWL-RESULT 1") {
    {
      std::lock_guard<std::mutex> lock(g_roomMutex);
      if (g_liveResults.size() < 50) g_liveResults.push_back(FromUtf8(body));
    }
    notify = WM_APP_LIVERESULT;
    return "OK\n";
  }

  if (!IsIsoDate(date)) return "ERR bad date\n";
  if (folder.empty() || !SaveUtf8(folder + L"\\" + FromUtf8(date) + L" " + FromUtf8(safePc) + L".json", FromUtf8(body))) {
    return "ERR could not save on the Owl Manager PC\n";
  }
  notify = WM_APP_ROOMCHECK;
  return "OK\n" + update;
}

void ListenLoop(SOCKET listener, std::string key, std::wstring folder) {
  for (;;) {
    SOCKET s = accept(listener, nullptr, nullptr);
    if (s == INVALID_SOCKET) {
      if (WSAGetLastError() == WSAEINTR || listener != g_listenSocket) return;  // closing
      if (g_listenSocket == INVALID_SOCKET) return;
      Sleep(200);
      continue;
    }
    UINT notify = 0;
    const std::string reply = ReceiveOne(s, key, folder, notify);
    DWORD sendTimeout = 30000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout));
    size_t off = 0;
    while (off < reply.size()) {
      const int n = send(s, reply.data() + off, static_cast<int>(std::min<size_t>(reply.size() - off, 1 << 20)), 0);
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
    shutdown(s, SD_BOTH);
    closesocket(s);
    if (notify && IsWindow(g_main)) PostMessageW(g_main, notify, 0, 0);
  }
}

// Starts receiving room PC results. Windows may ask once whether to let Owl Manager
// through the firewall: allow it on private (work) networks.
void StartRoomReceiver() {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    g_listenError = L"Windows networking did not start";
    return;
  }
  g_roomKey = RoomKey();
  LoadSigningKey();
  SOCKET s = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) {
    g_listenError = L"Could not open a network socket";
    return;
  }
  DWORD v6only = 0;  // accept IPv4 too
  setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
  BOOL exclusive = TRUE;
  setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
  sockaddr_in6 addr = {};
  addr.sin6_family = AF_INET6;
  addr.sin6_addr = in6addr_any;
  addr.sin6_port = htons(static_cast<u_short>(kRoomPort));
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 16) != 0) {
    const int err = WSAGetLastError();
    closesocket(s);
    g_listenError = err == WSAEADDRINUSE
        ? L"Port 48620 is already in use: is Owl Manager open twice?"
        : L"Could not listen on port 48620 (error " + std::to_wstring(err) + L")";
    return;
  }
  g_listenSocket = s;
  std::string key;  // the key is plain hex, so each character fits in a byte
  for (wchar_t c : g_roomKey) key += static_cast<char>(c);
  std::thread(ListenLoop, s, key, RoomChecksFolder()).detach();
}

void StopRoomReceiver() {
  const SOCKET s = g_listenSocket;
  g_listenSocket = INVALID_SOCKET;
  if (s != INVALID_SOCKET) closesocket(s);
}

// Sends the screen every room PC report from the last ten weeks, each as a JSON string
// (the screen reads each one on its own, so one bad file can't spoil the rest).
void SendRooms() {
  if (!g_ui || !g_uiReady) return;
  const std::wstring folder = RoomChecksFolder();
  SYSTEMTIME now;
  GetLocalTime(&now);
  FILETIME ft;
  SystemTimeToFileTime(&now, &ft);
  ULARGE_INTEGER u = {{ft.dwLowDateTime, ft.dwHighDateTime}};
  u.QuadPart -= 70ULL * 24 * 60 * 60 * 10000000ULL;
  ft = {u.LowPart, u.HighPart};
  SYSTEMTIME cut;
  FileTimeToSystemTime(&ft, &cut);
  wchar_t cutoff[16];
  swprintf_s(cutoff, L"%04u-%02u-%02u", cut.wYear, cut.wMonth, cut.wDay);

  std::wstring reports;
  int count = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = folder.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW((folder + L"\\*.json").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      const std::wstring name = fd.cFileName;
      if (name.size() < 16 || name.substr(0, 10) < cutoff || count >= 3000) continue;
      reports += (count ? L"," : L"") + JsonString(ReadUtf8(folder + L"\\" + name));
      ++count;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  AgentFile agent;
  const std::wstring agentVersion = ReadAgentFile(agent) ? FromUtf8(agent.version) : L"";
  const std::wstring msg = L"{\"type\":\"rooms\",\"reports\":[" + reports + L"],\"receiver\":{\"listening\":" +
                           (g_listenSocket != INVALID_SOCKET ? L"true" : L"false") + L",\"error\":" +
                           JsonString(g_listenError) + L",\"pc\":" + JsonString(ThisPcName()) +
                           L",\"agentVersion\":" + JsonString(agentVersion) + L"}}";
  g_ui->PostWebMessageAsJson(msg.c_str());
}

// Passes "Check now" results to the screen.
void SendLiveResults() {
  std::vector<std::wstring> results;
  {
    std::lock_guard<std::mutex> lock(g_roomMutex);
    results.swap(g_liveResults);
  }
  if (!g_ui || !g_uiReady || results.empty()) return;
  std::wstring list;
  for (const auto& r : results) list += (list.empty() ? L"" : L",") + JsonString(r);
  g_ui->PostWebMessageAsJson((L"{\"type\":\"live\",\"reports\":[" + list + L"]}").c_str());
}

// "Check now" on a room PC: queued until that PC's next check-in (every 30 seconds).
void QueueChecks(const std::wstring& request) {
  const size_t nl = request.find(L'\n');
  if (nl == std::wstring::npos) return;
  std::string pc, list;
  for (wchar_t c : request.substr(0, nl)) {
    if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_') {
      pc += static_cast<char>(c);
    }
  }
  for (wchar_t c : request.substr(nl + 1)) {
    if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L',') list += static_cast<char>(c);
  }
  if (pc.empty() || list.empty() || list.size() > 150) return;
  std::lock_guard<std::mutex> lock(g_roomMutex);
  std::string& queued = g_pendingChecks[UpperAscii(pc)];
  queued = queued.empty() ? list : queued + "," + list;
  if (queued.size() > 150) queued = "all";
}

void Toast(const std::wstring& text) {
  if (g_ui && g_uiReady) g_ui->PostWebMessageAsJson((L"{\"type\":\"toast\",\"text\":" + JsonString(text) + L"}").c_str());
}

std::string Utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

// Puts a file's bytes inside an .exe as an RCDATA resource (empty data removes it).
bool PutResource(HANDLE update, WORD id, const std::string& data) {
  return UpdateResourceW(update, RT_RCDATA, MAKEINTRESOURCEW(id), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                         data.empty() ? nullptr : const_cast<char*>(data.data()), static_cast<DWORD>(data.size())) != FALSE;
}

std::string ReadBytes(const std::wstring& path) {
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

// "Set up room PCs": makes Documents\Owl Reports\Room PC setup\Owl Setup.exe, the installer
// (Owl Setup.exe next to OwlManager.exe) with this PC's name, the room key, the update key
// and the room list inside it. On a room PC, run it, choose Host Owl and the room.
void MakeRoomSetup(const std::wstring& roomList) {
  const std::wstring reports = ReportsFolder();
  wchar_t exePath[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
  const std::wstring here = std::wstring(exePath, n).substr(0, std::wstring(exePath, n).find_last_of(L'\\') + 1);
  const std::wstring setup = here + L"Owl Setup.exe", agent = here + L"OwlRoomCheck.exe";
  if (reports.empty() || GetFileAttributesW(setup.c_str()) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(agent.c_str()) == INVALID_FILE_ATTRIBUTES) {
    Toast(L"Owl Setup.exe or OwlRoomCheck.exe is missing: they should be next to OwlManager.exe.");
    return;
  }
  if (g_roomKey.empty()) {
    Toast(L"Could not make a key for the room PCs.");
    return;
  }
  const std::wstring pc = ThisPcName();
  std::wstring cfg = L"manager=" + pc + L"\nport=" + std::to_wstring(kRoomPort) + L"\nkey=" + g_roomKey +
                     L"\nupdatekey=" + g_updateKeyHex + L"\n";
  int rooms = 0;
  for (const std::wstring& raw : Split(roomList, L'\n')) {
    std::wstring room;
    for (wchar_t c : raw) {
      if (c == L'"' || c < 0x20) continue;
      room += c;
    }
    if (room.empty() || room.size() > 80) continue;
    cfg += L"room=" + room + L"\n";
    ++rooms;
  }

  const std::wstring dir = reports + L"\\Room PC setup", out = dir + L"\\Owl Setup.exe";
  CreateDirectoryW(dir.c_str(), nullptr);
  // The older install files carried the key; Owl Setup replaces them.
  for (const wchar_t* old : {L"OwlRoomCheck.exe", L"Uninstall.cmd"}) DeleteFileW((dir + L"\\" + old).c_str());
  WIN32_FIND_DATAW fd;
  HANDLE find = FindFirstFileW((dir + L"\\Install - *.cmd").c_str(), &fd);
  if (find != INVALID_HANDLE_VALUE) {
    do DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    while (FindNextFileW(find, &fd));
    FindClose(find);
  }

  bool ok = CopyFileW(setup.c_str(), out.c_str(), FALSE) != FALSE;
  HANDLE update = ok ? BeginUpdateResourceW(out.c_str(), FALSE) : nullptr;
  ok = update && PutResource(update, 202, ReadBytes(agent)) &&  // the newest room check
       PutResource(update, 300, Utf8(cfg));
  if (update) ok = EndUpdateResourceW(update, !ok) && ok;
  if (!ok) {
    DeleteFileW(out.c_str());
    Toast(L"Could not make Owl Setup.exe in Documents\\Owl Reports\\Room PC setup.");
    return;
  }
  SaveUtf8(dir + L"\\Read me.txt",
           L"NYMR Owl Setup\r\n\r\n"
           L"Copy Owl Setup.exe to a USB stick. On each meeting-room PC that hosts a Meeting Owl:\r\n"
           L"  1. Double-click Owl Setup.exe. Windows asks for an administrator: this is the only time.\r\n"
           L"  2. Choose Host Owl, pick the room, and press Install.\r\n"
           L"It installs the room check for everyone on that PC. It starts with the PC, and every 15\r\n"
           L"minutes checks the PC and its Owl and sends the results to Owl Manager on " + pc + L".\r\n"
           L"Owl Manager must be open to receive them; the room PC keeps them until it can send them.\r\n\r\n"
           L"It only reads: connected devices, sign-in, pending restarts, power settings, Windows\r\n"
           L"Update history, Teams version, TeamViewer, free disk space and when apps last used the\r\n"
           L"camera or microphone (to show whether the room was used). It changes nothing.\r\n\r\n"
           L"To remove it: Settings > Apps > NYMR Owl Room Check > Uninstall.\r\n\r\n"
           L"This Owl Setup.exe contains a key that lets a PC send results to Owl Manager: keep it\r\n"
           L"to the IT team, and delete it from the room PC after installing.\r\n");
  ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  Toast(L"Owl Setup.exe made for " + std::to_wstring(rooms) + L" rooms in Documents\\Owl Reports\\Room PC setup.");
}

// ---------------------------------------------------------------- sign-in state

void OnSignedInChanged(bool signedIn) {
  if (signedIn == g_signedIn) return;
  g_signedIn = signedIn;
  if (signedIn) {
    ApplyView(View::Manager);
    KeepSignInCookies();
    Refresh();
  } else {
    g_refreshPending = false;
    KillTimer(g_main, kRefreshTimeoutTimer);
    g_devices.clear();
    g_changes.clear();
    g_lastChecked.clear();
    g_statusText.clear();
    ApplyView(View::SignIn);
  }
}

void SignOut() {
  if (!g_webview) return;
  ComPtr<ICoreWebView2_2> webview2;
  if (SUCCEEDED(g_webview.As(&webview2))) {
    ComPtr<ICoreWebView2CookieManager> cookies;
    if (SUCCEEDED(webview2->get_CookieManager(&cookies)) && cookies) cookies->DeleteAllCookies();
  }
  g_webview->ExecuteScript(L"try{localStorage.clear();sessionStorage.clear();}catch(e){}", nullptr);
  OnSignedInChanged(false);
  g_webview->Navigate(kLoginUrl);
}

// ---- Keep me signed in
// The Nest's sign-in cookies are "session" cookies, which a browser throws away when it
// closes, so the Nest asked you to sign in every time. With Keep me signed in on (the
// default), the app keeps them for 30 days. They stay in this app's own browser data for
// your Windows account; Sign out deletes them.
std::set<std::wstring> g_signInOrigins = {L"https://nest.owllabs.com/"};

void LoadKeepSignedIn() {
  DWORD v = 1, size = sizeof(v);
  if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"KeepSignedIn", RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS) {
    g_keepSignedIn = v != 0;
  }
}

void SetKeepSignedIn(bool on) {
  g_keepSignedIn = on;
  const DWORD v = on ? 1 : 0;
  RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"KeepSignedIn", REG_DWORD, &v, sizeof(v));
}

// Notes the sites the sign-in passes through (the Nest, and any sign-in service it uses).
void NoteSignInOrigin(const std::wstring& lowerUrl) {
  if (!StartsWith(lowerUrl, L"https://") || g_signInOrigins.size() > 20) return;
  const size_t slash = lowerUrl.find(L'/', 8);
  g_signInOrigins.insert(slash == std::wstring::npos ? lowerUrl + L"/" : lowerUrl.substr(0, slash + 1));
}

// Turns the sign-in's session cookies into ones that last 30 days.
void KeepSignInCookies() {
  if (!g_keepSignedIn || !g_signedIn || !g_webview) return;
  ComPtr<ICoreWebView2_2> webview2;
  ComPtr<ICoreWebView2CookieManager> manager;
  if (FAILED(g_webview.As(&webview2)) || FAILED(webview2->get_CookieManager(&manager)) || !manager) return;
  const double expires = static_cast<double>(time(nullptr)) + 30.0 * 24 * 60 * 60;
  for (const std::wstring& origin : g_signInOrigins) {
    manager->GetCookies(origin.c_str(),
        Callback<ICoreWebView2GetCookiesCompletedHandler>(
            [manager, expires](HRESULT hr, ICoreWebView2CookieList* list) -> HRESULT {
              UINT count = 0;
              if (FAILED(hr) || !list || FAILED(list->get_Count(&count))) return S_OK;
              for (UINT i = 0; i < count; ++i) {
                ComPtr<ICoreWebView2Cookie> cookie;
                BOOL session = FALSE;
                if (SUCCEEDED(list->GetValueAtIndex(i, &cookie)) && cookie && SUCCEEDED(cookie->get_IsSession(&session)) &&
                    session) {
                  cookie->put_Expires(expires);
                  manager->AddOrUpdateCookie(cookie.Get());
                }
              }
              return S_OK;
            }).Get());
  }
}

// Removes the email and password Edge saved for the Nest sign-in page.
void ForgetSavedLogin() {
  ComPtr<ICoreWebView2_13> webview13;
  ComPtr<ICoreWebView2Profile> profile;
  ComPtr<ICoreWebView2Profile2> profile2;
  if (!g_webview || FAILED(g_webview.As(&webview13)) || FAILED(webview13->get_Profile(&profile)) ||
      FAILED(profile.As(&profile2))) {
    g_notice = L"Could not forget the saved password.";
    PushState();
    return;
  }
  profile2->ClearBrowsingData(
      static_cast<COREWEBVIEW2_BROWSING_DATA_KINDS>(COREWEBVIEW2_BROWSING_DATA_KINDS_PASSWORD_AUTOSAVE |
                                                    COREWEBVIEW2_BROWSING_DATA_KINDS_GENERAL_AUTOFILL),
      Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>([](HRESULT hr) -> HRESULT {
        g_notice = SUCCEEDED(hr) ? L"Saved password forgotten." : L"Could not forget the saved password.";
        PushState();
        return S_OK;
      }).Get());
}

// ---------------------------------------------------------------- WebView2

void ShowWebView2Missing(HRESULT hr) {
  wchar_t msg[512];
  swprintf_s(msg,
             L"The Microsoft Edge WebView2 Runtime could not start (error 0x%08X).\n\n"
             L"It is built into Windows 10 and 11. If it is missing, install the \"Evergreen\" "
             L"WebView2 Runtime from Microsoft, then open this app again.",
             static_cast<unsigned>(hr));
  MessageBoxW(g_main, msg, kAppTitle, MB_ICONERROR);
}

void HookWebViewEvents() {
  EventRegistrationToken token;

  g_webview->add_SourceChanged(
      Callback<ICoreWebView2SourceChangedEventHandler>(
          [](ICoreWebView2*, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
            OnSignedInChanged(IsSignedInUrl(CurrentUrl()));
            return S_OK;
          }).Get(),
      &token);

  g_webview->add_NavigationCompleted(
      Callback<ICoreWebView2NavigationCompletedEventHandler>(
          [](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
            const std::wstring url = CurrentUrl();
            if (!g_signedIn) NoteSignInOrigin(url);
            OnSignedInChanged(IsSignedInUrl(url));
            if (g_refreshPending && StartsWith(url, kDevicesUrl)) {
              sender->ExecuteScript(kScrapeScript, nullptr);
            }
            if (!g_pressing.empty() && !g_pressScriptRun && IsSignedInUrl(url) && !StartsWith(url, kDevicesUrl)) {
              g_pressScriptRun = true;
              sender->ExecuteScript(kPressUpdateScript, nullptr);
            }
            if (g_view == View::Nest && !g_updateTarget.empty() && !g_updateScriptRun && IsSignedInUrl(url)) {
              g_updateScriptRun = true;
              sender->ExecuteScript(kHighlightUpdateScript, nullptr);
            }
            return S_OK;
          }).Get(),
      &token);

  // Messages from the app's scripts, trusted only when they come from the Nest itself.
  g_webview->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
          [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            LPWSTR source = nullptr;
            args->get_Source(&source);
            const std::wstring from = source ? ToLower(source) : L"";
            if (source) CoTaskMemFree(source);
            if (!StartsWith(from, kNestOrigin)) return S_OK;

            LPWSTR message = nullptr;
            if (FAILED(args->TryGetWebMessageAsString(&message)) || !message) return S_OK;
            const std::wstring payload = message;
            CoTaskMemFree(message);

            if (StartsWith(payload, L"OWL_UPDATE_PRESSED\n")) {
              if (!g_pressing.empty()) OnUpdatePressed(payload.back());
              return S_OK;
            }
            if (StartsWith(payload, L"OWL_UPDATE_BUTTON\n")) {
              if (g_view != View::Nest || g_updateTarget.empty()) return S_OK;
              g_nestHint = payload.back() == L'1'
                  ? std::wstring(L"Press the highlighted Update button. The Owl restarts, so not during a meeting.")
                  : L"No Update button found here. Try the \u22EF menu next to " + g_updateTarget +
                        L" on the Devices page.";
              PushState();
              return S_OK;
            }

            if (!g_refreshPending || !StartsWith(payload, L"OWL_DEVICES\n")) return S_OK;
            g_refreshPending = false;
            KillTimer(g_main, kRefreshTimeoutTimer);
            ParseDevices(payload);
            return S_OK;
          }).Get(),
      &token);

  // Keep pop-up sign-in windows (e.g. Google) inside the app.
  g_webview->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            LPWSTR uri = nullptr;
            if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
              args->put_Handled(TRUE);
              sender->Navigate(uri);
              CoTaskMemFree(uri);
            }
            return S_OK;
          }).Get(),
      &token);
}

// ---------------------------------------------------------------- Owl Manager updates
// New versions of Owl Manager are GitHub Releases (src/github.h). Owl Manager looks for one
// when it opens and every 6 hours, and asks before installing it. Installing runs the
// "NYMR Owl Manager Updater" task that Owl Setup set up when an administrator installed Owl
// Manager. It runs as the system account, so nobody needs to be an administrator: it
// downloads the release, installs it only if it carries the signature made on the
// publisher's PC (OwlManager.exe --sign), then reopens Owl Manager. It writes how it's
// getting on to update\status.txt in the install folder, which Owl Manager watches.

const UINT_PTR kAppUpdateCheckTimer = 4;
const UINT kAppUpdateFirstCheckMs = 15 * 1000;
const UINT kAppUpdateCheckMs = 6 * 60 * 60 * 1000;
const UINT_PTR kAppUpdateStatusTimer = 5;
const UINT kAppUpdateStatusMs = 2000;
const UINT kAppUpdateBusyMs = 150;               // while an update runs, to keep its progress bar smooth
const ULONGLONG kAppUpdateSilentMs = 4 * 60 * 1000;  // no word from the updater for this long: give up
const UINT_PTR kAppUpdateCloseTimer = 6;
const UINT WM_APP_APPUPDATE = WM_APP + 3;  // the check of GitHub finished

struct AppUpdateCheck {
  bool ok = false, manual = false;
  std::wstring tag, notes, error;
};

FILETIME g_appStarted = {};     // when this copy opened
FILETIME g_updateAsked = {};    // when this copy started the updater
FILETIME g_statusSeen = {};
ULONGLONG g_updateNews = 0;     // when the updater last said something

std::wstring ExeDir() {
  wchar_t path[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
  const std::wstring self(path, n);
  return self.substr(0, self.find_last_of(L'\\'));
}

std::wstring HresultText(HRESULT hr) {
  wchar_t* buf = nullptr;
  FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                 static_cast<DWORD>(hr), 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
  std::wstring s = buf ? buf : L"";
  LocalFree(buf);
  while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ' || s.back() == L'.')) s.pop_back();
  wchar_t code[16];
  swprintf_s(code, L"0x%08X", static_cast<unsigned>(hr));
  return s.empty() ? std::wstring(L"error ") + code : s;
}

// Owl Setup's updater task, if this PC has it and this account may run it.
HRESULT UpdaterTask(ComPtr<IRegisteredTask>& task) {
  ComPtr<ITaskService> service;
  HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service));
  if (FAILED(hr)) return hr;
  VARIANT empty;
  VariantInit(&empty);
  hr = service->Connect(empty, empty, empty, empty);
  if (FAILED(hr)) return hr;
  ComPtr<ITaskFolder> folder;
  BSTR root = SysAllocString(L"\\");
  hr = service->GetFolder(root, &folder);
  SysFreeString(root);
  if (FAILED(hr)) return hr;
  BSTR name = SysAllocString(owl::kUpdateTask);
  hr = folder->GetTask(name, &task);
  SysFreeString(name);
  return hr;
}

// Is this the copy Owl Setup installed (Program Files\NYMR Owl Manager), with its updater?
bool DetectSelfUpdate() {
  PWSTR pf = nullptr;
  std::wstring installDir;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf)) && pf) installDir = std::wstring(pf) + L"\\NYMR Owl Manager";
  CoTaskMemFree(pf);
  if (installDir.empty() || _wcsicmp(ExeDir().c_str(), installDir.c_str()) != 0) return false;
  ComPtr<IRegisteredTask> task;
  return SUCCEEDED(UpdaterTask(task)) && task;
}

std::wstring PlainVersion(const std::wstring& tag) {
  return !tag.empty() && (tag[0] == L'v' || tag[0] == L'V') ? tag.substr(1) : tag;
}

// Asks GitHub for the newest release, on a worker thread.
void CheckForAppUpdate(bool manual) {
  if (g_appChecking) return;
  g_appChecking = true;
  if (manual) PushState();
  std::thread([manual] {
    auto* r = new AppUpdateCheck;
    r->manual = manual;
    owl::Release release;
    r->ok = owl::LatestRelease(release, r->error);
    r->tag = release.tag;
    r->notes = release.notes;
    if (!PostMessageW(g_main, WM_APP_APPUPDATE, 0, reinterpret_cast<LPARAM>(r))) delete r;
  }).detach();
}

void OnAppUpdateChecked(AppUpdateCheck* r) {
  g_appChecking = false;
  const bool newer = r->ok && owl::VersionNumber(r->tag) > owl::VersionNumber(OWL_VERSION_WSTR);
  if (newer) {
    const std::wstring version = PlainVersion(r->tag);
    if (version != g_appLatest) g_appAsked = false;  // a version not asked about yet
    g_appLatest = version;
    g_appNotes = r->notes;
    if (!g_appAsked && GetForegroundWindow() != g_main) {
      FLASHWINFO fw = {sizeof(fw), g_main, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
      FlashWindowEx(&fw);
    }
  } else if (r->manual) {
    Toast(r->ok ? L"Owl Manager is up to date (version " OWL_VERSION_WSTR L")."
                : L"Couldn't check for updates: " + r->error + L".");
  }
  delete r;
  PushState();
}

// Moves the update on, and shows or hides its progress screen.
void SetAppPhase(const std::wstring& phase, const std::wstring& message, int percent = -1) {
  const bool was = AppUpdating();
  g_appPhase = phase;
  g_appMessage = message;
  g_appPercent = percent;
  g_updateNews = GetTickCount64();
  if (was != AppUpdating()) {
    SetTimer(g_main, kAppUpdateStatusTimer, was ? kAppUpdateStatusMs : kAppUpdateBusyMs, nullptr);
    if (g_controller) g_controller->put_IsVisible(g_view == View::Manager || AppUpdating() ? FALSE : TRUE);
    Layout();
  }
  PushState();
}

void StartAppUpdate() {
  if (g_appLatest.empty() || AppUpdating()) return;
  if (!g_canSelfUpdate) {  // not installed by Owl Setup: download it from GitHub instead
    ShellExecuteW(nullptr, L"open", owl::ReleasesPage().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return;
  }
  ComPtr<IRegisteredTask> task;
  HRESULT hr = UpdaterTask(task);
  ComPtr<IRunningTask> running;
  VARIANT empty;
  VariantInit(&empty);
  if (SUCCEEDED(hr)) hr = task->Run(empty, &running);
  if (FAILED(hr)) {
    SetAppPhase(L"failed", L"Couldn't start the updater (" + HresultText(hr) +
                               L"). Ask an administrator to run Owl Setup on this PC once more.");
  } else {
    GetSystemTimeAsFileTime(&g_updateAsked);
    SetAppPhase(L"starting", L"Getting ready", 1);
  }
}

// Follows the updater through update\status.txt (lines: state=, version=, message=, percent=).
void PollUpdateStatus() {
  if (AppUpdating() && g_appPhase != L"installing" && GetTickCount64() - g_updateNews > kAppUpdateSilentMs) {
    SetAppPhase(L"failed", L"The updater stopped answering, so the update may not have finished. Try again, or run Owl Setup as an administrator.");
    return;
  }
  const std::wstring path = ExeDir() + L"\\update\\status.txt";
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return;
  if (CompareFileTime(&a.ftLastWriteTime, &g_statusSeen) == 0) return;
  g_statusSeen = a.ftLastWriteTime;
  if (CompareFileTime(&a.ftLastWriteTime, &g_appStarted) <= 0) return;  // from before this copy opened
  const std::wstring text = owl::Widen(ReadBytes(path));
  if (text.empty()) {  // being replaced at this moment: look again next time
    g_statusSeen = {};
    return;
  }
  std::wstring state, version, message;
  int percent = -1;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find(L'\n', start);
    if (end == std::wstring::npos) end = text.size();
    std::wstring line = text.substr(start, end - start);
    if (!line.empty() && line.back() == L'\r') line.pop_back();
    if (StartsWith(line, L"state=")) state = line.substr(6);
    else if (StartsWith(line, L"version=")) version = line.substr(8);
    else if (StartsWith(line, L"message=")) message = line.substr(8);
    else if (StartsWith(line, L"percent=")) percent = _wtoi(line.c_str() + 8);
    start = end + 1;
  }
  if (state == L"installing") {  // every copy of Owl Manager on this PC closes, so its files can be replaced
    SetAppPhase(L"installing", message.empty() ? L"Installing Owl Manager " + version : message, percent);
    SetTimer(g_main, kAppUpdateCloseTimer, 2200, nullptr);  // time for the bar to finish
    return;
  }
  // The rest only matters to the copy that started this update.
  if (g_updateAsked.dwHighDateTime == 0 && g_updateAsked.dwLowDateTime == 0) return;
  if (CompareFileTime(&a.ftLastWriteTime, &g_updateAsked) < 0) return;
  if (state == L"checking" || state == L"downloading") {
    SetAppPhase(L"downloading", message.empty() ? L"Downloading Owl Manager " + (version.empty() ? g_appLatest : version) : message, percent);
  } else if (state == L"ready") {
    SetAppPhase(L"ready", message.empty() ? L"Checking it's a genuine NYMR release" : message, percent);
  } else if (state == L"applying") {
    SetAppPhase(L"applying", message, percent);
  } else if (state == L"current") {
    SetAppPhase(L"current", message.empty() ? L"This PC already has the newest Owl Manager." : message);
  } else if (state == L"failed") {
    SetAppPhase(L"failed", message.empty() ? L"The update didn't work." : message);
  }
}

// ---- Publishing a release (run on the publisher's PC; see tools\release.ps1)

std::string HexA(const BYTE* data, size_t size) {
  std::string out;
  for (wchar_t c : Hex(data, size)) out += static_cast<char>(c);
  return out;
}

bool WriteAllBytes(const std::wstring& path, const std::string& data) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
  CloseHandle(f);
  return ok;
}

// OwlManager.exe --sign <file>: writes <file>.sig, the signature Owl Setup checks.
int SignFile(const std::wstring& path) {
  LoadSigningKey();
  if (!g_signKey) return 2;
  std::string bytes = ReadBytes(path);
  if (bytes.empty()) return 3;
  BYTE hash[32], sig[64];
  ULONG len = 0;
  if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(bytes.data()),
                                 static_cast<ULONG>(bytes.size()), hash, 32)) ||
      !BCRYPT_SUCCESS(BCryptSignHash(g_signKey, nullptr, hash, 32, sig, sizeof(sig), &len, 0)) || len != 64) {
    return 4;
  }
  return WriteAllBytes(path + L".sig", HexA(sig, 64) + "\n") ? 0 : 5;
}

// OwlManager.exe --export-update-key <file>: writes src\release_key.h, the public half of
// this account's signing key (the one the room PCs already trust), for building Owl Setup.
int ExportReleaseKey(const std::wstring& path) {
  LoadSigningKey();
  if (!g_signKey || g_updateKeyHex.empty()) return 2;
  std::string key;
  for (wchar_t c : g_updateKeyHex) key += static_cast<char>(c);
  const std::string header =
      "// The public half of the key that signs Owl Manager releases, made on the publisher's PC with\n"
      "// OwlManager.exe --export-update-key. Owl Setup only installs an update from GitHub if it was\n"
      "// signed with the matching private key, which never leaves that PC.\n"
      "#pragma once\n"
      "#define OWL_RELEASE_KEY L\"" + key + "\"\n";
  return WriteAllBytes(path, header) ? 0 : 3;
}

// OwlManager.exe --test-update <report file>: checks GitHub and the newest release's
// signature the way the updater does, without installing anything.
int TestUpdate(const std::wstring& reportPath) {
  std::wstring report = L"this version: " OWL_VERSION_WSTR L"\nrelease key built in: ";
  report += owl::HaveReleaseKey() ? L"yes\n" : L"no\n";
  owl::Release release;
  std::wstring error;
  int code = 0;
  if (!owl::LatestRelease(release, error)) {
    report += L"latest release: couldn't read (" + error + L")\n";
    code = 2;
  } else {
    report += L"latest release: " + release.tag + L"\n";
    std::string exe, sig;
    std::wstring e1, e2;
    const bool got = owl::HttpGet(owl::AssetUrl(release.tag, owl::kSetupAsset), exe, e1) &&
                     owl::HttpGet(owl::AssetUrl(release.tag, std::wstring(owl::kSetupAsset) + L".sig"), sig, e2, 4096);
    if (!got) {
      report += L"download: failed (" + e1 + e2 + L")\n";
      code = 3;
    } else {
      report += L"download: " + std::to_wstring(exe.size()) + L" bytes\n";
      const bool ok = owl::VerifyRelease(exe, owl::Widen(sig));
      report += std::wstring(L"signature: ") + (ok ? L"good" : L"NOT VALID") + L"\n";
      if (!ok) code = 4;
    }
  }
  WriteAllBytes(reportPath, Utf8(report));
  return code;
}

// One-click TeamViewer: opens TeamViewer on this PC, connecting to a room PC's ID.
// TeamViewer asks for the password itself; the app never handles it.
void ConnectTeamViewer(const std::wstring& id) {
  if (id.size() < 6 || id.size() > 10 || id.find_first_not_of(L"0123456789") != std::wstring::npos) return;
  for (const KNOWNFOLDERID& folder : {FOLDERID_ProgramFiles, FOLDERID_ProgramFilesX86}) {
    PWSTR base = nullptr;
    std::wstring exe;
    if (SUCCEEDED(SHGetKnownFolderPath(folder, 0, nullptr, &base)) && base) exe = std::wstring(base) + L"\\TeamViewer\\TeamViewer.exe";
    CoTaskMemFree(base);
    if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_main, L"open", exe.c_str(), (L"-i " + id).c_str(), nullptr, SW_SHOWNORMAL)) <= 32) {
      Toast(L"TeamViewer couldn't be opened.");
    }
    return;
  }
  Toast(L"TeamViewer isn't installed on this PC.");
}

// Overnight Owl updates: while any are due or running, Windows doesn't put this PC to sleep
// (the screen can still turn off), and closing Owl Manager asks first.
void SetOvernight(int count) {
  g_overnight = count;
  SetThreadExecutionState(count > 0 ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);
}

// Buttons on the app's screen and title bar.
void HandleUiCommand(const std::wstring& cmd) {
  // Window buttons and "Forget saved password" work before signing in.
  if (cmd == L"min") { ShowWindow(g_main, SW_MINIMIZE); return; }
  if (cmd == L"max") { ShowWindow(g_main, IsZoomed(g_main) ? SW_RESTORE : SW_MAXIMIZE); return; }
  if (cmd == L"close") { PostMessageW(g_main, WM_CLOSE, 0, 0); return; }
  if (StartsWith(cmd, L"overnight:")) { SetOvernight(_wtoi(cmd.c_str() + 10)); return; }
  if (cmd == L"forgetlogin") { ForgetSavedLogin(); return; }
  // Owl Manager's own updates work whether or not you're signed in to the Nest.
  if (cmd == L"appupdate:install") { StartAppUpdate(); return; }
  if (cmd == L"appupdate:check") { CheckForAppUpdate(true); return; }
  if (cmd == L"appupdate:asked") { g_appAsked = true; return; }
  if (cmd == L"appupdate:download") {
    ShellExecuteW(nullptr, L"open", owl::ReleasesPage().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return;
  }
  if (cmd == L"appupdate:dismiss") {
    if (g_appPhase == L"failed" || g_appPhase == L"current") {
      g_appPhase.clear();
      g_appMessage.clear();
      PushState();
    }
    return;
  }
  if (cmd == L"keepsignedin:1" || cmd == L"keepsignedin:0") {
    SetKeepSignedIn(cmd.back() == L'1');
    PushState();
    return;
  }

  if (!g_signedIn) return;  // nothing else works until the Nest says you're signed in
  if (cmd == L"refresh") {
    Refresh();
  } else if (cmd == L"opennest") {
    OpenInNest(nullptr, false);
  } else if (cmd == L"back") {
    ApplyView(View::Manager);
    Refresh();
  } else if (StartsWith(cmd, L"health:") && cmd.size() < 4 * 1024 * 1024) {
    SaveHealth(cmd.substr(7));
  } else if (StartsWith(cmd, L"savereport:") && cmd.size() < 8 * 1024 * 1024) {
    SaveReport(cmd.substr(11));
  } else if (StartsWith(cmd, L"autosave:") && cmd.size() < 8 * 1024 * 1024) {
    AutoSaveReport(cmd.substr(9));
  } else if (StartsWith(cmd, L"setup:") && cmd.size() < 4096) {
    MakeRoomSetup(cmd.substr(6));
  } else if (cmd == L"flash") {  // a room PC was signed out: flash the taskbar button if the app isn't in front
    if (GetForegroundWindow() != g_main) {
      FLASHWINFO fw = {sizeof(fw), g_main, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
      FlashWindowEx(&fw);
    }
  } else if (StartsWith(cmd, L"connect:")) {
    ConnectTeamViewer(cmd.substr(8));
  } else if (StartsWith(cmd, L"runcheck:") && cmd.size() < 512) {
    QueueChecks(cmd.substr(9));
  } else if (cmd == L"signout") {
    SignOut();
  } else if (cmd == L"dismiss") {
    g_changes.clear();
    PushState();
  } else if (StartsWith(cmd, L"open:")) {
    OpenInNest(FindDevice(cmd.substr(5)), false);
  } else if (StartsWith(cmd, L"update:")) {
    StartUpdate(cmd.substr(7));  // presses Update in the Nest out of sight, then follows it
  } else if (StartsWith(cmd, L"openupdate:")) {
    const Device* d = FindDevice(cmd.substr(11));
    if (d && d->online) OpenInNest(d, true);  // the Nest page, Update button highlighted
  } else if (StartsWith(cmd, L"updatedismiss:")) {
    const std::wstring name = cmd.substr(14);
    g_updates.erase(std::remove_if(g_updates.begin(), g_updates.end(), [&](const OwlUpdate& u) {
      return u.name == name && (u.phase == L"done" || u.phase == L"failed");
    }), g_updates.end());
    PushState();
  } else if (StartsWith(cmd, L"copy:") && cmd.size() < 64 * 1024) {
    CopyToClipboard(cmd.substr(5));
  }
}

void HookUiEvents() {
  EventRegistrationToken token;

  g_ui->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
          [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            LPWSTR message = nullptr;
            if (FAILED(args->TryGetWebMessageAsString(&message)) || !message) return S_OK;
            const std::wstring cmd = message;
            CoTaskMemFree(message);
            if (cmd == L"ready") {
              g_uiReady = true;
              PushState();
              SendHealth();
              SendRooms();
              if (g_justUpdated) {
                g_justUpdated = false;
                Toast(L"Owl Manager has been updated to version " OWL_VERSION_WSTR L".");
              }
            } else {
              HandleUiCommand(cmd);
            }
            return S_OK;
          }).Get(),
      &token);

  // The screen is the app's own page only: it never goes to a website or opens windows.
  g_ui->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            LPWSTR uri = nullptr;
            std::wstring target;
            if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
              target = ToLower(uri);
              CoTaskMemFree(uri);
            }
            if (!StartsWith(target, L"about:") && !StartsWith(target, L"data:")) args->put_Cancel(TRUE);
            return S_OK;
          }).Get(),
      &token);

  g_ui->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            args->put_Handled(TRUE);
            return S_OK;
          }).Get(),
      &token);
}

void CreateUiView() {
  g_env->CreateCoreWebView2Controller(
      g_main,
      Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
          [](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
            if (FAILED(result) || !controller) {
              ShowWebView2Missing(result);
              return result;
            }
            g_uiController = controller;
            g_uiController->get_CoreWebView2(&g_ui);

            // Purple while it loads, so the title bar never flashes white.
            ComPtr<ICoreWebView2Controller2> controller2;
            if (SUCCEEDED(g_uiController.As(&controller2))) {
              controller2->put_DefaultBackgroundColor(
                  {255, 91, 92, 246});  // kBarColour
            }

            ComPtr<ICoreWebView2Settings> settings;
            if (SUCCEEDED(g_ui->get_Settings(&settings)) && settings) {
              settings->put_IsWebMessageEnabled(TRUE);
              settings->put_AreDevToolsEnabled(FALSE);
              settings->put_IsStatusBarEnabled(FALSE);
              settings->put_AreDefaultContextMenusEnabled(FALSE);
              settings->put_IsZoomControlEnabled(FALSE);
              // Lets the purple bar's "app-region: drag" area act as the window's title bar.
              ComPtr<ICoreWebView2Settings9> settings9;
              if (SUCCEEDED(settings.As(&settings9))) settings9->put_IsNonClientRegionSupportEnabled(TRUE);
            }

            HookUiEvents();
            g_ui->NavigateToString(LoadUiHtml().c_str());
            ApplyView(g_view);
            return S_OK;
          }).Get());
}

void CreateWebView() {
  std::wstring dataFolder;
  PWSTR localAppData = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
    dataFolder = std::wstring(localAppData) + L"\\NYMR Owl Manager";
    CoTaskMemFree(localAppData);
  }

  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, dataFolder.empty() ? nullptr : dataFolder.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(result) || !env) {
              ShowWebView2Missing(result);
              return result;
            }
            g_env = env;
            return env->CreateCoreWebView2Controller(
                g_main,
                Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [](HRESULT result2, ICoreWebView2Controller* controller) -> HRESULT {
                      if (FAILED(result2) || !controller) {
                        ShowWebView2Missing(result2);
                        return result2;
                      }
                      g_controller = controller;
                      g_controller->get_CoreWebView2(&g_webview);

                      ComPtr<ICoreWebView2Settings> settings;
                      if (SUCCEEDED(g_webview->get_Settings(&settings)) && settings) {
                        settings->put_IsWebMessageEnabled(TRUE);
                        settings->put_AreDevToolsEnabled(FALSE);
                        settings->put_IsStatusBarEnabled(FALSE);
                        // Remember my login: Edge offers to save the Nest email and password
                        // (stored encrypted for your Windows account, never read by the app).
                        ComPtr<ICoreWebView2Settings4> settings4;
                        if (SUCCEEDED(settings.As(&settings4))) {
                          settings4->put_IsPasswordAutosaveEnabled(TRUE);
                        }
                      }

                      HookWebViewEvents();
                      ApplyView(View::SignIn);
                      // Straight to the Devices page: if you're still signed in, that's where
                      // you land; if not, the Nest sends you to its sign-in page.
                      g_webview->Navigate(g_keepSignedIn ? kDevicesUrl : kLoginUrl);
                      CreateUiView();
                      return S_OK;
                    }).Get());
          }).Get());

  if (FAILED(hr)) ShowWebView2Missing(hr);
}

// ---------------------------------------------------------------- window

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE:
      g_main = hwnd;
      // Re-run WM_NCCALCSIZE so the Windows title bar is removed from the start.
      SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
      ApplyView(View::SignIn);
      LoadKeepSignedIn();
      StartRoomReceiver();
      CreateWebView();
      // Owl Manager's own updates: watch the updater, and look on GitHub soon after opening.
      GetSystemTimeAsFileTime(&g_appStarted);
      g_canSelfUpdate = DetectSelfUpdate();
      SetTimer(hwnd, kAppUpdateStatusTimer, kAppUpdateStatusMs, nullptr);
      SetTimer(hwnd, kAppUpdateCheckTimer, kAppUpdateFirstCheckMs, nullptr);
      return 0;

    case WM_APP_APPUPDATE:  // GitHub answered
      OnAppUpdateChecked(reinterpret_cast<AppUpdateCheck*>(lParam));
      return 0;

    case WM_APP_ROOMCHECK:  // a room PC sent its results
      SendRooms();
      return 0;
    case WM_APP_LIVERESULT:  // a room PC answered "Check now"
      SendLiveResults();
      return 0;

    // No Windows title bar: the client area starts at the very top of the window.
    // The side and bottom resize borders stay as Windows draws them.
    case WM_NCCALCSIZE:
      if (wParam) {
        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
        const LONG top = p->rgrc[0].top;
        const LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
        p->rgrc[0].top = top;
        if (IsZoomed(hwnd)) {
          // A maximised window hangs over the screen edge by its frame; keep the bar on screen.
          const UINT dpi = GetDpiForWindow(hwnd);
          p->rgrc[0].top += GetSystemMetricsForDpi(SM_CYFRAME, dpi) +
                            GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        }
        return r;
      }
      break;

    // The thin purple strip above the bar resizes the window from its top edge.
    case WM_NCHITTEST: {
      const LRESULT hit = DefWindowProcW(hwnd, msg, wParam, lParam);
      if (hit != HTCLIENT || IsZoomed(hwnd)) return hit;
      POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ScreenToClient(hwnd, &pt);
      if (pt.y >= Scale(kResizeStrip)) return hit;
      RECT rc;
      GetClientRect(hwnd, &rc);
      const int corner = Scale(16);
      if (pt.x < corner) return HTTOPLEFT;
      if (pt.x >= rc.right - corner) return HTTOPRIGHT;
      return HTTOP;
    }

    case WM_SIZE:
      Layout();
      PushState();  // the maximise button shows "restore" when maximised
      return 0;
    case WM_MOVE:
      if (g_controller) g_controller->NotifyParentWindowPositionChanged();
      if (g_uiController) g_uiController->NotifyParentWindowPositionChanged();
      return 0;
    case WM_DPICHANGED: {
      const RECT* r = reinterpret_cast<const RECT*>(lParam);
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_TIMER:
      if (wParam == kAppUpdateCheckTimer) {
        SetTimer(hwnd, kAppUpdateCheckTimer, kAppUpdateCheckMs, nullptr);  // then every 6 hours
        CheckForAppUpdate(false);
        return 0;
      }
      if (wParam == kAppUpdateStatusTimer) {
        PollUpdateStatus();
        return 0;
      }
      if (wParam == kAppUpdateCloseTimer) {  // the updater is about to replace this program
        KillTimer(hwnd, kAppUpdateCloseTimer);
        DestroyWindow(hwnd);
        return 0;
      }
      if (wParam == kRefreshTimeoutTimer) {
        KillTimer(hwnd, kRefreshTimeoutTimer);
        if (!g_pressing.empty()) {
          OnUpdatePressed(L'0');  // the Owl's page never answered
        } else if (g_refreshPending) {
          g_refreshPending = false;
          SetStatus(L"Timed out reading the Nest. Check your connection, then press Refresh.");
        }
      } else if ((wParam == kAutoRefreshTimer || wParam == kUpdatePollTimer) && g_view == View::Manager &&
                 !g_refreshPending && g_pressing.empty()) {
        Refresh();
      }
      return 0;
    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
      mmi->ptMinTrackSize.x = 900;
      mmi->ptMinTrackSize.y = 520;
      return 0;
    }
    case WM_CLOSE:
      if (g_overnight > 0 &&
          MessageBoxW(hwnd, L"Owl updates are running or due tonight, and they only happen while Owl Manager is open.\n\nClose it anyway?",
                      L"Owl Manager", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return 0;
      }
      break;  // Windows closes the window
    case WM_DESTROY:
      KillTimer(hwnd, kAutoRefreshTimer);
      KillTimer(hwnd, kUpdatePollTimer);
      KillTimer(hwnd, kAppUpdateCheckTimer);
      KillTimer(hwnd, kAppUpdateStatusTimer);
      StopRoomReceiver();
      if (g_uiController) g_uiController->Close();
      if (g_controller) g_controller->Close();
      g_ui.Reset();
      g_uiController.Reset();
      g_webview.Reset();
      g_controller.Reset();
      g_env.Reset();
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

  // Publishing commands (no window), and the updater's note that it reopened us.
  {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args(argv, argv + argc);
    LocalFree(argv);
    for (size_t i = 1; i < args.size(); ++i) {
      const bool hasValue = i + 1 < args.size();
      if (args[i] == L"--sign" && hasValue) return SignFile(args[i + 1]);
      if (args[i] == L"--export-update-key" && hasValue) return ExportReleaseKey(args[i + 1]);
      if (args[i] == L"--test-update" && hasValue) return TestUpdate(args[i + 1]);
      if (args[i] == L"--updated") g_justUpdated = true;
    }
  }

  g_barBrush = CreateSolidBrush(kBarColour);  // the resize strip above the purple bar

  WNDCLASSEXW wc = {sizeof(wc)};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = g_barBrush;
  // The owl icon (resource 1) on the taskbar and Alt+Tab.
  wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                           GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
  wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                             GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
  wc.lpszClassName = L"NymrOwlManagerWindow";
  RegisterClassExW(&wc);

  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, kAppTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              CW_USEDEFAULT, CW_USEDEFAULT, 1180, 760, nullptr, nullptr, instance, nullptr);
  if (!hwnd) return 1;
  ShowWindow(hwnd, showCmd);
  UpdateWindow(hwnd);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  DeleteObject(g_barBrush);
  CoUninitialize();
  return static_cast<int>(msg.wParam);
}
