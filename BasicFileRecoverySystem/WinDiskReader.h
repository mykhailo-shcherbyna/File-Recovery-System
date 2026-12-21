#ifndef WINDISKREADER_H
#define WINDISKREADER_H

#ifdef _WIN32

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>
#include <string>

// keep windows.h from defining min/max macros (they break std::min/std::max)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include "IDiskReader.h"

// this is the windows version of the disk reader
// it uses the native windows api instead of TSK (this project only uses TSK on linux/macos)
// to detect which clusters are free (deleted space) we use FSCTL_GET_VOLUME_BITMAP
// which gives us a bitmap where each bit represents one cluster
// a 0-bit means the cluster is free, a 1-bit means it's in use
//
// important: you need to open a volume path like "\\.\E:" not a physical drive
// like "\\.\PhysicalDrive1" because the bitmap api only works on volumes
//
// deleted-only mode needs the bitmap and assumes cluster 0 starts at byte 0 of
// the volume. that is true for NTFS; on FAT/exFAT the clusters start after the
// FAT tables, so the bitmap is not used there and main.cpp falls back to a
// full scan.
//
// raw volume handles only accept reads whose offset and length are multiples
// of the sector size, so read() goes through an aligned bounce buffer. it also
// passes the offset in an OVERLAPPED structure instead of moving the shared file
// pointer, so several extraction threads can read at the same time.
struct WinDiskReader : IDiskReader {

    HANDLE        drive_handle = INVALID_HANDLE_VALUE;
    std::int64_t  disk_size = 0;
    std::size_t   cluster_size = 4096;
    std::size_t   sector_size = 512;
    std::uint64_t total_clusters = 0;
    std::string   fs_name;  // e.g. "NTFS", empty if unknown

    // one bit per cluster: 1 = allocated (in use), 0 = free (deleted space)
    std::vector<std::uint8_t> alloc_bitmap;
    bool bitmap_loaded = false;

    explicit WinDiskReader(const std::string& path) {
        // open the volume for reading - we need GENERIC_READ and both share flags
        // so windows doesn't block us while the volume is mounted
        drive_handle = CreateFileA(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );

        if (drive_handle == INVALID_HANDLE_VALUE) {
            std::cerr << "WinDiskReader: cannot open " << path
                << " (error " << GetLastError() << ")" << std::endl;
            disk_size = 0;
            cluster_size = 512;
            total_clusters = 0;
            return;
        }

        // get the total size of the disk in bytes
        LARGE_INTEGER li{};
        if (DeviceIoControl(drive_handle, IOCTL_DISK_GET_LENGTH_INFO,
            nullptr, 0, &li, sizeof(li), nullptr, nullptr)) {
            disk_size = li.QuadPart;
        }
        else {
            disk_size = 0;
        }

        // get the real cluster size from the filesystem
        // we can't just use the sector size (512 bytes) because NTFS clusters
        // are usually 4096 bytes (8 sectors) - using the wrong size would mess
        // up our block calculations and bitmap lookups
        cluster_size = 4096; // safe default if the call below fails
        // the path ends in "X:" (e.g. "\\.\E:"), so the colon is the LAST character
        // and the drive letter is the one before it
        if (path.size() >= 2 && path.back() == ':') {
            // extract drive letter from path e.g. "\\.\E:" -> "E:\"
            std::string root = "";
            root += path[path.size() - 2];
            root += ":\\";
            DWORD sectors_per_cluster = 0;
            DWORD bytes_per_sector = 0;
            DWORD free_clusters = 0;
            DWORD total_clusters_win = 0;
            if (GetDiskFreeSpaceA(root.c_str(),
                &sectors_per_cluster,
                &bytes_per_sector,
                &free_clusters,
                &total_clusters_win)) {
                cluster_size = static_cast<std::size_t>(sectors_per_cluster) *
                    static_cast<std::size_t>(bytes_per_sector);
            }
        }

        // sector size: needed to align raw reads
        DISK_GEOMETRY geometry{};
        DWORD geometry_bytes = 0;
        if (DeviceIoControl(drive_handle, IOCTL_DISK_GET_DRIVE_GEOMETRY,
            nullptr, 0, &geometry, sizeof(geometry), &geometry_bytes, nullptr) &&
            geometry.BytesPerSector >= 512 &&
            (geometry.BytesPerSector & (geometry.BytesPerSector - 1)) == 0) {
            sector_size = geometry.BytesPerSector;
        }

        // filesystem name, so we know whether the bitmap maps to volume offsets
        if (path.size() >= 2 && path.back() == ':') {
            std::string root;
            root += path[path.size() - 2];
            root += ":\\";
            char name[MAX_PATH + 1] = {};
            if (GetVolumeInformationA(root.c_str(), nullptr, 0, nullptr, nullptr,
                nullptr, name, sizeof(name))) {
                fs_name = name;
            }
        }

        total_clusters = (disk_size > 0 && cluster_size > 0)
            ? static_cast<std::uint64_t>(disk_size) / cluster_size
            : 0;

        std::cout << "WinDiskReader: cluster size = " << cluster_size << " bytes"
            << ", sector size = " << sector_size << " bytes"
            << (fs_name.empty() ? std::string() : ", filesystem = " + fs_name)
            << "." << std::endl;

        if (fs_name.empty() || fs_name == "NTFS") {
            load_bitmap();
        }
        else {
            std::cerr << "WinDiskReader: " << fs_name << " volume - the allocation bitmap"
                " does not start at byte 0 here, so deleted-only detection is disabled\n";
        }
    }

