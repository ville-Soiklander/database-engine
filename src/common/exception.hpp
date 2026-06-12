#pragma once

#include <stdexcept>
#include <string>

/**
 * @file exception.hpp
 * @brief The MiniDB project's exception hierarchy.
 *
 * All exceptions internal to the engine inherit from the MiniDBException
 * class, which itself inherits from std::runtime_error. This allows
 * callers to either catch specific subclasses (e.g.
 * InvalidPageException), or all MiniDB exceptions at a general level
 * (catch (const MiniDBException&)), or even all std exceptions
 * (catch (const std::exception&)).
 */

namespace minidb {

/**
 * @brief The common base class for all exceptions in the MiniDB engine.
 *
 * Inherits from std::runtime_error, so the exception message is available
 * via the standard what() method. No separate members are needed - all
 * information is conveyed through the error message.
 */
class MiniDBException : public std::runtime_error {
public:
    /**
     * @brief Creates a new MiniDBException.
     *
     * @param message A human-readable description of the error. Must not
     *        contain secrets (API keys, passwords) or absolute system
     *        paths, since the message may end up in logs or be shown to
     *        the end user.
     */
    explicit MiniDBException(const std::string& message)
        : std::runtime_error(message) {}
};

/**
 * @brief A disk I/O error.
 *
 * Thrown when opening, reading or writing a file fails (e.g. the file
 * cannot be created, the disk is full, or an fstream operation sets the
 * fail/bad bit).
 */
class IOException : public MiniDBException {
public:
    /**
     * @brief Creates a new IOException.
     *
     * @param message A description of the I/O error (e.g. which operation
     *        failed). Must not contain absolute file paths.
     */
    explicit IOException(const std::string& message)
        : MiniDBException(message) {}
};

/**
 * @brief An invalid page_id.
 *
 * Thrown when the given page_id is negative or (for read operations)
 * greater than or equal to the database's current page count
 * (DiskManager::get_num_pages()). This is an application of CLAUDE.md's
 * "real-world value validation" principle: page_id is always in the range
 * [0, num_pages), and the type alone (page_id_t == int32_t) is not enough
 * to guarantee this.
 */
class InvalidPageException : public MiniDBException {
public:
    /**
     * @brief Creates a new InvalidPageException.
     *
     * @param message A description of the error, e.g. which page_id was
     *        invalid and what the allowed range of values was.
     */
    explicit InvalidPageException(const std::string& message)
        : MiniDBException(message) {}
};

}  // namespace minidb
