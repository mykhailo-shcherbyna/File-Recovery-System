#ifndef CARVER_H
#define CARVER_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "IDiskReader.h"
#include "File.h"

#undef min
#undef max

// base class shared by both SingleThreadCarver and MultiThreadCarver
// it holds everything that both carvers need - the disk reader, the list
// of discoveries, the output folder, and some helper functions
// we use IDiskReader* instead of TSK directly so this compiles on both
// windows (WinDiskReader) and linux (TskDiskReader) without any changes here
struct Carver {

    // stores exactly where on disk we found a file header
    // we track both the block number and the byte offset within that block
    // because that's how both TSK and WinDiskReader think about disk positions
    struct Location {
        std::uint64_t block_address;    // which block on disk the header is in
        std::size_t   byte_offset;      // how many bytes into that block the header starts
        std::int64_t  physical_address; // absolute byte position from the start of the disk

        // the address is computed in unsigned 64-bit arithmetic and then stored
        // as int64, which holds any real disk offset (up to 8 EiB)
        Location(std::uint64_t l_block, std::size_t l_offset, std::size_t block_size)
            : block_address(l_block)
            , byte_offset(l_offset)
            , physical_address(static_cast<std::int64_t>(l_block * block_size + l_offset))
        {}
    };

    // represents one file we found - stores its type, name, and where it is on disk
    // the name is generated automatically from the physical address so it's always unique
    struct Discovery {
        std::string type;     // file extension e.g. "jpg"
        std::string name;     // auto-generated filename based on physical address
        Location    location; // where on disk the header was found

        Discovery(const std::string& d_type, const Location& d_location)
            : type(d_type)
            , name("file_" + std::to_string(d_location.physical_address) + "." + d_type)
            , location(d_location)
        {}

        // shortcut accessors so we don't have to type File::FORMATS.at(type) everywhere.
        // the carvers only create discoveries with a type taken from File::FORMATS,
        // so at() does not throw; an unknown type would raise std::out_of_range
        const File::Format& get_format()  const { return File::FORMATS.at(type); }
        std::size_t         get_max_size() const { return get_format().max_size; }
        const std::vector<std::uint8_t>& get_header() const { return get_format().header; }
        const std::vector<std::uint8_t>& get_footer() const { return get_format().footer; }
        std::uint64_t get_block_address() const { return location.block_address; }
        std::size_t   get_byte_offset()   const { return location.byte_offset; }
    };

    IDiskReader*           disk = nullptr;   // the disk we are scanning
    std::vector<Discovery> discoveries;      // all files found so far
    std::string            output_directory; // where we save the recovered files

    // we take an IDiskReader* instead of a file path because main.cpp already
    // opened the disk and chose the right reader for the current platform
    // this keeps all the platform-specific code in one place (main.cpp)
    explicit Carver(
        IDiskReader* disk_reader,
        const std::string& c_output_directory
    )
        : disk(disk_reader)
        , output_directory(c_output_directory)
    {
        if (disk == nullptr)
            throw std::invalid_argument("Carver: disk reader is null");

        // clear any old results from a previous run and create fresh folders.
        // this deletes the whole folder, so refuse anything that looks like a
        // root, the current folder or its parent
        const std::filesystem::path out(c_output_directory);
        const std::filesystem::path norm = out.lexically_normal();
        if (out.empty() || norm == "." || norm == ".." || norm == norm.root_path())
            throw std::invalid_argument("Carver: refusing to use '" + c_output_directory +
                "' as output folder (it would be deleted)");

        if (std::filesystem::exists(out)) {
            std::cout << "Removing previous results in " << c_output_directory << std::endl;
            std::filesystem::remove_all(out);
        }
        std::filesystem::create_directories(out);
    }

    // noexcept, like every destructor: the derived destructors only close the
    // queue and join threads that have already finished
    virtual ~Carver() = default;

    // these are implemented differently in SingleThreadCarver and MultiThreadCarver
    virtual void scan() = 0;
    virtual void extract() = 0;

    // convenience method to run a full scan then extract in one call
    void run() {
        scan();
        extract();
    }

    // returns the size of the longest header or footer we know about
    // SingleThreadCarver holds back this many bytes at the end of its window,
    // so a signature that straddles a block boundary is never missed
    // (MultiThreadCarver sizes its chunk overlap from the longest header)
    std::size_t get_max_signature_size() const {
        std::size_t max_size = 0;
        for (const auto& [type, format] : File::FORMATS) {
            max_size = std::max({ max_size, format.header.size(), format.footer.size() });
        }
        return max_size;
    }

