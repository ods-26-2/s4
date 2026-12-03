// Contrato B1/6c dos clipes publicados pelo S4: captured_at e sequence
// presentes, session_id/clip_id em UUID e correlation_id referenciando o
// event_id (automatico) ou o message_id do comando (manual).
#include "tests/ods_check.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "s4/application/services/capture_buffer_reader.hpp"
#include "s4/application/services/media_muxer.hpp"
#include "s4/application/use_cases/extract_clip.hpp"
#include "s4/infrastructure/b3_bus/clip_payload.hpp"
#include "s4/infrastructure/b3_bus/envelope.hpp"
#include "s4/infrastructure/b3_bus/extraction_worker.hpp"
#include "s4/application/dtos/iso_time_utils.hpp"
#include "s4/infrastructure/b3_bus/handlers/capture_command_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/clip_query_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/s2_event_handler.hpp"
#include "s4/infrastructure/database/in_memory_media_clip_repository.hpp"
#include "s4/infrastructure/gstreamer/mock_ram_buffer_facade.hpp"
#include "tests/unit/fakes/in_memory_file_storage.hpp"

using namespace ods::s4;
using domain::kNanosecondsPerSecond;
using domain::Nanoseconds;

namespace {

constexpr Nanoseconds kSecond = kNanosecondsPerSecond;

class RecordingTransport : public infrastructure::IEventTransport {
public:
    struct Published {
        std::string topic;
        infrastructure::B3Envelope envelope;
    };

    void subscribe(const std::string&, MessageHandler) override {}
    // A extracao publica da thread do ExtractionWorker: o vetor e protegido.
    // Os testes so leem depois de waitIdle() ou com o worker parado.
    void publish(const std::string& topic, const infrastructure::B3Envelope& envelope) override {
        std::lock_guard<std::mutex> lock(mutex);
        published.push_back({topic, envelope});
    }

    std::size_t count(const std::string& topic) {
        std::lock_guard<std::mutex> lock(mutex);
        std::size_t n = 0;
        for (const auto& item : published) n += item.topic == topic ? 1 : 0;
        return n;
    }

    std::mutex mutex;
    void start() override {}
    void stop() override {}

    const infrastructure::B3Envelope* find(const std::string& topic) const {
        for (const auto& item : published) {
            if (item.topic == topic) {
                return &item.envelope;
            }
        }
        return nullptr;
    }

    std::vector<Published> published;
};

class FakeCaptureBuffer : public application::ICaptureBufferReader {
public:
    explicit FakeCaptureBuffer(std::string session) : m_session(std::move(session)) {}

    application::ExtractedSegment extractCaptureWindow(
        const domain::CaptureWindow& window, double) override {
        ++extractions;
        if (gate.valid()) {
            gate.wait();
        }
        application::ExtractedFrame frame;
        frame.sequence = 0;
        frame.captureTsNs = window.startNs();
        frame.isKeyframe = true;
        frame.data = {0x00, 0x00, 0x00, 0x01, 0x65};
        application::ExtractedSegment segment{window, m_session, {}, false, false};
        segment.frames.push_back(frame);
        return segment;
    }

    domain::BufferStats bufferStats() const override {
        domain::BufferStats stats;
        stats.hasFrames = true;
        stats.newestCaptureTsNs = 1000 * kSecond;
        stats.oldestCaptureTsNs = 990 * kSecond;
        stats.sessionId = m_session;
        return stats;
    }

    Nanoseconds newestCaptureTsNs() const override { return 1000 * kSecond; }

    // Relogio como o de uma fonte viva: o quadro mais recente (1000 s) e
    // "agora", e o buffer cobre os ultimos 10 s. Um evento recem-publicado
    // (started_at = agora) cai dentro dele, como em producao.
    std::chrono::system_clock::time_point toWallClock(Nanoseconds captureTsNs) const override {
        return m_newestWall + std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds(captureTsNs - 1000 * kSecond));
    }

    [[nodiscard]] bool sourceStalled() const override { return stalled; }

