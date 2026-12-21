#ifndef FILE_H
#define FILE_H

#include <unordered_map>
#include <string_view>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// max_size values go up to 4 GiB and recovered files are held in memory, so the
// tool needs a 64-bit build (on 32-bit targets size_t cannot hold 4 GiB)
static_assert(sizeof(std::size_t) >= 8, "Basic File Recovery System requires a 64-bit build (x64)");

// this struct holds everything related to file formats and validation.
// we use it in both the single and multi thread carvers.
struct File {

    // each format has a max size, min size, header bytes, footer bytes and
    // an optional footer_extra.
    // the header is how we detect the file, the footer is how we know it ended.
    // if there's no footer (like mp3), we just stop at max_size.
    struct Format {
        std::size_t max_size; // biggest the file can be - safety cap
        std::size_t min_size; // smallest it can be - filters out garbage
        std::vector<std::uint8_t> header; // magic bytes at the start
        std::vector<std::uint8_t> footer; // magic bytes at the end (empty = no footer)
        // fixed number of bytes that belong to the file after the footer signature.
        // e.g. the zip end-of-central-directory record is 22 bytes but only its
        // first 4 bytes (PK 05 06) are the signature, so zip uses 18 here.
        std::size_t footer_extra = 0;

        // this function checks if the data we extracted is actually a real file.
        // we can't just trust the header alone because random disk data can
        // accidentally start with the same bytes. so we add more checks.
        bool validate(const std::vector<std::uint8_t>& data) const {

            // too small to be real - reject immediately
            if (data.size() < header.size() + 32)
                return false;

            // also check minimum realistic size for this format
            if (data.size() < min_size)
                return false;

            // jpg skips the generic footer check: 0xFF 0xD9 also appears inside
            // jpeg data, so the jpg checks below require it as the last 2 bytes.
            const bool is_jpg = (header.size() >= 3 &&
                header[0] == 0xFF &&
                header[1] == 0xD8 &&
                header[2] == 0xFF);

            // for formats that have a footer (pdf, png, zip, gif...),
            // we only search the last 512 bytes (+ footer length) for it.
            // carve_file() already cut the data at the footer, so it should sit
            // at the very end - this avoids false matches inside compressed data.
            if (!footer.empty() && !is_jpg) {

                if (data.size() < footer.size())
                    return false;

                std::size_t search_start = 0;
                if (data.size() > 512 + footer.size())
                    search_start = data.size() - 512 - footer.size();

                auto it = std::search(
                    data.begin() + search_start,
                    data.end(),
                    footer.begin(),
                    footer.end()
                );

                if (it == data.end())
                    return false;

                std::size_t footer_pos = std::distance(data.begin(), it);
                std::size_t bytes_after_footer =
                    data.size() - (footer_pos + footer.size());

                // png ends right at its footer, so we're strict here
                if (header[0] == 0x89 && header[1] == 0x50) {
                    if (bytes_after_footer > 32)
                        return false;
                }
                else {
                    // other formats can have a little trailing data
                    if (bytes_after_footer > 512)
                        return false;
                }
            }

            // --- extra jpg checks ---
            // jpg is tricky because 0xFF 0xD9 (the footer) appears a lot
            // inside the compressed image data. so we do stricter checks here.
            if (is_jpg) {

                if (data.size() < 4)
                    return false;

                // byte 3 tells us what kind of jpg segment follows.
                // real jpgs start with E0 (jfif), E1 (exif), or similar.
                // garbage data won't have a valid marker here.
                std::uint8_t marker = data[3];
                if (marker != 0xE0 && marker != 0xE1 && marker != 0xE2 &&
                    marker != 0xDB && marker != 0xC0 && marker != 0xC4 &&
                    marker != 0xED && marker != 0xFE)
                    return false;

                // real jpgs always end with exactly FF D9 - nothing after it
                if (!(data[data.size() - 2] == 0xFF &&
                    data[data.size() - 1] == 0xD9))
                    return false;

                // if the file is almost all repeated bytes, it's probably
                // a corrupt/fragmented image that looks like a solid color.
                // real compressed jpegs are much more varied.
                std::size_t repeated = 0;
                for (std::size_t i = 1; i < data.size(); ++i) {
                    if (data[i] == data[i - 1])
                        repeated++;
                }
                double ratio = static_cast<double>(repeated) /
                    static_cast<double>(data.size());
                if (ratio > 0.75)
                    return false;

                // real jpegs have lots of 0xFF markers inside them.
                // if we find fewer than 10, the data is probably not a real image.
                int marker_count = 0;
                for (std::size_t i = 0; i + 1 < data.size(); ++i) {
                    if (data[i] == 0xFF &&
                        data[i + 1] != 0x00 &&
                        data[i + 1] != 0xFF) {
                        marker_count++;
                    }
                }
                if (marker_count < 10)
                    return false;
            }

            // --- extra mp3 checks ---
            // mp3 has no footer so we need to verify the internal structure.
            // we check the id3 tag header and look for real audio frame sync words.
            if (header.size() >= 3 &&
                header[0] == 0x49 &&
                header[1] == 0x44 &&
                header[2] == 0x33) {

                if (data.size() < 10) return false;

                // id3 version must be 2, 3, or 4 - anything else is not a real mp3
                if (data[3] != 0x02 && data[3] != 0x03 && data[3] != 0x04)
                    return false;

                // the id3 tag stores its own size in a special format called
                // synchsafe integer - each byte only uses 7 bits, not 8, so bit 7
                // is never set. we check that, decode it and check it makes sense.
                if ((data[6] | data[7] | data[8] | data[9]) & 0x80)
                    return false;

                std::uint32_t id3_size =
                    (static_cast<std::uint32_t>(data[6]) << 21) |
                    (static_cast<std::uint32_t>(data[7]) << 14) |
                    (static_cast<std::uint32_t>(data[8]) << 7) |
                    (static_cast<std::uint32_t>(data[9]));

                if (id3_size == 0 || id3_size + 10 > data.size())
                    return false;

                // after the id3 tag comes the actual audio data. id3v2.4 tags
                // may also carry a 10-byte footer (flag bit 4 of byte 5).
                // real mp3 audio frames always start with FF FB, FF FA, FF F3 etc.
                // we count how many we find in the first 200KB.
                // garbage data rarely has 10 or more of these patterns.
                const std::size_t id3_footer = (data[3] == 0x04 && (data[5] & 0x10)) ? 10 : 0;
                std::size_t audio_start = static_cast<std::size_t>(id3_size) + 10 + id3_footer;
                int sync_count = 0;

                for (std::size_t i = audio_start;
                    i + 1 < data.size() && i < audio_start + 200000;
                    ++i) {
                    if (data[i] == 0xFF &&
                        (data[i + 1] == 0xFB || data[i + 1] == 0xFA ||
                            data[i + 1] == 0xF3 || data[i + 1] == 0xF2 ||
                            data[i + 1] == 0xE3 || data[i + 1] == 0xE2)) {
                        sync_count++;
                    }
                }

                if (sync_count < 10)
                    return false;
            }

            // --- extra png check ---
            // the png footer (IEND chunk) must be exactly at the very end.
            // we check the last 8 bytes directly instead of using the
            // generic footer window above - more precise this way.
            // limitation: chunk lengths and CRCs are not checked, so a png with
            // foreign blocks spliced into the middle (a fragmented file carved in
            // full-disk mode) still passes as long as it ends in IEND.
            if (header.size() >= 4 &&
                header[0] == 0x89 &&
                header[1] == 0x50 &&
                header[2] == 0x4E &&
                header[3] == 0x47) {

                if (data.size() < footer.size())
                    return false;

                for (std::size_t i = 0; i < footer.size(); ++i) {
                    if (data[data.size() - footer.size() + i] != footer[i])
                        return false;
                }
            }

            // --- extra mp4 checks ---
            // mp4 files start with an "ftyp" box that tells us the format brand.
            // we check the box size is realistic, the brand is a known one,
            // and that the file contains a "moov" box (video metadata) and
            // "mdat" box (actual video data). without both, it's not a real mp4.
            if (header.size() >= 8 &&
                header[4] == 0x66 &&
                header[5] == 0x74 &&
                header[6] == 0x79 &&
                header[7] == 0x70) {

                if (data.size() < 12) return false;

                // ftyp box size is stored as a big-endian 32-bit number
                std::uint32_t box_size =
                    (static_cast<std::uint32_t>(data[0]) << 24) |
                    (static_cast<std::uint32_t>(data[1]) << 16) |
                    (static_cast<std::uint32_t>(data[2]) << 8) |
                    (static_cast<std::uint32_t>(data[3]));

                // realistic ftyp box is between 8 and 512 bytes
                if (box_size < 8 || box_size > 512) return false;

                // the brand tells us what kind of mp4 this is.
                // we only accept known valid brands - not random bytes.
                std::string brand(data.begin() + 8, data.begin() + 12);
                if (brand != "mp41" && brand != "mp42" &&
                    brand != "isom" && brand != "iso2" &&
                    brand != "M4V " && brand != "M4A " &&
                    brand != "f4v " && brand != "avc1" &&
                    brand != "qt  " && brand != "MSNV")
                    return false;

                // moov box holds all the video/audio metadata - required in every mp4
                bool has_moov = false;
                for (std::size_t i = 0; i + 4 <= data.size(); ++i) {
                    if (data[i] == 'm' && data[i + 1] == 'o' &&
                        data[i + 2] == 'o' && data[i + 3] == 'v') {
                        has_moov = true;
                        break;
                    }
                }
                if (!has_moov) return false;

                // mdat box holds the actual video/audio frames - also required
                bool has_mdat = false;
                for (std::size_t i = 0; i + 4 <= data.size(); ++i) {
                    if (data[i] == 'm' && data[i + 1] == 'd' &&
                        data[i + 2] == 'a' && data[i + 3] == 't') {
                        has_mdat = true;
                        break;
                    }
                }
                if (!has_mdat) return false;
            }

            return true;
        }
    };

