#ifndef MULTI_THREAD_CARVER_H
#define MULTI_THREAD_CARVER_H

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Carver.h"

#undef min
#undef max

// this is the fast version of the carver - it uses multiple threads
// one thread reads blocks from the disk, groups them into chunks and puts them in a queue
// several other threads take chunks from the queue and scan for file headers
// this way reading and scanning happen at the same time instead of one after the other
// we only use one reader because disks are slow and adding more readers wouldn't help
struct MultiThreadCarver : public Carver {

    // a task is just a chunk of raw disk data waiting to be scanned
    // the reader creates these and the scanner threads consume them
    struct Task {
        std::int64_t              offset = 0; // byte position on disk where this chunk starts
        std::vector<std::uint8_t> data;
        // headers are only searched in data[0, scan_len). the bytes after that
        // are overlap: they let a header that starts just before scan_len be
        // matched in full, and they are scanned as the start of the next task.
        // this way every byte position is scanned exactly once
        std::size_t               scan_len = 0;
    };

    // thread-safe queue between the reader and the scanner threads
    // the limit of 128 chunks (about 128 MiB) prevents the reader from loading
    // the whole disk into ram
    // if the queue is full the reader blocks until scanners catch up
    struct Queue {
        const std::size_t       limit = 128;
        std::queue<Task>        tasks;
        std::mutex              mtx;
        std::condition_variable cv;
        bool                    closed = false;

        void push(Task&& task) {
            std::unique_lock<std::mutex> lock(mtx);
            // wait if the queue is full - also check closed so we don't hang on shutdown
            cv.wait(lock, [&]() { return tasks.size() < limit || closed; });
            tasks.push(std::move(task));
            cv.notify_one();
        }

        bool pop(Task& task) {
            std::unique_lock<std::mutex> lock(mtx);
            cv.wait(lock, [&]() { return !tasks.empty() || closed; });
            if (tasks.empty() && closed) return false;
            task = std::move(tasks.front());
            tasks.pop();
            cv.notify_all(); // wake up the reader in case it was blocked waiting for space
            return true;
        }

        void close() {
            std::lock_guard<std::mutex> lock(mtx);
            closed = true;
            cv.notify_all();
        }

        // reopen the queue for a new scan. must run, under the lock, before any
        // thread starts - otherwise a scanner of a second scan() could still see
        // `closed` from the previous scan and exit immediately
        void reset() {
            std::lock_guard<std::mutex> lock(mtx);
            std::queue<Task>().swap(tasks);
            closed = false;
        }
    };

    // tracks what happened during the scan and extraction
    struct Metrics {
        std::size_t blocks_read = 0;    // blocks the reader processed (only unallocated ones in deleted-only mode)
        std::size_t blocks_skipped = 0; // allocated blocks skipped in deleted-only mode
        std::size_t duplicates = 0;     // headers found twice at the same offset (deduplicated, normally 0)
        std::size_t valid_files = 0;    // files that passed validation
        std::size_t invalid_files = 0;  // files that failed validation
        double      scan_time_sec = 0.0;
        double      extract_time_sec = 0.0;

        void print() const {
            std::cout << "\n========== Multi-Thread Summary ==========\n"
                << "  Blocks read:      " << blocks_read << "\n"
                << "  Blocks skipped:   " << blocks_skipped << "\n"
                << "  Duplicates:       " << duplicates << "\n"
                << "  Recovered:        " << valid_files + invalid_files << "\n"
                << "  Valid:            " << valid_files << "\n"
                << "  Invalid/corrupt:  " << invalid_files << "\n"
                << "  Scan time:        " << std::fixed << std::setprecision(2)
                << scan_time_sec << " seconds\n"
                << "  Extract time:     "
                << extract_time_sec << " seconds\n"
                << "==========================================\n";
        }
    };

    Queue                            queue;
    const std::size_t                chunk_size = 1024 * 1024; // 1 MiB per chunk
    std::thread                      reader_thread;
    std::vector<std::thread>         scanner_threads;
    std::size_t                      num_scanners;
    std::mutex                       discovery_mtx;   // protects discoveries, seen_offsets and metrics.duplicates
    std::unordered_set<std::int64_t> seen_offsets;    // used to avoid adding the same file twice
    Metrics                          metrics;

    // saved so the pure virtual overrides can forward with the right arguments
    bool        deleted_only_mode = true;
    std::size_t max_files_to_extract = 0;

    // extraction mode: true = parallel (multi_extract), false = sequential
    // (single_extract). set from main.cpp with --extract parallel|sequential
    bool        use_multi = true;

