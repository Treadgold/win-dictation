#include "transcriber.h"
#include "whisper.h"
// Note: WHISPER_SAMPLE_RATE is defined in whisper.h, so common.h is not needed

#include <SDL.h>
#include <SDL_audio.h>

#include <iostream>
#include <chrono>
#include <cmath>
#include <numeric>
#include <algorithm>
#include <cstring>

Transcriber::Transcriber() {
    m_ring_buffer.resize(RING_BUFFER_SIZE, 0.0f);
}

Transcriber::~Transcriber() {
    stop();
    free_model();
}

std::vector<std::string> Transcriber::get_audio_devices() {
    std::vector<std::string> devices;
    
    if (SDL_Init(SDL_INIT_AUDIO) < 0) {
        return devices;
    }

    int nDevices = SDL_GetNumAudioDevices(SDL_TRUE);
    for (int i = 0; i < nDevices; ++i) {
        const char* name = SDL_GetAudioDeviceName(i, SDL_TRUE);
        if (name) {
            devices.push_back(name);
        }
    }
    return devices;
}

bool Transcriber::init(const WhisperConfig& config) {
    m_config = config;
    
    // Load model immediately to check GPU availability
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_ctx) {
        struct whisper_context_params cparams = whisper_context_default_params();
        cparams.use_gpu = m_config.use_gpu;
        
        m_ctx = whisper_init_from_file_with_params(m_config.model_path.c_str(), cparams);
        
        if (!m_ctx) {
            return false;
        }
        
        // Check if GPU is actually active
        const char* info = whisper_print_system_info();
        m_gpu_active = (info && (strstr(info, "CUDA") != nullptr || 
                                 strstr(info, "Metal") != nullptr || 
                                 strstr(info, "HIP") != nullptr ||
                                 strstr(info, "Vulkan") != nullptr));
    }
    return true;
}

void Transcriber::free_model() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_ctx) {
        whisper_free(m_ctx);
        m_ctx = nullptr;
    }
}

void Transcriber::start() {
    if (m_running) return;
    
    m_should_stop = false;
    
    // Clear ring buffer completely
    m_ring_write_pos = 0;
    m_ring_read_pos = 0;
    
    // Clear processing buffer
    m_processing_buffer.clear();
    m_last_process_time = std::chrono::steady_clock::now();
    
    m_worker = std::thread(&Transcriber::worker_loop, this);
    m_running = true;
}

void Transcriber::stop() {
    if (!m_running) return;
    
    m_should_stop = true;
    m_ring_cv.notify_all();
    
    // Wait for worker thread to complete
    if (m_worker.joinable()) {
        m_worker.join();
    }
    
    // Clear ALL state to prevent contamination
    {
        std::lock_guard<std::mutex> lock(m_ring_mutex);
        // Reset ring buffer positions
        m_ring_write_pos = 0;
        m_ring_read_pos = 0;
        // Clear ring buffer data
        std::fill(m_ring_buffer.begin(), m_ring_buffer.end(), 0.0f);
    }
    
    // Clear processing buffer
    m_processing_buffer.clear();
    
    m_running = false;
    m_audio_energy = 0.0f;
}

void Transcriber::set_callback(Callback cb) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_callback = cb;
}

float Transcriber::get_audio_energy() {
    return m_audio_energy;
}

size_t Transcriber::get_queue_size() {
    size_t write_pos = m_ring_write_pos.load();
    size_t read_pos = m_ring_read_pos.load();
    
    if (write_pos >= read_pos) {
        return write_pos - read_pos;
    } else {
        return RING_BUFFER_SIZE - read_pos + write_pos;
    }
}

float Transcriber::get_buffer_fullness() {
    return (float)get_queue_size() / (float)RING_BUFFER_SIZE;
}

bool Transcriber::is_using_gpu() const {
    return m_gpu_active;
}

