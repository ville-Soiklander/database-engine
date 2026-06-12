#pragma once

#include <cstddef>
#include <fstream>
#include <string>
#include <vector>

#include "common/types.hpp"

/**
 * @file disk_manager.hpp
 * @brief Public interface for disk I/O (pages + write-ahead log).
 *
 * DiskManager is the lowest layer of the database engine: it knows
 * nothing about tables, indexes, or the buffer pool, but provides
 * only a raw page-based read/write interface to two files
 * (the main .minidb file and a separate .wal log).
 *
 * ## File format (main <db_file>)
 *
 * The file consists of consecutive, fixed-size PAGE_SIZE (4096
 * bytes) blocks:
 *
 * ```
 * +-----------------+-----------------+-----------------+-----
 * |  Page 0 (meta)  |  Page 1 (data)  |  Page 2 (data)  | ...
 * +-----------------+-----------------+-----------------+-----
 * ```
 *
 * - **Page 0 - meta page**: Contains no user data. Contains at least:
 *     - a magic number (identifies the file as a MiniDB database)
 *     - the format version number (allows future changes)
 *     - the total page count / next free page_id (`next_page_id_`)
 *     - the list (or count) of free (deallocated) pages that
 *       `allocate_page()` can reuse
 *
 *   The meta page is written to disk whenever the allocation state
 *   changes (allocate_page/deallocate_page), so that the page count
 *   and free page list survive a process restart.
 *
 * - **Pages 1..N - data/index pages**: Each is exactly PAGE_SIZE
 *   bytes. Their internal interpretation (slotted page, B+Tree node,
 *   etc.) is the responsibility of higher-level modules (Buffer Pool,
 *   Table Heap, B+Tree) - DiskManager treats them as an opaque byte
 *   buffer.
 *
 * WHY page 0 is reserved for the meta page: without a fixed,
 * known-location meta page, the engine could not determine the file
 * size, format version, or free page list at startup without reading
 * the entire file. This is why valid page_id values for
 * data/index pages always start at 1, and `INVALID_PAGE_ID == -1`
 * (see common/types.hpp) is clearly distinguishable from both.
 *
 * ## Write-Ahead Log (<db_file>.wal)
 *
 * A separate file, independent of the main file, to which the
 * Log Manager (Module 10) writes log records before the corresponding
 * changes are made durable on data pages (write-ahead principle).
 * `write_log`/`read_log` operate directly on this file as a raw
 * byte stream - DiskManager does not interpret the content of log
 * records; the LogManager is responsible for record serialization
 * and LSN bookkeeping.
 *
 * ## Page allocation
 *
 * `allocate_page()` always returns a valid, unused page_id
 * (>= 1):
 *   - If pages freed by `deallocate_page()` are available, one
 *     of them is reused (reduces file growth).
 *   - Otherwise the internal `next_page_id_` counter is incremented
 *     and a new page at the end of the file is returned.
 *
 * ## Validation
 *
 * `read_page` and `write_page` validate the `page_id` parameter
 * as a "real-world value" (cf. the validation principle in CLAUDE.md
 * for human-entered values - applied here to an internal
 * invariant): page_id is always in the range [0, get_num_pages()).
 * A negative page_id, or, for `read_page`, a page_id that is
 * greater than or equal to `get_num_pages()`, can never
 * correspond to an existing page in the file, so in these cases
 * an `InvalidPageException` is thrown.
 */

