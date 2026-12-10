#include "VoIPConnection.h"

#include "opus.h"
#include "resampler/MultiChannelResampler.h"

#include <godot_cpp/classes/audio_buffer.hpp>
#include <godot_cpp/classes/audio_stream_generator.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/time.hpp>
#include "godot_cpp/classes/audio_server.hpp"
#include "godot_cpp/classes/audio_stream_player.hpp"
#include "godot_cpp/classes/audio_stream_player2d.hpp"
#include "godot_cpp/classes/audio_stream_player3d.hpp"
#include "godot_cpp/classes/multiplayer_api.hpp"
#include "godot_cpp/classes/multiplayer_peer.hpp"
#include "godot_cpp/variant/utility_functions.hpp"
#include "godot_cpp/classes/display_server.hpp"
#include "godot_cpp/variant/callable.hpp"

#include "profiling.h"
#include <thread>

#include "RingBuffer.h"
#include <algorithm>
#include <cmath>

const int VOIP_CHANNEL = 11;
const int VOIP_CONTROL_CHANNEL = 12;
const uint8_t CONTROL_MSG_MUTE = 1;
const uint8_t CONTROL_MSG_UNMUTE = 2;
const uint8_t CONTROL_MSG_SILENCE = 3;
const int AUDIO_PACKET_HEADER_SIZE = 2; // [packet_number, talkspurt_id]

static void ensure_audio_buffer( godot::Ref<godot::AudioBuffer> &p_buf, int p_frames )
{
    if ( p_buf.is_null() )
    {
        p_buf = godot::AudioBuffer::create( p_frames );
    }
    else if ( p_buf->get_frame_count() < p_frames )
    {
        p_buf->resize( p_frames );
    }
}

void VoIPConnection::_bind_methods()
{
    godot::ClassDB::bind_method( godot::D_METHOD( "initialize", "multiplayer_peer" ),
                                 &VoIPConnection::initialize );

    godot::ClassDB::bind_method( godot::D_METHOD( "get_buffer_length" ),
                                 &VoIPConnection::get_buffer_length );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_buffer_length", "buffer_length" ),
                                 &VoIPConnection::set_buffer_length );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "buffer_length"), "set_buffer_length", "get_buffer_length");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_audio_package_duration_ms" ),
                                 &VoIPConnection::get_audio_package_duration_ms );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_audio_package_duration_ms", "audio_package_duration_ms" ),
                                 &VoIPConnection::set_audio_package_duration_ms );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::INT, "audio_package_duration_ms"), "set_audio_package_duration_ms", "get_audio_package_duration_ms");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_local_monitor_buffer_length" ),
                                 &VoIPConnection::get_local_monitor_buffer_length );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_local_monitor_buffer_length", "local_monitor_buffer_length" ),
                                 &VoIPConnection::set_local_monitor_buffer_length );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "local_monitor_buffer_length"),
        "set_local_monitor_buffer_length", "get_local_monitor_buffer_length");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_local_monitor_target_latency_ms" ),
                                 &VoIPConnection::get_local_monitor_target_latency_ms );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_local_monitor_target_latency_ms", "local_monitor_target_latency_ms" ),
                                 &VoIPConnection::set_local_monitor_target_latency_ms );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "local_monitor_target_latency_ms"),
        "set_local_monitor_target_latency_ms", "get_local_monitor_target_latency_ms");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_capture_chunk_duration_ms" ),
                                 &VoIPConnection::get_capture_chunk_duration_ms );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_capture_chunk_duration_ms", "capture_chunk_duration_ms" ),
                                 &VoIPConnection::set_capture_chunk_duration_ms );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::INT, "capture_chunk_duration_ms"),
        "set_capture_chunk_duration_ms", "get_capture_chunk_duration_ms");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_local_monitor_latency_frames" ),
                                 &VoIPConnection::get_local_monitor_latency_frames );
    godot::ClassDB::bind_method( godot::D_METHOD( "get_local_monitor_latency_ms" ),
                                 &VoIPConnection::get_local_monitor_latency_ms );
    godot::ClassDB::bind_method( godot::D_METHOD( "get_local_monitor_playback_count" ),
                                 &VoIPConnection::get_local_monitor_playback_count );
    godot::ClassDB::bind_method( godot::D_METHOD( "get_local_monitor_latencies_ms" ),
                                 &VoIPConnection::get_local_monitor_latencies_ms );

    godot::ClassDB::bind_method( godot::D_METHOD( "get_microphone_loudness_db" ),
                                 &VoIPConnection::get_microphone_loudness_db );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_microphone_loudness_db", "microphone_loudness_db" ),
                                 &VoIPConnection::set_microphone_loudness_db );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "microphone_loudness_db"),
        "set_microphone_loudness_db", "get_microphone_loudness_db");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_microphone_peak_db" ),
                                 &VoIPConnection::get_microphone_peak_db );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_microphone_peak_db", "microphone_peak_db" ),
                                 &VoIPConnection::set_microphone_peak_db );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "microphone_peak_db"),
        "set_microphone_peak_db", "get_microphone_peak_db");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_microphone_gain" ),
                                 &VoIPConnection::get_microphone_gain );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_microphone_gain", "microphone_gain" ),
                                 &VoIPConnection::set_microphone_gain );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "microphone_gain"),
        "set_microphone_gain", "get_microphone_gain");

    godot::ClassDB::bind_method( godot::D_METHOD( "lock_multiplayer_peer" ),
                                 &VoIPConnection::lock_multiplayer_peer );

    godot::ClassDB::bind_method( godot::D_METHOD( "unlock_multiplayer_peer" ),
                                 &VoIPConnection::unlock_multiplayer_peer );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "play_peer_on_audio_stream_player", "peer_id", "audio_stream_player" ),
        &VoIPConnection::play_peer_on_audio_stream_player );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "play_peer_on_audio_stream_player_2d", "peer_id", "audio_stream_player" ),
        &VoIPConnection::play_peer_on_audio_stream_player_2d );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "play_peer_on_audio_stream_player_3d", "peer_id", "audio_stream_player" ),
        &VoIPConnection::play_peer_on_audio_stream_player_3d );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "play_peer_on", "peer_id", "node" ),
        &VoIPConnection::play_peer_on );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "stop_peer_on_audio_stream_player", "audio_stream_player" ),
        &VoIPConnection::stop_peer_on_audio_stream_player );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "stop_all_audio_stream_players_for_peer", "peer_id" ),
        &VoIPConnection::stop_all_audio_stream_players_for_peer );

    godot::ClassDB::bind_method(
        godot::D_METHOD( "set_peer_volume", "peer_id", "volume" ),
        &VoIPConnection::set_peer_volume );
    godot::ClassDB::bind_method(
        godot::D_METHOD( "get_peer_volume", "peer_id" ),
        &VoIPConnection::get_peer_volume );
    godot::ClassDB::bind_method(
        godot::D_METHOD( "set_peer_volume_db", "peer_id", "volume_db" ),
        &VoIPConnection::set_peer_volume_db );
    godot::ClassDB::bind_method(
        godot::D_METHOD( "get_peer_volume_db", "peer_id" ),
        &VoIPConnection::get_peer_volume_db );

    godot::ClassDB::bind_method(godot::D_METHOD("get_number_of_receiving_peers"), &VoIPConnection::get_number_of_receiving_peers);
    godot::ClassDB::bind_method(godot::D_METHOD("get_receiving_peer_debug_string", "peer_index"), &VoIPConnection::get_receiving_peer_debug_string);
    godot::ClassDB::bind_method(godot::D_METHOD("get_sending_debug_string"), &VoIPConnection::get_sending_debug_string);
    godot::ClassDB::bind_method(godot::D_METHOD("get_sending_bandwidth"), &VoIPConnection::get_sending_bandwidth);
    godot::ClassDB::bind_method(godot::D_METHOD("get_receiving_bandwidth"), &VoIPConnection::get_receiving_bandwidth);
    godot::ClassDB::bind_method(godot::D_METHOD("get_receive_thread_iteration_duration"), &VoIPConnection::get_receive_thread_iteration_duration);
    godot::ClassDB::bind_method(godot::D_METHOD("get_send_thread_iteration_duration"), &VoIPConnection::get_send_thread_iteration_duration);
    godot::ClassDB::bind_method(godot::D_METHOD("get_send_thread_percentage_busy"), &VoIPConnection::get_send_thread_percentage_busy);
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "send_thread_percentage_busy"), "", "get_send_thread_percentage_busy");
    godot::ClassDB::bind_method(godot::D_METHOD("get_receive_thread_percentage_busy"), &VoIPConnection::get_receive_thread_percentage_busy);
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "receive_thread_percentage_busy"), "", "get_receive_thread_percentage_busy");

    godot::ClassDB::bind_method( godot::D_METHOD( "capture_encode_send_thread_loop" ),
                                 &VoIPConnection::capture_encode_send_thread_loop );

    godot::ClassDB::bind_method( godot::D_METHOD( "receive_decode_thread_loop" ),
                                 &VoIPConnection::receive_decode_thread_loop );

    godot::ClassDB::bind_method( godot::D_METHOD( "peer_disconnected" ),
                                 &VoIPConnection::peer_disconnected );
    godot::ClassDB::bind_method( godot::D_METHOD( "peer_connected" ),
                                 &VoIPConnection::peer_connected );

    godot::ClassDB::bind_method( godot::D_METHOD( "set_muted", "muted" ),
                                 &VoIPConnection::set_muted );
    godot::ClassDB::bind_method( godot::D_METHOD( "is_muted" ),
                                 &VoIPConnection::is_muted );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::BOOL, "muted"), "set_muted", "is_muted");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_vad_enabled" ),
                                 &VoIPConnection::get_vad_enabled );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_vad_enabled", "vad_enabled" ),
                                 &VoIPConnection::set_vad_enabled );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::BOOL, "vad_enabled"), "set_vad_enabled", "get_vad_enabled");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_vad_threshold" ),
                                 &VoIPConnection::get_vad_threshold );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_vad_threshold", "vad_threshold" ),
                                 &VoIPConnection::set_vad_threshold );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "vad_threshold"), "set_vad_threshold", "get_vad_threshold");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_vad_hangover_ms" ),
                                 &VoIPConnection::get_vad_hangover_ms );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_vad_hangover_ms", "vad_hangover_ms" ),
                                 &VoIPConnection::set_vad_hangover_ms );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::INT, "vad_hangover_ms"), "set_vad_hangover_ms", "get_vad_hangover_ms");

    godot::ClassDB::bind_method( godot::D_METHOD( "get_vad_rms_threshold_db" ),
                                 &VoIPConnection::get_vad_rms_threshold_db );
    godot::ClassDB::bind_method( godot::D_METHOD( "set_vad_rms_threshold_db", "vad_rms_threshold_db" ),
                                 &VoIPConnection::set_vad_rms_threshold_db );
    ADD_PROPERTY(godot::PropertyInfo(godot::Variant::FLOAT, "vad_rms_threshold_db"), "set_vad_rms_threshold_db", "get_vad_rms_threshold_db");

    godot::ClassDB::bind_method( godot::D_METHOD( "is_peer_muted", "peer_id" ),
                                 &VoIPConnection::is_peer_muted );

    ADD_SIGNAL(godot::MethodInfo("peer_muted_changed",
        godot::PropertyInfo(godot::Variant::INT, "peer_id"),
        godot::PropertyInfo(godot::Variant::BOOL, "is_muted")));
}