    bool stalled{false};
    // Teste do worker: com o portao fechado a extracao fica presa aqui, como
    // se esperasse o pos-evento de 20 s.
    std::shared_future<void> gate;
    std::atomic<int> extractions{0};

private:
    std::string m_session;
    std::chrono::system_clock::time_point m_newestWall{
        std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now())};
};

class FakeMuxer : public application::IMediaMuxer {
public:
    std::vector<std::uint8_t> mux(const application::ExtractedSegment& segment) override {
        return segment.asElementaryStream();
    }
    [[nodiscard]] const char* containerName() const override { return "h264"; }
};

struct Fixture {
    std::shared_ptr<infrastructure::InMemoryMediaClipRepository> repository{
        std::make_shared<infrastructure::InMemoryMediaClipRepository>()};
    std::shared_ptr<infrastructure::MockRAMBufferFacade> legacyBuffer{
        std::make_shared<infrastructure::MockRAMBufferFacade>()};
    std::shared_ptr<application::ExtractClipUseCase> useCase;
    std::shared_ptr<RecordingTransport> transport{std::make_shared<RecordingTransport>()};

    std::shared_ptr<FakeCaptureBuffer> capture{std::make_shared<FakeCaptureBuffer>("exec-demo-1")};

    Fixture() {
        useCase = std::make_shared<application::ExtractClipUseCase>(
            repository,
            legacyBuffer,
            std::make_shared<test::InMemoryFileStorage>(),
            capture,
            std::make_shared<FakeMuxer>());
    }
};

infrastructure::B3Envelope s2_event(const std::string& eventId) {
    infrastructure::B3Envelope envelope;
    envelope.messageType = "event";
    envelope.messageId = infrastructure::generate_message_id();
    envelope.schema = "ods.s2.event";
    envelope.schemaVersion = "1.0";
    envelope.producer = "S2";
    envelope.publishedAt = infrastructure::now_iso8601_utc();
    envelope.sessionId = "exec-demo-1";
    // Evento recem-publicado: o instante dele esta dentro do buffer.
    envelope.capturedAt = infrastructure::now_iso8601_utc();
    envelope.payload = {
        {"event_id", eventId}, {"status", "CONFIRMED"}, {"phase", "STARTED"}};
    return envelope;
}

void test_clip_automatico_deve_ter_campos_obrigatorios_do_envelope() {
    Fixture fixture;
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    const auto event = s2_event("evt-123");
    handler("ods.s2.event", event);

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->capturedAt.has_value());
    ODS_CHECK(*clip->capturedAt == *event.capturedAt);
    ODS_CHECK(clip->sequence.has_value());
    ODS_CHECK(clip->sessionId.has_value());
    ODS_CHECK(infrastructure::is_uuid(*clip->sessionId));
    ODS_CHECK(clip->correlationId.has_value());
    ODS_CHECK(*clip->correlationId == "evt-123");

    const std::string clipId = clip->payload.at("clip_id").get<std::string>();
    ODS_CHECK(infrastructure::is_uuid(clipId));
    ODS_CHECK(clipId.find("clip-") == std::string::npos);
}

void test_clip_manual_deve_correlacionar_com_message_id_do_comando() {
    Fixture fixture;
    infrastructure::CaptureCommandHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");

    infrastructure::B3Envelope command;
    command.messageType = "command";
    command.messageId = "cmd-message-id";
    command.schema = "ods.s4.capture.command";
    command.schemaVersion = "1.0";
    command.producer = "B6";
    command.publishedAt = infrastructure::now_iso8601_utc();
    command.sessionId = "exec-demo-1";
    command.capturedAt = infrastructure::now_iso8601_utc();
    command.payload = {{"media_type", "CLIP"}};
    handler("ods.s4.capture.command", command);

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->correlationId.has_value());
    ODS_CHECK(*clip->correlationId == "cmd-message-id");
    ODS_CHECK(clip->capturedAt.has_value());
    ODS_CHECK(clip->sequence.has_value());
    ODS_CHECK(clip->sessionId.has_value());
    ODS_CHECK(infrastructure::is_uuid(*clip->sessionId));

    const auto* reply = fixture.transport->find("ods.s4.capture.reply");
    ODS_CHECK(reply != nullptr);
    ODS_CHECK(reply->payload.at("clip_id").get<std::string>() ==
              clip->payload.at("clip_id").get<std::string>());
    ODS_CHECK(infrastructure::is_uuid(clip->payload.at("clip_id").get<std::string>()));
}

