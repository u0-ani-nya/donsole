cmake_minimum_required(VERSION 3.16)
project(donsole-t LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# DONSOLE_MANUAL_MOC=ON: skip AUTOMOC, use a pre-generated main.moc (build.ps1 does it)
option(DONSOLE_MANUAL_MOC "use pre-generated main.moc instead of AUTOMOC" OFF)
if (NOT DONSOLE_MANUAL_MOC)
  set(CMAKE_AUTOMOC ON)
endif()

find_package(Qt6 REQUIRED COMPONENTS Widgets Network WebEngineWidgets)

# terminal parser / screen state: libvterm (MIT, vendored under third_party/libvterm)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libvterm
                 ${CMAKE_CURRENT_BINARY_DIR}/libvterm)

add_executable(donsole-t main.cpp)
if(WIN32)
    target_link_libraries(donsole-t PRIVATE userenv)
endif()

target_link_libraries(donsole-t PRIVATE Qt6::Widgets Qt6::Network Qt6::WebEngineWidgets vterm)

if (UNIX AND NOT APPLE)
  target_link_libraries(donsole-t PRIVATE util)
endif()

install(TARGETS donsole-t RUNTIME DESTINATION bin)

if (WIN32)
  # GUI subsystem: a terminal window must not bring its own console box
  set_target_properties(donsole-t PROPERTIES WIN32_EXECUTABLE ON)
  target_compile_definitions(donsole-t PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  if (MSVC)
    target_compile_options(donsole-t PRIVATE /utf-8 /W3)
  endif()
endif()

if (DONSOLE_MANUAL_MOC)
  set(DONSOLE_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
  file(MAKE_DIRECTORY ${DONSOLE_GEN_DIR})
  target_include_directories(donsole-t PRIVATE ${DONSOLE_GEN_DIR})
endif()

# Windows 可执行文件图标（linux/mac 不受影响）
if(WIN32)
    enable_language(RC)
    target_sources(donsole-t PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../assets/donsole.rc)
endif()
