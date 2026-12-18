cmake_minimum_required(VERSION 3.25)
project(Adder
    VERSION 1.0.0
    DESCRIPTION "High-performance RDMA communication library: Ping-Pong and Ring/Tree All-Reduce"
    LANGUAGES C CXX
)

# -----------------------------------------------------------------------------
# Language Standards and Hot-Path Compiler Options
# -----------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Enable compiler warnings; configure optimization flags per build configuration
# so Debug builds retain unoptimized -O0 -g3 for GDB inspection without being clobbered by -O3.
add_compile_options(
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
    $<$<CONFIG:Release>:-O3>
    $<$<CONFIG:RelWithDebInfo>:-O3>
    $<$<CONFIG:RelWithDebInfo>:-g>
    $<$<CONFIG:Debug>:-O0>
    $<$<CONFIG:Debug>:-g3>
)

# Check for architecture-native optimizations if supported
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-march=native" COMPILER_SUPPORTS_MARCH_NATIVE)
if(COMPILER_SUPPORTS_MARCH_NATIVE)
    add_compile_options($<$<NOT:$<CONFIG:Debug>>:-march=native>)
endif()

# -----------------------------------------------------------------------------
# Dependency Resolution
# -----------------------------------------------------------------------------
find_package(Threads REQUIRED)

# Priority 1.1: Multi-Name Resolution Bug Fix
# find_library with multiple names stops after locating the first match.
# Explicitly resolve both libibverbs and librdmacm so RDMA CM symbols link properly.
find_library(LIBIBVERBS_LIB NAMES ibverbs REQUIRED)
find_library(LIBRDMACM_LIB NAMES rdmacm REQUIRED)
set(RDMA_LIBRARIES ${LIBIBVERBS_LIB} ${LIBRDMACM_LIB})
find_path(IBVERBS_INCLUDE_DIR NAMES infiniband/verbs.h REQUIRED)

# Optional MPI support for comparative benchmarking
find_package(MPI COMPONENTS C CXX QUIET)
if(MPI_FOUND)
    message(STATUS "MPI found: ${MPI_CXX_COMPILER}. MPI comparative benchmarks will be built.")
else()
    message(WARNING "MPI not found. MPI baseline comparisons in allreduce will be skipped.")
endif()

# -----------------------------------------------------------------------------
# Include Directories & Aliasing
# -----------------------------------------------------------------------------
# Exposes both direct paths ("shared/affinity.h") and canonical alias paths ("adder/shared/affinity.h")
include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${IBVERBS_INCLUDE_DIR}
)

# Create an alias include directory for <adder/...> includes
set(ADDER_ALIAS_DIR "${CMAKE_CURRENT_BINARY_DIR}/include_alias/adder")
file(MAKE_DIRECTORY "${ADDER_ALIAS_DIR}")

# Create symlinks or directory mappings for clean <adder/...> include directives
foreach(subfolder shared pingpong allreduce)
    file(CREATE_LINK
        "${CMAKE_CURRENT_SOURCE_DIR}/${subfolder}"
        "${ADDER_ALIAS_DIR}/${subfolder}"
        SYMBOLIC
    )
endforeach()
include_directories("${CMAKE_CURRENT_BINARY_DIR}/include_alias")

# -----------------------------------------------------------------------------
# Shared Interface Library
# -----------------------------------------------------------------------------
add_library(adder_shared INTERFACE)
target_include_directories(adder_shared INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}/include_alias
    ${IBVERBS_INCLUDE_DIR}
)
target_link_libraries(adder_shared INTERFACE
    Threads::Threads
    ${RDMA_LIBRARIES}
)

# -----------------------------------------------------------------------------
# Header Standalone Compile Check (shared/verbs/*.h)
# -----------------------------------------------------------------------------
file(GLOB VERBS_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shared/verbs/*.h")
set(HDR_CHECK_DIR "${CMAKE_CURRENT_BINARY_DIR}/hdr_check")
set(HDR_CHECK_SRCS "")
foreach(h ${VERBS_HEADERS})
    get_filename_component(n ${h} NAME_WE)
    set(src "${HDR_CHECK_DIR}/${n}.cc")
    file(GENERATE OUTPUT ${src} CONTENT "#include <shared/verbs/${n}.h>\nstatic_assert(true);\n")
    list(APPEND HDR_CHECK_SRCS ${src})
endforeach()
add_library(verbs_header_check OBJECT ${HDR_CHECK_SRCS})
target_link_libraries(verbs_header_check PRIVATE adder_shared)

# -----------------------------------------------------------------------------
# D1: RDMA Ping-Pong Latency Tool
# -----------------------------------------------------------------------------
add_executable(pingpong
    pingpong/pingpong.cc
)
target_link_libraries(pingpong PRIVATE adder_shared)

# -----------------------------------------------------------------------------
# D2: Ring All-Reduce Core & Benchmark Driver
# -----------------------------------------------------------------------------
add_library(adder_allreduce_lib STATIC
    allreduce/ring.cc
    allreduce/tree.cc
)
target_link_libraries(adder_allreduce_lib PUBLIC adder_shared)

add_executable(allreduce_bench
    allreduce/main.cc
)
target_link_libraries(allreduce_bench PRIVATE adder_allreduce_lib)

if(MPI_FOUND)
    target_link_libraries(allreduce_bench PRIVATE MPI::MPI_CXX)
    target_compile_definitions(allreduce_bench PRIVATE HAVE_MPI=1)
endif()

# -----------------------------------------------------------------------------
# Target Summary
# -----------------------------------------------------------------------------
message(STATUS "Adder RDMA Configuration Complete.")
message(STATUS "  - C++ Standard: C++23")
message(STATUS "  - C Standard:   C23")
message(STATUS "  - Targets:      pingpong, allreduce_bench")
