# storage_engine_xfs

CPU 侧 KV 对象存储引擎。按对象预留盘上 DRAM 或 NAND，生成 GPU 写入计划，提交后更新 CPU L2P。启用 XAL 后可通过固件在同一 namespace 内迁移对象。

- [当前架构、地址换算、构建和测试](docs/Architecture_and_Testing.md)
- [历史设计和示意图](docs/design/Design_Architecture.md) 包含尚未实现的设想，当前代码按单一介质发布对象。
- 对外头文件位于 `include/kvstore/`，应用链接 `kv_storage_engine`。更换版本后请重新编译应用。

## 无硬件快速验证

在支持直接 I/O 的 Linux 文件系统上运行，需 CMake 3.20+ 和 C++20。

```bash
cmake -S . -B build-core -DKVSE_WITH_XAL=OFF -DKVSE_BUILD_TESTS=ON
cmake --build build-core -j4
ctest --test-dir build-core --output-on-failure
```

这 6 项测试不访问裸盘。实际设备请先阅读上面的测试说明，核对双分区、XFS、HOMI 和固件队列。保留原脚本入口 `tests/kvse-real-test.sh` 和 `tests/kvse-sdk-test.sh`。
