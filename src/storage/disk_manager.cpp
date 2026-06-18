#include "storage/disk_manager.hpp"

#include <cstring>
#include <vector>

#include "common/config.hpp"
#include "common/exception.hpp"
#include "common/logger.hpp"

/**
 * @file disk_manager.cpp
 * @brief Implements the DiskManager contract documented in disk_manager.hpp.
 *
 * ## Meta page (page 0) binary format
 *
 * The meta page is exactly PAGE_SIZE bytes, and its first 16 bytes are a
 * fixed header, followed by the free page list:
 *
 * ```
 * offset  size   field
 * ------  -----  -----------------------------------------------------
 *      0      4  uint32_t magic_number   ("MinD" = 0x4D696E44)
 *      4      4  uint32_t version        (format version, currently 1)
 *      8      4  int32_t  next_page_id_  (next unused page_id)
 *     12      4  uint32_t free_page_count(number of free pages)
 *     16  4*N    int32_t  free_page_list[N]
 * ```
 *
 * `N = (PAGE_SIZE - 16) / sizeof(int32_t)`, i.e. all remaining bytes of the
 * meta page after the header are interpreted as a fixed-size int32_t array.
 * Only the first `free_page_count` entries of the array are meaningful -
 * the rest is unused space (zeros in a newly created file).
 *
 * WHY a fixed-size array inside the meta page instead of e.g. a linked
 * list on separate pages: in small/medium-sized databases the number of
 * free pages is typically small (tens or hundreds), and the entire free
 * list fits on a single PAGE_SIZE page. This keeps the
 * allocate_page/deallocate_page implementation simple - one read/write per
 * call, no separate helper pages. If the number of free pages were to
 * exceed N, write_meta_page throws an IOException instead of writing past
 * the buffer's bounds (see write_meta_page).
 *
 * WHY a magic number and version: the magic number lets future stages
 * verify that an opened file is really a MiniDB database (and not e.g. an
 * empty or unrelated file whose first bytes happen to be the right size).
 * The version allows the format to change in the future without
 * misinterpreting old files.
 */

