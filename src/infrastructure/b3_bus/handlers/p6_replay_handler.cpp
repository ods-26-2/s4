#include "s4/infrastructure/b3_bus/handlers/p6_replay_handler.hpp"

#include <nlohmann/json.hpp>

namespace ods::s4::infrastructure {

P6ReplayHandler::P6ReplayHandler(
    std::shared_ptr<RingBufferRAMFacade> buffer,
    P6ReplayFrameSource* source,
    std::string fallbackSourceId
) : m_sessionHandler(std::move(buffer)),
    m_source(source),
    m_sourceId(std::move(fallbackSourceId)) {}

void P6ReplayHandler::operator()(
    const std::string& topic,
    const B3Envelope& envelope
) {
    const auto& payload = envelope.payload;

    if (envelope.schema == "ods.session.started") {
        // So as sessoes do P6 dizem respeito a esta fonte: o marcador de outro
        // componente (ex.: P4) zeraria o buffer e os quadros do replay em
        // andamento seriam rejeitados como "sessao encerrada".
        if (envelope.producer != "P6") {
            return;
        }
        // Primeiro o buffer (zera no SEEK/LOOP/RESTART), depois a fonte.
        m_sessionHandler(topic, envelope);
        const std::string recordingId = payload.value("recording_id", "");
        const std::string sessionId = envelope.sessionId
            ? *envelope.sessionId
            : payload.value("session_id", "");
        const std::string reason = payload.value("reason", "START");
        if (m_source) {
            m_source->onSessionStarted(recordingId, sessionId, reason);
        }
        return;
    }

    if (envelope.schema != "ods.p6.replay.state") {
        return;
    }

    const std::string recordingId = payload.value("recording_id", "");
    const std::string sessionId = envelope.sessionId
        ? *envelope.sessionId
        : payload.value("session_id", "");
    const std::string state = payload.value("state", "");
    const std::int64_t positionMs = payload.value("position_ms", static_cast<std::int64_t>(0));
    const double speed = payload.value("speed_factor", 1.0);
    const bool loop = payload.value("loop", false);
    if (m_source) {
        m_source->onState(recordingId, sessionId, state, positionMs, speed, loop);
    }
    (void)m_sourceId;
}

} // namespace ods::s4::infrastructure
