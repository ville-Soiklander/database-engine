#pragma once
#include <atomic>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include "concurrency/log_record.hpp"

/**
 * @file log_manager.hpp
 * @brief Append-only write-ahead log manager.
 */

namespace minidb {

/**
 * @brief Append-only write-ahead log, backed by its own file on disk.
 *
 * ## WHY this deviates from the original plan sketch (no DiskManager*)
 *
 * The original Module 10 plan sketch shows `LogManager` holding a
 * `DiskManager* disk_manager_`. That does not fit this codebase's actual
 * `DiskManager` API (see storage/disk_manager.hpp): `read_page`/
 * `write_page` operate on fixed `PAGE_SIZE`-byte blocks of the *main*
 * database file, addressed by `page_id_t`. A WAL record is variable
 * length (a Tuple's serialized size depends on its Schema/column count)
 * and is always *appended*, never overwritten in place - there is no
 * natural mapping from "append N variable-length bytes" onto "write a
 * fixed PAGE_SIZE block at page_id P". Forcing log records through the
 * page-block API would mean padding every record up to PAGE_SIZE (wasteful)
 * or building a second page-spanning-record abstraction on top of it
 * (unnecessary complexity for what is fundamentally just a sequential byte
 * stream). DiskManager does happen to also own a `.wal` file path and
 * raw `write_log`/`read_log` byte-stream methods, but wiring LogManager
 * through a shared DiskManager instance would needlessly couple this
 * module's lifecycle to the Buffer Pool's, for no benefit - LogManager
 * here instead owns a completely independent file (via its own
 * `std::fstream`), opened directly from the path it is constructed with.
 * This keeps Module 10 self-contained, matching its documented dependency
 * list of "Disk Manager, Log Manager, Buffer Pool" at the *Transaction*
 * level (LockManager/TransactionManager do not need disk access at all),
 * while LogManager itself needs no dependency on the DiskManager class.
 *
 * ## In-memory buffer + flush model
 *
 * `append_log()` assigns the next LSN and pushes the record onto an
 * in-memory `log_buffer_`; it does NOT necessarily write through to disk
 * immediately (a future implementation may batch several appends into one
 * write syscall for throughput). `flush()` is the only operation that
 * guarantees previously appended records have actually reached the
 * underlying file (via `write_record_to_disk` + an explicit stream flush).
 * Callers that need a durability guarantee - most importantly
 * `TransactionManager::commit()` - must call `flush()` with the relevant
 * LSN before treating the corresponding transaction as durably committed.
 * This mirrors the standard WAL group-commit pattern: many small appends,
 * occasional explicit flushes.
 *
 * ## Thread safety
 *
 * All public methods take `latch_` for their duration, so multiple
 * transactions running on different threads may call `append_log()`/
 * `flush()` concurrently without external synchronization.
 */
class LogManager {
public:
    /**
     * @brief Opens (creating if necessary) the log file at @p log_file_path.
     *
     * @param log_file_path Path to the WAL file. Opened in
     *        binary read/write mode, created if it does not exist.
     */
    explicit LogManager(const std::string& log_file_path);

    /**
     * @brief Flushes every still-buffered record, then closes the underlying log file.
     *
     * WHY this flushes before closing: append_log() only buffers a record
     * in memory until a flush() call covers its LSN - flush() is currently
     * only ever called by TransactionManager::commit(). A record belonging
     * to a transaction that never commits (still active, or aborted - see
     * TransactionManager::abort(), which does not flush) would otherwise
     * never reach disk, even on an ordinary, non-crash shutdown. Since a
     * future RecoveryManager's analysis pass depends on every Begin/Abort/
     * Insert/Delete/Update record actually being present in the WAL file
     * to correctly identify "loser" transactions, this destructor flushes
     * unconditionally rather than silently discarding whatever is still
     * buffered.
     */
    ~LogManager();

    /**
     * @brief The copy constructor is disabled.
     *
     * WHY: LogManager exclusively owns an open file handle (fstream) and a
     * mutex. Two instances writing to the same log file independently
     * would have no way to coordinate LSN assignment or buffered writes,
     * which would corrupt the log.
     */
    LogManager(const LogManager&) = delete;