    MultiThreadCarver(
        IDiskReader* disk_reader,
        std::size_t        num_threads,
        const std::string& output_directory = "output_multi"
    )
        : Carver(disk_reader, output_directory)
    {
        std::size_t num_cores = std::thread::hardware_concurrency();
        if (num_cores == 0) num_cores = 2;

        // we always keep at least 1 scanner alongside the reader
        // if the user only asked for 2 threads we give 1 to reading and 1 to scanning.
        // the max(1, ...) matters on single-core machines, where num_cores - 1 is
        // 0: the queue needs at least one consumer, and multi_extract divides the
        // files by num_scanners
        num_scanners = (num_threads <= 2) ? 1 : std::min(num_threads - 1, num_cores - 1);
        num_scanners = std::max<std::size_t>(num_scanners, 1);

        std::cout << "MultiThreadCarver initialized: 1 Reader + " << num_scanners
            << " Scanners (" << num_scanners + 1 << " threads total)." << std::endl;
    }

    // make sure all threads are stopped before we destroy this object
    ~MultiThreadCarver() {
        queue.close();
        if (reader_thread.joinable()) reader_thread.join();
        for (auto& s : scanner_threads) {
            if (s.joinable()) s.join();
        }
    }

    // starts the reader thread and all scanner threads then waits for them to finish
    void scan(bool deleted_only = true) {
        deleted_only_mode = deleted_only;
        discoveries.clear();
        seen_offsets.clear();
        scanner_threads.clear();
        metrics = Metrics{};
        queue.reset();

        auto t_start = std::chrono::high_resolution_clock::now();
        std::cout << "Start scanning..." << std::endl;

        // the reader always closes the queue, even if it fails, so the scanners
        // can never wait forever
        reader_thread = std::thread([this, deleted_only]() {
            try {
                if (deleted_only) read_deleted();
                else              read_all();
            }
            catch (const std::exception& e) {
                std::cerr << "\nReader thread error: " << e.what() << std::endl;
            }
            queue.close();
        });

        for (std::size_t i = 0; i < num_scanners; ++i) {
            scanner_threads.emplace_back(&MultiThreadCarver::search, this);
        }

        if (reader_thread.joinable()) reader_thread.join();
        for (auto& s : scanner_threads) {
            if (s.joinable()) s.join();
        }

        auto t_end = std::chrono::high_resolution_clock::now();
        metrics.scan_time_sec = std::chrono::duration<double>(t_end - t_start).count();
    }

    // extracts the files we found and saves them to valid/ or corrupted/
    // uses parallel extraction by default - set use_multi to false (main.cpp:
    // --extract sequential) if i/o becomes a bottleneck, e.g. on usb flash drives
    void extract(std::size_t max_files = 0) {
        max_files_to_extract = max_files;
        if (use_multi) {
            multi_extract(max_files);
        }
        else {
            single_extract(max_files);
        }
    }

    // parallel extraction - splits discoveries across multiple threads
    // each thread handles a range of files independently
    // this speeds up extraction the same way parallel scanning speeds up scanning
    void multi_extract(std::size_t max_files = 0) {
        auto t_start = std::chrono::high_resolution_clock::now();

        std::size_t to_extract = (max_files == 0 || max_files > discoveries.size())
            ? discoveries.size()
            : max_files;

        if (to_extract == 0) return;

        std::cout << "Starting Multi-Threaded Extraction (" << to_extract << " files)..." << std::endl;

        std::mutex extract_mtx; // protects metrics during parallel extraction

        // worker lambda handles a range of discoveries.
        // an exception escaping a std::thread calls std::terminate, so each file
        // is handled in its own try block (e.g. bad_alloc on a huge mp4)
        auto worker = [&](std::size_t start, std::size_t end) {
            for (std::size_t i = start; i < end; ++i) {
                const auto& disc = discoveries[i];

                bool is_valid = false;
                bool written = false;
                std::string error;
                try {
                    std::vector<std::uint8_t> data;
                    is_valid = extract_file(disc, data);
                    written = save_file(disc, is_valid, data);
                }
                catch (const std::exception& e) {
                    error = e.what();
                }

                std::lock_guard<std::mutex> lock(extract_mtx);
                if (is_valid) {
                    metrics.valid_files++;
                }
                else {
                    metrics.invalid_files++;
                }

                std::cout << "[" << i + 1 << "/" << to_extract << "] "
                    << disc.type << " at " << disc.location.physical_address
                    << (is_valid ? " -> valid" : " -> corrupted");
                if (!error.empty())  std::cout << " [error: " << error << "]";
                else if (!written)   std::cout << " [write failed]";
                std::cout << "\n";
            }
        };

        // split discoveries evenly across num_scanners extraction threads
        std::vector<std::thread> extraction_threads;
        std::size_t files_per_thread = (to_extract + num_scanners - 1) / num_scanners;
        for (std::size_t i = 0; i < num_scanners; ++i) {
            std::size_t start = i * files_per_thread;
            std::size_t end = std::min(start + files_per_thread, to_extract);
            if (start < end) {
                extraction_threads.emplace_back(worker, start, end);
            }
        }

        for (auto& t : extraction_threads) t.join();

        auto t_end = std::chrono::high_resolution_clock::now();
        metrics.extract_time_sec = std::chrono::duration<double>(t_end - t_start).count();

        std::cout << "\nExtraction finished!"
            << " Valid: " << metrics.valid_files
            << " | Corrupted: " << metrics.invalid_files << std::endl;
    }