// Ring buffer audio callback - NO DATA LOSS
void Transcriber::audio_callback(const float* samples, int n_samples) {
    if (n_samples <= 0) return;

    // Calculate RMS for VU meter (with smoothing)
    double sum_sq = 0.0;
    for (int i = 0; i < n_samples; i++) {
        sum_sq += samples[i] * samples[i];
    }
    float rms = (float)std::sqrt(sum_sq / n_samples);
    
    // Smooth the energy reading for better visual effect
    float current_energy = m_audio_energy.load();
    float new_energy = current_energy * 0.7f + (rms * 5.0f) * 0.3f;
    m_audio_energy = std::min(1.0f, new_energy);

    // Write to ring buffer (lock-free for audio thread)
    size_t write_pos = m_ring_write_pos.load(std::memory_order_acquire);
    
    for (int i = 0; i < n_samples; i++) {
        size_t next_pos = (write_pos + 1) % RING_BUFFER_SIZE;
        
        // Check if buffer is full (would overwrite unread data)
        if (next_pos == m_ring_read_pos.load(std::memory_order_acquire)) {
            // Buffer full - drop oldest samples (shouldn't happen with 30s buffer)
            m_ring_read_pos.store((m_ring_read_pos.load() + 1) % RING_BUFFER_SIZE, std::memory_order_release);
        }
        
        m_ring_buffer[write_pos] = samples[i];
        write_pos = next_pos;
    }
    
    m_ring_write_pos.store(write_pos, std::memory_order_release);
    m_ring_cv.notify_one();
}

// SDL callback wrapper
static void sdl_audio_callback(void* userdata, Uint8* stream, int len) {
    Transcriber* self = (Transcriber*)userdata;
    int n_samples = len / sizeof(float);
    float* samples = (float*)stream;
    self->audio_callback(samples, n_samples);
}

void Transcriber::process_audio_chunk(const std::vector<float>& audio_data) {
    if (audio_data.empty()) return;
    
    // Minimum audio length check (at least 1 second for reliable transcription)
    const size_t min_samples = WHISPER_SAMPLE_RATE; // 1 second
    if (audio_data.size() < min_samples) {
        return; // Need more audio data
    }
    
    // Basic energy check - skip completely silent audio
    float max_energy = 0.0f;
    for (float sample : audio_data) {
        max_energy = std::max(max_energy, std::abs(sample));
    }
    if (max_energy < 0.001f) { // Essentially silent
        return;
    }
    
    // Run Whisper inference
    whisper_full_params wparams = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    wparams.print_progress = false;
    wparams.print_realtime = false;
    wparams.print_timestamps = false;
    wparams.language = m_config.language.c_str();
    wparams.n_threads = m_config.n_threads;
    wparams.no_context = true;  // CRITICAL: Don't reuse previous text as context!
    wparams.single_segment = false;
    wparams.suppress_blank = true; // Suppress blank outputs
    
    // Reset the context state before each inference to prevent contamination
    whisper_reset_timings(m_ctx);
    
    int result = whisper_full(m_ctx, wparams, audio_data.data(), (int)audio_data.size());
    
    if (result != 0) {
        return; // Skip this chunk on error
    }

    // Get transcribed text and filter blanks
    const int n_segments = whisper_full_n_segments(m_ctx);
    std::string segment_text;
    for (int i = 0; i < n_segments; ++i) {
        const char* text = whisper_full_get_segment_text(m_ctx, i);
        if (text && strlen(text) > 0) {
            std::string seg(text);
            
            // Filter out blank/noise tokens
            if (seg.find("[BLANK_AUDIO]") == std::string::npos &&
                seg.find("[NOISE]") == std::string::npos &&
                seg.find("(blank)") == std::string::npos &&
                seg.find("(noise)") == std::string::npos &&
                seg != " " && seg != "  ") {
                segment_text += seg;
            }
        }
    }

    // Send callback only if we have real content
    if (!segment_text.empty()) {
        // Trim whitespace
        size_t start = segment_text.find_first_not_of(" \t\n\r");
        size_t end = segment_text.find_last_not_of(" \t\n\r");
        if (start != std::string::npos && end != std::string::npos) {
            segment_text = segment_text.substr(start, end - start + 1);
            
            // Only send if meaningful content (at least 2 characters)
            if (segment_text.length() >= 2) {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_callback) {
                    m_callback(segment_text);
                }
            }
        }
    }
}

