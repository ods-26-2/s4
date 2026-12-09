#include "s4/infrastructure/b3_bus/handlers/capture_command_handler.hpp"
#include "s4/infrastructure/b3_bus/capture_window_planner.hpp"
#include "s4/infrastructure/b3_bus/clip_payload.hpp"
#include "s4/domain/value_objects/capture_window.hpp"
#include "s4/domain/errors/domain_error.hpp"
#include "s4/domain/value_objects/time_window.hpp"
#include "s4/application/dtos/iso_time_utils.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#ifdef _WIN32
#include <rpc.h>
#else
#include <uuid/uuid.h>
#endif

namespace ods::s4::infrastructure {

namespace {

// Janelas padrao quando o comando nao traz o instante (comportamento anterior).
constexpr double kClipPreSeconds = 5.0;
constexpr double kClipPostSeconds = 5.0;
constexpr double kSnapshotHalfSeconds = 0.5;
// Teto da espera pelo fim da janela; com a fonte parada a espera sai antes.
constexpr double kWaitTimeoutSeconds = 10.0;

std::string gen_clip_id() {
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

void publish_reply(const std::shared_ptr<IEventTransport>& transport,
                   const std::string& commandMessageId,
                   const std::string& sessionId,
                   const nlohmann::json& payload) {
    if (!transport) return;
    B3Envelope reply;
    reply.messageType = "reply";
    reply.messageId = generate_message_id();
    reply.schema = "ods.s4.capture.reply";
    reply.schemaVersion = "1.0";
    reply.producer = "S4";
    reply.publishedAt = now_iso8601_utc();
    if (!sessionId.empty()) reply.sessionId = normalize_uuid(sessionId);
    if (!commandMessageId.empty()) reply.correlationId = commandMessageId;
    reply.payload = payload;
    transport->publish("ods.s4.capture.reply", reply);
}

void publish_error(const std::shared_ptr<IEventTransport>& transport,
                   const std::string& commandMessageId,
                   const char* code,
                   const std::string& message) {
    // Sem message_id nao ha a quem correlacionar o erro.
    if (commandMessageId.empty()) return;
    publish_reply(transport, commandMessageId, {},
                  {{"status", "ERROR"}, {"error", {{"code", code}, {"message", message}}}});
}

std::string describe_age(const std::string& publishedAt) {
    const auto age = seconds_since(publishedAt);
    if (!age) return "?";
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << *age << " s";
    return out.str();
}

// Tudo o que a extracao precisa, copiado: o pedido roda na thread do
// ExtractionWorker, depois que o handler ja voltou para o consumidor.
struct CaptureJob {
    std::shared_ptr<application::ExtractClipUseCase> extractClip;
    std::shared_ptr<IEventTransport> transport;
    domain::CaptureWindow window;
    domain::MediaKind kind;
    std::string clipId;
    std::string eventId;
    std::string outputPath;
    std::string mediaDir;
    std::string commandMessageId;
    ClipEventContext context;
    // Camera/sessao pedidas no comando: o recorte so sai do video dessa fonte.
    application::CaptureSelector selector;

    void operator()() const {
        const auto started = std::chrono::steady_clock::now();
        try {
            std::filesystem::create_directories(mediaDir);
            // Sem event_id no comando o clipe e gravado SEM evento: o
            // descritor (aqui e no clip.query.reply) traz event_id null.
            const auto clip = extractClip->executeCaptureWindow(
                eventId, window, outputPath, kWaitTimeoutSeconds, clipId, kind, selector);
            if (transport) transport->publish("ods.s4.clip", clip_event_envelope(clip, context));
            std::cerr << "[S4] capture clip written: clip_id=" << clipId << " in "
                      << std::fixed << std::setprecision(1)
                      << std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
                      << " s" << std::endl;
        } catch (const domain::OutOfBufferError& e) {
            publish_error(transport, commandMessageId, domain::OutOfBufferError::kCode, e.what());
        } catch (const domain::MediaBufferEmptyError& e) {
            // Nenhum quadro na janela: o pedido nao pode ser atendido pelo buffer.
            publish_error(transport, commandMessageId, domain::OutOfBufferError::kCode, e.what());
        } catch (const std::exception& e) {
            publish_error(transport, commandMessageId, "DISK_FULL", e.what());
        }
    }
};

// Recorte direto de uma gravacao do P6. O teto evita baixar a gravacao
// inteira por engano: um clipe de evidencia tem segundos, nao minutos.
constexpr std::int64_t kMaxRecordingCutMs = 300000;

// Milissegundos dentro da gravacao: numero >= 0 (ate ~31 anos, para a
// conversao nunca estourar). nullopt se ausente ou invalido.
std::optional<std::int64_t> recording_ms(const nlohmann::json& payload, const char* key) {
    if (!payload.contains(key) || !payload[key].is_number()) {
        return std::nullopt;
    }
    const double value = payload[key].get<double>();
    if (!std::isfinite(value) || value < 0.0 || value > 1e12) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(std::llround(value));
}

bool same_camera(const std::string& a, const std::string& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
               return std::tolower(x) == std::tolower(y);
           });
}

// O trecho da gravacao, na thread do ExtractionWorker: pedir ao P6 pode
// levar segundos (o ffmpeg corta o arquivo).
struct RecordingCutJob {
    std::shared_ptr<application::ExtractClipUseCase> extractClip;
    std::shared_ptr<IP6RecordingClient> recordings;
    std::shared_ptr<IEventTransport> transport;
    std::string recordingId;
    std::int64_t startMs{0};
    std::int64_t endMs{0};
    domain::TimeWindow wallWindow;
    std::string clipId;
    std::string eventId;
    std::string outputPath;
    std::string mediaDir;
    std::string commandMessageId;
    ClipEventContext context;

