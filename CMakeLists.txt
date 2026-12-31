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
  src/xal_extent_resolver.cpp
  src/l2p.cpp
  src/metadata_log.cpp
  src/cmd_page.cpp
  src/sdk_cmd_transport.cpp
  src/firmware_mover.cpp
  src/data_movement.cpp
  src/storage_engine.cpp
)

target_include_directories(kv_storage_engine PUBLIC include)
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
  target_sources(kv_storage_engine PRIVATE src/xnvme_device.cpp)
  # The real driver and engine entry point are available with tests disabled.
  add_executable(kvse_sdk_roundtrip tools/kvse_sdk_roundtrip.cpp)
  target_link_libraries(kvse_sdk_roundtrip PRIVATE kv_storage_engine)
endif()

add_executable(kvse_layout tools/kvse_layout.cpp)
target_link_libraries(kvse_layout PRIVATE kv_storage_engine)

if(KVSE_BUILD_TESTS)
  enable_testing()
  add_executable(kvse_ublk_discovery tests/unit/test_ublk_discovery.cpp)
  target_link_libraries(kvse_ublk_discovery PRIVATE kv_storage_engine)
  add_test(NAME kvse_ublk_discovery COMMAND kvse_ublk_discovery)

  add_executable(kvse_partition tests/unit/test_namespace_layout.cpp)
  target_link_libraries(kvse_partition PRIVATE kv_storage_engine)
  add_test(NAME kvse_partition COMMAND kvse_partition)

  add_executable(kvse_smoke tests/smoke.cpp)
  target_link_libraries(kvse_smoke PRIVATE kv_storage_engine)

  # 新增：完整写流程demo
  add_executable(kvse_write_demo tests/write_flow_demo.cpp)
  target_link_libraries(kvse_write_demo PRIVATE kv_storage_engine)

  # The legacy smoke/write tests use assert for checks and setup calls.
  target_compile_options(kvse_smoke PRIVATE -UNDEBUG)
  target_compile_options(kvse_write_demo PRIVATE -UNDEBUG)
  add_test(NAME kvse_smoke COMMAND kvse_smoke)
  add_test(NAME kvse_write_demo COMMAND kvse_write_demo)

  add_executable(kvse_cpu_core_tests tests/unit/test_cpu_core.cpp)
  target_link_libraries(kvse_cpu_core_tests PRIVATE kv_storage_engine)
  add_test(NAME kvse_cpu_core_tests COMMAND kvse_cpu_core_tests)

  #======== 新增 xal 相关的 demo：仅 KVSE_WITH_XAL=ON 才编译 ==========
  if(KVSE_WITH_XAL)
    add_executable(kvse_xal_tests tests/unit/test_xal.cpp)
    target_link_libraries(kvse_xal_tests PRIVATE kv_storage_engine)
    add_test(NAME kvse_xal_file_io COMMAND kvse_xal_tests)
    set_tests_properties(kvse_xal_file_io PROPERTIES SKIP_RETURN_CODE 77)

    # Interactive hardware diagnostic only. Never run this from ctest.
    add_executable(kvse_p6_console tests/p6_console.cpp)
    target_link_libraries(kvse_p6_console PRIVATE kv_storage_engine)

    # 1. xal_chunk_demo
    add_executable(kvse_xal_chunk_demo tests/xal_chunk_demo.cpp)
    target_link_libraries(kvse_xal_chunk_demo PRIVATE kv_storage_engine)
    add_test(NAME kvse_xal_chunk_demo COMMAND kvse_xal_chunk_demo --scan)
    set_tests_properties(kvse_xal_chunk_demo PROPERTIES
      DISABLED TRUE
      LABELS "requires_hardware;requires_nvme_xfs"
    )

    # 2. 新增：xal_storage_engine_demo
    add_executable(kvse_xal_storage_engine_demo tests/xal_storage_engine_demo.cpp)
    target_link_libraries(kvse_xal_storage_engine_demo PRIVATE kv_storage_engine)
    
    # 注册测试，同样因为依赖 NVMe+XFS 硬件环境，标记为 DISABLED 需要手动执行
    add_test(NAME kvse_xal_storage_engine_demo COMMAND kvse_xal_storage_engine_demo --scan)
    set_tests_properties(kvse_xal_storage_engine_demo PROPERTIES
      DISABLED TRUE
      LABELS "requires_hardware;requires_nvme_xfs"
    )

    # Preserve external platform adapters only when explicitly configured.
    if(KVSE_CMD_TRANSPORT_SOURCE OR KVSE_CMD_TRANSPORT_LIBRARIES)
      add_executable(kvse_cw_cr_integration tests/mock_cw_cr_demo.cpp)
    else()
      add_executable(kvse_cw_cr_integration tools/kvse_sdk_roundtrip.cpp)
    endif()
    target_link_libraries(kvse_cw_cr_integration PRIVATE kv_storage_engine)
    if(KVSE_CMD_TRANSPORT_SOURCE)
      target_sources(kvse_cw_cr_integration PRIVATE ${KVSE_CMD_TRANSPORT_SOURCE})
    endif()
    if(KVSE_CMD_TRANSPORT_INCLUDE_DIRS)
      target_include_directories(kvse_cw_cr_integration PRIVATE ${KVSE_CMD_TRANSPORT_INCLUDE_DIRS})
    endif()
    if(KVSE_CMD_TRANSPORT_LIBRARIES)
      target_link_libraries(kvse_cw_cr_integration PRIVATE ${KVSE_CMD_TRANSPORT_LIBRARIES})
    endif()
    add_test(NAME kvse_cw_cr_integration COMMAND kvse_cw_cr_integration)
    set_tests_properties(kvse_cw_cr_integration PROPERTIES
      SKIP_RETURN_CODE 77
      LABELS "requires_hardware;requires_nvme_xfs;requires_cmd_transport"
    )
  endif()

endif()