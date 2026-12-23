cmake_minimum_required(VERSION 3.24)

project(TransferFabric
        VERSION 1.0.0
        DESCRIPTION "Vendor-neutral runtime governing data movement"
        LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(TF_ENABLE_CUDA "Build and enable the validated CUDA backend" ON)
option(TF_BUILD_TESTS "Build the test suite" ON)
option(TF_BUILD_EXAMPLES "Build runnable examples" ON)
option(TF_BUILD_BENCHMARKS "Build the benchmark suite" ON)
option(TF_BUILD_CLI "Build the transfer-fabric CLI" ON)
option(TF_ENABLE_SANITIZERS "Build with AddressSanitizer (GCC and Clang: also UBSan)" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)

# ---------------------------------------------------------------------------
# CUDA
# ---------------------------------------------------------------------------
if(TF_ENABLE_CUDA)
  # Target the installed Blackwell device (RTX 5090, compute capability 12.0).
  # Overridable with -DCMAKE_CUDA_ARCHITECTURES=<list> or the CUDAARCHS
  # environment variable. The default has to be chosen before the language is
  # enabled: enabling it defines the variable from the compiler's own default.
  if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES AND NOT DEFINED ENV{CUDAARCHS})
    set(CMAKE_CUDA_ARCHITECTURES "120")
  endif()
  enable_language(CUDA)
  find_package(CUDAToolkit REQUIRED)
  set(CMAKE_CUDA_STANDARD 20)
  set(CMAKE_CUDA_STANDARD_REQUIRED ON)
  # Link the CUDA runtime statically so the library and its consumers do not
  # depend on cudart64_*.dll being on PATH.
  set(CMAKE_CUDA_FLAGS "${CMAKE_CUDA_FLAGS} -cudart=static")
endif()

# ---------------------------------------------------------------------------
# Warnings: strict everywhere, Werror everywhere.
# ---------------------------------------------------------------------------
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W4>)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/WX>)
  if(TF_ENABLE_CUDA)
    add_compile_options($<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/W4>)
    add_compile_options($<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/WX>)
  endif()
else()
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wall>)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wextra>)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wpedantic>)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Werror>)
endif()

if(TF_ENABLE_SANITIZERS)
  if(MSVC)
    # AddressSanitizer does not work together with the run-time checks of a
    # Debug build and with incremental linking.
    string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/fsanitize=address>)
    add_link_options(/INCREMENTAL:NO)
  else()
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fsanitize=address,undefined>)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  add_compile_definitions(TF_DEBUG)
endif()

# ---------------------------------------------------------------------------
# Core static library
# ---------------------------------------------------------------------------
file(GLOB_RECURSE TF_SOURCES CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER TF_SOURCES EXCLUDE REGEX "/cli/")
if(TF_ENABLE_CUDA)
  # The CUDA sources define the device primitives; the definitions for a build
  # without the backend are left out.
  list(FILTER TF_SOURCES EXCLUDE REGEX "/platform/cuda_stub\\.cpp$")
endif()
if(TF_ENABLE_CUDA)
  file(GLOB_RECURSE TF_CUDA_SOURCES CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/src/**/*.cu")
endif()

add_library(transfer_fabric STATIC ${TF_SOURCES})
add_library(TransferFabric::transfer_fabric ALIAS transfer_fabric)

if(TF_ENABLE_CUDA)
  target_sources(transfer_fabric PRIVATE ${TF_CUDA_SOURCES})
endif()

target_include_directories(transfer_fabric PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

target_compile_definitions(transfer_fabric PUBLIC TRANSFER_FABRIC_STATIC)
# The public headers are C++20; a program that finds the installed package has to
# be compiled as such as well.
target_compile_features(transfer_fabric PUBLIC cxx_std_20)
if(TF_ENABLE_CUDA)
  target_compile_definitions(transfer_fabric PUBLIC TF_CUDA_ENABLED)
  target_link_libraries(transfer_fabric PUBLIC CUDA::cudart_static)
  if(MSVC)
    # cudart_static is built against the static C runtime. Without this, every
    # program linked with the library gets LNK4098 (LIBCMT conflicts with the
    # DLL runtime the project uses).
    target_link_options(transfer_fabric PUBLIC /NODEFAULTLIB:LIBCMT)
  endif()
endif()

# Threads + winsock for the TCP/shared-memory transports.
find_package(Threads REQUIRED)
target_link_libraries(transfer_fabric PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(transfer_fabric PUBLIC ws2_32)
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
include(CMakePackageConfigHelpers)

install(TARGETS transfer_fabric
        EXPORT TransferFabricTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

set(TransferFabric_CMAKE_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/TransferFabric")
install(EXPORT TransferFabricTargets
        FILE TransferFabricTargets.cmake
        NAMESPACE TransferFabric::
        DESTINATION ${TransferFabric_CMAKE_DIR})

configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/TransferFabricConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/cmake/TransferFabricConfig.cmake"
  INSTALL_DESTINATION ${TransferFabric_CMAKE_DIR})
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/cmake/TransferFabricConfigVersion.cmake"
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion)
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/cmake/TransferFabricConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/cmake/TransferFabricConfigVersion.cmake"
  DESTINATION ${TransferFabric_CMAKE_DIR})

# ---------------------------------------------------------------------------
# Sub-directories
# ---------------------------------------------------------------------------
if(TF_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
if(TF_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()
if(TF_BUILD_BENCHMARKS)
  add_subdirectory(benchmarks)
endif()
if(TF_BUILD_CLI)
  add_subdirectory(src/cli)
endif()
