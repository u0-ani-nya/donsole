cmake_minimum_required(VERSION 3.16)
project(donsole-t LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Network WebEngineWidgets)

add_executable(donsole-t main.cpp)
target_link_libraries(donsole-t PRIVATE Qt6::Widgets Qt6::Network Qt6::WebEngineWidgets)

if (UNIX AND NOT APPLE)
  target_link_libraries(donsole-t PRIVATE util)
endif()

install(TARGETS donsole-t RUNTIME DESTINATION bin)