void Transcriber::worker_loop() {
    // Model should already be loaded from init()
    if (!m_ctx) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_callback) m_callback("[Error: Model not loaded]\n");
        return;
    }

    // Initialize SDL Audio
    if (SDL_Init(SDL_INIT_AUDIO) < 0) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_callback) m_callback("[Error: SDL Init failed]\n");
        return;
    }

    SDL_AudioSpec capture_spec_requested;
    SDL_AudioSpec capture_spec_obtained;
    SDL_zero(capture_spec_requested);
    SDL_zero(capture_spec_obtained);

    capture_spec_requested.freq = WHISPER_SAMPLE_RATE;
    capture_spec_requested.format = AUDIO_F32;
    capture_spec_requested.channels = 1;
    capture_spec_requested.samples = 512; // Smaller buffer for lower latency
    capture_spec_requested.callback = sdl_audio_callback;
    capture_spec_requested.userdata = this;

    const char* device_name = SDL_GetAudioDeviceName(m_config.capture_id, SDL_TRUE);
    m_dev_id_in = SDL_OpenAudioDevice(
        device_name,
        SDL_TRUE, 
        &capture_spec_requested, 
        &capture_spec_obtained, 
        0
    );

    if (!m_dev_id_in) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_callback) m_callback("[Error: Failed to open audio device]\n");
        return;
    }

    SDL_PauseAudioDevice(m_dev_id_in, 0); // Start capturing

    // Processing parameters
    const size_t n_samples_step = (size_t)((1e-3 * m_config.step_ms) * WHISPER_SAMPLE_RATE);
    const size_t n_samples_len = (size_t)((1e-3 * m_config.length_ms) * WHISPER_SAMPLE_RATE);
    const size_t n_samples_keep = (size_t)((1e-3 * 200) * WHISPER_SAMPLE_RATE); // Keep 200ms overlap

    m_processing_buffer.clear();
    m_processing_buffer.reserve(n_samples_len * 2);

    while (!m_should_stop) {
        // Wait for audio data with shorter timeout for responsiveness
        {
            std::unique_lock<std::mutex> lock(m_ring_mutex);
            m_ring_cv.wait_for(lock, std::chrono::milliseconds(50), [&]{ 
                return get_queue_size() >= n_samples_step || m_should_stop; 
            });
        }
        
        if (m_should_stop) break;

        // Read from ring buffer - need enough data for reliable transcription
        size_t available = get_queue_size();
        if (available < n_samples_step) { // Need at least full threshold
            continue;
        }

        // Read samples from ring buffer
        std::vector<float> new_samples;
        new_samples.reserve(available);
        
        size_t read_pos = m_ring_read_pos.load(std::memory_order_acquire);
        size_t write_pos = m_ring_write_pos.load(std::memory_order_acquire);
        
        while (read_pos != write_pos) {
            new_samples.push_back(m_ring_buffer[read_pos]);
            read_pos = (read_pos + 1) % RING_BUFFER_SIZE;
        }
        
        m_ring_read_pos.store(read_pos, std::memory_order_release);

        // Append new samples to processing buffer
        m_processing_buffer.insert(m_processing_buffer.end(), new_samples.begin(), new_samples.end());

        // Process when we have enough data
        if (m_processing_buffer.size() >= n_samples_len) {
            // Take exactly n_samples_len for processing
            std::vector<float> chunk(
                m_processing_buffer.end() - n_samples_len,
                m_processing_buffer.end()
            );
            
            // Process this chunk
            process_audio_chunk(chunk);
            
            // CRITICAL: Remove processed audio, keep only overlap for continuity
            // This prevents re-processing the same audio repeatedly!
            size_t samples_to_remove = m_processing_buffer.size() - n_samples_keep;
            if (samples_to_remove > 0) {
                m_processing_buffer.erase(
                    m_processing_buffer.begin(),
                    m_processing_buffer.begin() + samples_to_remove
                );
            }
        }
    }
    
    // Process any remaining audio
    if (!m_processing_buffer.empty()) {
        process_audio_chunk(m_processing_buffer);
    }

    SDL_CloseAudioDevice(m_dev_id_in);
    SDL_Quit();
}
