#ifndef VOIPCONNECTION_H
#define VOIPCONNECTION_H

#include "godot_cpp/classes/audio_stream_generator_playback.hpp"
#include "godot_cpp/classes/node.hpp"
#include "godot_cpp/classes/thread.hpp"
#include "godot_cpp/templates/local_vector.hpp"

#include <godot_cpp/classes/audio_stream_player.hpp>
#include <godot_cpp/classes/audio_stream_player2d.hpp>
#include <godot_cpp/classes/audio_stream_player3d.hpp>
#include <godot_cpp/classes/multiplayer_peer.hpp>

#include <memory>
#include <shared_mutex>
#include <unordered_map>

#include "AudioStreamVoip.h"
#include "VoiceDynamicsProcessor.h"
#include <rnnoise.h>

struct OpusEncoder;
struct OpusDecoder;
namespace oboe
{
    namespace resampler
    {
        class MultiChannelResampler;
    }
}


class VoIPConnection : public godot::Node
{
    GDCLASS( VoIPConnection, godot::Node )

protected:
    static void _bind_methods();

    // NOTE: opus has pretty strict requirements for the mix rate:
    // 48000 or 24000 or 16000 or 12000 or 8000
    int mix_rate = 24000;
    int godot_mix_rate = 48000;
    // Receiving side only: playback ring capacity, de-jitter urgency threshold and
    // the late-packet drop window all derive from it.
    float buffer_length = 0.07f;
    int audio_package_duration_ms = 20;

    // Local self-monitor ("I hear myself") playbacks bypass opus and the network, so
    // they get their own, tighter budget. Capacity is burst headroom and must stay
    // comfortably above the target the ring is trimmed back to.
    float local_monitor_buffer_length = 0.03f;
    float local_monitor_target_latency_ms = 25.0f;
    // How often the mic is drained and pushed to the local monitor; the network packet
    // stays audio_package_duration_ms. 10 ms is exactly one rnnoise frame at 48 kHz.
    int capture_chunk_duration_ms = 10;

    int local_monitor_target_frames() const {
        return (int)( local_monitor_target_latency_ms * godot_mix_rate / 1000.0f );
    }

    struct PlaybackData
    {
        godot::Ref<AudioStreamVoipPlayback> playback;
        uint64_t owner;
        bool has_to_use_fill_with_zero = true;
    };

    struct VoIPReceivingPeer
    {
        int64_t peer_id;

        uint8_t expected_packet_number = 0;
        uint8_t skipped_packets = 0;
        bool received_first_packet = false;
        bool peer_is_muted = false;
        int muted_fade_frames = 0;
        bool in_silence = false;
        int silence_fade_frames = 0;
        bool has_seen_talkspurt = false;
        uint8_t last_talkspurt_id = 0;
        bool has_silenced_talkspurt = false;
        uint8_t silenced_talkspurt_id = 0;
        godot::Vector<godot::PackedByteArray> queued_packets;
        godot::Vector<uint64_t> queued_packets_received_times;

        OpusDecoder *opus_decoder = nullptr;
        oboe::resampler::MultiChannelResampler * _resampler = nullptr;
        uint64_t stream_has_packets_until;

        // there can be multiple audiostream players per peer, so these are vectors:
        godot::Vector<PlaybackData> playbacks;

