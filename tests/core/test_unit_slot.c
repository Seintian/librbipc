/**
 * @file test_unit_slot.c
 * @brief Unit tests for slot state machine and peer crash detection
 */

#include "rbipc.h"
#include "rbipc_slot.h"
#include <stdio.h>
#include <assert.h>
#include <unistd.h>
#include <sys/wait.h>

static void test_slot_state_lifecycle(void) {
    rbipc_slot_t slots[4];
    rbipc_slot_init_table(slots, 4);

    for (uint32_t i = 0; i < 4; ++i) {
        assert(atomic_load(&slots[i].sequence) == i);
        assert(atomic_load(&slots[i].state) == RBIPC_SLOT_EMPTY);
        assert(atomic_load(&slots[i].producer_pid) == 0);
        assert(atomic_load(&slots[i].len) == 0);
        assert(atomic_load(&slots[i].consumer_pid) == 0);
        assert(atomic_load(&slots[i].acquire_timestamp_ns) == 0);
    }

    /* Reserve slot 0 */
    rbipc_slot_mark_reserved(&slots[0], getpid());
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_RESERVED);
    assert(atomic_load(&slots[0].producer_pid) == (uint32_t)getpid());

    /* Commit slot 0 */
    rbipc_slot_commit(&slots[0], 0, 128);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_COMMITTED);
    assert(atomic_load(&slots[0].sequence) == 1);
    assert(atomic_load(&slots[0].len) == 128);

    /* Release slot 0 */
    rbipc_slot_release(&slots[0], 0, 4);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_EMPTY);
    assert(atomic_load(&slots[0].sequence) == 4);

    /* Test mark acquired and consumer crash recovery on a freshly committed
     * generation of slot 0 (the release CAS requires the committed word
     * ticket + 1, so a recycled turn must be re-committed first). */
    assert(rbipc_slot_commit(&slots[0], 4, 128) == true);
    rbipc_slot_mark_acquired(&slots[0], getpid(), 123456);
    assert(atomic_load(&slots[0].consumer_pid) == (uint32_t)getpid());
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 123456);

    /* Release should clear consumer_pid and timestamp */
    rbipc_slot_release(&slots[0], 4, 4);
    assert(atomic_load(&slots[0].consumer_pid) == 0);
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 0);

    /* Test Poison transition */
    rbipc_slot_mark_reserved(&slots[1], getpid());
    assert(rbipc_slot_poison(&slots[1], 1) == true);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_POISONED);
    assert(atomic_load(&slots[1].sequence) == 2);

    /* Poisoning already poisoned slot should return false */
    assert(rbipc_slot_poison(&slots[1], 1) == false);

    /* NULL safety */
    rbipc_slot_init_table(nullptr, 0);
    rbipc_slot_mark_reserved(nullptr, 0);
    rbipc_slot_commit(nullptr, 0, 0);
    assert(rbipc_slot_poison(nullptr, 0) == false);
    rbipc_slot_release(nullptr, 0, 0);
}

static void test_peer_liveness(void) {
    /* Invalid PID */
    assert(rbipc_slot_is_peer_alive(0) == false);
    assert(rbipc_slot_is_peer_alive(-1) == false);

    /* Current process is definitely alive */
    assert(rbipc_slot_is_peer_alive(getpid()) == true);

    /* Dead process test */
    pid_t pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    waitpid(pid, nullptr, 0);
    /* Now pid is dead */
    assert(rbipc_slot_is_peer_alive(pid) == false);

    /* Non-existent large PID test */
    assert(rbipc_slot_is_peer_alive(9999999) == false);
}