godot::String VoIPConnection::get_receiving_peer_debug_string( int peer_index )
{
    PROFILE_FUNCTION()
    std::shared_lock receiving_peers_shared_lock(receiving_peers_mutex);
    if (receiving_peers.size() <= peer_index)
    {
        return "No receiving peer data";
    }
    godot::String ret;
    ret += "Is muted: ";
    ret += receiving_peers[peer_index].peer_is_muted ? "true" : "false";
    ret += "\nIn silence: ";
    ret += receiving_peers[peer_index].in_silence ? "true" : "false";
    ret += "\nVolume: ";
    ret += godot::String::num( receiving_peers[peer_index].volume_db, 1 );
    ret += " dB";
    ret += "\nExpected Packet Number: ";
    ret += godot::String::num( receiving_peers[peer_index].expected_packet_number, 0 );
    ret += "\nSkipped Packets: ";
    ret += godot::String::num( receiving_peers[peer_index].skipped_packets, 0 );
    ret += "\nNum Queued Packets: ";
    ret += godot::String::num( receiving_peers[peer_index].queued_packets.size(), 0 );
    ret += "\nNum Audio Stream Playbacks: ";
    ret += godot::String::num( receiving_peers[peer_index].playbacks.size(), 0 );

    int i = 0;
    for (const auto& playback_data : receiving_peers[peer_index].playbacks)
    {
        ret += "\n  Playback ";
        ret += godot::String::num( i++, 0 );
        if (!playback_data.playback.is_valid())
        {
            ret += ": Invalid Audio Stream Playback!";
        }
        else
        {
            ret += godot::vformat( ": available frames: %d", playback_data.playback->get_available_buffer_size());
        }
        ret += godot::vformat( ": fill with zero: %s", playback_data.playback->get_fill_with_zero() ? "yes" : "no");
    }
    return ret;
}

godot::String VoIPConnection::get_sending_debug_string()
{
    PROFILE_FUNCTION()
    std::shared_lock sending_peer_shared_lock(sending_audio_stream_vectors_mutex);
    // this is a debug function, no need to make it highly performant...
    godot::String ret;
    ret += "Is muted: ";
    ret += muted.load() ? "true" : "false";
    ret += "\nVAD enabled: ";
    ret += vad_enabled.load() ? "true" : "false";
    ret += " (talking: ";
    ret += sending_in_talkspurt.load() ? "true" : "false";
    ret += ")";
    ret += "\nRates (input/output/opus): ";
    ret += godot::String::num(godot::AudioServer::get_singleton()->get_input_mix_rate(), 0);
    ret += " / ";
    ret += godot::String::num(godot_mix_rate, 0);
    ret += " / ";
    ret += godot::String::num(mix_rate, 0);
    ret += "\nInput frames available: ";
    ret += godot::String::num(godot::AudioServer::get_singleton()->get_input_frames_available());
    ret += "\nInput buffer length frames: ";
    ret += godot::String::num(godot::AudioServer::get_singleton()->get_input_buffer_length_frames());
    ret += "\nNum local audiostream playbacks: ";
    ret += godot::String::num( sending_peer.playbacks.size(), 0);
    int i = 0;
    for (const auto& playback_data : sending_peer.playbacks)
    {
        ret += "\n  Playback ";
        ret += godot::String::num( i++, 0 );
        if (!playback_data.playback.is_valid())
        {
            ret += ": Invalid Audio Stream Playback!";
        }
        else
        {
            int occupancy = playback_data.playback->get_available_buffer_size();
            ret += godot::vformat( ": latency: %d frames / %.1f ms (target %d, trimmed %d, hard trims %d)",
                occupancy,
                occupancy * 1000.0f / godot_mix_rate,
                playback_data.playback->get_target_latency_frames(),
                playback_data.playback->get_num_catch_up_frames(),
                playback_data.playback->get_num_hard_trims() );
        }
        ret += godot::vformat( ": fill with zero: %s", playback_data.playback->get_fill_with_zero() ? "yes" : "no");
    }
    return ret;
}

int VoIPConnection::get_local_monitor_latency_frames()
{
    std::shared_lock sending_peer_shared_lock(sending_audio_stream_vectors_mutex);
    int worst = 0;
    for (const auto &playback_data : sending_peer.playbacks)
    {
        if (playback_data.playback.is_valid())
            worst = godot::MAX( worst, playback_data.playback->get_available_buffer_size() );
    }
    return worst;
}

float VoIPConnection::get_local_monitor_latency_ms()
{
    return get_local_monitor_latency_frames() * 1000.0f / (float)godot_mix_rate;
}

int VoIPConnection::get_local_monitor_playback_count()
{
    std::shared_lock sending_peer_shared_lock(sending_audio_stream_vectors_mutex);
    return sending_peer.playbacks.size();
}

godot::PackedFloat32Array VoIPConnection::get_local_monitor_latencies_ms()
{
    std::shared_lock sending_peer_shared_lock(sending_audio_stream_vectors_mutex);
    godot::PackedFloat32Array result;
    for (const auto &playback_data : sending_peer.playbacks)
    {
        if (playback_data.playback.is_valid())
            result.push_back( playback_data.playback->get_available_buffer_size() * 1000.0f / (float)godot_mix_rate );
        else
            result.push_back( 0.0f );
    }
    return result;
}

void VoIPConnection::set_muted( bool p_muted )
{
    bool was_muted = muted.exchange( p_muted );
    if ( was_muted != p_muted && multiplayer_peer.is_valid() )
    {
        godot::PackedByteArray control_packet;
        control_packet.resize( 1 );
        control_packet[0] = p_muted ? CONTROL_MSG_MUTE : CONTROL_MSG_UNMUTE;
        std::lock_guard multiplayer_peer_lock( multiplayer_peer_mutex );
        multiplayer_peer->set_target_peer( 0 );
        multiplayer_peer->set_transfer_channel( VOIP_CONTROL_CHANNEL );
        multiplayer_peer->set_transfer_mode( godot::MultiplayerPeer::TRANSFER_MODE_RELIABLE );
        multiplayer_peer->put_packet( control_packet );
    }
    // the sending audiostreams won't get their buffers filled, when we are muted, so they have
    // to produce silence when asked for audio data!
    const bool gated = p_muted || ( vad_enabled.load() && !sending_in_talkspurt.load() );
    std::shared_lock sending_lock( sending_audio_stream_vectors_mutex );
    for (auto& playback_data : sending_peer.playbacks)
    {
        playback_data.playback->set_fill_with_zero( gated || playback_data.has_to_use_fill_with_zero );
    }
}

bool VoIPConnection::is_peer_muted( int64_t peer_id )
{
    std::shared_lock lock( receiving_peers_mutex );
    VoIPReceivingPeer *peer = get_receiving_peer_or_null( peer_id );
    if ( peer != nullptr )
        return peer->peer_is_muted;
    return false;
}

void VoIPConnection::set_peer_volume_db( int64_t peer_id, float volume_db )
{
    std::unique_lock lock( receiving_peers_mutex );
    peer_volumes_db[peer_id] = volume_db;
    VoIPReceivingPeer *receiving_peer = get_receiving_peer_or_null( peer_id );
    if ( receiving_peer != nullptr )
    {
        receiving_peer->volume_db = volume_db;
    }
}

float VoIPConnection::get_peer_volume_db( int64_t peer_id )
{
    std::shared_lock lock( receiving_peers_mutex );
    auto it = peer_volumes_db.find( peer_id );
    if ( it != peer_volumes_db.end() )
    {
        return it->second;
    }
    return 0.0f;
}

void VoIPConnection::set_peer_volume( int64_t peer_id, float volume )
{
    float volume_db = -80.0f;
    if ( volume > 0.0001f )
    {
        volume_db = 20.0f * std::log10( volume );
    }
    set_peer_volume_db( peer_id, volume_db );
}

float VoIPConnection::get_peer_volume( int64_t peer_id )
{
    float volume_db = get_peer_volume_db( peer_id );
    if ( volume_db <= -79.0f )
    {
        return 0.0f;
    }
    return std::pow( 10.0f, volume_db / 20.0f );
}

