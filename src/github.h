// Owl Manager updates from GitHub Releases, shared by OwlManager.exe and Owl Setup.
//
// Each release (tag "v1.4.0") has two files:
//   OwlSetup.exe      the installer
//   OwlSetup.exe.sig  its ECDSA P-256 signature (hex) over the SHA-256 of OwlSetup.exe,
//                     made with the signing key on the publisher's PC (OwlManager.exe --sign)
// Owl Setup only installs an update whose signature matches OWL_RELEASE_KEY, which is
// built into it (src/release_key.h, made by OwlManager.exe --export-update-key).
#pragma once

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <functional>
#include <string>
#include <vector>

#if __has_include("release_key.h")
#include "release_key.h"
#endif
#ifndef OWL_RELEASE_KEY
#define OWL_RELEASE_KEY L""
#endif

namespace owl {

inline const wchar_t kRepo[] = L"TomBoldNYMR/nymr-owl-manager";
inline const wchar_t kSetupAsset[] = L"OwlSetup.exe";
inline const wchar_t kUpdateTask[] = L"NYMR Owl Manager Updater";

inline std::wstring ReleasesPage() { return std::wstring(L"https://github.com/") + kRepo + L"/releases/latest"; }
inline std::wstring LatestApi() { return std::wstring(L"https://api.github.com/repos/") + kRepo + L"/releases/latest"; }
inline std::wstring AssetUrl(const std::wstring& tag, const std::wstring& name) {
  return std::wstring(L"https://github.com/") + kRepo + L"/releases/download/" + tag + L"/" + name;
}

// "v1.4.0" or "1.4.0.0" -> a number that compares in version order.
inline unsigned long long VersionNumber(const std::wstring& v) {
  unsigned a = 0, b = 0, c = 0, d = 0;
  const wchar_t* s = v.c_str();
  if (*s == L'v' || *s == L'V') ++s;
  swscanf_s(s, L"%u.%u.%u.%u", &a, &b, &c, &d);
  return (static_cast<unsigned long long>(a & 0xffff) << 48) | (static_cast<unsigned long long>(b & 0xffff) << 32) |
         (static_cast<unsigned long long>(c & 0xffff) << 16) | (d & 0xffff);
}

inline std::wstring Widen(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// Downloads a URL over HTTPS (following GitHub's redirects to its file servers).
// progress(bytes so far, total) is called as it goes; total is 0 if the server doesn't say.
inline bool HttpGet(const std::wstring& url, std::string& body, std::wstring& error, size_t maxBytes = 64 * 1024 * 1024,
                    const std::function<void(size_t, size_t)>& progress = {}) {
  body.clear();
  URL_COMPONENTS u = {sizeof(u)};
  wchar_t host[256] = {}, path[2048] = {};
  u.lpszHostName = host;
  u.dwHostNameLength = static_cast<DWORD>(std::size(host));
  u.lpszUrlPath = path;
  u.dwUrlPathLength = static_cast<DWORD>(std::size(path));
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) {
    error = L"bad address";
    return false;
  }
  HINTERNET session = WinHttpOpen(L"NYMR-Owl-Manager", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET connect = session ? WinHttpConnect(session, host, u.nPort, 0) : nullptr;
  HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                                   WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                              : nullptr;
  bool ok = false;
  if (request) {
    WinHttpSetTimeouts(request, 15000, 15000, 30000, 60000);
    const wchar_t headers[] = L"Accept: application/vnd.github+json, application/octet-stream\r\n";
    DWORD status = 0, size = sizeof(status);
    if (WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr) &&
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &size, WINHTTP_NO_HEADER_INDEX)) {
      if (status == 200) {
        ok = true;
        DWORD total = 0, totalSize = sizeof(total);
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                 &total, &totalSize, WINHTTP_NO_HEADER_INDEX)) {
          total = 0;
        }
        for (;;) {
          DWORD avail = 0;
          if (!WinHttpQueryDataAvailable(request, &avail)) {
            ok = false;
            break;
          }
          if (!avail) break;
          const size_t at = body.size();
          if (at + avail > maxBytes) {
            ok = false;
            error = L"the file is too big";
            break;
          }
          body.resize(at + avail);
          DWORD read = 0;
          if (!WinHttpReadData(request, body.data() + at, avail, &read)) {
            ok = false;
            break;
          }
          body.resize(at + read);
          if (progress) progress(body.size(), total);
        }
        if (!ok && error.empty()) error = L"the download stopped part way";
      } else {
        error = status == 404 ? L"not found on GitHub" : L"GitHub answered " + std::to_wstring(status);
      }
    } else {
      error = L"couldn't reach GitHub (error " + std::to_wstring(GetLastError()) + L")";
    }
  } else {
    error = L"couldn't reach GitHub (error " + std::to_wstring(GetLastError()) + L")";
  }
  if (request) WinHttpCloseHandle(request);
  if (connect) WinHttpCloseHandle(connect);
  if (session) WinHttpCloseHandle(session);
  return ok;
}

