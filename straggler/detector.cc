#include "straggler/detector.h"
#include <algorithm>

namespace adder::straggler {

StragglerDetector::StragglerDetector(uint32_t world_size, double alpha, double sigma_threshold)
    : world_size_(world_size), alpha_(alpha), sigma_threshold_(sigma_threshold) {
    stats_.resize(world_size);
    for (uint32_t i = 0; i < world_size; ++i) {
        stats_[i].node_rank = i;
    }
}

void StragglerDetector::record_completion(uint32_t node_rank, uint64_t latency_ns) {
    if (node_rank >= world_size_) return;

    auto& s = stats_[node_rank];
    double lat = static_cast<double>(latency_ns);

    if (s.ema_mean == 0.0) {
        s.ema_mean = lat;
        s.ema_var = 0.0;
        return;
    }

    // =========================================================================
    // Step 1 & 2: Outlier-Gated EMA Threshold Evaluation & State Update
    // Goal: Detect when a node's round latency exceeds its historical baseline
    // by sigma_threshold_ standard deviations without letting the anomaly
    // poison the variance estimate during the 3-round confirmation window.
    // =========================================================================
    //
    // Q: What happens if you update ema_mean and ema_var BEFORE evaluating
    //    (lat > ema_mean + sigma_threshold_ * stddev), or if you unconditionally
    //    fold anomalous spikes into ema_var on Rounds 1 and 2?
    // A: Self-Poisoning Variance Inflation! (See docs/analyses/red_team_audit.md D3-T1):
    //    Suppose baseline is mu_0 = 100 us, sigma_0 = 2 us, and latency jumps to
    //    500 us (delta = 400 us) with alpha = 0.2, sigma_threshold = 2.0.
    //    A single unguarded update inflates mu_1 to 180 us and sigma_1 to 160.01 us,
    //    pushing the 2-sigma threshold to 180 + 2(160.01) = 500.02 us > 500 us!
    //    On Round 2, 500 us is no longer > 500.02 us, so consecutive_slow_rounds
    //    resets to 0 and NEVER reaches 3!
    //
    // Q: How do we prevent cold-start false positives when ema_var == 0.0 after sample 1?
    // A: Enforce a minimum noise-floor standard deviation (e.g., max(sqrt(ema_var),
    //    min_sigma_floor)) so micro-nanosecond jitter on sample 2 does not trip 2*0.
    //
    // TODO [D3.1.1]: Evaluate the anomaly threshold BEFORE mutating baseline EMA stats:
    //   1. Compute current effective standard deviation from s.ema_var (with a small
    //      minimum noise floor so s.ema_var == 0.0 on sample 2 doesn't false-trigger).
    //   2. Test whether `lat` exceeds `s.ema_mean + sigma_threshold_ * stddev`.
    //   3. If anomalous, increment `s.consecutive_slow_rounds`; otherwise reset it to 0.
    //
    // TODO [D3.1.2]: Update Exponential Moving Average (EMA) of mean and variance:
    //   - Compute residual delta from the prior mean.
    //   - Apply outlier gating: only update baseline (s.ema_mean, s.ema_var) at full
    //     rate `alpha_` on healthy rounds (or use a heavily damped alpha on outlier
    //     rounds) so a sustained straggler does not normalize itself during confirmation.
}

bool StragglerDetector::check_and_update_stragglers() {
    bool straggler_detected = false;
    for (auto& s : stats_) {
        // =====================================================================
        // Step 3: Hysteresis Confirmation Window (3 Consecutive Slow Rounds)
        // Goal: Filter transient single-round OS/network jitter from persistent
        // thermal throttling or noisy-neighbor stragglers.
        // =====================================================================
        // TODO [D3.1.3]: Mark node as straggler iff 3+ consecutive slow rounds observed
        if (s.consecutive_slow_rounds >= 3) {
            s.is_straggler = true;
            straggler_detected = true;
        } else {
            s.is_straggler = false;
        }
    }
    return straggler_detected;
}

const NodeLatencyStats& StragglerDetector::get_stats(uint32_t node_rank) const {
    return stats_.at(node_rank);
}

bool StragglerDetector::is_straggler(uint32_t node_rank) const {
    if (node_rank >= world_size_) return false;
    return stats_[node_rank].is_straggler;
}

} // namespace adder::straggler
