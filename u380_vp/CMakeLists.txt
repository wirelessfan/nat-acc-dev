cmake_minimum_required(VERSION 3.16)
project(u380_vp LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Locate SystemC (supports SYSTEMC_HOME env var or system libsystemc-dev)
find_package(SystemCLanguage CONFIG QUIET)

add_executable(u380_vp
    src/sc_main.cpp
)

target_include_directories(u380_vp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/models
    ${CMAKE_CURRENT_SOURCE_DIR}/cores
)

target_compile_options(u380_vp PRIVATE -Wall -Wextra)

if(SystemCLanguage_FOUND)
    message(STATUS "Found SystemCLanguage via CMake config")
    target_link_libraries(u380_vp PRIVATE SystemC::systemc)
else()
    if(DEFINED ENV{SYSTEMC_HOME})
        set(SYSTEMC_ROOT "$ENV{SYSTEMC_HOME}")
    else()
        set(SYSTEMC_ROOT "/usr")
    endif()

    find_path(SYSTEMC_INCLUDE_DIR systemc
        HINTS "${SYSTEMC_ROOT}/include" /usr/include /usr/local/include
    )
    find_library(SYSTEMC_LIBRARY NAMES systemc
        HINTS "${SYSTEMC_ROOT}/lib" "${SYSTEMC_ROOT}/lib-linux64" /usr/lib /usr/lib/x86_64-linux-gnu
    )

    if(NOT SYSTEMC_INCLUDE_DIR OR NOT SYSTEMC_LIBRARY)
        message(FATAL_ERROR "SystemC not found. Install libsystemc-dev or set SYSTEMC_HOME.")
    endif()

    message(STATUS "SystemC include: ${SYSTEMC_INCLUDE_DIR}")
    message(STATUS "SystemC library: ${SYSTEMC_LIBRARY}")
    target_include_directories(u380_vp PRIVATE ${SYSTEMC_INCLUDE_DIR})
    target_link_libraries(u380_vp PRIVATE ${SYSTEMC_LIBRARY} pthread)
endif()
