#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>

#define MAX_GRADIENT_ELEMENTS 256
#define AGG_PORT 9999

// Custom UDP Packet Header for In-Network Gradient Aggregation
struct agg_hdr {
    __u32 chunk_id;
    __u32 seq_num;
    __u16 node_id;
    __u16 world_size;
    __u32 count; // Number of fixed-point int32 elements in payload
} __attribute__((packed));

// BPF Map storing aggregated chunk gradients
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __type(key, __u32);
    __type(value, __s32);
    __uint(max_entries, MAX_GRADIENT_ELEMENTS);
} grad_accum_map SEC(".maps");

// BPF Map tracking arrival counts per chunk
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __type(key, __u32);
    __type(value, __u32);
    __uint(max_entries, 16);
} chunk_counter_map SEC(".maps");

SEC("xdp")
int xdp_aggregate_prog(struct xdp_md *ctx) {
    void *data_end = (void *)(long)ctx->data_end;
    void *data = (void *)(long)ctx->data;

    // Ethernet Header Bounds Check
    struct ethhdr *eth = data;
    if ((void *)(eth + 1) > data_end) {
        return XDP_PASS;
    }
    if (eth->h_proto != bpf_htons(ETH_P_IP)) {
        return XDP_PASS;
    }

    // IP Header Bounds Check
    struct iphdr *ip = (void *)(eth + 1);
    if ((void *)(ip + 1) > data_end) {
        return XDP_PASS;
    }
    if (ip->protocol != IPPROTO_UDP) {
        return XDP_PASS;
    }

    // UDP Header Bounds Check
    struct udphdr *udp = (void *)((void *)ip + (ip->ihl * 4));
    if ((void *)(udp + 1) > data_end) {
        return XDP_PASS;
    }
    if (udp->dest != bpf_htons(AGG_PORT)) {
        return XDP_PASS;
    }

    // Aggregation Header Bounds Check
    struct agg_hdr *hdr = (void *)(udp + 1);
    if ((void *)(hdr + 1) > data_end) {
        return XDP_PASS;
    }

    // Gradient Payload Bounds Check
    __s32 *payload = (void *)(hdr + 1);
    if ((void *)(payload + MAX_GRADIENT_ELEMENTS) > data_end) {
        return XDP_PASS;
    }

    // =========================================================================
    // In-Network eBPF XDP Fixed-Point Gradient Aggregation
    // Goal: Intercept UDP gradient packets at the NIC driver ring before SKB
    // allocation, accumulate fixed-point int32 gradients in BPF_MAP_TYPE_ARRAY,
    // and emit the fully reduced chunk once all `world_size` arrivals complete.
    // =========================================================================
    //
    // Q: Why does the eBPF verifier reject dynamic loops like `for (i = 0; i < hdr->count; ++i)`
    //    unless bounded by a compile-time constant (`MAX_GRADIENT_ELEMENTS`)?
    // A: The kernel eBPF verifier must prove termination within the instruction limit
    //    (and prove all packet pointer offsets `payload + i` remain `<= data_end`).
    //    Iterating over `0 .. MAX_GRADIENT_ELEMENTS - 1` with `#pragma unroll` (and
    //    guarding `i < hdr->count` inside) satisfies static range analysis because line 76
    //    already proved `(void *)(payload + MAX_GRADIENT_ELEMENTS) <= data_end`.
    //
    // Q: What happens if you modify `payload[i]` in place and bounce/pass the packet
    //    (`XDP_TX` or `XDP_PASS`) without updating `udp->check`?
    // A: Silent L4 Checksum Drop! Because `payload[i]` now holds the summed gradients
    //    instead of the sender's raw shard, the original `udp->check` is invalid and
    //    the Linux kernel's `udp4_lib_rcv()` will silently drop the packet!
    //    For IPv4 UDP (RFC 768), setting `udp->check = 0` disables L4 checksum
    //    verification in zero cycles. (See docs/analyses/red_team_audit.md Section 5.)
    //
    // TODO [D4.1.1]: Look up `chunk_id` in `chunk_counter_map` (ensuring `chunk_id < 16`).
    //
    // TODO [D4.1.2]: Execute a bounded `#pragma unroll` loop over `0 .. MAX_GRADIENT_ELEMENTS - 1`
    //   to look up each element in `grad_accum_map` and atomically accumulate `payload[i]`
    //   (e.g., via `__sync_fetch_and_add` so multi-queue XDP Rx cores do not race).
    //
    // TODO [D4.1.3]: Increment the chunk's arrival counter in `chunk_counter_map`:
    //   - If `arrivals < hdr->world_size`: return `XDP_DROP` (or `XDP_PASS` if mirroring
    //     to userspace) since the intermediate shard has been absorbed in-network.
    //   - If `arrivals == hdr->world_size`: copy the reduced values from `grad_accum_map`
    //     back into `payload[i]`, zero out `grad_accum_map` and the arrival counter for
    //     the next round, set `udp->check = 0`, and forward/bounce (`XDP_PASS` or `XDP_TX`
    //     after swapping L2 MAC, L3 IPv4, and L4 UDP port headers).

    return XDP_PASS;
}

char _license[] SEC("license") = "GPL";
