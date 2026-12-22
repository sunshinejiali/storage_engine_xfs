#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// xal / xnvme 头文件
#include <xal/xal.h>
#include <xnvme/xnvme.h>

// 和设计文档对齐
using LbaRange = struct {
    uint64_t start_lba;
    uint64_t lba_count;
};

/**
 * @brief 模拟FilePool：创建预分配的chunk文件，posix_fallocate预占空间
 * @param path 文件路径
 * @param chunk_size 字节，例如 64MiB
 * @return fd，失败返回‑1
 */
int create_prealloc_chunk(const char *path, size_t chunk_size) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "open %s failed: %s\n", path, strerror(errno));
        return -1;
    }
    // 预分配磁盘空间，XFS下会生成物理extent
    int ret = posix_fallocate(fd, 0, chunk_size);
    if (ret != 0) {
        fprintf(stderr, "posix_fallocate failed: %s\n", strerror(ret));
        close(fd);
        return -1;
    }
    printf("created & fallocate chunk: %s size=%zu bytes\n", path, chunk_size);
    return fd;
}

/**
 * @brief 使用XAL将文件fd解析得到LbaRange（FIEMAP后端）
 * @param xal_ctx 已经初始化好的xal上下文
 * @param fd 预分配chunk文件fd
 * @param file_offset 文件内字节偏移
 * @param out_lba 输出namespace绝对LBA
 * @param out_lba_cnt 输出LBA数量
 * @return 0成功，非0失败
 */
int resolve_fd_to_lba(struct xal *xal_ctx, int fd, uint64_t file_offset,
                      uint64_t *out_lba, uint64_t *out_lba_cnt) {
    struct xal_extent ext {};
    int rc = xal_extent_in_lba(xal_ctx, fd, file_offset, &ext);
    if (rc != 0) {
        fprintf(stderr, "xal_extent_in_lba rc=%d\n", rc);
        return rc;
    }

    // 过滤不合法extent：UNWRITTEN / NOADDR / SHARED（设计文档强制要求）
    if (ext.flags & (XAL_EXT_UNWRITTEN | XAL_EXT_NOADDR | XAL_EXT_SHARED)) {
        fprintf(stderr, "extent invalid flags: 0x%x\n", (unsigned)ext.flags);
        return -EINVAL;
    }

    *out_lba = ext.lba;
    *out_lba_cnt = ext.nlb;
    printf("xal resolve ok: file_offset=%lu → ns lba=%lu, nlb=%lu\n",
           (unsigned long)file_offset, (unsigned long)*out_lba,
           (unsigned long)*out_lba_cnt);
    return 0;
}

int main(int argc, char **argv) {
    const char *dev_uri = nullptr;
    const char *xfs_mountpoint = nullptr;
    const char *chunk_file_path = "./pool‑chunk‑0.bin";
    const size_t chunk_sz = 64 * 1024 * 1024; // 64MiB

    // 用法示例: ./xal_chunk_demo /dev/nvme0n1 /mnt/xfs_pool
    if (argc >= 3) {
        dev_uri = argv[1];
        xfs_mountpoint = argv[2];
    } else {
        fprintf(stdout, "usage: %s <nvme‑ns‑uri> <xfs‑mount‑point>\n", argv[0]);
        fprintf(stdout, "example: %s /dev/nvme0n1 /mnt/xfs_pool\n", argv[0]);
        fprintf(stdout, "WSL:只能编译，解析LBA无物理意义\n");
    }

    //==== 1. 打开xnvme设备（XAL需要绑定nvme namespace）====
    struct xnvme_dev *dev = nullptr;
    if (dev_uri) {
        int rc = xnvme_dev_open(dev_uri, &dev);
        if (rc) {
            fprintf(stderr, "xnvme_dev_open %s failed rc=%d\n", dev_uri, rc);
            return EXIT_FAILURE;
        }
    }

    //==== 2.初始化XAL，FIEMAP后端，对应设计文档XalExtentResolver ====
    struct xal_opts xal_opts {};
    xal_opts.be = XAL_BACKEND_FIEMAP;
    xal_opts.watch_mode = XAL_WATCHMODE_NONE;
    xal_opts.mountpoint = xfs_mountpoint;
    struct xal *xal_ctx = nullptr;

    if (dev) {
        int rc = xal_initialize(dev, &xal_opts, &xal_ctx);
        if (rc != 0) {
            fprintf(stderr, "xal_initialize failed rc=%d\n", rc);
            xnvme_dev_close(dev);
            return EXIT_FAILURE;
        }
    }

    //====3. 创建预分配chunk文件 ====
    int fd = create_prealloc_chunk(chunk_file_path, chunk_sz);
    if (fd < 0) {
        if (xal_ctx)
            xal_finalize(xal_ctx);
        if (dev)
            xnvme_dev_close(dev);
        return EXIT_FAILURE;
    }

    //====4. XAL解析文件偏移0得到对应的NVMe LBA ====
    uint64_t lba_start = 0;
    uint64_t lba_cnt = 0;
    if (xal_ctx) {
        int rc = resolve_fd_to_lba(xal_ctx, fd, 0, &lba_start, &lba_cnt);
        if (rc == 0) {
            printf("Final LbaRange: start_lba=%lu, lba_count=%lu\n",
                   (unsigned long)lba_start, (unsigned long)lba_cnt);
        } else {
            printf("resolve extent fail\n");
        }
    } else {
        printf("skip xal resolve(dev not opened, wsl mock mode)\n");
    }

    //==== 资源释放 ====
    close(fd);
    if (xal_ctx)
        xal_finalize(xal_ctx);
    if (dev)
        xnvme_dev_close(dev);

    printf("demo done\n");
    return EXIT_SUCCESS;
}
