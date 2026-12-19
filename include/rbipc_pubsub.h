/**
 * @file rbipc_pubsub.h
 * @brief 1-to-N Publish-Subscribe Multicast Broadcast Engine for librbipc.
 *
 * @details Implements lock-free multicast distribution where one or more
 * publishers broadcast messages to N concurrent subscribers. Each subscriber
 * maintains an independent reading cursor, eliminating consumer contention and
 * head-of-line blocking while enabling real-time telemetry, market data, and
 * sensor bus fanout.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_PUBSUB_H
#define RBIPC_PUBSUB_H

#include "rbipc.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @struct rbipc_sub_t
 * @brief Opaque subscriber handle tracking an independent topic reading cursor.
 */
typedef struct rbipc_sub rbipc_sub_t;

/**
 * @brief Publish a message to all subscribers on the ring buffer topic.
 *
 * @param[in] ring Ring buffer instance acting as the multicast topic.
 * @param[in] buf  Pointer to payload data to publish.
 * @param[in] len  Length of payload data in bytes (must be <= ring slot_size).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL or len exceeds slot capacity.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_publish(rbipc_ring_t *ring,
                                                       const void *buf,
                                                       uint32_t len);

/**
 * @brief Reserve a slot in shared memory for zero-copy multicast publication.
 *
 * @details Claims the next write ticket in the topic ring buffer, reserves the
 * slot, and yields a direct memory pointer into shared memory so the caller can
 * serialize or write payload data directly into the slot without intermediate
 * buffer copies. The publication must be completed via @ref
 * rbipc_publish_commit or cancelled via @ref rbipc_publish_abort.
 *
 * @param[in]  ring       Ring buffer instance acting as the multicast topic.
 * @param[in]  len        Anticipated maximum payload byte length (must be <=
 * ring slot_size).
 * @param[out] out_buf    Pointer to receive the direct shared-memory payload
 * buffer.
 * @param[out] out_ticket Pointer to receive the assigned publication ticket.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL or len exceeds slot capacity.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_publish_reserve(
    rbipc_ring_t *ring, uint32_t len, void **out_buf, uint64_t *out_ticket);

/**
 * @brief Commit a previously reserved zero-copy multicast publication.
 *
 * @details Publishes the payload written into the reserved slot, advancing the
 * sequence turn and waking suspended topic subscribers with memory release
 * ordering.
 *
 * @param[in] ring   Ring buffer instance acting as the multicast topic.
 * @param[in] ticket Reservation ticket returned by @ref rbipc_publish_reserve.
 * @param[in] len    Actual payload byte length written (must be <= ring
 * slot_size).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL or len exceeds slot capacity.
 * @retval RBIPC_ERR_BUSY if the slot was overwrite-wrapped by a later
 *         publisher while this reservation was stalled longer than the ring
 *         capacity: the seqlock sequence word is owned by a newer turn, the
 *         stale payload is discarded (never published), and the caller must
 *         re-reserve to publish fresh data.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_publish_commit(
    rbipc_ring_t *ring, uint64_t ticket, uint32_t len);

/**
 * @brief Abort a previously reserved multicast publication.
 *
 * @details Transitions the reserved slot to @ref RBIPC_SLOT_POISONED, allowing
 * subscribers to safely bypass the abandoned ticket without blocking or
 * deadlocking. The abort is validated against the seqlock sequence word: if
 * the slot was overwrite-wrapped by a later publisher while this reservation
 * was stalled, the stale abort is discarded instead of regressing the
 * sequence word.
 *
 * @param[in] ring   Ring buffer instance acting as the multicast topic.
 * @param[in] ticket Reservation ticket returned by @ref rbipc_publish_reserve.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 * @retval RBIPC_ERR_BUSY if the slot was overwrite-wrapped by a later
 *         publisher while this reservation was stalled longer than the ring
 *         capacity (the newer turn owns the slot; nothing to abort).
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_publish_abort(rbipc_ring_t *ring,
                                                             uint64_t ticket);

/**
 * @brief Publish a contiguous batch of messages to all subscribers on the ring
 * buffer topic.
 *
 * @details Amortizes the atomic write ticket increment and sequential
 * consistency fences across
 * @p count messages, applying cache-bypassing non-temporal streaming stores
 * for payloads at or above the detected streaming threshold (three quarters of
 * the L3 cache size, floored at 256 KB); smaller payloads use regular copies.
 *
 * @param[in] ring  Ring buffer instance acting as the multicast topic.
 * @param[in] count Number of messages in batch arrays.
 * @param[in] bufs  Array of pointers to payload data buffers.
 * @param[in] lens  Array of payload byte lengths (each must be <= ring
 * slot_size).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL, count is 0, count exceeds
 * the ring capacity, or any length exceeds slot capacity.
 * @retval RBIPC_ERR_BUSY if one or more turns were overwrite-wrapped by a
 * later publisher while the batch was in flight (those stale turns are
 * discarded; the remaining turns are still published).
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_publish_batch(
    rbipc_ring_t *ring, uint32_t count, const void *const *bufs,
    const uint32_t *lens);

/**
 * @brief Create a local subscriber handle attached to a topic ring buffer.
 *
 * @note Cursor (head/tail) semantics: the subscriber owns a private read
 * cursor into the topic ring. @p from_oldest = true starts at the oldest
 * message still buffered (the ring tail); @p from_oldest = false starts at the
 * current published head — messages published BEFORE that attach are never
 * delivered to this subscriber. The cursor only ever advances; lag beyond the
 * topic capacity is reported as @ref RBIPC_ERR_OVERFLOW with the cursor
 * clamped to the oldest valid slot.
 *
 * @param[in]  ring         Ring buffer instance.
 * @param[in]  from_oldest  If true, start reading from oldest available
 * buffered message; if false, start reading from current published head.
 * @param[out] out_sub      Pointer to receive the allocated subscriber handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring or @p out_sub is NULL.
 * @retval RBIPC_ERR_NOMEM if allocation fails.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_sub_create_ex(
    rbipc_ring_t *ring, bool from_oldest, rbipc_sub_t **out_sub);

/**
 * @brief Create a subscriber handle starting from the current published head
 * (equivalent to `rbipc_sub_create_ex(ring, false, out_sub)`).
 *
 * @param[in]  ring    Ring buffer instance.
 * @param[out] out_sub Pointer to receive the allocated subscriber handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring or @p out_sub is NULL.
 * @retval RBIPC_ERR_NOMEM if allocation fails.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_sub_create(
    rbipc_ring_t *ring, rbipc_sub_t **out_sub);

/**
 * @brief Destroy a subscriber handle and release process-local resources.
 *
 * @param[in] sub Subscriber handle to destroy.
 */
