cmake_minimum_required(VERSION 3.16)
project(u380_vp LANGUAGES CXX C)

if(NOT CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 17)
endif()

set(VPPP_SRC "" CACHE PATH "Prepared RISC-V VP++ vp/src (see vp_plus.py)")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Locate SystemC (supports SYSTEMC_HOME env var or system libsystemc-dev)
find_package(SystemCLanguage CONFIG QUIET)

add_executable(u380_vp
    src/sc_main.cpp
    src/n22_dma.cpp
    src/ul_replay.cpp
    src/bidi_replay.cpp
)

target_include_directories(u380_vp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src/models
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cores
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

if(VPPP_SRC)
    add_subdirectory("${VPPP_SRC}/vendor/softfloat" softfloat)
    add_library(n22_iss STATIC
        ${VPPP_SRC}/core/common/instr.cpp
        ${VPPP_SRC}/core/common/iss_stats.cpp
        ${VPPP_SRC}/core/rv32/iss.cpp
        ${VPPP_SRC}/util/propertytree.cpp
    )
    target_compile_features(n22_iss PUBLIC cxx_std_20)
    target_include_directories(n22_iss PRIVATE include)
    target_include_directories(n22_iss SYSTEM PUBLIC "${VPPP_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/build")
    target_link_libraries(n22_iss PUBLIC softfloat)
    if(SystemCLanguage_FOUND)
        target_link_libraries(n22_iss PUBLIC SystemC::systemc)
    else()
        target_include_directories(n22_iss SYSTEM PUBLIC ${SYSTEMC_INCLUDE_DIR})
        target_link_libraries(n22_iss PUBLIC ${SYSTEMC_LIBRARY} pthread)
    endif()
    if(WIN32)
        set(BOOST_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/build/ucrt64")
        target_include_directories(n22_iss SYSTEM PUBLIC "${BOOST_ROOT}/include")
        target_link_libraries(n22_iss PUBLIC "${BOOST_ROOT}/lib/libboost_iostreams-mt.a")
        target_compile_definitions(n22_iss PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN __always_inline=inline)
        target_compile_options(n22_iss PRIVATE -Wa,-mbig-obj -O1)
        target_link_options(u380_vp PRIVATE "-Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/tools/vp_mingw.ld")
    else()
        find_package(Boost REQUIRED COMPONENTS iostreams)
        target_link_libraries(n22_iss PUBLIC Boost::iostreams)
        if(NOT SystemCLanguage_FOUND)
            target_compile_definitions(n22_iss PUBLIC SC_CPLUSPLUS=201703L)
        endif()
    endif()
    target_compile_definitions(u380_vp PRIVATE U380_VPPP)
    target_sources(u380_vp PRIVATE src/n22_vp.cpp)
    if(MINGW)
        set_source_files_properties(src/n22_vp.cpp PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj;-O1")
    endif()
    target_link_libraries(u380_vp PRIVATE n22_iss)
endif()