    void operator()() const {
        const auto started = std::chrono::steady_clock::now();
        try {
            std::filesystem::create_directories(mediaDir);
            const auto bytes = recordings->fetchCut(recordingId, startMs, endMs);
            const auto clip = extractClip->executeReadyContainer(
                eventId, bytes, wallWindow, outputPath, clipId, domain::MediaKind::VideoClip);
            if (transport) transport->publish("ods.s4.clip", clip_event_envelope(clip, context));
            std::cerr << "[S4/P6] recording cut " << recordingId << " [" << startMs << ", " << endMs
                      << "] ms (source " << context.sourceId << ") for command=" << commandMessageId
                      << " clip_id=" << clipId << " event_id=" << (eventId.empty() ? "-" : eventId)
                      << ": " << bytes.size() << " bytes in " << std::fixed << std::setprecision(1)
                      << std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
                      << " s" << std::endl;
        } catch (const domain::MediaBufferEmptyError& e) {
            // P6UnavailableError: o P6 nao entregou o trecho.
            publish_error(transport, commandMessageId, domain::OutOfBufferError::kCode, e.what());
        } catch (const std::exception& e) {
            publish_error(transport, commandMessageId, "DISK_FULL", e.what());
        }
    }
};

} // namespace

CaptureCommandHandler::CaptureCommandHandler(std::shared_ptr<application::ExtractClipUseCase> extractClip,
                                             std::shared_ptr<domain::IMediaClipRepository> repository,
                                             std::shared_ptr<IEventTransport> transport,
                                             std::string sourceId,
                                             std::string mediaDir,
                                             std::shared_ptr<ExtractionWorker> worker,
                                             std::shared_ptr<IP6RecordingClient> recordings)
    : m_extractClip(std::move(extractClip)),
      m_repository(std::move(repository)),
      m_transport(std::move(transport)),
      m_sourceId(std::move(sourceId)),
      m_mediaDir(std::move(mediaDir)),
      m_worker(std::move(worker)),
      m_recordings(std::move(recordings)) {}