// ------------------------------------------------------------- S4.3 / 6c

infrastructure::B3Envelope capture_command(const std::string& mediaType) {
    infrastructure::B3Envelope command;
    command.messageType = "command";
    command.messageId = "cmd-" + mediaType;
    command.schema = "ods.s4.capture.command";
    command.schemaVersion = "1.0";
    command.producer = "B6";
    command.publishedAt = infrastructure::now_iso8601_utc();
    command.sessionId = "exec-demo-1";
    command.payload = {{"media_type", mediaType}};
    return command;
}

infrastructure::B3Envelope clip_query(const nlohmann::json& payload) {
    infrastructure::B3Envelope query;
    query.messageType = "query";
    query.messageId = "query-1";
    query.schema = "ods.s4.clip.query";
    query.schemaVersion = "1.0";
    query.producer = "B6";
    query.publishedAt = infrastructure::now_iso8601_utc();
    query.payload = payload;
    return query;
}

void test_clip_publicado_deve_trazer_expires_at_da_politica_e_nao_o_instante_atual() {
    Fixture fixture;
    fixture.useCase->setRetentionPolicy(domain::RetentionPolicy(std::chrono::hours(24 * 7)));
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    handler("ods.s2.event", s2_event("evt-prazo"));

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    const auto stored = fixture.repository->findByEventId("evt-prazo");
    ODS_CHECK(stored.size() == 1u && stored.front().expiresAt().has_value());
    ODS_CHECK(*stored.front().expiresAt() - stored.front().createdAt() == std::chrono::hours(24 * 7));
    ODS_CHECK(clip->payload.at("expires_at").get<std::string>() ==
              application::to_iso8601(*stored.front().expiresAt()));
    ODS_CHECK(clip->payload.at("media_type").get<std::string>() == "CLIP");
    ODS_CHECK(clip->payload.at("media_uri").get<std::string>().rfind("s4://clips/", 0) == 0);
}

void test_snapshot_deve_ser_gravado_como_snapshot_e_usar_o_prazo_de_snapshot() {
    Fixture fixture;
    fixture.useCase->setRetentionPolicy(
        domain::RetentionPolicy(std::chrono::hours(24 * 7), std::chrono::hours(24)));
    infrastructure::CaptureCommandHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    handler("ods.s4.capture.command", capture_command("SNAPSHOT"));

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("media_type").get<std::string>() == "SNAPSHOT");
    const auto stored = fixture.repository->findById(clip->payload.at("clip_id").get<std::string>());
    ODS_CHECK(stored.has_value());
    ODS_CHECK(stored->mediaKind() == domain::MediaKind::Snapshot);
    ODS_CHECK(*stored->expiresAt() - stored->createdAt() == std::chrono::hours(24));
}

void test_clip_query_deve_responder_o_descritor_gravado_quando_clipe_estiver_no_prazo() {
    Fixture fixture;
    const auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    fixture.repository->save(domain::MediaClip(
        "clip-ok", "evt-ok", "/data/media/clip-ok.mp4", "sha-ok",
        domain::TimeWindow(now - std::chrono::seconds(10), now), true, false, now, {},
        domain::MediaKind::VideoClip, now + std::chrono::hours(1)));
    infrastructure::ClipQueryHandler handler(fixture.repository, fixture.transport);
    handler("ods.s4.clip.query", clip_query({{"clip_id", "clip-ok"}}));

    const auto* reply = fixture.transport->find("ods.s4.clip.query.reply");
    ODS_CHECK(reply != nullptr);
    const auto& clips = reply->payload.at("clips");
    ODS_CHECK(clips.size() == 1u);
    ODS_CHECK(clips[0].at("expires_at").get<std::string>() ==
              application::to_iso8601(now + std::chrono::hours(1)));
    ODS_CHECK(clips[0].at("start_at").get<std::string>() ==
              application::to_iso8601(now - std::chrono::seconds(10)));
    ODS_CHECK(clips[0].at("media_uri").get<std::string>() == "s4://clips/clip-ok.mp4");
}

