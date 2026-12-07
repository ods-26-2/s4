#pragma once

#include <memory>
#include <mutex>
#include <string>

#include "s4/infrastructure/b3_bus/event_transport.hpp"
#include "s4/infrastructure/p6/p6_replay_timeline.hpp"

namespace ods::s4::infrastructure {

// Modo --p6-http-url: alimenta a linha do tempo do replay do P6.
//
//   ods.session.started (producer P6, mode REPLAY) -> passagem nova
//   ods.p6.replay.state                            -> ancora instante -> posicao
//
// Sessoes de outros componentes (P4 etc.) nao dizem respeito a esta entrada e
// sao ignoradas. O instante de cada mensagem e o captured_at do envelope (o
// P6 o preenche com o relogio de parede do envio); sem ele, o published_at.
class P6TimelineHandler {
public:
    explicit P6TimelineHandler(std::shared_ptr<P6ReplayTimeline> timeline);

    void operator()(const std::string& topic, const B3Envelope& envelope);

private:
    struct LogState {
        std::mutex mutex;
        std::string lastKey;
    };

    std::shared_ptr<P6ReplayTimeline> m_timeline;
    // Copiado junto com o handler (o router guarda uma copia): log de mudanca
    // de estado, nao de cada tique de 1 s.
    std::shared_ptr<LogState> m_log;
};

} // namespace ods::s4::infrastructure