void VoIPConnection::capture_encode_send_thread_loop()
{
    PROFILING_THREAD( "capture_encode_send_thread" );
    godot::PackedInt32Array sent_bytes;
    godot::PackedInt64Array sent_bytes_times;

    godot::PackedFloat32Array float32_buffer;
    godot::PackedByteArray byte_buffer;
    godot::PackedFloat32Array denoise_input_buffer;
    godot::PackedFloat32Array denoise_output_buffer;
    const int RNNOISE_FRAME_SIZE = 480;
    // The mic is drained every capture_chunk_duration_ms but only encoded and sent
    // once a full audio_package_duration_ms has accumulated. Feeding the opus
    // resampler a whole packet at a time also keeps its output an exact opus frame
    // size, which it would not be in smaller pieces.
    //
    // MIND THE SAMPLE RATES — four of them, and they need not agree:
    //   input_mix_rate   the mic device; what get_input_frames() returns
    //   48 kHz           what rnnoise requires, so everything past the denoiser
    //   godot_mix_rate   the output device; what the local monitor is drained at
    //   mix_rate         opus, for the network packets
    // So the capture chunk is in input frames while encode_pending (and therefore
    // packet_frames) is in 48 kHz samples. Getting this wrong hands opus an invalid
    // frame size on every packet.
    const int DENOISER_MIX_RATE = 48000;
    const int packet_frames = audio_package_duration_ms * DENOISER_MIX_RATE / 1000;
    // The input rate is not necessarily known yet when initialize() runs, so the
    // denoiser resampler is built here lazily and rebuilt on a device switch.
    int input_mix_rate = 0;
    int capture_chunk_frames = 0;
    std::vector<float> encode_pending;
    godot::Ref<godot::AudioBuffer> capture_buffer = godot::AudioBuffer::create( 4096 );
    std::vector<godot::AudioFrame> local_monitor_frames_buf;
    uint64_t next_overflow_log_ms = 0;
    uint32_t suppressed_overflow_logs = 0;
    uint8_t packet_number = 0;
    uint8_t talkspurt_id = 0;
    bool in_talkspurt = false;
    int hangover_packets_left = 0;
    float max_vad_in_packet = 0.0f;
    float max_rms_db_in_packet = -120.0f;
    int64_t duration_us = 0;
    int64_t total_duration_us = 0;
    auto duration_measurement_start_time = godot::Time::get_singleton()->get_ticks_msec();

    const auto active_wait_time = std::chrono::milliseconds( 4 );
    const auto muted_wait_time = std::chrono::milliseconds( 10 );
    using clock = std::chrono::steady_clock;

    auto set_local_monitor_fill_with_zero = [this]( bool p_silence ) {
        std::shared_lock sending_lock( sending_audio_stream_vectors_mutex );
        for ( auto &playback_data : sending_peer.playbacks )
        {
            playback_data.playback->set_fill_with_zero( p_silence || playback_data.has_to_use_fill_with_zero );
        }
    };

    auto start_talkspurt = [&]() {
        in_talkspurt = true;
        sending_in_talkspurt.store( true );
        talkspurt_id++;
        packet_number = 0;
        if ( sending_peer._opus_encoder != nullptr )
        {
            opus_encoder_ctl( sending_peer._opus_encoder, OPUS_RESET_STATE );
        }
        set_local_monitor_fill_with_zero( false );
    };

    while (!close_threads.load( ))
    {
        auto start = clock::now();

        const bool is_muted_now = muted.load();
        PROFILING_PLOT_NUMBER( "input_frames_available", (int64_t)godot::AudioServer::get_singleton()->get_input_frames_available() );

        {
            int current_input_rate = (int)godot::AudioServer::get_singleton()->get_input_mix_rate();
            if ( current_input_rate <= 0 )
                current_input_rate = godot_mix_rate;
            if ( current_input_rate != input_mix_rate )
            {
                input_mix_rate = current_input_rate;
                capture_chunk_frames = godot::CLAMP( capture_chunk_duration_ms * input_mix_rate / 1000,
                    1, audio_package_duration_ms * input_mix_rate / 1000 );

                delete sending_peer._denoiser_resampler;
                sending_peer._denoiser_resampler = nullptr;
                if ( input_mix_rate != DENOISER_MIX_RATE )
                {
                    // rnnoise only accepts 48 kHz
                    sending_peer._denoiser_resampler = oboe::resampler::MultiChannelResampler::make(
                        1, input_mix_rate, DENOISER_MIX_RATE,
                        oboe::resampler::MultiChannelResampler::Quality::High );
                }
                denoise_input_buffer.resize( 0 );
                encode_pending.clear();
                godot::UtilityFunctions::print_verbose(
                    "VoIPConnection capture configured: input rate ", input_mix_rate,
                    ", output rate ", godot_mix_rate,
                    ", opus rate ", mix_rate,
                    ", capture chunk ", capture_chunk_frames, " frames",
                    ", packet ", packet_frames, " frames @48kHz" );
            }
        }

        if ( is_muted_now )
        {
            if ( in_talkspurt )
            {
                in_talkspurt = false;
                sending_in_talkspurt.store( false );
                hangover_packets_left = 0;
            }
            max_vad_in_packet = 0.0f;
            max_rms_db_in_packet = -120.0f;
            denoise_input_buffer.resize( 0 );
            encode_pending.clear();
            microphone_loudness_db.store( -120.0f );
            microphone_peak_db.store( -120.0f );

            // Drain and discard captured mic frames without running DSP/Opus while muted.
            auto *audio_server = godot::AudioServer::get_singleton();
            int available = audio_server->get_input_frames_available();
            while ( !close_threads.load() && available > 0 )
            {
                int to_drain = godot::MIN( available, 4096 );
                ensure_audio_buffer( capture_buffer, to_drain );
                int drained = audio_server->get_input_frames_audio_buffer( capture_buffer, to_drain );
                if ( drained <= 0 )
                {
                    break;
                }
                available = audio_server->get_input_frames_available();
            }
        }
        else
        {
            // capture from the microphone
            while (!close_threads.load( ) && !muted.load() && godot::AudioServer::get_singleton()->get_input_frames_available() >= capture_chunk_frames )
            {
                PROFILE_FUNCTION_NAMED( "process_one_capture_chunk" );
                ensure_audio_buffer( capture_buffer, capture_chunk_frames );
                int input_sample_count = godot::AudioServer::get_singleton()->get_input_frames_audio_buffer(
                    capture_buffer, capture_chunk_frames );
                if ( input_sample_count <= 0 )
                {
                    continue;
                }
                const godot::AudioFrame *capture_frames =
                    reinterpret_cast<const godot::AudioFrame *>( capture_buffer->get_data_address() );

                int sample_count = 0;
                float chunk_max_vad = 0.0f;
                {
                    PROFILE_FUNCTION_NAMED( "denoising" );

                    // Step 1: Extract mono and resample to 48kHz if needed
                    int prev_denoise_input_size = denoise_input_buffer.size();

                    if ( sending_peer._denoiser_resampler != nullptr )
                    {
                        // Resample input_mix_rate -> 48kHz, appending to denoise_input_buffer
                        // Estimate output size generously
                        int estimated_output = (int)( (double)input_sample_count * 48000.0 / input_mix_rate ) + 16;
                        denoise_input_buffer.resize( prev_denoise_input_size + estimated_output );
                        int inputIndex = 0;
                        int outputIndex = prev_denoise_input_size;
                        int inputSamplesLeft = input_sample_count;
                        while ( inputSamplesLeft > 0 )
                        {
                            if ( sending_peer._denoiser_resampler->isWriteNeeded() )
                            {
                                float mono_sample = capture_frames[inputIndex].left;
                                sending_peer._denoiser_resampler->writeNextFrame( &mono_sample );
                                inputIndex++;
                                inputSamplesLeft--;
                            }
                            else
                            {
                                sending_peer._denoiser_resampler->readNextFrame( &denoise_input_buffer.ptrw()[outputIndex] );
                                outputIndex++;
                            }
                        }
                        denoise_input_buffer.resize( outputIndex );
                    }
                    else
                    {
                        // Already at 48kHz, just extract mono
                        denoise_input_buffer.resize( prev_denoise_input_size + input_sample_count );
                        float *dst = denoise_input_buffer.ptrw() + prev_denoise_input_size;
                        for ( int i = 0; i < input_sample_count; ++i )
                        {
                            dst[i] = capture_frames[i].left;
                        }
                    }

                    // Step 2: Process as many 480-frame chunks as possible through rnnoise
                    int total_samples = denoise_input_buffer.size();
                    int frames_to_process = total_samples / RNNOISE_FRAME_SIZE;
                    int samples_to_process = frames_to_process * RNNOISE_FRAME_SIZE;

                    denoise_output_buffer.resize( samples_to_process );
                    float *in_ptr = denoise_input_buffer.ptrw();
                    float *out_ptr = denoise_output_buffer.ptrw();

                    for ( int f = 0; f < frames_to_process; ++f )
                    {
                        // rnnoise expects samples in [-32768, 32767] range
                        float *frame_in = in_ptr + f * RNNOISE_FRAME_SIZE;
                        float *frame_out = out_ptr + f * RNNOISE_FRAME_SIZE;
                        for ( int s = 0; s < RNNOISE_FRAME_SIZE; ++s )
                        {
                            frame_in[s] *= 32768.0f;
                        }
                        float vad_prob = rnnoise_process_frame( sending_peer._denoiser, frame_out, frame_in );
                        if ( vad_prob > chunk_max_vad )
                        {
                            chunk_max_vad = vad_prob;
                        }
                        for ( int s = 0; s < RNNOISE_FRAME_SIZE; ++s )
                        {
                            frame_out[s] /= 32768.0f;
                        }
                    }

                    // Keep leftover samples for next iteration
                    int leftover = total_samples - samples_to_process;
                    if ( leftover > 0 )
                    {
                        memmove( denoise_input_buffer.ptrw(), in_ptr + samples_to_process, leftover * sizeof( float ) );
                    }
                    denoise_input_buffer.resize( leftover );

                    sample_count = samples_to_process;
                }
                // with bad combinations of sampling rates and audio_package_duration it can happen
                // that we don't have anything to process/send this frame (it will be in the
                // denoise_input_buffer as leftovers)
                if ( sample_count == 0 )
                {
                    continue;
                }

                float chunk_rms_db = -120.0f;
                {
                    {
                        PROFILE_FUNCTION_NAMED( "voice_dynamics_processing" );
                        sending_peer.dynamics.set_gain_db( microphone_gain.load() );
                        sending_peer.dynamics.process( denoise_output_buffer.ptrw(), sample_count );
                    }
                    const float *processed_samples = denoise_output_buffer.ptr();
                    float peak = 0.0f;
                    double sum_sq = 0.0;
                    for ( int i = 0; i < sample_count; ++i )
                    {
                        float sample = processed_samples[i];
                        float abs_sample = std::abs( sample );
                        if ( abs_sample > peak )
                        {
                            peak = abs_sample;
                        }
                        sum_sq += static_cast<double>( sample ) * static_cast<double>( sample );
                    }
                    const float min_db = -120.0f;
                    float rms = std::sqrt( static_cast<float>( sum_sq / sample_count ) );
                    chunk_rms_db = rms > 0.0f ? 20.0f * std::log10( rms ) : min_db;
                    microphone_peak_db.store( peak > 0.0f ? 20.0f * std::log10( peak ) : min_db );
                    microphone_loudness_db.store( chunk_rms_db );
                }

                if ( chunk_max_vad > max_vad_in_packet )
                {
                    max_vad_in_packet = chunk_max_vad;
                }
                if ( chunk_rms_db > max_rms_db_in_packet )
                {
                    max_rms_db_in_packet = chunk_rms_db;
                }

                const bool vad_on = vad_enabled.load();
                const float vad_thresh = vad_threshold.load();
                const float vad_rms_thresh = vad_rms_threshold_db.load();
                const bool chunk_has_speech = !vad_on || ( chunk_max_vad >= vad_thresh ) || ( chunk_rms_db > vad_rms_thresh );
                if ( chunk_has_speech && !in_talkspurt )
                {
                    start_talkspurt();
                }

                const float *send_samples = denoise_output_buffer.ptr();

                if ( in_talkspurt && !muted.load() )
                {
                    bool has_local_playbacks = false;
                    {
                        std::shared_lock sending_lock( sending_audio_stream_vectors_mutex );
                        has_local_playbacks = !sending_peer.playbacks.is_empty();
                    }

                    if ( has_local_playbacks )
                    {
                        // denoise_output_buffer is 48 kHz; local monitor playbacks are drained at
                        // godot_mix_rate, so convert back when they differ.
                        int local_monitor_count = 0;
                        if ( sending_peer._local_monitor_resampler != nullptr )
                        {
                            PROFILE_FUNCTION_NAMED( "local_monitor_resampling" );
                            int estimated_out = (int)( (double)sample_count * godot_mix_rate / DENOISER_MIX_RATE ) + 16;
                            if ( static_cast<int>( local_monitor_frames_buf.size() ) < estimated_out )
                            {
                                local_monitor_frames_buf.resize( static_cast<size_t>( estimated_out ) );
                            }
                            int inputSamplesLeft = sample_count;
                            int inputIndex = 0;
                            int outputIndex = 0;
                            float resampled_sample = 0.0f;
                            while ( inputSamplesLeft > 0 )
                            {
                                if ( sending_peer._local_monitor_resampler->isWriteNeeded() )
                                {
                                    float mono_in = send_samples[inputIndex];
                                    sending_peer._local_monitor_resampler->writeNextFrame( &mono_in );
                                    inputIndex++;
                                    inputSamplesLeft--;
                                }
                                else
                                {
                                    if ( outputIndex >= static_cast<int>( local_monitor_frames_buf.size() ) )
                                    {
                                        local_monitor_frames_buf.resize( static_cast<size_t>( outputIndex + 64 ) );
                                    }
                                    sending_peer._local_monitor_resampler->readNextFrame( &resampled_sample );
                                    local_monitor_frames_buf[static_cast<size_t>( outputIndex )] =
                                        godot::AudioFrame{ resampled_sample, resampled_sample };
                                    outputIndex++;
                                }
                            }
                            local_monitor_count = outputIndex;
                        }
                        else
                        {
                            if ( static_cast<int>( local_monitor_frames_buf.size() ) < sample_count )
                            {
                                local_monitor_frames_buf.resize( static_cast<size_t>( sample_count ) );
                            }
                            for ( int i = 0; i < sample_count; ++i )
                            {
                                local_monitor_frames_buf[static_cast<size_t>( i )] =
                                    godot::AudioFrame{ send_samples[i], send_samples[i] };
                            }
                            local_monitor_count = sample_count;
                        }

                        const godot::AudioFrame *local_monitor_frames = local_monitor_frames_buf.data();

                        std::shared_lock sending_lock(sending_audio_stream_vectors_mutex);
                        PROFILE_FUNCTION_NAMED( "fill_local_audio_buffer" );
                        bool debug_plot = true;
                        for ( auto &playback_data :
                              sending_peer.playbacks )
                        {
                            if (debug_plot)
                            {
                                PROFILING_PLOT_NUMBER( "audio_stream_generator_frames", (int64_t)playback_data.playback->get_free_buffer_size())
                                // can only plot at most one here, since they all land in the same plot!
                                debug_plot = false;
                            }
                            int free_space = playback_data.playback->get_free_buffer_size();
                            if ( free_space >= local_monitor_count )
                            {
                                playback_data.playback->push_frames( local_monitor_frames, local_monitor_count );
                            }
                            else
                            {
                                // before we lose the data, let's push at least partially...
                                playback_data.playback->push_frames( local_monitor_frames, free_space );

                                // A permanently full ring means nobody is draining this playback,
                                // typically a SteamAudioSource on a layer no listener matches.
                                // Harmless, but it happens every chunk, hence the rate limit.
                                suppressed_overflow_logs++;
                                uint64_t now_ms = godot::Time::get_singleton()->get_ticks_msec();
                                if ( now_ms >= next_overflow_log_ms )
                                {
                                    godot::UtilityFunctions::print_verbose(
                                        "VoIPConnection: local monitor ring full, dropping audio (",
                                        suppressed_overflow_logs, " chunk(s) since the last report). ",
                                        "Owner id: ", playback_data.owner,
                                        ", free: ", free_space,
                                        ", needed: ", local_monitor_count,
                                        ". Nothing is consuming this playback." );
                                    suppressed_overflow_logs = 0;
                                    next_overflow_log_ms = now_ms + 5000;
                                }
                            }
                        }
                    }
                }

                // Hold the chunk back until a whole packet has accumulated, in 48 kHz
                // samples (see packet_frames).
                encode_pending.insert( encode_pending.end(), send_samples, send_samples + sample_count );
                if ( static_cast<int>( encode_pending.size() ) < packet_frames )
                    continue;

                const bool packet_has_speech = !vad_on || ( max_vad_in_packet >= vad_thresh ) || ( max_rms_db_in_packet > vad_rms_thresh );
                max_vad_in_packet = 0.0f;
                max_rms_db_in_packet = -120.0f;

                const int hangover_packets = std::max( 1, vad_hangover_ms.load() / std::max( 1, audio_package_duration_ms ) );
                bool should_transmit = false;
                if ( packet_has_speech )
                {
                    if ( !in_talkspurt )
                    {
                        start_talkspurt();
                    }
                    hangover_packets_left = hangover_packets;
                    should_transmit = true;
                }
                else if ( in_talkspurt )
                {
                    if ( hangover_packets_left > 0 )
                    {
                        hangover_packets_left--;
                        should_transmit = true;
                    }
                    else
                    {
                        in_talkspurt = false;
                        sending_in_talkspurt.store( false );
                        set_local_monitor_fill_with_zero( true );
                        if ( multiplayer_peer.is_valid() )
                        {
                            godot::PackedByteArray control_packet;
                            control_packet.resize( 2 );
                            control_packet[0] = CONTROL_MSG_SILENCE;
                            control_packet[1] = talkspurt_id;
                            std::lock_guard multiplayer_peer_lock( multiplayer_peer_mutex );
                            if ( multiplayer_peer->get_connection_status() == godot::MultiplayerPeer::CONNECTION_CONNECTED )
                            {
                                multiplayer_peer->set_target_peer( 0 );
                                multiplayer_peer->set_transfer_channel( VOIP_CONTROL_CHANNEL );
                                multiplayer_peer->set_transfer_mode( godot::MultiplayerPeer::TRANSFER_MODE_RELIABLE );
                                multiplayer_peer->put_packet( control_packet );
                            }
                        }
                    }
                }

                if ( !should_transmit )
                {
                    encode_pending.erase( encode_pending.begin(), encode_pending.begin() + packet_frames );
                    continue;
                }

                // opus needs the samples in a float32 buffer, we just reserve more than enough here
                float32_buffer.resize( packet_frames * 2 );
                int numSamplesInSampleBuffer = 0;
                if ( sending_peer._opus_resampler != nullptr )
                {
                    PROFILE_FUNCTION_NAMED( "resampling" );
                    int inputSamplesLeft = packet_frames;
                    int inputIndex = 0;
                    int outputIndex = 0;
                    while ( inputSamplesLeft > 0 )
                    {
                        if ( sending_peer._opus_resampler->isWriteNeeded() )
                        {
                            float mono_in = encode_pending[inputIndex];
                            sending_peer._opus_resampler->writeNextFrame( &mono_in );
                            inputIndex++;
                            inputSamplesLeft--;
                        }
                        else
                        {
                            sending_peer._opus_resampler->readNextFrame( &float32_buffer[outputIndex] );
                            outputIndex++;
                            numSamplesInSampleBuffer++;
                        }
                    }
                }
                else
                {
                    for ( int i = 0; i < packet_frames; ++i )
                    {
                        float32_buffer[i] = encode_pending[i];
                    }
                    numSamplesInSampleBuffer = packet_frames;
                }
                encode_pending.erase( encode_pending.begin(), encode_pending.begin() + packet_frames );

                // the encoded amount of data should be smaller than unencoded, but we
                // reserve double the amount, just to be safe (it is not much, and it won't
                // be allocated again after the first loop)
                byte_buffer.resize( numSamplesInSampleBuffer * 4 * 2 );
                byte_buffer[0] = packet_number++;
                byte_buffer[1] = talkspurt_id;

                int sizeOfEncodedPackage = 0;
                {
                    PROFILE_FUNCTION_NAMED( "encoding" );
                    sizeOfEncodedPackage = opus_encode_float(
                        sending_peer._opus_encoder, float32_buffer.ptr(), numSamplesInSampleBuffer,
                        byte_buffer.ptrw() + AUDIO_PACKET_HEADER_SIZE,
                        static_cast<int>( byte_buffer.size() - AUDIO_PACKET_HEADER_SIZE ) );
                }
                if ( sizeOfEncodedPackage > 0 )
                {
                    if ( !muted.load() && multiplayer_peer.is_valid() )
                    {
                        std::lock_guard multiplayer_peer_lock(multiplayer_peer_mutex);
                        if ( multiplayer_peer->get_connection_status() == godot::MultiplayerPeer::CONNECTION_CONNECTED )
                        {
                            byte_buffer.resize( sizeOfEncodedPackage + AUDIO_PACKET_HEADER_SIZE );
                            multiplayer_peer->set_target_peer( 0 );
                            multiplayer_peer->set_transfer_channel( VOIP_CHANNEL );
                            multiplayer_peer->set_transfer_mode( godot::MultiplayerPeer::TRANSFER_MODE_UNRELIABLE );
                            multiplayer_peer->put_packet( byte_buffer );
                            sent_bytes.push_back( sizeOfEncodedPackage + AUDIO_PACKET_HEADER_SIZE );
                            sent_bytes_times.push_back( godot::Time::get_singleton()->get_ticks_msec() );
                        }
                    }
                }
                else
                {
                    // Usually a frame size opus rejects: it must be 2.5/5/10/20/40/60 ms
                    // at the encoder's rate.
                    godot::UtilityFunctions::printerr( "VoIPConnection could not "
                                                       "encode captured audio. Opus errorcode: ",
                                                       sizeOfEncodedPackage,
                                                       " samples offered: ", numSamplesInSampleBuffer,
                                                       " (opus rate ", mix_rate,
                                                       ", packet frames ", packet_frames,
                                                       ", capture chunk ", capture_chunk_frames,
                                                       ", input rate ", input_mix_rate,
                                                       ", output rate ", godot_mix_rate, ")" );
                }
            }
        }

        int num_sent_bytes = 0;
        auto now = godot::Time::get_singleton()->get_ticks_msec();
        for ( int i = sent_bytes.size() - 1; i >= 0; --i )
        {
            if (sent_bytes_times[i] + 1000 < now)
            {
                sent_bytes_times.remove_at( i );
                sent_bytes.remove_at( i );
            }
            else
            {
                num_sent_bytes += sent_bytes[i];
            }
        }
        sending_bandwidth = num_sent_bytes;

        auto work_end = clock::now();
        duration_us += std::chrono::duration_cast<std::chrono::microseconds>( work_end - start ).count();
        if (duration_measurement_start_time + 1000 < now)
        {
            send_thread_iteration_duration = static_cast<int>( duration_us / 1000 );
            send_thread_percentage_busy.store( total_duration_us > 0 ? static_cast<float>(duration_us) / static_cast<float>(total_duration_us) : 0.0f );
            duration_us = 0;
            total_duration_us = 0;
            duration_measurement_start_time = now;
        }

        auto target = start + ( is_muted_now ? muted_wait_time : active_wait_time );
        if ( clock::now() < target )
        {
            std::this_thread::sleep_until( target );
        }
        total_duration_us += std::chrono::duration_cast<std::chrono::microseconds>( clock::now() - start ).count();
    }
}

