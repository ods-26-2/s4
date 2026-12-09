#include "s4/infrastructure/b3_bus/handlers/s2_event_handler.hpp"
#include "s4/infrastructure/b3_bus/capture_window_planner.hpp"
#include "s4/infrastructure/b3_bus/clip_payload.hpp"
#include "s4/application/dtos/iso_time_utils.hpp"
#include "s4/domain/value_objects/capture_window.hpp"
#include "s4/domain/errors/domain_error.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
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
std::string generate_clip_id_uuid() {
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

std::string seconds_text(double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << value << " s";
    return out.str();
}

// Tudo o que a extracao precisa, copiado: roda na thread do ExtractionWorker.
struct S2CaptureJob {
    std::shared_ptr<application::ExtractClipUseCase> extractClip;
    std::shared_ptr<domain::IMediaClipRepository> repository;
    std::shared_ptr<IEventTransport> transport;
    domain::CaptureWindow window;
    std::string eventId;
    std::string clipId;
    std::string outputPath;
    std::string mediaDir;
    double waitTimeoutSeconds;
    ClipEventContext context;
    // Camera/sessao do evento: o recorte so pode sair do video dessa fonte.
    application::CaptureSelector selector;

    void operator()() const {
        // A fila e serial: se o mesmo evento entrou duas vezes antes de o
        // primeiro clipe existir, a segunda vez para aqui.
        if (!eventId.empty() && repository && !repository->findByEventId(eventId).empty()) {
            std::cerr << "S2 event duplicate skipped: event_id=" << eventId << std::endl;
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        try {
            std::filesystem::create_directories(mediaDir);
            const auto clip = extractClip->executeCaptureWindow(
                eventId, window, outputPath, waitTimeoutSeconds, clipId,
                domain::MediaKind::VideoClip, selector);
            std::cerr << "S2 event clip written: " << outputPath << " in "
                      << seconds_text(std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - started).count())
                      << std::endl;
            if (transport) transport->publish("ods.s4.clip", clip_event_envelope(clip, context));
            std::cerr << "S2 event clip published: clip_id=" << clip.clipId() << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "S2 event clip failed: event_id=" << eventId << ": " << e.what() << std::endl;
        }
    }
};
} // namespace

S2EventHandler::S2EventHandler(std::shared_ptr<application::ExtractClipUseCase> extractClip,
                               std::shared_ptr<domain::IMediaClipRepository> repository,
                               std::shared_ptr<IEventTransport> transport,
                               std::string sourceId,
                               std::string mediaDir,
                               std::shared_ptr<ExtractionWorker> worker,
                               S2CaptureOptions options)
    : m_extractClip(std::move(extractClip)),
      m_repository(std::move(repository)),
      m_transport(std::move(transport)),
      m_sourceId(std::move(sourceId)),
      m_mediaDir(std::move(mediaDir)),
      m_worker(std::move(worker)),
      m_options(options) {}

void S2EventHandler::operator()(const std::string& topic, const B3Envelope& envelope) {
    (void)topic;
    try {
        const auto& p = envelope.payload;
        const std::string status = p.value("status", "");
        const std::string phase = p.value("phase", "");
        if ((status != "CONFIRMED" && status != "UNCERTAIN") || phase != "STARTED") {
            std::cerr << "S2 event ignored: status=" << status << " phase=" << phase << std::endl;
            return;
        }
        if (!m_extractClip || !m_extractClip->supportsCaptureWindows()) {
            std::cerr << "S2 event cannot be captured: capture windows are not supported" << std::endl;
            return;
        }
        auto cb = m_extractClip->captureBuffer();
        if (!cb) {
            std::cerr << "S2 event cannot be captured: no capture buffer" << std::endl;
            return;
        }
        if (cb->newestCaptureTsNs() == 0) {
            std::cerr << "S2 event cannot be captured: buffer clock not started" << std::endl;
            return;
        }
        const std::string eventId = p.value("event_id", "");
        if (!eventId.empty() && m_repository &&
            !m_repository->findByEventId(eventId).empty()) {
            std::cerr << "S2 event duplicate skipped: event_id=" << eventId << std::endl;
            return;
        }

        // O instante do evento: started_at do payload (6c) ou, na falta dele,
        // o captured_at do envelope. Antes a janela era o quadro mais recente
        // quando o evento CHEGAVA, qualquer que fosse a idade do evento.
        std::optional<WallClock> instant = instant_field(p, "started_at");
        if (!instant && envelope.capturedAt) {
            instant = application::from_iso8601(*envelope.capturedAt);
        }
        if (instant) {
            const double age = std::chrono::duration<double>(
                std::chrono::system_clock::now() - *instant).count();
            if (age > m_options.maxEventAgeSeconds) {
                std::cerr << "S2 event too old for the buffer, skipped: event_id=" << eventId
                          << " age=" << seconds_text(age) << std::endl;
                return;
            }
        }

        std::optional<PlannedWindow> plan;
        try {
            plan = plan_window_around(*cb, instant, m_options.preSeconds, m_options.postSeconds);
        } catch (const domain::OutOfBufferError& e) {
            std::cerr << "S2 event out of buffer, skipped: event_id=" << eventId << ": "
                      << e.what() << std::endl;
            return;
        }
        std::cerr << "S2 event accepted: event_id=" << eventId
                  << " capture_ts=" << (plan->window.startNs() + plan->window.endNs()) / 2
                  << (plan->anchoredAtNewestFrame
                          ? " (video source stopped; using the newest frames)" : "")
                  << std::endl;

        std::string sessionId;
        if (envelope.sessionId) {
            sessionId = *envelope.sessionId;
        } else if (p.contains("session_id") && p["session_id"].is_string()) {
            sessionId = p["session_id"].get<std::string>();
        }
        // A sessao que o EVENTO trouxe restringe o recorte; a do buffer so
        // rotula o clipe quando o evento nao trouxe nenhuma.
        const std::string eventSessionId = sessionId;
        if (sessionId.empty()) {
            sessionId = cb->bufferStats().sessionId;
        }
        const std::string eventSourceId = envelope.sourceId.value_or("");
        std::string clipSourceId = eventSourceId;
        if (clipSourceId.empty()) {
            clipSourceId = cb->activeSourceId();
        }
        if (clipSourceId.empty()) {
            clipSourceId = m_sourceId;
        }
        const std::string clipId = generate_clip_id_uuid();
        S2CaptureJob job{
            m_extractClip, m_repository, m_transport, plan->window, eventId, clipId,
            (std::filesystem::path(m_mediaDir) / (clipId + ".mp4")).string(),
            m_mediaDir, m_options.waitTimeoutSeconds,
            // Captura automatica: o correlation_id referencia o event_id.
            ClipEventContext{clipSourceId, sessionId,
                             eventId.empty() ? envelope.messageId : eventId, envelope.capturedAt},
            application::CaptureSelector{eventSourceId, eventSessionId,
                                         "event_id=" + eventId + " clip_id=" + clipId}};
        if (!m_worker) {
            job();
        } else if (!m_worker->submit(job)) {
            std::cerr << "S2 event dropped, capture queue full: event_id=" << eventId << std::endl;
        }
    } catch (const std::exception& e) {
        std::cerr << "S2 event handler failed: " << e.what() << std::endl;
    }
}

} // namespace ods::s4::infrastructure