void CaptureCommandHandler::handleRecordingCut(const B3Envelope& envelope,
                                               const std::string& mediaType,
                                               const std::string& eventId,
                                               const std::string& sessionId,
                                               const std::string& requestedSourceId) {
    const auto& p = envelope.payload;
    const auto refuse = [&](const char* code, const std::string& message) {
        std::cerr << "[S4] capture.command " << envelope.messageId << " refused (" << code
                  << "): " << message << std::endl;
        publish_error(m_transport, envelope.messageId, code, message);
    };
    const char* outOfBuffer = domain::OutOfBufferError::kCode;

    if (!m_recordings) {
        refuse("SOURCE_NOT_FOUND", "recording_id cuts need the S4 in P6 mode (--p6-http-url)");
        return;
    }
    if (!p["recording_id"].is_string() || p["recording_id"].get<std::string>().empty()) {
        refuse(outOfBuffer, "recording_id must be a non-empty string");
        return;
    }
    const std::string recordingId = p["recording_id"].get<std::string>();
    if (mediaType != "CLIP") {
        refuse(outOfBuffer, "recording_id cuts support media_type CLIP only");
        return;
    }
    const auto startMs = recording_ms(p, "recording_start_ms");
    const auto endMs = recording_ms(p, "recording_end_ms");
    if (!startMs || !endMs || *endMs <= *startMs) {
        refuse(outOfBuffer, "recording_start_ms and recording_end_ms (milliseconds into the recording, "
                            "start < end) are required with recording_id");
        return;
    }
    if (*endMs - *startMs > kMaxRecordingCutMs) {
        refuse(outOfBuffer, "recording cut longer than " + std::to_string(kMaxRecordingCutMs) + " ms");
        return;
    }
    const auto startAt = instant_field(p, "start_at");
    const auto endAt = instant_field(p, "end_at");
    if (!startAt || !endAt || *endAt <= *startAt) {
        refuse(outOfBuffer, "start_at and end_at (the original instants the cut shows, start_at < end_at) "
                            "are required with recording_id");
        return;
    }

    // A gravacao existe e e da camera pedida? Sem isso o S4 voltaria a ligar
    // ao evento o video de outra camera.
    P6RecordingInfo info;
    try {
        info = m_recordings->describeRecording(recordingId);
    } catch (const P6RecordingNotFoundError& e) {
        refuse("SOURCE_NOT_FOUND", e.what());
        return;
    } catch (const std::exception& e) {
        refuse(outOfBuffer, std::string("P6 did not describe the recording: ") + e.what());
        return;
    }
    if (!requestedSourceId.empty() && !info.sourceId.empty() &&
        !same_camera(requestedSourceId, info.sourceId)) {
        refuse("SOURCE_NOT_FOUND", "recording '" + recordingId + "' is from camera '" + info.sourceId +
                                       "', not '" + requestedSourceId + "'");
        return;
    }
    std::int64_t cutEnd = *endMs;
    WallClock wallEnd = *endAt;
    if (info.durationMs > 0) {
        if (*startMs >= info.durationMs) {
            refuse(outOfBuffer, "recording_start_ms " + std::to_string(*startMs) +
                                    " is past the end of recording '" + recordingId + "' (" +
                                    std::to_string(info.durationMs) + " ms)");
            return;
        }
        if (cutEnd > info.durationMs) {
            // O P6 recusa (422) um fim alem do arquivo: corta no fim, e o
            // descritor encurta o mesmo tanto.
            const std::int64_t trimmed = cutEnd - info.durationMs;
            cutEnd = info.durationMs;
            wallEnd -= std::chrono::milliseconds(trimmed);
            if (wallEnd <= *startAt) {
                wallEnd = *startAt + std::chrono::milliseconds(cutEnd - *startMs);
            }
            std::cerr << "[S4] capture.command " << envelope.messageId << ": recording_end_ms trimmed by "
                      << trimmed << " ms to the end of " << recordingId << std::endl;
        }
    }
    // Rotulo do clipe: a camera como o P6 a registra (o A3 filtra por "VER6").
    const std::string label = !info.sourceId.empty() ? info.sourceId
                            : !requestedSourceId.empty() ? requestedSourceId
                                                         : m_sourceId;
    const std::string clipId = gen_clip_id();
    std::cerr << "[S4] capture.command " << envelope.messageId << ": recording cut " << recordingId << " ["
              << *startMs << ", " << cutEnd << "] ms of camera " << label << ", original instant "
              << application::to_iso8601(*startAt) << " -> " << application::to_iso8601(wallEnd)
              << ", event_id=" << (eventId.empty() ? "-" : eventId) << ", clip_id=" << clipId << std::endl;

    publish_reply(m_transport, envelope.messageId, sessionId, {{"status", "OK"}, {"clip_id", clipId}});
    RecordingCutJob job{
        m_extractClip, m_recordings, m_transport, recordingId, *startMs, cutEnd,
        domain::TimeWindow(*startAt, wallEnd), clipId, eventId,
        (std::filesystem::path(m_mediaDir) / (clipId + ".mp4")).string(), m_mediaDir,
        envelope.messageId,
        ClipEventContext{label, sessionId, envelope.messageId, envelope.capturedAt}};
    if (!m_worker) {
        job();
    } else if (!m_worker->submit(job)) {
        std::cerr << "[S4] capture queue full; command " << envelope.messageId << " dropped" << std::endl;
        publish_error(m_transport, envelope.messageId, outOfBuffer, "capture queue is full; try again");
    }
}

