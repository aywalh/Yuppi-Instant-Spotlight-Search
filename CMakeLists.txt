cmake_minimum_required(VERSION 3.21)
project(yuppi VERSION 0.4.0 LANGUAGES CXX RC)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>") # single exe, no redist
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN YUPPI_VERSION="${PROJECT_VERSION}"
  YUPPI_VERSION_RC=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0)
add_compile_options(/W4 /utf-8 /permissive- /EHsc /guard:cf $<$<CONFIG:Release>:/O2>)
add_link_options(/guard:cf)

add_library(engine STATIC src/engine.cpp)
target_include_directories(engine PUBLIC src)

add_executable(bench src/bench.cpp)
target_link_libraries(bench PRIVATE engine user32)

if(EXISTS ${CMAKE_SOURCE_DIR}/src/main.cpp)
  add_executable(yuppi WIN32 src/main.cpp src/actions.cpp src/update.cpp src/apps.cpp src/yuppi.rc)
  target_link_options(yuppi PRIVATE /MANIFEST:NO) # comes from yuppi.rc
  target_link_libraries(yuppi PRIVATE engine user32 gdi32 shell32 ole32 shlwapi d2d1 dwrite d3d11 dxgi coremessaging winhttp bcrypt propsys advapi32 windowsapp)
endif()

if(TARGET yuppi)
  # YuppiSetup.exe carries yuppi.exe and the film; the zip is for people who don't want to install.
  add_executable(setup WIN32 installer/setup.cpp installer/install.cpp installer/film.cpp installer/setup.rc)
  add_dependencies(setup yuppi)
  set_target_properties(setup PROPERTIES OUTPUT_NAME YuppiSetup)
  set_source_files_properties(installer/setup.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/yuppi.exe;${CMAKE_SOURCE_DIR}/installer/film.mp4")
  target_include_directories(setup PRIVATE ${CMAKE_BINARY_DIR} installer)
  target_link_options(setup PRIVATE /MANIFEST:NO /DEPENDENTLOADFLAG:0x800 /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)
  target_link_libraries(setup PRIVATE user32 gdi32 shell32 ole32 shlwapi d2d1 dwrite d3d11 dxgi dcomp dwmapi windowscodecs version advapi32 propsys mfplat mfreadwrite mfuuid delayimp)
  add_custom_command(TARGET setup POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/LICENSE ${CMAKE_BINARY_DIR}/LICENSE
    COMMAND ${CMAKE_COMMAND} -E tar cf YuppiPortable.zip --format=zip yuppi.exe LICENSE
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endif()
