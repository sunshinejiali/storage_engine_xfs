cmake_minimum_required(VERSION 3.20)
project(kv_storage_engine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(KVSE_WITH_XAL "Build XAL/XNVMe adapters" OFF)
set(KVSE_AISIO_ROOT "" CACHE PATH "Parent of xal/build and xnvme/builddir (optional)")
option(KVSE_BUILD_TESTS "Build unit tests" ON)
set(KVSE_CMD_TRANSPORT_SOURCE "" CACHE FILEPATH "Platform source implementing the real ICmdTransport factory")
set(KVSE_CMD_TRANSPORT_INCLUDE_DIRS "" CACHE STRING "Include directories for the platform CMD transport")
set(KVSE_CMD_TRANSPORT_LIBRARIES "" CACHE STRING "Libraries required by the platform CMD transport")

add_library(kv_storage_engine
  src/file_pool.cpp
  src/namespace_layout.cpp
  src/ublk_discovery.cpp
  src/dram_pool.cpp
  src/l2p.cpp
  src/metadata_log.cpp
  src/cmd_page.cpp
  src/sdk_cmd_transport.cpp
  src/firmware_mover.cpp
  src/data_movement.cpp
  src/storage_engine.cpp
  src/storage_journal.cpp
)

target_include_directories(kv_storage_engine PUBLIC include PRIVATE internal)
target_compile_options(kv_storage_engine PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
target_link_libraries(kv_storage_engine PUBLIC pthread)

if(KVSE_WITH_XAL)
  if(KVSE_AISIO_ROOT)
    # Keep headers and libraries paired. Never fall back to /usr/local for
    # one half of a Meson build tree.
    set(xal_root "${KVSE_AISIO_ROOT}/xal")
    set(xnvme_root "${KVSE_AISIO_ROOT}/xnvme")
    set(xal_so "${xal_root}/build/libxal.so")
    set(xnvme_so "${xnvme_root}/builddir/lib/libxnvme.so")
    foreach(path IN ITEMS "${xal_so}" "${xnvme_so}"
            "${xal_root}/include/libxal.h" "${xnvme_root}/include/libxnvme.h")
      if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Missing aisio dependency: ${path}")
      endif()
    endforeach()
    message(STATUS "XAL: ${xal_so}, xNVMe: ${xnvme_so}")
    target_include_directories(kv_storage_engine SYSTEM PUBLIC
      "${xal_root}/include" "${xnvme_root}/include" "${xnvme_root}/builddir/include")
    target_link_libraries(kv_storage_engine PUBLIC "${xal_so}" "${xnvme_so}")
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(XNVME REQUIRED IMPORTED_TARGET xnvme>=0.8.0)
    pkg_check_modules(XAL REQUIRED IMPORTED_TARGET xal)
    target_link_libraries(kv_storage_engine PUBLIC PkgConfig::XAL PkgConfig::XNVME)
  endif()

  target_compile_definitions(kv_storage_engine PUBLIC KVSE_WITH_XAL=1)
  target_sources(kv_storage_engine PRIVATE src/xal_extent_resolver.cpp src/xnvme_device.cpp)
  # The real driver and engine entry point are available with tests disabled.
  add_library(kvse_roundtrip_main OBJECT tools/kvse_sdk_roundtrip.cpp)
  target_link_libraries(kvse_roundtrip_main PRIVATE kv_storage_engine)
  add_executable(kvse_sdk_roundtrip $<TARGET_OBJECTS:kvse_roundtrip_main>)
  target_link_libraries(kvse_sdk_roundtrip PRIVATE kv_storage_engine)
endif()

add_executable(kvse_layout tools/kvse_layout.cpp)
target_link_libraries(kvse_layout PRIVATE kv_storage_engine)

if(KVSE_BUILD_TESTS)
  enable_testing()

  function(kvse_test_binary target source)
    add_executable(${target} tests/${source})
    target_link_libraries(${target} PRIVATE kv_storage_engine)
    target_include_directories(${target} PRIVATE tests/support)
  endfunction()

  function(kvse_unit target source)
    kvse_test_binary(${target} unit/${source})
    add_test(NAME ${target} COMMAND ${target})
  endfunction()

  kvse_unit(kvse_ublk_discovery test_ublk_discovery.cpp)
  target_include_directories(kvse_ublk_discovery PRIVATE internal)
  kvse_unit(kvse_partition test_namespace_layout.cpp)
  kvse_unit(kvse_smoke test_cmd_page.cpp)
  kvse_unit(kvse_write_demo test_write_flow.cpp)
  kvse_unit(kvse_cpu_core_tests test_cpu_core.cpp)
  kvse_unit(kvse_sdk_transport test_sdk_transport.cpp)
  target_include_directories(kvse_sdk_transport PRIVATE internal)

  if(KVSE_WITH_XAL)
    kvse_test_binary(kvse_xal_tests unit/test_xal.cpp)
    add_test(NAME kvse_xal_file_io COMMAND kvse_xal_tests)
    set_tests_properties(kvse_xal_file_io PROPERTIES SKIP_RETURN_CODE 77)

    # Interactive and hardware tests must never write during a normal CTest run.
    add_executable(kvse_p6_console tools/kvse_p6_console.cpp)
    target_link_libraries(kvse_p6_console PRIVATE kv_storage_engine)
    foreach(demo IN ITEMS xal_chunk_demo xal_storage_engine_demo)
      kvse_test_binary(kvse_${demo} integration/${demo}.cpp)
      add_test(NAME kvse_${demo} COMMAND kvse_${demo} --scan)
      set_tests_properties(kvse_${demo} PROPERTIES
        DISABLED TRUE LABELS "requires_hardware;requires_nvme_xfs")
    endforeach()

    if(KVSE_CMD_TRANSPORT_SOURCE OR KVSE_CMD_TRANSPORT_LIBRARIES)
      kvse_test_binary(kvse_cw_cr_integration integration/external_cmd.cpp)
      if(KVSE_CMD_TRANSPORT_SOURCE)
        target_sources(kvse_cw_cr_integration PRIVATE ${KVSE_CMD_TRANSPORT_SOURCE})
      endif()
      if(KVSE_CMD_TRANSPORT_INCLUDE_DIRS)
        target_include_directories(kvse_cw_cr_integration PRIVATE ${KVSE_CMD_TRANSPORT_INCLUDE_DIRS})
      endif()
      if(KVSE_CMD_TRANSPORT_LIBRARIES)
        target_link_libraries(kvse_cw_cr_integration PRIVATE ${KVSE_CMD_TRANSPORT_LIBRARIES})
      endif()
    else()
      # Keep the legacy executable name while compiling the built-in driver once.
      add_executable(kvse_cw_cr_integration $<TARGET_OBJECTS:kvse_roundtrip_main>)
      target_link_libraries(kvse_cw_cr_integration PRIVATE kv_storage_engine)
    endif()
    add_test(NAME kvse_cw_cr_integration COMMAND kvse_cw_cr_integration)
    set_tests_properties(kvse_cw_cr_integration PROPERTIES
      SKIP_RETURN_CODE 77 LABELS "requires_hardware;requires_nvme_xfs;requires_cmd_transport")
  endif()
endif()