namespace minidb {

/**
 * @brief Responsible for page-level disk I/O of the main database
 *        file and the write-ahead log.
 *
 * DiskManager is the lowest layer of the engine (see the file
 * format description above the class). It does not depend on any
 * other MiniDB module. The Buffer Pool Manager (Module 2) uses this
 * class to fetch and store pages to/from memory/disk, and the
 * LogManager (Module 10) uses the write_log/read_log methods to
 * write and read the WAL.
 *
 * The class is not copyable, because it owns open file handles
 * (fstreams) to the database file and the log file - two
 * DiskManager instances must never point to the same file
 * simultaneously.
 */
class DiskManager {
public:
    /**
     * @brief Opens (or creates) the database file and its associated
     *        write-ahead log file.
     *
     * If `db_file` does not exist, it is created and initialized
     * with a meta page (page 0). If the file already exists, its
     * meta page is read and the internal state (`next_page_id_`,
     * free page list, page count) is restored from it.
     *
     * The log file name is derived from the `db_file` parameter by
     * appending the suffix `.wal` (e.g. "data.minidb" -> "data.minidb.wal").
     *
     * @param db_file Path to the main database file.
     *        The path is passed through as-is from the user/configuration -
     *        it is the caller's responsibility to validate and resolve
     *        the path (see CLAUDE.md: no hardcoded paths, path
     *        sanitization in the style of `Path(...).resolve()`
     *        in higher-level code).
     *
     * @throws IOException if the file (or the .wal file) cannot be
     *         opened or created.
     */
    explicit DiskManager(const std::string& db_file);

    /**
     * @brief Destroys the DiskManager and closes open file handles.
     *
     * Ensures that all writes are flushed to disk before the file
     * handles are closed, so that the meta page and the most recent
     * page writes do not remain only in the operating system's
     * buffers.
     */
    ~DiskManager();

    /**
     * @brief The copy constructor is disabled.
     *
     * WHY: DiskManager exclusively owns open file handles.
     * Two instances writing to the same file independently of
     * each other would have no way to synchronize their state
     * (e.g. next_page_id_, free pages), which would lead to file
     * corruption.
     */
    DiskManager(const DiskManager&) = delete;

    /**
     * @brief The assignment operator is disabled.
     *
     * Same justification as the copy constructor.
     */
    DiskManager& operator=(const DiskManager&) = delete;

    /**
     * @brief Reads a single PAGE_SIZE page from the database file.
     *
     * @param page_id Identifier of the page to read. Must be in the
     *        range [0, get_num_pages()).
     * @param page_data Pointer to the buffer to which the page
     *        contents are written. It is the caller's responsibility
     *        to allocate at least PAGE_SIZE bytes.
     *
     * @throws InvalidPageException if `page_id` is negative or
     *         `page_id >= get_num_pages()`.
     * @throws IOException if reading from disk fails (e.g.
     *         seek/read fails at the fstream level).
     */
    void read_page(page_id_t page_id, char* page_data);

    /**
     * @brief Writes a single PAGE_SIZE page to the database file.
     *
     * @param page_id Identifier of the page to write. Must be
     *        non-negative.
     * @param page_data Pointer to the buffer from which PAGE_SIZE
     *        bytes are read to be written to disk.
     *
     * @throws InvalidPageException if `page_id` is negative.
     * @throws IOException if writing to disk fails.
     */
    void write_page(page_id_t page_id, const char* page_data);

    /**
     * @brief Allocates a new page and returns its page_id.
     *
     * Preferentially reuses a page previously freed by
     * `deallocate_page()`, if one is available. Otherwise
     * increments the internal `next_page_id_` counter and returns
     * a new page at the end of the file.
     *
     * After allocation, `get_num_pages()` may increase (if a new
     * page was appended to the end of the file) - the meta page is
     * updated to reflect the new state.
     *
     * @return The page_id of the allocated page (>= 1, since page 0
     *         is reserved for the meta page).
     *
     * @throws IOException if updating the meta page on disk fails.
     */
    page_id_t allocate_page();

    /**
     * @brief Frees a previously allocated page for reuse.
     *
     * The freed page is added to the free page list maintained on
     * the meta page, from which `allocate_page()` can later
     * reuse it. The physical contents of the page do not need to be
     * cleared at this point - the next `allocate_page()` call
     * (and the subsequent `write_page()`) will overwrite it.
     *
     * @param page_id Identifier of the page to free. Must be in the
     *        range [1, get_num_pages()) - the meta page (0) cannot
     *        be freed.
     *
     * @throws InvalidPageException if `page_id` is negative,
     *         zero (meta page), or `page_id >= get_num_pages()`.
     * @throws IOException if updating the meta page on disk fails.
     */
    void deallocate_page(page_id_t page_id);