int decode(
    const uint8_t *packet_data,
    int64_t packet_size,
    OpusDecoder *opus_decoder,
    int frame_size,
    oboe::resampler::MultiChannelResampler * resampler,
    godot::PackedFloat32Array& float32_buffer,
    std::vector<float>& mono_out,
    int mix_rate_out,
    int mix_rate_in,
    int decode_fec = 0)
{
    PROFILE_FUNCTION( );
    int numDecodedSamples =
        opus_decode_float( opus_decoder, packet_data, static_cast<int>( packet_size ),
                           float32_buffer.ptrw(), frame_size, decode_fec );
    if ( numDecodedSamples <= 0 )
    {
        godot::UtilityFunctions::printerr(
            "VoIPConnection could not decode received packet. Opus errorcode: ",
            numDecodedSamples );
        return 0;
    }
    if ( resampler != nullptr )
    {
        int estimated_out = (int)( (double)numDecodedSamples * mix_rate_out / ( mix_rate_in > 0 ? mix_rate_in : 48000 ) ) + 32;
        if ( static_cast<int>( mono_out.size() ) < estimated_out )
        {
            mono_out.resize( static_cast<size_t>( estimated_out ) );
        }
        int inputSamplesLeft = numDecodedSamples;
        int inputIndex = 0;
        int outputIndex = 0;
        while ( inputSamplesLeft > 0 )
        {
            if ( resampler->isWriteNeeded() )
            {
                resampler->writeNextFrame( &float32_buffer[inputIndex] );
                inputIndex++;
                inputSamplesLeft--;
            }
            else
            {
                if ( outputIndex >= static_cast<int>( mono_out.size() ) )
                {
                    mono_out.resize( static_cast<size_t>( outputIndex + 64 ) );
                }
                float frame;
                resampler->readNextFrame( &frame );
                mono_out[static_cast<size_t>( outputIndex++ )] = frame;
            }
        }
        return outputIndex;
    }
    else
    {
        if ( static_cast<int>( mono_out.size() ) < numDecodedSamples )
        {
            mono_out.resize( static_cast<size_t>( numDecodedSamples ) );
        }
        for ( int i = 0; i < numDecodedSamples; ++i )
        {
            mono_out[static_cast<size_t>( i )] = float32_buffer[i];
        }
        return numDecodedSamples;
    }
}

