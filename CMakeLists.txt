cmake_minimum_required(VERSION 3.21)
project(HenjiPsBridge VERSION 0.5.0 LANGUAGES CXX)
if(APPLE)
  enable_language(OBJCXX)
endif()

set(PS_SDK_DIR "$ENV{PS_SDK_DIR}" CACHE PATH "Photoshop SDK pluginsdk directory")
if(NOT EXISTS "${PS_SDK_DIR}/photoshopapi/photoshop/PIActions.h")
  message(FATAL_ERROR "PS_SDK_DIR must point to the Photoshop SDK 'pluginsdk' directory")
endif()
if(NOT WIN32 AND NOT APPLE)
  message(FATAL_ERROR "Only Windows and macOS are supported")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(BRIDGE_VERSION_H "${CMAKE_CURRENT_BINARY_DIR}/bridge_version.h")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/bridge_version.h.in"
  "${BRIDGE_VERSION_H}"
  @ONLY)

set(SDK_API "${PS_SDK_DIR}/photoshopapi")
set(SDK_COMMON "${PS_SDK_DIR}/samplecode/common")

if(WIN32)
  # 静态链接运行库：用户机器不需要另装 VC 运行库。
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

  set(PIPL "${CMAKE_CURRENT_BINARY_DIR}/bridge.pipl")
  set(PIPL_RR "${CMAKE_CURRENT_BINARY_DIR}/bridge.rr")
  set(PIPL_ZH "${CMAKE_CURRENT_BINARY_DIR}/bridge_zh_cn.pipl")
  set(PIPL_ZH_RR "${CMAKE_CURRENT_BINARY_DIR}/bridge_zh_cn.rr")

  # Windows x64 与 ARM64 均通过 PIResourceDefines.h 自动展开 CodeEntryPointWin64：
  # - x64  (_M_AMD64) -> CodeWin64X86 ('8664')
  # - ARM64 (_M_ARM64) -> CodeWin64ARM ('wa64')
  add_custom_command(
    OUTPUT "${PIPL}"
    COMMAND "${CMAKE_CXX_COMPILER}" /nologo /EP /DMSWindows=1
      "/I${SDK_API}/pica_sp" "/I${SDK_API}/photoshop" "/I${SDK_API}/resources"
      "/I${SDK_COMMON}/resources" "/I${SDK_COMMON}/includes"
      "/Tc${CMAKE_CURRENT_SOURCE_DIR}/src/bridge.r" > "${PIPL_RR}"
    COMMAND "${PS_SDK_DIR}/samplecode/resources/Cnvtpipl.exe" "${PIPL_RR}" "${PIPL}"
    DEPENDS src/bridge.r
    VERBATIM)

  add_custom_command(
    OUTPUT "${PIPL_ZH}"
    COMMAND "${CMAKE_CXX_COMPILER}" /nologo /EP /DMSWindows=1 /DHENJI_PIPL_ZH_CN=1
      "/I${SDK_API}/pica_sp" "/I${SDK_API}/photoshop" "/I${SDK_API}/resources"
      "/I${SDK_COMMON}/resources" "/I${SDK_COMMON}/includes"
      "/Tc${CMAKE_CURRENT_SOURCE_DIR}/src/bridge.r" > "${PIPL_ZH_RR}"
    COMMAND "${PS_SDK_DIR}/samplecode/resources/Cnvtpipl.exe" "${PIPL_ZH_RR}" "${PIPL_ZH}"
    COMMAND "${CMAKE_COMMAND}" "-DFILE=${PIPL_ZH}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/patch_zh_pipl.cmake"
    DEPENDS src/bridge.r cmake/patch_zh_pipl.cmake
    VERBATIM)

  add_library(HenjiBridge MODULE
    src/plugin.cpp src/pixels.cpp src/pixels.h src/server.cpp src/server.h src/bridge.rc "${PIPL}" "${PIPL_ZH}" "${BRIDGE_VERSION_H}")
  set_source_files_properties(src/bridge.rc PROPERTIES OBJECT_DEPENDS "${PIPL};${PIPL_ZH};${BRIDGE_VERSION_H}")
  set_source_files_properties(src/bridge.rc PROPERTIES COMPILE_FLAGS "/c 1252")
  target_include_directories(HenjiBridge PRIVATE
    "${SDK_API}/photoshop" "${SDK_API}/pica_sp" "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(HenjiBridge PRIVATE
    WIN32=1 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(HenjiBridge PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8 /W3 /EHsc>)
  target_link_libraries(HenjiBridge PRIVATE ws2_32 shell32 ole32 user32 comctl32)
  set_target_properties(HenjiBridge PROPERTIES SUFFIX ".8li" PREFIX "")

  # 替身宿主：不启动 Photoshop 也能验证加载、线程和协议。
  add_executable(fake_host test/fake_host.cpp)
  target_include_directories(fake_host PRIVATE "${SDK_API}/photoshop" "${SDK_API}/pica_sp")
  target_compile_definitions(fake_host PRIVATE WIN32=1 _WINDOWS NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(fake_host PRIVATE /utf-8 /EHsc)
  target_link_libraries(fake_host PRIVATE user32)
elseif(APPLE)
  if(NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "macOS universal architectures" FORCE)
  endif()
  if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version" FORCE)
  endif()

  set(MAC_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist")
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Info.plist.in"
    "${MAC_INFO_PLIST}"
    @ONLY)

  set(PIPL_RSRC "${CMAKE_CURRENT_BINARY_DIR}/HenjiBridge.rsrc")
  set(PIPL_EN_RSRC "${CMAKE_CURRENT_BINARY_DIR}/HenjiBridge.en-pipl")
  find_program(REZ_TOOL Rez HINTS /usr/bin /Library/Developer/CommandLineTools/usr/bin)
  if(NOT REZ_TOOL)
    set(REZ_TOOL xcrun Rez)
  endif()

  set(MAC_SYSROOT "${CMAKE_OSX_SYSROOT}")
  if(NOT MAC_SYSROOT)
    execute_process(
      COMMAND xcrun --show-sdk-path
      OUTPUT_VARIABLE MAC_SYSROOT
      OUTPUT_STRIP_TRAILING_WHITESPACE)
  endif()

  set(COMMON_REZ_ARGS
    -useDF -d Macintosh=1 -d MSWindows=0 -d __arm64__=1 -d __x86_64__=1
    -isysroot "${MAC_SYSROOT}"
    -F "${MAC_SYSROOT}/System/Library/Frameworks"
    -F "${MAC_SYSROOT}/System/Library/Frameworks/Carbon.framework/Frameworks"
    -F "${MAC_SYSROOT}/System/Library/Frameworks/CoreServices.framework/Frameworks"
    -F "${MAC_SYSROOT}/System/Library/Frameworks/ApplicationServices.framework/Frameworks"
    -i "${MAC_SYSROOT}/System/Library/Frameworks/Carbon.framework/Headers"
    -i "${SDK_API}/pica_sp" -i "${SDK_API}/photoshop" -i "${SDK_API}/resources"
    -i "${SDK_COMMON}/resources" -i "${SDK_COMMON}/includes")

  add_custom_command(
    OUTPUT "${PIPL_RSRC}"
    COMMAND ${REZ_TOOL} ${COMMON_REZ_ARGS} -d HENJI_MAC_ZH_CN=1
      "${SDK_COMMON}/includes/MachOMacrezXcode.h"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/bridge.r" -o "${PIPL_RSRC}"
    DEPENDS src/bridge.r
    VERBATIM)

  add_custom_command(
    OUTPUT "${PIPL_EN_RSRC}"
    COMMAND ${REZ_TOOL} ${COMMON_REZ_ARGS}
      "${SDK_COMMON}/includes/MachOMacrezXcode.h"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/bridge.r" -o "${PIPL_EN_RSRC}"
    DEPENDS src/bridge.r
    VERBATIM)

  add_library(HenjiBridge MODULE
    src/plugin.cpp src/pixels.cpp src/pixels.h src/server.cpp src/server.h src/workspace_mac.mm src/workspace_mac.h "${PIPL_RSRC}" "${PIPL_EN_RSRC}" "${BRIDGE_VERSION_H}")
  target_include_directories(HenjiBridge PRIVATE
    "${SDK_API}/photoshop" "${SDK_API}/pica_sp" "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(HenjiBridge PRIVATE Macintosh=1 __PIMac__=1)
  target_compile_options(HenjiBridge PRIVATE -Wall -fvisibility=hidden)
  target_link_libraries(HenjiBridge PRIVATE "-framework CoreFoundation" "-framework Foundation" "-framework AppKit" "-framework CoreGraphics")
  set_target_properties(HenjiBridge PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION "plugin"
    PREFIX ""
    MACOSX_BUNDLE_INFO_PLIST "${MAC_INFO_PLIST}")

  add_custom_command(TARGET HenjiBridge POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_DIR:HenjiBridge>/Contents/Resources"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PIPL_RSRC}" "$<TARGET_BUNDLE_DIR:HenjiBridge>/Contents/Resources/HenjiBridge.rsrc"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PIPL_EN_RSRC}" "$<TARGET_BUNDLE_DIR:HenjiBridge>/Contents/Resources/HenjiBridge.en-pipl"
    COMMAND /bin/sh -c "printf '8LIZ8BIM' > \"$0/Contents/PkgInfo\"" "$<TARGET_BUNDLE_DIR:HenjiBridge>"
    COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:HenjiBridge>"
    COMMAND /usr/bin/codesign --verify --deep --strict "$<TARGET_BUNDLE_DIR:HenjiBridge>"
    VERBATIM)

  add_executable(fake_host test/fake_host.cpp)
  target_include_directories(fake_host PRIVATE "${SDK_API}/photoshop" "${SDK_API}/pica_sp")
  target_compile_definitions(fake_host PRIVATE Macintosh=1 __PIMac__=1)
  target_link_libraries(fake_host PRIVATE "-framework CoreFoundation")
endif()
