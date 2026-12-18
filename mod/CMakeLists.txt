cmake_minimum_required(VERSION 3.24)
project(AMExclusive VERSION 0.3.18 LANGUAGES CXX RC)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "AMExclusive supports Windows x64 only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Explicit build/run only: this probe acquires the default audio endpoint.
add_executable(am_exclusive_drain_probe EXCLUDE_FROM_ALL
  tests/WasapiDrainProbe.cpp src/audio_v2/WasapiExclusiveSink.cpp)
target_include_directories(am_exclusive_drain_probe PRIVATE src)
target_compile_definitions(am_exclusive_drain_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_drain_probe PRIVATE ole32 uuid avrt)

# Explicit build/run only: RAAT wire-format self test (offline, no device).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/RaatSelfTest.cpp")
  add_executable(am_exclusive_raat_selftest EXCLUDE_FROM_ALL
    tests/RaatSelfTest.cpp
    src/audio_v2/DlnaLog.cpp
    src/audio_v2/RaatDiscovery.cpp
    src/audio_v2/RaatProtocol.cpp
    src/audio_v2/RaatScripts.cpp
    src/audio_v2/RaatScripts.rc
    src/audio_v2/RaatSink.cpp)
  target_include_directories(am_exclusive_raat_selftest PRIVATE src)
  target_compile_definitions(am_exclusive_raat_selftest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_link_libraries(am_exclusive_raat_selftest PRIVATE ws2_32 ole32 uuid windowscodecs iphlpapi)
endif()

# Explicit build/run only: drives DlnaSink + a synthetic PCM source against a
# local OpenHome renderer (tools/oh_test_renderer.py) to validate the whole
# control-point + stream-server chain without Apple Music / broker / UI.
add_executable(am_exclusive_dlna_selftest EXCLUDE_FROM_ALL
  tests/DlnaSelfTest.cpp
  src/audio_v2/DlnaControlClient.cpp
  src/audio_v2/DlnaLog.cpp
  src/audio_v2/DlnaResolve.cpp
  src/audio_v2/DlnaSink.cpp
  src/audio_v2/FlacEncoder.cpp
  src/audio_v2/DlnaStreamServer.cpp
  src/UpnpXml.cpp)
target_include_directories(am_exclusive_dlna_selftest PRIVATE src)
target_compile_definitions(am_exclusive_dlna_selftest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_dlna_selftest PRIVATE ole32 oleaut32 uuid ws2_32 winhttp
  msxml6 iphlpapi)

include(FetchContent)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/minhook/CMakeLists.txt")
  FetchContent_Declare(
    minhook
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/minhook"
  )
else()
  FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG v1.3.4
    GIT_SHALLOW TRUE
  )
endif()
FetchContent_MakeAvailable(minhook)

# Fallback only: Build-Mod.ps1 resolves the installed package dynamically and
# passes -DAPPLE_MUSIC_PACKAGE_DIR. Update this default when the verified
# package changes; anyone building by hand can override the cache variable.
set(APPLE_MUSIC_PACKAGE_DIR
    "C:/Program Files/WindowsApps/AppleInc.AppleMusicWin_1.1795.14598.0_x64__nzyj5cx40ttqa"
    CACHE PATH "Supported Apple Music package used to generate WinUI projections")
find_program(CPPWINRT_EXECUTABLE cppwinrt.exe)
if(NOT CPPWINRT_EXECUTABLE)
  file(GLOB CPPWINRT_CANDIDATES
    "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/cppwinrt.exe")
  if(CPPWINRT_CANDIDATES)
    list(SORT CPPWINRT_CANDIDATES COMPARE NATURAL ORDER DESCENDING)
    list(GET CPPWINRT_CANDIDATES 0 CPPWINRT_EXECUTABLE)
  endif()
endif()
if(NOT CPPWINRT_EXECUTABLE)
  message(FATAL_ERROR "cppwinrt.exe was not found in the Windows SDK")
endif()

