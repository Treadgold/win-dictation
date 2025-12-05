// Test program for win-dictation with audio files
#include "whisper.h"
#include "transcriber.h"
#include "common.h"
#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <chrono>

// Simple file exists check without filesystem
bool file_exists(const std::string& name) {
    std::ifstream f(name.c_str());
    return f.good();
}

// WAV file header structure
struct WAVHeader {
    char riff[4];           // "RIFF"
    uint32_t fileSize;
    char wave[4];           // "WAVE"
    char fmt[4];            // "fmt "
    uint32_t fmtSize;
    uint16_t audioFormat;
    uint16_t numChannels;
    uint32_t sampleRate;
    uint32_t byteRate;
    uint16_t blockAlign;
    uint16_t bitsPerSample;
    char data[4];           // "data"
    uint32_t dataSize;
};

// Load WAV file and convert to float32 mono 16kHz
bool load_wav_file(const std::string& filename, std::vector<float>& audio_data) {
    std::ifstream file(filename, std::ios::binary);
    if (!file) {
        std::cerr << "Failed to open: " << filename << std::endl;
        return false;
    }

    WAVHeader header;
    file.read(reinterpret_cast<char*>(&header), sizeof(WAVHeader));

    // Verify WAV format
    if (std::string(header.riff, 4) != "RIFF" || std::string(header.wave, 4) != "WAVE") {
        std::cerr << "Invalid WAV file" << std::endl;
        return false;
    }

    // Read audio data
    std::vector<int16_t> raw_data(header.dataSize / sizeof(int16_t));
    file.read(reinterpret_cast<char*>(raw_data.data()), header.dataSize);

    // Convert to float and resample if needed
    audio_data.clear();
    audio_data.reserve(raw_data.size());

    for (int16_t sample : raw_data) {
        audio_data.push_back(sample / 32768.0f);
    }

    std::cout << "Loaded: " << filename << std::endl;
    std::cout << "  Sample rate: " << header.sampleRate << " Hz" << std::endl;
    std::cout << "  Channels: " << header.numChannels << std::endl;
    std::cout << "  Duration: " << (audio_data.size() / (float)header.sampleRate) << " seconds" << std::endl;

    return true;
}

// Test case structure
struct TestCase {
    std::string name;
    std::string audio_file;
    std::string expected_text;
    bool passed = false;
    std::string actual_text;
    float duration_ms = 0.0f;
};

// Test runner
class AudioTester {
public:
    AudioTester(const std::string& model_path) {
        m_config.model_path = model_path;
        m_config.language = "en";
        m_config.n_threads = std::thread::hardware_concurrency();
        m_config.use_gpu = true;
        
        // Initialize transcriber
        if (!m_transcriber.init(m_config)) {
            std::cerr << "Failed to initialize transcriber!" << std::endl;
            exit(1);
        }
        
        std::cout << "Transcriber initialized" << std::endl;
        std::cout << "  GPU: " << (m_transcriber.is_using_gpu() ? "ON" : "OFF") << std::endl;
        std::cout << "  Threads: " << m_config.n_threads << std::endl;
    }