        std::shared_ptr<VoiceDynamicsProcessor> dynamics;
        float volume_db = 0.0f;
    };
    godot::Vector<VoIPReceivingPeer> receiving_peers;
    std::unordered_map<int64_t, float> peer_volumes_db;
    std::shared_mutex receiving_peers_mutex;
    // this mutex protects changing the audio_stream vectors of all the receiving peers
    // since they won't be changed that often anyways.
    std::shared_mutex receiving_audio_stream_vectors_mutex;
    int64_t get_next_peer_id(int64_t current_peer_id, int* check_index) const
    {
        if (current_peer_id <= 0)
        {
            // first call in the loop, return the first peer_id
            if (receiving_peers.is_empty()) return -1;
            *check_index = 0;
            return receiving_peers[0].peer_id;
        }
        for (int i = 0; i < receiving_peers.size(); i++)
        {
            if (receiving_peers[i].peer_id == current_peer_id)
            {
                if (i == receiving_peers.size()-1)
                {
                    // the current peer was the last one
                    *check_index = -1;
                    return -1;
                }
                *check_index = i + 1;
                return receiving_peers[i + 1].peer_id;
            }
        }
        if (*check_index != -1)
        {
            // the current peer probably has been removed! try to get the original next
            // peer with the check index:
            if (*check_index < receiving_peers.size())
                return receiving_peers[*check_index].peer_id;
        }
        *check_index = -1;
        return -1;
    }
    VoIPReceivingPeer *get_receiving_peer_or_null( int64_t peer_id )
    {
        if (peer_id <= 0) return nullptr;
        for ( int i = 0; i < receiving_peers.size(); ++i )
        {
            if ( receiving_peers[i].peer_id == peer_id )
                return &receiving_peers.write[i];
        }
        return nullptr;
    }

    struct VoIPSendingPeer
    {
        int64_t peer_id;

        oboe::resampler::MultiChannelResampler * _denoiser_resampler = nullptr;
        DenoiseState *_denoiser = nullptr;
        oboe::resampler::MultiChannelResampler * _opus_resampler = nullptr;
        // 48 kHz denoiser output -> godot_mix_rate. Null when the two match.
        oboe::resampler::MultiChannelResampler * _local_monitor_resampler = nullptr;
        OpusEncoder *_opus_encoder = nullptr;
        // even when sending, there still can be audiostream players (walkie talkie, intercom...)
        godot::Vector<PlaybackData> playbacks;
        VoiceDynamicsProcessor dynamics;
    };
    VoIPSendingPeer sending_peer;
    std::shared_mutex sending_audio_stream_vectors_mutex;

    void capture_encode_send_thread_loop();
    void receive_decode_thread_loop();

    godot::Ref<godot::Thread> capture_encode_send_thread;
    godot::Ref<godot::Thread> receive_decode_thread;
    std::atomic_bool close_threads = false;
    std::atomic<int> sending_bandwidth = 0;
    std::atomic<int> receiving_bandwidth = 0;
    std::atomic<int> send_thread_iteration_duration = 0;
    std::atomic<int> receive_thread_iteration_duration = 0;
    std::atomic<float> microphone_loudness_db = 0.0f;
    std::atomic<float> microphone_peak_db = 0.0f;
    std::atomic<float> microphone_gain = 1.0f;
    std::atomic<float> send_thread_percentage_busy = 0.0f;
    std::atomic<float> receive_thread_percentage_busy = 0.0f;
    std::atomic_bool muted = false;
    std::atomic<bool> vad_enabled = true;
    std::atomic<float> vad_threshold = 0.5f;
    std::atomic<int> vad_hangover_ms = 300;
    std::atomic<float> vad_rms_threshold_db = -55.0f;
    std::atomic<bool> sending_in_talkspurt = false;

    godot::Ref<godot::MultiplayerPeer> multiplayer_peer;
    std::mutex multiplayer_peer_mutex;
    void peer_connected( int64_t peer_id );
    void peer_disconnected( int64_t peer_id );
public:
    void _exit_tree() override;
    void initialize( godot::Ref<godot::MultiplayerPeer> multiplayer_peer );

    float get_buffer_length() const { return buffer_length; }
    void set_buffer_length( float p_buffer_length ) { buffer_length = p_buffer_length; }

    int get_audio_package_duration_ms() const { return audio_package_duration_ms; }
    void set_audio_package_duration_ms(int duration) { audio_package_duration_ms = duration; }

