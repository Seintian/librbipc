/**
 * @file rbipc_error.h
 * @brief Status code description formatting and internal error diagnostics.
 * @details Declares diagnostic formatting and translation helpers for mapping
 *          status codes and system errno values to human-readable strings.
 */

#ifndef RBIPC_ERROR_H
#define RBIPC_ERROR_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include <stddef.h>

/**
 * @brief Check if a return status represents an error.
 */
RBIPC_INLINE RBIPC_CONST bool rbipc_status_is_error(int status) {
    return status < 0;
}

#endif /* RBIPC_ERROR_H */
