#include "s4/infrastructure/gstreamer/p6_replay_frame_source.hpp"

#include <cstdlib>
#include <iostream>

namespace ods::s4::infrastructure {

namespace {

domain::Nanoseconds milliseconds_to_ns(std::int64_t milliseconds) {
    return static_cast<domain::Nanoseconds>(milliseconds) * 1000000LL;
}

} // namespace

P6ReplayFrameSource::P6ReplayFrameSource(std::string sourceId, PathResolver resolver)
    : m_sourceId(std::move(sourceId)), m_resolver(std::move(resolver)) {}

P6ReplayFrameSource::~P6ReplayFrameSource() {
    stop();
}

void P6ReplayFrameSource::start(domain::FrameCallback onFrame) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_callback = std::move(onFrame);
    m_started = true;
    if (!m_pendingRecordingId.empty()) {
        ensureSourceLocked(m_pendingRecordingId, m_pendingSessionId, 0);
        m_pendingRecordingId.clear();
        m_pendingSessionId.clear();
    }
}

void P6ReplayFrameSource::stop() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_started = false;
    stopSourceLocked();
}

bool P6ReplayFrameSource::isRunning() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_source != nullptr && m_source->isRunning();
}

void P6ReplayFrameSource::stopSourceLocked() {
    if (m_source) {
        m_source->stop();
        m_source.reset();
    }
    m_currentRecordingId.clear();
    m_currentSessionId.clear();
}

void P6ReplayFrameSource::ensureSourceLocked(
    const std::string& recordingId,
    const std::string& sessionId,
    std::int64_t positionMs
) {
    if (recordingId.empty()) {
        return;
    }
    const std::string path = m_resolver ? m_resolver(recordingId) : std::string{};
    if (path.empty()) {
        std::cerr << "[S4/P6] recording not available locally: " << recordingId << '\n';
        return;
    }

    stopSourceLocked();

    // A sessao oficial vem do P6; sem ela, o recording_id identifica o trecho.
    const std::string frameSession = sessionId.empty() ? recordingId : sessionId;
    auto source = std::make_unique<GStreamerAppsinkFrameSource>(
        GStreamerAppsinkFrameSource::fileReplayH264Pipeline(path, true),
        frameSession,
        m_loop,
        true
    );
    try {
        source->start(m_callback);
    } catch (const std::exception& error) {
        std::cerr << "[S4/P6] cannot start replay of " << recordingId
                  << " (" << path << "): " << error.what() << '\n';
        return;
    }

    m_source = std::move(source);
    m_currentRecordingId = recordingId;
    m_currentSessionId = frameSession;
    m_positionMs = positionMs;

    if (m_paused) {
        m_source->setPaused(true);
    }
    if (m_speed != 1.0) {
        m_source->setRate(m_speed);
    }
    if (positionMs > 0) {
        m_source->seekTo(milliseconds_to_ns(positionMs));
    }
    std::cerr << "[S4/P6] replay source ready: " << recordingId
              << " session=" << frameSession
              << " position_ms=" << positionMs << '\n';
}

void P6ReplayFrameSource::onSessionStarted(
    const std::string& recordingId,
    const std::string& sessionId,
    const std::string& reason
) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (recordingId.empty()) {
        return;
    }
    if (!m_started) {
        m_pendingRecordingId = recordingId;
        m_pendingSessionId = sessionId;
        return;
    }
    // Toda troca de sessao (START/SEEK/LOOP/RESTART) recria o pipeline para
    // que os quadros carreguem o session_id novo. O estado que vem em seguida
    // ajusta posicao e velocidade.
    std::cerr << "[S4/P6] ods.session.started: reason=" << reason
              << " recording=" << recordingId << '\n';
    ensureSourceLocked(recordingId, sessionId, 0);
}

void P6ReplayFrameSource::onState(
    const std::string& recordingId,
    const std::string& sessionId,
    const std::string& state,
    std::int64_t positionMs,
    double speed,
    bool loop
) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_started) {
        if (!recordingId.empty()) {
            m_pendingRecordingId = recordingId;
            m_pendingSessionId = sessionId;
        }
        return;
    }

    const bool playing = state == "PLAYING";
    const bool stopped = state == "STOPPED";
    if (!playing && !stopped && state != "PAUSED") {
        return;
    }

    if (playing) {
        if (!m_source || recordingId != m_currentRecordingId) {
            ensureSourceLocked(recordingId, sessionId, positionMs);
        } else {
            if (m_paused) {
                m_source->setPaused(false);
                m_paused = false;
            }
            if (speed > 0.0 && (speed > m_speed + 1e-6 || speed < m_speed - 1e-6)) {
                m_speed = speed;
                m_source->setRate(speed);
            }
            if (loop != m_loop) {
                m_loop = loop;
                m_source->setLoop(loop);
            }
            const std::int64_t drift = positionMs > m_positionMs
                ? positionMs - m_positionMs
                : m_positionMs - positionMs;
            if (drift > 2000) {
                m_source->seekTo(milliseconds_to_ns(positionMs));
            }
        }
        m_positionMs = positionMs;
        if (speed > 0.0) m_speed = speed;
        m_loop = loop;
        return;
    }

    if (m_source) {
        m_source->setPaused(true);
    }
    m_paused = true;
    m_positionMs = positionMs;
}

} // namespace ods::s4::infrastructure