namespace minidb {

namespace {

/// Size of the meta page header in bytes: magic(4) + version(4) +
/// next_page_id(4) + free_page_count(4).
constexpr size_t kMetaHeaderSize = 16;

/// Magic number that identifies the file as a MiniDB database file.
/// "MinD" as ASCII bytes from most to least significant.
constexpr uint32_t kMagicNumber = 0x4D696E44;

/// Version number of the meta page format. Incremented if the binary
/// format changes in future stages.
constexpr uint32_t kMetaVersion = 1;

/// Maximum length of the free page list on the meta page. The remainder of
/// the meta page after the header (kMetaHeaderSize bytes) is reserved for
/// this array.
constexpr size_t kMaxFreePagesInMeta =
    (PAGE_SIZE - kMetaHeaderSize) / sizeof(int32_t);

}  // namespace

/**
 * @brief Reads the meta page (page 0) from disk and returns its content
 *        as a raw PAGE_SIZE-byte buffer.
 *
 * WHY a separate helper method: the constructor and write_meta_page use
 * the same "read the whole page, parse header + list" logic, and the read
 * logic (seek + read + error checking) is identical to the read_page
 * method, but it is needed before next_page_id_ has been initialized, so
 * the public read_page method (which validates page_id via
 * get_num_pages()) cannot be used here.
 *
 * @return A PAGE_SIZE-byte buffer containing the raw meta page data.
 * @throws IOException if reading the meta page fails.
 */
std::vector<char> DiskManager::read_meta_page_raw() {
    std::vector<char> buffer(PAGE_SIZE, 0);

    db_io_.seekg(0, std::ios::beg);
    db_io_.read(buffer.data(), static_cast<std::streamsize>(PAGE_SIZE));

    if (db_io_.fail()) {
        // Reset the error state so the stream remains usable for later
        // operations (read also sets the failbit if the file is shorter
        // than PAGE_SIZE).
        db_io_.clear();
        MINIDB_ERROR("DiskManager::read_meta_page_raw: seekg/read failed for db_file='{}'", db_file_);
        throw IOException("Failed to read meta page");
    }

    return buffer;
}

/**
 * @brief Parses a PAGE_SIZE-byte raw buffer into the meta page header and
 *        free page list, and updates the DiskManager's internal state
 *        (`next_page_id_`, `free_pages_`) accordingly.
 *
 * @param buffer A PAGE_SIZE-byte buffer containing the raw meta page data
 *        (e.g. as returned by read_meta_page_raw()).
 *
 * @throws IOException if the magic number does not match (the file is not
 *         a MiniDB database) or if `free_page_count` in the buffer is
 *         greater than `kMaxFreePagesInMeta` (corrupted meta page).
 */
void DiskManager::parse_meta_page(const std::vector<char>& buffer) {
    uint32_t magic = 0;
    uint32_t version = 0;
    int32_t next_page_id = 0;
    uint32_t free_count = 0;

    size_t offset = 0;
    std::memcpy(&magic, buffer.data() + offset, sizeof(magic));
    offset += sizeof(magic);
    std::memcpy(&version, buffer.data() + offset, sizeof(version));
    offset += sizeof(version);
    std::memcpy(&next_page_id, buffer.data() + offset, sizeof(next_page_id));
    offset += sizeof(next_page_id);
    std::memcpy(&free_count, buffer.data() + offset, sizeof(free_count));
    offset += sizeof(free_count);

    if (magic != kMagicNumber) {
        MINIDB_ERROR("DiskManager::parse_meta_page: invalid magic number 0x{:08X} (expected 0x{:08X}) in db_file='{}'",
                     magic, kMagicNumber, db_file_);
        throw IOException(
            "File is not a valid MiniDB database file "
            "(invalid magic number)");
    }

    // The version is not currently used for any decision, but it is read
    // and stored so future versions can branch on it. The (void) cast
    // avoids an unused-variable warning.
    (void)version;

    // free_page_count must not exceed the array size - otherwise the
    // following memcpy would read past the buffer's bounds.
    if (free_count > kMaxFreePagesInMeta) {
        MINIDB_ERROR("DiskManager::parse_meta_page: free_page_count={} exceeds kMaxFreePagesInMeta={} in db_file='{}'",
                     free_count, kMaxFreePagesInMeta, db_file_);
        throw IOException(
            "Meta page is corrupted: free_page_count exceeds "
            "the allowed maximum");
    }

    next_page_id_ = next_page_id;

    free_pages_.clear();
    free_pages_.reserve(free_count);
    for (uint32_t i = 0; i < free_count; ++i) {
        int32_t page_id = 0;
        std::memcpy(&page_id, buffer.data() + offset, sizeof(page_id));
        offset += sizeof(page_id);
        free_pages_.push_back(page_id);
    }
}

/**
 * @brief Serializes the DiskManager's current allocation state
 *        (`next_page_id_`, `free_pages_`) into the meta page binary
 *        format and writes it to disk (page 0).
 *
 * WHY the meta page is always written in full: a PAGE_SIZE-byte write is
 * simple and ensures no stale "garbage" from previous writes remains on
 * the meta page (e.g. if the free list shrinks, the old entries at the
 * tail of the array are automatically zeroed).
 *
 * @throws IOException if `free_pages_.size()` exceeds
 *         `kMaxFreePagesInMeta` (should not happen in normal use, but is
 *         checked so the buffer is never written past its bounds), or if
 *         writing to disk fails.
 */
void DiskManager::write_meta_page() {
    // The free page list is limited to fit on a single meta page. This
    // cannot practically be exceeded in small tests, but it is checked
    // explicitly so the error is clear and does not lead to a memory
    // overwrite if free_pages_ were to grow too large for some reason.
    if (free_pages_.size() > kMaxFreePagesInMeta) {
        MINIDB_ERROR("DiskManager::write_meta_page: free_pages_.size()={} exceeds kMaxFreePagesInMeta={} in db_file='{}'",
                     free_pages_.size(), kMaxFreePagesInMeta, db_file_);
        throw IOException(
            "Free page list is too large to fit on the meta page");
    }

    std::vector<char> buffer(PAGE_SIZE, 0);

    const uint32_t magic = kMagicNumber;
    const uint32_t version = kMetaVersion;
    const int32_t next_page_id = next_page_id_;
    const uint32_t free_count = static_cast<uint32_t>(free_pages_.size());

    size_t offset = 0;
    std::memcpy(buffer.data() + offset, &magic, sizeof(magic));
    offset += sizeof(magic);
    std::memcpy(buffer.data() + offset, &version, sizeof(version));
    offset += sizeof(version);
    std::memcpy(buffer.data() + offset, &next_page_id, sizeof(next_page_id));
    offset += sizeof(next_page_id);
    std::memcpy(buffer.data() + offset, &free_count, sizeof(free_count));
    offset += sizeof(free_count);

    for (const page_id_t free_page : free_pages_) {
        const int32_t value = free_page;
        std::memcpy(buffer.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    }

    db_io_.seekp(0, std::ios::beg);
    db_io_.write(buffer.data(), static_cast<std::streamsize>(PAGE_SIZE));
    db_io_.flush();

    if (db_io_.fail()) {
        db_io_.clear();
        MINIDB_ERROR("DiskManager::write_meta_page: seekp/write/flush failed for db_file='{}'", db_file_);
        throw IOException("Failed to write meta page");
    }
}

/**
 * @brief Initializes the meta page of a new, empty database file.
 *
 * Sets `next_page_id_ = 1` (page 0 is the meta page, the first data
 * page is 1), clears the free page list, and writes the meta page thus
 * initialized to disk.
 *
 * @throws IOException if writing the meta page fails.
 */
void DiskManager::init_new_file() {
    // Page 0 is the meta page, so the first available data/index page is 1.
    next_page_id_ = 1;
    free_pages_.clear();
    write_meta_page();
}

/**
 * @brief Opens the given file in read/write binary mode, creating it
 *        first if opening fails (the file does not yet exist).
 *
 * WHY: `std::fstream` cannot open a nonexistent file in `in | out` mode
 * (read mode requires an existing file). If the first open attempt
 * fails, the file is created empty in `out` mode (which creates it if it
 * does not exist) and then reopened in `in | out` mode.
 *
 * @param stream The fstream instance to open.
 * @param path Path of the file to open/create.
 *
 * @throws IOException if the file cannot be opened even after creation.
 */
void DiskManager::open_or_create(std::fstream& stream,
                                  const std::string& path) {
    stream.open(path, std::ios::in | std::ios::out | std::ios::binary);

    if (!stream.is_open()) {
        // The file does not exist - create it empty first.
        stream.clear();
        stream.open(path, std::ios::out | std::ios::binary);
        stream.close();

        // Retry in read/write mode now that the file exists.
        stream.clear();
        stream.open(path, std::ios::in | std::ios::out | std::ios::binary);
    }

    if (!stream.is_open()) {
        MINIDB_ERROR("DiskManager::open_or_create: unable to open or create file at path='{}'", path);
        throw IOException("Failed to open or create file");
    }
}

DiskManager::DiskManager(const std::string& db_file)
    : db_file_(db_file),
      log_file_(db_file + ".wal"),
      next_page_id_(1) {
    minidb::init_logger(db_file + ".log");
    open_or_create(db_io_, db_file_);
    open_or_create(log_io_, log_file_);

    // Determine whether the just-opened db_file_ is empty (i.e. just
    // created) or already contains a meta page. tellg() at the end of the
    // file gives the file size in bytes.
    db_io_.seekg(0, std::ios::end);
    const std::streamoff size = db_io_.tellg();

    if (size <= 0) {
        // Empty (newly created) file - initialize the meta page.
        init_new_file();
    } else {
        // Existing file - read the meta page and restore
        // next_page_id_/free_pages_ from it.
        const std::vector<char> meta_buffer = read_meta_page_raw();
        parse_meta_page(meta_buffer);
    }
}

DiskManager::~DiskManager() {
    // Ensure all writes have been flushed to disk before the fstreams'
    // own destructors close the file handles.
    if (db_io_.is_open()) {
        db_io_.flush();
    }
    if (log_io_.is_open()) {
        log_io_.flush();
    }
}

void DiskManager::read_page(page_id_t page_id, char* page_data) {
    if (page_id < 0 || page_id >= get_num_pages()) {
        MINIDB_ERROR("DiskManager::read_page: page_id={} out of range [0, {}) in db_file='{}'",
                     page_id, get_num_pages(), db_file_);
        throw InvalidPageException(
            "read_page: page_id is negative or >= get_num_pages()");
    }

    const std::streamoff offset =
        static_cast<std::streamoff>(page_id) * static_cast<std::streamoff>(PAGE_SIZE);

    db_io_.seekg(offset, std::ios::beg);
    db_io_.read(page_data, static_cast<std::streamsize>(PAGE_SIZE));

    if (db_io_.fail()) {
        db_io_.clear();
        MINIDB_ERROR("DiskManager::read_page: seekg/read failed for page_id={} in db_file='{}'",
                     page_id, db_file_);
        throw IOException("Failed to read page from disk");
    }
}

void DiskManager::write_page(page_id_t page_id, const char* page_data) {
    if (page_id < 0) {
        MINIDB_ERROR("DiskManager::write_page: page_id={} is negative in db_file='{}'",
                     page_id, db_file_);
        throw InvalidPageException("write_page: page_id cannot be negative");
    }

    const std::streamoff offset =
        static_cast<std::streamoff>(page_id) * static_cast<std::streamoff>(PAGE_SIZE);

    db_io_.seekp(offset, std::ios::beg);
    db_io_.write(page_data, static_cast<std::streamsize>(PAGE_SIZE));
    db_io_.flush();

    if (db_io_.fail()) {
        db_io_.clear();
        MINIDB_ERROR("DiskManager::write_page: seekp/write/flush failed for page_id={} in db_file='{}'",
                     page_id, db_file_);
        throw IOException("Failed to write page to disk");
    }
}

page_id_t DiskManager::allocate_page() {
    if (!free_pages_.empty()) {
        // Prefer reusing a previously freed page so the file does not
        // grow unnecessarily.
        const page_id_t reused = free_pages_.back();
        free_pages_.pop_back();
        write_meta_page();
        return reused;
    }

    const page_id_t new_page_id = next_page_id_;
    next_page_id_ += 1;

    // Write a zero-filled buffer to the new page so the file size (and
    // thus get_num_pages()) immediately grows to match the new
    // next_page_id_ value. Without this, read_page(new_page_id, ...)
    // could fail or read undefined data, because the file would not yet
    // contain PAGE_SIZE bytes for that page.
    std::vector<char> zero_buffer(PAGE_SIZE, 0);
    write_page(new_page_id, zero_buffer.data());

    write_meta_page();

    return new_page_id;
}

void DiskManager::deallocate_page(page_id_t page_id) {
    if (page_id <= 0 || page_id >= get_num_pages()) {
        MINIDB_ERROR("DiskManager::deallocate_page: page_id={} out of range (1, {}) in db_file='{}'",
                     page_id, get_num_pages(), db_file_);
        throw InvalidPageException(
            "deallocate_page: page_id is the meta page, negative, or "
            ">= get_num_pages()");
    }

    free_pages_.push_back(page_id);
    write_meta_page();
}

void DiskManager::write_log(const char* data, size_t len) {
    log_io_.seekp(0, std::ios::end);
    log_io_.write(data, static_cast<std::streamsize>(len));
    log_io_.flush();

    if (log_io_.fail()) {
        log_io_.clear();
        MINIDB_ERROR("DiskManager::write_log: seekp/write/flush failed for len={} in log_file='{}'",
                     len, log_file_);
        throw IOException("Failed to write to log");
    }
}

void DiskManager::read_log(char* data, size_t len, size_t offset) {
    log_io_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    log_io_.read(data, static_cast<std::streamsize>(len));

    if (log_io_.fail()) {
        log_io_.clear();
        MINIDB_ERROR("DiskManager::read_log: seekg/read failed for len={} offset={} in log_file='{}'",
                     len, offset, log_file_);
        throw IOException("Failed to read from log");
    }
}

page_id_t DiskManager::get_num_pages() const {
    return next_page_id_;
}

}  // namespace minidb