    // sequential extraction - simpler fallback if parallel causes i/o contention
    void single_extract(std::size_t max_files = 0) {
        auto t_start = std::chrono::high_resolution_clock::now();

        std::size_t to_extract = (max_files == 0 || max_files > discoveries.size())
            ? discoveries.size()
            : max_files;

        std::cout << "Starting Extraction Phase (" << to_extract << " files)..." << std::endl;

        for (std::size_t i = 0; i < to_extract; ++i) {
            const auto& disc = discoveries[i];

            std::vector<std::uint8_t> data;
            bool is_valid = extract_file(disc, data);

            std::cout << "[" << i + 1 << "/" << to_extract << "] "
                << disc.type << " at " << disc.location.physical_address;

            if (!save_file(disc, is_valid, data))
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

    // reads one discovered file from disk and validates it.
    // uses the same carve_file() as SingleThreadCarver, so both carvers stop at
    // the same place: footer, max_size, unreadable block, or (deleted-only mode)
    // the first allocated block
    bool extract_file(const Discovery& disc,
        std::vector<std::uint8_t>& recovered_data) const {
        carve_file(disc, deleted_only_mode, recovered_data);
        return disc.get_format().validate(recovered_data);
    }

    // scanner thread - pops chunks from the queue and looks for file headers
    // discoveries, seen_offsets and metrics.duplicates are shared between threads
    // so we lock discovery_mtx once per batch to protect all three at the same time
    void search() {
        while (true) {
            Task task;
            if (!queue.pop(task)) break;

            std::vector<Discovery> found;
            found.reserve(100);

            const std::size_t blk_size = disk->block_size();
            const std::size_t limit = std::min(task.scan_len, task.data.size());

            // positions at or past scan_len are overlap - the next task scans them
            for (std::size_t i = 0; i < limit; ++i) {
                for (const auto& [type, format] : File::FORMATS) {
                    if (i + format.header.size() > task.data.size()) continue;
                    if (task.data[i] != format.header[0]) continue; // quick first-byte check
                    if (Carver::is_signature(&task.data[i], task.data.size() - i, format.header)) {
                        std::int64_t  abs_offset = task.offset + static_cast<std::int64_t>(i);
                        std::uint64_t found_block = static_cast<std::uint64_t>(abs_offset) / blk_size;
                        std::size_t   found_offset = static_cast<std::size_t>(abs_offset) % blk_size;
                        found.emplace_back(type, Location(found_block, found_offset, blk_size));
                    }
                }
            }

            if (!found.empty()) {
                // lock once for the whole batch so all three shared resources are protected
                std::lock_guard<std::mutex> lock(discovery_mtx);
                for (auto& f : found) {
                    // skip if we already found a file at this offset.
                    // with scan_len every position is scanned once, so this is
                    // only a safety net (chunks overlap by max_header_size bytes)
                    if (seen_offsets.count(f.location.physical_address)) {
                        metrics.duplicates++;
                        continue;
                    }
                    seen_offsets.insert(f.location.physical_address);
                    discoveries.push_back(std::move(f));
                }
            }
        }
    }

    // reader thread for deleted-only mode
    // it goes through every block and skips allocated ones
    // unallocated blocks get grouped into 1 MiB chunks and pushed to the queue
    // we keep a small tail between chunks so we never miss a header that
    // happens to be split across two consecutive chunks
    // (the queue is reset in scan() and closed by the thread wrapper there)
    void read_deleted() {
        const std::size_t   blk_size = disk->block_size();
        const std::uint64_t blk_count = disk->block_count();

        // find the longest header so we know how much tail to keep between chunks
        std::int64_t max_header_size = 0;
        for (auto const& [type, format] : File::FORMATS) {
            max_header_size = std::max(max_header_size,
                static_cast<std::int64_t>(format.header.size()));
        }

        std::vector<std::uint8_t> buffer;
        std::int64_t start_address = 0;    // disk offset of buffer[0]
        bool starting_new_chunk = true;    // true = buffer is empty, next block starts a run

        // the run of unallocated blocks ended: push what we have, all of it scannable
        auto flush_run = [&]() {
            if (!buffer.empty()) {
                Task task;
                task.offset = start_address;
                task.scan_len = buffer.size();
                task.data = std::move(buffer);
                queue.push(std::move(task));
            }
            buffer.clear();
            starting_new_chunk = true;
        };

        for (std::uint64_t i = 0; i < blk_count; ++i) {

            // show progress every 5000 blocks - we read discoveries.size() under lock
            // to avoid a data race with the scanner threads
            if (i % 5000 == 0) {
                std::size_t hits;
                {
                    std::lock_guard<std::mutex> lock(discovery_mtx);
                    hits = discoveries.size();
                }
                double percent = (double)i / (double)blk_count * 100.0;
                std::cout << "\rProgress: "
                    << std::fixed << std::setprecision(1) << percent << "%  |  "
                    << "Blocks: " << i << " / " << blk_count << "  |  "
                    << "Files: " << hits
                    << "      " << std::flush;
            }

            // an unreadable block breaks the run - if we just skipped it, the next
            // block would be appended as if it were adjacent and every offset after
            // it would be off by one block
            BlockInfo blk;
            if (!disk->get_block(i, blk)) {
                flush_run();
                continue;
            }

            if (blk.is_unalloc) {
                metrics.blocks_read++;

                // remember where this unallocated run started - only set once per run
                if (starting_new_chunk) {
                    start_address = static_cast<std::int64_t>(i) * static_cast<std::int64_t>(blk_size);
                    starting_new_chunk = false;
                }

                // use the real data size - a short block at the end of the disk must
                // not be over-read
                buffer.insert(buffer.end(), blk.data.begin(), blk.data.end());

                if (blk.data.size() != blk_size) {
                    flush_run(); // short block: nothing can follow it contiguously
                    continue;
                }

                if (buffer.size() >= chunk_size) {
                    // keep the last few bytes as a tail so headers on the boundary aren't
                    // missed. this task scans everything before the tail; the tail is
                    // scanned as the start of the next task (or by flush_run)
                    const std::size_t owned = buffer.size() - static_cast<std::size_t>(max_header_size);
                    std::vector<std::uint8_t> tail(
                        buffer.end() - max_header_size, buffer.end());
                    Task task;
                    task.offset = start_address;
                    task.scan_len = owned;
                    task.data = std::move(buffer);
                    queue.push(std::move(task));

                    // the tail is still part of the same run, so the next task starts
                    // right where this one stopped scanning
                    buffer = std::move(tail);
                    start_address += static_cast<std::int64_t>(owned);
                }
            }
            else {
                metrics.blocks_skipped++;

                // allocated block means the unallocated run ended - flush what we have
                flush_run();
            }
        }

        // flush whatever is left over at the end
        flush_run();

        std::cout << "\nRead complete." << std::endl;
    }

    // reader thread for full-disk mode
    // reads the entire disk sequentially in 1 MiB chunks
    // each chunk overlaps the previous one by max_header_size bytes
    // so we never miss a file header that sits right on a chunk boundary
    void read_all() {
        const std::size_t blk_size = disk->block_size();

        std::int64_t max_header_size = 0;
        for (auto const& [type, format] : File::FORMATS) {
            max_header_size = std::max(max_header_size,
                static_cast<std::int64_t>(format.header.size()));
        }

        std::int64_t cursor = 0;
        while (cursor < disk->size()) {
            Task task;
            task.offset = cursor;

            std::int64_t bytes_to_read = chunk_size + max_header_size;
            task.data.resize(static_cast<std::size_t>(bytes_to_read));

            std::int64_t bytes_read = disk->read(cursor,
                reinterpret_cast<char*>(task.data.data()),
                static_cast<std::size_t>(bytes_to_read));

            if (bytes_read <= 0) {
                if (bytes_read < 0)
                    std::cerr << "Error reading disk at offset " << cursor << std::endl;
                break;
            }

            if (bytes_read < bytes_to_read)
                task.data.resize(static_cast<std::size_t>(bytes_read));

            // this task owns the first chunk_size bytes; the extra max_header_size
            // bytes are overlap that the next task scans
            task.scan_len = (std::min)(chunk_size, task.data.size());

            // count blocks (not chunks) so the summary matches the single-thread carver
            metrics.blocks_read += (task.scan_len + blk_size - 1) / blk_size;
            queue.push(std::move(task));

            // advance by chunk_size only - the extra max_header_size creates the overlap
            cursor += static_cast<std::int64_t>(chunk_size);
        }
    }
};

#endif // MULTI_THREAD_CARVER_H
