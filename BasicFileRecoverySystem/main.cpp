#include <chrono>
#include <string>
#include <vector>
#include <filesystem>
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <thread>
#include <cctype>

// on windows we use our own WinDiskReader which talks directly to the windows api
// on linux/macos we use TskDiskReader which wraps The Sleuth Kit
// both implement the same IDiskReader interface so the carvers don't need to know
// which one they're using - the platform decision happens here and only here
#ifdef _WIN32
#include "WinDiskReader.h"
#else
#include "TskDiskReader.h"  // this already includes libtsk.h internally
#endif

#include "SingleThreadCarver.h"
#include "MultiThreadCarver.h"

namespace fs = std::filesystem;

namespace {

// settings from the command line. anything not given there is asked for
// interactively
struct Options {
    std::string path;
    int         mode = 0;          // 0 = ask, 1 = deleted files only, 2 = full disk
    std::size_t threads = 0;       // 0 = ask
    bool        max_files_set = false;
    std::size_t max_files = 0;     // 0 = all
    bool        parallel_extract = true; // MultiThreadCarver::use_multi
};

void print_usage(const char* prog) {
    std::cout <<
        "Usage: " << prog << " [options] [disk_path]\n"
        "\n"
        "  disk_path               Linux: partition device or image, e.g. /dev/sdb1 or part.img\n"
        "                          Windows: volume, e.g. E: or \\\\.\\E:\n"
        "\n"
        "Options (anything left out is asked interactively):\n"
        "  --mode deleted|full     scan only unallocated space (default) or the whole disk\n"
        "  --threads N             total threads for the multi-thread carver (N >= 2)\n"
        "  --max-files N           files to extract per carver, 0 = all\n"
        "  --extract parallel|sequential\n"
        "                          multi-thread carver extraction mode (default parallel;\n"
        "                          sequential is often faster on USB flash drives)\n"
        "  -h, --help              show this help\n"
        "\n"
        "Raw disk access needs root (Linux) or Administrator (Windows).\n"
        "Recovered files are written to ./extracted_files_single and\n"
        "./extracted_files_multi - both folders are deleted and recreated on every run.\n"
        "Run the tool from a different drive than the one you recover from.\n";
}

// strict non-negative integer parse - std::stoull would accept "-1" and wrap it
bool parse_size(const std::string& text, std::size_t& out) {
    if (text.empty() || text.size() > 19) return false;
    for (char c : text) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    out = static_cast<std::size_t>(std::stoull(text));
    return true;
}

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// reads one line; returns false on end of input
bool read_line(std::string& line) {
    if (!std::getline(std::cin, line)) return false;
    line = trim(line);
    return true;
}

// asks for a number until the answer is valid. an empty answer (or end of
// input) picks the default. we read whole lines instead of `std::cin >> n`:
// with `>>`, a typo leaves cin in a failed state and every later prompt would
// silently return 0 - including "how many files to extract", where 0 means "all"
std::size_t ask_number(const std::string& prompt, std::size_t def, std::size_t min_value) {
    while (true) {
        std::cout << prompt << std::flush;
        std::string line;
        if (!read_line(line) || line.empty()) return def;
        std::size_t value = 0;
        if (parse_size(line, value) && value >= min_value) return value;
        std::cout << "  please enter a whole number >= " << min_value
            << " (or press Enter for " << def << ")\n";
    }
}

// returns 0 on success, otherwise the exit code to use
int parse_args(int argc, char* argv[], Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&](std::string& out) {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << arg << "\n";
                return false;
            }
            out = argv[++i];
            return true;
        };

        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return -1; // handled, exit 0
        }
        else if (arg == "--mode") {
            std::string v;
            if (!value(v)) return 2;
            if (v == "deleted" || v == "1")   opt.mode = 1;
            else if (v == "full" || v == "2") opt.mode = 2;
            else { std::cerr << "--mode must be 'deleted' or 'full'\n"; return 2; }
        }
        else if (arg == "--threads") {
            std::string v;
            if (!value(v)) return 2;
            if (!parse_size(v, opt.threads) || opt.threads < 2) {
                std::cerr << "--threads must be a whole number >= 2\n";
                return 2;
            }
        }
        else if (arg == "--max-files") {
            std::string v;
            if (!value(v)) return 2;
            if (!parse_size(v, opt.max_files)) {
                std::cerr << "--max-files must be a whole number (0 = all)\n";
                return 2;
            }
            opt.max_files_set = true;
        }
        else if (arg == "--extract") {
            std::string v;
            if (!value(v)) return 2;
            if (v == "parallel" || v == "multi")        opt.parallel_extract = true;
            else if (v == "sequential" || v == "single") opt.parallel_extract = false;
            else { std::cerr << "--extract must be 'parallel' or 'sequential'\n"; return 2; }
        }
        else if (arg.size() > 1 && arg[0] == '-' && arg[1] == '-') {
            std::cerr << "Unknown option: " << arg << "\n\n";
            print_usage(argv[0]);
            return 2;
        }
        else if (opt.path.empty()) {
            opt.path = arg;
        }
        else {
            std::cerr << "Unexpected argument: " << arg << "\n";
            return 2;
        }
    }
    return 0;
}