void VoIPConnection::receive_decode_thread_loop()
{
    PROFILING_THREAD( "receive_decode_thread" );
    godot::PackedInt32Array recv_bytes;
    godot::PackedInt64Array recv_bytes_times;

    godot::PackedFloat32Array float32_buffer;
    float32_buffer.resize( 2 * audio_package_duration_ms * mix_rate / 1000 );
    std::vector<float> decoded_mono( 4096, 0.0f );
    std::vector<godot::AudioFrame> out_frames_buf( 4096 );

    int64_t duration_us = 0;
    int64_t total_duration_us = 0;
    auto duration_measurement_start_time = godot::Time::get_singleton()->get_ticks_msec();
    const auto wait_time = std::chrono::milliseconds( 4 );
    using clock = std::chrono::steady_clock;
    while (!close_threads.load( ))
    {
        auto start = clock::now();

        // poll the multiplayer_peer
        multiplayer_peer_mutex.lock();
        multiplayer_peer->poll();
        int32_t available_packet_count = multiplayer_peer->get_available_packet_count();
        multiplayer_peer_mutex.unlock();
        // while there are packets, get them
        while ( available_packet_count > 0 )
        {
            PROFILE_FUNCTION_NAMED( "queue_package" );
            multiplayer_peer_mutex.lock();
            int64_t packet_peer = multiplayer_peer->get_packet_peer();
            int32_t packet_channel = multiplayer_peer->get_packet_channel();
            godot::PackedByteArray packet = multiplayer_peer->get_packet();
            available_packet_count = multiplayer_peer->get_available_packet_count();
            multiplayer_peer_mutex.unlock();

            if ( packet_channel == VOIP_CONTROL_CHANNEL && packet.size() >= 1 )
            {
                uint8_t control_msg = packet[0];
                receiving_peers_mutex.lock();
                VoIPReceivingPeer *receiving_peer = get_or_create_receiving_peer( packet_peer );
                if ( receiving_peer != nullptr )
                {
                    if ( control_msg == CONTROL_MSG_MUTE )
                    {
                        receiving_peer->peer_is_muted = true;
                        std::shared_lock receiving_streams_lock(receiving_audio_stream_vectors_mutex);
                        for (auto& playback_data : receiving_peer->playbacks)
                        {
                            // when muting even the playbacks that have fill with zero not set should
                            // switch to fill with zero, so that they continue to produce something.
                            playback_data.playback->set_fill_with_zero( true );
                        }
                        call_deferred( "emit_signal", "peer_muted_changed", packet_peer, true );
                    }
                    else if ( control_msg == CONTROL_MSG_UNMUTE )
                    {
                        receiving_peer->peer_is_muted = false;
                        receiving_peer->muted_fade_frames = 0;
                        receiving_peer->in_silence = false;
                        receiving_peer->silence_fade_frames = 0;
                        receiving_peer->received_first_packet = false;
                        receiving_peer->skipped_packets = 0;
                        receiving_peer->stream_has_packets_until =
                            godot::Time::get_singleton()->get_ticks_msec() + static_cast<uint64_t>( buffer_length * 1000.0f );
                        opus_decoder_ctl(receiving_peer->opus_decoder, OPUS_RESET_STATE);
                        if ( receiving_peer->dynamics )
                        {
                            receiving_peer->dynamics->reset();
                        }
                        std::shared_lock receiving_streams_lock(receiving_audio_stream_vectors_mutex);
                        for (auto& playback_data : receiving_peer->playbacks)
                        {
                            // only the playbacks that can actually cope with non-filled-with-zero
                            // should switch back to not fill with zero when unmuting
                            playback_data.playback->set_fill_with_zero( playback_data.has_to_use_fill_with_zero );
                        }
                        call_deferred( "emit_signal", "peer_muted_changed", packet_peer, false );
                    }
                    else if ( control_msg == CONTROL_MSG_SILENCE && packet.size() >= 2 )
                    {
                        uint8_t msg_talkspurt_id = packet[1];
                        bool stale = receiving_peer->has_seen_talkspurt &&
                                     static_cast<int8_t>( msg_talkspurt_id - receiving_peer->last_talkspurt_id ) < 0;
                        if ( !stale )
                        {
                            receiving_peer->has_seen_talkspurt = true;
                            receiving_peer->last_talkspurt_id = msg_talkspurt_id;
                            receiving_peer->has_silenced_talkspurt = true;
                            receiving_peer->silenced_talkspurt_id = msg_talkspurt_id;
                            receiving_peer->in_silence = true;
                            receiving_peer->silence_fade_frames = 0;
                            receiving_peer->received_first_packet = false;
                            receiving_peer->skipped_packets = 0;
                            for ( int q = receiving_peer->queued_packets.size() - 1; q >= 0; --q )
                            {
                                uint8_t q_ts = receiving_peer->queued_packets[q][1];
                                if ( static_cast<int8_t>( q_ts - msg_talkspurt_id ) <= 0 )
                                {
                                    receiving_peer->queued_packets.remove_at( q );
                                    receiving_peer->queued_packets_received_times.remove_at( q );
                                }
                            }
                            std::shared_lock receiving_streams_lock(receiving_audio_stream_vectors_mutex);
                            for (auto& playback_data : receiving_peer->playbacks)
                            {
                                playback_data.playback->set_fill_with_zero( true );
                            }
                        }
                    }
                }
                receiving_peers_mutex.unlock();
                continue;
            }

            if ( packet.size() <= AUDIO_PACKET_HEADER_SIZE )
            {
                continue;
            }

            // check if we have a receiving_peer for them
            receiving_peers_mutex.lock_shared();
            VoIPReceivingPeer *receiving_peer = get_receiving_peer_or_null( packet_peer );
            if ( receiving_peer != nullptr )
            {
                uint8_t pkt_num = packet[0];
                uint8_t pkt_ts_id = packet[1];
                uint64_t now_ms = godot::Time::get_singleton()->get_ticks_msec();

                bool drop_stale = false;
                if ( receiving_peer->has_silenced_talkspurt &&
                     static_cast<int8_t>( pkt_ts_id - receiving_peer->silenced_talkspurt_id ) <= 0 )
                {
                    drop_stale = true;
                }
                else if ( receiving_peer->has_seen_talkspurt &&
                          static_cast<int8_t>( pkt_ts_id - receiving_peer->last_talkspurt_id ) < 0 )
                {
                    drop_stale = true;
                }

                if ( !drop_stale )
                {
                    bool is_new_talkspurt = !receiving_peer->has_seen_talkspurt ||
                                            pkt_ts_id != receiving_peer->last_talkspurt_id;
                    if ( receiving_peer->in_silence || is_new_talkspurt )
                    {
                        if ( is_new_talkspurt )
                        {
                            receiving_peer->queued_packets.clear();
                            receiving_peer->queued_packets_received_times.clear();
                        }
                        if ( receiving_peer->in_silence || receiving_peer->has_seen_talkspurt )
                        {
                            opus_decoder_ctl( receiving_peer->opus_decoder, OPUS_RESET_STATE );
                            if ( receiving_peer->dynamics )
                            {
                                receiving_peer->dynamics->reset();
                            }
                        }
                        receiving_peer->in_silence = false;
                        receiving_peer->silence_fade_frames = 0;
                        receiving_peer->has_seen_talkspurt = true;
                        receiving_peer->last_talkspurt_id = pkt_ts_id;
                        receiving_peer->expected_packet_number = pkt_num;
                        receiving_peer->received_first_packet = true;
                        receiving_peer->skipped_packets = 0;
                        receiving_peer->stream_has_packets_until =
                            now_ms + static_cast<uint64_t>( buffer_length * 1000.0f );

                        if ( !receiving_peer->peer_is_muted )
                        {
                            std::shared_lock receiving_streams_lock( receiving_audio_stream_vectors_mutex );
                            for ( auto &playback_data : receiving_peer->playbacks )
                            {
                                playback_data.playback->set_fill_with_zero( playback_data.has_to_use_fill_with_zero );
                            }
                        }
                    }

                    // since the packets can arrive in any order, we'll store them in a queue
                    // and process this queue independent of the packet receiving
                    receiving_peer->queued_packets.push_back( packet );
                    receiving_peer->queued_packets_received_times.push_back( now_ms );

                    recv_bytes.push_back( packet.size() );
                    recv_bytes_times.push_back( now_ms );
                }
            }
            receiving_peers_mutex.unlock_shared();
        }

        // the processing of the packets happens independently of receiving
        const uint64_t buffer_urgency_threshold_ms = static_cast<uint64_t>( buffer_length * 1000.0f );
        const int SILENCE_FADE_FRAMES = 2;
        const int MAX_PLC_FRAMES_PER_ITER = 2;
        receiving_peers_mutex.lock_shared();
        int check_index = -1;
        int64_t current_peer_id = get_next_peer_id( -1, &check_index );
        while ( current_peer_id != -1 )
        {
            VoIPReceivingPeer *receiving_peer = get_receiving_peer_or_null( current_peer_id );
            if (receiving_peer == nullptr)
            {
                current_peer_id = get_next_peer_id( current_peer_id, &check_index );
                continue;
            }
            PROFILE_FUNCTION_NAMED( "processing_peer" );
            uint64_t now = godot::Time::get_singleton()->get_ticks_msec();
            {
                // we need to initialize the expected packet number (first packet)
                if ( receiving_peer->peer_is_muted )
                {
                    // set the received_first_packet to false, so the packet number
                    // gets initialized as soon as the peer is not muted anymore.
                    receiving_peer->received_first_packet = false;
                }
                else if ( receiving_peer->in_silence )
                {
                    if ( receiving_peer->silence_fade_frames >= SILENCE_FADE_FRAMES )
                    {
                        receiving_peer->stream_has_packets_until = now;
                        current_peer_id = get_next_peer_id( current_peer_id, &check_index );
                        continue;
                    }
                }
                else if (!receiving_peer->received_first_packet)
                {
                    if (!receiving_peer->queued_packets.is_empty())
                    {
                        receiving_peer->received_first_packet = true;
                        receiving_peer->expected_packet_number = receiving_peer->queued_packets[0][0];
                    }
                    else
                    {
                        // when the decoder hasn't had any packet to process, there is no
                        // sense in feeding it nullptr packets (also: leads to crash!)
                        current_peer_id = get_next_peer_id( current_peer_id, &check_index );
                        continue;
                    }
                }
            }

            // Resync playout deadline if wall clock jumped ahead (e.g. CPU stall).
            if ( now > receiving_peer->stream_has_packets_until + 200 )
            {
                receiving_peer->stream_has_packets_until = now;
            }

            bool processed_packet = true;
            int plc_frames_this_iter = 0;
            while (processed_packet)
            {
                PROFILE_FUNCTION_NAMED( "processing_packet" );
                bool stream_needs_packet_urgently =
                    ( receiving_peer->stream_has_packets_until + buffer_urgency_threshold_ms ) < now;
                int stream_frame_count = 0;
                processed_packet = false;
                if ( !receiving_peer->in_silence && !receiving_peer->peer_is_muted )
                {
                    if ( receiving_peer->skipped_packets > 5 && !receiving_peer->queued_packets.is_empty() )
                    {
                        // we've skipped too many packets already, so we'll reset the expected packet number
                        // so that we can get back into the sequence
                        receiving_peer->skipped_packets = 0;
                        receiving_peer->expected_packet_number = receiving_peer->queued_packets[0][0];
                    }

                    for ( int j = 0; j < receiving_peer->queued_packets.size(); ++j )
                    {
                        if ( receiving_peer->queued_packets[j][0] == receiving_peer->expected_packet_number )
                        {
                            godot::PackedByteArray packet = receiving_peer->queued_packets[j];
                            receiving_peer->queued_packets.remove_at( j );
                            receiving_peer->queued_packets_received_times.remove_at( j );
                            receiving_peer->expected_packet_number++;
                            receiving_peer->skipped_packets = 0;
                            receiving_peer->stream_has_packets_until += audio_package_duration_ms;
                            auto opus_decoder = receiving_peer->opus_decoder;
                            auto resampler = receiving_peer->_resampler;
                            stream_frame_count = decode(
                                packet.ptr() + AUDIO_PACKET_HEADER_SIZE,
                                packet.size() - AUDIO_PACKET_HEADER_SIZE,
                                opus_decoder, audio_package_duration_ms * mix_rate / 1000,
                                resampler, float32_buffer, decoded_mono, godot_mix_rate, mix_rate );
                            processed_packet = true;
                            break;
                        }
                    }
                }
                if (!processed_packet && stream_needs_packet_urgently && plc_frames_this_iter < MAX_PLC_FRAMES_PER_ITER)
                {
                    plc_frames_this_iter++;
                    if ( receiving_peer->peer_is_muted )
                    {
                        const int MUTE_FADE_FRAMES = 3;
                        int silence_frame_count = audio_package_duration_ms * godot_mix_rate / 1000;
                        if (receiving_peer->muted_fade_frames < MUTE_FADE_FRAMES)
                        {
                            // fade out over a few frames using PLC, then switch to silence
                            auto opus_decoder = receiving_peer->opus_decoder;
                            auto resampler = receiving_peer->_resampler;
                            stream_frame_count = decode(nullptr, 0,
                                opus_decoder, audio_package_duration_ms * mix_rate / 1000,
                                resampler, float32_buffer, decoded_mono, godot_mix_rate, mix_rate);
                            receiving_peer->muted_fade_frames++;
                            float gain = 1.0f - static_cast<float>(receiving_peer->muted_fade_frames) / MUTE_FADE_FRAMES;
                            for (int s = 0; s < stream_frame_count; ++s)
                            {
                                decoded_mono[static_cast<size_t>( s )] *= gain;
                            }
                        }
                        else
                        {
                            // fully muted: push silence
                            if ( static_cast<int>( decoded_mono.size() ) < silence_frame_count )
                            {
                                decoded_mono.resize( static_cast<size_t>( silence_frame_count ) );
                            }
                            std::fill( decoded_mono.begin(), decoded_mono.begin() + silence_frame_count, 0.0f );
                            stream_frame_count = silence_frame_count;
                        }
                        receiving_peer->stream_has_packets_until += audio_package_duration_ms;
                        processed_packet = true;
                    }
                    else if ( receiving_peer->in_silence )
                    {
                        if ( receiving_peer->silence_fade_frames < SILENCE_FADE_FRAMES )
                        {
                            auto opus_decoder = receiving_peer->opus_decoder;
                            auto resampler = receiving_peer->_resampler;
                            stream_frame_count = decode(nullptr, 0,
                                opus_decoder, audio_package_duration_ms * mix_rate / 1000,
                                resampler, float32_buffer, decoded_mono, godot_mix_rate, mix_rate);
                            receiving_peer->silence_fade_frames++;
                            float gain = 1.0f - static_cast<float>(receiving_peer->silence_fade_frames) / SILENCE_FADE_FRAMES;
                            for (int s = 0; s < stream_frame_count; ++s)
                            {
                                decoded_mono[static_cast<size_t>( s )] *= gain;
                            }
                            receiving_peer->stream_has_packets_until += audio_package_duration_ms;
                            processed_packet = true;
                        }
                    }
                    else
                    {
                        // Missing packet in active talkspurt: prefer Opus in-band FEC from next packet if queued.
                        uint8_t next_expected = static_cast<uint8_t>( receiving_peer->expected_packet_number + 1 );
                        const uint8_t *fec_data = nullptr;
                        int64_t fec_size = 0;
                        int use_fec = 0;
                        for ( int j = 0; j < receiving_peer->queued_packets.size(); ++j )
                        {
                            if ( receiving_peer->queued_packets[j][0] == next_expected &&
                                 receiving_peer->queued_packets[j].size() > AUDIO_PACKET_HEADER_SIZE )
                            {
                                fec_data = receiving_peer->queued_packets[j].ptr() + AUDIO_PACKET_HEADER_SIZE;
                                fec_size = receiving_peer->queued_packets[j].size() - AUDIO_PACKET_HEADER_SIZE;
                                use_fec = 1;
                                break;
                            }
                        }

                        receiving_peer->expected_packet_number++;
                        receiving_peer->skipped_packets++;
                        godot::UtilityFunctions::print_verbose(
                            "VoIPConnection didn't receive packet in time, skipping one packet.");
                        auto opus_decoder = receiving_peer->opus_decoder;
                        auto resampler = receiving_peer->_resampler;
                        stream_frame_count = decode(fec_data, fec_size,
                            opus_decoder, audio_package_duration_ms * mix_rate / 1000,
                            resampler, float32_buffer, decoded_mono, godot_mix_rate, mix_rate, use_fec);
                        receiving_peer->stream_has_packets_until += audio_package_duration_ms;
                        processed_packet = true;
                    }
                }
                if (processed_packet)
                {
                    if ( !receiving_peer->peer_is_muted && !receiving_peer->in_silence && stream_frame_count > 0 )
                    {
                        if ( receiving_peer->volume_db <= -79.0f )
                        {
                            std::fill( decoded_mono.begin(), decoded_mono.begin() + stream_frame_count, 0.0f );
                        }
                        else if ( receiving_peer->dynamics )
                        {
                            PROFILE_FUNCTION_NAMED( "peer_voice_dynamics" );
                            receiving_peer->dynamics->set_gain_db( receiving_peer->volume_db );
                            receiving_peer->dynamics->process( decoded_mono.data(), stream_frame_count );
                        }
                    }

                    if ( static_cast<int>( out_frames_buf.size() ) < stream_frame_count )
                    {
                        out_frames_buf.resize( static_cast<size_t>( stream_frame_count ) );
                    }
                    for ( int s = 0; s < stream_frame_count; ++s )
                    {
                        const float sample = decoded_mono[static_cast<size_t>( s )];
                        out_frames_buf[static_cast<size_t>( s )] = godot::AudioFrame{ sample, sample };
                    }
                    const godot::AudioFrame *out_frames = out_frames_buf.data();

                    receiving_audio_stream_vectors_mutex.lock_shared();
                    PROFILE_FUNCTION_NAMED( "pushing_to_audio_playbacks" );
                    for ( auto &playback_data : receiving_peer->playbacks )
                    {
                        int free_space = playback_data.playback->get_free_buffer_size();
                        if ( free_space >= stream_frame_count )
                        {
                            playback_data.playback->push_frames( out_frames, stream_frame_count );
                        }
                        else
                        {
                            godot::UtilityFunctions::print_verbose(
                                "VoIPConnection could not push received audio buffer into the "
                                "AudioStreamGeneratorPlayback. Free Space: ",
                                free_space,
                                " needed space: ", stream_frame_count );
                            // before we lose the data, let's push at least partially...
                            playback_data.playback->push_frames( out_frames, free_space );
                        }
                    }
                    receiving_audio_stream_vectors_mutex.unlock_shared();
                }
            }

            now = godot::Time::get_singleton()->get_ticks_msec();
            // skipped packets have to be dropped from the queue
            for ( int j = receiving_peer->queued_packets.size() - 1; j >= 0; --j)
            {
                bool packet_is_old = now > receiving_peer->queued_packets_received_times[j] + buffer_urgency_threshold_ms;
                uint8_t packet_num = receiving_peer->queued_packets[j][0];
                uint8_t behind = static_cast<uint8_t>( receiving_peer->expected_packet_number - packet_num );
                bool packet_is_behind = ( behind > 0 && behind < 128 );
                if ( packet_is_old || packet_is_behind )
                {
                    // we can drop this packet, since it's too old
                    receiving_peer->queued_packets.remove_at( j );
                    receiving_peer->queued_packets_received_times.remove_at( j );
                    godot::UtilityFunctions::print_verbose(
                                "VoIPConnection dropped packet, likely because we had to "
                                "skip it earlier, because it arrived too late.");
                }
            }
            // yield between peers
            receiving_peers_mutex.unlock_shared();
            receiving_peers_mutex.lock_shared();
            current_peer_id = get_next_peer_id( current_peer_id, &check_index );
        }
        receiving_peers_mutex.unlock_shared();

        int num_recv_bytes = 0;
        auto now = godot::Time::get_singleton()->get_ticks_msec();
        for ( int i = recv_bytes.size() - 1; i >= 0; --i )
        {
            if (recv_bytes_times[i] + 1000 < now)
            {
                recv_bytes_times.remove_at( i );
                recv_bytes.remove_at( i );
            }
            else
            {
                num_recv_bytes += recv_bytes[i];
            }
        }
        receiving_bandwidth = num_recv_bytes;

        auto work_end = clock::now();
        duration_us += std::chrono::duration_cast<std::chrono::microseconds>( work_end - start ).count();
        if (duration_measurement_start_time + 1000 < now)
        {
            receive_thread_iteration_duration = static_cast<int>( duration_us / 1000 );
            receive_thread_percentage_busy.store( total_duration_us > 0 ? static_cast<float>(duration_us) / static_cast<float>(total_duration_us) : 0.0f );
            duration_us = 0;
            total_duration_us = 0;
            duration_measurement_start_time = now;
        }

        auto target = start + wait_time;
        if ( clock::now() < target )
        {
            std::this_thread::sleep_until( target );
        }
        total_duration_us += std::chrono::duration_cast<std::chrono::microseconds>( clock::now() - start ).count();
    }
}