    WinDiskReader(const WinDiskReader&) = delete;
    WinDiskReader& operator=(const WinDiskReader&) = delete;

    ~WinDiskReader() override {
        if (drive_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(drive_handle);
        }
    }

    // true when the volume could be opened (disk_size > 0)
    bool ok() const { return drive_handle != INVALID_HANDLE_VALUE && disk_size > 0; }

    // true when allocated/free information is available (needed for deleted-only mode)
    bool has_allocation_info() const { return bitmap_loaded; }

    // IDiskReader interface - these are what the carvers actually call
    std::int64_t  size()        const override { return disk_size; }
    std::size_t   block_size()  const override { return cluster_size; }
    std::uint64_t block_count() const override { return total_clusters; }

    // reads raw bytes from the disk at the given offset.
    // any offset/length works: we read the surrounding sector-aligned range into
    // an aligned bounce buffer and copy out the requested part. returns the
    // number of bytes copied (0 at the end of the disk) or -1 on error.
    std::int64_t read(std::int64_t offset, char* buf, std::size_t len) override {
        if (drive_handle == INVALID_HANDLE_VALUE || buf == nullptr || offset < 0) return -1;
        if (len == 0 || offset >= disk_size) return 0;

        // never read past the end of the volume
        const std::uint64_t left = static_cast<std::uint64_t>(disk_size - offset);
        if (static_cast<std::uint64_t>(len) > left) len = static_cast<std::size_t>(left);

        const std::uint64_t sector = sector_size;
        const std::uint64_t first = (static_cast<std::uint64_t>(offset) / sector) * sector;
        const std::uint64_t last = ((static_cast<std::uint64_t>(offset) + len + sector - 1) / sector) * sector;
        const std::uint64_t span = last - first;
        if (span > MAXDWORD) return -1;

        // + sector bytes so the start of the buffer can be aligned to a sector
        std::vector<char> bounce(static_cast<std::size_t>(span + sector));
        std::uintptr_t p = reinterpret_cast<std::uintptr_t>(bounce.data());
        p = (p + sector - 1) & ~static_cast<std::uintptr_t>(sector - 1);
        char* aligned = reinterpret_cast<char*>(p);

        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(first & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(first >> 32);

        DWORD bytes_read = 0;
        if (!ReadFile(drive_handle, aligned, static_cast<DWORD>(span), &bytes_read, &ov)) {
            return (GetLastError() == ERROR_HANDLE_EOF) ? 0 : -1;
        }

        const std::uint64_t skip = static_cast<std::uint64_t>(offset) - first;
        if (bytes_read <= skip) return 0;
        const std::size_t n = static_cast<std::size_t>(
            (std::min)(static_cast<std::uint64_t>(len), static_cast<std::uint64_t>(bytes_read) - skip));
        std::memcpy(buf, aligned + skip, n);
        return static_cast<std::int64_t>(n);
    }

    // reads one cluster from disk and tells us if it's allocated or free
    // we use the bitmap we loaded in the constructor to check the allocation status
    bool get_block(std::uint64_t index, BlockInfo& out) override {
        if (drive_handle == INVALID_HANDLE_VALUE) return false;
        if (index >= total_clusters) return false;

        out.index = index;
        out.size = cluster_size;
        out.data.resize(cluster_size);

        std::int64_t byte_offset = static_cast<std::int64_t>(index) *
            static_cast<std::int64_t>(cluster_size);

        std::int64_t bytes_read = read(byte_offset,
            reinterpret_cast<char*>(out.data.data()),
            cluster_size);
        if (bytes_read <= 0) return false;

        // handle short reads at the end of the disk
        if (static_cast<std::size_t>(bytes_read) < cluster_size) {
            out.data.resize(static_cast<std::size_t>(bytes_read));
            out.size = static_cast<std::size_t>(bytes_read);
        }

        // a cluster is unallocated when its bit in the bitmap is 0
        out.is_unalloc = bitmap_loaded ? !get_bitmap_bit(index) : false;
        return true;
    }

private:
    // loads the NTFS allocation bitmap from the volume
    // the bitmap tells us which clusters are free and which are in use
    // this only works on volume paths like "\\.\E:" not raw physical drives
    // if it fails every cluster reads as allocated, so deleted-only mode would
    // find nothing - main.cpp checks has_allocation_info() and falls back to a
    // full-disk scan
    void load_bitmap() {
        STARTING_LCN_INPUT_BUFFER start{};
        start.StartingLcn.QuadPart = 0;

        DWORD bytes_ret = 0;
        std::vector<std::uint8_t> raw(sizeof(VOLUME_BITMAP_BUFFER) + 8192, 0);

        BOOL ok = DeviceIoControl(
            drive_handle,
            FSCTL_GET_VOLUME_BITMAP,
            &start, sizeof(start),
            raw.data(), static_cast<DWORD>(raw.size()),
            &bytes_ret,
            nullptr
        );

        // windows might say ERROR_MORE_DATA if our buffer was too small
        // in that case we resize and try again
        if (!ok && GetLastError() == ERROR_MORE_DATA) {
            auto* vbb = reinterpret_cast<VOLUME_BITMAP_BUFFER*>(raw.data());
            std::uint64_t bitmap_bytes =
                (static_cast<std::uint64_t>(vbb->BitmapSize.QuadPart) + 7) / 8;
            if (sizeof(VOLUME_BITMAP_BUFFER) + bitmap_bytes > MAXDWORD) {
                std::cerr << "WinDiskReader: volume bitmap too large - unallocated detection disabled\n";
                bitmap_loaded = false;
                return;
            }
            raw.resize(static_cast<std::size_t>(sizeof(VOLUME_BITMAP_BUFFER) + bitmap_bytes));

            ok = DeviceIoControl(
                drive_handle,
                FSCTL_GET_VOLUME_BITMAP,
                &start, sizeof(start),
                raw.data(), static_cast<DWORD>(raw.size()),
                &bytes_ret,
                nullptr
            );
        }

        if (!ok) {
            std::cerr << "WinDiskReader: FSCTL_GET_VOLUME_BITMAP failed (error "
                << GetLastError() << ") - unallocated detection disabled\n";
            bitmap_loaded = false;
            return;
        }

        auto* vbb = reinterpret_cast<VOLUME_BITMAP_BUFFER*>(raw.data());
        std::uint64_t num_clusters = static_cast<std::uint64_t>(vbb->BitmapSize.QuadPart);
        std::uint64_t bitmap_bytes = (num_clusters + 7) / 8;

        alloc_bitmap.assign(vbb->Buffer, vbb->Buffer + bitmap_bytes);
        total_clusters = num_clusters;
        bitmap_loaded = true;

        std::cout << "WinDiskReader: bitmap loaded ("
            << num_clusters << " clusters)." << std::endl;
    }

    // returns true if cluster index is allocated (bit = 1 in the bitmap)
    bool get_bitmap_bit(std::uint64_t index) const {
        std::uint64_t byte_idx = index / 8;
        std::uint8_t  bit_idx = static_cast<std::uint8_t>(index % 8);
        if (byte_idx >= alloc_bitmap.size()) return false;
        return (alloc_bitmap[byte_idx] >> bit_idx) & 1u;
    }
};

#endif // _WIN32
#endif // WINDISKREADER_H
