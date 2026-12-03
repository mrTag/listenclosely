#include "VoiceDynamicsProcessor.h"

#include <algorithm>
#include <cmath>

namespace
{
constexpr float PI_F = 3.14159265358979323846f;
constexpr float SILENCE_DB = -79.0f;

inline float db_to_linear_clamped( float p_db )
{
    if ( p_db <= SILENCE_DB )
    {
        return 0.0f;
    }
    return std::pow( 10.0f, p_db * 0.05f );
}

inline float one_pole_coeff( float p_time_ms, float p_sample_rate )
{
    if ( p_time_ms <= 0.0f || p_sample_rate <= 0.0f )
    {
        return 0.0f;
    }
    return std::exp( -1.0f / ( p_time_ms * 0.001f * p_sample_rate ) );
}
} // namespace

void VoiceDynamicsProcessor::configure( const VoiceDynamicsConfig &p_config )
{
    config = p_config;
    if ( config.sample_rate < 8000.0f )
    {
        config.sample_rate = 48000.0f;
    }
    if ( config.comp_ratio < 1.0f )
    {
        config.comp_ratio = 1.0f;
    }
    if ( config.comp_knee_db < 0.0f )
    {
        config.comp_knee_db = 0.0f;
    }

    const float sr = config.sample_rate;

    // 2nd-order Butterworth HPF coefficients
    if ( config.enable_highpass && config.highpass_hz > 0.0f && config.highpass_hz < sr * 0.45f )
    {
        const double w0 = 2.0 * static_cast<double>( PI_F ) * config.highpass_hz / sr;
        const double cos_w0 = std::cos( w0 );
        const double alpha = std::sin( w0 ) / ( 2.0 * 0.7071067811865475 );
        const double a0 = 1.0 + alpha;
        hp_b0 = static_cast<float>( ( ( 1.0 + cos_w0 ) * 0.5 ) / a0 );
        hp_b1 = static_cast<float>( ( -( 1.0 + cos_w0 ) ) / a0 );
        hp_b2 = static_cast<float>( ( ( 1.0 + cos_w0 ) * 0.5 ) / a0 );
        hp_a1 = static_cast<float>( ( -2.0 * cos_w0 ) / a0 );
        hp_a2 = static_cast<float>( ( 1.0 - alpha ) / a0 );
    }
    else
    {
        hp_b0 = 1.0f;
        hp_b1 = 0.0f;
        hp_b2 = 0.0f;
        hp_a1 = 0.0f;
        hp_a2 = 0.0f;
    }

    gain_smooth_coeff = 1.0f - one_pole_coeff( config.gain_smooth_ms, sr );
    comp_attack_coeff = one_pole_coeff( config.comp_attack_ms, sr );
    comp_release_coeff = one_pole_coeff( config.comp_release_ms, sr );

    ceiling_linear = std::pow( 10.0f, config.ceiling_db * 0.05f );
    lim_release_coeff = one_pole_coeff( config.limiter_release_ms, sr );

    lookahead_len = std::max( 2, static_cast<int>( std::lround( config.limiter_lookahead_ms * 0.001f * sr ) ) );
    // Delay by L-1 so a peak entering at step n exits at step n+L-1, right when all L
    // terms of the boxcar moving average have incorporated that peak's gain reduction.
    delay_len = lookahead_len - 1;

    delay_buf.assign( static_cast<size_t>( delay_len ), 0.0f );
    min_deque.assign( static_cast<size_t>( lookahead_len ), DequeEntry{} );
    ma_buf.assign( static_cast<size_t>( lookahead_len ), 1.0f );

    configured = true;
    reset();
}

void VoiceDynamicsProcessor::reset()
{
    hp_z1 = 0.0f;
    hp_z2 = 0.0f;

    gain_current_linear = gain_target_linear;
    gain_initialized = false;

    comp_gr_db = 0.0f;
    lim_env_gain = 1.0f;

    std::fill( delay_buf.begin(), delay_buf.end(), 0.0f );
    delay_idx = 0;

    deque_head = 0;
    deque_tail = 0;
    deque_size = 0;
    sample_index = 0;

    std::fill( ma_buf.begin(), ma_buf.end(), 1.0f );
    ma_idx = 0;
    ma_sum = static_cast<double>( lookahead_len );
}

void VoiceDynamicsProcessor::set_gain_db( float p_gain_db )
{
    gain_db = p_gain_db;
    gain_target_linear = db_to_linear_clamped( p_gain_db );
    if ( !gain_initialized )
    {
        gain_current_linear = gain_target_linear;
    }
}

