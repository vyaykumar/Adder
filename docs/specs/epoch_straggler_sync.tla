------------------------- MODULE epoch_straggler_sync -------------------------
(***************************************************************************)
(* Formal Specification of Project Adder's D3 Epoch-Synchronized           *)
(* Straggler Chunk Rebalancing Protocol (straggler/scheduler.cc & main.cc) *)
(*                                                                         *)
(* Models:                                                                 *)
(*   - Coordinator (Rank 0) running StragglerDetector and                  *)
(*     AdaptiveScheduler::rebalance() upon detecting 3 consecutive slow    *)
(*     rounds on a straggler rank.                                         *)
(*   - Asynchronous TCP control-plane broadcast of ChunkAllocationSchedule *)
(*     {epoch: E + 1, start_round: R} where R = current_round + Delta      *)
(*     (with default lookahead Delta = 2).                                 *)
(*   - Worker ranks checking AdaptiveScheduler::should_switch_epoch() ONLY *)
(*     at collective round boundaries (never mid-round).                   *)
(*                                                                         *)
(* Verified Invariants & Boundary Analysis:                                *)
(*   1. ConservationInvariant:                                             *)
(*      For every rank r and every candidate or active schedule S,         *)
(*      Sum(S.chunks_per_node) == TotalChunks.                             *)
(*   2. EpochAgreementInvariant (No Split-Brain):                          *)
(*      Whenever any two ranks r1, r2 are executing the same collective    *)
(*      round k, they have identical active_epoch and active_schedule:     *)
(*      (round[r1] = round[r2]) =>                                         *)
(*          (active_epoch[r1] = active_epoch[r2] /\                        *)
(*           active_schedule[r1] = active_schedule[r2]).                   *)
(*   3. Exact Boundary Condition for Lookahead Delta = 2:                  *)
(*      - Holds unconditionally when TCP control delivery latency          *)
(*        MaxTcpDelayRounds < LookaheadDelta (e.g., delay <= 1 round for   *)
(*        Delta = 2).                                                      *)
(*      - Violated (Split-Brain Counterexample) if TCP delivery delay      *)
(*        reaches >= LookaheadDelta rounds WITHOUT round-header epoch      *)
(*        verification or an epoch activation barrier at round R.          *)
(***************************************************************************)

EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS
    NumRanks,           \* Number of ranks N (e.g., 4)
    TotalChunks,        \* Total chunks C across collective round (e.g., 16)
    MaxRounds,          \* Maximum collective round modeled (e.g., 6)
    LookaheadDelta,     \* Schedule lookahead R - current_round (default: 2)
    MaxTcpDelayRounds   \* Upper bound on TCP side-channel delivery delay in rounds

ASSUME NumRanks \in Nat /\ NumRanks >= 2
ASSUME TotalChunks \in Nat /\ TotalChunks >= NumRanks
ASSUME MaxRounds \in Nat /\ MaxRounds >= 3
ASSUME LookaheadDelta \in Nat /\ LookaheadDelta >= 1
ASSUME MaxTcpDelayRounds \in Nat

Ranks == 0..(NumRanks - 1)
Coordinator == 0
StragglerRank == IF NumRanks > 2 THEN 2 ELSE 1

-----------------------------------------------------------------------------
(* Recursive Helper: Sum of a 0-indexed function [Ranks -> Nat] *)

RECURSIVE SumChunks(_, _)
SumChunks(alloc, S) ==
    IF S = {} THEN 0
    ELSE LET r == CHOOSE x \in S : TRUE
         IN alloc[r] + SumChunks(alloc, S \ {r})

TotalAllocated(alloc) == SumChunks(alloc, Ranks)

\* Initial balanced schedule: total_chunks / world_size + remainder distribution
InitialAlloc ==
    LET base == TotalChunks \div NumRanks
        rem  == TotalChunks % NumRanks
    IN [r \in Ranks |-> IF r < rem THEN base + 1 ELSE base]

\* Rebalanced schedule offloading 50% of StragglerRank's chunks to fast ranks
\* while strictly preserving Sum(RebalancedAlloc) == TotalChunks (including remainder!)
RebalancedAlloc(cur_alloc) ==
    LET straggler_old == cur_alloc[StragglerRank]
        straggler_new == IF (straggler_old \div 2) >= 1 THEN (straggler_old \div 2) ELSE 1
        removed       == straggler_old - straggler_new
        num_fast      == NumRanks - 1
        fast_base_add == removed \div num_fast
        fast_rem      == removed % num_fast
        \* Order fast ranks deterministically by rank index among Ranks \ {StragglerRank}
        FastOrder(r)  == IF r < StragglerRank THEN r ELSE r - 1
    IN [r \in Ranks |->
        IF r = StragglerRank THEN straggler_new
        ELSE cur_alloc[r] + fast_base_add + (IF FastOrder(r) < fast_rem THEN 1 ELSE 0)]

ScheduleRecordType == [
    epoch       : 0..2,
    start_round : 0..(MaxRounds + LookaheadDelta),
    alloc       : [Ranks -> 1..TotalChunks]
]

NullSchedule == [
    epoch       |-> 0,
    start_round |-> 0,
    alloc       |-> InitialAlloc
]

-----------------------------------------------------------------------------
(* State Variables *)

VARIABLES
    current_round,      \* Current collective round index (lockstep wave 0..MaxRounds)
    round_phase,        \* Phase within round: "BOUNDARY_CHECK", "EXECUTING", "COORDINATOR_EVAL"
    active_epoch,       \* [Ranks -> Nat] Currently active epoch on each rank
    active_schedule,    \* [Ranks -> [Ranks -> Nat]] Currently active chunk allocation per rank
    candidate_recv,     \* [Ranks -> BOOLEAN] Whether rank r has received the pending schedule over TCP
    pending_schedule,   \* Broadcast schedule record {epoch, start_round, alloc} emitted by Rank 0
    rebalance_emitted,  \* BOOLEAN: Whether Rank 0 has emitted the Epoch 1 schedule
    emit_round          \* Round at which Rank 0 broadcast the schedule

vars == <<
    current_round,
    round_phase,
    active_epoch,
    active_schedule,
    candidate_recv,
    pending_schedule,
    rebalance_emitted,
    emit_round
>>

-----------------------------------------------------------------------------
(* Type Invariant *)

TypeOK ==
    /\ current_round \in 0..MaxRounds
    /\ round_phase \in {"BOUNDARY_CHECK", "EXECUTING", "COORDINATOR_EVAL"}
    /\ active_epoch \in [Ranks -> 0..2]
    /\ active_schedule \in [Ranks -> [Ranks -> 1..TotalChunks]]
    /\ candidate_recv \in [Ranks -> BOOLEAN]
    /\ pending_schedule \in ScheduleRecordType
    /\ rebalance_emitted \in BOOLEAN
    /\ emit_round \in 0..MaxRounds

-----------------------------------------------------------------------------
(* Initial State: All ranks start at Round 0, Epoch 0 with InitialAlloc *)

Init ==
    /\ current_round = 0
    /\ round_phase = "BOUNDARY_CHECK"
    /\ active_epoch = [r \in Ranks |-> 0]
    /\ active_schedule = [r \in Ranks |-> InitialAlloc]
    /\ candidate_recv = [r \in Ranks |-> FALSE]
    /\ pending_schedule = NullSchedule
    /\ rebalance_emitted = FALSE
    /\ emit_round = 0

-----------------------------------------------------------------------------
(* Protocol Actions *)

\* Asynchronous TCP Control-Plane Delivery:
\* Any rank r that has not yet received the broadcast schedule may receive it
\* asynchronously between rounds. Moreover, if MaxTcpDelayRounds bounds the network
\* control plane jitter, delivery MUST complete before (current_round - emit_round)
\* exceeds MaxTcpDelayRounds.
TcpDeliverSchedule(r) ==
    /\ rebalance_emitted = TRUE
    /\ candidate_recv[r] = FALSE
    /\ candidate_recv' = [candidate_recv EXCEPT ![r] = TRUE]
    /\ UNCHANGED <<current_round, round_phase, active_epoch, active_schedule,
                   pending_schedule, rebalance_emitted, emit_round>>

\* Guard enforcing the physical TCP delivery bound:
\* By the time current_round reaches emit_round + MaxTcpDelayRounds + 1,
\* all pending TCP messages within the delay bound must have been delivered.
AllDueTcpMessagesDelivered ==
    (rebalance_emitted /\ (current_round > emit_round + MaxTcpDelayRounds))
        => (\A r \in Ranks : candidate_recv[r] = TRUE)

\* Step 1 of Round: Round-Boundary Epoch Switch Evaluation
\* Every rank evaluates AdaptiveScheduler::should_switch_epoch(current_round, candidate)
\* strictly at the round boundary before executing the collective round.
RoundBoundarySwitch ==
    /\ round_phase = "BOUNDARY_CHECK"
    /\ AllDueTcpMessagesDelivered
    /\ active_epoch' = [r \in Ranks |->
        IF /\ candidate_recv[r] = TRUE
           /\ pending_schedule.epoch > active_epoch[r]
           /\ current_round >= pending_schedule.start_round
        THEN pending_schedule.epoch
        ELSE active_epoch[r]]
    /\ active_schedule' = [r \in Ranks |->
        IF /\ candidate_recv[r] = TRUE
           /\ pending_schedule.epoch > active_epoch[r]
           /\ current_round >= pending_schedule.start_round
        THEN pending_schedule.alloc
        ELSE active_schedule[r]]
    /\ round_phase' = "EXECUTING"
    /\ UNCHANGED <<current_round, candidate_recv, pending_schedule,
                   rebalance_emitted, emit_round>>

