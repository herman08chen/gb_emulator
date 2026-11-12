#ifndef GB_EMULATOR_AUDIO_OUTPUT_H
#define GB_EMULATOR_AUDIO_OUTPUT_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gb {

// The observable state of the host audio output.
enum class audio_status_kind {
    // The audio output was intentionally not initialized, for example because
    // the emulator runs headless.
    disabled,
    // A playback device is open and samples are delivered to it.
    operational,
    // The audio output could not be initialized; no host device is available.
    unavailable,
    // The output was initialized but a runtime error stopped playback.
    failed,
};

// The result of an audio lifecycle operation: the state of the audio output
// and, for failures, the operation that failed and the underlying error.
class audio_status_t {
  public:
    // The default state is the disabled audio output.
    audio_status_t() noexcept = default;
    [[nodiscard]] static audio_status_t disabled() noexcept;
    [[nodiscard]] static audio_status_t operational() noexcept;
    [[nodiscard]] static audio_status_t unavailable(std::string operation, std::string error);
    [[nodiscard]] static audio_status_t failed(std::string operation, std::string error);

    [[nodiscard]] audio_status_kind kind() const noexcept {
        return kind_;
    }
    // The operation that failed, empty when nothing failed.
    [[nodiscard]] const std::string& operation() const noexcept {
        return operation_;
    }
    // The error reported by the host, empty when the host did not report one.
    [[nodiscard]] const std::string& error() const noexcept {
        return error_;
    }
    // True while the audio output is open and able to accept samples.
    [[nodiscard]] bool audible() const noexcept {
        return kind_ == audio_status_kind::operational;
    }
    // A one-line description suitable for a log message.
    [[nodiscard]] std::string describe() const;

  private:
    audio_status_t(audio_status_kind kind, std::string operation, std::string error)
        : kind_(kind), operation_(std::move(operation)), error_(std::move(error)) {}

    audio_status_kind kind_{audio_status_kind::disabled};
    std::string operation_;
    std::string error_;
};

// The host operations the audio output needs. The frontend provides the real
// implementation, the tests provide a deterministic fake.
class audio_backend_t {
  public:
    virtual ~audio_backend_t() = default;
    // Opens the playback device and its stream. Returns false and fills `error`
    // when the device is not available.
    virtual bool open(std::string& error) = 0;
    // Starts or resumes the stream. Returns false and fills `error` on failure.
    virtual bool resume(std::string& error) = 0;
    // Queues interleaved stereo samples. Returns false and fills `error` on
    // failure.
    virtual bool queue(const std::int16_t* samples, std::size_t count, std::string& error) = 0;
    // Releases the device and the stream. Must be safe to call when nothing
    // is open.
    virtual void close() noexcept = 0;
};

// Owns the host audio output and exposes its lifecycle state.
//
// The backend is owned by the audio output and is closed exactly once, also
// after a partially failed initialization. Emulation never depends on the
// audio output: while it is disabled or unavailable the emulator keeps
// running and the APU keeps producing samples, they are simply not played.
class audio_output_t {
  public:
    explicit audio_output_t(std::unique_ptr<audio_backend_t> backend) noexcept;
    audio_output_t(const audio_output_t&) = delete;
    audio_output_t& operator=(const audio_output_t&) = delete;
    audio_output_t(audio_output_t&&) = delete;
    audio_output_t& operator=(audio_output_t&&) = delete;
    ~audio_output_t();

    // Opens the host audio output. Without a backend the audio output stays
    // disabled, which is the state of a headless run.
    [[nodiscard]] audio_status_t initialize();
    // Hands the samples to the host. A failure stops playback, closes the
    // device and is reported through the returned status.
    [[nodiscard]] audio_status_t submit(const std::vector<std::int16_t>& samples);
    [[nodiscard]] const audio_status_t& status() const noexcept {
        return status_;
    }
    // Closes the host audio output. Safe to call repeatedly and after a
    // failed initialization.
    void close() noexcept;

  private:
    std::unique_ptr<audio_backend_t> backend_;
    audio_status_t status_{audio_status_t::disabled()};
    bool open_{false};
};

} // namespace gb

#endif
