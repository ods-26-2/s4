#pragma once

#include <memory>
#include "s4/infrastructure/b3_bus/event_transport.hpp"
#include "s4/infrastructure/b3_bus/extraction_worker.hpp"
#include "s4/application/use_cases/extract_clip.hpp"
#include "s4/domain/repositories/media_clip_repository.hpp"

namespace ods::s4::infrastructure {

struct S2CaptureOptions {
    // Pre-rolagem e pos-evento em torno do instante do evento (started_at).
    double preSeconds{5.0};
    double postSeconds{5.0};
    // Teto da espera pelo pos-evento; com a fonte parada a espera sai antes.
    double waitTimeoutSeconds{20.0};
    // Evento mais velho que isto nao vira clipe: o video dele ja saiu do
    // buffer. E o que impede o S4 de reprocessar o historico do topico (o
    // consumidor comeca em "earliest") gravando clipes do instante errado.
    double maxEventAgeSeconds{60.0};
};

// ods.s2.event (CONFIRMED/UNCERTAIN em STARTED) -> ods.s4.clip.
//
// Na thread do consumidor so acontece o que e rapido: filtrar, deduplicar,
// descartar evento velho ou fora do buffer e decidir a janela no instante do
// evento. A extracao vai para o ExtractionWorker; sem worker (testes), roda ali.
class S2EventHandler {
public:
    S2EventHandler(std::shared_ptr<application::ExtractClipUseCase> extractClip,
                   std::shared_ptr<domain::IMediaClipRepository> repository,
                   std::shared_ptr<IEventTransport> transport,
                   std::string sourceId,
                   std::string mediaDir,
                   std::shared_ptr<ExtractionWorker> worker = nullptr,
                   S2CaptureOptions options = {});
    void operator()(const std::string& topic, const B3Envelope& envelope);

private:
    std::shared_ptr<application::ExtractClipUseCase> m_extractClip;
    std::shared_ptr<domain::IMediaClipRepository> m_repository;
    std::shared_ptr<IEventTransport> m_transport;
    std::string m_sourceId;
    std::string m_mediaDir;
    std::shared_ptr<ExtractionWorker> m_worker;
    S2CaptureOptions m_options;
};

} // namespace ods::s4::infrastructure
