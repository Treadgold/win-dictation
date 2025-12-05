#pragma once

#include <string>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <condition_variable>
#include <memory>

struct WhisperConfig {
    std::string model_path;
    std::string language = "en";
    int n_threads = std::thread::hardware_concurrency(); // Use all available threads
    int step_ms = 1000;    // Process every 1s (reliable transcription)
    int length_ms = 6000;  // 6s context window (good balance)
    bool use_gpu = true;   // Auto-detect and use if available
    int capture_id = 0;    // Default to first device
    int n_gpu_layers = -1; // -1 = auto (all layers if GPU available)
};

class Transcriber {
public:
    using Callback = std::function<void(const std::string&)>;

    Transcriber();
    ~Transcriber();

    bool init(const WhisperConfig& config);
    void start();
    void stop();
    void set_callback(Callback cb);
    bool is_running() const { return m_running; }
    bool is_loaded() const { return m_ctx != nullptr; }
    
    // Audio device management
    static std::vector<std::string> get_audio_devices();
    float get_audio_energy(); // 0.0 to 1.0 (normalized)
    
    // Status
    bool is_using_gpu() const;
    size_t get_queue_size();
    float get_buffer_fullness(); // 0.0 to 1.0

    // Resource management
    void free_model();

    // Internal audio callback (public so C callback can reach it)
    void audio_callback(const float* samples, int n_samples);

private:
    void worker_loop();
    void process_audio_chunk(const std::vector<float>& audio_data);

    WhisperConfig m_config;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_should_stop{false};
    std::thread m_worker;
    std::mutex m_mutex;
    Callback m_callback;
    
    // Shared audio energy level (smoothed)
    std::atomic<float> m_audio_energy{0.0f};
    std::atomic<bool> m_gpu_active{false};

    // Audio Capture State
    uint32_t m_dev_id_in = 0;
    
    // Ring buffer for audio - prevents any loss
    static constexpr size_t RING_BUFFER_SIZE = 16000 * 30; // 30 seconds max buffer
    std::vector<float> m_ring_buffer;
    std::atomic<size_t> m_ring_write_pos{0};
    std::atomic<size_t> m_ring_read_pos{0};
    std::mutex m_ring_mutex;
    std::condition_variable m_ring_cv;

    struct whisper_context* m_ctx = nullptr;
    
    // Processing buffer to maintain context
    std::vector<float> m_processing_buffer;
    std::chrono::steady_clock::time_point m_last_process_time;
};