// The text of a string field in GitHub's JSON, e.g. JsonText(json, "tag_name").
inline std::wstring JsonText(const std::string& json, const char* key) {
  const std::string pattern = std::string("\"") + key + "\"";
  size_t at = json.find(pattern);
  if (at == std::string::npos) return L"";
  at = json.find(':', at + pattern.size());
  if (at == std::string::npos) return L"";
  at = json.find_first_not_of(" \t\r\n", at + 1);
  if (at == std::string::npos || json[at] != '"') return L"";
  std::string out;
  for (size_t i = at + 1; i < json.size(); ++i) {
    char c = json[i];
    if (c == '"') break;
    if (c == '\\' && i + 1 < json.size()) {
      c = json[++i];
      if (c == 'n') out += '\n';
      else if (c == 't') out += '\t';
      else if (c == 'r') continue;
      else if (c == 'u' && i + 4 < json.size()) {
        const unsigned cp = std::stoul(json.substr(i + 1, 4), nullptr, 16);
        i += 4;
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
      } else out += c;
      continue;
    }
    out += c;
  }
  return Widen(out);
}

struct Release {
  std::wstring tag;    // "v1.4.0"
  std::wstring notes;  // the release description
};

inline bool LatestRelease(Release& r, std::wstring& error) {
  std::string json;
  if (!HttpGet(LatestApi(), json, error, 1024 * 1024)) return false;
  r.tag = JsonText(json, "tag_name");
  r.notes = JsonText(json, "body");
  if (r.tag.empty()) {
    error = L"no release found";
    return false;
  }
  return true;
}

inline std::vector<BYTE> FromHex(const std::wstring& hex) {
  std::vector<BYTE> out;
  if (hex.size() % 2) return out;
  for (size_t i = 0; i < hex.size(); i += 2) {
    const wchar_t pair[3] = {hex[i], hex[i + 1], 0};
    wchar_t* end = nullptr;
    const unsigned long v = wcstoul(pair, &end, 16);
    if (end != pair + 2) return {};
    out.push_back(static_cast<BYTE>(v));
  }
  return out;
}

// Does signatureHex (from OwlSetup.exe.sig) sign these bytes with the release key?
inline bool VerifyRelease(const std::string& data, std::wstring signatureHex) {
  while (!signatureHex.empty() && iswspace(signatureHex.back())) signatureHex.pop_back();
  const std::vector<BYTE> blob = FromHex(OWL_RELEASE_KEY), sig = FromHex(signatureHex);
  if (blob.size() != sizeof(BCRYPT_ECCKEY_BLOB) + 64 || sig.size() != 64) return false;
  BYTE hash[32];
  if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                 static_cast<ULONG>(data.size()), hash, 32))) {
    return false;
  }
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_KEY_HANDLE key = nullptr;
  bool ok = false;
  if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)) &&
      BCRYPT_SUCCESS(BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, const_cast<BYTE*>(blob.data()),
                                         static_cast<ULONG>(blob.size()), 0))) {
    ok = BCRYPT_SUCCESS(BCryptVerifySignature(key, nullptr, hash, 32, const_cast<BYTE*>(sig.data()),
                                              static_cast<ULONG>(sig.size()), 0));
  }
  if (key) BCryptDestroyKey(key);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  return ok;
}

inline bool HaveReleaseKey() { return wcslen(OWL_RELEASE_KEY) > 0; }

}  // namespace owl
