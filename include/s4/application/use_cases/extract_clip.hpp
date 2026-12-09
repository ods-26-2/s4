#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "s4/application/dtos/extracted_segment.hpp"
#include "s4/application/services/capture_buffer_reader.hpp"
#include "s4/application/services/media_muxer.hpp"
#include "s4/domain/entities/media_clip.hpp"
#include "s4/domain/repositories/file_storage.hpp"
#include "s4/domain/repositories/media_clip_repository.hpp"
#include "s4/domain/services/media_buffer_reader.hpp"
#include "s4/domain/value_objects/capture_window.hpp"
#include "s4/domain/value_objects/media_kind.hpp"
#include "s4/domain/value_objects/retention_policy.hpp"
#include "s4/domain/value_objects/time_window.hpp"

namespace ods::s4::application {

// S4.2 — Caso de uso: materializar o clipe de evidencia de um evento.
//
// Dois caminhos, porque ha dois relogios e dois formatos:
//
//   execute(...)              caminho legado: janela em system_clock, leitura
//                             por IMediaBufferReader, bytes concatenados.
//   executeCaptureWindow(...) caminho do fluxo real: janela em relogio de
//                             captura, espera do pos-evento e muxing para um
//                             container valido.
//
// executeCaptureWindow e o caminho do fluxo end-to-end. Ele so funciona se a
// infraestrutura injetar as duas portas (ICaptureBufferReader e IMediaMuxer);
// sem elas o caso de uso se recusa a servir o pedido, em vez de gravar um
// arquivo com extensao .mp4 que nao e MP4. execute() permanece para os testes
// antigos e para quem so tem o contrato de relogio de parede.
class ExtractClipUseCase {
public:
    ExtractClipUseCase(
        std::shared_ptr<domain::IMediaClipRepository> repository,
        std::shared_ptr<domain::IMediaBufferReader> buffer,
        std::shared_ptr<domain::IFileStorage> fileStorage
    );

    // Construtor do fluxo real: recebe as portas de captura e de muxing.
    ExtractClipUseCase(
        std::shared_ptr<domain::IMediaClipRepository> repository,
        std::shared_ptr<domain::IMediaBufferReader> buffer,
        std::shared_ptr<domain::IFileStorage> fileStorage,
        std::shared_ptr<ICaptureBufferReader> captureBuffer,
        std::shared_ptr<IMediaMuxer> muxer
    );

    domain::MediaClip execute(
        const std::string& eventId,
        const domain::TimeWindow& timeWindow,
        const std::string& destinationPath,
        const std::string& clipId = {}
    );

    // Janela em relogio de captura. waitTimeoutSeconds e o teto de espera pelo
    // pos-evento: enquanto a janela nao for alcancada, a thread do pedido
    // espera em vez de devolver um clipe sem a parte que importa.
    domain::MediaClip executeCaptureWindow(
        const std::string& eventId,
        const domain::CaptureWindow& window,
        const std::string& destinationPath,
        double waitTimeoutSeconds = 0.0,
        const std::string& clipId = {},
        domain::MediaKind mediaKind = domain::MediaKind::VideoClip,
        const CaptureSelector& selector = {}
    );

    // Recorte que ja chega como container pronto, fora do buffer: o trecho de
    // uma gravacao do P6 pedido por recording_id. Os bytes sao gravados como
    // estao; wallWindow e o instante ORIGINAL que o trecho mostra (o pedido
    // informa), nao a hora do recorte. Nao usa buffer nem muxer.
    domain::MediaClip executeReadyContainer(
        const std::string& eventId,
        const std::vector<std::uint8_t>& container,
        const domain::TimeWindow& wallWindow,
        const std::string& destinationPath,
        const std::string& clipId = {},
        domain::MediaKind mediaKind = domain::MediaKind::VideoClip
    );

    // S4.3: todo clipe nasce com o expires_at desta politica (o mesmo que os
    // handlers publicam em ods.s4.clip). Sem chamada, vale o padrao LGPD de 7 dias.
    void setRetentionPolicy(domain::RetentionPolicy policy) { m_retention = policy; }

    // Chamado depois que o clipe foi gravado e salvo no repositorio. O main
    // liga aqui o PurgeDaemon::requestSweep(): um clipe novo pode ter acabado
    // de passar o disco do gatilho de cota, e a varredura nao espera os 30 s.
    // Uma falha no aviso nunca desfaz o clipe ja gravado.
    void setOnClipSaved(std::function<void(const domain::MediaClip&)> callback) {
        m_onClipSaved = std::move(callback);
    }

    // Indica se o fluxo real esta disponivel (as duas portas injetadas).
    [[nodiscard]] bool supportsCaptureWindows() const noexcept {
        return m_captureBuffer != nullptr && m_muxer != nullptr;
    }

    [[nodiscard]] std::shared_ptr<ICaptureBufferReader> captureBuffer() const noexcept {
        return m_captureBuffer;
    }

private:
    std::shared_ptr<domain::IMediaClipRepository> m_repository;
    std::shared_ptr<domain::IMediaBufferReader> m_buffer;
    std::shared_ptr<domain::IFileStorage> m_fileStorage;
    std::shared_ptr<ICaptureBufferReader> m_captureBuffer;
    std::shared_ptr<IMediaMuxer> m_muxer;
    domain::RetentionPolicy m_retention{};
    std::function<void(const domain::MediaClip&)> m_onClipSaved;

    domain::MediaClip saveClip(const std::string& clipId, const std::string& eventId,
                               const std::string& path, const std::string& sha256Hash,
                               const domain::TimeWindow& window, domain::MediaKind kind);
};

} // namespace ods::s4::application