void test_clip_query_deve_responder_lista_vazia_quando_clipe_expirou_ou_foi_expurgado() {
    Fixture fixture;
    const auto now = std::chrono::system_clock::now();
    const domain::TimeWindow window(now - std::chrono::seconds(10), now);
    // Vencido e ainda nao varrido pelo daemon.
    fixture.repository->save(domain::MediaClip(
        "vencido", "evt-velho", "/data/media/a.mp4", "h", window, true, false,
        now - std::chrono::hours(48), {}, domain::MediaKind::VideoClip, now - std::chrono::hours(1)));
    // Ja expurgado.
    fixture.repository->save(domain::MediaClip(
        "expurgado", "evt-velho", "/data/media/b.mp4", "h", window, false, false,
        now - std::chrono::hours(48), {}, domain::MediaKind::VideoClip, now + std::chrono::hours(1)));
    infrastructure::ClipQueryHandler handler(fixture.repository, fixture.transport);

    handler("ods.s4.clip.query", clip_query({{"event_id", "evt-velho"}}));
    const auto* byEvent = fixture.transport->find("ods.s4.clip.query.reply");
    ODS_CHECK(byEvent != nullptr);
    ODS_CHECK(byEvent->payload.at("status").get<std::string>() == "OK");
    ODS_CHECK(byEvent->payload.at("clips").empty());

    fixture.transport->published.clear();
    handler("ods.s4.clip.query", clip_query({{"clip_id", "vencido"}}));
    ODS_CHECK(fixture.transport->find("ods.s4.clip.query.reply")->payload.at("clips").empty());
}

void test_deve_avisar_o_expurgo_quando_um_clipe_novo_for_salvo() {
    Fixture fixture;
    int notified = 0;
    fixture.useCase->setOnClipSaved([&notified](const domain::MediaClip&) { ++notified; });
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    handler("ods.s2.event", s2_event("evt-aviso"));
    ODS_CHECK(notified == 1);

    // Um aviso que falha nao desfaz o clipe ja gravado.
    fixture.useCase->setOnClipSaved([](const domain::MediaClip&) { throw std::runtime_error("x"); });
    handler("ods.s2.event", s2_event("evt-aviso-2"));
    ODS_CHECK(fixture.repository->findByEventId("evt-aviso-2").size() == 1u);
}

// ------------------------------------------------------------- event_id (6c)

constexpr const char* kEventUuid = "6d9f2b1c-3e4a-4b5c-8d6e-7f8a9b0c1d2e";

void test_evento_do_s2_deve_publicar_o_event_id_no_payload_e_na_correlacao() {
    Fixture fixture;
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    handler("ods.s2.event", s2_event(kEventUuid));

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("event_id") == kEventUuid);
    ODS_CHECK(clip->correlationId && *clip->correlationId == kEventUuid);
}

// 6c: event_id "ausente em capturas pedidas sem evento". Antes o clipe era
// gravado com o proprio clip_id no lugar do event_id, e o clip.query.reply
// devolvia esse valor como se fosse um evento.
void test_captura_sem_evento_deve_sair_com_event_id_null_no_clipe_e_na_consulta() {
    Fixture fixture;
    fixture.useCase->setRetentionPolicy(domain::RetentionPolicy(std::chrono::hours(24 * 7)));
    infrastructure::CaptureCommandHandler capture(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    capture("ods.s4.capture.command", capture_command("CLIP"));

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("event_id").is_null());
    const std::string clipId = clip->payload.at("clip_id").get<std::string>();
    const auto stored = fixture.repository->findById(clipId);
    ODS_CHECK(stored.has_value() && stored->eventId().empty());

    infrastructure::ClipQueryHandler query(fixture.repository, fixture.transport);
    query("ods.s4.clip.query", clip_query({{"clip_id", clipId}}));
    const auto* reply = fixture.transport->find("ods.s4.clip.query.reply");
    ODS_CHECK(reply != nullptr);
    ODS_CHECK(reply->payload.at("clips").size() == 1u);
    ODS_CHECK(reply->payload.at("clips")[0].at("event_id").is_null());
}