void VoIPConnection::_exit_tree()
{
    godot::UtilityFunctions::print_verbose(
        "VoIPConnection exit_tree: cleaning up opus and audiostream" );
    close_threads.store(true);
    if (capture_encode_send_thread.is_valid())
    {
        capture_encode_send_thread->wait_to_finish();
        capture_encode_send_thread.unref();
    }
    if (receive_decode_thread.is_valid())
    {
        receive_decode_thread->wait_to_finish();
        receive_decode_thread.unref();
    }
    if (sending_peer._denoiser != nullptr)
    {
        rnnoise_destroy( sending_peer._denoiser );
    }

    if ( sending_peer._opus_encoder != nullptr )
    {
        opus_encoder_destroy( sending_peer._opus_encoder );
        sending_peer._opus_encoder = nullptr;
    }
    delete sending_peer._opus_resampler;
    sending_peer._opus_resampler = nullptr;
    delete sending_peer._denoiser_resampler;
    sending_peer._denoiser_resampler = nullptr;
    delete sending_peer._local_monitor_resampler;
    sending_peer._local_monitor_resampler = nullptr;
    sending_peer.playbacks.clear();

    for (const auto & receiving_peer : receiving_peers)
    {
        if (receiving_peer.opus_decoder != nullptr)
        {
            opus_decoder_destroy( receiving_peer.opus_decoder );
        }
        delete receiving_peer._resampler;
    }
    receiving_peers.clear();

    // A VoIPConnection that never got as far as initialize() has no peer, which happens whenever
    // a connection attempt is torn down before it completed. Guard the same way set_muted() does.
    if ( multiplayer_peer.is_valid() )
    {
        multiplayer_peer->disconnect( "peer_disconnected", godot::Callable( this, "peer_disconnected" ) );
        multiplayer_peer->disconnect( "peer_connected", godot::Callable( this, "peer_connected" ) );
    }
}