// runs the whole program, so main() can turn any exception into an error
// message instead of std::terminate (e.g. the output folder cannot be created)
int run(int argc, char* argv[]) {

    Options opt;
    if (int rc = parse_args(argc, argv, opt)) {
        return rc < 0 ? 0 : rc;
    }

    // the user can pass the disk path as a command line argument
    // if they don't we just ask them for it (a whole line, so paths with spaces work)
    std::string path = opt.path;
    while (path.empty()) {
        std::cout << "Enter disk path: " << std::flush;
        if (!read_line(path)) {
            std::cerr << "No disk path given." << std::endl;
            return 1;
        }
    }

#ifdef _WIN32
    // windows needs the path in a specific format for raw volume access
    // if the user just types "E:" (or "E:\") we automatically convert it to "\\.\E:"
    if (path.size() == 3 && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
        path.pop_back();
    }
    if (path.size() == 2 && path[1] == ':') {
        path = "\\\\.\\" + path;
    }
#endif

    std::cout << "Target: " << path << std::endl;

    // ask whether to scan only deleted space or the whole disk
    // deleted-only is faster but full scan finds more files
    int mode = opt.mode;
    if (mode == 0) {
        std::size_t choice = ask_number(
            "Scan mode:\n"
            "  1 = Deleted files only (faster)\n"
            "  2 = Full disk scan (slower, finds everything)\n"
            "Choice [1]: ", 1, 1);
        mode = (choice == 2) ? 2 : 1;
    }
    bool deleted_only = (mode != 2);

    // ask how many threads to use for the multi-thread carver
    // we default to however many cores the machine has (at least 2:
    // one reader plus one scanner)
    std::size_t num_threads = std::thread::hardware_concurrency();
    if (num_threads == 0) num_threads = 4;
    num_threads = std::max<std::size_t>(num_threads, 2);
    if (opt.threads >= 2) {
        num_threads = opt.threads;
    }
    else {
        num_threads = ask_number("Number of threads for multi-thread carver (default "
            + std::to_string(num_threads) + "): ", num_threads, 2);
    }

    // open the disk once here and share the same handle with both carvers
    // this way we don't open and close the disk multiple times
#ifdef _WIN32
    WinDiskReader disk_reader(path);
    if (!disk_reader.ok()) {
        std::cerr << "Error opening disk: " << path
            << " - make sure you run as Administrator and pass a volume such as E:" << std::endl;
        return 1;
    }
    if (deleted_only && !disk_reader.has_allocation_info()) {
        std::cerr << "No allocation bitmap for this volume - switching to a full disk scan."
            << std::endl;
        deleted_only = false;
    }
    IDiskReader* disk = &disk_reader;

#else
    std::cout << "The Sleuth Kit Version: " << tsk_version_get_str() << std::endl;

    TSK_IMG_INFO* tsk_img = tsk_img_open_sing(
        (TSK_TCHAR*)path.c_str(), TSK_IMG_TYPE_RAW, 0);
    if (tsk_img == nullptr) {
        std::cerr << "Error opening image: " << tsk_error_get()
            << "\n(raw devices such as /dev/sdb1 need root - try sudo)" << std::endl;
        return 1;
    }

    // the reader owns tsk_img from here on and closes it in its destructor
    TskDiskReader disk_reader(tsk_img);
    if (!disk_reader.ok()) {
        std::cerr << "No filesystem found at offset 0 of " << path
            << ". Pass a partition (e.g. /dev/sdb1) or a partition image, not a whole disk."
            << std::endl;
        return 1;
    }
    IDiskReader* disk = &disk_reader;
#endif

    std::cout << "Disk: " << disk->size() << " bytes, " << disk->block_count()
        << " blocks of " << disk->block_size() << " bytes"
        << (deleted_only ? " (deleted files only)" : " (full disk)") << std::endl;
    std::cout << "Output: " << fs::absolute("extracted_files_single").string()
        << " and " << fs::absolute("extracted_files_multi").string()
        << "\n(write output to a different drive than the one you recover from,"
        << " or you may overwrite the deleted data)" << std::endl;

    double single_scan_time = 0.0;
    double multi_scan_time = 0.0;
    double single_extract_time = 0.0;
    double multi_extract_time = 0.0;
    std::size_t single_found = 0;
    std::size_t multi_found = 0;

    // --- single-thread scan ---
    std::cout << "\n========== Single-Threaded Carver - Scan ==========\n";
    SingleThreadCarver single_carver(disk, "extracted_files_single");
    try {
        auto t_start = std::chrono::high_resolution_clock::now();

        single_carver.scan(deleted_only);
        single_found = single_carver.discoveries.size();

        // sort by physical address for cleaner output
        std::sort(single_carver.discoveries.begin(), single_carver.discoveries.end(),
            [](const Carver::Discovery& a, const Carver::Discovery& b) {
                return a.location.physical_address < b.location.physical_address;
            });

        auto t_end = std::chrono::high_resolution_clock::now();
        single_scan_time = std::chrono::duration<double>(t_end - t_start).count();

        std::cout << "Single-thread scan time: " << std::fixed << std::setprecision(2)
            << single_scan_time << " seconds\n";
        std::cout << "Single-thread found: " << single_found << " files\n";

    }
    catch (const std::exception& e) {
        std::cerr << "Single-thread scan error: " << e.what() << std::endl;
    }

    // --- multi-thread scan ---
    std::cout << "\n========== Multi-Threaded Carver (" << num_threads
        << " threads) - Scan ==========\n";
    MultiThreadCarver multi_carver(disk, num_threads, "extracted_files_multi");
    multi_carver.use_multi = opt.parallel_extract;
    try {
        auto t_start = std::chrono::high_resolution_clock::now();

        multi_carver.scan(deleted_only);
        multi_found = multi_carver.discoveries.size();

        // sort by physical address for cleaner output
        std::sort(multi_carver.discoveries.begin(), multi_carver.discoveries.end(),
            [](const Carver::Discovery& a, const Carver::Discovery& b) {
                return a.location.physical_address < b.location.physical_address;
            });

        auto t_end = std::chrono::high_resolution_clock::now();
        multi_scan_time = std::chrono::duration<double>(t_end - t_start).count();

        std::cout << "Multi-thread scan time: " << std::fixed << std::setprecision(2)
            << multi_scan_time << " seconds\n";
        std::cout << "Multi-thread found: " << multi_found << " files\n";

    }
    catch (const std::exception& e) {
        std::cerr << "Multi-thread scan error: " << e.what() << std::endl;
    }

    // --- scan performance comparison ---
    std::cout << "\n========== Scan Performance Comparison ==========\n";
    std::cout << "  Single-thread: " << std::fixed << std::setprecision(2)
        << single_scan_time << " seconds | " << single_found << " files found\n";
    std::cout << "  Multi-thread:  " << multi_scan_time << " seconds | "
        << multi_found << " files found\n";
    if (multi_scan_time > 0 && single_scan_time > 0) {
        double speedup = single_scan_time / multi_scan_time;
        std::cout << "  Speedup:       " << std::setprecision(2)
            << speedup << "x faster\n";
    }
    std::cout << "=================================================\n";

    // --- ask how many files to extract ---
    // user now knows how many files were found so they can make an informed choice
    std::size_t max_files = opt.max_files;
    if (!opt.max_files_set) {
        std::cout << "\nFound " << single_found << " files (single) / "
            << multi_found << " files (multi)\n";
        max_files = ask_number("How many to extract per carver? (0 = all) [0]: ", 0, 0);
    }

    // --- single-thread extraction ---
    std::cout << "\n========== Single-Threaded Carver - Extract ==========\n";
    try {
        auto t_start = std::chrono::high_resolution_clock::now();

        std::size_t to_extract = (max_files == 0)
            ? single_carver.discoveries.size()
            : std::min(max_files, single_carver.discoveries.size());

        single_carver.extract(to_extract);

        auto t_end = std::chrono::high_resolution_clock::now();
        single_extract_time = std::chrono::duration<double>(t_end - t_start).count();

        single_carver.metrics.print();

    }
    catch (const std::exception& e) {
        std::cerr << "Single-thread extract error: " << e.what() << std::endl;
    }

    // --- multi-thread extraction ---
    std::cout << "\n========== Multi-Threaded Carver - Extract ("
        << (multi_carver.use_multi ? "parallel" : "sequential") << ") ==========\n";
    try {
        auto t_start = std::chrono::high_resolution_clock::now();

        std::size_t to_extract = (max_files == 0)
            ? multi_carver.discoveries.size()
            : std::min(max_files, multi_carver.discoveries.size());

        multi_carver.extract(to_extract);

        auto t_end = std::chrono::high_resolution_clock::now();
        multi_extract_time = std::chrono::duration<double>(t_end - t_start).count();

        multi_carver.metrics.print();

    }
    catch (const std::exception& e) {
        std::cerr << "Multi-thread extract error: " << e.what() << std::endl;
    }

    // --- full performance comparison ---
    double single_total = single_scan_time + single_extract_time;
    double multi_total = multi_scan_time + multi_extract_time;

    std::cout << "\n========== Performance Comparison ==========\n";
    std::cout << "  Single-thread: " << std::fixed << std::setprecision(2)
        << single_total << " seconds | " << single_found << " files found\n";
    std::cout << "  Multi-thread:  " << multi_total << " seconds | "
        << multi_found << " files found\n";
    if (multi_total > 0 && single_total > 0) {
        std::cout << "  Speedup:       "
            << single_total / multi_total << "x faster\n";
    }
    std::cout << "============================================\n";

    // the disk reader closes the filesystem and the image when it goes out of scope

    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        return run(argc, argv);
    }
    catch (const std::exception& e) {
        std::cerr << "Fatal error: " << e.what() << std::endl;
        return 1;
    }
}
