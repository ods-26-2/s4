#pragma once

#include <functional>
#include <memory>
#include <string>

#include "s4/application/use_cases/extract_clip.hpp"
#include "s4/domain/entities/media_clip.hpp"
#include "s4/domain/repositories/media_clip_repository.hpp"

namespace ods::s4::presentation {

class ClipDescriptorHttpServer {
public:
    explicit ClipDescriptorHttpServer(
        std::shared_ptr<domain::IMediaClipRepository> repository,
        std::shared_ptr<application::ExtractClipUseCase> clipUseCase = {},
        std::string mediaDir = {}
    );
    ~ClipDescriptorHttpServer();

    // Chamado depois que POST /api/v1/events grava um clipe. O main liga isto
    // ao barramento para publicar ods.s4.clip (a 6c publica todo clipe
    // concluido); o servidor HTTP nao conhece o Kafka. Uma falha aqui nao
    // desfaz o clipe nem muda a resposta HTTP. Configure antes de start().
    using ClipCreatedHandler = std::function<void(const domain::MediaClip&)>;
    void setOnClipCreated(ClipCreatedHandler handler);

    [[nodiscard]] bool bind(int port);
    [[nodiscard]] bool start();
    void stop();
    [[nodiscard]] int port() const;
    [[nodiscard]] bool running() const;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

} // namespace ods::s4::presentation