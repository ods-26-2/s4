#include "s4/infrastructure/p6/p6_http_capture_source.hpp"

#include <iostream>
#include <thread>

#include "s4/infrastructure/retention/system_clock.hpp"

namespace ods::s4::infrastructure {

namespace {

using domain::Nanoseconds;

constexpr auto kWaitSlice = std::chrono::milliseconds(100);

} // namespace

P6HttpCaptureSource::P6HttpCaptureSource(
    std::shared_ptr<P6ReplayTimeline> timeline,
    std::shared_ptr<IP6RecordingClient> client,
    std::shared_ptr<domain::IClock> clock
) : m_timeline(std::move(timeline)),
    m_client(std::move(client)),
    m_clock(clock ? std::move(clock) : std::make_shared<SystemClock>()) {}

Nanoseconds P6HttpCaptureSource::nowNs() const {
    return toCaptureTsNs(m_clock->now());
}

std::chrono::system_clock::time_point P6HttpCaptureSource::toWallClock(Nanoseconds captureTsNs) const {
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds(captureTsNs)));
}

Nanoseconds P6HttpCaptureSource::toCaptureTsNs(std::chrono::system_clock::time_point wallClock) const {
    return static_cast<Nanoseconds>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(wallClock.time_since_epoch()).count());
}

Nanoseconds P6HttpCaptureSource::newestCaptureTsNs() const {
    const auto coverage = m_timeline->coverage(nowNs());
    return coverage.any ? coverage.newestNs : 0;
}

bool P6HttpCaptureSource::sourceStalled() const {
    return m_timeline->stalled(nowNs());
}

domain::BufferStats P6HttpCaptureSource::bufferStats() const {
    const auto coverage = m_timeline->coverage(nowNs());
    domain::BufferStats stats;
    // Nao ha arena nem quadros guardados: o video fica no P6. Os contadores
    // mostram o que o S4 recebeu do replay (estados), e a faixa e a que ele
    // sabe mapear para o arquivo.
    stats.framesStored = coverage.anchors;
    stats.framesIngestedTotal = coverage.statesReceived;
    stats.hasFrames = coverage.any;
    stats.oldestCaptureTsNs = coverage.oldestNs;
    stats.newestCaptureTsNs = coverage.newestNs;
    stats.sessionId = coverage.sessionId;
    return stats;
}

std::string P6HttpCaptureSource::activeSourceId() const {
    return m_timeline->coverage(nowNs()).sourceId;
}

application::ExtractedSegment P6HttpCaptureSource::extractCaptureWindow(
    const domain::CaptureWindow& window,
    double waitTimeoutSeconds
) {
    return extractCaptureWindowFor(window, waitTimeoutSeconds, {});
}

application::ExtractedSegment P6HttpCaptureSource::extractCaptureWindowFor(
    const domain::CaptureWindow& window,
    double waitTimeoutSeconds,
    const application::CaptureSelector& selector
) {
    // Como no ring buffer: fim alem de max_post a frente do momento mais
    // recente nao vai ser alcancado a tempo; recusa ja (OUT_OF_BUFFER/422).
    const auto current = m_timeline->coverage(nowNs());
    const auto maxPostNs = static_cast<Nanoseconds>(m_maxPostSeconds * domain::kNanosecondsPerSecond);
    if (current.any && window.endNs() - current.newestNs > maxPostNs) {
        throw domain::PostWindowTooLongError(
            "window ends " +
            std::to_string(static_cast<double>(window.endNs() - current.newestNs) /
                           domain::kNanosecondsPerSecond) +
            " s after the newest moment of the P6 replay; the maximum post_s is " +
            std::to_string(m_maxPostSeconds) + " s");
    }

    // O pos-evento ainda nao "tocou": espera o replay chegar ao fim da janela
    // (ou parar), como o ring buffer espera os quadros.
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(waitTimeoutSeconds > 0.0 ? waitTimeoutSeconds : 0.0));
    while (true) {
        const Nanoseconds now = nowNs();
        const auto coverage = m_timeline->coverage(now);
        if ((coverage.any && coverage.newestNs >= window.endNs()) || m_timeline->stalled(now) ||
            std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(kWaitSlice);
    }

    const Nanoseconds now = nowNs();
    const auto cut = m_timeline->plan(window.startNs(), window.endNs(), now,
                                      selector.sourceId, selector.sessionId);
    if (!cut) {
        // Diz o que o P6 tocava: e o que explica um evento sem video (o
        // cenario daquela camera nao estava em replay naquele horario).
        const auto playing = m_timeline->coverage(now);
        std::string message = selector.sourceId.empty()
            ? "no P6 replay covers the requested window"
            : "no P6 replay of source '" + selector.sourceId + "' covers the requested window";
        message += playing.any
            ? " (P6 is playing " + playing.recordingId + " from source '" + playing.sourceId + "')"
            : " (no P6 replay is playing)";
        std::cerr << "[S4/P6] " << message
                  << (selector.requestTag.empty() ? "" : " for " + selector.requestTag) << std::endl;
        throw domain::WindowNotInBufferError(message);
    }

    application::ExtractedSegment segment{
        domain::CaptureWindow(cut->startNs, cut->endNs), cut->sessionId, {},
        cut->truncatedAtStart, cut->truncatedAtEnd, {}};
    const auto started = std::chrono::steady_clock::now();
    segment.container = m_client->fetchCut(cut->recordingId, cut->startMs, cut->endMs);
    std::cerr << "[S4/P6] cut " << cut->recordingId << " [" << cut->startMs << ", " << cut->endMs
              << "] ms (source " << cut->sourceId << ", session " << cut->sessionId << ")"
              << (selector.requestTag.empty() ? "" : " for " + selector.requestTag)
              << ": " << segment.container.size()
              << " bytes in "
              << std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - started).count()
              << " ms"
              << (cut->truncatedAtStart || cut->truncatedAtEnd ? " (window cut to the replay pass)" : "")
              << std::endl;
    return segment;
}

std::vector<std::vector<std::uint8_t>> P6HttpCaptureSource::readWindow(TimePoint, TimePoint) const {
    throw domain::MediaBufferEmptyError(
        "the P6 input serves clips by capture window only; send pre/post_window_seconds "
        "instead of start_ms/end_ms");
}

std::vector<std::uint8_t> P6ContainerMuxer::mux(const application::ExtractedSegment& segment) {
    if (segment.container.empty()) {
        throw application::MediaMuxError("the P6 input delivers ready MP4 cuts; this segment has none");
    }
    return segment.container;
}

} // namespace ods::s4::infrastructure
