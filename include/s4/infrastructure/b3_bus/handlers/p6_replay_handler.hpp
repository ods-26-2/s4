#pragma once

#include <memory>
#include <string>

#include "s4/infrastructure/b3_bus/event_transport.hpp"
#include "s4/infrastructure/b3_bus/handlers/session_started_handler.hpp"
#include "s4/infrastructure/gstreamer/p6_replay_frame_source.hpp"

namespace ods::s4::infrastructure {

// Traduz os eventos do P6 para o buffer e para a fonte de replay local.
//
//   ods.session.started  -> RingBufferRAMFacade::onSessionStarted()
//                           + troca de arquivo/sessao na P6ReplayFrameSource
//   ods.p6.replay.state  -> play/pause/seek/speed/loop da fonte
//
// Registrado para os dois schemas. Em modo P4 ao vivo, o SessionStartedHandler
// original continua sendo usado; este handler so e montado no modo P6.
class P6ReplayHandler {
public:
    P6ReplayHandler(std::shared_ptr<RingBufferRAMFacade> buffer,
                    P6ReplayFrameSource* source,
                    std::string fallbackSourceId);

    void operator()(const std::string& topic, const B3Envelope& envelope);

private:
    SessionStartedHandler m_sessionHandler;
    P6ReplayFrameSource* m_source;
    std::string m_sourceId;
};

} // namespace ods::s4::infrastructure