\* Step 2 of Round: Collective Round Execution
\* Ranks execute chunk reductions for current_round using their active_schedule[r].
ExecuteCollectiveRound ==
    /\ round_phase = "EXECUTING"
    /\ round_phase' = "COORDINATOR_EVAL"
    /\ UNCHANGED <<current_round, active_epoch, active_schedule,
                   candidate_recv, pending_schedule, rebalance_emitted, emit_round>>

\* Step 3a of Round: Coordinator Rank 0 triggers rebalance() after 3 slow rounds
\* Sets start_round = current_round + LookaheadDelta (R >= current_round + 2).
CoordinatorTriggerRebalance ==
    /\ round_phase = "COORDINATOR_EVAL"
    /\ current_round < MaxRounds
    /\ rebalance_emitted = FALSE
    /\ current_round >= 2   \* 3 consecutive slow rounds observed (rounds 0, 1, 2)
    /\ LET new_alloc == RebalancedAlloc(active_schedule[Coordinator])
           new_sched == [
               epoch       |-> active_epoch[Coordinator] + 1,
               start_round |-> current_round + LookaheadDelta,
               alloc       |-> new_alloc
           ]
       IN
       /\ pending_schedule' = new_sched
       /\ rebalance_emitted' = TRUE
       /\ emit_round' = current_round
       \* Rank 0 receives its own schedule locally at emission time
       /\ candidate_recv' = [candidate_recv EXCEPT ![Coordinator] = TRUE]
       /\ current_round' = current_round + 1
       /\ round_phase' = "BOUNDARY_CHECK"
       /\ UNCHANGED <<active_epoch, active_schedule>>

