#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../frontend_sdl.h"
#include "../implementation/audio_output.h"
#include "../implementation/emulator.h"

namespace {
using gb::audio_backend_t;
using gb::audio_output_t;
using gb::audio_status_kind;
using gb::emulator_t;

// A deterministic host backend. Every operation can be made to fail so that
// the failure paths of the audio output are exercised without a real device.
class fake_audio_backend_t final : public audio_backend_t {
  public:
    bool open_succeeds{true};
    bool resume_succeeds{true};
    bool queue_succeeds{true};
    std::string failure_message{"fake audio failure"};

    int open_calls{0};
    int resume_calls{0};
    int queue_calls{0};
    int close_calls{0};
    std::vector<std::int16_t> queued;

    bool open(std::string& error) override {
        ++open_calls;
        if (!open_succeeds) {
            error = failure_message;
            return false;
        }
        return true;
    }

    bool resume(std::string& error) override {
        ++resume_calls;
        if (!resume_succeeds) {
            error = failure_message;
            return false;
        }
        return true;
    }

    bool queue(const std::int16_t* samples, const std::size_t count, std::string& error) override {
        ++queue_calls;
        if (!queue_succeeds) {
            error = failure_message;
            return false;
        }
        queued.insert(queued.end(), samples, samples + count);
        return true;
    }

    void close() noexcept override {
        ++close_calls;
    }
};

std::unique_ptr<fake_audio_backend_t> make_backend() {
    return std::make_unique<fake_audio_backend_t>();
}

// Audio that was intentionally not initialized stays disabled and never
// touches a backend.
void test_audio_disabled_without_backend() {
    audio_output_t output{nullptr};
    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::disabled);
    assert(!status.audible());
    assert(!output.status().audible());

    // Submitting samples without a device is safe and changes nothing.
    const auto after = output.submit({1, -1, 2, -2});
    assert(after.kind() == audio_status_kind::disabled);
    assert(!after.audible());
    output.close();
    assert(output.status().kind() == audio_status_kind::disabled);
}

// A working backend reports the operational state and receives the samples.
void test_audio_initialization_success() {
    auto backend = make_backend();
    auto* observed = backend.get();
    audio_output_t output{std::move(backend)};

    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::operational);
    assert(status.audible());
    assert(observed->open_calls == 1);
    assert(observed->resume_calls == 1);
    assert(observed->queue_calls == 0);

    const auto after = output.submit({1, -1, 2, -2});
    assert(after.kind() == audio_status_kind::operational);
    assert(observed->queue_calls == 1);
    assert((observed->queued == std::vector<std::int16_t>{1, -1, 2, -2}));

    // Empty submissions do not reach the backend.
    assert(output.submit({}).kind() == audio_status_kind::operational);
    assert(observed->queue_calls == 1);

    // The device is closed exactly once when the output is destroyed.
    output.close();
    assert(observed->close_calls == 1);
}

// A device that cannot be opened is reported as unavailable, with the failing
// operation and the underlying error, and leaves no handle behind.
void test_audio_initialization_failure() {
    auto backend = make_backend();
    auto* observed = backend.get();
    observed->open_succeeds = false;
    observed->failure_message = "no such audio device";
    audio_output_t output{std::move(backend)};

    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::unavailable);
    assert(!status.audible());
    assert(status.operation() == "open playback device");
    assert(status.error() == "no such audio device");
    assert(status.describe().contains("unavailable"));
    assert(status.describe().contains("no such audio device"));
    assert(output.status().kind() == audio_status_kind::unavailable);

    // The failed device was closed and is never used again.
    assert(observed->open_calls == 1);
    assert(observed->resume_calls == 0);
    assert(observed->close_calls == 1);
    assert(output.submit({1, 2}).kind() == audio_status_kind::unavailable);
    assert(observed->queue_calls == 0);
}

// A stream that cannot be resumed leaves no half-initialized device behind.
void test_audio_resume_failure() {
    auto backend = make_backend();
    auto* observed = backend.get();
    observed->resume_succeeds = false;
    observed->failure_message = "device is busy";
    audio_output_t output{std::move(backend)};

    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::unavailable);
    assert(status.operation() == "resume audio stream");
    assert(status.error() == "device is busy");
    assert(observed->open_calls == 1);
    assert(observed->resume_calls == 1);
    // The partially initialized device was closed again.
    assert(observed->close_calls == 1);
    assert(output.submit({1, 2}).kind() == audio_status_kind::unavailable);
    assert(observed->queue_calls == 0);
}

// A runtime failure stops playback, is reported and closes the device.
void test_audio_runtime_failure() {
    auto backend = make_backend();
    auto* observed = backend.get();
    observed->queue_succeeds = false;
    observed->failure_message = "stream disconnected";
    audio_output_t output{std::move(backend)};

    assert(output.initialize().kind() == audio_status_kind::operational);
    const auto status = output.submit({7, -7});
    assert(status.kind() == audio_status_kind::failed);
    assert(!status.audible());
    assert(status.operation() == "queue audio samples");
    assert(status.error() == "stream disconnected");
    assert(observed->queue_calls == 1);
    // The device is closed, later submissions do not touch it any more.
    assert(observed->close_calls == 1);
    assert(output.submit({8, -8}).kind() == audio_status_kind::failed);
    assert(observed->queue_calls == 1);
    assert(observed->close_calls == 1);
}