void test_captura_com_evento_deve_publicar_o_event_id_e_ser_achada_por_ele() {
    Fixture fixture;
    fixture.useCase->setRetentionPolicy(domain::RetentionPolicy(std::chrono::hours(24 * 7)));
    infrastructure::CaptureCommandHandler capture(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    auto command = capture_command("CLIP");
    command.payload["event_id"] = kEventUuid;
    capture("ods.s4.capture.command", command);

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("event_id") == kEventUuid);
    ODS_CHECK(clip->correlationId && *clip->correlationId == command.messageId);
    // Copia antes de publicar de novo: o vetor de mensagens pode realocar.
    const std::string clipId = clip->payload.at("clip_id").get<std::string>();

    infrastructure::ClipQueryHandler query(fixture.repository, fixture.transport);
    query("ods.s4.clip.query", clip_query({{"event_id", kEventUuid}}));
    const auto* reply = fixture.transport->find("ods.s4.clip.query.reply");
    ODS_CHECK(reply != nullptr);
    ODS_CHECK(reply->payload.at("clips").size() == 1u);
    ODS_CHECK(reply->payload.at("clips")[0].at("event_id") == kEventUuid);
    ODS_CHECK(reply->payload.at("clips")[0].at("clip_id") == clipId);
}

// Capturas sem evento ficam com event_id vazio: {"event_id": ""} nao pode
// virar "liste todas elas".
void test_clip_query_com_event_id_vazio_deve_ser_consulta_invalida() {
    Fixture fixture;
    const auto now = std::chrono::system_clock::now();
    fixture.repository->save(domain::MediaClip(
        "sem-evento", "", "/data/media/sem-evento.mp4", "h",
        domain::TimeWindow(now - std::chrono::seconds(10), now), true, false, now, {},
        domain::MediaKind::VideoClip, now + std::chrono::hours(1)));
    infrastructure::ClipQueryHandler handler(fixture.repository, fixture.transport);
    handler("ods.s4.clip.query", clip_query({{"event_id", ""}}));

    const auto* reply = fixture.transport->find("ods.s4.clip.query.reply");
    ODS_CHECK(reply != nullptr);
    ODS_CHECK(reply->payload.at("status") == "ERROR");
    ODS_CHECK(reply->payload.at("error").at("code") == "INVALID_QUERY");
    ODS_CHECK(!reply->payload.contains("clips"));
}

// O envelope que a rota HTTP publica: sem captured_at informado vale o inicio
// da janela; correlation_id vazio fica fora do envelope.
void test_envelope_de_clipe_deve_seguir_o_perfil_de_evento_da_6c() {
    const auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    const domain::MediaClip clip(
        "3c4d5e6f-7a8b-4c9d-8e0f-1a2b3c4d5e6f", "", "/data/media/x.mp4", "h",
        domain::TimeWindow(now - std::chrono::seconds(10), now), true, false, now, {},
        domain::MediaKind::VideoClip, now + std::chrono::hours(1));

    const auto envelope = infrastructure::clip_event_envelope(clip, {"cam0", "exec-demo-1", "", std::nullopt});
    ODS_CHECK(envelope.messageType == "event");
    ODS_CHECK(envelope.schema == "ods.s4.clip");
    ODS_CHECK(envelope.producer == "S4");
    ODS_CHECK(infrastructure::is_uuid(envelope.messageId));
    ODS_CHECK(envelope.sourceId && *envelope.sourceId == "cam0");
    ODS_CHECK(envelope.sessionId && infrastructure::is_uuid(*envelope.sessionId));
    ODS_CHECK(envelope.sequence.has_value());
    ODS_CHECK(!envelope.correlationId.has_value());
    ODS_CHECK(envelope.capturedAt &&
              *envelope.capturedAt == application::to_iso8601(now - std::chrono::seconds(10)));
    ODS_CHECK(envelope.payload.at("event_id").is_null());
    ODS_CHECK(envelope.payload.at("clip_id") == clip.clipId());
}

