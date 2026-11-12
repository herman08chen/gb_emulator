#include "audio_output.h"

#include <utility>

namespace gb {

audio_status_t audio_status_t::disabled() noexcept {
    return audio_status_t{audio_status_kind::disabled, {}, {}};
}

audio_status_t audio_status_t::operational() noexcept {
    return audio_status_t{audio_status_kind::operational, {}, {}};
}

audio_status_t audio_status_t::unavailable(std::string operation, std::string error) {
    return audio_status_t{audio_status_kind::unavailable, std::move(operation), std::move(error)};
}

audio_status_t audio_status_t::failed(std::string operation, std::string error) {
    return audio_status_t{audio_status_kind::failed, std::move(operation), std::move(error)};
}

std::string audio_status_t::describe() const {
    switch (kind_) {
    case audio_status_kind::disabled:
        return "audio disabled";
    case audio_status_kind::operational:
        return "audio operational";
    case audio_status_kind::unavailable:
    case audio_status_kind::failed: {
        std::string text = kind_ == audio_status_kind::unavailable ? "audio unavailable"
                                                                   : "audio failed";
        if (!operation_.empty()) {
            text += " (" + operation_ + ")";
        }
        if (!error_.empty()) {
            text += ": " + error_;
        }
        return text;
    }
    }
    return "audio status unknown";
}

audio_output_t::audio_output_t(std::unique_ptr<audio_backend_t> backend) noexcept
    : backend_(std::move(backend)) {}

audio_output_t::~audio_output_t() {
    close();
}

audio_status_t audio_output_t::initialize() {
    if (!backend_) {
        status_ = audio_status_t::disabled();
        return status_;
    }
    if (open_) {
        // Re-initializing an open output closes the previous device first, so
        // that no device is opened twice and no handle is destroyed twice.
        backend_->close();
        open_ = false;
    }
    std::string error;
    if (!backend_->open(error)) {
        // A failed open leaves no handle behind: the backend is closed and no
        // device is kept, so a later cleanup cannot touch an invalid handle.
        backend_->close();
        open_ = false;
        status_ = audio_status_t::unavailable("open playback device", std::move(error));
        return status_;
    }
    open_ = true;
    if (!backend_->resume(error)) {
        // The device was opened but the stream did not start: close it again
        // so that no half-initialized device survives.
        backend_->close();
        open_ = false;
        status_ = audio_status_t::unavailable("resume audio stream", std::move(error));
        return status_;
    }
    status_ = audio_status_t::operational();
    return status_;
}

audio_status_t audio_output_t::submit(const std::vector<std::int16_t>& samples) {
    if (!open_ || backend_ == nullptr || !status_.audible()) {
        return status_;
    }
    if (samples.empty()) {
        return status_;
    }
    std::string error;
    if (!backend_->queue(samples.data(), samples.size(), error)) {
        // The device is gone: close it and stop using it. Later submissions
        // are ignored instead of addressing an invalid handle.
        backend_->close();
        open_ = false;
        status_ = audio_status_t::failed("queue audio samples", std::move(error));
    }
    return status_;
}

void audio_output_t::close() noexcept {
    if (backend_ != nullptr) {
        backend_->close();
    }
    open_ = false;
    if (status_.audible()) {
        status_ = audio_status_t::disabled();
    }
}

} // namespace gb
