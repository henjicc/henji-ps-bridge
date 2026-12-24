cmake_minimum_required(VERSION 3.21)
project(HenjiPsBridge VERSION 0.2.0 LANGUAGES CXX)

set(PS_SDK_DIR "$ENV{PS_SDK_DIR}" CACHE PATH "Photoshop SDK pluginsdk directory")
if(NOT EXISTS "${PS_SDK_DIR}/photoshopapi/photoshop/PIActions.h")
  message(FATAL_ERROR "PS_SDK_DIR must point to the Photoshop SDK 'pluginsdk' directory")
endif()
if(NOT WIN32)
  message(FATAL_ERROR "Only Windows is supported for now")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# 静态链接运行库：用户机器不需要另装 VC 运行库。
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(BRIDGE_VERSION_H "${CMAKE_CURRENT_BINARY_DIR}/bridge_version.h")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/bridge_version.h.in"
  "${BRIDGE_VERSION_H}"
  @ONLY)

set(SDK_API "${PS_SDK_DIR}/photoshopapi")
set(SDK_COMMON "${PS_SDK_DIR}/samplecode/common")
set(PIPL "${CMAKE_CURRENT_BINARY_DIR}/bridge.pipl")
set(PIPL_RR "${CMAKE_CURRENT_BINARY_DIR}/bridge.rr")

add_custom_command(
  OUTPUT "${PIPL}"
  COMMAND "${CMAKE_CXX_COMPILER}" /nologo /EP /DMSWindows=1
    "/I${SDK_API}/pica_sp" "/I${SDK_API}/photoshop" "/I${SDK_API}/resources"
    "/I${SDK_COMMON}/resources" "/I${SDK_COMMON}/includes"
    "/Tc${CMAKE_CURRENT_SOURCE_DIR}/src/bridge.r" > "${PIPL_RR}"
  COMMAND "${PS_SDK_DIR}/samplecode/resources/Cnvtpipl.exe" "${PIPL_RR}" "${PIPL}"
  DEPENDS src/bridge.r
  VERBATIM)

add_library(HenjiBridge MODULE
  src/plugin.cpp src/pixels.cpp src/pixels.h src/server.cpp src/server.h src/bridge.rc "${PIPL}" "${BRIDGE_VERSION_H}")
set_source_files_properties(src/bridge.rc PROPERTIES OBJECT_DEPENDS "${PIPL};${BRIDGE_VERSION_H}")
target_include_directories(HenjiBridge PRIVATE
  "${SDK_API}/photoshop" "${SDK_API}/pica_sp" "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(HenjiBridge PRIVATE
  WIN32=1 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_compile_options(HenjiBridge PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8 /W3 /EHsc>)
target_link_libraries(HenjiBridge PRIVATE ws2_32 shell32 ole32 user32)
set_target_properties(HenjiBridge PROPERTIES SUFFIX ".8li" PREFIX "")

# 替身宿主：不启动 Photoshop 也能验证加载、线程和协议。
add_executable(fake_host test/fake_host.cpp)
target_include_directories(fake_host PRIVATE "${SDK_API}/photoshop" "${SDK_API}/pica_sp")
target_compile_definitions(fake_host PRIVATE WIN32=1 _WINDOWS NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_compile_options(fake_host PRIVATE /utf-8 /EHsc)
target_link_libraries(fake_host PRIVATE user32)