    // decides where a file being carved ends. called after every block is
    // appended to `data`. returns true when extraction should stop.
    //
    // footer search only looks at the newest block (plus footer.size() - 1 bytes
    // before it, in case the footer straddles the block boundary). inside that
    // window we take the LAST footer match, because footer bytes such as FF D9
    // also show up inside the data. note that this still stops at the first
    // block that contains a footer at all, so a jpg with an embedded thumbnail
    // (which has its own FF D9) can be cut short - a known carving limitation.
    //
    // pending_end remembers the end position when the footer was found but the
    // format's footer_extra bytes (e.g. the rest of the zip EOCD) are not read yet.
    static bool find_file_end(std::vector<std::uint8_t>& data,
        const File::Format& fmt,
        std::size_t block_size,
        std::size_t& pending_end) {

        if (pending_end == 0 && !fmt.footer.empty() && data.size() >= fmt.footer.size()) {
            const auto& footer = fmt.footer;
            const std::size_t window = block_size + footer.size() - 1;
            const std::size_t search_start = data.size() > window ? data.size() - window : 0;

            auto last_match = data.end();
            auto it = data.begin() + static_cast<std::ptrdiff_t>(search_start);
            while (true) {
                auto found = std::search(it, data.end(), footer.begin(), footer.end());
                if (found == data.end()) break;
                last_match = found; // keep updating - last match wins
                it = found + 1;
            }

            if (last_match != data.end()) {
                pending_end = static_cast<std::size_t>(std::distance(data.begin(), last_match))
                    + footer.size() + fmt.footer_extra;
            }
        }

        if (pending_end != 0 && data.size() >= pending_end) {
            data.resize(pending_end);
            return true;
        }

        // formats without a footer (or whose footer never showed up) stop at max_size
        if (data.size() >= fmt.max_size) {
            data.resize(fmt.max_size);
            return true;
        }
        return false;
    }

    // reads one discovered file from disk, block by block, starting at its header.
    // this is contiguous carving: we stop at the footer, at max_size, at the end
    // of the disk, at a block that cannot be read, or - when stop_at_allocated is
    // set (deleted-only mode) - at the first allocated block, because that block
    // belongs to another, live file.
    // both carvers use this so they always agree on what was recovered.
    void carve_file(const Discovery& disc, bool stop_at_allocated,
        std::vector<std::uint8_t>& out) const {
        const File::Format& fmt = disc.get_format();
        const std::size_t   blk_size = disk->block_size();
        const std::uint64_t blk_count = disk->block_count();

        out.clear();
        // start small and grow as needed: min(max_size, 50 blocks), written so
        // that blk_size * 50 is only computed when it cannot overflow
        out.reserve(blk_size > fmt.max_size / 50 ? fmt.max_size : blk_size * 50);

        std::size_t byte_offset = disc.get_byte_offset();
        std::size_t pending_end = 0;

        for (std::uint64_t bi = disc.get_block_address(); bi < blk_count; ++bi) {
            BlockInfo blk;
            if (!disk->get_block(bi, blk)) break;
            if (stop_at_allocated && !blk.is_unalloc) break;

            // append this block, skipping the initial offset on the first block.
            // the size check protects against a short block at the end of the disk
            if (byte_offset < blk.data.size()) {
                out.insert(out.end(),
                    blk.data.begin() + static_cast<std::ptrdiff_t>(byte_offset),
                    blk.data.end());
            }
            byte_offset = 0;

            if (find_file_end(out, fmt, blk_size, pending_end)) break;
        }
    }

    // writes a recovered file to <output>/<valid|corrupted>/<type>/<name>.
    // the type folder is created on demand so empty folders never appear.
    // returns false if the file could not be written.
    bool save_file(const Discovery& disc, bool is_valid,
        const std::vector<std::uint8_t>& data) const {
        if (data.empty()) return true; // nothing to write

        const std::filesystem::path dir = std::filesystem::path(output_directory)
            / (is_valid ? "valid" : "corrupted") / disc.type;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec); // safe to call from several threads
        if (ec) return false;

        std::ofstream out(dir / disc.name, std::ios::binary);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
        out.close(); // flush here so an error while flushing is reported too
        return !out.fail();
    }

    // checks if the `size` bytes at `data` start with the given signature
    // we check the first byte separately as a quick rejection - if byte 0
    // doesn't match we skip the full comparison, which speeds things up a lot
    // it's static so both carvers can call it without needing an instance
    static bool is_signature(const std::uint8_t* data, std::size_t size,
        const std::vector<std::uint8_t>& signature) {
        if (data == nullptr || signature.empty() || size < signature.size()) return false;
        if (data[0] != signature[0]) return false; // quick reject
        return std::equal(signature.begin(), signature.end(), data);
    }
};

#endif // CARVER_H
