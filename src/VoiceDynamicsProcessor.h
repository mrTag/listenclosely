#ifndef VOICE_DYNAMICS_PROCESSOR_H
#define VOICE_DYNAMICS_PROCESSOR_H

#include <cstdint>
#include <vector>

struct VoiceDynamicsConfig
{
    float sample_rate = 48000.0f;
    bool enable_highpass = true;
    float highpass_hz = 80.0f;

    float gain_smooth_ms = 5.0f;

    float comp_threshold_db = -12.0f;
    float comp_ratio = 4.0f;
    float comp_knee_db = 8.0f;
    float comp_attack_ms = 5.0f;
    float comp_release_ms = 100.0f;

    float ceiling_db = -2.5f;
    float limiter_lookahead_ms = 3.0f;
    float limiter_release_ms = 70.0f;
};

// Mono voice dynamics chain: optional 80 Hz HPF -> smoothed gain -> soft-knee
// compressor -> zero-overshoot lookahead brickwall limiter.
class VoiceDynamicsProcessor
{
public:
    VoiceDynamicsProcessor() = default;

    void configure( const VoiceDynamicsConfig &p_config );
    void reset();

    void set_gain_db( float p_gain_db );
    float get_gain_db() const { return gain_db; }
    float get_ceiling_linear() const { return ceiling_linear; }
    int get_latency_samples() const { return delay_len; }

    void process( float *p_samples, int p_count );

private:
    struct DequeEntry
    {
        uint64_t index = 0;
        float gain = 1.0f;
    };

    VoiceDynamicsConfig config;
    bool configured = false;

    // 2nd-order Butterworth HPF (Direct Form II Transposed)
    float hp_b0 = 1.0f;
    float hp_b1 = 0.0f;
    float hp_b2 = 0.0f;
    float hp_a1 = 0.0f;
    float hp_a2 = 0.0f;
    float hp_z1 = 0.0f;
    float hp_z2 = 0.0f;

    // Smoothed input gain
    float gain_db = 0.0f;
    float gain_target_linear = 1.0f;
    float gain_current_linear = 1.0f;
    bool gain_initialized = false;
    float gain_smooth_coeff = 1.0f;

    // Soft-knee compressor
    float comp_attack_coeff = 0.0f;
    float comp_release_coeff = 0.0f;
    float comp_gr_db = 0.0f;

    // Lookahead limiter: sliding-window min -> exponential release -> L-sample boxcar smooth.
    float ceiling_linear = 0.749894f;
    float lim_release_coeff = 0.0f;
    float lim_env_gain = 1.0f;

    int lookahead_len = 1;
    int delay_len = 0;
    std::vector<float> delay_buf;
    int delay_idx = 0;

    std::vector<DequeEntry> min_deque;
    int deque_head = 0;
    int deque_tail = 0;
    int deque_size = 0;
    uint64_t sample_index = 0;

    std::vector<float> ma_buf;
    int ma_idx = 0;
    double ma_sum = 0.0;
};

#endif // VOICE_DYNAMICS_PROCESSOR_H
