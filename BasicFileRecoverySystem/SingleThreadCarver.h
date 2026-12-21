#ifndef SINGLE_THREAD_CARVER_H
#define SINGLE_THREAD_CARVER_H

#include <iomanip>
#include <chrono>
#include "Carver.h"

// this is the simple version of the carver - one thread does everything
// it reads blocks one by one and searches for file headers as it goes
// it's slower than the multi-thread version but easier to understand
// running both carvers on the same input compares the two approaches
struct SingleThreadCarver : public Carver {

    // tracks what happened during the scan and extraction
    struct Metrics {
        std::size_t blocks_read = 0;    // blocks we actually scanned (only unallocated ones in deleted-only mode)
        std::size_t blocks_skipped = 0; // allocated blocks we skipped (deleted-only mode)
        std::size_t valid_files = 0;    // files that passed validation
        std::size_t invalid_files = 0;  // files that failed validation
        double      scan_time_sec = 0.0;
        double      extract_time_sec = 0.0;

        void print() const {
            std::cout << "\n========== Single-Thread Summary ==========\n"
                << "  Blocks read:      " << blocks_read << "\n"
                << "  Blocks skipped:   " << blocks_skipped << "\n"
                << "  Recovered:        " << valid_files + invalid_files << "\n"
                << "  Valid:            " << valid_files << "\n"
                << "  Invalid/corrupt:  " << invalid_files << "\n"
                << "  Scan time:        " << std::fixed << std::setprecision(2)
                << scan_time_sec << " seconds\n"
                << "  Extract time:     "
                << extract_time_sec << " seconds\n"
                << "===========================================\n";
        }
    };

    Metrics     metrics;
    bool        deleted_only_mode = true; // saved so the virtual override can use it
    std::size_t max_files_to_extract = 0; // saved so the virtual override can use it

    SingleThreadCarver(
        IDiskReader* disk_reader,
        const std::string& output_directory = "output_single"
    )
        : Carver(disk_reader, output_directory)
    {}

    // scans the disk block by block looking for file headers
    // we use a sliding window of 2 blocks so we don't miss a header
    // that happens to be split across two consecutive blocks
    // if deleted_only is true we skip allocated blocks (faster)
    void scan(bool deleted_only = true) {
        deleted_only_mode = deleted_only;
        discoveries.clear();
        metrics = Metrics{};
        auto t_start = std::chrono::high_resolution_clock::now();

        const std::size_t   block_size = disk->block_size();
        const std::uint64_t blk_count = disk->block_count();
        const std::size_t   overlap = get_max_signature_size();

        // the sliding window holds 2 blocks at a time
        // we need 2 so we catch headers that span a block boundary
        std::vector<std::uint8_t> buffer;
        const std::size_t max_buffer_size = 2 * block_size;
        buffer.reserve(max_buffer_size);

        std::size_t   current_index = 0;
        std::uint64_t buffer_start_block = 0; // which disk block buffer[0] maps to

        // checks every position from current_index up to `end` for a known header.
        // the per-format size check means a header is only matched when all its
        // bytes are in the buffer
        auto scan_until = [&](std::size_t end) {
            for (; current_index < end; ++current_index) {
                for (const auto& [type, format] : File::FORMATS) {
                    if (buffer.size() >= current_index + format.header.size()) {
                        if (Carver::is_signature(&buffer[current_index], buffer.size() - current_index, format.header)) {
                            // found a header - convert our buffer index back to
                            // an actual disk block number and byte offset
                            std::uint64_t found_block = buffer_start_block + (current_index / block_size);
                            std::size_t   found_offset = current_index % block_size;
                            discoveries.emplace_back(type,
                                Location(found_block, found_offset, block_size));
                        }
                    }
                }
            }
        };

        // a contiguous run of blocks ended (allocated block, unreadable block or
        // end of disk): scan the last few bytes we were holding back, then start over.
        // this way a header in the last `overlap` bytes of a run is found as well
        auto end_run = [&]() {
            scan_until(buffer.size());
            buffer.clear();
            current_index = 0;
        };

        std::cout << "Start scanning..." << std::endl;

        for (std::uint64_t bi = 0; bi < blk_count; ++bi) {
            // show progress every 5000 blocks so the user knows it's running
            if (bi % 5000 == 0) {
                double pct = (double)bi / (double)blk_count * 100.0;
                std::cout << "\rProgress: " << std::fixed << std::setprecision(1)
                    << pct << "%  |  Blocks: " << bi << " / " << blk_count
                    << "  |  Files: " << discoveries.size()
                    << "      " << std::flush;
            }

            // an unreadable block breaks the run - if we just skipped it, the
            // next block would be treated as adjacent and every offset after it
            // would be off by one block
            BlockInfo blk;
            if (!disk->get_block(bi, blk)) {
                end_run();
                continue;
            }

            // an allocated block belongs to a live file, so the run of deleted
            // space ends here: end_run() scans the held-back bytes, then clears
            if (deleted_only && !blk.is_unalloc) {
                metrics.blocks_skipped++;
                end_run();
                continue;
            }

            metrics.blocks_read++;

            // first block of a new run of contiguous blocks - remember where it starts
            if (buffer.empty()) {
                buffer_start_block = bi;
                current_index = 0;
            }

            // add this block's data to our sliding window
            buffer.insert(buffer.end(), blk.data.begin(), blk.data.end());

            // a short block (end of disk) cannot be followed by an adjacent one
            if (blk.data.size() != block_size) {
                end_run();
                continue;
            }

            // scan the buffer for any known file headers, holding back the last
            // `overlap` bytes until the next block arrives
            if (buffer.size() >= overlap)
                scan_until(buffer.size() - overlap + 1);

            // once the buffer holds 2 blocks, drop the oldest block
            // and move our anchor forward so coordinates stay correct
            if (buffer.size() >= max_buffer_size) {
                buffer.erase(buffer.begin(), buffer.begin() + block_size);
                current_index -= block_size;
                buffer_start_block++;
            }
        }

        end_run(); // scan whatever is left at the end of the disk

        std::cout << "\nRead complete." << std::endl;

        auto t_end = std::chrono::high_resolution_clock::now();
        metrics.scan_time_sec = std::chrono::duration<double>(t_end - t_start).count();
    }