// ----------------------------------------- janela no instante + fila (A3/A2)

std::string iso_at(const FakeCaptureBuffer& buffer, double captureSeconds) {
    return application::to_iso8601(buffer.toWallClock(
        static_cast<Nanoseconds>(captureSeconds * static_cast<double>(kSecond))));
}

infrastructure::B3Envelope s2_event_started_at(const std::string& eventId, const std::string& startedAt) {
    auto envelope = s2_event(eventId);
    envelope.payload["started_at"] = startedAt;
    return envelope;
}

// Antes: a janela era o quadro mais recente quando o evento CHEGAVA. Agora e
// [started_at - 5 s, started_at + 5 s], o instante em que o S2 viu o evento.
void test_clip_do_s2_deve_cobrir_o_instante_do_evento_e_nao_o_quadro_mais_recente() {
    Fixture fixture;
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    handler("ods.s2.event", s2_event_started_at(kEventUuid, iso_at(*fixture.capture, 995.0)));

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("start_at") == iso_at(*fixture.capture, 990.0));
    ODS_CHECK(clip->payload.at("end_at") == iso_at(*fixture.capture, 1000.0));
}

// O consumidor comeca em "earliest": o historico do topico nao vira clipe.
void test_evento_do_s2_antigo_demais_nao_deve_virar_clipe() {
    Fixture fixture;
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    const auto fiveMinutesAgo = application::to_iso8601(
        std::chrono::system_clock::now() - std::chrono::minutes(5));
    handler("ods.s2.event", s2_event_started_at("evt-velho", fiveMinutesAgo));

    ODS_CHECK(fixture.transport->find("ods.s4.clip") == nullptr);
    ODS_CHECK(fixture.capture->extractions == 0);
    ODS_CHECK(fixture.repository->findByEventId("evt-velho").empty());
}

// Fonte viva e evento que ja saiu do buffer: descarta na hora, sem extrair.
void test_evento_do_s2_fora_do_buffer_deve_ser_descartado_sem_esperar() {
    Fixture fixture;
    infrastructure::S2CaptureOptions options;
    options.maxEventAgeSeconds = 1000.0;  // isola a regra do buffer da regra de idade
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test",
        nullptr, options);
    handler("ods.s2.event", s2_event_started_at("evt-expulso", iso_at(*fixture.capture, 900.0)));

    ODS_CHECK(fixture.transport->find("ods.s4.clip") == nullptr);
    ODS_CHECK(fixture.capture->extractions == 0);
}

// Replay encerrado (a VM): o instante do evento nao existe no buffer, e o
// unico video disponivel e o final. O clipe sai ancorado nele, sem esperar.
void test_fonte_parada_deve_ancorar_o_clipe_no_quadro_mais_recente() {
    Fixture fixture;
    fixture.capture->stalled = true;
    infrastructure::S2EventHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    handler("ods.s2.event", s2_event_started_at(kEventUuid, iso_at(*fixture.capture, 1030.0)));

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("start_at") == iso_at(*fixture.capture, 995.0));
    ODS_CHECK(clip->payload.at("end_at") == iso_at(*fixture.capture, 1005.0));
}

// 6c: at e o "instante da imagem". Antes era ignorado (a foto do A2 saiu 26 s
// depois da leitura do cracha).
void test_snapshot_deve_ser_do_instante_at_do_comando() {
    Fixture fixture;
    infrastructure::CaptureCommandHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    auto command = capture_command("SNAPSHOT");
    command.payload["at"] = iso_at(*fixture.capture, 992.0);
    handler("ods.s4.capture.command", command);

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("start_at") == iso_at(*fixture.capture, 991.5));
    ODS_CHECK(clip->payload.at("end_at") == iso_at(*fixture.capture, 992.5));
}

