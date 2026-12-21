// Self-test for the carvers using an in-memory disk image.
//
// It needs no root access, no real disk and no Sleuth Kit: MemDiskReader
// implements IDiskReader over a byte vector with a per-block allocation map,
// standing in for a real disk.
//
// Build (from the repository root), as one command:
//   g++ -std=c++17 -O1 -pthread -IBasicFileRecoverySystem tests/carver_selftest.cpp -o carver_selftest
// CMake builds it by default (FRS_BUILD_TESTS=ON); run it with ctest.
//
// Exit code 0 = every check passed.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "IDiskReader.h"
#include "SingleThreadCarver.h"
#include "MultiThreadCarver.h"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// in-memory disk
// ---------------------------------------------------------------------------
struct MemDiskReader : IDiskReader {
    std::vector<std::uint8_t> image;
    std::size_t               blk;
    std::vector<bool>         allocated;   // one entry per block
    std::set<std::uint64_t>   bad_blocks;  // get_block() fails for these

    MemDiskReader(std::size_t num_blocks, std::size_t block_size)
        : image(num_blocks * block_size, 0), blk(block_size), allocated(num_blocks, false) {}

    std::int64_t  size()        const override { return static_cast<std::int64_t>(image.size()); }
    std::size_t   block_size()  const override { return blk; }
    std::uint64_t block_count() const override { return allocated.size(); }

    std::int64_t read(std::int64_t offset, char* buf, std::size_t len) override {
        if (offset < 0) return -1;
        if (static_cast<std::size_t>(offset) >= image.size()) return 0;
        std::size_t n = std::min(len, image.size() - static_cast<std::size_t>(offset));
        std::memcpy(buf, image.data() + offset, n);
        return static_cast<std::int64_t>(n);
    }

    bool get_block(std::uint64_t index, BlockInfo& out) override {
        if (index >= allocated.size() || bad_blocks.count(index)) return false;
        out.index = index;
        out.size = blk;
        out.is_unalloc = !allocated[index];
        out.data.assign(image.begin() + index * blk, image.begin() + (index + 1) * blk);
        return true;
    }

    void put(std::size_t offset, const std::vector<std::uint8_t>& bytes) {
        std::copy(bytes.begin(), bytes.end(), image.begin() + offset);
    }
    void set_alloc(std::size_t first, std::size_t last_inclusive, bool value = true) {
        for (std::size_t i = first; i <= last_inclusive; ++i) allocated[i] = value;
    }
};

// ---------------------------------------------------------------------------
// tiny test framework
// ---------------------------------------------------------------------------
static int g_failed = 0;
static int g_passed = 0;

#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (cond) { ++g_passed; std::cerr << "  ok   " << msg << "\n"; }         \
        else      { ++g_failed; std::cerr << "  FAIL " << msg << "\n"; }         \
    } while (0)

// silence the carvers' progress output while a test runs
struct QuietCout {
    std::ostringstream sink;
    std::streambuf*    old;
    QuietCout() : old(std::cout.rdbuf(sink.rdbuf())) {}
    ~QuietCout() { std::cout.rdbuf(old); }
};

static fs::path g_root;

static std::string outdir(const std::string& name) {
    return (g_root / name).string();
}

template <typename C>
static std::vector<std::pair<std::int64_t, std::string>> found(const C& carver) {
    std::vector<std::pair<std::int64_t, std::string>> v;
    for (const auto& d : carver.discoveries) v.emplace_back(d.location.physical_address, d.type);
    std::sort(v.begin(), v.end());
    return v;
}

static bool has(const std::vector<std::pair<std::int64_t, std::string>>& v,
                std::int64_t off, const std::string& type) {
    return std::find(v.begin(), v.end(), std::make_pair(off, type)) != v.end();
}

static std::uintmax_t file_size_or_zero(const fs::path& p) {
    std::error_code ec;
    auto s = fs::file_size(p, ec);
    return ec ? 0 : s;
}

