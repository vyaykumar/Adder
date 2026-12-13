--------------------------- MODULE spsc_credit_flow ---------------------------
(***************************************************************************)
(* Formal Specification of Project Adder's RDMA SPSC Credit-Controlled     *)
(* Send/Recv Pipeline and Double-Buffered Staging Memory Region Safety.    *)
(*                                                                         *)
(* Models the interaction between:                                         *)
(*   1. Upstream Sender Rank (r - 1): Acquires send credits from the       *)
(*      credit loop and posts IB/RoCEv2 SEND work requests (ibv_post_send) *)
(*      across TotalSteps collective ring steps.                           *)
(*   2. Wire / RDMA Fabric: In-flight packets traversing the QueuePair.    *)
(*   3. Downstream Receiver Rank (r): Pre-posts RECV work requests         *)
(*      (ibv_post_recv) into double-buffered staging_mr_ slots {0, 1},     *)
(*      consumes RECV CQEs, executes SIMD vector_add reduction into        *)
(*      tensor_mr_, re-arms the staging slot, and replenishes credit.      *)
(*                                                                         *)
(* Verified Safety & Liveness Properties:                                  *)
(*   - NoRnrNakInvariant: Sender NEVER posts a SEND when the receiver's    *)
(*     Receive Queue lacks a matching pre-posted RECV WR (in_flight <=     *)
(*     posted_recvs_at_receiver), preventing hardware RNR NAK stalls.      *)
(*   - NoStagingOverwriteInvariant: An incoming RDMA packet NEVER lands in *)
(*     a staging_mr_ slot that is currently undergoing CPU SIMD vector_add *)
(*     reduction ("SIMD_BUSY") or already holding unreduced data.          *)
(*   - CreditConservationInvariant: Total credits across sender available, *)
(*     in-flight packets, active staging SIMD slots, and pending returns   *)
(*     is strictly invariant and bounded by NumSlots (2).                  *)
(*   - DeadlockFreedom & AllStepsEventuallyComplete (Temporal Liveness).   *)
(***************************************************************************)

EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS
    TotalSteps,     \* Total collective ring steps to execute (e.g., 4)
    NumSlots        \* Number of staging_mr_ buffer slots (must be 2 for double-buffering)

ASSUME TotalSteps \in Nat /\ TotalSteps >= 1
ASSUME NumSlots \in Nat /\ NumSlots = 2

Slots == 0..(NumSlots - 1)
SlotStates == {"FREE", "RECV_POSTED", "RECV_READY", "SIMD_BUSY"}

(***************************************************************************
--algorithm SpscCreditFlow {
    variables
        sender_step = 0,
        sender_credits = 0,
        posted_recvs_at_receiver = 0,
        in_flight_q = <<>>,
        credit_return_q = 0,
        slot_state = [s \in Slots |-> "FREE"],
        next_post_slot = 0,
        next_consume_slot = 0,
        completed_steps = 0;

    define {
        \* Safety Invariant 1: Hardware Receive Queue never underflows (zero RNR NAKs)
        NoRnrNakInvariant ==
            /\ posted_recvs_at_receiver >= Len(in_flight_q)
            /\ (Len(in_flight_q) > 0 => posted_recvs_at_receiver >= 1)

        \* Safety Invariant 2: Incoming DMA never targets a slot busy with SIMD vector_add
        NoStagingOverwriteInvariant ==
            \A i \in 1..Len(in_flight_q) :
                LET target_slot == in_flight_q[i].slot IN
                slot_state[target_slot] = "RECV_POSTED"

        \* Safety Invariant 3: Conservation of credits and posted Receive WRs
        PostedSlotCount ==
            Cardinality({s \in Slots : slot_state[s] = "RECV_POSTED"})
        BusyOrReadySlotCount ==
            Cardinality({s \in Slots : slot_state[s] \in {"RECV_READY", "SIMD_BUSY"}})

        CreditConservationInvariant ==
            /\ posted_recvs_at_receiver = PostedSlotCount
            /\ sender_credits + Len(in_flight_q) <= posted_recvs_at_receiver
            /\ sender_credits + Len(in_flight_q) + BusyOrReadySlotCount + credit_return_q <= NumSlots
    }

    \* Receiver pre-posts or re-posts a FREE staging slot via ibv_post_recv
    \* and grants 1 credit back to the upstream sender.
    macro PostRecvSlot(s) {
        slot_state[s] := "RECV_POSTED";
        posted_recvs_at_receiver := posted_recvs_at_receiver + 1;
        credit_return_q := credit_return_q + 1;
        next_post_slot := (next_post_slot + 1) % NumSlots;
    }
}
***************************************************************************)

VARIABLES
    sender_step,                \* Next step index sender will transmit (0 .. TotalSteps)
    sender_credits,             \* Credits currently held by upstream sender
    posted_recvs_at_receiver,   \* Number of active ibv_recv_wr descriptors in receiver RQ
    in_flight_q,                \* FIFO queue of packets in flight on the wire: [step |-> k, slot |-> s]
    credit_return_q,            \* In-flight credit notifications returning from receiver to sender
    slot_state,                 \* State of each staging_mr_ slot: FREE, RECV_POSTED, RECV_READY, SIMD_BUSY
    next_post_slot,             \* Next staging slot index receiver will post to RQ (0 or 1)
    next_consume_slot,          \* Next staging slot index receiver will reduce via SIMD (0 or 1)
    completed_steps             \* Total collective steps reduced and retired at receiver

vars == <<
    sender_step,
    sender_credits,
    posted_recvs_at_receiver,
    in_flight_q,
    credit_return_q,
    slot_state,
    next_post_slot,
    next_consume_slot,
    completed_steps
>>

-----------------------------------------------------------------------------
(* Type Invariant *)

PacketType == [step : 0..(TotalSteps - 1), slot : Slots]

TypeOK ==
    /\ sender_step \in 0..TotalSteps
    /\ sender_credits \in 0..NumSlots
    /\ posted_recvs_at_receiver \in 0..NumSlots
    /\ in_flight_q \in Seq(PacketType)
    /\ Len(in_flight_q) <= NumSlots
    /\ credit_return_q \in 0..NumSlots
    /\ slot_state \in [Slots -> SlotStates]
    /\ next_post_slot \in Slots
    /\ next_consume_slot \in Slots
    /\ completed_steps \in 0..TotalSteps

-----------------------------------------------------------------------------
(* Initial State: setup_mesh() pre-posts all NumSlots staging buffers *)

Init ==
    /\ sender_step = 0
    /\ sender_credits = NumSlots
    /\ posted_recvs_at_receiver = NumSlots
    /\ in_flight_q = <<>>
    /\ credit_return_q = 0
    /\ slot_state = [s \in Slots |-> "RECV_POSTED"]
    /\ next_post_slot = 0
    /\ next_consume_slot = 0
    /\ completed_steps = 0

-----------------------------------------------------------------------------
(* System Transitions *)

\* Action 1: Sender receives returned credit from SPSC credit ring / ACK
SenderReceiveCredit ==
    /\ credit_return_q > 0
    /\ sender_credits' = sender_credits + 1
    /\ credit_return_q' = credit_return_q - 1
    /\ UNCHANGED <<sender_step, posted_recvs_at_receiver, in_flight_q,
                   slot_state, next_post_slot, next_consume_slot, completed_steps>>

\* Action 2: Upstream sender posts ibv_post_send for current step (requires sender_credits >= 1)
SenderPostSend ==
    /\ sender_step < TotalSteps
    /\ sender_credits >= 1
    /\ LET target_slot == sender_step % NumSlots IN
       /\ in_flight_q' = Append(in_flight_q, [step |-> sender_step, slot |-> target_slot])
       /\ sender_credits' = sender_credits - 1
       /\ sender_step' = sender_step + 1
       /\ UNCHANGED <<posted_recvs_at_receiver, credit_return_q,
                      slot_state, next_post_slot, next_consume_slot, completed_steps>>

\* Action 3: NIC DMA engine receives head packet from wire into pre-posted staging_mr_ slot
\* and generates an IBV_WC_RECV completion on shared_cq.
NicDmaDeliverPacket ==
    /\ Len(in_flight_q) > 0
    /\ LET pkt == Head(in_flight_q)
           s   == pkt.slot
       IN
       /\ posted_recvs_at_receiver >= 1
       /\ slot_state[s] = "RECV_POSTED"
       /\ slot_state' = [slot_state EXCEPT ![s] = "RECV_READY"]
       /\ posted_recvs_at_receiver' = posted_recvs_at_receiver - 1
       /\ in_flight_q' = Tail(in_flight_q)
       /\ UNCHANGED <<sender_step, sender_credits, credit_return_q,
                      next_post_slot, next_consume_slot, completed_steps>>

\* Action 4: Receiver polls IBV_WC_RECV CQE and begins CPU SIMD vector_add on next_consume_slot
ReceiverStartSimdReduce ==
    /\ slot_state[next_consume_slot] = "RECV_READY"
    /\ slot_state' = [slot_state EXCEPT ![next_consume_slot] = "SIMD_BUSY"]
    /\ UNCHANGED <<sender_step, sender_credits, posted_recvs_at_receiver,
                   in_flight_q, credit_return_q, next_post_slot,
                   next_consume_slot, completed_steps>>

\* Action 5: Receiver finishes CPU SIMD vector_add on next_consume_slot, marks slot FREE,
\* and advances next_consume_slot.
ReceiverFinishSimdReduce ==
    /\ slot_state[next_consume_slot] = "SIMD_BUSY"
    /\ completed_steps < TotalSteps
    /\ slot_state' = [slot_state EXCEPT ![next_consume_slot] = "FREE"]
    /\ next_consume_slot' = (next_consume_slot + 1) % NumSlots
    /\ completed_steps' = completed_steps + 1
    /\ UNCHANGED <<sender_step, sender_credits, posted_recvs_at_receiver,
                   in_flight_q, credit_return_q, next_post_slot>>

\* Action 6: Receiver re-posts a FREE staging_mr_ slot via ibv_post_recv and replenishes credit
ReceiverRepostRecv ==
    /\ slot_state[next_post_slot] = "FREE"
    /\ slot_state' = [slot_state EXCEPT ![next_post_slot] = "RECV_POSTED"]
    /\ posted_recvs_at_receiver' = posted_recvs_at_receiver + 1
    /\ credit_return_q' = credit_return_q + 1
    /\ next_post_slot' = (next_post_slot + 1) % NumSlots
    /\ UNCHANGED <<sender_step, sender_credits, in_flight_q,
                   next_consume_slot, completed_steps>>

\* Terminal stuttering state once all collective steps complete
Terminated ==
    /\ completed_steps = TotalSteps
    /\ sender_step = TotalSteps
    /\ Len(in_flight_q) = 0
    /\ UNCHANGED vars

Next ==
    \/ SenderReceiveCredit
    \/ SenderPostSend
    \/ NicDmaDeliverPacket
    \/ ReceiverStartSimdReduce
    \/ ReceiverFinishSimdReduce
    \/ ReceiverRepostRecv
    \/ Terminated

-----------------------------------------------------------------------------
(* Safety Invariants *)

PostedSlotCount ==
    Cardinality({s \in Slots : slot_state[s] = "RECV_POSTED"})

BusyOrReadySlotCount ==
    Cardinality({s \in Slots : slot_state[s] \in {"RECV_READY", "SIMD_BUSY"}})

FreeSlotCount ==
    Cardinality({s \in Slots : slot_state[s] = "FREE"})

\* INVARIANT 1: Zero RNR NAK Guarantee
\* At every reachable state, the number of pre-posted receive descriptors at the
\* receiver NIC plus already-landed packets is sufficient to absorb all in-flight packets
\* and remaining sender credits. Specifically, every packet currently in flight on the
\* wire has a dedicated pre-posted receive work request waiting in the RQ.
NoRnrNakInvariant ==
    /\ posted_recvs_at_receiver >= Len(in_flight_q)
    /\ sender_credits + Len(in_flight_q) + credit_return_q = posted_recvs_at_receiver
    /\ (Len(in_flight_q) > 0 => posted_recvs_at_receiver >= 1)

\* INVARIANT 2: Zero Staging Buffer Overwrite Guarantee
\* Every packet in flight on the wire targets a staging slot that is strictly in the
\* "RECV_POSTED" state -- never "SIMD_BUSY" (undergoing CPU vector_add), "RECV_READY"
\* (holding unreduced data from an earlier step), or "FREE" (not yet posted to NIC).
NoStagingOverwriteInvariant ==
    /\ \A i \in 1..Len(in_flight_q) :
        LET target_slot == in_flight_q[i].slot IN
        /\ slot_state[target_slot] = "RECV_POSTED"
        /\ slot_state[target_slot] # "SIMD_BUSY"
        /\ slot_state[target_slot] # "RECV_READY"
    /\ \A i, j \in 1..Len(in_flight_q) :
        (i # j) => (in_flight_q[i].slot # in_flight_q[j].slot)

\* INVARIANT 3: Conservation of Slots and Credits
CreditConservationInvariant ==
    /\ posted_recvs_at_receiver = PostedSlotCount
    /\ PostedSlotCount + BusyOrReadySlotCount + FreeSlotCount = NumSlots
    /\ sender_credits + Len(in_flight_q) + credit_return_q + BusyOrReadySlotCount + FreeSlotCount = NumSlots

\* Combined Safety Invariant for TLC Model Checking
SafetyInvariant ==
    /\ TypeOK
    /\ NoRnrNakInvariant
    /\ NoStagingOverwriteInvariant
    /\ CreditConservationInvariant

-----------------------------------------------------------------------------
(* Temporal Liveness & Deadlock-Freedom Properties *)

Fairness ==
    /\ WF_vars(SenderReceiveCredit)
    /\ WF_vars(SenderPostSend)
    /\ WF_vars(NicDmaDeliverPacket)
    /\ WF_vars(ReceiverStartSimdReduce)
    /\ WF_vars(ReceiverFinishSimdReduce)
    /\ WF_vars(ReceiverRepostRecv)

Spec == Init /\ [][Next]_vars /\ Fairness

\* Liveness 1: No deadlock prior to completion (an active step action is always enabled)
DeadlockFreedom ==
    [](completed_steps < TotalSteps =>
        ENABLED (SenderReceiveCredit \/ SenderPostSend \/ NicDmaDeliverPacket \/
                 ReceiverStartSimdReduce \/ ReceiverFinishSimdReduce \/ ReceiverRepostRecv))

\* Liveness 2: All TotalSteps collective reductions eventually complete
AllStepsEventuallyComplete ==
    <>(completed_steps = TotalSteps /\ Len(in_flight_q) = 0)

=============================================================================
