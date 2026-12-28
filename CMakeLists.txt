cmake_minimum_required(VERSION 3.20)
project(kv_storage_engine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(KVSE_WITH_XAL "Build XAL/XNVMe adapters" OFF)
option(KVSE_BUILD_TESTS "Build unit tests" ON)

add_library(kv_storage_engine
  src/file_pool.cpp
  src/xal_extent_resolver.cpp
  src/l2p.cpp
  src/metadata_log.cpp
  src/cmd_page.cpp
  src/storage_engine.cpp
)

target_include_directories(kv_storage_engine PUBLIC include)
target_compile_options(kv_storage_engine PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
target_link_libraries(kv_storage_engine PUBLIC pthread)

if(KVSE_WITH_XAL)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(XNVME REQUIRED IMPORTED_TARGET xnvme)
  pkg_check_modules(XAL REQUIRED IMPORTED_TARGET xal)

  target_compile_definitions(kv_storage_engine PUBLIC KVSE_WITH_XAL=1)
  target_sources(kv_storage_engine PRIVATE src/xnvme_device.cpp)
  target_link_libraries(kv_storage_engine PUBLIC PkgConfig::XNVME PkgConfig::XAL)
endif()

if(KVSE_BUILD_TESTS)
  enable_testing()

  add_executable(kvse_smoke tests/smoke.cpp)
  target_link_libraries(kvse_smoke PRIVATE kv_storage_engine)

  # 新增：完整写流程demo
  add_executable(kvse_write_demo tests/write_flow_demo.cpp)
  target_link_libraries(kvse_write_demo PRIVATE kv_storage_engine)

  add_test(NAME kvse_smoke COMMAND kvse_smoke)
  add_test(NAME kvse_write_demo COMMAND kvse_write_demo)

  # Software-only DRAM<->NAND model for validating cw/cr packet semantics.
  add_executable(kvse_mock_cw_cr_demo tests/mock_cw_cr_demo.cpp)
  target_link_libraries(kvse_mock_cw_cr_demo PRIVATE kv_storage_engine)
  add_test(NAME kvse_mock_cw_cr_demo COMMAND kvse_mock_cw_cr_demo)

  add_executable(kvse_cpu_core_tests tests/unit/test_cpu_core.cpp)
  target_link_libraries(kvse_cpu_core_tests PRIVATE kv_storage_engine)
  add_test(NAME kvse_cpu_core_tests COMMAND kvse_cpu_core_tests)

  #======== 新增 xal 相关的 demo：仅 KVSE_WITH_XAL=ON 才编译 ==========
  if(KVSE_WITH_XAL)
    # 1. xal_chunk_demo
    add_executable(kvse_xal_chunk_demo tests/xal_chunk_demo.cpp)
    target_link_libraries(kvse_xal_chunk_demo PRIVATE kv_storage_engine)
    add_test(NAME kvse_xal_chunk_demo COMMAND kvse_xal_chunk_demo)
    set_tests_properties(kvse_xal_chunk_demo PROPERTIES
      DISABLED TRUE
      LABELS "requires_hardware;requires_nvme_xfs"
    )

    # 2. 新增：xal_storage_engine_demo
    add_executable(kvse_xal_storage_engine_demo tests/xal_storage_engine_demo.cpp)
    # 链接主库，主库已经携带 PkgConfig::XNVME PkgConfig::XAL 依赖
    target_link_libraries(kvse_xal_storage_engine_demo PRIVATE kv_storage_engine)
    
    # 注册测试，同样因为依赖 NVMe+XFS 硬件环境，标记为 DISABLED 需要手动执行
    add_test(NAME kvse_xal_storage_engine_demo COMMAND kvse_xal_storage_engine_demo)
    set_tests_properties(kvse_xal_storage_engine_demo PROPERTIES
      DISABLED TRUE
      LABELS "requires_hardware;requires_nvme_xfs"
    )
  endif()

endif()