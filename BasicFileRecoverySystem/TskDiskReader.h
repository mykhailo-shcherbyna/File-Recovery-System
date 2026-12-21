#ifndef TSKDISKREADER_H
#define TSKDISKREADER_H

// Only compiled on non-Windows platforms
#ifndef _WIN32

#include <iostream>
#include <mutex>
#include <tsk/libtsk.h>
#include "IDiskReader.h"

// ---------------------------------------------------------------------------
// TskDiskReader - wraps The Sleuth Kit for Linux / macOS
//
// takes ownership of the image: the destructor closes the filesystem first and
// then the image, because tsk_fs_close() must run while the image is still open.
// callers must not close the image themselves.
//
// the filesystem is opened at byte offset 0, so the path must be a partition
// (/dev/sdb1) or a partition image - not a whole disk with a partition table.
// ---------------------------------------------------------------------------
struct TskDiskReader : IDiskReader {
    TSK_IMG_INFO* image;
    TSK_FS_INFO* fs;

    // the parallel extraction calls get_block() from several threads at once.
    // TSK keeps caches inside TSK_IMG_INFO / TSK_FS_INFO, so we serialize the
    // calls into it - disk reads are serial anyway, the threads still validate
    // and write files in parallel
    mutable std::mutex tsk_mtx;

    explicit TskDiskReader(TSK_IMG_INFO* img)
        : image(img)
        , fs(nullptr)
    {
        if (!image) return;
        fs = tsk_fs_open_img(image, 0, TSK_FS_TYPE_DETECT);
        if (!fs) {
            std::cerr << "TskDiskReader: failed to open filesystem: "
                << tsk_error_get() << std::endl;
        }
    }

    TskDiskReader(const TskDiskReader&) = delete;
    TskDiskReader& operator=(const TskDiskReader&) = delete;

    ~TskDiskReader() override {
        if (fs) tsk_fs_close(fs);
        if (image) tsk_img_close(image);
    }

    // false if no filesystem could be detected - nothing can be scanned then
    bool ok() const { return fs != nullptr; }

    std::int64_t size() const override {
        return static_cast<std::int64_t>(image->size);
    }

    std::size_t block_size() const override {
        return fs ? static_cast<std::size_t>(fs->block_size) : 512;
    }

    std::uint64_t block_count() const override {
        return fs ? static_cast<std::uint64_t>(fs->block_count) : 0;
    }

    std::int64_t read(std::int64_t offset, char* buf, std::size_t len) override {
        std::lock_guard<std::mutex> lock(tsk_mtx);
        return static_cast<std::int64_t>(
            tsk_img_read(image, static_cast<TSK_OFF_T>(offset), buf, len));
    }

    bool get_block(std::uint64_t index, BlockInfo& out) override {
        if (!fs) return false;

        std::lock_guard<std::mutex> lock(tsk_mtx);
        TSK_FS_BLOCK* blk = tsk_fs_block_get(fs, NULL, static_cast<TSK_DADDR_T>(index));
        if (!blk) return false;

        out.index = index;
        out.size = static_cast<std::size_t>(fs->block_size);
        out.is_unalloc = (blk->flags & TSK_FS_BLOCK_FLAG_UNALLOC) != 0;
        out.data.assign(blk->buf, blk->buf + fs->block_size);

        tsk_fs_block_free(blk);
        return true;
    }
};

#endif // _WIN32
#endif // TSKDISKREADER_H
#pragma once
