#pragma once

#include <memory>
#include "s4/infrastructure/b3_bus/event_transport.hpp"
#include "s4/infrastructure/b3_bus/extraction_worker.hpp"
#include "s4/application/use_cases/extract_clip.hpp"
#include "s4/domain/repositories/media_clip_repository.hpp"

namespace ods::s4::infrastructure {

// ods.s4.capture.command -> ods.s4.capture.reply (na hora) + ods.s4.clip.
//
// Na thread do consumidor so acontece o que e rapido: decidir a janela (at,
// start_at/end_at), recusar o que o buffer nao cobre e responder o clip_id.
// A extracao, que espera o fim da janela, vai para o ExtractionWorker; sem
// worker (testes), roda ali mesmo.
class CaptureCommandHandler {
public:
    CaptureCommandHandler(std::shared_ptr<application::ExtractClipUseCase> extractClip,
                          std::shared_ptr<domain::IMediaClipRepository> repository,
                          std::shared_ptr<IEventTransport> transport,
                          std::string sourceId,
                          std::string mediaDir,
                          std::shared_ptr<ExtractionWorker> worker = nullptr);
    void operator()(const std::string& topic, const B3Envelope& envelope);

private:
    std::shared_ptr<application::ExtractClipUseCase> m_extractClip;
    std::shared_ptr<domain::IMediaClipRepository> m_repository;
    std::shared_ptr<IEventTransport> m_transport;
    std::string m_sourceId;
    std::string m_mediaDir;
    std::shared_ptr<ExtractionWorker> m_worker;
};

} // namespace ods::s4::infrastructure
