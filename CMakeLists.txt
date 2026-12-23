cmake_minimum_required(VERSION 3.20)
project(OwlManager LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Microsoft Edge WebView2 SDK, downloaded from NuGet when you first build.
set(WEBVIEW2_VERSION "1.0.4402.50")
include(FetchContent)
FetchContent_Declare(
  webview2
  URL "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/${WEBVIEW2_VERSION}"
  DOWNLOAD_NAME "webview2.zip"
)
FetchContent_MakeAvailable(webview2)

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(WEBVIEW2_ARCH "x64")
else()
  set(WEBVIEW2_ARCH "x86")
endif()

add_executable(OwlManager WIN32 src/main.cpp src/app.rc)

# The Owl Manager screen (src/ui.html) and icon are built into the .exe (see below).

target_include_directories(OwlManager PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${webview2_SOURCE_DIR}/build/native/include")

target_link_libraries(OwlManager PRIVATE
  "${webview2_SOURCE_DIR}/build/native/${WEBVIEW2_ARCH}/WebView2LoaderStatic.lib"
  ole32 oleaut32 shell32 user32 gdi32 advapi32 comctl32 version ws2_32 bcrypt crypt32 winhttp taskschd)

target_compile_definitions(OwlManager PRIVATE UNICODE _UNICODE NOMINMAX)
# The C++ runtime is built in, so other PCs need nothing else installed.
set_property(TARGET OwlManager PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set_source_files_properties(src/app.rc PROPERTIES
  OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui.html;${CMAKE_CURRENT_SOURCE_DIR}/src/owl.ico;${CMAKE_CURRENT_SOURCE_DIR}/src/version.h")

if(MSVC)
  target_compile_options(OwlManager PRIVATE /W4 /EHsc /utf-8)
endif()

# NYMR Owl Room Check: the small program for the meeting-room PCs (src/agent). It is
# built next to OwlManager.exe, which copies it into the "Room PC setup" folder.
# The C++ runtime is built in, so the room PCs need nothing else installed.
add_executable(OwlRoomCheck
  src/agent/room_check.cpp src/agent/room_check.rc src/agent/room_check.manifest)
set_property(TARGET OwlRoomCheck PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_compile_definitions(OwlRoomCheck PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
  target_compile_options(OwlRoomCheck PRIVATE /W4 /EHsc /utf-8)
endif()
add_dependencies(OwlManager OwlRoomCheck)
set_source_files_properties(src/agent/room_check.rc PROPERTIES
  OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/owl.ico;${CMAKE_CURRENT_SOURCE_DIR}/src/version.h")

# NYMR Owl Setup: one installer for both kinds of PC (src/setup). OwlSetupStub.exe is the
# installer on its own; owlpack then puts OwlManager.exe and OwlRoomCheck.exe inside a copy
# of it, "Owl Setup.exe", next to OwlManager.exe.
add_executable(OwlSetupStub WIN32
  src/setup/setup.cpp src/setup/setup.rc src/setup/setup.manifest)
set_source_files_properties(src/setup/setup.rc PROPERTIES
  OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/setup/setup.html;${CMAKE_CURRENT_SOURCE_DIR}/src/owl.ico;${CMAKE_CURRENT_SOURCE_DIR}/src/version.h")
set_property(TARGET OwlSetupStub PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_include_directories(OwlSetupStub PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${webview2_SOURCE_DIR}/build/native/include")
target_link_libraries(OwlSetupStub PRIVATE
  "${webview2_SOURCE_DIR}/build/native/${WEBVIEW2_ARCH}/WebView2LoaderStatic.lib"
  ole32 oleaut32 shell32 user32 gdi32 advapi32 comctl32 secur32 version uuid bcrypt winhttp taskschd wtsapi32 userenv)
target_compile_definitions(OwlSetupStub PRIVATE UNICODE _UNICODE NOMINMAX)
if(MSVC)
  target_compile_options(OwlSetupStub PRIVATE /W4 /EHsc /utf-8)
  # Its screen runs as whoever opened it; it asks Windows for an administrator when they press Install.
  target_link_options(OwlSetupStub PRIVATE "/MANIFESTUAC:level='asInvoker' uiAccess='false'")
endif()

add_executable(owlpack src/setup/pack.cpp)
target_compile_definitions(owlpack PRIVATE UNICODE _UNICODE)

add_custom_target(OwlSetup ALL
  COMMAND owlpack "$<TARGET_FILE:OwlSetupStub>" "$<TARGET_FILE_DIR:OwlManager>/Owl Setup.exe"
          "$<TARGET_FILE:OwlManager>" "$<TARGET_FILE:OwlRoomCheck>"
  COMMENT "Making Owl Setup.exe")
add_dependencies(OwlSetup OwlSetupStub owlpack OwlManager OwlRoomCheck)