set(WINRT_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_command(
  OUTPUT "${WINRT_GENERATED_DIR}/winrt/Microsoft.UI.Xaml.h"
  COMMAND "${CPPWINRT_EXECUTABLE}"
          -input "${APPLE_MUSIC_PACKAGE_DIR}"
          -reference sdk
          -output "${WINRT_GENERATED_DIR}"
          -overwrite -base
  DEPENDS "${APPLE_MUSIC_PACKAGE_DIR}/Microsoft.UI.Xaml.winmd"
  VERBATIM)
add_custom_target(generate_winui_projection
  DEPENDS "${WINRT_GENERATED_DIR}/winrt/Microsoft.UI.Xaml.h")

set(AM_AUDIO_CORE_SOURCES
  src/audio_v2/AsioExclusiveSink.cpp
  src/audio_v2/AudioCoreCoordinator.cpp
  src/audio_v2/AudioCoreRuntime.cpp
  src/audio_v2/DlnaControlClient.cpp
  src/audio_v2/DlnaLog.cpp
  src/audio_v2/DlnaResolve.cpp
  src/audio_v2/DlnaSink.cpp
  src/audio_v2/FlacEncoder.cpp
  src/audio_v2/DlnaStreamServer.cpp
  src/audio_v2/NativeRenderGateProxy.cpp
  src/audio_v2/RaatDiscovery.cpp
  src/audio_v2/RaatProtocol.cpp
  src/audio_v2/RaatScripts.cpp
  src/audio_v2/RaatScripts.rc
  src/audio_v2/RaatSink.cpp
  src/audio_v2/RemoteSink.cpp
  src/audio_v2/ResampledPcmSource.cpp
  src/audio_v2/WasapiExclusiveSink.cpp
  src/UpnpXml.cpp)
add_library(am_exclusive_hook SHARED
  src/HookDll.cpp
  src/IpcTransport.cpp
  src/LocalOutputDevices.cpp
  src/LosslessQualityLock.cpp
  ${AM_AUDIO_CORE_SOURCES})
target_include_directories(am_exclusive_hook PRIVATE
  src "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/rigtorp-SPSCQueue/include")
target_compile_definitions(am_exclusive_hook PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_hook PRIVATE minhook ole32 oleaut32 uuid windowscodecs advapi32 avrt
  ws2_32 winhttp msxml6 bcrypt iphlpapi)
set_target_properties(am_exclusive_hook PROPERTIES OUTPUT_NAME "am-exclusive-hook")

# Replays Apple callback order with synthetic PCM. Stops before opening a device.
add_executable(am_exclusive_graph_selftest EXCLUDE_FROM_ALL
  tests/GraphSelfTest.cpp ${AM_AUDIO_CORE_SOURCES})
target_include_directories(am_exclusive_graph_selftest PRIVATE
  src "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/rigtorp-SPSCQueue/include")
target_compile_definitions(am_exclusive_graph_selftest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_graph_selftest PRIVATE ole32 oleaut32 uuid windowscodecs advapi32
  avrt ws2_32 winhttp msxml6 bcrypt iphlpapi)

add_library(am_exclusive_ui SHARED src/UiAdapter.cpp src/IpcTransport.cpp
  src/LocalOutputDevices.cpp)
add_dependencies(am_exclusive_ui generate_winui_projection)
target_include_directories(am_exclusive_ui PRIVATE src "${WINRT_GENERATED_DIR}")
target_compile_definitions(am_exclusive_ui PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_ui PRIVATE advapi32 ole32 runtimeobject windowsapp iphlpapi ws2_32)
set_target_properties(am_exclusive_ui PROPERTIES OUTPUT_NAME "am-exclusive-ui")

# "HiFi player" engine: owns WASAPI exclusive / ASIO / DLNA in its own process
# and drains the shared ring written by the hook. No UI, no Apple Music
# knowledge. The DLNA stack (SOAP client, HTTP stream server, FLAC encoder)
# rides along so network playback also leaves the Apple Music process.
add_executable(am_exclusive_audiohost
  src/AudioHost.cpp
  src/UpnpXml.cpp
  src/audio_v2/AsioExclusiveSink.cpp
  src/audio_v2/DlnaControlClient.cpp
  src/audio_v2/DlnaLog.cpp
  src/audio_v2/DlnaResolve.cpp
  src/audio_v2/DlnaSink.cpp
  src/audio_v2/DlnaStreamServer.cpp
  src/audio_v2/FlacEncoder.cpp
  src/audio_v2/RaatDiscovery.cpp
  src/audio_v2/RaatProtocol.cpp
  src/audio_v2/RaatScripts.cpp
  src/audio_v2/RaatScripts.rc
  src/audio_v2/RaatSink.cpp
  src/audio_v2/WasapiExclusiveSink.cpp)
target_include_directories(am_exclusive_audiohost PRIVATE src)
target_compile_definitions(am_exclusive_audiohost PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_audiohost PRIVATE ole32 oleaut32 uuid windowscodecs advapi32
  avrt ws2_32 winhttp msxml6 bcrypt iphlpapi winmm)
set_target_properties(am_exclusive_audiohost PROPERTIES OUTPUT_NAME "am-exclusive-audiohost")

add_executable(am_exclusive_media_control src/MediaSessionControl.cpp)
target_compile_definitions(am_exclusive_media_control PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_media_control PRIVATE ole32 runtimeobject windowsapp)

add_executable(am_exclusive_remote
  src/remote/Main.cpp
  src/remote/MediaController.cpp
  src/remote/RemoteServer.cpp
  src/remote/AmPluginClient.cpp
  src/IpcTransport.cpp
  src/LocalOutputDevices.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/tinf/tinflate.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/tinf/adler32.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/tinf/tinfzlib.c)
target_include_directories(am_exclusive_remote PRIVATE
  src
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/cpp-httplib
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nlohmann
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/tinf)
target_compile_definitions(am_exclusive_remote PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_remote PRIVATE advapi32 ole32 oleaut32 runtimeobject windowsapp ws2_32 crypt32 winhttp user32 shell32 bcrypt)
set_target_properties(am_exclusive_remote PROPERTIES OUTPUT_NAME "am-exclusive-remote")

add_executable(am_exclusive_broker
  src/Broker.cpp
  src/DlnaDiscovery.cpp
  src/audio_v2/RaatDiscovery.cpp
  src/audio_v2/RaatProtocol.cpp
  src/IpcTransport.cpp
  src/UpnpXml.cpp)
target_include_directories(am_exclusive_broker PRIVATE src)
target_compile_definitions(am_exclusive_broker PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(am_exclusive_broker PRIVATE advapi32 ole32 oleaut32 comctl32
  ws2_32 winhttp iphlpapi msxml6)
set_target_properties(am_exclusive_broker PROPERTIES OUTPUT_NAME "am-exclusive-broker")
add_custom_command(TARGET am_exclusive_broker POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/config/am-exclusive.ini
          $<TARGET_FILE_DIR:am_exclusive_broker>/am-exclusive.ini)

if(MSVC)
  target_compile_options(am_exclusive_hook PRIVATE /W4 /permissive- /EHsc /guard:cf /wd4324)
  target_compile_options(am_exclusive_ui PRIVATE /W4 /permissive- /EHsc /guard:cf /utf-8)
  target_compile_options(am_exclusive_media_control PRIVATE /W4 /permissive- /EHsc /guard:cf)
  target_compile_options(am_exclusive_remote PRIVATE /W4 /permissive- /EHsc /utf-8)
  target_compile_options(am_exclusive_broker PRIVATE /W4 /permissive- /EHsc /guard:cf /utf-8)
  target_compile_options(am_exclusive_audiohost PRIVATE /W4 /permissive- /EHsc /guard:cf /utf-8)
  target_link_options(am_exclusive_hook PRIVATE /guard:cf)
  target_link_options(am_exclusive_ui PRIVATE /guard:cf)
  target_link_options(am_exclusive_media_control PRIVATE /guard:cf)
  target_link_options(am_exclusive_remote PRIVATE /guard:cf /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
  target_link_options(am_exclusive_broker PRIVATE
    /guard:cf /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup
    "/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'")

  # v0.3.5-tune: whole-program optimization plus AVX2 codegen for the audio
  # components. The reference CPU is a 13th-gen Core (Raptor Lake): AVX2 is
  # available, AVX-512 is fused off on consumer parts, so /arch:AVX2 is the
  # highest level that cannot fault at runtime. /GL requires /LTCG at link
  # time and is compatible with /guard:cf. The setup stub is left alone so the
  # installer keeps its original size and startup behaviour.
  foreach(tgt am_exclusive_hook am_exclusive_audiohost am_exclusive_broker
              am_exclusive_ui am_exclusive_remote am_exclusive_media_control)
    target_compile_options(${tgt} PRIVATE /arch:AVX2 /GL)
    target_link_options(${tgt} PRIVATE /LTCG)
  endforeach()
endif()

# Single-file setup. Only the fixed production payload and installer support
# files listed by Generate-SetupResources.ps1 can be embedded.
find_program(POWERSHELL_EXECUTABLE powershell.exe REQUIRED)
set(SETUP_RESOURCE_FILE
    "${CMAKE_CURRENT_BINARY_DIR}/generated/setup/AMExclusive-Setup.rc")
add_custom_command(
  OUTPUT "${SETUP_RESOURCE_FILE}"
  COMMAND "${POWERSHELL_EXECUTABLE}"
          -NoLogo -NoProfile -ExecutionPolicy Bypass
          -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Generate-SetupResources.ps1"
          -OutputFile "${SETUP_RESOURCE_FILE}"
          -PayloadDirectory "$<TARGET_FILE_DIR:am_exclusive_broker>"
          -ScriptDirectory "${CMAKE_CURRENT_SOURCE_DIR}/scripts"
          -RepositoryRoot "${CMAKE_CURRENT_SOURCE_DIR}/.."
  DEPENDS
    am_exclusive_broker
    am_exclusive_media_control
    am_exclusive_hook
    am_exclusive_ui
    am_exclusive_remote
    "${CMAKE_CURRENT_SOURCE_DIR}/config/am-exclusive.ini"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Generate-SetupResources.ps1"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Install-Mod.ps1"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Uninstall-Mod.ps1"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Register-Companion.ps1"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Uninstall.cmd"
    "${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE"
    "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md"
  VERBATIM)
set_source_files_properties("${SETUP_RESOURCE_FILE}" PROPERTIES GENERATED TRUE)
add_custom_target(am_exclusive_setup_resources DEPENDS "${SETUP_RESOURCE_FILE}")

add_executable(am_exclusive_setup src/SetupInstaller.cpp "${SETUP_RESOURCE_FILE}")
add_dependencies(am_exclusive_setup
  am_exclusive_setup_resources
  am_exclusive_broker
  am_exclusive_media_control
  am_exclusive_hook
  am_exclusive_ui
  am_exclusive_remote)
target_include_directories(am_exclusive_setup PRIVATE src)
target_compile_definitions(am_exclusive_setup PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
set_target_properties(am_exclusive_setup PROPERTIES OUTPUT_NAME "AMExclusive-Setup")
if(MSVC)
  target_compile_options(am_exclusive_setup PRIVATE /W4 /permissive- /EHsc /guard:cf /utf-8)
  target_link_options(am_exclusive_setup PRIVATE /guard:cf)
endif()

install(TARGETS
  am_exclusive_hook
  am_exclusive_ui
  am_exclusive_media_control
  am_exclusive_broker
  am_exclusive_setup
  RUNTIME DESTINATION .
  LIBRARY DESTINATION .)
install(FILES config/am-exclusive.ini DESTINATION .)

# Use the declared project version for every PE, including the self-contained
# installer. VERSIONINFO identifies the files; it is not a digital signature.
function(am_add_version_info target filename description description_zh filetype)
  set(AM_INTERNAL_NAME "${target}")
  set(AM_FILE_NAME "${filename}")
  set(AM_FILE_DESCRIPTION "${description}")
  set(AM_FILE_DESCRIPTION_ZH "${description_zh}")
  set(AM_FILE_TYPE "${filetype}")
  set(resource "${CMAKE_CURRENT_BINARY_DIR}/generated/version/${target}.rc")
  configure_file(src/VersionInfo.rc.in "${resource}" @ONLY)
  target_sources(${target} PRIVATE "${resource}")
endfunction()
am_add_version_info(am_exclusive_hook "am-exclusive-hook.dll" "AMExclusive audio hook" "AMExclusive 音频模块" VFT_DLL)
am_add_version_info(am_exclusive_ui "am-exclusive-ui.dll" "AMExclusive user interface" "AMExclusive 用户界面" VFT_DLL)
am_add_version_info(am_exclusive_media_control "am_exclusive_media_control.exe" "AMExclusive media session control" "AMExclusive 媒体会话控制" VFT_APP)
am_add_version_info(am_exclusive_broker "am-exclusive-broker.exe" "AMExclusive Apple Music companion" "AMExclusive Apple Music 伴生程序" VFT_APP)
am_add_version_info(am_exclusive_audiohost "am-exclusive-audiohost.exe" "AMExclusive HiFi audio engine" "AMExclusive HiFi 音频引擎" VFT_APP)
am_add_version_info(am_exclusive_setup "AMExclusive-Setup.exe" "AMExclusive installer" "AMExclusive 安装程序" VFT_APP)