\* Step 3b of Round: Advance to next collective round without emitting a new schedule
AdvanceRoundNoRebalance ==
    /\ round_phase = "COORDINATOR_EVAL"
    /\ current_round < MaxRounds
    /\ current_round' = current_round + 1
    /\ round_phase' = "BOUNDARY_CHECK"
    /\ UNCHANGED <<active_epoch, active_schedule, candidate_recv,
                   pending_schedule, rebalance_emitted, emit_round>>

Terminated ==
    /\ current_round = MaxRounds
    /\ round_phase = "COORDINATOR_EVAL"
    /\ UNCHANGED vars

Next ==
    \/ \E r \in Ranks : TcpDeliverSchedule(r)
    \/ RoundBoundarySwitch
    \/ ExecuteCollectiveRound
    \/ CoordinatorTriggerRebalance
    \/ AdvanceRoundNoRebalance
    \/ Terminated

-----------------------------------------------------------------------------
(* Safety Invariants *)

\* INVARIANT 1: Chunk Conservation Invariant
\* At every state, every rank's active schedule and any pending broadcast schedule
\* must sum to exactly TotalChunks (no lost or duplicated tensor chunks).
ConservationInvariant ==
    /\ \A r \in Ranks : TotalAllocated(active_schedule[r]) = TotalChunks
    /\ TotalAllocated(pending_schedule.alloc) = TotalChunks

\* INVARIANT 2: Epoch & Schedule Agreement Invariant (Zero Split-Brain)
\* Whenever collective execution is taking place (round_phase = "EXECUTING"),
\* every rank r1, r2 in the world MUST agree on the active epoch and chunk allocation.
EpochAgreementInvariant ==
    (round_phase = "EXECUTING") =>
        \A r1, r2 \in Ranks :
            /\ active_epoch[r1] = active_epoch[r2]
            /\ active_schedule[r1] = active_schedule[r2]

\* INVARIANT 3: Monotonic Epoch Progression & No Mid-Round Switch
\* Active epochs never decrease, and before start_round R no rank switches early,
\* even if it received the TCP broadcast early (e.g., Rank 0 at emit_round).
NoPrematureSwitchInvariant ==
    (rebalance_emitted /\ current_round < pending_schedule.start_round) =>
        \A r \in Ranks : active_epoch[r] < pending_schedule.epoch

