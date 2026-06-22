#include "concurrency/log_manager.hpp"

#include <mutex>

/**
 * @file log_manager.cpp
 * @brief Implementation of the append-only write-ahead log manager.
 */

namespace minidb {

LogManager::LogManager(const std::string& log_file_path)
    : log_file_path_(log_file_path) {
    // std::fstream will not create a file when opened with (in | out) if it
    // does not already exist. Open it once in (out | app) mode first - that
    // creates an empty file if missing and leaves any existing content
    // untouched (app never truncates) - then close and reopen in the
    // (in | out | binary) mode actually used for reading/writing log records.
    std::fstream creator(log_file_path_, std::ios::out | std::ios::app | std::ios::binary);
    creator.close();
    log_file_.open(log_file_path_, std::ios::in | std::ios::out | std::ios::binary);
}

LogManager::~LogManager() {
    // Flush whatever is still buffered before closing - see this
    // destructor's docs in log_manager.hpp for why an ordinary shutdown
    // must not silently lose unflushed records. flush() takes latch_
    // itself, so it is called outside of any lock held here.
    if (!log_buffer_.empty()) {
        flush(log_buffer_.back().lsn);
    }
    if (log_file_.is_open()) {
        log_file_.close();
    }
}

lsn_t LogManager::append_log(const LogRecord& record) {
    std::lock_guard<std::mutex> lock(latch_);
    // Copy the caller's record and stamp it with the next LSN - the
    // caller-supplied lsn field (if any) is intentionally discarded, per
    // this method's documented contract.
    LogRecord stamped = record;
    stamped.lsn = next_lsn_.fetch_add(1);
    log_buffer_.push_back(stamped);
    return stamped.lsn;
}

void LogManager::flush(lsn_t up_to_lsn) {
    std::lock_guard<std::mutex> lock(latch_);
    // Write out (and remove from the buffer) every record with lsn <=
    // up_to_lsn. Records with a higher lsn stay buffered until a later
    // flush() call covers them.
    auto it = log_buffer_.begin();
    while (it != log_buffer_.end()) {
        if (it->lsn <= up_to_lsn) {
            write_record_to_disk(*it);
            it = log_buffer_.erase(it);
        } else {
            ++it;
        }
    }
    // Force the underlying file stream's buffers to the OS so that records
    // written above are actually durable, not just sitting in libc/iostream
    // buffers - this is what makes flush() meaningful for the WAL
    // durability rule.
    log_file_.flush();
}

/**
 * @brief Serializes one LogRecord to log_file_ in this module's on-disk format.
 *
 * ## On-disk format (provisional/minimal; see log_manager.hpp for the
 * authoritative description)
 *
 * Every record is appended at the end of the file (seekp to std::ios::end)
 * as:
 *
 * 1. Fixed-size header, written field by field, in this order:
 *    - lsn       (lsn_t)
 *    - txn_id    (txn_id_t)
 *    - type      (LogRecordType - written as raw bytes of whatever
 *                 underlying integer type the enum class defaults to;
 *                 sizeof(record.type) is used rather than assuming a fixed
 *                 width, so this stays correct regardless of the compiler's
 *                 chosen underlying type for a plain `enum class`)
 *    - prev_lsn  (lsn_t)
 *    - rid.page_id  (page_id_t)
 *    - rid.slot_num (uint32_t)
 * 2. old_tuple: a uint32_t byte length (Tuple::get_length()) followed by
 *    that many raw bytes (Tuple::get_data()). Length 0 and no following
 *    bytes for a default/empty Tuple - no Schema is required to write raw
 *    tuple bytes this way, only to later interpret them.
 * 3. new_tuple: written in the same length-prefixed form as old_tuple.
 *
 * No RecoveryManager exists yet to parse this back; the format is
 * documented here so that a future one has a concrete layout to read.
 *
 * @param record The record to serialize and append to log_file_.
 */
void LogManager::write_record_to_disk(const LogRecord& record) {
    log_file_.seekp(0, std::ios::end);

    log_file_.write(reinterpret_cast<const char*>(&record.lsn), sizeof(record.lsn));
    log_file_.write(reinterpret_cast<const char*>(&record.txn_id), sizeof(record.txn_id));
    log_file_.write(reinterpret_cast<const char*>(&record.type), sizeof(record.type));
    log_file_.write(reinterpret_cast<const char*>(&record.prev_lsn), sizeof(record.prev_lsn));
    log_file_.write(reinterpret_cast<const char*>(&record.rid.page_id), sizeof(record.rid.page_id));
    log_file_.write(reinterpret_cast<const char*>(&record.rid.slot_num), sizeof(record.rid.slot_num));

    // table_name: length-prefixed raw chars, no null terminator needed.
    uint32_t name_len = static_cast<uint32_t>(record.table_name.size());
    log_file_.write(reinterpret_cast<const char*>(&name_len), sizeof(name_len));
    if (name_len > 0) {
        log_file_.write(record.table_name.data(), name_len);
    }

    // old_tuple: length-prefixed raw bytes. Writing the length even when it
    // is zero keeps every record's layout self-describing/parseable without
    // needing to know the record's type up front.
    uint32_t old_len = record.old_tuple.get_length();
    log_file_.write(reinterpret_cast<const char*>(&old_len), sizeof(old_len));
    if (old_len > 0) {
        log_file_.write(record.old_tuple.get_data(), old_len);
    }

    // new_tuple: same length-prefixed form as old_tuple.
    uint32_t new_len = record.new_tuple.get_length();
    log_file_.write(reinterpret_cast<const char*>(&new_len), sizeof(new_len));
    if (new_len > 0) {
        log_file_.write(record.new_tuple.get_data(), new_len);
    }
}

std::vector<LogRecord> LogManager::read_all_records() {
    std::lock_guard<std::mutex> lock(latch_);

    std::vector<LogRecord> records;

    // Clear any error/eof flags left over from a previous read or from the
    // write side's seekp(end) calls before repositioning the get-pointer to
    // the very start of the file - read and write positions are tracked
    // independently by std::fstream, but a prior failed read can leave
    // failbit/eofbit set, which would make every subsequent read silently
    // no-op without this.
    log_file_.clear();
    log_file_.seekg(0, std::ios::beg);

    while (true) {
        LogRecord record;

        // Each record's fixed-size header. A failed read of the very first
        // field (lsn) at the current position means we have reached the end
        // of the file - not an error, just the normal loop exit condition.
        log_file_.read(reinterpret_cast<char*>(&record.lsn), sizeof(record.lsn));
        if (log_file_.eof()) {
            break;
        }
        log_file_.read(reinterpret_cast<char*>(&record.txn_id), sizeof(record.txn_id));
        log_file_.read(reinterpret_cast<char*>(&record.type), sizeof(record.type));
        log_file_.read(reinterpret_cast<char*>(&record.prev_lsn), sizeof(record.prev_lsn));
        log_file_.read(reinterpret_cast<char*>(&record.rid.page_id), sizeof(record.rid.page_id));
        log_file_.read(reinterpret_cast<char*>(&record.rid.slot_num), sizeof(record.rid.slot_num));

        uint32_t name_len = 0;
        log_file_.read(reinterpret_cast<char*>(&name_len), sizeof(name_len));
        if (name_len > 0) {
            std::string name(name_len, '\0');
            log_file_.read(name.data(), name_len);
            record.table_name = std::move(name);
        }

        uint32_t old_len = 0;
        log_file_.read(reinterpret_cast<char*>(&old_len), sizeof(old_len));
        if (old_len > 0) {
            std::vector<char> bytes(old_len);
            log_file_.read(bytes.data(), old_len);
            record.old_tuple.from_raw(bytes.data(), old_len);
        }

        uint32_t new_len = 0;
        log_file_.read(reinterpret_cast<char*>(&new_len), sizeof(new_len));
        if (new_len > 0) {
            std::vector<char> bytes(new_len);
            log_file_.read(bytes.data(), new_len);
            record.new_tuple.from_raw(bytes.data(), new_len);
        }

        records.push_back(std::move(record));
    }

    // WHY clear() before returning: the loop above always exits by reading
    // past the end of the file, which leaves eofbit/failbit set on
    // log_file_. A std::fstream with failbit set silently no-ops EVERY
    // subsequent operation - including the seekp()/write() calls
    // write_record_to_disk() performs - until explicitly cleared. Without
    // this, any append_log()/flush() call made on this same LogManager
    // instance after a read_all_records() call (e.g. RecoveryManager's
    // analysis_pass(), called once at startup before the application logs
    // a single new record) would silently stop persisting anything for
    // the rest of the process's lifetime, even though every call site
    // looks like it succeeded.
    log_file_.clear();

    return records;
}

}  // namespace minidb