static void test_slot_release_ownership_hygiene(void) {
    /* Regression (BUG-5): packed release must clear ALL Tier-1 ownership
     * fields. Stale state=RESERVED plus a stale dead producer_pid made the
     * audit's dead-producer recovery falsely poison the next turn of the
     * slot (that path has no grace period), and stale consumer fields
     * exposed mid-write slots to lease revocation. */
    rbipc_slot_t slots[2];
    rbipc_slot_init_table(slots, 2);

    /* Packed release: mark reserved, claim as consumer, commit, then
     * release_packed must reset every ownership field to its vacant value.
     * (The release CAS requires the committed word ticket + 1.) */
    rbipc_slot_mark_reserved(&slots[0], getpid());
    rbipc_slot_mark_acquired(&slots[0], getpid(), 123456U);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_RESERVED);
    assert(atomic_load(&slots[0].producer_pid) == (uint32_t)getpid());
    assert(atomic_load(&slots[0].consumer_pid) == (uint32_t)getpid());
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 123456U);
    assert(rbipc_slot_commit_packed(&slots[0], 0, 8) == true);

    assert(rbipc_slot_release_packed(&slots[0], 0, 2) == true);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_EMPTY);
    assert(atomic_load(&slots[0].producer_pid) == 0);
    assert(atomic_load(&slots[0].consumer_pid) == 0);
    assert(atomic_load(&slots[0].acquire_timestamp_ns) == 0);
    /* Packed release publishes the vacancy as a packed descriptor word
     * (sequence in the high bits, len 0, state EMPTY). */
    assert(atomic_load(&slots[0].sequence) ==
           rbipc_slot_pack(2, 0, RBIPC_SLOT_EMPTY));

    /* Non-packed release: producer ownership must be cleared too. */
    rbipc_slot_mark_reserved(&slots[1], getpid());
    rbipc_slot_mark_acquired(&slots[1], getpid(), 999U);
    assert(rbipc_slot_commit(&slots[1], 1, 8) == true);
    assert(rbipc_slot_release_ex(&slots[1], 1, 2, getpid()) == true);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_EMPTY);
    assert(atomic_load(&slots[1].producer_pid) == 0);
    assert(atomic_load(&slots[1].consumer_pid) == 0);
    assert(atomic_load(&slots[1].acquire_timestamp_ns) == 0);
    assert(atomic_load(&slots[1].sequence) == 3);
}

static void test_slot_mark_commit_cas_protocol(void) {
    /* Regression (BUG-1): mark_reserved and slot_commit must be CAS-based
     * ownership linearization points against the audit poisoners, and commit
     * must fail closed on a poisoned slot instead of publishing over it. */
    rbipc_slot_t slots[4];
    rbipc_slot_init_table(slots, 4);

    /* mark_reserved: EMPTY -> RESERVED succeeds exactly once. */
    assert(rbipc_slot_mark_reserved(&slots[0], getpid()) == true);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_RESERVED);
    assert(rbipc_slot_mark_reserved(&slots[0], getpid()) == false);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_RESERVED);

    /* slot_commit: RESERVED -> COMMITTED publishes the turn. */
    assert(rbipc_slot_commit(&slots[0], 0, 64) == true);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_COMMITTED);
    assert(atomic_load(&slots[0].sequence) == 1);
    assert(atomic_load(&slots[0].len) == 64);

    /* Double commit fails closed (only EMPTY/RESERVED can transition). */
    assert(rbipc_slot_commit(&slots[0], 0, 64) == false);
    assert(atomic_load(&slots[0].sequence) == 1);

    /* slot_commit on a poisoned slot fails closed and leaves the sequence
     * word untouched: consumers skip the turn instead of reading garbage. */
    assert(rbipc_slot_poison(&slots[1], 1) == true);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_POISONED);
    assert(atomic_load(&slots[1].sequence) == 2);
    assert(rbipc_slot_commit(&slots[1], 1, 64) == false);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_POISONED);
    assert(atomic_load(&slots[1].sequence) == 2);

    /* mark_reserved on a poisoned slot fails: the healer owns the turn. */
    assert(rbipc_slot_mark_reserved(&slots[1], getpid()) == false);

    /* Commit from EMPTY is legal: the cooperative wait-free help path
     * commits slots claimed via the write-ticket FAA but never marked. */
    assert(rbipc_slot_commit(&slots[2], 2, 32) == true);
    assert(atomic_load(&slots[2].state) == RBIPC_SLOT_COMMITTED);
    assert(atomic_load(&slots[2].sequence) == 3);
    assert(atomic_load(&slots[2].len) == 32);

    /* Null-pointer contract. */
    assert(rbipc_slot_mark_reserved(nullptr, getpid()) == false);
    assert(rbipc_slot_commit(nullptr, 0, 0) == false);
}