    /** @brief The assignment operator is disabled. Same justification as the copy constructor. */
    LogManager& operator=(const LogManager&) = delete;

    /**
     * @brief Buffers @p record for eventual durability and assigns it an LSN.
     *
     * Thread-safe: multiple transactions may call this concurrently.
     * Does NOT by itself guarantee the record has reached disk - call
     * flush() (typically at commit time) for that guarantee.
     *
     * @param record The record to log. Its `lsn` field is overwritten by
     *        this call (any value the caller set is ignored).
     *
     * @return The LSN assigned to this record.
     */
    lsn_t append_log(const LogRecord& record);

    /**
     * @brief Forces every buffered record with lsn <= @p up_to_lsn to disk.
     *
     * Per the WAL durability rule, TransactionManager::commit() must call
     * this (with the COMMIT record's own LSN) before considering a
     * transaction durably committed.
     *
     * @param up_to_lsn Flush every buffered record up to and including
     *        this LSN. Pass the most recent append_log() return value to
     *        flush everything buffered so far.
     */
    void flush(lsn_t up_to_lsn);

    /**
     * @brief Reads every record durably written to the WAL file, in LSN order.
     *
     * Added for a future RecoveryManager's analysis/undo passes, which run
     * after a crash when no in-memory log_buffer_ survives - only what
     * write_record_to_disk() actually persisted is available. Does NOT
     * include any record still sitting in log_buffer_ unflushed at the
     * time of the call (by definition, those never reached disk and so
     * could not have survived a real crash either).
     *
     * @return Every on-disk record, deserialized in the exact field order
     *         write_record_to_disk() wrote them, oldest (lowest LSN) first.
     */
    std::vector<LogRecord> read_all_records();

private:
    /// Path to the WAL file this LogManager owns.
    std::string log_file_path_;

    /// File handle for the WAL file, opened directly by this class
    /// (independent of DiskManager - see the class docblock's WHY).
    std::fstream log_file_;

    /// Records appended via append_log() that may not yet have been
    /// written to log_file_ (see flush()).
    std::vector<LogRecord> log_buffer_;

    /// Next LSN to assign; incremented atomically by append_log().
    std::atomic<lsn_t> next_lsn_{0};

    /// Guards log_file_ and log_buffer_ against concurrent access from
    /// multiple transactions' threads.
    std::mutex latch_;

    /**
     * @brief Serializes one LogRecord to log_file_ in this module's on-disk format.
     *
     * ## On-disk format (provisional/minimal)
     *
     * Since no RecoveryManager exists yet in this phase to read this
     * format back in, the layout below exists only so that flush() is
     * genuinely meaningful (bytes really reach disk) and so a future
     * RecoveryManager has a concrete, documented format to parse. It is
     * intentionally simple rather than space-optimal:
     *
     * 1. Fixed-size header, written field by field:
     *    - lsn (lsn_t)
     *    - txn_id (txn_id_t)
     *    - type (LogRecordType, written as its underlying integer value)
     *    - prev_lsn (lsn_t)
     *    - rid.page_id (page_id_t)
     *    - rid.slot_num (uint32_t)
     * 2. table_name, written as its byte length (uint32_t) followed by that
     *    many raw chars (no null terminator - the length prefix is
     *    sufficient to read it back). Zero length for Begin/Commit/Abort/
     *    Checkpoint records, which carry no table_name.
     * 3. old_tuple, written as its byte length (uint32_t, via
     *    Tuple::get_length()) followed by that many raw bytes (via
     *    Tuple::get_data()). Zero length for a default/empty Tuple - no
     *    Schema is needed to write or re-read raw tuple bytes this way.
     * 4. new_tuple, written in the same length-prefixed form as old_tuple.
     *
     * @param record The record to serialize and append to log_file_.
     */
    void write_record_to_disk(const LogRecord& record);
};

}  // namespace minidb