    /**
     * @brief Appends bytes to the end of the write-ahead log file.
     *
     * Writes to the log file are always appends - existing
     * log records are never overwritten by this method.
     * The internal format of records (LogRecord serialization, LSNs)
     * is the responsibility of the LogManager (Module 10);
     * DiskManager only sees a raw byte stream.
     *
     * @param data Pointer to the byte buffer to write.
     * @param len Number of bytes to write.
     *
     * @throws IOException if writing to the log file fails.
     */
    void write_log(const char* data, size_t len);

    /**
     * @brief Reads bytes from the write-ahead log file starting at
     *        the given offset.
     *
     * Used mainly during crash recovery (RecoveryManager), when the
     * log is read from start to end for the analysis/redo/undo
     * passes.
     *
     * @param data Pointer to the buffer to which the read bytes are
     *        written. It is the caller's responsibility to allocate
     *        at least `len` bytes.
     * @param len Number of bytes to read.
     * @param offset Byte offset from the start of the log file at
     *        which to start reading.
     *
     * @throws IOException if reading from the log file fails
     *         (e.g. offset+len exceeds the file size, or
     *         seek/read fails at the fstream level).
     */
    void read_log(char* data, size_t len, size_t offset);

    /**
     * @brief Returns the current number of pages in the database file.
     *
     * This is one greater than the largest page_id allocated so far
     * (including page 0), i.e. valid page_id values for
     * `read_page` are in the range [0, get_num_pages()).
     *
     * @return The total number of pages in the file (at least 1,
     *         since the meta page always exists).
     */
    page_id_t get_num_pages() const;

private:
    /**
     * @brief Opens the given file in binary read/write mode,
     *        creating it first if opening fails (the file does not
     *        yet exist).
     *
     * @param stream The fstream instance to open.
     * @param path Path to the file to open/create.
     *
     * @throws IOException if the file cannot be opened even after
     *         creation.
     */
    static void open_or_create(std::fstream& stream, const std::string& path);

    /**
     * @brief Reads the meta page (page 0) from disk as a raw
     *        PAGE_SIZE-byte buffer.
     *
     * @return A PAGE_SIZE-byte buffer containing the raw meta page
     *         data.
     * @throws IOException if reading the meta page fails.
     */
    std::vector<char> read_meta_page_raw();

    /**
     * @brief Interprets a PAGE_SIZE-byte raw buffer as the meta page
     *        header and free page list, and updates
     *        `next_page_id_`/`free_pages_` accordingly.
     *
     * @param buffer A PAGE_SIZE-byte buffer containing the raw meta
     *        page data.
     *
     * @throws IOException if the magic number does not match or
     *         `free_page_count` exceeds the allowed maximum.
     */
    void parse_meta_page(const std::vector<char>& buffer);

    /**
     * @brief Serializes `next_page_id_`/`free_pages_` into the
     *        meta page's binary format and writes it to disk
     *        (page 0).
     *
     * @throws IOException if `free_pages_` is too large to fit on
     *         the meta page, or if writing to disk fails.
     */
    void write_meta_page();

    /**
     * @brief Initializes the meta page of a new, empty database
     *        file: `next_page_id_ = 1`, an empty free page list, and
     *        writes the meta page to disk.
     *
     * @throws IOException if writing the meta page fails.
     */
    void init_new_file();

    /// Path to the main database file.
    std::string db_file_;

    /// Path to the write-ahead log file (`db_file_ + ".wal"`).
    std::string log_file_;

    /// File handle for the main database file (pages).
    std::fstream db_io_;

    /// File handle for the write-ahead log file (raw byte stream).
    std::fstream log_io_;

    /// The next unused page_id - increases when new pages are
    /// allocated at the end of the file. Also corresponds to the
    /// value returned by get_num_pages().
    page_id_t next_page_id_;

    /// page_ids of pages previously freed by deallocate_page,
    /// which allocate_page can reuse before incrementing
    /// next_page_id_.
    std::vector<page_id_t> free_pages_;
};

}  // namespace minidb