// Repeated initialization and shutdown cycles neither leak nor destroy a
// handle twice.
void test_audio_repeated_initialize_and_close() {
    auto backend = make_backend();
    auto* observed = backend.get();
    audio_output_t output{std::move(backend)};

    for (int cycle = 0; cycle < 3; ++cycle) {
        const auto status = output.initialize();
        assert(status.kind() == audio_status_kind::operational);
        assert(output.submit({1, 2}).kind() == audio_status_kind::operational);
        output.close();
        // Closing an already closed output is safe.
        output.close();
    }
    assert(observed->open_calls == 3);
    assert(observed->resume_calls == 3);
    assert(observed->queue_calls == 3);
    assert(observed->close_calls == 6);

    // Re-initializing a closed output opens a new device.
    assert(output.initialize().kind() == audio_status_kind::operational);
    assert(observed->open_calls == 4);
    assert(observed->close_calls == 6);
    // Re-initializing an open output closes the previous device first, so no
    // device is opened twice and no handle is destroyed twice.
    assert(output.initialize().kind() == audio_status_kind::operational);
    assert(observed->open_calls == 5);
    assert(observed->close_calls == 7);
}

// The emulator keeps running when the host audio is unavailable, and the APU
// keeps producing samples.
void test_audio_failure_does_not_affect_emulation() {
    emulator_t emulator;
    emulator.bus().write(0xFF40, 0x91);
    emulator.bus().write(0xFF26, 0x80); // NR52: enable the APU
    emulator.bus().write(0xFF25, 0x80); // NR51: enable both channels

    auto backend = make_backend();
    auto* observed = backend.get();
    observed->open_succeeds = false;
    audio_output_t output{std::move(backend)};
    assert(output.initialize().kind() == audio_status_kind::unavailable);

    const auto cycles_before = emulator.cpu().cycles();
    emulator.run_cycles(20'000);
    assert(emulator.cpu().cycles() > cycles_before);

    // The APU still produces samples even though they are not played.
    const auto samples = emulator.bus().take_audio_samples();
    assert(!samples.empty());
    assert(output.submit(samples).kind() == audio_status_kind::unavailable);
    assert(observed->queue_calls == 0);
}

// The samples handed to the host are exactly the ones the APU produced.
void test_audio_samples_are_passed_through_unchanged() {
    emulator_t emulator;
    emulator.bus().write(0xFF40, 0x91);
    emulator.bus().write(0xFF26, 0x80);
    emulator.bus().write(0xFF25, 0x80);

    auto backend = make_backend();
    auto* observed = backend.get();
    audio_output_t output{std::move(backend)};
    assert(output.initialize().kind() == audio_status_kind::operational);

    emulator.run_cycles(20'000);
    const auto samples = emulator.bus().take_audio_samples();
    assert(!samples.empty());
    assert(output.submit(samples).kind() == audio_status_kind::operational);
    assert((observed->queued == samples));
}

// The real SDL backend reports a failure when no device can be opened. An
// unknown driver makes the failure deterministic and independent of the audio
// hardware of the host.
void test_sdl_audio_backend_reports_failure() {
    // Start from a stopped audio subsystem so that the driver hint is used.
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "gb-emulator-no-such-driver");
    audio_output_t output{std::make_unique<gb::sdl_audio_backend_t>()};
    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::unavailable);
    assert(status.operation() == "open playback device");
    assert(!status.error().empty());
    assert(!status.audible());
    // The failed device is not used again.
    assert(output.submit({1, 2}).kind() == audio_status_kind::unavailable);
}

// The real SDL backend opens a device, starts the stream, accepts samples and
// closes the device again. SDL's dummy driver is used so that the test does
// not depend on the audio hardware of the host.
void test_sdl_audio_backend_operates() {
    // Start from a stopped audio subsystem so that the driver hint is used.
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    audio_output_t output{std::make_unique<gb::sdl_audio_backend_t>()};
    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::operational);
    assert(status.audible());

    const std::vector<std::int16_t> samples{0, 0, 1024, -1024};
    assert(output.submit(samples).kind() == audio_status_kind::operational);
    assert(output.submit(samples).kind() == audio_status_kind::operational);

    // The device is closed exactly once and the output stays usable.
    output.close();
    assert(!output.status().audible());
}
} // namespace

int main() {
    test_audio_disabled_without_backend();
    test_audio_initialization_success();
    test_audio_initialization_failure();
    test_audio_resume_failure();
    test_audio_runtime_failure();
    test_audio_repeated_initialize_and_close();
    test_audio_failure_does_not_affect_emulation();
    test_audio_samples_are_passed_through_unchanged();
    test_sdl_audio_backend_reports_failure();
    test_sdl_audio_backend_operates();
    return 0;
}
