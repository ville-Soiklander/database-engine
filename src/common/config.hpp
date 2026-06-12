#pragma once

#include <cstddef>

/**
 * @file config.hpp
 * @brief Global, project-wide constants.
 *
 * These constants define the database engine's basic units (page size) and
 * default settings (buffer pool size). All modules that perform disk I/O or
 * allocate memory for pages refer to these constants instead of hardcoding
 * numbers separately.
 */

namespace minidb {

/**
 * @brief The size of a single disk page in bytes.
 *
 * WHY 4096: 4 KB is a common disk/operating system page size, which makes
 * disk I/O efficient (one page corresponds to one disk block in many file
 * systems). All DiskManager read_page/write_page calls assume the buffer is
 * at least PAGE_SIZE bytes.
 */
constexpr size_t PAGE_SIZE = 4096;

/**
 * @brief The Buffer Pool Manager's default size in pages.
 *
 * Describes how many PAGE_SIZE-sized pages are kept in memory at the same
 * time when a BufferPoolManager is created without an explicit pool_size
 * parameter. Used in later modules (Buffer Pool Manager, see
 * tietokantamoottori-suunnitelma.md Module 2).
 */
constexpr size_t DEFAULT_BUFFER_POOL_SIZE = 128;

}  // namespace minidb