void VoIPConnection::initialize( godot::Ref<godot::MultiplayerPeer> multiplayer_peer_param )
{

    PROFILE_FUNCTION()
    multiplayer_peer = multiplayer_peer_param;
    sending_peer.peer_id = multiplayer_peer->get_unique_id();
    auto audioserver = godot::AudioServer::get_singleton();
    godot_mix_rate = static_cast<int>( audioserver->get_mix_rate() );

    godot::AudioServer::get_singleton()->set_input_device_active( true );

    const int DENOISER_MIX_RATE = 48000;
    // _denoiser_resampler is built by the capture thread instead: it converts the
    // input device's rate, which may not be known yet at this point.
    sending_peer._denoiser = rnnoise_create( nullptr );

    int opus_error = 0;
    sending_peer._opus_encoder =
        opus_encoder_create( mix_rate, 1, OPUS_APPLICATION_VOIP, &opus_error );
    if ( opus_error != OPUS_OK )
    {
        godot::UtilityFunctions::printerr(
            "AudioStreamPlayerVoipExtension could not create Opus Encoder. Error: ", opus_error );
        return;
    }
    opus_encoder_ctl( sending_peer._opus_encoder, OPUS_SET_BITRATE( 24000 ) );
    opus_encoder_ctl( sending_peer._opus_encoder, OPUS_SET_SIGNAL( OPUS_SIGNAL_VOICE ) );
    opus_encoder_ctl( sending_peer._opus_encoder, OPUS_SET_INBAND_FEC( 1 ) );
    opus_encoder_ctl( sending_peer._opus_encoder, OPUS_SET_PACKET_LOSS_PERC( 5 ) );
    opus_encoder_ctl( sending_peer._opus_encoder, OPUS_SET_DTX( 1 ) );

    if ( mix_rate != DENOISER_MIX_RATE )
    {
        sending_peer._opus_resampler = oboe::resampler::MultiChannelResampler::make(
            1, DENOISER_MIX_RATE, mix_rate, oboe::resampler::MultiChannelResampler::Quality::High );
    }
    if ( godot_mix_rate != DENOISER_MIX_RATE )
    {
        // Without this the self-monitor ring is fed at a different rate than it
        // drains and ends up permanently saturated or starved.
        sending_peer._local_monitor_resampler = oboe::resampler::MultiChannelResampler::make(
            1, DENOISER_MIX_RATE, godot_mix_rate, oboe::resampler::MultiChannelResampler::Quality::High );
    }
    VoiceDynamicsConfig send_cfg;
    send_cfg.sample_rate = static_cast<float>( DENOISER_MIX_RATE );
    send_cfg.enable_highpass = true;
    send_cfg.highpass_hz = 80.0f;
    send_cfg.comp_threshold_db = -12.0f;
    send_cfg.comp_ratio = 4.0f;
    send_cfg.comp_knee_db = 8.0f;
    send_cfg.comp_attack_ms = 5.0f;
    send_cfg.comp_release_ms = 100.0f;
    send_cfg.ceiling_db = -2.5f;
    send_cfg.limiter_lookahead_ms = 3.0f;
    send_cfg.limiter_release_ms = 70.0f;
    sending_peer.dynamics.configure( send_cfg );
    sending_peer.dynamics.set_gain_db( microphone_gain.load() );

    // start both threads, as we'll need them for sure!
    capture_encode_send_thread.instantiate();
    capture_encode_send_thread->start( godot::Callable( this, "capture_encode_send_thread_loop" ), godot::Thread::PRIORITY_HIGH );
    receive_decode_thread.instantiate();
    receive_decode_thread->start( godot::Callable( this, "receive_decode_thread_loop" ), godot::Thread::PRIORITY_HIGH );

    multiplayer_peer->connect( "peer_disconnected", godot::Callable( this, "peer_disconnected" ) );
    multiplayer_peer->connect( "peer_connected", godot::Callable( this, "peer_connected" ) );

    godot::UtilityFunctions::print_verbose(
        "VoIPConnection MicCapture and opus encoder initialized successfully. Godot Mix Rate ", godot_mix_rate, " Opus Mix Rate ", mix_rate, " buffer length ", buffer_length );
}

void VoIPConnection::peer_disconnected( int64_t peer_id )
{
    PROFILE_FUNCTION()
    godot::UtilityFunctions::print_verbose( "VoIPConnection peer disconnected: ", peer_id, " removing all VoIP remnants for this peer." );
    stop_all_audio_stream_players_for_peer( peer_id );
    receiving_peers_mutex.lock();
    for ( int i = 0; i < receiving_peers.size(); ++i )
    {
        if (receiving_peers[i].peer_id == peer_id)
        {
            if (receiving_peers[i].opus_decoder) opus_decoder_destroy(receiving_peers[i].opus_decoder);
            delete receiving_peers[i]._resampler;
            receiving_peers.remove_at( i );
            break;
        }
    }
    receiving_peers_mutex.unlock();
}

void VoIPConnection::peer_connected( int64_t peer_id )
{
    PROFILE_FUNCTION()
    godot::UtilityFunctions::print_verbose("VoIPConnection peer connected: ", peer_id, " sending my muted state over.");

    godot::PackedByteArray control_packet;
    control_packet.resize( 1 );
    control_packet[0] = muted.load() ? CONTROL_MSG_MUTE : CONTROL_MSG_UNMUTE;
    multiplayer_peer->set_target_peer( peer_id );
    multiplayer_peer->set_transfer_channel( VOIP_CONTROL_CHANNEL );
    multiplayer_peer->set_transfer_mode( godot::MultiplayerPeer::TRANSFER_MODE_RELIABLE );
    multiplayer_peer->put_packet( control_packet );
}

// p_target_latency_frames > 0 enables the playback's latency trim; only the local
// self-monitor path passes one, receiving playbacks are governed by the de-jitter.
template <typename AudioStreamPlayerClass>
godot::Ref<AudioStreamVoipPlayback> create_playback( AudioStreamPlayerClass *player,
                                                                 int godot_mix_rate,
                                                                 float buffer_length,
                                                                 float volume_db,
                                                                 int p_target_latency_frames = 0)
{
    PROFILE_FUNCTION()
    godot::Ref<AudioStreamVoip> audio_stream_generator;
    godot::Ref<AudioStreamVoipPlayback> stream_playback;
    audio_stream_generator.instantiate();
    if (player->has_method( "play_stream" ))
    {
        // either SteamAudioPlayer or SteamAudioSource. let's find out:
        if (player->has_method("set_stream_volume"))
        {
            // It's a SteamAudioSource! The play_stream method has 3 params:
            // stream, volume_db and pitch (volume and pitch are optional)
            stream_playback = player->call("play_stream", audio_stream_generator, volume_db, 1.0);
            if (stream_playback.is_valid())
                // special for the SteamAudioSource! it reacts to _mix returning 0 the right way!
                stream_playback->set_fill_with_zero( false );
        }
        else
        {
            // It's a SteamAudioPlayer! play_stream has 4 params:
            // stream, from_offset, volume_db, pitch
            player->call( "play_stream", audio_stream_generator, 0, volume_db, 1.0 );
            stream_playback = player->call( "get_inner_stream_playback" );
        }
    }
    else
    {
        player->call("set_stream", audio_stream_generator );
        player->call("play");
        stream_playback = player->call("get_stream_playback");
    }

    if ( !stream_playback.is_valid() )
    {
        godot::UtilityFunctions::printerr("VoIPConnection: Could not create stream playback!");
    }
    else
    {
        stream_playback->set_buffer_size( buffer_length * godot_mix_rate );
        stream_playback->set_target_latency_frames( p_target_latency_frames );
        stream_playback->start();
    }
    return stream_playback;
}