void test_clipe_do_comando_deve_cobrir_start_at_ate_end_at() {
    Fixture fixture;
    infrastructure::CaptureCommandHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    auto command = capture_command("CLIP");
    command.payload["start_at"] = iso_at(*fixture.capture, 993.0);
    command.payload["end_at"] = iso_at(*fixture.capture, 998.0);
    handler("ods.s4.capture.command", command);

    const auto* clip = fixture.transport->find("ods.s4.clip");
    ODS_CHECK(clip != nullptr);
    ODS_CHECK(clip->payload.at("start_at") == iso_at(*fixture.capture, 993.0));
    ODS_CHECK(clip->payload.at("end_at") == iso_at(*fixture.capture, 998.0));
}

// Instante que ja saiu do buffer: UMA resposta ERROR na hora, sem prometer
// um clip_id que nunca vai existir.
void test_comando_fora_do_buffer_deve_responder_out_of_buffer_na_hora() {
    Fixture fixture;
    infrastructure::CaptureCommandHandler handler(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test");
    auto command = capture_command("SNAPSHOT");
    command.payload["at"] = iso_at(*fixture.capture, 900.0);
    handler("ods.s4.capture.command", command);

    ODS_CHECK(fixture.transport->count("ods.s4.capture.reply") == 1u);
    const auto* reply = fixture.transport->find("ods.s4.capture.reply");
    ODS_CHECK(reply->payload.at("status") == "ERROR");
    ODS_CHECK(reply->payload.at("error").at("code") == "OUT_OF_BUFFER");
    ODS_CHECK(fixture.transport->find("ods.s4.clip") == nullptr);
    ODS_CHECK(fixture.capture->extractions == 0);
}

// O problema do A3: com a extracao presa (esperando o pos-evento), a consulta
// tem de ser respondida mesmo assim, e o capture.reply tem de sair na hora.
void test_consulta_deve_ser_respondida_enquanto_uma_extracao_esta_presa() {
    Fixture fixture;
    std::promise<void> open;
    fixture.capture->gate = open.get_future().share();
    auto worker = std::make_shared<infrastructure::ExtractionWorker>();
    infrastructure::S2EventHandler s2(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test", worker);
    infrastructure::CaptureCommandHandler capture(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test", worker);
    infrastructure::ClipQueryHandler query(fixture.repository, fixture.transport);

    // Os handlers voltam na hora, mesmo com a extracao presa no portao.
    s2("ods.s2.event", s2_event(kEventUuid));
    capture("ods.s4.capture.command", capture_command("CLIP"));
    query("ods.s4.clip.query", clip_query({{"event_id", kEventUuid}}));

    ODS_CHECK(fixture.transport->count("ods.s4.clip.query.reply") == 1u);
    ODS_CHECK(fixture.transport->count("ods.s4.capture.reply") == 1u);
    ODS_CHECK(fixture.transport->count("ods.s4.clip") == 0u);

    open.set_value();
    worker->waitIdle();
    ODS_CHECK(fixture.transport->count("ods.s4.clip") == 2u);
    ODS_CHECK(fixture.repository->findByEventId(kEventUuid).size() == 1u);
    worker->stop();
}

// O mesmo evento duas vezes antes de o primeiro clipe existir: a fila serial
// grava um clipe so.
void test_evento_repetido_na_fila_deve_gerar_um_clipe_so() {
    Fixture fixture;
    std::promise<void> open;
    fixture.capture->gate = open.get_future().share();
    auto worker = std::make_shared<infrastructure::ExtractionWorker>();
    infrastructure::S2EventHandler s2(
        fixture.useCase, fixture.repository, fixture.transport, "cam0", "/tmp/s4_handler_test", worker);

    s2("ods.s2.event", s2_event(kEventUuid));
    s2("ods.s2.event", s2_event(kEventUuid));
    open.set_value();
    worker->waitIdle();

    ODS_CHECK(fixture.repository->findByEventId(kEventUuid).size() == 1u);
    ODS_CHECK(fixture.transport->count("ods.s4.clip") == 1u);
    worker->stop();
}

void test_fila_deve_recusar_pedido_quando_cheia_ou_parada() {
    std::promise<void> open;
    auto gate = open.get_future().share();
    infrastructure::ExtractionWorker worker(1);
    ODS_CHECK(worker.submit([gate] { gate.wait(); }));   // em execucao
    while (worker.pending() != 0u) std::this_thread::yield();
    ODS_CHECK(worker.submit([] {}));                       // ocupa a unica vaga
    ODS_CHECK(!worker.submit([] {}));                      // cheia
    open.set_value();
    worker.waitIdle();
    worker.stop();
    ODS_CHECK(!worker.submit([] {}));                      // parada
}

void test_deve_ler_instantes_iso_8601_da_6c() {
    using application::from_iso8601;
    const auto utc = from_iso8601("2026-12-02T13:58:28.634Z");
    ODS_CHECK(utc && application::to_iso8601(*utc) == "2026-12-02T13:58:28.634Z");
    const auto brasilia = from_iso8601("2026-12-02T10:58:28.634-03:00");
    ODS_CHECK(brasilia && *brasilia == *utc);
    ODS_CHECK(from_iso8601("2026-12-02T13:58:28Z").has_value());
    ODS_CHECK(!from_iso8601("2026-12-02 13:58:28Z").has_value());
    ODS_CHECK(!from_iso8601("ontem").has_value());
    ODS_CHECK(!from_iso8601("2026-12-02T13:58:28").has_value());
}

} // namespace

int main() {
    std::cout << "Running S4 B3 handler tests...\n";
    test_clip_automatico_deve_ter_campos_obrigatorios_do_envelope();
    test_clip_manual_deve_correlacionar_com_message_id_do_comando();
    test_clip_publicado_deve_trazer_expires_at_da_politica_e_nao_o_instante_atual();
    test_snapshot_deve_ser_gravado_como_snapshot_e_usar_o_prazo_de_snapshot();
    test_clip_query_deve_responder_o_descritor_gravado_quando_clipe_estiver_no_prazo();
    test_clip_query_deve_responder_lista_vazia_quando_clipe_expirou_ou_foi_expurgado();
    test_deve_avisar_o_expurgo_quando_um_clipe_novo_for_salvo();
    test_evento_do_s2_deve_publicar_o_event_id_no_payload_e_na_correlacao();
    test_captura_sem_evento_deve_sair_com_event_id_null_no_clipe_e_na_consulta();
    test_captura_com_evento_deve_publicar_o_event_id_e_ser_achada_por_ele();
    test_clip_query_com_event_id_vazio_deve_ser_consulta_invalida();
    test_envelope_de_clipe_deve_seguir_o_perfil_de_evento_da_6c();
    test_clip_do_s2_deve_cobrir_o_instante_do_evento_e_nao_o_quadro_mais_recente();
    test_evento_do_s2_antigo_demais_nao_deve_virar_clipe();
    test_evento_do_s2_fora_do_buffer_deve_ser_descartado_sem_esperar();
    test_fonte_parada_deve_ancorar_o_clipe_no_quadro_mais_recente();
    test_snapshot_deve_ser_do_instante_at_do_comando();
    test_clipe_do_comando_deve_cobrir_start_at_ate_end_at();
    test_comando_fora_do_buffer_deve_responder_out_of_buffer_na_hora();
    test_consulta_deve_ser_respondida_enquanto_uma_extracao_esta_presa();
    test_evento_repetido_na_fila_deve_gerar_um_clipe_so();
    test_fila_deve_recusar_pedido_quando_cheia_ou_parada();
    test_deve_ler_instantes_iso_8601_da_6c();
    std::cout << "All S4 B3 handler tests passed successfully!\n";
    return 0;
}