SafetyInvariant ==
    /\ TypeOK
    /\ ConservationInvariant
    /\ EpochAgreementInvariant
    /\ NoPrematureSwitchInvariant

-----------------------------------------------------------------------------
(* Formal Boundary Analysis: Why LookaheadDelta = 2 Works and When It Fails *)
(***************************************************************************)
(* THEOREM 1 (Split-Brain Freedom under Bounded Control Plane Latency):    *)
(*   If MaxTcpDelayRounds < LookaheadDelta (specifically, for              *)
(*   LookaheadDelta = 2, if TCP broadcast completes within <= 1 collective *)
(*   round duration, i.e., MaxTcpDelayRounds <= 1), then                   *)
(*   SafetyInvariant (including EpochAgreementInvariant) holds across ALL  *)
(*   reachable states.                                                     *)
(*                                                                         *)
(* PROOF SKETCH:                                                           *)
(*   1. Rank 0 emits pending_schedule at the end of round r_emit with      *)
(*      start_round = R = r_emit + 2, and marks candidate_recv[0] = TRUE.  *)
(*   2. At the boundary of round r_emit + 1:                               *)
(*      Even though candidate_recv[0] = TRUE (and some subset of workers   *)
(*      may also have candidate_recv[r] = TRUE), should_switch_epoch()     *)
(*      evaluates (current_round >= start_round), which is                 *)
(*      (r_emit + 1 >= r_emit + 2) == FALSE for ALL ranks.                 *)
(*      Thus NoPrematureSwitchInvariant holds: all ranks execute           *)
(*      round r_emit + 1 under Epoch E.                                    *)
(*   3. Because collective round r_emit + 1 acts as an implicit            *)
(*      data-plane synchronization barrier across all N ranks, and         *)
(*      MaxTcpDelayRounds <= 1 < 2, AllDueTcpMessagesDelivered guarantees  *)
(*      that by the boundary of round R = r_emit + 2,                      *)
(*      \A r \in Ranks : candidate_recv[r] = TRUE.                         *)
(*   4. At RoundBoundarySwitch for round R = r_emit + 2, EVERY rank r      *)
(*      evaluates (R >= R) == TRUE and atomically transitions from         *)
(*      Epoch E to Epoch E + 1 before ExecuteCollectiveRound begins.       *)
(*                                                                         *)
(* THEOREM 2 (Counterexample / Split-Brain when MaxTcpDelayRounds >= 2):   *)
(*   If TCP delay spikes so that MaxTcpDelayRounds >= LookaheadDelta       *)
(*   (e.g., a TCP retransmission delays delivery to Rank 3 until round     *)
(*   r_emit + 2 has already started), then at round R = r_emit + 2:        *)
(*     - Rank 0 has candidate_recv[0] = TRUE and switches to Epoch E + 1   *)
(*       (alloc = [5, 5, 2, 4]).                                           *)
(*     - Rank 3 still has candidate_recv[3] = FALSE and remains on         *)
(*       Epoch E (alloc = [4, 4, 4, 4]).                                   *)
(*     - EpochAgreementInvariant is VIOLATED in ExecuteCollectiveRound!    *)
(*                                                                         *)
(* PROTOCOL REMEDY FOR UNBOUNDED TCP JITTER:                               *)
(*   To preserve EpochAgreementInvariant even when MaxTcpDelayRounds >= 2: *)
(*   (a) Tag every RDMA collective round's metadata / wr_id with           *)
(*       active_epoch, or                                                  *)
(*   (b) Require Rank 0 to collect lightweight 1-byte TCP ACKs for         *)
(*       Epoch E + 1 from all N - 1 workers before round R begins.         *)
(***************************************************************************)

Fairness ==
    /\ \A r \in Ranks : WF_vars(TcpDeliverSchedule(r))
    /\ WF_vars(RoundBoundarySwitch)
    /\ WF_vars(ExecuteCollectiveRound)
    /\ WF_vars(CoordinatorTriggerRebalance)
    /\ WF_vars(AdvanceRoundNoRebalance)

Spec == Init /\ [][Next]_vars /\ Fairness

\* Temporal Liveness: If rebalance is emitted and MaxTcpDelayRounds < LookaheadDelta,
\* all ranks eventually activate Epoch 1.
EventualEpochConvergence ==
    (rebalance_emitted /\ (MaxTcpDelayRounds < LookaheadDelta)) ~>
        (\A r \in Ranks : active_epoch[r] = 1 /\ active_schedule[r] = RebalancedAlloc(InitialAlloc))

=============================================================================