void CaptureCommandHandler::operator()(const std::string& topic, const B3Envelope& envelope) {
    (void)topic;
    if (envelope.messageType != "command") return;
    try {
        const auto& p = envelope.payload;
        // source_id pedido no comando (vazio = qualquer fonte). O rotulo do
        // clipe sem source_id e a camera da fonte ativa, ou --camera.
        const std::string requestedSourceId =
            p.contains("source_id") && p["source_id"].is_string() ? p["source_id"].get<std::string>()
                                                                  : std::string{};
        std::string sourceId = requestedSourceId.empty() ? m_sourceId : requestedSourceId;
        const std::string mediaType = p.value("media_type", "CLIP");
        const bool snapshot = mediaType == "SNAPSHOT";
        std::string eventId;
        if (p.contains("event_id") && !p["event_id"].is_null()) eventId = p["event_id"].get<std::string>();
        std::string sessionId;
        if (envelope.sessionId) {
            sessionId = *envelope.sessionId;
        } else if (p.contains("session_id") && p["session_id"].is_string()) {
            sessionId = p["session_id"].get<std::string>();
        }
        std::cerr << "[S4] capture.command " << envelope.messageId << " from " << envelope.producer
                  << " (" << mediaType << "), " << describe_age(envelope.publishedAt)
                  << " after published_at" << std::endl;

        // Trecho de uma gravacao do P6, sem replay: outro caminho.
        if (p.contains("recording_id") && !p["recording_id"].is_null()) {
            handleRecordingCut(envelope, mediaType, eventId, sessionId, requestedSourceId);
            return;
        }

        const std::string clipId = gen_clip_id();
        const nlohmann::json okPayload = {{"status", "OK"}, {"clip_id", clipId}};
        if (!m_extractClip || !m_extractClip->supportsCaptureWindows() ||
            !m_extractClip->captureBuffer()) {
            publish_reply(m_transport, envelope.messageId, sessionId, okPayload);
            return;
        }
        const auto buffer = m_extractClip->captureBuffer();
        if (requestedSourceId.empty()) {
            const std::string active = buffer->activeSourceId();
            if (!active.empty()) sourceId = active;
        }
        const std::string requestedSessionId = sessionId;

        // 6c: at (SNAPSHOT) e start_at/end_at (CLIP) dizem QUAL instante
        // capturar. Antes eram ignorados e valia o quadro mais recente quando o
        // comando chegava — a foto do A2 saiu 26 s depois da leitura do cracha.
        std::optional<PlannedWindow> plan;
        try {
            if (snapshot) {
                plan = plan_window_around(*buffer, instant_field(p, "at"),
                                          kSnapshotHalfSeconds, kSnapshotHalfSeconds);
            } else {
                const auto start = instant_field(p, "start_at");
                const auto end = instant_field(p, "end_at");
                plan = (start && end)
                    ? plan_window_between(*buffer, *start, *end)
                    : plan_window_around(*buffer, std::nullopt, kClipPreSeconds, kClipPostSeconds);
            }
        } catch (const domain::OutOfBufferError& e) {
            // Recusa na hora, numa resposta so, sem prometer um clip_id.
            publish_error(m_transport, envelope.messageId, domain::OutOfBufferError::kCode, e.what());
            return;
        } catch (const domain::InvalidTimeWindowError& e) {
            publish_error(m_transport, envelope.messageId, domain::OutOfBufferError::kCode,
                          std::string("end_at must be after start_at: ") + e.what());
            return;
        }
        if (plan->anchoredAtNewestFrame) {
            std::cerr << "[S4] capture.command " << envelope.messageId
                      << ": video source stopped and the requested instant is not in the buffer;"
                         " using the newest frames" << std::endl;
        }

        // 6c: { "status": "OK", "clip_id": ... } IMEDIATAMENTE; o descritor
        // completo vem depois por ods.s4.clip.
        publish_reply(m_transport, envelope.messageId, sessionId, okPayload);

        if (sessionId.empty()) {
            sessionId = buffer->bufferStats().sessionId;
        }
        CaptureJob job{
            m_extractClip, m_transport, plan->window,
            snapshot ? domain::MediaKind::Snapshot : domain::MediaKind::VideoClip,
            clipId, eventId,
            (std::filesystem::path(m_mediaDir) / (clipId + ".mp4")).string(),
            m_mediaDir, envelope.messageId,
            // Captura manual: o correlation_id referencia o message_id do comando.
            ClipEventContext{sourceId, sessionId, envelope.messageId, envelope.capturedAt},
            application::CaptureSelector{requestedSourceId, requestedSessionId,
                                         "command=" + envelope.messageId + " clip_id=" + clipId}};
        if (!m_worker) {
            job();
        } else if (!m_worker->submit(job)) {
            std::cerr << "[S4] capture queue full; command " << envelope.messageId
                      << " dropped" << std::endl;
            publish_error(m_transport, envelope.messageId, domain::OutOfBufferError::kCode,
                          "capture queue is full; the requested window will leave the buffer before it can be served");
        }
    } catch (const std::exception& e) {
        std::cerr << "[S4] capture.command handler failed: " << e.what() << std::endl;
    }
}

} // namespace ods::s4::infrastructure
