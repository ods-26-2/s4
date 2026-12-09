#include "s4/infrastructure/b3_bus/capture_window_planner.hpp"

#include "s4/application/dtos/iso_time_utils.hpp"
#include "s4/domain/errors/domain_error.hpp"

namespace ods::s4::infrastructure {

namespace {

using domain::CaptureWindow;
using domain::Nanoseconds;

// Decide entre a janela pedida, a recusa imediata e o quadro mais recente.
// fallbackPre/fallbackPost dao a forma da janela ancorada no quadro mais
// recente quando a fonte parou.
PlannedWindow settle(
    const application::ICaptureBufferReader& buffer,
    const domain::BufferStats& stats,
    const CaptureWindow& requested,
    double fallbackPre,
    double fallbackPost
) {
    const bool overlapsBuffer = requested.endNs() >= stats.oldestCaptureTsNs &&
                                requested.startNs() <= stats.newestCaptureTsNs;
    if (!overlapsBuffer && buffer.sourceStalled()) {
        if (!buffer.anchorsStalledRequestsAtNewest()) {
            throw domain::WindowNotInBufferError(
                "the video source is stopped and has no video for the requested instant");
        }
        return {CaptureWindow::around(stats.newestCaptureTsNs, fallbackPre, fallbackPost), true};
    }
    if (requested.endNs() < stats.oldestCaptureTsNs) {
        throw domain::WindowNotInBufferError(
            "the requested instant is no longer in the ring buffer (window ends " +
            std::to_string(static_cast<double>(stats.oldestCaptureTsNs - requested.endNs()) /
                           domain::kNanosecondsPerSecond) +
            " s before the oldest frame)");
    }
    // Fim alem do quadro mais recente com a fonte viva: o pos-evento ainda
    // esta sendo capturado. O limite de post_s e checado na extracao.
    return {requested, false};
}

domain::BufferStats require_frames(const application::ICaptureBufferReader& buffer) {
    const domain::BufferStats stats = buffer.bufferStats();
    if (!stats.hasFrames) {
        // Mensagem vale para as duas fontes: ring buffer vazio, ou modo
        // --p6-http-url sem replay do P6 tocando.
        throw domain::WindowNotInBufferError(
            "no video in the buffer yet (no frames captured, or no P6 replay playing)");
    }
    return stats;
}

} // namespace

PlannedWindow plan_window_around(
    const application::ICaptureBufferReader& buffer,
    std::optional<WallClock> instant,
    double preSeconds,
    double postSeconds
) {
    const domain::BufferStats stats = require_frames(buffer);
    if (!instant) {
        return {CaptureWindow::around(stats.newestCaptureTsNs, preSeconds, postSeconds), false};
    }
    const Nanoseconds center = buffer.toCaptureTsNs(*instant);
    return settle(buffer, stats, CaptureWindow::around(center, preSeconds, postSeconds),
                  preSeconds, postSeconds);
}

PlannedWindow plan_window_between(
    const application::ICaptureBufferReader& buffer,
    WallClock start,
    WallClock end
) {
    const domain::BufferStats stats = require_frames(buffer);
    const CaptureWindow requested(buffer.toCaptureTsNs(start), buffer.toCaptureTsNs(end));
    return settle(buffer, stats, requested, requested.durationSeconds(), 0.0);
}

std::optional<WallClock> instant_field(const nlohmann::json& payload, const char* key) {
    if (!payload.is_object() || !payload.contains(key) || !payload[key].is_string()) {
        return std::nullopt;
    }
    return application::from_iso8601(payload[key].get<std::string>());
}

std::optional<double> seconds_since(const std::string& isoTimestamp) {
    const auto then = application::from_iso8601(isoTimestamp);
    if (!then) {
        return std::nullopt;
    }
    return std::chrono::duration<double>(std::chrono::system_clock::now() - *then).count();
}

} // namespace ods::s4::infrastructure
