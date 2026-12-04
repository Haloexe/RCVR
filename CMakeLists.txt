# RCVR - builds a 32-bit d3d8.dll for Star Wars: Republic Commando
# (d3d8to9 translation layer + VR hooks in one DLL).
#   Visual Studio:  cmake -B build -A Win32  &&  cmake --build build --config Release
#   MinGW (i686):   cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=i686-w64-mingw32-g++ -DCMAKE_C_COMPILER=i686-w64-mingw32-gcc
cmake_minimum_required(VERSION 3.15)
project(RCVR C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "Republic Commando is a 32-bit game: configure with -A Win32 (or an i686 compiler).")
endif()

set(CMAKE_CXX_STANDARD 17)
set(OPENVR  ${CMAKE_SOURCE_DIR}/third_party/openvr)
set(MINHOOK ${CMAKE_SOURCE_DIR}/third_party/minhook)
set(D8TO9   ${CMAKE_SOURCE_DIR}/third_party/d3d8to9/source)

add_library(minhook STATIC
  ${MINHOOK}/src/buffer.c ${MINHOOK}/src/hook.c ${MINHOOK}/src/trampoline.c ${MINHOOK}/src/hde/hde32.c)
target_include_directories(minhook PUBLIC ${MINHOOK}/include)

set(D8TO9_SOURCES
  ${D8TO9}/d3d8to9.cpp ${D8TO9}/d3d8to9_base.cpp ${D8TO9}/d3d8to9_device.cpp
  ${D8TO9}/d3d8to9_index_buffer.cpp ${D8TO9}/d3d8to9_surface.cpp ${D8TO9}/d3d8to9_swap_chain.cpp
  ${D8TO9}/d3d8to9_texture.cpp ${D8TO9}/d3d8to9_vertex_buffer.cpp ${D8TO9}/d3d8to9_volume.cpp
  ${D8TO9}/d3d8types.cpp ${D8TO9}/interface_query.cpp)
# Route d3d8to9's Direct3DCreate9 call into RCVR, which loads the real d3d9 and hooks the device.
set_source_files_properties(${D8TO9_SOURCES} PROPERTIES COMPILE_DEFINITIONS "D3D8TO9NOLOG;Direct3DCreate9=RCVR_Direct3DCreate9")

add_library(d3d8 SHARED src/main.cpp src/ue2.cpp src/vr.cpp src/motion.cpp src/hands.cpp src/vspatch.cpp src/menu.cpp src/laser.cpp src/scope.cpp src/audio.cpp src/nightvision.cpp src/gametex.cpp src/art.cpp src/bindings.cpp ${D8TO9_SOURCES} d3d8.def)
set_target_properties(d3d8 PROPERTIES PREFIX "" OUTPUT_NAME "d3d8")
target_include_directories(d3d8 PRIVATE src ${D8TO9} ${OPENVR}/headers)
target_link_libraries(d3d8 PRIVATE minhook ${OPENVR}/lib/win32/openvr_api.lib d3d11 dxgi gdi32 winmm)

if(MSVC)
  target_compile_definitions(d3d8 PRIVATE _CRT_SECURE_NO_WARNINGS)
  set_property(TARGET d3d8 minhook PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")   # no VC++ redist needed
else()
  target_link_options(d3d8 PRIVATE -static -Wl,--kill-at -Wl,-Map=${CMAKE_BINARY_DIR}/d3d8.map)
endif()

add_custom_command(TARGET d3d8 POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OPENVR}/bin/win32/openvr_api.dll $<TARGET_FILE_DIR:d3d8>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/rcvr.ini $<TARGET_FILE_DIR:d3d8>)
