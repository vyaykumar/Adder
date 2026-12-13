#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <net/if.h>

#include <bpf/libbpf.h>
#include <bpf/bpf.h>

static volatile sig_atomic_t g_stop = 0;

static void sig_handler(int sig) {
    (void)sig;
    g_stop = 1;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ifname> [bpf_obj_path]\n", argv[0]);
        return 1;
    }

    const char* ifname = argv[1];
    const char* bpf_obj = (argc > 2) ? argv[2] : "xdp_agg.bpf.o";

    unsigned int ifindex = if_nametoindex(ifname);
    if (ifindex == 0) {
        fprintf(stderr, "Invalid interface name: %s\n", ifname);
        return 1;
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    printf("[libbpf] Loading eBPF program %s onto interface %s (idx=%u)...\n", bpf_obj, ifname, ifindex);

    // =========================================================================
    // Step 1 & 2: libbpf Object Loading & XDP Interface Attachment
    // Goal: Parse the compiled ELF object (`xdp_agg.bpf.o`), verify and load
    // its maps and XDP program into the kernel via `libbpf`, and attach the
    // `xdp_aggregate_prog` entry point to `ifindex`.
    // =========================================================================
    //
    // Q: When should you use `XDP_FLAGS_DRV_MODE` vs. `XDP_FLAGS_SKB_MODE`?
    // A: `XDP_FLAGS_DRV_MODE` (Native XDP) runs inside the NIC driver's NAPI Rx
    //    poll loop *before* `sk_buff` allocation for maximum throughput, whereas
    //    `XDP_FLAGS_SKB_MODE` (Generic XDP) is a kernel fallback that works on
    //    virtual interfaces (`lo`, `veth`, `rxe`) whose drivers lack native XDP rings.
    //
    // TODO [D4.4.1]: Open and load the eBPF ELF object via libbpf:
    //   1. Open `bpf_obj` into a `struct bpf_object*` and check for libbpf errors.
    //   2. Load the object into the kernel (triggering the in-kernel BPF verifier).
    //
    // TODO [D4.4.2]: Locate section/program `"xdp_aggregate_prog"`, extract its
    //   file descriptor, and attach it to `ifindex` (trying native driver mode or
    //   generic SKB mode for loopback/veth testing).
    printf("// TODO: agg_control - bpf_object__open_file, bpf_object__load, bpf_xdp_attach\n");

    printf("[libbpf] Aggregator active. Press Ctrl+C to detach and exit...\n");
    while (!g_stop) {
        sleep(1);
    }

    // =========================================================================
    // Step 3: Graceful XDP Detachment & Resource Teardown
    // Goal: Detach the XDP program from `ifindex` and close the libbpf object
    // handle so the interface does not retain an orphaned XDP hook after exit.
    // =========================================================================
    // TODO [D4.4.3]: Detach XDP from `ifindex` with matching XDP flags and close
    //   the `bpf_object` handle.
    printf("[libbpf] Detached and cleaned up.\n");

    return 0;
}
