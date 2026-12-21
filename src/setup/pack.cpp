// owlpack: a build-time helper (not installed anywhere). It makes "Owl Setup.exe" by
// copying OwlSetupStub.exe and putting OwlManager.exe and OwlRoomCheck.exe inside it as
// resources 201 and 202, which Owl Setup installs from.
//
//   owlpack <OwlSetupStub.exe> <Owl Setup.exe> <OwlManager.exe> <OwlRoomCheck.exe>

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

static std::vector<char> ReadAll(const wchar_t* path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<char>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

int wmain(int argc, wchar_t** argv) {
  if (argc != 5) {
    fwprintf(stderr, L"usage: owlpack <stub.exe> <out.exe> <OwlManager.exe> <OwlRoomCheck.exe>\n");
    return 2;
  }
  if (!CopyFileW(argv[1], argv[2], FALSE)) {
    fwprintf(stderr, L"owlpack: could not copy %s to %s (error %lu)\n", argv[1], argv[2], GetLastError());
    return 1;
  }
  HANDLE u = BeginUpdateResourceW(argv[2], FALSE);
  if (!u) {
    fwprintf(stderr, L"owlpack: could not open %s (error %lu)\n", argv[2], GetLastError());
    return 1;
  }
  const WORD lang = MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL);
  for (int i = 0; i < 2; ++i) {
    std::vector<char> data = ReadAll(argv[3 + i]);
    if (data.empty() ||
        !UpdateResourceW(u, RT_RCDATA, MAKEINTRESOURCEW(201 + i), lang, data.data(), static_cast<DWORD>(data.size()))) {
      fwprintf(stderr, L"owlpack: could not add %s (error %lu)\n", argv[3 + i], GetLastError());
      EndUpdateResourceW(u, TRUE);
      return 1;
    }
  }
  if (!EndUpdateResourceW(u, FALSE)) {
    fwprintf(stderr, L"owlpack: could not save %s (error %lu)\n", argv[2], GetLastError());
    return 1;
  }
  wprintf(L"owlpack: made %s\n", argv[2]);
  return 0;
}
