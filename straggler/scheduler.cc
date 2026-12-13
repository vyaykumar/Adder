#include "straggler/scheduler.h"
#include <numeric>
#include <iostream>

namespace adder::straggler {

AdaptiveScheduler::AdaptiveScheduler(uint32_t world_size, uint32_t total_chunks)
    : world_size_(world_size), total_chunks_(total_chunks) {
    current_schedule_.epoch = 0;
    current_schedule_.start_round = 0;
    current_schedule_.total_chunks = total_chunks;
    current_schedule_.chunks_per_node.resize(world_size, total_chunks / world_size);

    // Distribute remainder
    uint32_t remainder = total_chunks % world_size;
    for (uint32_t i = 0; i < remainder; ++i) {
        current_schedule_.chunks_per_node[i]++;
    }
}

ChunkAllocationSchedule AdaptiveScheduler::rebalance(
    const StragglerDetector& detector,
    uint64_t current_round,
    uint32_t current_epoch
) {
    ChunkAllocationSchedule next_sched;
    next_sched.epoch = current_epoch + 1;
    // Set start round R at least 2 rounds ahead
    next_sched.start_round = current_round + 2;
    next_sched.total_chunks = total_chunks_;
    next_sched.chunks_per_node = current_schedule_.chunks_per_node;

    // =========================================================================
    // Work-Conserving Straggler Chunk Rebalancing
    // Goal: Shed 50% of chunks from straggler ranks (clamped to >= 1 chunk)
    // and redistribute the shed pool evenly across healthy fast ranks while
    // strictly preserving the Conservation Invariant:
    //   sum_{r=0}^{N-1} next_sched.chunks_per_node[r] == total_chunks_
    // =========================================================================
    //
    // Q: Why is next_sched.start_round set to `current_round + 2` instead of
    //    switching immediately on `current_round` or `current_round + 1`?
    // A: As proven in docs/specs/epoch_straggler_sync.tla, Rank 0 broadcasts the
    //    new schedule over an asynchronous TCP control channel while workers are
    //    already entering `current_round + 1`. Setting start_round >= current_round + 2
    //    gives the TCP broadcast a full collective round window to arrive at all
    //    N - 1 workers so every rank switches atomically at the exact same round
    //    boundary R (preventing split-brain schedule deadlocks).
    //
    // Q: What happens if 1 straggler in a 4-node cluster sheds 2 chunks (4 -> 2)
    //    and you only add `removed / num_fast` (2 / 3 == 0) to the 3 fast nodes?
    // A: 2 chunks vanish (`[4, 4, 2, 4]`, sum = 14 != 16), violating the Conservation
    //    Invariant! You must distribute both the quotient (`removed / num_fast`) AND
    //    the remainder (`removed % num_fast`, 1 extra chunk to each of the first
    //    remainder fast nodes -> `[5, 5, 2, 4]`, sum = 16). Also guard against
    //    `num_fast == 0` (if all nodes spike simultaneously) to avoid divide-by-zero!
    //
    // TODO [D3.2.1]: Partition ranks into straggler vs. fast (non-straggler) sets
    //   using `detector.is_straggler(r)`. If no stragglers or no fast nodes exist,
    //   return the unmodified schedule safely.
    //
    // TODO [D3.2.2]: For each straggler rank, reduce its chunk allocation by 50%
    //   (retaining at least 1 chunk) and accumulate the total removed chunks.
    //   Distribute the removed chunks across the fast ranks (quotient + remainder).
    //
    // TODO [D3.2.3]: Verify the Conservation Invariant before returning:
    //   Ensure the sum of `next_sched.chunks_per_node` equals `total_chunks_`.
    std::cout << "// TODO: AdaptiveScheduler::rebalance - Calculate new schedule preserving sum == total_chunks\n";

    return next_sched;
}

bool AdaptiveScheduler::should_switch_epoch(
    uint64_t current_round,
    const ChunkAllocationSchedule& candidate
) {
    // Switch occurs at round boundary R, never during a round
    if (candidate.epoch > current_schedule_.epoch && current_round >= candidate.start_round) {
        return true;
    }
    return false;
}

} // namespace adder::straggler
