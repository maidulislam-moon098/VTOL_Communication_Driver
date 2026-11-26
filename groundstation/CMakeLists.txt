cmake_minimum_required(VERSION 3.16)
project(tellink_groundstation CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Official MAVLink C headers (generated c_library_v2). Get them once with:
#   git clone --depth 1 https://github.com/mavlink/c_library_v2 groundstation/third_party/c_library_v2
set(MAVLINK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/c_library_v2"
    CACHE PATH "Path to mavlink c_library_v2")
if(NOT EXISTS "${MAVLINK_DIR}/common/mavlink.h")
  message(FATAL_ERROR "MAVLink headers not found in ${MAVLINK_DIR}. See comment in CMakeLists.txt.")
endif()

add_library(mavlink_headers INTERFACE)
# SYSTEM: the generated headers trigger -Waddress-of-packed-member; not our code.
target_include_directories(mavlink_headers SYSTEM INTERFACE "${MAVLINK_DIR}")

foreach(tgt vehicle_sim ground_station)
  add_executable(${tgt} src/${tgt}.cpp)
  target_include_directories(${tgt} PRIVATE src)
  target_link_libraries(${tgt} PRIVATE mavlink_headers)
  target_compile_options(${tgt} PRIVATE -Wall -Wextra -Wpedantic)
endforeach()