RBIPC_API RBIPC_LEAF void rbipc_sub_destroy(rbipc_sub_t *sub);

/**
 * @brief Read the next published message non-blockingly.
 *
 * @param[in]  sub      Subscriber handle.
 * @param[out] out_buf  Pointer to receive payload address.
 * @param[out] out_len  Pointer to receive payload length in bytes.
 * @param[out] out_seq  Pointer to receive message sequence number.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL.
 * @retval RBIPC_ERR_EMPTY if no new published messages are available.
 * @retval RBIPC_ERR_POISONED if the encountered slot was aborted/poisoned.
 * @retval RBIPC_ERR_OVERFLOW if subscriber lag exceeded topic capacity (cursor
 * was clamped to oldest valid slot, notifying caller of dropped messages).
 *
 * @note Zero-copy validity window: the returned payload pointer aliases
 * shared memory that a publisher may overwrite once @c capacity newer
 * messages have been published. Copy or consume the payload before that
 * window closes. On non-packed rings the state/length reads are
 * seqlock-revalidated against the sequence word, so a returned record is
 * never a mixed-generation tear.
 * @note Crash recovery: if a publisher died holding the turn (between
 * reserve and commit), the subscriber slow path heals the stalled turn —
 * turns owned by a provably dead publisher (pidfd-audited) or stale holes
 * older than the audit hole-heal grace are poisoned and reported as @ref
 * RBIPC_ERR_POISONED instead of blocking forever.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_sub_poll(rbipc_sub_t *sub,
                                                        const void **out_buf,
                                                        uint32_t *out_len,
                                                        uint64_t *out_seq);

/**
 * @brief Read a batch of next published messages non-blockingly.
 *
 * @details Vectorized subscriber reading that extracts up to @p max_count
 * published messages without per-slot synchronization overhead, advancing the
 * local subscriber cursor.
 *
 * @param[in]  sub        Subscriber handle.
 * @param[in]  max_count  Maximum number of messages to poll into output arrays.
 * @param[out] out_bufs   Array of pointers to receive payload addresses in
 * shared memory.
 * @param[out] out_lens   Array to receive payload byte lengths.
 * @param[out] out_seqs   Array to receive message sequence numbers.
 * @param[out] out_polled Pointer to receive actual count of polled messages (0
 * to max_count).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL or max_count is 0.
 * @retval RBIPC_ERR_POISONED if the first encountered slot was
 * aborted/poisoned.
 * @retval RBIPC_ERR_OVERFLOW if subscriber lag exceeded topic capacity (cursor
 * was clamped to oldest valid slot, notifying caller of dropped messages).
 *
 * @note The same zero-copy validity window, seqlock tear re-validation and
 * dead-publisher crash recovery as @ref rbipc_sub_poll apply per slot.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_sub_poll_batch(
    rbipc_sub_t *sub, uint32_t max_count, const void **out_bufs,
    uint32_t *out_lens, uint64_t *out_seqs, uint32_t *out_polled);

/**
 * @brief Wait for and read the next published message with timeout.
 *
 * @param[in]  sub        Subscriber handle.
 * @param[in]  timeout_ns Timeout budget in nanoseconds (0 for non-blocking).
 * @param[out] out_buf    Pointer to receive payload address.
 * @param[out] out_len    Pointer to receive payload length in bytes.
 * @param[out] out_seq    Pointer to receive message sequence number.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if parameters are NULL.
 * @retval RBIPC_ERR_TIMEOUT if timeout budget expired before a message was
 * published.
 * @retval RBIPC_ERR_SHUTDOWN if the topic ring was shut down.
 * @retval RBIPC_ERR_POISONED if the encountered slot was aborted/poisoned.
 * @retval RBIPC_ERR_OVERFLOW if subscriber lag exceeded topic capacity (cursor
 * was clamped to oldest valid slot, notifying caller of dropped messages).
 *
 * @note The same zero-copy validity window, seqlock tear re-validation and
 * dead-publisher crash recovery as @ref rbipc_sub_poll apply.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_sub_read(rbipc_sub_t *sub,
                                                        uint64_t timeout_ns,
                                                        const void **out_buf,
                                                        uint32_t *out_len,
                                                        uint64_t *out_seq);

/**
 * @brief Retrieve number of unread messages currently pending for this
 * subscriber.
 *
 * @param[in] sub Subscriber handle.
 *
 * @return Pending message count (lag distance).
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF uint64_t
rbipc_sub_get_lag(const rbipc_sub_t *sub);

/**
 * @brief Seqlock-validate that a previously polled multicast slot was not
 *        overwritten by a fast publisher while the subscriber inspected it.
 *
 * @param[in] sub Subscriber handle.
 * @param[in] seq Sequence number returned by @ref rbipc_sub_poll or @ref
 * rbipc_sub_read.
 * @return true if the slot still holds @p seq intact; false if overwritten.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF bool rbipc_sub_validate(
    const rbipc_sub_t *sub, uint64_t seq);

/**
 * @brief Tear-free copy-and-validate multicast poll for a subscriber.
 *
 * @details Polls the next slot, copies its payload into @p dst, and verifies
 *          via seqlock check (@ref rbipc_sub_validate) that the publisher did
 *          not wrap around and overwrite the slot during the copy.
 *
 * @note Loss semantics: when a torn read is detected (the publisher overwrote
 * the slot mid-copy), the message is UNRECOVERABLY LOST for this subscriber —
 * the cursor has already advanced past the slot, so the OVERFLOW error cannot
 * be retried. Callers that require lossless delivery must size @p dst >= ring
 * slot_size so the copy completes within the validity window.
 *
 * @param[in]  sub     Subscriber handle.
 * @param[out] dst     Destination buffer.
 * @param[in]  max_len Capacity of @p dst in bytes.
 * @param[out] out_len Receives payload length in bytes.
 * @param[out] out_seq Receives message sequence number.
 * @return @ref RBIPC_OK on tear-free copy, @ref RBIPC_ERR_EMPTY if no data,
 *         @ref RBIPC_ERR_OVERFLOW if @p max_len was exceeded or a torn read
 *         occurred, or @ref RBIPC_ERR_POISONED if the slot was aborted.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_sub_read_copy(rbipc_sub_t *sub,
                                                             void *dst,
                                                             uint32_t max_len,
                                                             uint32_t *out_len,
                                                             uint64_t *out_seq);

#ifdef __cplusplus
}
#endif

#endif /* RBIPC_PUBSUB_H */