VoIPConnection::VoIPReceivingPeer * VoIPConnection::get_or_create_receiving_peer( int64_t peer_id )
{
    VoIPReceivingPeer *receiving_peer = nullptr;
    for ( int i = 0; i < receiving_peers.size(); ++i )
    {
        if ( receiving_peers[i].peer_id == peer_id )
        {
            receiving_peer = &receiving_peers.write[i];
            break;
        }
    }
    if ( receiving_peer == nullptr )
    {
        VoIPReceivingPeer new_peer;
        new_peer.peer_id = peer_id;
        // we'll have to start with a full buffer (of silence). otherwise it will run into
        // buffer underruns right away.
        new_peer.stream_has_packets_until = godot::Time::get_singleton()->get_ticks_msec() + buffer_length * 1000;
        int opus_error = 0;
        new_peer.opus_decoder = opus_decoder_create( mix_rate, 1, &opus_error );
        if ( opus_error != OPUS_OK )
        {
            godot::UtilityFunctions::printerr(
                "AudioStreamPlayerVoipExtension could not create Opus Decoder. Opus errorcode: ",
                opus_error );
            return nullptr;
        }

        if ( godot_mix_rate != mix_rate )
        {
            new_peer._resampler = oboe::resampler::MultiChannelResampler::make(
                1, mix_rate, godot_mix_rate,
                oboe::resampler::MultiChannelResampler::Quality::High );
        }

        float initial_db = 0.0f;
        auto it = peer_volumes_db.find( peer_id );
        if ( it != peer_volumes_db.end() )
        {
            initial_db = it->second;
        }
        new_peer.volume_db = initial_db;

        VoiceDynamicsConfig recv_cfg;
        recv_cfg.sample_rate = static_cast<float>( godot_mix_rate );
        recv_cfg.enable_highpass = false;
        recv_cfg.comp_threshold_db = -6.0f;
        recv_cfg.comp_ratio = 3.0f;
        recv_cfg.comp_knee_db = 6.0f;
        recv_cfg.comp_attack_ms = 5.0f;
        recv_cfg.comp_release_ms = 100.0f;
        recv_cfg.ceiling_db = -1.0f;
        recv_cfg.limiter_lookahead_ms = 3.0f;
        recv_cfg.limiter_release_ms = 70.0f;
        new_peer.dynamics = std::make_shared<VoiceDynamicsProcessor>();
        new_peer.dynamics->configure( recv_cfg );
        new_peer.dynamics->set_gain_db( initial_db );

        receiving_peers.push_back( new_peer );
        receiving_peer = &receiving_peers.write[receiving_peers.size() - 1];

        godot::UtilityFunctions::print_verbose( "Created opus decoder for peer ", peer_id,
                                        " successfully." );
    }
    return receiving_peer;
}
void VoIPConnection::play_peer_on_audio_stream_player(
    int64_t peer_id, godot::AudioStreamPlayer *audio_stream_player )
{
    PROFILE_FUNCTION()
    if ( peer_id == sending_peer.peer_id )
    {
        auto playback = create_playback( audio_stream_player,
            godot_mix_rate, local_monitor_buffer_length, 0, local_monitor_target_frames() );
        sending_audio_stream_vectors_mutex.lock();
        sending_peer.playbacks.push_back( { playback, audio_stream_player->get_instance_id() } );
        sending_audio_stream_vectors_mutex.unlock();
        return;
    }

    // create the playback outside the lock, since that is the most expensive part of the
    // play_peer_on operation
    auto playback = create_playback( audio_stream_player, godot_mix_rate, buffer_length, 0 );

    std::lock_guard receiving_peers_lock(receiving_peers_mutex);
    VoIPReceivingPeer *receiving_peer = get_or_create_receiving_peer( peer_id );
    if ( receiving_peer == nullptr )
    {
        // the peer has disconnected in the meantime! the created playback will be destroyed
        // automatically, since it is ref counted (but this part is very unlikely, so the
        // superfluous playback creation is ok).
        return;
    }

    receiving_audio_stream_vectors_mutex.lock();
    receiving_peer->playbacks.push_back( { playback, audio_stream_player->get_instance_id() } );
    receiving_audio_stream_vectors_mutex.unlock();
}

void VoIPConnection::play_peer_on_audio_stream_player_2d(
    int64_t peer_id, godot::AudioStreamPlayer2D *audio_stream_player )
{
    PROFILE_FUNCTION()
    if ( peer_id == sending_peer.peer_id )
    {
        auto playback = create_playback( audio_stream_player,
            godot_mix_rate, local_monitor_buffer_length, 0, local_monitor_target_frames() );
        sending_audio_stream_vectors_mutex.lock();
        sending_peer.playbacks.push_back( { playback, audio_stream_player->get_instance_id() } );
        sending_audio_stream_vectors_mutex.unlock();
        return;
    }

    // create the playback outside the lock, since that is the most expensive part of the
    // play_peer_on operation
    auto playback = create_playback( audio_stream_player, godot_mix_rate, buffer_length, 0 );

    std::lock_guard receiving_peers_lock(receiving_peers_mutex);
    VoIPReceivingPeer *receiving_peer = get_or_create_receiving_peer( peer_id );
    if ( receiving_peer == nullptr )
    {
        // the peer has disconnected in the meantime! the created playback will be destroyed
        // automatically, since it is ref counted (but this part is very unlikely, so the
        // superfluous playback creation is ok).
        return;
    }

    receiving_audio_stream_vectors_mutex.lock();
    receiving_peer->playbacks.push_back( { playback, audio_stream_player->get_instance_id() } );
    receiving_audio_stream_vectors_mutex.unlock();
    godot::UtilityFunctions::print_verbose( "play_peer_on_audio_stream_player_2d done.");
}

void VoIPConnection::play_peer_on_audio_stream_player_3d(
    int64_t peer_id, godot::AudioStreamPlayer3D* audio_stream_player )
{
    PROFILE_FUNCTION()
    if ( peer_id == sending_peer.peer_id )
    {
        auto playback = create_playback( audio_stream_player,
            godot_mix_rate, local_monitor_buffer_length, 0, local_monitor_target_frames() );
        sending_audio_stream_vectors_mutex.lock();
        sending_peer.playbacks.push_back( { playback, audio_stream_player->get_instance_id() } );
        sending_audio_stream_vectors_mutex.unlock();
        return;
    }

    // create the playback outside the lock, since that is the most expensive part of the
    // play_peer_on operation
    auto playback = create_playback( audio_stream_player, godot_mix_rate, buffer_length, 0 );

    std::lock_guard receiving_peers_lock(receiving_peers_mutex);
    VoIPReceivingPeer *receiving_peer = get_or_create_receiving_peer( peer_id );
    if ( receiving_peer == nullptr )
    {
        // the peer has disconnected in the meantime! the created playback will be destroyed
        // automatically, since it is ref counted (but this part is very unlikely, so the
        // superfluous playback creation is ok).
        return;
    }

    receiving_audio_stream_vectors_mutex.lock();
    receiving_peer->playbacks.push_back( { playback, audio_stream_player->get_instance_id() } );
    receiving_audio_stream_vectors_mutex.unlock();
    godot::UtilityFunctions::print_verbose( "play_peer_on_audio_stream_player_3d done.");
}

godot::Ref<godot::AudioStreamPlayback> VoIPConnection::play_peer_on(
    int64_t peer_id, godot::Node* node )
{
    PROFILE_FUNCTION()
    if ( peer_id == sending_peer.peer_id )
    {
        auto playback = create_playback( node,
            godot_mix_rate, local_monitor_buffer_length, 0, local_monitor_target_frames() );
        sending_audio_stream_vectors_mutex.lock();
        bool has_to_use_fill_with_zero = playback->get_fill_with_zero();
        if (!has_to_use_fill_with_zero && (muted.load() || (vad_enabled.load() && !sending_in_talkspurt.load())))
        {
            // when muted or VAD-gated, fill with zero so the stream stays silent cleanly
            playback->set_fill_with_zero( true );
        }
        sending_peer.playbacks.push_back( { playback, node->get_instance_id(), has_to_use_fill_with_zero } );
        sending_audio_stream_vectors_mutex.unlock();
        return playback;
    }

    // create the playback outside the lock, since that is the most expensive part of the
    // play_peer_on operation
    auto playback = create_playback( node, godot_mix_rate, buffer_length, 0 );

    std::lock_guard receiving_peers_lock(receiving_peers_mutex);
    VoIPReceivingPeer *receiving_peer = get_or_create_receiving_peer( peer_id );
    if ( receiving_peer == nullptr )
    {
        // the peer has disconnected in the meantime! the created playback will be destroyed
        // automatically, since it is ref counted (but this part is very unlikely, so the
        // superfluous playback creation is ok).
        return nullptr;
    }

    receiving_audio_stream_vectors_mutex.lock();
    bool has_to_use_fill_with_zero = playback->get_fill_with_zero();
    if (!has_to_use_fill_with_zero && (receiving_peer->peer_is_muted || receiving_peer->in_silence))
    {
        // when muted or silent, fill with zero so the stream stays silent cleanly
        playback->set_fill_with_zero( true );
    }
    receiving_peer->playbacks.push_back( { playback, node->get_instance_id(), has_to_use_fill_with_zero } );
    receiving_audio_stream_vectors_mutex.unlock();
    godot::UtilityFunctions::print_verbose( "play_peer_on done." );
    return playback;
}

void VoIPConnection::stop_peer_on_audio_stream_player( godot::Object *audio_stream_player )
{
    PROFILE_FUNCTION()
    uint64_t instance_id = audio_stream_player->get_instance_id();
    // the find on the audio_streams doesn't need a lock, since this function is only called
    // from the main thread and the main thread is also the only one changing the vector.
    int sending_playback_index = -1;
    for (int i = 0; i < sending_peer.playbacks.size(); ++i)
    {
        if (sending_peer.playbacks[i].owner == instance_id)
        {
            sending_playback_index = i;
            break;
        }
    }
    if (sending_playback_index != -1)
    {
        sending_audio_stream_vectors_mutex.lock();
        auto playback = sending_peer.playbacks.get( sending_playback_index ).playback;
        if (playback.is_valid())
        {
            playback->stop();
        }
        sending_peer.playbacks.remove_at( sending_playback_index );
        sending_audio_stream_vectors_mutex.unlock();
        godot::UtilityFunctions::print_verbose( "stop_peer_on_audio_stream_player found sending player and removed the playback.");
        return;
    }
    std::shared_lock receiving_peers_shared_lock(receiving_peers_mutex);
    for ( int i = 0; i < receiving_peers.size(); ++i )
    {
        int receiving_playback_index = -1;
        for (int j = 0; j < receiving_peers[i].playbacks.size(); ++j)
        {
            if (receiving_peers[i].playbacks[j].owner == instance_id)
            {
                receiving_playback_index = j;
                break;
            }
        }
        if (receiving_playback_index != -1)
        {
            receiving_audio_stream_vectors_mutex.lock();
            auto playback = receiving_peers.get(i).playbacks.get( receiving_playback_index ).playback;
            if (playback.is_valid())
            {
                playback->stop();
            }
            receiving_peers.write[i].playbacks.remove_at( receiving_playback_index );
            receiving_audio_stream_vectors_mutex.unlock();
            godot::UtilityFunctions::print_verbose( "stop_peer_on_audio_stream_player found receiving player and removed the playback.");
            return;
        }
    }
}

void VoIPConnection::stop_all_audio_stream_players_for_peer( int64_t peer_id )
{
    PROFILE_FUNCTION()
    if (peer_id == sending_peer.peer_id)
    {
        sending_audio_stream_vectors_mutex.lock();
        for (int i = 0; i < sending_peer.playbacks.size(); ++i)
        {
            auto playback = sending_peer.playbacks.get(i).playback;
            if (playback.is_valid())
            {
                playback->stop();
            }
        }
        sending_peer.playbacks.clear();
        sending_audio_stream_vectors_mutex.unlock();
        return;
    }
    std::shared_lock receiving_peers_shared_lock(receiving_peers_mutex);
    for ( int i = 0; i < receiving_peers.size(); ++i )
    {
        if (receiving_peers[i].peer_id == peer_id)
        {
            receiving_audio_stream_vectors_mutex.lock();
            for (int j = 0; j < receiving_peers[i].playbacks.size(); ++j)
            {
                auto playback = receiving_peers[i].playbacks.get(j).playback;
                if (playback.is_valid())
                {
                    playback->stop();
                }
            }
            receiving_peers.write[i].playbacks.clear();
            receiving_audio_stream_vectors_mutex.unlock();
            return;
        }
    }
}