void VoiceDynamicsProcessor::process( float *p_samples, int p_count )
{
    if ( !configured || p_samples == nullptr || p_count <= 0 )
    {
        return;
    }
    gain_initialized = true;

    const bool do_hp = config.enable_highpass;
    const float thresh = config.comp_threshold_db;
    const float knee = config.comp_knee_db;
    const float half_knee = 0.5f * knee;
    const float slope = ( 1.0f / config.comp_ratio ) - 1.0f;
    const float inv_2_knee = ( knee > 0.0f ) ? ( 1.0f / ( 2.0f * knee ) ) : 0.0f;
    const float inv_lookahead = 1.0f / static_cast<float>( lookahead_len );
    const int L = lookahead_len;
    const int D = delay_len;

    for ( int i = 0; i < p_count; ++i )
    {
        float x = p_samples[i];

        // 1. Optional high-pass filter
        if ( do_hp )
        {
            const float y = hp_b0 * x + hp_z1;
            hp_z1 = hp_b1 * x - hp_a1 * y + hp_z2;
            hp_z2 = hp_b2 * x - hp_a2 * y;
            x = y;
        }

        // 2. Smoothed input gain
        gain_current_linear += gain_smooth_coeff * ( gain_target_linear - gain_current_linear );
        x *= gain_current_linear;

        // 3. Soft-knee compressor
        const float abs_in = std::abs( x );
        float target_gr_db = 0.0f;
        if ( abs_in > 1e-9f )
        {
            const float level_db = 20.0f * std::log10( abs_in );
            const float over = level_db - thresh;
            if ( over > -half_knee )
            {
                if ( over >= half_knee || knee <= 0.0f )
                {
                    target_gr_db = slope * over;
                }
                else
                {
                    const float delta = over + half_knee;
                    target_gr_db = slope * delta * delta * inv_2_knee;
                }
            }
        }

        const float comp_coeff = ( target_gr_db < comp_gr_db ) ? comp_attack_coeff : comp_release_coeff;
        comp_gr_db = target_gr_db + comp_coeff * ( comp_gr_db - target_gr_db );
        if ( comp_gr_db < -1e-4f )
        {
            x *= std::pow( 10.0f, comp_gr_db * 0.05f );
        }

        // 4. Lookahead brickwall limiter
        const float abs_post = std::abs( x );
        const float raw_gain = ( abs_post > ceiling_linear ) ? ( ceiling_linear / abs_post ) : 1.0f;

        // Evict expired entries first so the ring never overflows capacity L.
        while ( deque_size > 0 && sample_index >= min_deque[static_cast<size_t>( deque_head )].index + static_cast<uint64_t>( L ) )
        {
            deque_head++;
            if ( deque_head >= L )
            {
                deque_head = 0;
            }
            deque_size--;
        }

        // Maintain monotonic deque of minimum gain over the last L samples.
        while ( deque_size > 0 )
        {
            int back_pos = deque_tail - 1;
            if ( back_pos < 0 )
            {
                back_pos += L;
            }
            if ( min_deque[static_cast<size_t>( back_pos )].gain >= raw_gain )
            {
                deque_tail = back_pos;
                deque_size--;
            }
            else
            {
                break;
            }
        }
        min_deque[static_cast<size_t>( deque_tail )] = DequeEntry{ sample_index, raw_gain };
        deque_tail++;
        if ( deque_tail >= L )
        {
            deque_tail = 0;
        }
        deque_size++;
        sample_index++;

        const float window_min_gain = min_deque[static_cast<size_t>( deque_head )].gain;

        // Instant drop into the boxcar filter, smooth exponential release
        if ( window_min_gain < lim_env_gain )
        {
            lim_env_gain = window_min_gain;
        }
        else
        {
            lim_env_gain = window_min_gain + lim_release_coeff * ( lim_env_gain - window_min_gain );
        }

        // Boxcar average over L samples turns the drop into a smooth attack ramp
        ma_sum -= static_cast<double>( ma_buf[static_cast<size_t>( ma_idx )] );
        ma_buf[static_cast<size_t>( ma_idx )] = lim_env_gain;
        ma_sum += static_cast<double>( lim_env_gain );
        ma_idx++;
        if ( ma_idx >= L )
        {
            ma_idx = 0;
            double recomputed = 0.0;
            for ( int k = 0; k < L; ++k )
            {
                recomputed += static_cast<double>( ma_buf[static_cast<size_t>( k )] );
            }
            ma_sum = recomputed;
        }

        const float smooth_gain = static_cast<float>( ma_sum ) * inv_lookahead;

        const float delayed = delay_buf[static_cast<size_t>( delay_idx )];
        delay_buf[static_cast<size_t>( delay_idx )] = x;
        delay_idx++;
        if ( delay_idx >= D )
        {
            delay_idx = 0;
        }

        float out = delayed * smooth_gain;
        if ( out > ceiling_linear )
        {
            out = ceiling_linear;
        }
        else if ( out < -ceiling_linear )
        {
            out = -ceiling_linear;
        }
        p_samples[i] = out;
    }

    // Flush denormals at block end
    if ( std::abs( hp_z1 ) < 1e-18f )
    {
        hp_z1 = 0.0f;
    }
    if ( std::abs( hp_z2 ) < 1e-18f )
    {
        hp_z2 = 0.0f;
    }
    if ( std::abs( comp_gr_db ) < 1e-6f )
    {
        comp_gr_db = 0.0f;
    }
}
