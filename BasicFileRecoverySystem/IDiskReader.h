#pragma once
#ifndef IDISKREADER_H
#define IDISKREADER_H

#include <cstdint>
#include <cstddef>
#include <vector>

// ---------------------------------------------------------------------------
// Block descriptor - the platform-agnostic counterpart of TSK_FS_BLOCK
// ---------------------------------------------------------------------------
struct BlockInfo {
    std::uint64_t index;       // Block index on disk
    std::size_t   size;        // Block size in bytes
    std::vector<std::uint8_t> data;
    bool          is_unalloc;  // true = free/deleted space
};

// ---------------------------------------------------------------------------
// IDiskReader - abstract interface that the carvers talk to
// Implementations: TskDiskReader (Linux/macOS), WinDiskReader (Windows)
//
// read() and get_block() must be safe to call from several threads at once:
// MultiThreadCarver's parallel extraction reads files concurrently.
// get_block() may return fewer than block_size() bytes for the last block.
// ---------------------------------------------------------------------------
struct IDiskReader {
    virtual ~IDiskReader() = default;

    // Total size of the disk/image in bytes
    virtual std::int64_t size() const = 0;

    // Size of one filesystem block in bytes
    virtual std::size_t block_size() const = 0;

    // Total number of blocks on the filesystem
    virtual std::uint64_t block_count() const = 0;

    // Read raw bytes from disk at byte offset.
    // Returns number of bytes actually read, or -1 on error.
    virtual std::int64_t read(std::int64_t offset, char* buf, std::size_t len) = 0;

    // Fill a BlockInfo for block index i.
    // Returns false if the block cannot be read.
    virtual bool get_block(std::uint64_t index, BlockInfo& out) = 0;
};

#endif // IDISKREADER_H