    // all supported file formats - the table itself is defined right after this
    // struct (File::FORMATS below). it has to live outside the struct because
    // Format's default member initializer (footer_extra = 0) cannot be used
    // inside the enclosing class before the class is complete.
    static const std::unordered_map<std::string, Format> FORMATS;

    // a typed file record. the carvers use only File::FORMATS (each
    // Discovery stores its own type and location), so this part is unused.
    // not const so that File would work with std::sort and std::move.
    std::string  type;
    std::int64_t offset;

    File(std::string_view file_type, std::int64_t file_offset)
        : type(file_type)
        , offset(file_offset)
    {}

    const Format& format()   const { return FORMATS.at(type); }
    const std::vector<std::uint8_t>& header()   const { return format().header; }
    const std::vector<std::uint8_t>& footer()   const { return format().footer; }
    std::size_t                      max_size() const { return format().max_size; }

    bool validate(const std::vector<std::uint8_t>& data) const {
        return format().validate(data);
    }
};

// all supported file formats.
// to add a new format, just add a new entry here - nothing else needs to change.
inline const std::unordered_map<std::string, File::Format> File::FORMATS = {

    // --- images ---
    { "jpg", { 20 * 1024 * 1024, 10 * 1024,
        {0xFF, 0xD8, 0xFF},
        {0xFF, 0xD9} }},

    { "png", { 30 * 1024 * 1024, 512,
        {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A},
        {0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82} }},

    { "gif", { 15 * 1024 * 1024, 512,
        {0x47, 0x49, 0x46, 0x38, 0x39, 0x61},
        {0x00, 0x3B} }},

    // --- documents and archives ---
    { "pdf", { 500 * 1024 * 1024, 4 * 1024,
        {0x25, 0x50, 0x44, 0x46, 0x2D},   // %PDF-
        {0x25, 0x25, 0x45, 0x4F, 0x46} }}, // %%EOF

    { "zip", { 2ULL * 1024 * 1024 * 1024, 1 * 1024,
        {0x50, 0x4B, 0x03, 0x04},   // PK header
        {0x50, 0x4B, 0x05, 0x06},   // end of central directory signature
        18 }},                      // + 18 more bytes of the EOCD record

    { "7z",  { 2ULL * 1024 * 1024 * 1024, 1 * 1024,
        {0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C}, // 7z signature
        {} }},

    // doc uses the OLE2 container format (old microsoft office format)
    // no reliable footer so we stop at max_size
    { "doc", { 100 * 1024 * 1024, 4 * 1024,
        {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1},
        {} }},

    // txt detection is limited - we only find files starting with "Name:"
    // because plain text has no universal magic bytes
    { "txt", { 1 * 1024 * 1024, 64,
        {0x4E, 0x61, 0x6D, 0x65, 0x3A},  // "Name:"
        {} }},

    // exe files start with "MZ" - the dos/windows executable signature
    // only 2 bytes, so random data matches it all the time (most hits are
    // false positives) - there is no footer or structural check for exe
    { "exe", { 50 * 1024 * 1024, 1 * 1024,
        {0x4D, 0x5A},  // "MZ"
        {} }},

    // --- multimedia ---
    { "mp3", { 200 * 1024 * 1024, 10 * 1024,
        {0x49, 0x44, 0x33},  // ID3 tag
        {} }},

    // mp4 comes in 4 variants because the ftyp box size differs between files
    // we cover the 4 most common sizes; mp4s with other ftyp sizes are not found
    { "mp4",  { 4ULL * 1024 * 1024 * 1024, 500 * 1024,
        {0x00, 0x00, 0x00, 0x18, 0x66, 0x74, 0x79, 0x70}, {} }}, // ftyp size = 24

    { "mp4b", { 4ULL * 1024 * 1024 * 1024, 500 * 1024,
        {0x00, 0x00, 0x00, 0x1C, 0x66, 0x74, 0x79, 0x70}, {} }}, // ftyp size = 28

    { "mp4c", { 4ULL * 1024 * 1024 * 1024, 500 * 1024,
        {0x00, 0x00, 0x00, 0x20, 0x66, 0x74, 0x79, 0x70}, {} }}, // ftyp size = 32

    { "mp4d", { 4ULL * 1024 * 1024 * 1024, 500 * 1024,
        {0x00, 0x00, 0x00, 0x14, 0x66, 0x74, 0x79, 0x70}, {} }}, // ftyp size = 20
};

#endif // FILE_H