    // extracts the files we found during scan()
    // valid files go to valid/type/, corrupted ones go to corrupted/type/
    // we always save both so the user can inspect the corrupted ones manually
    void extract(std::size_t max_files = 0) {
        auto t_start = std::chrono::high_resolution_clock::now();

        std::size_t to_extract = (max_files == 0 || max_files > discoveries.size())
            ? discoveries.size()
            : max_files;

        std::cout << "Starting Extraction Phase (" << to_extract << " files)..." << std::endl;

        for (std::size_t i = 0; i < to_extract; ++i) {
            const auto& disc = discoveries[i];

            std::cout << "[" << i + 1 << "/" << to_extract << "] "
                << disc.type << " at " << disc.location.physical_address;

            // read blocks forward starting from where we found the header.
            // in deleted-only mode we stop at the first allocated block (the file
            // probably ended or was overwritten there); in full-disk mode files
            // live in allocated space too, so we read through
            std::vector<std::uint8_t> buffer;
            carve_file(disc, deleted_only_mode, buffer);

            // validate the extracted data using our format-specific checks
            bool is_valid = disc.get_format().validate(buffer);

            // save the file regardless - corrupted files go to corrupted/ for inspection
            // (folders are created on demand so empty ones never appear)
            if (!save_file(disc, is_valid, buffer))
                std::cout << " [write failed]";

            if (is_valid) {
                metrics.valid_files++;
                std::cout << " -> valid\n";
            }
            else {
                metrics.invalid_files++;
                std::cout << " -> corrupted\n";
            }
        }

        auto t_end = std::chrono::high_resolution_clock::now();
        metrics.extract_time_sec = std::chrono::duration<double>(t_end - t_start).count();

        std::cout << "\nExtraction finished!"
            << " Valid: " << metrics.valid_files
            << " | Corrupted: " << metrics.invalid_files << std::endl;
    }

private:
    // these are needed because Carver has pure virtual scan() and extract()
    // with no parameters - we save the settings as members and forward here
    void scan()    override { scan(deleted_only_mode); }
    void extract() override { extract(max_files_to_extract); }
};

#endif // SINGLE_THREAD_CARVER_H