static void test_slot_turn_stolen_predicates(void) {
    /* Regression (BUG-1 follow-up): a claimed turn whose descriptor word
     * moved AHEAD of the ticket was stolen (ticket-hole healer poison +
     * consumer skip-release, or a wait-free helper's empty commit); a word
     * BEHIND the ticket means the previous generation is still held and the
     * producer must keep waiting. Conflating the two classified every
     * ring-full blocking wait as a theft and deadlocked the batch producer
     * (abandoned turns became poison holes). */

    /* Split layout: word == ticket is writable; ahead is stolen; behind is
     * not stolen. */
    assert(rbipc_slot_turn_writable(7, 7, false) == true);
    assert(rbipc_slot_turn_writable(8, 7, false) == false);
    assert(rbipc_slot_turn_stolen(8, 7, false) == true);
    assert(rbipc_slot_turn_stolen(6, 7, false) == false);
    assert(rbipc_slot_turn_stolen(7, 7, false) == false);

    /* Packed layout: writable is exactly pack(ticket, 0, EMPTY); poisoned in
     * place (turn field still == ticket) is neither writable nor stolen. */
    uint64_t vacant = rbipc_slot_pack(7, 0, RBIPC_SLOT_EMPTY);
    uint64_t poisoned = rbipc_slot_pack(7, 0, RBIPC_SLOT_POISONED);
    uint64_t released = rbipc_slot_pack(7 + 64, 0, RBIPC_SLOT_EMPTY);
    assert(rbipc_slot_turn_writable(vacant, 7, true) == true);
    assert(rbipc_slot_turn_writable(poisoned, 7, true) == false);
    assert(rbipc_slot_turn_stolen(poisoned, 7, true) == false);
    assert(rbipc_slot_turn_writable(released, 7, true) == false);
    assert(rbipc_slot_turn_stolen(released, 7, true) == true);

    /* Packed 48-bit turn wrap: a word that already wrapped past the ticket
     * is stolen; a behind word is not. */
    uint64_t t = (1ULL << 48) - 3;
    assert(rbipc_slot_turn_stolen(rbipc_slot_pack(2, 0, RBIPC_SLOT_EMPTY), t,
                                  true) == true);
    assert(rbipc_slot_turn_stolen(
               rbipc_slot_pack((1ULL << 48) - 5, 0, RBIPC_SLOT_EMPTY), t,
               true) == false);
}