    float get_local_monitor_buffer_length() const { return local_monitor_buffer_length; }
    void set_local_monitor_buffer_length( float p_length ) { local_monitor_buffer_length = p_length; }
    float get_local_monitor_target_latency_ms() const { return local_monitor_target_latency_ms; }
    void set_local_monitor_target_latency_ms( float p_ms ) { local_monitor_target_latency_ms = p_ms; }
    int get_capture_chunk_duration_ms() const { return capture_chunk_duration_ms; }
    void set_capture_chunk_duration_ms( int p_ms ) { capture_chunk_duration_ms = p_ms; }

    // Max occupancy across the local self-monitor playbacks. Careful with more than
    // one: a playback nothing consumes sits at full capacity and dominates the max.
    int get_local_monitor_latency_frames();
    float get_local_monitor_latency_ms();
    int get_local_monitor_playback_count();
    // Per-playback occupancy in ms, in registration order.
    godot::PackedFloat32Array get_local_monitor_latencies_ms();

    float get_microphone_loudness_db() const { return microphone_loudness_db.load(); }
    void set_microphone_loudness_db(float value) { microphone_loudness_db.store(value); }
    float get_microphone_peak_db() const { return microphone_peak_db.load(); }
    void set_microphone_peak_db(float value) { microphone_peak_db.store(value); }
    float get_microphone_gain() const { return microphone_gain.load(); }
    void set_microphone_gain(float value) { microphone_gain.store(value); }

    void set_muted( bool p_muted );
    bool is_muted() const { return muted.load(); }
    bool is_peer_muted( int64_t peer_id );

    bool get_vad_enabled() const { return vad_enabled.load(); }
    void set_vad_enabled( bool p_enabled ) { vad_enabled.store( p_enabled ); }
    float get_vad_threshold() const { return vad_threshold.load(); }
    void set_vad_threshold( float p_threshold ) { vad_threshold.store( p_threshold ); }
    int get_vad_hangover_ms() const { return vad_hangover_ms.load(); }
    void set_vad_hangover_ms( int p_ms ) { vad_hangover_ms.store( godot::MAX( 0, p_ms ) ); }
    float get_vad_rms_threshold_db() const { return vad_rms_threshold_db.load(); }
    void set_vad_rms_threshold_db( float p_db ) { vad_rms_threshold_db.store( p_db ); }

    void set_peer_volume_db( int64_t peer_id, float volume_db );
    float get_peer_volume_db( int64_t peer_id );
    void set_peer_volume( int64_t peer_id, float volume );
    float get_peer_volume( int64_t peer_id );

    void lock_multiplayer_peer() { multiplayer_peer_mutex.lock(); }
    void unlock_multiplayer_peer() { multiplayer_peer_mutex.unlock(); }

    VoIPReceivingPeer *get_or_create_receiving_peer( int64_t peer_id );
    void play_peer_on_audio_stream_player(
        int64_t peer_id, godot::AudioStreamPlayer* audio_stream_player );
    void play_peer_on_audio_stream_player_2d(
        int64_t peer_id, godot::AudioStreamPlayer2D* audio_stream_player );
    void play_peer_on_audio_stream_player_3d( int64_t peer_id,
                                              godot::AudioStreamPlayer3D *audio_stream_player );
    godot::Ref<godot::AudioStreamPlayback> play_peer_on( int64_t peer_id, godot::Node* node );

    void stop_peer_on_audio_stream_player(godot::Object* audio_stream_player);
    void stop_all_audio_stream_players_for_peer(int64_t peer_id);

    int get_number_of_receiving_peers() const { return receiving_peers.size(); }
    godot::String get_receiving_peer_debug_string(int peer_index );
    godot::String get_sending_debug_string();
    int get_sending_bandwidth() const { return sending_bandwidth; }
    int get_receiving_bandwidth() const { return receiving_bandwidth; }
    int get_send_thread_iteration_duration() const { return send_thread_iteration_duration; }
    int get_receive_thread_iteration_duration() const { return receive_thread_iteration_duration; }
    float get_send_thread_percentage_busy() const { return send_thread_percentage_busy.load(); }
    float get_receive_thread_percentage_busy() const { return receive_thread_percentage_busy.load(); }
};



#endif //VOIPCONNECTION_H