static fs::path out_file(const std::string& dir, bool valid, const std::string& type, std::int64_t off) {
    return fs::path(dir) / (valid ? "valid" : "corrupted") / type /
           ("file_" + std::to_string(off) + "." + type);
}

// a fake but structurally plausible PNG: header, filler, IEND trailer
static std::vector<std::uint8_t> make_png(std::size_t total) {
    std::vector<std::uint8_t> v = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    while (v.size() + 8 < total) v.push_back(static_cast<std::uint8_t>(0x20 + (v.size() % 50)));
    const std::uint8_t iend[] = {0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    v.insert(v.end(), iend, iend + 8);
    return v;
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

// A header inside the 8-byte tail of a full 1 MiB chunk, directly followed by an
// allocated block. The tail is flushed as its own task, which must carry the
// tail's own start offset: the header is reported once, at its real offset.
static void test_tail_flush_offset() {
    std::cerr << "[tail flush offset]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(300, bs);
    disk.set_alloc(256, 299);                   // run of exactly 256 blocks = 1 MiB
    const std::size_t mz = 256 * bs - 4;        // inside the last 8 bytes of the run
    disk.put(mz, {'M', 'Z'});

    std::vector<std::pair<std::int64_t, std::string>> s, m;
    {
        QuietCout q;
        SingleThreadCarver sc(&disk, outdir("tail_s"));
        sc.scan(true);
        s = found(sc);
        MultiThreadCarver mc(&disk, 4, outdir("tail_m"));
        mc.scan(true);
        m = found(mc);
    }
    CHECK(has(m, mz, "exe"), "multi finds the MZ header at its real offset");
    CHECK(m.size() == 1, "multi reports no bogus extra discovery (got " + std::to_string(m.size()) + ")");
    CHECK(has(s, mz, "exe"), "single finds an MZ header in the last bytes of a run");
}

// get_block() failing in the middle of a run must not shift later offsets
static void test_bad_block_offsets() {
    std::cerr << "[read failure inside a run]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(64, bs);
    disk.bad_blocks.insert(10);
    const std::size_t png_off = 20 * bs + 100;
    disk.put(png_off, make_png(2000));

    std::vector<std::pair<std::int64_t, std::string>> s, m;
    {
        QuietCout q;
        SingleThreadCarver sc(&disk, outdir("bad_s"));
        sc.scan(true);
        s = found(sc);
        MultiThreadCarver mc(&disk, 3, outdir("bad_m"));
        mc.scan(true);
        m = found(mc);
    }
    CHECK(has(s, png_off, "png"), "single reports the PNG at its real offset");
    CHECK(has(m, png_off, "png"), "multi reports the PNG at its real offset");
}

// ZIP end-of-central-directory record is 22 bytes; only its 4-byte signature is
// the "footer". Extraction must keep the remaining 18 bytes.
static void test_zip_eocd_kept() {
    std::cerr << "[zip EOCD]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(16, bs);
    std::vector<std::uint8_t> zip = {'P', 'K', 3, 4};
    zip.resize(3000, 0x41);
    const std::uint8_t eocd[22] = {'P', 'K', 5, 6, 0, 0, 0, 0, 1, 0, 1, 0, 0x2E, 0, 0, 0, 0x10, 0, 0, 0, 0, 0};
    zip.insert(zip.end(), eocd, eocd + 22);
    const std::size_t off = 2 * bs;
    disk.put(off, zip);

    std::uintmax_t s_size = 0, m_size = 0;
    {
        QuietCout q;
        SingleThreadCarver sc(&disk, outdir("zip_s"));
        sc.scan(true);
        sc.extract(0);
        MultiThreadCarver mc(&disk, 3, outdir("zip_m"));
        mc.scan(true);
        mc.extract(0);
        s_size = file_size_or_zero(out_file(outdir("zip_s"), true, "zip", off));
        m_size = file_size_or_zero(out_file(outdir("zip_m"), true, "zip", off));
    }
    CHECK(s_size == zip.size(), "single keeps the full 22-byte EOCD (" + std::to_string(s_size) + "/" + std::to_string(zip.size()) + ")");
    CHECK(m_size == zip.size(), "multi keeps the full 22-byte EOCD (" + std::to_string(m_size) + "/" + std::to_string(zip.size()) + ")");
}

// full-disk mode must be able to extract files that live in allocated blocks
static void test_full_mode_extracts_allocated() {
    std::cerr << "[full mode, allocated data]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(16, bs);
    disk.set_alloc(0, 15);
    const std::size_t off = 3 * bs + 17;
    auto png = make_png(6000);
    disk.put(off, png);

    std::uintmax_t s_size = 0, m_size = 0;
    {
        QuietCout q;
        SingleThreadCarver sc(&disk, outdir("full_s"));
        sc.scan(false);
        sc.extract(0);
        MultiThreadCarver mc(&disk, 3, outdir("full_m"));
        mc.scan(false);
        mc.extract(0);
        s_size = file_size_or_zero(out_file(outdir("full_s"), true, "png", off));
        m_size = file_size_or_zero(out_file(outdir("full_m"), true, "png", off));
    }
    CHECK(s_size == png.size(), "single extracts an allocated PNG in full mode");
    CHECK(m_size == png.size(), "multi extracts an allocated PNG in full mode");
}

// in deleted-only mode both carvers must stop at the first allocated block,
// so they agree on what is valid
static void test_deleted_mode_stops_at_allocated() {
    std::cerr << "[deleted mode, file runs into allocated block]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(16, bs);
    const std::size_t off = 4 * bs;
    disk.put(off, make_png(3 * bs));            // spans blocks 4..6
    disk.set_alloc(5, 5);                       // middle block now belongs to another file

    std::size_t s_valid = 99, m_valid = 99;
    {
        QuietCout q;
        SingleThreadCarver sc(&disk, outdir("stop_s"));
        sc.scan(true);
        sc.extract(0);
        s_valid = sc.metrics.valid_files;
        MultiThreadCarver mc(&disk, 3, outdir("stop_m"));
        mc.scan(true);
        mc.extract(0);
        m_valid = mc.metrics.valid_files;
    }
    CHECK(s_valid == 0, "single does not stitch across an allocated block");
    CHECK(m_valid == 0, "multi does not stitch across an allocated block (valid=" + std::to_string(m_valid) + ")");
}

// clusters larger than the 1 MiB chunk size (NTFS allows up to 2 MiB) must be
// scanned completely
static void test_large_clusters() {
    std::cerr << "[2 MiB clusters]\n";
    const std::size_t bs = 2 * 1024 * 1024;
    MemDiskReader disk(4, bs);
    const std::size_t off = bs + bs / 2 + 3;    // second half of cluster 1
    disk.put(off, make_png(4000));

    std::vector<std::pair<std::int64_t, std::string>> m;
    {
        QuietCout q;
        MultiThreadCarver mc(&disk, 3, outdir("big_m"));
        mc.scan(true);
        m = found(mc);
    }
    CHECK(has(m, off, "png"), "multi finds a header in the second half of a 2 MiB cluster");
}

// scan() may be called twice on the same carver without hanging or losing data
static void test_rescan() {
    std::cerr << "[rescan]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(1024, bs);
    for (std::size_t i = 0; i < 20; ++i) disk.put(i * 50 * bs + 9, make_png(2000));

    std::size_t first = 0, second = 0;
    {
        QuietCout q;
        MultiThreadCarver mc(&disk, 4, outdir("rescan_m"));
        mc.scan(true);
        first = mc.discoveries.size();
        mc.scan(true);
        second = mc.discoveries.size();
    }
    CHECK(first == 20 && second == 20, "two scans both find all 20 files (" +
          std::to_string(first) + ", " + std::to_string(second) + ")");
}

// single and multi carvers must report the same set of discoveries
static void test_single_multi_agree() {
    std::cerr << "[single vs multi agreement]\n";
    const std::size_t bs = 4096;
    MemDiskReader disk(2048, bs);               // 8 MiB, several chunks
    std::uint32_t seed = 12345;
    auto rnd = [&]() { seed = seed * 1103515245u + 12345u; return seed >> 8; };
    for (int i = 0; i < 60; ++i) {
        std::size_t off = rnd() % (disk.image.size() - 4096);
        disk.put(off, make_png(1000 + rnd() % 2000));
    }
    for (int i = 0; i < 40; ++i) {              // sprinkle allocated runs
        std::size_t b = rnd() % 2040;
        disk.set_alloc(b, b + rnd() % 6);
    }
    // put a header across the 1 MiB mark (blocks 255/256), kept unallocated
    disk.set_alloc(255, 257, false);
    disk.put(256 * bs - 3, {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A});

    std::vector<std::pair<std::int64_t, std::string>> s, m;
    {
        QuietCout q;
        SingleThreadCarver sc(&disk, outdir("agree_s"));
        sc.scan(true);
        s = found(sc);
        MultiThreadCarver mc(&disk, 5, outdir("agree_m"));
        mc.scan(true);
        m = found(mc);
    }
    CHECK(!s.empty(), "single found something (" + std::to_string(s.size()) + ")");
    CHECK(s == m, "single and multi discoveries are identical (" +
          std::to_string(s.size()) + " vs " + std::to_string(m.size()) + ")");
}

// validator rules
static void test_validators() {
    std::cerr << "[validators]\n";
    const auto& mp3 = File::FORMATS.at("mp3");

    auto make_mp3 = [](std::uint8_t s6, std::uint8_t s7, std::uint8_t s8, std::uint8_t s9) {
        std::vector<std::uint8_t> v = {'I', 'D', '3', 3, 0, 0, s6, s7, s8, s9};
        std::uint32_t tag = (s6 & 0x7F) << 21 | (s7 & 0x7F) << 14 | (s8 & 0x7F) << 7 | (s9 & 0x7F);
        std::uint32_t raw = s6 << 21 | s7 << 14 | s8 << 7 | s9;
        v.resize(10 + std::max(tag, raw), 0);
        for (int i = 0; i < 400; ++i) { v.push_back(0xFF); v.push_back(0xFB); v.resize(v.size() + 30, 0x55); }
        return v;
    };
    CHECK(mp3.validate(make_mp3(0, 0, 0x10, 0)), "mp3 with a proper synchsafe size passes");
    CHECK(!mp3.validate(make_mp3(0, 0, 0x90, 0)), "mp3 with a non-synchsafe size byte (bit 7 set) is rejected");

    const auto& png = File::FORMATS.at("png");
    CHECK(png.validate(make_png(4000)), "png ending exactly in IEND passes");
    auto bad = make_png(4000);
    bad.push_back(0);
    CHECK(!png.validate(bad), "png with a byte after IEND is rejected");

    // tiny inputs must never read out of bounds
    for (const auto& [type, fmt] : File::FORMATS) {
        std::vector<std::uint8_t> v(fmt.header.begin(), fmt.header.end());
        for (std::size_t n = 0; n < 64; ++n) { (void)fmt.validate(v); v.push_back(0xFF); }
    }
    CHECK(true, "validators handle 0..64-byte inputs");
}

int main(int argc, char* argv[]) {
    // the carvers delete and recreate their output folders, so use a private
    // scratch folder (argv[1], or a fresh one under the system temp folder)
    g_root = (argc >= 2)
        ? fs::path(argv[1])
        : fs::temp_directory_path() /
              ("frs_selftest_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(g_root);

    test_tail_flush_offset();
    test_bad_block_offsets();
    test_zip_eocd_kept();
    test_full_mode_extracts_allocated();
    test_deleted_mode_stops_at_allocated();
    test_large_clusters();
    test_rescan();
    test_single_multi_agree();
    test_validators();

    if (argc < 2) {
        std::error_code ec;
        fs::remove_all(g_root, ec);
    }
    std::cerr << "\n" << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