static void test_slot_poison_unclaimed_only(void) {
    /* Regression (heal poison TOCTOU): the ticket-hole healer snapshots an
     * unclaimed turn (state == EMPTY) and then poisons it; a producer that
     * claims and marks the turn inside that window must keep ownership.
     * rbipc_slot_poison_ex(..., unclaimed_only=true) arbitrates the claim
     * with the same CAS domain as rbipc_slot_mark_reserved(), so the mark
     * wins and the poison fails closed instead of stealing a live turn
     * (which made rbipc_slot_commit fail with RBIPC_ERR_BUSY and stranded
     * consumers). */

    rbipc_slot_t slots[8];
    rbipc_slot_init_table(slots, 8);

    /* Unclaimed EMPTY turn: the heal poison wins and advances the sequence
     * so consumers skip the hole. */
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_EMPTY);
    assert(rbipc_slot_poison_ex(&slots[0], 0, true) == true);
    assert(atomic_load(&slots[0].state) == RBIPC_SLOT_POISONED);
    assert(atomic_load(&slots[0].sequence) == 1);

    /* Claimed (RESERVED) turn: unclaimed-only poison must NOT steal it and
     * the producer must still be able to commit. */
    rbipc_slot_mark_reserved(&slots[1], getpid());
    assert(rbipc_slot_poison_ex(&slots[1], 1, true) == false);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_RESERVED);
    assert(atomic_load(&slots[1].sequence) == 1);
    assert(rbipc_slot_commit(&slots[1], 1, 32) == true);
    assert(atomic_load(&slots[1].state) == RBIPC_SLOT_COMMITTED);
    assert(atomic_load(&slots[1].sequence) == 2);

    /* RESERVING turn (pubsub mark): same protection. */
    rbipc_slot_mark_reserving(&slots[2], getpid());
    assert(rbipc_slot_poison_ex(&slots[2], 2, true) == false);
    assert(atomic_load(&slots[2].state) == RBIPC_SLOT_RESERVING);

    /* Vacant recycled turn (committed, released, sequence == ticket +
     * capacity): the unclaimed-only poison fails closed at the sequence
     * guard and leaves no state corruption. */
    assert(rbipc_slot_commit(&slots[3], 3, 8) == true);
    assert(rbipc_slot_release_ex(&slots[3], 3, 8, 0) == true);
    assert(atomic_load(&slots[3].sequence) == 3 + 8);
    assert(atomic_load(&slots[3].state) == RBIPC_SLOT_EMPTY);
    assert(rbipc_slot_poison_ex(&slots[3], 3, true) == false);
    assert(atomic_load(&slots[3].state) == RBIPC_SLOT_EMPTY);

    /* Packed layout: the claim lives in the Tier-1 state field while the
     * packed word still reads pack(t, 0, EMPTY); unclaimed-only poison must
     * arbitrate on the state field and lose against the mark. */
    rbipc_slot_t pslots[8];
    rbipc_slot_init_table_ex(pslots, 8, true);
    assert(atomic_load(&pslots[0].sequence) ==
           rbipc_slot_pack(0, 0, RBIPC_SLOT_EMPTY));
    assert(rbipc_slot_poison_packed_ex(&pslots[0], 0, true) == true);
    assert(rbipc_slot_unpack_state(atomic_load(&pslots[0].sequence)) ==
           RBIPC_SLOT_POISONED);

    assert(rbipc_slot_mark_reserved(&pslots[1], getpid()));
    assert(rbipc_slot_poison_packed_ex(&pslots[1], 1, true) == false);
    assert(atomic_load(&pslots[1].state) == RBIPC_SLOT_RESERVED);
    /* The marked turn still commits normally after the failed poison. */
    assert(rbipc_slot_commit_packed(&pslots[1], 1, 16) == true);
    assert(rbipc_slot_unpack_state(atomic_load(&pslots[1].sequence)) ==
           RBIPC_SLOT_COMMITTED);

    /* NULL safety */
    assert(rbipc_slot_poison_ex(nullptr, 0, true) == false);
    assert(rbipc_slot_poison_packed_ex(nullptr, 0, true) == false);
}

