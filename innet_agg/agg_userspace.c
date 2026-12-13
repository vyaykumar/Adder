#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdckdint.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define MAX_ELEMENTS 256
#define AGG_PORT 9999

struct agg_hdr {
    uint32_t chunk_id;
    uint32_t seq_num;
    uint16_t node_id;
    uint16_t world_size;
    uint32_t count;
} __attribute__((packed));

struct ChunkAccumulator {
    int32_t values[MAX_ELEMENTS];
    uint32_t arrivals;
    uint64_t overflow_count;
};

int main(int argc, char* argv[]) {
    int port = AGG_PORT;
    if (argc > 1) {
        port = atoi(argv[1]);
    }

    int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in servaddr = {};
    servaddr.sin_family = AF_INET;
    servaddr.sin_addr.s_addr = INADDR_ANY;
    servaddr.sin_port = htons((uint16_t)port);

    if (bind(sockfd, (struct sockaddr*)&servaddr, sizeof(servaddr)) < 0) {
        perror("bind");
        close(sockfd);
        return 1;
    }

    printf("[Userspace Aggregator C23] Listening on UDP port %d...\n", port);

    uint8_t buffer[2048];
    struct ChunkAccumulator accum = {};

    while (true) {
        struct sockaddr_in clientaddr = {};
        socklen_t len = sizeof(clientaddr);
        ssize_t n = recvfrom(sockfd, buffer, sizeof(buffer), 0, (struct sockaddr*)&clientaddr, &len);
        if (n < (ssize_t)sizeof(struct agg_hdr)) continue;

        struct agg_hdr* hdr = (struct agg_hdr*)buffer;
        int32_t* payload = (int32_t*)(buffer + sizeof(struct agg_hdr));

        // =====================================================================
        // Userspace C23 Fixed-Point Gradient Aggregation & Overflow Auditing
        // Goal: Accumulate incoming int32 fixed-point gradients into `accum`
        // using C23 checked integer arithmetic (<stdckdint.h>) and broadcast
        // the reduced tensor chunk once `accum.arrivals == hdr->world_size`.
        // =====================================================================
        //
        // Q: Why use C23 `ckd_add` from `<stdckdint.h>` instead of standard
        //    signed `accum.values[i] += payload[i]`?
        // A: In C, signed 32-bit integer overflow (`int32_t`) is Undefined Behavior
        //    (the compiler may assume it never occurs and optimize away post-hoc
        //    wrap checks). C23 `ckd_add(&result, a, b)` performs defined two's-complement
        //    addition and returns `true` iff signed overflow occurred, letting us
        //    increment `accum.overflow_count` (and optionally saturate to INT32_MIN/MAX).
        //
        // Q: What state must be reset when `accum.arrivals == hdr->world_size`?
        // A: After transmitting the reduced chunk back to the workers, both
        //    `accum.arrivals` AND `accum.values[0..MAX_ELEMENTS-1]` must be zeroed
        //    so the next round's gradients do not accumulate on top of prior rounds!
        //
        // TODO [D4.2.1]: Validate packet payload length (`n >= sizeof(struct agg_hdr) + count * sizeof(int32_t)`)
        //   and iterate over `0 .. min(hdr->count, MAX_ELEMENTS) - 1`, accumulating
        //   `payload[i]` into `accum.values[i]` via `ckd_add` while tracking overflows
        //   in `accum.overflow_count`.
        //
        // TODO [D4.2.2]: Increment `accum.arrivals`. When `accum.arrivals == hdr->world_size`,
        //   reply/broadcast the completed reduced chunk and reset `accum.values` and
        //   `accum.arrivals` for the next reduction wave.
        (void)hdr;
        (void)payload;
        (void)accum;
    }

    close(sockfd);
    return 0;
}
