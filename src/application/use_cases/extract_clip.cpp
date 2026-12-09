#include "s4/application/use_cases/extract_clip.hpp"

#include "s4/infrastructure/hashing/sha256_hasher.hpp"

#ifdef _WIN32
#include <rpc.h>
#else
#include <uuid/uuid.h>
#endif

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace ods::s4::application {

namespace {

std::string generate_clip_id() {
#ifdef _WIN32
    UUID uuid;
    UuidCreate(&uuid);
    RPC_CSTR str;
    UuidToStringA(&uuid, &str);
    std::string s(reinterpret_cast<char*>(str));
    RpcStringFreeA(&str);
    return s;
#else
    uuid_t uuid;
    char buffer[37];
    uuid_generate_random(uuid);
    uuid_unparse_lower(uuid, buffer);
    return std::string(buffer);
#endif
}

} // namespace

ExtractClipUseCase::ExtractClipUseCase(
    std::shared_ptr<domain::IMediaClipRepository> repository,
    std::shared_ptr<domain::IMediaBufferReader> buffer,
    std::shared_ptr<domain::IFileStorage> fileStorage
) : m_repository(std::move(repository)),
    m_buffer(std::move(buffer)),
    m_fileStorage(std::move(fileStorage)) {}

ExtractClipUseCase::ExtractClipUseCase(
    std::shared_ptr<domain::IMediaClipRepository> repository,
    std::shared_ptr<domain::IMediaBufferReader> buffer,
    std::shared_ptr<domain::IFileStorage> fileStorage,
    std::shared_ptr<ICaptureBufferReader> captureBuffer,
    std::shared_ptr<IMediaMuxer> muxer
) : m_repository(std::move(repository)),
    m_buffer(std::move(buffer)),
    m_fileStorage(std::move(fileStorage)),
    m_captureBuffer(std::move(captureBuffer)),
    m_muxer(std::move(muxer)) {}

domain::MediaClip ExtractClipUseCase::execute(
    const std::string& eventId,
    const domain::TimeWindow& timeWindow,
    const std::string& destinationPath,
    const std::string& clipId
) {
    const auto frames = m_buffer->readWindow(timeWindow.startTime(), timeWindow.endTime());
    if (frames.empty()) {
        throw domain::MediaBufferEmptyError("no frames available in the requested time window");
    }

    std::vector<std::uint8_t> payload;
    std::size_t totalSize = 0;
    for (const auto& frame : frames) {
        totalSize += frame.size();
    }
    payload.reserve(totalSize);
    for (const auto& frame : frames) {
        payload.insert(payload.end(), frame.begin(), frame.end());
    }

    m_fileStorage->write(destinationPath, payload);
    const std::string sha256Hash = infrastructure::compute_sha256_hex(payload);

    return saveClip(clipId, eventId, destinationPath, sha256Hash, timeWindow,
                    domain::media_kind_of(destinationPath));
}

domain::MediaClip ExtractClipUseCase::executeCaptureWindow(
    const std::string& eventId,
    const domain::CaptureWindow& window,
    const std::string& destinationPath,
    double waitTimeoutSeconds,
    const std::string& clipId,
    domain::MediaKind mediaKind,
    const CaptureSelector& selector
) {
    if (!supportsCaptureWindows()) {
        // Falhar e melhor que o caminho legado: o legado gravaria bytes
        // Annex-B com extensao .mp4, que e exatamente o defeito que esta
        // entrega vem para remover.
        throw MediaMuxError(
            "capture-window extraction requires an ICaptureBufferReader and an IMediaMuxer"
        );
    }

    // A espera pelo fim da janela acontece DENTRO da porta: o pos-evento ainda
    // esta sendo capturado quando o pedido chega.
    const ExtractedSegment segment =
        m_captureBuffer->extractCaptureWindowFor(window, waitTimeoutSeconds, selector);
    // Fonte que ja entrega o container pronto (o recorte MP4 do P6): nao ha
    // quadros para muxar, e a janela do descritor e a que ela cobriu.
    const bool readyContainer = !segment.container.empty();
    if (segment.frames.empty() && !readyContainer) {
        throw domain::MediaBufferEmptyError("no frames available in the requested capture window");
    }

    // O muxer e quem decide o container. Se o segmento nao virar um MP4 valido,
    // o pedido falha em vez de deixar um arquivo com o nome errado em disco.
    const std::vector<std::uint8_t> container = m_muxer->mux(segment);
    if (container.empty()) {
        throw MediaMuxError("muxer produced an empty container");
    }

    m_fileStorage->write(destinationPath, container);
    const std::string sha256Hash = infrastructure::compute_sha256_hex(container);

    // O descritor e em relogio de parede (ISO-8601 do evento), mas a janela
    // pedida vive no relogio de captura. A conversao fica na porta.
    const domain::CaptureWindow& covered = readyContainer ? segment.requestedWindow : window;
    const domain::TimeWindow wallWindow(
        m_captureBuffer->toWallClock(covered.startNs()),
        m_captureBuffer->toWallClock(covered.endNs())
    );

    return saveClip(clipId, eventId, destinationPath, sha256Hash, wallWindow, mediaKind);
}

domain::MediaClip ExtractClipUseCase::executeReadyContainer(
    const std::string& eventId,
    const std::vector<std::uint8_t>& container,
    const domain::TimeWindow& wallWindow,
    const std::string& destinationPath,
    const std::string& clipId,
    domain::MediaKind mediaKind
) {
    if (container.empty()) {
        throw MediaMuxError("ready container is empty");
    }
    m_fileStorage->write(destinationPath, container);
    const std::string sha256Hash = infrastructure::compute_sha256_hex(container);
    return saveClip(clipId, eventId, destinationPath, sha256Hash, wallWindow, mediaKind);
}

domain::MediaClip ExtractClipUseCase::saveClip(
    const std::string& clipId,
    const std::string& eventId,
    const std::string& path,
    const std::string& sha256Hash,
    const domain::TimeWindow& window,
    domain::MediaKind kind
) {
    const auto createdAt = std::chrono::system_clock::now();
    domain::MediaClip clip(
        clipId.empty() ? generate_clip_id() : clipId,
        eventId,
        path,
        sha256Hash,
        window,
        true,
        false,
        createdAt,
        {},
        kind,
        m_retention.expiryFor(kind, createdAt)
    );
    m_repository->save(clip);
    if (m_onClipSaved) {
        try {
            m_onClipSaved(clip);
        } catch (const std::exception&) {
            // O clipe ja esta em disco e no banco; o aviso e so um atalho.
        }
    }
    return clip;
}

} // namespace ods::s4::application