static void test_slot_release_cas_ownership(void) {
    /* Regression (BUG-6): untrusted releases must validate ownership via the
     * sequence CAS (expect ticket + 1) so a stale or double release fails
     * closed instead of rewinding a recycled turn. */

    rbipc_slot_t slots[8];
    rbipc_slot_init_table(slots, 8);

    /* Double release: the second release must fail and leave the recycled
     * word (ticket + capacity) untouched. */
    assert(rbipc_slot_commit(&slots[0], 0, 32) == true);
    assert(rbipc_slot_release_ex(&slots[0], 0, 4, 0) == true);
    assert(atomic_load(&slots[0].sequence) == 4);
    assert(rbipc_slot_release_ex(&slots[0], 0, 4, 0) == false);
    assert(atomic_load(&slots[0].sequence) == 4);

    /* Release of an uncommitted turn (word == ticket): fails closed. */
    assert(rbipc_slot_release_ex(&slots[1], 1, 4, 0) == false);
    assert(atomic_load(&slots[1].sequence) == 1);

    /* Release of a poisoned-in-place turn (word == ticket + 1, state
     * POISONED — the consumer skip-release shape) succeeds. */
    assert(rbipc_slot_mark_reserved(&slots[2], getpid()) == true);
    assert(rbipc_slot_poison(&slots[2], 2) == true);
    assert(atomic_load(&slots[2].state) == RBIPC_SLOT_POISONED);
    assert(rbipc_slot_release_ex(&slots[2], 2, 4, 0) == true);
    assert(atomic_load(&slots[2].sequence) == 2 + 4);
    assert(atomic_load(&slots[2].state) == RBIPC_SLOT_EMPTY);

    /* Lease-mode release with a non-owning expected_pid fails closed and
     * keeps the consumer claim. */
    assert(rbipc_slot_commit(&slots[3], 3, 8) == true);
    rbipc_slot_mark_acquired(&slots[3], getpid(), 1000);
    assert(rbipc_slot_release_ex(&slots[3], 3, 4, getpid() + 1) == false);
    assert(atomic_load(&slots[3].sequence) == 4);
    assert(atomic_load(&slots[3].consumer_pid) == (uint32_t)getpid());
    assert(rbipc_slot_release_ex(&slots[3], 3, 4, getpid()) == true);
    assert(atomic_load(&slots[3].sequence) == 3 + 4);
    assert(atomic_load(&slots[3].consumer_pid) == 0);

    /* Packed layout: double release fails closed; poisoned-in-place release
     * succeeds; release of an uncommitted word fails. */
    rbipc_slot_t pslots[8];
    rbipc_slot_init_table_ex(pslots, 8, true);
    assert(rbipc_slot_commit_packed(&pslots[0], 0, 16) == true);
    assert(rbipc_slot_release_packed(&pslots[0], 0, 4) == true);
    assert(atomic_load(&pslots[0].sequence) ==
           rbipc_slot_pack(4, 0, RBIPC_SLOT_EMPTY));
    assert(rbipc_slot_release_packed(&pslots[0], 0, 4) == false);
    assert(atomic_load(&pslots[0].sequence) ==
           rbipc_slot_pack(4, 0, RBIPC_SLOT_EMPTY));

    assert(rbipc_slot_mark_reserved(&pslots[1], getpid()) == true);
    assert(rbipc_slot_poison_packed(&pslots[1], 1) == true);
    assert(rbipc_slot_unpack_state(atomic_load(&pslots[1].sequence)) ==
           RBIPC_SLOT_POISONED);
    assert(rbipc_slot_release_packed(&pslots[1], 1, 4) == true);
    assert(atomic_load(&pslots[1].sequence) ==
           rbipc_slot_pack(5, 0, RBIPC_SLOT_EMPTY));

    assert(rbipc_slot_release_packed(&pslots[2], 2, 4) == false);
    assert(atomic_load(&pslots[2].sequence) ==
           rbipc_slot_pack(2, 0, RBIPC_SLOT_EMPTY));

    /* NULL safety */
    assert(rbipc_slot_release_ex(nullptr, 0, 4, 0) == false);
    assert(rbipc_slot_release_packed(nullptr, 0, 4) == false);
}

int main(void) {
    printf("[test_unit_slot] Running tests...\n");
    test_slot_state_lifecycle();
    test_peer_liveness();
    test_slot_release_ownership_hygiene();
    test_slot_mark_commit_cas_protocol();
    test_slot_turn_stolen_predicates();
    test_slot_poison_unclaimed_only();
    test_slot_release_cas_ownership();
    printf("[test_unit_slot] All tests passed successfully.\n");
    return 0;
}
