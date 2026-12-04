#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "s4/domain/services/frame_source.hpp"
#include "s4/infrastructure/gstreamer/appsink_frame_source.hpp"

namespace ods::s4::infrastructure {

// Fonte de replay controlada pelo P6 (TRA-2) via barramento B3.
//
// O P6 nao envia pixels pelo Kafka: ele publica a sessao (ods.session.started)
// e o estado (ods.p6.replay.state), enquanto o arquivo do cenario fica no
// bucket GCS montado no S4. Esta fonte resolve recording_id -> arquivo local,
// abre o MP4 e obedece START/SEEK/PAUSE/RESUME/SPEED/LOOP/STOP.
//
// Ela encapsula uma GStreamerAppsinkFrameSource e troca o pipeline quando o
// cenario muda. A sessao oficial do P6 e repassada em cada quadro, para que o
// clipe do S4 carregue o mesmo session_id anunciado no barramento.
class P6ReplayFrameSource : public domain::IFrameSource {
public:
    // recording_id -> caminho local do MP4 (o main monta o cache/GCSFuse).
    using PathResolver = std::function<std::string(const std::string&)>;

    P6ReplayFrameSource(std::string sourceId, PathResolver resolver);
    ~P6ReplayFrameSource() override;

    P6ReplayFrameSource(const P6ReplayFrameSource&) = delete;
    P6ReplayFrameSource& operator=(const P6ReplayFrameSource&) = delete;

    // --- IFrameSource -------------------------------------------------------
    void start(domain::FrameCallback onFrame) override;
    void stop() override;
    [[nodiscard]] bool isRunning() const override;

    // --- comandos do P6 -----------------------------------------------------
    // reason: START, SEEK, LOOP, RESTART, RECONNECT (como no contrato 6c).
    void onSessionStarted(const std::string& recordingId,
                          const std::string& sessionId,
                          const std::string& reason);

    // state: PLAYING, PAUSED, STOPPED.
    void onState(const std::string& recordingId,
                 const std::string& sessionId,
                 const std::string& state,
                 std::int64_t positionMs,
                 double speed,
                 bool loop);

private:
    void ensureSourceLocked(const std::string& recordingId,
                            const std::string& sessionId,
                            std::int64_t positionMs);
    void stopSourceLocked();

    mutable std::mutex m_mutex;
    std::string m_sourceId;
    PathResolver m_resolver;
    domain::FrameCallback m_callback;
    std::unique_ptr<GStreamerAppsinkFrameSource> m_source;
    std::string m_currentRecordingId;
    std::string m_currentSessionId;
    std::int64_t m_positionMs{0};
    double m_speed{1.0};
    bool m_loop{false};
    bool m_paused{false};
    bool m_started{false};
    std::string m_pendingRecordingId;
    std::string m_pendingSessionId;
};

} // namespace ods::s4::infrastructure