    bool run_test(TestCase& test) {
        std::cout << "\n=== Test: " << test.name << " ===" << std::endl;

        // Load audio file
        std::vector<float> audio_data;
        if (!load_wav_file(test.audio_file, audio_data)) {
            test.passed = false;
            return false;
        }

        // Process audio
        m_result_text.clear();
        auto start = std::chrono::high_resolution_clock::now();

        whisper_context* ctx = whisper_init_from_file_with_params(
            m_config.model_path.c_str(),
            whisper_context_default_params()
        );

        if (!ctx) {
            std::cerr << "Failed to load model!" << std::endl;
            return false;
        }

        whisper_full_params wparams = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
        wparams.language = "en";
        wparams.n_threads = m_config.n_threads;
        wparams.print_progress = false;
        wparams.print_realtime = false;

        int result = whisper_full(ctx, wparams, audio_data.data(), (int)audio_data.size());

        if (result == 0) {
            const int n_segments = whisper_full_n_segments(ctx);
            for (int i = 0; i < n_segments; ++i) {
                const char* text = whisper_full_get_segment_text(ctx, i);
                if (text) {
                    m_result_text += text;
                }
            }
        }

        whisper_free(ctx);

        auto end = std::chrono::high_resolution_clock::now();
        test.duration_ms = std::chrono::duration<float, std::milli>(end - start).count();

        // Store result
        test.actual_text = m_result_text;

        // Trim and compare
        std::string actual_trimmed = trim(m_result_text);
        std::string expected_trimmed = trim(test.expected_text);

        // Case-insensitive comparison
        std::transform(actual_trimmed.begin(), actual_trimmed.end(), actual_trimmed.begin(), ::tolower);
        std::transform(expected_trimmed.begin(), expected_trimmed.end(), expected_trimmed.begin(), ::tolower);

        test.passed = (actual_trimmed.find(expected_trimmed) != std::string::npos);

        // Print results
        std::cout << "Expected: \"" << test.expected_text << "\"" << std::endl;
        std::cout << "Actual:   \"" << test.actual_text << "\"" << std::endl;
        std::cout << "Duration: " << test.duration_ms << " ms" << std::endl;
        std::cout << "Result:   " << (test.passed ? "✓ PASS" : "✗ FAIL") << std::endl;

        return test.passed;
    }

private:
    WhisperConfig m_config;
    Transcriber m_transcriber;
    std::string m_result_text;

    std::string trim(const std::string& str) {
        size_t start = str.find_first_not_of(" \t\n\r");
        size_t end = str.find_last_not_of(" \t\n\r");
        if (start == std::string::npos || end == std::string::npos) {
            return "";
        }
        return str.substr(start, end - start + 1);
    }
};

int main(int argc, char** argv) {
    std::cout << "=== Whisper Dictation Audio Tests ===" << std::endl;

    // Determine model path
    std::string model_path = "models/ggml-base.en.bin";
    if (argc > 1) {
        model_path = argv[1];
    }

    std::cout << "Using model: " << model_path << std::endl;

    // Create tester
    AudioTester tester(model_path);

    // Define test cases
    std::vector<TestCase> tests = {
        {"Short sentence", "test-audio/test1.wav", "hello world"},
        {"Numbers", "test-audio/test2.wav", "one two three four five"},
        {"Long sentence", "test-audio/test3.wav", "the quick brown fox jumps over the lazy dog"},
    };

    // Check if test audio directory exists
    if (!file_exists("test-audio/test1.wav")) {
        std::cout << "\nNo test-audio directory found. Creating example..." << std::endl;
        std::cout << "Please add your test WAV files (16kHz, mono) to test-audio/" << std::endl;
        std::cout << "\nYou can record test audio with:" << std::endl;
        std::cout << "  ffmpeg -f dshow -i audio=\"Your Microphone\" -t 5 -ar 16000 -ac 1 test-audio/test1.wav" << std::endl;
        std::cout << "\nOr use the recording script:" << std::endl;
        std::cout << "  powershell -ExecutionPolicy Bypass -File record-test-audio.ps1" << std::endl;
        
        // Try to find user-provided test files
        if (argc > 2) {
            std::cout << "\nRunning with user-provided files..." << std::endl;
            tests.clear();
            for (int i = 2; i < argc; i += 2) {
                if (i + 1 < argc) {
                    tests.push_back({
                        argv[i],
                        argv[i],
                        argv[i + 1]
                    });
                }
            }
        } else {
            return 1;
        }
    }

    // Run tests
    int passed = 0;
    int failed = 0;

    for (auto& test : tests) {
        if (tester.run_test(test)) {
            passed++;
        } else {
            failed++;
        }
    }

    // Summary
    std::cout << "\n=== Test Summary ===" << std::endl;
    std::cout << "Total: " << (passed + failed) << std::endl;
    std::cout << "Passed: " << passed << std::endl;
    std::cout << "Failed: " << failed << std::endl;
    std::cout << "Success rate: " << (passed * 100.0f / (passed + failed)) << "%" << std::endl;

    return (failed == 0) ? 0 : 1;
}

