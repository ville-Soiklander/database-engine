/**
 * @file logger.hpp
 * @brief Thin wrapper around spdlog providing file-based warn/error logging.
 *
 * Call init_logger() once at startup (the DiskManager constructor does this
 * automatically). After that, use MINIDB_WARN / MINIDB_ERROR at any call
 * site that needs to record a recoverable warning or a fatal error before
 * throwing an exception.
 *
 * WHY file-only, warn+ level: diagnostic noise (debug/info) belongs in a
 * debugger or a dedicated profiling run, not in a production log. Only
 * events that indicate a problem the operator should investigate are written.
 */
#pragma once

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>

#include <memory>
#include <string>

namespace minidb {

/**
 * @brief Initialise the "minidb" spdlog logger backed by a rotating file sink.
 *
 * Idempotent: if the logger named "minidb" already exists this function is a
 * no-op, so it is safe to call from every DiskManager constructor even when
 * multiple DiskManager instances are created in the same process (e.g. tests).
 *
 * @param log_file  Absolute or relative path to the log file.  The file is
 *                  opened in append mode so log entries survive across
 *                  restarts of the same database.
 */
inline void init_logger(const std::string& log_file) {
    // WHY guard: spdlog throws if you register two loggers with the same name.
    if (spdlog::get("minidb")) {
        return;
    }
    auto logger = spdlog::basic_logger_mt("minidb", log_file, /*truncate=*/false);
    logger->set_level(spdlog::level::warn);
    logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    spdlog::set_default_logger(logger);
}

}  // namespace minidb

/**
 * @brief Log a warning-level message.  Arguments are forwarded to spdlog's
 *        fmt-style formatting, e.g. MINIDB_WARN("page_id={} out of range", id).
 */
#define MINIDB_WARN(...)  spdlog::warn(__VA_ARGS__)

/**
 * @brief Log an error-level message.  Use immediately before throwing an
 *        exception so the error context is captured to disk even if the
 *        exception propagates past a caller that does not re-log it.
 */
#define MINIDB_ERROR(...) spdlog::error(__VA_ARGS__)
