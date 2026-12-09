// P6 como entrada do S4 (modo --p6-http-url), de ponta a ponta dentro do
// processo: um servidor HTTP no lugar da API do P6, a linha do tempo alimentada
// pelos envelopes do P6 e o comando de captura do barramento virando clipe.
#include "tests/ods_check.hpp"

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "s4/application/dtos/iso_time_utils.hpp"
#include "s4/application/use_cases/extract_clip.hpp"
#include "s4/infrastructure/b3_bus/handlers/capture_command_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/p6_timeline_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/s2_event_handler.hpp"
#include "s4/infrastructure/database/in_memory_media_clip_repository.hpp"
#include "s4/infrastructure/hashing/sha256_hasher.hpp"
#include "s4/infrastructure/p6/p6_http_capture_source.hpp"
#include "s4/presentation/http/clip_descriptor_http_server.hpp"
#include "tests/unit/fakes/in_memory_file_storage.hpp"

using namespace ods::s4;
using domain::Nanoseconds;
using infrastructure::B3Envelope;

namespace {

constexpr Nanoseconds kSecond = 1000000000LL;
constexpr Nanoseconds kT0 = 1796649000LL * kSecond;

std::chrono::system_clock::time_point wall(double seconds) {
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(
            kT0 + static_cast<Nanoseconds>(seconds * static_cast<double>(kSecond)))));
}

std::string iso(double seconds) { return application::to_iso8601(wall(seconds)); }

class FixedClock : public domain::IClock {
public:
    explicit FixedClock(double seconds) : m_now(wall(seconds)) {}
    [[nodiscard]] TimePoint now() const override { return m_now; }

private:
    TimePoint m_now;
};

// API do P6 de mentira: a mesma rota de scripts/p6_http.py. O corpo traz uma
// caixa ftyp e os parametros recebidos, para o teste conferir o pedido.
class FakeP6Api {
public:
    FakeP6Api() {
        m_server.Get(R"(/recordings/([^/]+)/stream)", [this](const httplib::Request& req, httplib::Response& res) {
            const std::string id = req.matches[1];
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_lastQuery = id + "?" + req.get_param_value("start_ms") + "-" + req.get_param_value("end_ms");
                ++m_requests;
            }
            if (id == "rec-404") {
                res.status = 404;
                res.set_content(R"({"detail":"Gravacao nao encontrada."})", "application/json");
            } else if (id == "rec-vazio") {
                res.status = 200;  // o P6 responde 200 antes de o ffmpeg falhar
                res.set_content("", "video/mp4");
            } else {
                std::string body("\0\0\0\x18" "ftypisom", 12);
                body += "start=" + req.get_param_value("start_ms") + ";end=" + req.get_param_value("end_ms");
                res.set_content(body, "video/mp4");
            }
        });
        // GET /recordings/<id>: os metadados que o recorte direto confere.
        m_server.Get(R"(/recordings/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
            const std::string id = req.matches[1];
            if (id == "rec-ver6-01") {
                res.set_content(R"({"recording_id":"rec-ver6-01","source_id":"VER6","duration_ms":55472})",
                                "application/json");
            } else if (id == "rec-epi-01") {
                res.set_content(R"({"recording_id":"rec-epi-01","source_id":"cam-epi","duration_ms":64000})",
                                "application/json");
            } else if (id == "rec-vazio") {
                res.set_content(R"({"recording_id":"rec-vazio","source_id":"VER6","duration_ms":null})",
                                "application/json");
            } else {
                res.status = 404;
                res.set_content(R"({"detail":"Gravacao nao encontrada."})", "application/json");
            }
        });
        m_port = m_server.bind_to_any_port("127.0.0.1");
        m_thread = std::thread([this] { m_server.listen_after_bind(); });
        m_server.wait_until_ready();
    }
    ~FakeP6Api() {
        m_server.stop();
        m_thread.join();
    }
    [[nodiscard]] std::string url() const { return "http://127.0.0.1:" + std::to_string(m_port); }
    [[nodiscard]] std::string lastQuery() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_lastQuery;
    }
    [[nodiscard]] int requests() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_requests;
    }

private:
    httplib::Server m_server;
    int m_port{0};
    std::thread m_thread;
    std::mutex m_mutex;
    std::string m_lastQuery;
    int m_requests{0};
};

class RecordingTransport : public infrastructure::IEventTransport {
public:
    void subscribe(const std::string&, MessageHandler) override {}
    void publish(const std::string& topic, const B3Envelope& envelope) override {
        std::lock_guard<std::mutex> lock(mutex);
        published.emplace_back(topic, envelope);
    }
    void start() override {}
    void stop() override {}
    std::vector<std::pair<std::string, B3Envelope>> published;
    std::mutex mutex;
};

B3Envelope p6_envelope(const std::string& schema, const std::string& session, double capturedAt,
                       nlohmann::json payload, const std::string& producer = "P6") {
    B3Envelope env;
    env.messageType = "event";
    env.messageId = infrastructure::generate_message_id();
    env.schema = schema;
    env.schemaVersion = "1.0";
    env.producer = producer;
    env.publishedAt = iso(capturedAt);
    env.capturedAt = iso(capturedAt);
    env.sourceId = "cam-epi";
    env.sessionId = session;
    env.payload = std::move(payload);
    return env;
}

B3Envelope session_started(const std::string& session, double at, const std::string& reason,
                           const std::string& producer = "P6", const std::string& mode = "REPLAY") {
    return p6_envelope("ods.session.started", session, at,
                       {{"mode", mode}, {"started_at", iso(at)}, {"sources", {"cam-epi"}},
                        {"recording_id", "rec-epi-01"}, {"reason", reason}},
                       producer);
}

B3Envelope replay_state(const std::string& session, double at, const std::string& state, int positionMs,
                        const std::string& recording = "rec-epi-01") {
    return p6_envelope("ods.p6.replay.state", session, at,
                       {{"recording_id", recording}, {"state", state}, {"position_ms", positionMs},
                        {"duration_ms", 64000}, {"speed_factor", 1.0}, {"loop", true}});
}

// Replay tocando ha 10 s: START em t=0 e um estado por segundo (posicao no
// ritmo real do P6, ~958 ms por segundo).
void feed_playing_replay(infrastructure::P6TimelineHandler& handler, const std::string& recording = "rec-epi-01") {
    handler("ods.session.started", session_started("sessao-a", 0.0, "START"));
    for (int s = 1; s <= 10; ++s) {
        handler("ods.p6.replay.state", replay_state("sessao-a", s, "PLAYING", 958 * s, recording));
    }
}

void test_client_builds_route_and_validates_the_answer() {
    FakeP6Api api;
    infrastructure::HttpP6RecordingClient::Options options;
    options.baseUrl = api.url() + "/";
    options.attempts = 1;
    infrastructure::HttpP6RecordingClient client(options);

    const auto bytes = client.fetchCut("rec-epi-01", 5000, 15000);
    ODS_CHECK(infrastructure::looks_like_mp4(bytes));
    ODS_CHECK(api.lastQuery() == "rec-epi-01?5000-15000");
    ODS_CHECK(client.cutPath("rec-epi-01", 1, 2) == "/recordings/rec-epi-01/stream?start_ms=1&end_ms=2");

    // 404, 200 vazio, id que nao cabe numa URL e janela invertida: erro, nunca clipe.
    bool failed = false;
    try { (void)client.fetchCut("rec-404", 0, 1000); } catch (const domain::MediaBufferEmptyError& e) {
        failed = std::string(e.what()).find("HTTP 404") != std::string::npos;
    }
    ODS_CHECK(failed);
    failed = false;
    try { (void)client.fetchCut("rec-vazio", 0, 1000); } catch (const infrastructure::P6UnavailableError& e) {
        failed = std::string(e.what()).find("not an MP4") != std::string::npos;
    }
    ODS_CHECK(failed);
    const int before = api.requests();
    failed = false;
    try { (void)client.fetchCut("../etc", 0, 1000); } catch (const infrastructure::P6UnavailableError&) { failed = true; }
    ODS_CHECK(failed);
    failed = false;
    try { (void)client.fetchCut("rec-epi-01", 2000, 2000); } catch (const infrastructure::P6UnavailableError&) { failed = true; }
    ODS_CHECK(failed);
    ODS_CHECK(api.requests() == before);  // recusados antes de chamar o P6

    // Metadados: camera e duracao; 404 vira "gravacao nao existe".
    const auto info = client.describeRecording("rec-ver6-01");
    ODS_CHECK(info.recordingId == "rec-ver6-01");
    ODS_CHECK(info.sourceId == "VER6");
    ODS_CHECK(info.durationMs == 55472);
    ODS_CHECK(client.describeRecording("rec-vazio").durationMs == 0);  // duracao desconhecida
    bool notFound = false;
    try { (void)client.describeRecording("rec-nao-existe"); } catch (const infrastructure::P6RecordingNotFoundError&) { notFound = true; }
    ODS_CHECK(notFound);
    notFound = false;
    try { (void)client.describeRecording("../etc"); } catch (const infrastructure::P6RecordingNotFoundError&) { notFound = true; }
    ODS_CHECK(notFound);

    // Prefixo de caminho e https.
    infrastructure::HttpP6RecordingClient::Options prefixed;
    prefixed.baseUrl = "http://p6.exemplo:8080/api/p6";
    ODS_CHECK(infrastructure::HttpP6RecordingClient(prefixed).cutPath("rec-1", 0, 5) ==
              "/api/p6/recordings/rec-1/stream?start_ms=0&end_ms=5");
    bool rejected = false;
    try {
        infrastructure::HttpP6RecordingClient::Options https;
        https.baseUrl = "https://p6:8080";
        infrastructure::HttpP6RecordingClient refused(https);
    } catch (const domain::ODSBaseException&) {
        rejected = true;
    }
    ODS_CHECK(rejected);
}

// Porta livre e FECHADA (ninguem escutando): o connect e recusado na hora.
// So bind_to_any_port deixaria a porta escutando sem aceitar, e o cliente
// esperaria o tempo de leitura inteiro; por isso o servidor sobe e para.
int closed_port() {
    httplib::Server probe;
    const int port = probe.bind_to_any_port("127.0.0.1");
    std::thread thread([&probe] { probe.listen_after_bind(); });
    probe.wait_until_ready();
    probe.stop();
    thread.join();
    return port;
}

void test_client_reports_p6_down() {
    infrastructure::HttpP6RecordingClient::Options options;
    options.baseUrl = "http://127.0.0.1:" + std::to_string(closed_port());
    options.attempts = 2;
    options.connectTimeoutSeconds = 1.0;
    options.readTimeoutSeconds = 2.0;
    infrastructure::HttpP6RecordingClient client(options);
    bool failed = false;
    try { (void)client.fetchCut("rec-epi-01", 0, 1000); } catch (const infrastructure::P6UnavailableError& e) {
        failed = std::string(e.what()).find("no response from P6") != std::string::npos;
    }
    ODS_CHECK(failed);
    // P6 fora do ar nao e "gravacao inexistente".
    bool down = false;
    try {
        (void)client.describeRecording("rec-ver6-01");
    } catch (const infrastructure::P6RecordingNotFoundError&) {
        down = false;
    } catch (const infrastructure::P6UnavailableError& e) {
        down = std::string(e.what()).find("no response from P6") != std::string::npos;
    }
    ODS_CHECK(down);
}

// Envelopes do P6 alimentam a linha do tempo; os de outros componentes e as
// sessoes LIVE nao.
void test_handler_feeds_the_timeline_only_with_p6_replay() {
    auto timeline = std::make_shared<infrastructure::P6ReplayTimeline>();
    infrastructure::P6TimelineHandler handler(timeline);
    handler("ods.session.started", session_started("sessao-p4", 0.0, "START", "P4"));
    handler("ods.session.started", session_started("sessao-live", 0.0, "START", "P6", "LIVE"));
    ODS_CHECK(!timeline->coverage(kT0 + 5 * kSecond).any);

    feed_playing_replay(handler);
    const auto coverage = timeline->coverage(kT0 + 10 * kSecond);
    ODS_CHECK(coverage.any);
    ODS_CHECK(coverage.sessionId == "sessao-a");
    ODS_CHECK(coverage.recordingId == "rec-epi-01");
    ODS_CHECK(coverage.oldestNs == kT0);
    ODS_CHECK(coverage.statesReceived == 10);
    ODS_CHECK(timeline->positionAt("sessao-a", kT0 + 5 * kSecond) == 4790);
}

// Extracao: janela -> recorte do P6 -> segmento com o MP4 pronto, e o caso de
// uso grava esses bytes como clipe (hash, janela efetiva).
void test_source_and_use_case_turn_a_window_into_a_clip() {
    FakeP6Api api;
    auto timeline = std::make_shared<infrastructure::P6ReplayTimeline>();
    infrastructure::P6TimelineHandler handler(timeline);
    feed_playing_replay(handler);
    infrastructure::HttpP6RecordingClient::Options options;
    options.baseUrl = api.url();
    auto source = std::make_shared<infrastructure::P6HttpCaptureSource>(
        timeline, std::make_shared<infrastructure::HttpP6RecordingClient>(options),
        std::make_shared<FixedClock>(10.0));

    ODS_CHECK(source->bufferStats().hasFrames);
    ODS_CHECK(source->newestCaptureTsNs() == kT0 + 10 * kSecond);
    ODS_CHECK(source->toCaptureTsNs(wall(3.5)) == kT0 + 3500000000LL);
    ODS_CHECK(source->toWallClock(kT0 + 3500000000LL) == wall(3.5));
    ODS_CHECK(!source->sourceStalled());
    ODS_CHECK(source->bufferStats().fillRatio() == 0.0);

    const auto segment = source->extractCaptureWindow(domain::CaptureWindow(kT0 + 5 * kSecond, kT0 + 8 * kSecond), 0.0);
    ODS_CHECK(segment.frames.empty());
    ODS_CHECK(infrastructure::looks_like_mp4(segment.container));
    ODS_CHECK(segment.sessionId == "sessao-a");
    ODS_CHECK(api.lastQuery() == "rec-epi-01?4790-7664");

    auto repository = std::make_shared<infrastructure::InMemoryMediaClipRepository>();
    auto storage = std::make_shared<test::InMemoryFileStorage>();
    application::ExtractClipUseCase useCase(repository, source, storage, source,
                                            std::make_shared<infrastructure::P6ContainerMuxer>());
    ODS_CHECK(useCase.supportsCaptureWindows());
    // Janela que comeca antes do replay: cortada ao inicio dele (t=0).
    const auto clip = useCase.executeCaptureWindow(
        "", domain::CaptureWindow(kT0 - 3 * kSecond, kT0 + 2 * kSecond), "/clips/p6.mp4", 0.0, "clip-p6");
    ODS_CHECK(clip.clipId() == "clip-p6");
    ODS_CHECK(api.lastQuery() == "rec-epi-01?0-1916");
    const auto& written = storage->contents("/clips/p6.mp4");
    ODS_CHECK(infrastructure::looks_like_mp4(written));
    ODS_CHECK(clip.sha256Hash() == infrastructure::compute_sha256_hex(written));
    ODS_CHECK(clip.timeWindow().startTime() == wall(0.0));
    ODS_CHECK(clip.timeWindow().endTime() == wall(2.0));

    // Sem passagem que cubra a janela: fora do buffer (OUT_OF_BUFFER).
    bool outOfBuffer = false;
    try {
        (void)source->extractCaptureWindow(domain::CaptureWindow(kT0 - 30 * kSecond, kT0 - 20 * kSecond), 0.0);
    } catch (const domain::OutOfBufferError&) {
        outOfBuffer = true;
    }
    ODS_CHECK(outOfBuffer);
    // Fim mais de max_post (10 s) alem do momento mais recente: recusa na
    // hora, como o ring buffer, sem pedir nada ao P6.
    const int requestsBefore = api.requests();
    bool tooLong = false;
    try {
        (void)source->extractCaptureWindow(domain::CaptureWindow(kT0 + 9 * kSecond, kT0 + 25 * kSecond), 30.0);
    } catch (const domain::PostWindowTooLongError&) {
        tooLong = true;
    }
    ODS_CHECK(tooLong);
    ODS_CHECK(api.requests() == requestsBefore);
    // O caminho legado (start_ms/end_ms de parede) nao existe neste modo.
    bool legacyRefused = false;
    try { (void)source->readWindow(wall(1.0), wall(2.0)); } catch (const domain::MediaBufferEmptyError&) { legacyRefused = true; }
    ODS_CHECK(legacyRefused);
}

// O comando do barramento atravessa tudo: reply OK + ods.s4.clip com a sessao
// do P6; sem replay, ERROR OUT_OF_BUFFER; com o P6 respondendo 404, o ERROR
// traz o motivo.
void test_capture_command_end_to_end() {
    FakeP6Api api;
    const auto mediaDir = (std::filesystem::temp_directory_path() / "s4-test-p6-http").string();

    auto run = [&](bool withReplay, const std::string& recording) {
        auto timeline = std::make_shared<infrastructure::P6ReplayTimeline>();
        infrastructure::P6TimelineHandler feed(timeline);
        if (withReplay) feed_playing_replay(feed, recording);
        infrastructure::HttpP6RecordingClient::Options options;
        options.baseUrl = api.url();
        options.attempts = 1;
        auto source = std::make_shared<infrastructure::P6HttpCaptureSource>(
            timeline, std::make_shared<infrastructure::HttpP6RecordingClient>(options),
            std::make_shared<FixedClock>(10.0));
        auto repository = std::make_shared<infrastructure::InMemoryMediaClipRepository>();
        auto useCase = std::make_shared<application::ExtractClipUseCase>(
            repository, source, std::make_shared<test::InMemoryFileStorage>(), source,
            std::make_shared<infrastructure::P6ContainerMuxer>());
        auto transport = std::make_shared<RecordingTransport>();
        infrastructure::CaptureCommandHandler handler(useCase, repository, transport, "cam-epi", mediaDir);

        B3Envelope command;
        command.messageType = "command";
        command.messageId = infrastructure::generate_message_id();
        command.schema = "ods.s4.capture.command";
        command.producer = "B4";
        command.publishedAt = iso(10.0);
        command.payload = {{"media_type", "CLIP"}, {"start_at", iso(4.0)}, {"end_at", iso(9.0)}};
        handler("ods.s4.capture.command", command);
        return std::make_pair(command.messageId, transport);
    };

    {
        auto [messageId, transport] = run(true, "rec-epi-01");
        std::lock_guard<std::mutex> lock(transport->mutex);
        ODS_CHECK(transport->published.size() == 2);
        ODS_CHECK(transport->published[0].first == "ods.s4.capture.reply");
        ODS_CHECK(transport->published[0].second.payload["status"] == "OK");
        ODS_CHECK(transport->published[1].first == "ods.s4.clip");
        ODS_CHECK(transport->published[1].second.correlationId == messageId);
        ODS_CHECK(api.lastQuery() == "rec-epi-01?3832-8622");
    }
    {
        auto [messageId, transport] = run(false, "rec-epi-01");
        std::lock_guard<std::mutex> lock(transport->mutex);
        ODS_CHECK(transport->published.size() == 1);
        ODS_CHECK(transport->published[0].second.payload["status"] == "ERROR");
        ODS_CHECK(transport->published[0].second.payload["error"]["code"] == "OUT_OF_BUFFER");
    }
    {
        auto [messageId, transport] = run(true, "rec-404");
        std::lock_guard<std::mutex> lock(transport->mutex);
        ODS_CHECK(transport->published.size() == 2);  // OK imediato, depois o ERROR do P6
        ODS_CHECK(transport->published[1].first == "ods.s4.capture.reply");
        ODS_CHECK(transport->published[1].second.payload["error"]["code"] == "OUT_OF_BUFFER");
        const std::string message = transport->published[1].second.payload["error"]["message"];
        ODS_CHECK(message.find("HTTP 404") != std::string::npos);
    }
    std::filesystem::remove_all(mediaDir);
}

// Recorte direto de uma gravacao (reconstruir a evidencia de um teste
// antigo): sem replay nenhum tocando, o trecho sai do arquivo do P6, ligado ao
// event_id original e com o instante ORIGINAL no descritor. A gravacao precisa
// existir e ser da camera pedida; o fim que passa da duracao e cortado.
void test_capture_command_cuts_a_recording_directly() {
    FakeP6Api api;
    const auto mediaDir = (std::filesystem::temp_directory_path() / "s4-test-p6-recording").string();
    infrastructure::HttpP6RecordingClient::Options options;
    options.baseUrl = api.url();
    options.attempts = 1;
    auto client = std::make_shared<infrastructure::HttpP6RecordingClient>(options);
    // Linha do tempo vazia: o P6 nao esta tocando nada.
    auto source = std::make_shared<infrastructure::P6HttpCaptureSource>(
        std::make_shared<infrastructure::P6ReplayTimeline>(), client, std::make_shared<FixedClock>(10.0));

    const std::string eventId = "9a976c86-3662-5ea9-af00-f529d5676dc2";
    const auto original = [](const char* text) { return *application::from_iso8601(text); };

    struct Result {
        std::string messageId;
        std::shared_ptr<RecordingTransport> transport;
        std::shared_ptr<infrastructure::InMemoryMediaClipRepository> repository;
        std::shared_ptr<test::InMemoryFileStorage> storage;
    };
    auto send = [&](const nlohmann::json& payload, bool withClient = true) {
        Result r;
        r.repository = std::make_shared<infrastructure::InMemoryMediaClipRepository>();
        r.storage = std::make_shared<test::InMemoryFileStorage>();
        auto useCase = std::make_shared<application::ExtractClipUseCase>(
            r.repository, source, r.storage, source, std::make_shared<infrastructure::P6ContainerMuxer>());
        r.transport = std::make_shared<RecordingTransport>();
        infrastructure::CaptureCommandHandler handler(useCase, r.repository, r.transport, "cam-epi", mediaDir,
                                                      nullptr, withClient ? client : nullptr);
        B3Envelope command;
        command.messageType = "command";
        command.messageId = infrastructure::generate_message_id();
        command.schema = "ods.s4.capture.command";
        command.producer = "A3";
        command.publishedAt = iso(10.0);
        command.payload = payload;
        handler("ods.s4.capture.command", command);
        r.messageId = command.messageId;
        return r;
    };
    auto request = [&](const nlohmann::json& changes, std::initializer_list<const char*> drop = {}) {
        nlohmann::json p = {{"event_id", eventId}, {"source_id", "VER6"}, {"media_type", "CLIP"},
                            {"recording_id", "rec-ver6-01"}, {"recording_start_ms", 12000},
                            {"recording_end_ms", 22000}, {"start_at", "2026-12-04T13:27:39.000Z"},
                            {"end_at", "2026-12-04T13:27:49.000Z"}};
        if (changes.is_object()) p.update(changes);
        for (const char* key : drop) p.erase(key);
        return p;
    };
    auto single_error = [](const Result& r, const std::string& code, const std::string& fragment) {
        std::lock_guard<std::mutex> lock(r.transport->mutex);
        if (r.transport->published.size() != 1) return false;
        const auto& reply = r.transport->published[0].second;
        const std::string message = reply.payload["error"]["message"];
        return r.transport->published[0].first == "ods.s4.capture.reply" &&
               reply.correlationId == r.messageId && reply.payload["status"] == "ERROR" &&
               reply.payload["error"]["code"] == code && message.find(fragment) != std::string::npos;
    };

    {   // Sucesso: OK + ods.s4.clip com o event_id e o instante originais.
        const auto r = send(request({}));
        std::lock_guard<std::mutex> lock(r.transport->mutex);
        ODS_CHECK(r.transport->published.size() == 2);
        ODS_CHECK(r.transport->published[0].first == "ods.s4.capture.reply");
        ODS_CHECK(r.transport->published[0].second.payload["status"] == "OK");
        const std::string clipId = r.transport->published[0].second.payload["clip_id"];
        ODS_CHECK(r.transport->published[1].first == "ods.s4.clip");
        const auto& clipEvent = r.transport->published[1].second;
        ODS_CHECK(clipEvent.correlationId == r.messageId);
        ODS_CHECK(clipEvent.sourceId == "VER6");
        ODS_CHECK(clipEvent.payload["clip_id"] == clipId);
        ODS_CHECK(clipEvent.payload["event_id"] == eventId);
        ODS_CHECK(clipEvent.payload["start_at"] == application::to_iso8601(original("2026-12-04T13:27:39Z")));
        ODS_CHECK(clipEvent.payload["end_at"] == application::to_iso8601(original("2026-12-04T13:27:49Z")));
        ODS_CHECK(api.lastQuery() == "rec-ver6-01?12000-22000");
        const auto clips = r.repository->findByEventId(eventId);
        ODS_CHECK(clips.size() == 1);
        ODS_CHECK(clips[0].clipId() == clipId);
        ODS_CHECK(clips[0].timeWindow().startTime() == original("2026-12-04T13:27:39Z"));
        const auto& written = r.storage->contents(clips[0].filePath());
        ODS_CHECK(infrastructure::looks_like_mp4(written));
        ODS_CHECK(std::string(written.begin(), written.end()).find("start=12000;end=22000") != std::string::npos);
        ODS_CHECK(clips[0].sha256Hash() == infrastructure::compute_sha256_hex(written));
    }
    {   // Camera em outra caixa e sem source_id: aceitas, rotulo como o P6 registra.
        for (const auto& payload : {request({{"source_id", "ver6"}}), request({}, {"source_id"})}) {
            const auto r = send(payload);
            std::lock_guard<std::mutex> lock(r.transport->mutex);
            ODS_CHECK(r.transport->published.size() == 2);
            ODS_CHECK(r.transport->published[1].second.sourceId == "VER6");
        }
    }
    {   // Fim alem da duracao (55472 ms): corta no fim e encurta o descritor igual.
        const auto r = send(request({{"recording_start_ms", 50000}, {"recording_end_ms", 60000}}));
        ODS_CHECK(api.lastQuery() == "rec-ver6-01?50000-55472");
        const auto clips = r.repository->findByEventId(eventId);
        ODS_CHECK(clips.size() == 1);
        ODS_CHECK(clips[0].timeWindow().endTime() ==
                  original("2026-12-04T13:27:39Z") + std::chrono::milliseconds(5472));
    }

    // Recusas na hora, numa resposta so, sem pedir o trecho ao P6.
    const int cutsBefore = api.requests();
    ODS_CHECK(single_error(send(request({{"source_id", "cam-epi"}})), "SOURCE_NOT_FOUND", "from camera 'VER6'"));
    ODS_CHECK(single_error(send(request({{"recording_id", "rec-nao-existe"}})), "SOURCE_NOT_FOUND", "HTTP 404"));
    ODS_CHECK(single_error(send(request({}), false), "SOURCE_NOT_FOUND", "--p6-http-url"));
    ODS_CHECK(single_error(send(request({{"recording_start_ms", 56000}, {"recording_end_ms", 60000}})),
                           "OUT_OF_BUFFER", "past the end"));
    ODS_CHECK(single_error(send(request({{"recording_start_ms", 0}, {"recording_end_ms", 400000}})),
                           "OUT_OF_BUFFER", "longer than"));
    ODS_CHECK(single_error(send(request({}, {"start_at"})), "OUT_OF_BUFFER", "start_at and end_at"));
    ODS_CHECK(single_error(send(request({{"end_at", "2026-12-04T13:27:30.000Z"}})), "OUT_OF_BUFFER", "start_at and end_at"));
    ODS_CHECK(single_error(send(request({}, {"recording_end_ms"})), "OUT_OF_BUFFER", "recording_start_ms and recording_end_ms"));
    ODS_CHECK(single_error(send(request({{"recording_start_ms", -5}})), "OUT_OF_BUFFER", "recording_start_ms and recording_end_ms"));
    ODS_CHECK(single_error(send(request({{"recording_end_ms", 1e300}})), "OUT_OF_BUFFER", "recording_start_ms and recording_end_ms"));
    ODS_CHECK(single_error(send(request({{"recording_start_ms", "12000"}})), "OUT_OF_BUFFER", "recording_start_ms and recording_end_ms"));
    ODS_CHECK(single_error(send(request({{"media_type", "SNAPSHOT"}})), "OUT_OF_BUFFER", "CLIP only"));
    ODS_CHECK(api.requests() == cutsBefore);

    {   // O P6 aceita a gravacao mas o recorte falha: OK, depois o ERROR com o motivo.
        const auto r = send(request({{"recording_id", "rec-vazio"}}));
        std::lock_guard<std::mutex> lock(r.transport->mutex);
        ODS_CHECK(r.transport->published.size() == 2);
        ODS_CHECK(r.transport->published[0].second.payload["status"] == "OK");
        ODS_CHECK(r.transport->published[1].first == "ods.s4.capture.reply");
        ODS_CHECK(r.transport->published[1].second.payload["error"]["code"] == "OUT_OF_BUFFER");
        const std::string message = r.transport->published[1].second.payload["error"]["message"];
        ODS_CHECK(message.find("not an MP4") != std::string::npos);
        ODS_CHECK(r.repository->findByEventId(eventId).empty());
    }
    std::filesystem::remove_all(mediaDir);
}

// POST /api/v1/events no modo P6: 201 com o recorte; P6 com erro -> 503 no
// formato de erro da 6c (falha da fonte, nao do S4).
void test_http_post_event_with_p6_input() {
    FakeP6Api api;
    const auto mediaDir = (std::filesystem::temp_directory_path() / "s4-test-p6-post").string();
    for (const std::string recording : {"rec-epi-01", "rec-404"}) {
        auto timeline = std::make_shared<infrastructure::P6ReplayTimeline>();
        infrastructure::P6TimelineHandler feed(timeline);
        feed_playing_replay(feed, recording);
        infrastructure::HttpP6RecordingClient::Options options;
        options.baseUrl = api.url();
        options.attempts = 1;
        auto source = std::make_shared<infrastructure::P6HttpCaptureSource>(
            timeline, std::make_shared<infrastructure::HttpP6RecordingClient>(options),
            std::make_shared<FixedClock>(10.0));
        auto repository = std::make_shared<infrastructure::InMemoryMediaClipRepository>();
        auto useCase = std::make_shared<application::ExtractClipUseCase>(
            repository, source, std::make_shared<test::InMemoryFileStorage>(), source,
            std::make_shared<infrastructure::P6ContainerMuxer>());
        presentation::ClipDescriptorHttpServer server(repository, useCase, mediaDir);
        ODS_CHECK(server.bind(0));
        ODS_CHECK(server.start());
        httplib::Client client("127.0.0.1", server.port());
        const auto response = client.Post("/api/v1/events",
            R"({"event_id":"7d0c8a9e-2f4b-4c1a-9e3d-5b6a7c8d9e0f","pre_window_seconds":2,"post_window_seconds":0})",
            "application/json");
        ODS_CHECK(response);
        if (recording == "rec-epi-01") {
            ODS_CHECK(response->status == 201);
            ODS_CHECK(api.lastQuery() == "rec-epi-01?7664-9580");
        } else {
            ODS_CHECK(response->status == 503);
            ODS_CHECK(response->body.find("OUT_OF_BUFFER") != std::string::npos);
            ODS_CHECK(response->body.find("HTTP 404") != std::string::npos);
        }
        // Janela impossivel (30 s no futuro): 422 OUT_OF_BUFFER na hora, como
        // no buffer continuo (o ~/testar-api-s4.sh confere isto).
        const auto started = std::chrono::steady_clock::now();
        const auto impossible = client.Post("/api/v1/events",
            R"({"pre_window_seconds":1,"post_window_seconds":30})", "application/json");
        ODS_CHECK(impossible && impossible->status == 422);
        ODS_CHECK(impossible->body.find("OUT_OF_BUFFER") != std::string::npos);
        ODS_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
        const auto stats = client.Get("/api/v1/buffer/stats");
        ODS_CHECK(stats && stats->status == 200);
        ODS_CHECK(stats->body.find("\"has_frames\": true") != std::string::npos);
        server.stop();
    }
    std::filesystem::remove_all(mediaDir);
}

// Caso relatado pelo A3: o P6 tocou o rec-epi-01 e depois o rec-ver6-01. O
// evento do VER6 tem que gerar clipe do rec-ver6-01; no horario em que so o
// EPI tocava, nao sai clipe (nunca o video de outra equipe). Comando sem
// source_id sai rotulado com a camera do replay ativo.
void test_events_only_use_their_own_source() {
    FakeP6Api api;
    const auto mediaDir = (std::filesystem::temp_directory_path() / "s4-test-p6-source").string();
    auto timeline = std::make_shared<infrastructure::P6ReplayTimeline>();
    infrastructure::P6TimelineHandler feed(timeline);
    feed("ods.session.started", session_started("sessao-epi", 0.0, "START"));
    for (int s = 1; s <= 9; ++s) {
        feed("ods.p6.replay.state", replay_state("sessao-epi", s, "PLAYING", 958 * s));
    }
    B3Envelope ver6Start = session_started("sessao-ver6", 10.0, "START");
    ver6Start.sourceId = "VER6";
    ver6Start.payload["sources"] = {"VER6"};
    ver6Start.payload["recording_id"] = "rec-ver6-01";
    feed("ods.session.started", ver6Start);
    for (int s = 11; s <= 20; ++s) {
        B3Envelope state = replay_state("sessao-ver6", s, "PLAYING", 958 * (s - 10), "rec-ver6-01");
        state.sourceId = "VER6";
        feed("ods.p6.replay.state", state);
    }

    infrastructure::HttpP6RecordingClient::Options options;
    options.baseUrl = api.url();
    options.attempts = 1;
    auto source = std::make_shared<infrastructure::P6HttpCaptureSource>(
        timeline, std::make_shared<infrastructure::HttpP6RecordingClient>(options),
        std::make_shared<FixedClock>(20.0));
    ODS_CHECK(source->activeSourceId() == "VER6");
    auto repository = std::make_shared<infrastructure::InMemoryMediaClipRepository>();
    auto useCase = std::make_shared<application::ExtractClipUseCase>(
        repository, source, std::make_shared<test::InMemoryFileStorage>(), source,
        std::make_shared<infrastructure::P6ContainerMuxer>());
    auto transport = std::make_shared<RecordingTransport>();
    infrastructure::S2CaptureOptions s2Options;
    s2Options.preSeconds = 2.0;
    s2Options.postSeconds = 1.0;
    s2Options.maxEventAgeSeconds = 1e9;  // os instantes do teste sao fixos
    infrastructure::S2EventHandler s2(useCase, repository, transport, "cam-epi", mediaDir, nullptr, s2Options);

    auto s2_event = [](const std::string& eventId, const std::string& camera, double startedAt) {
        B3Envelope env;
        env.messageType = "event";
        env.messageId = infrastructure::generate_message_id();
        env.schema = "ods.s2.event";
        env.producer = "S2";
        env.publishedAt = iso(startedAt);
        env.capturedAt = iso(startedAt);
        env.sourceId = camera;
        env.payload = {{"event_id", eventId}, {"status", "CONFIRMED"}, {"phase", "STARTED"},
                       {"started_at", iso(startedAt)}};
        return env;
    };
    auto clips_published = [&] {
        std::lock_guard<std::mutex> lock(transport->mutex);
        std::vector<B3Envelope> clips;
        for (const auto& item : transport->published) {
            if (item.first == "ods.s4.clip") clips.push_back(item.second);
        }
        return clips;
    };

    // VER6 no horario do VER6: clipe do rec-ver6-01, rotulado VER6.
    s2("ods.s2.event", s2_event("11111111-0000-4000-8000-000000000006", "VER6", 15.0));
    ODS_CHECK(api.lastQuery() == "rec-ver6-01?2874-5748");  // janela 13-16 s
    auto clips = clips_published();
    ODS_CHECK(clips.size() == 1 && clips[0].sourceId == "VER6");

    // VER6 no horario em que so o EPI tocava: nenhum clipe, nenhum pedido ao P6.
    const int before = api.requests();
    s2("ods.s2.event", s2_event("22222222-0000-4000-8000-000000000006", "VER6", 5.0));
    ODS_CHECK(api.requests() == before);
    ODS_CHECK(clips_published().size() == 1);

    // EPI no horario do EPI continua funcionando.
    s2("ods.s2.event", s2_event("33333333-0000-4000-8000-000000000006", "cam-epi", 5.0));
    ODS_CHECK(api.lastQuery() == "rec-epi-01?2874-5748");

    // Comando sem source_id: rotulo da camera do replay ativo (VER6), nao --camera.
    infrastructure::CaptureCommandHandler commands(useCase, repository, transport, "cam-epi", mediaDir);
    B3Envelope command;
    command.messageType = "command";
    command.messageId = infrastructure::generate_message_id();
    command.schema = "ods.s4.capture.command";
    command.producer = "B4";
    command.publishedAt = iso(20.0);
    command.payload = {{"media_type", "CLIP"}, {"start_at", iso(16.0)}, {"end_at", iso(19.0)}};
    commands("ods.s4.capture.command", command);
    clips = clips_published();
    ODS_CHECK(clips.size() == 3 && clips.back().sourceId == "VER6");
    ODS_CHECK(api.lastQuery() == "rec-ver6-01?5748-8622");
    std::filesystem::remove_all(mediaDir);
}

// Visto na VM em 09/12: o P6 parou o replay do rec-esteira-01 e, minutos
// depois, 6 pedidos receberam todos o ultimo segundo daquele replay. Com o
// P6 parado, pedido fora do que foi tocado e recusado na hora, sem pedir nada
// ao P6.
void test_stopped_replay_is_not_reused_for_later_requests() {
    FakeP6Api api;
    const auto mediaDir = (std::filesystem::temp_directory_path() / "s4-test-p6-stopped").string();
    auto timeline = std::make_shared<infrastructure::P6ReplayTimeline>();
    infrastructure::P6TimelineHandler feed(timeline);
    feed("ods.session.started", session_started("sessao-a", 0.0, "START"));
    for (int s = 1; s <= 5; ++s) {
        feed("ods.p6.replay.state", replay_state("sessao-a", s, "PLAYING", 958 * s));
    }
    feed("ods.p6.replay.state", replay_state("sessao-a", 5.5, "STOPPED", 5270));

    infrastructure::HttpP6RecordingClient::Options options;
    options.baseUrl = api.url();
    options.attempts = 1;
    auto source = std::make_shared<infrastructure::P6HttpCaptureSource>(
        timeline, std::make_shared<infrastructure::HttpP6RecordingClient>(options),
        std::make_shared<FixedClock>(240.0));  // 4 min depois do STOP
    ODS_CHECK(source->sourceStalled());
    auto repository = std::make_shared<infrastructure::InMemoryMediaClipRepository>();
    auto useCase = std::make_shared<application::ExtractClipUseCase>(
        repository, source, std::make_shared<test::InMemoryFileStorage>(), source,
        std::make_shared<infrastructure::P6ContainerMuxer>());
    auto transport = std::make_shared<RecordingTransport>();
    infrastructure::CaptureCommandHandler commands(useCase, repository, transport, "cam-epi", mediaDir);

    auto snapshot_at = [&](double at) {
        B3Envelope command;
        command.messageType = "command";
        command.messageId = infrastructure::generate_message_id();
        command.schema = "ods.s4.capture.command";
        command.producer = "A3";
        command.publishedAt = iso(at);
        command.payload = {{"media_type", "SNAPSHOT"}, {"at", iso(at)}};
        commands("ods.s4.capture.command", command);
    };
    const int before = api.requests();
    snapshot_at(238.0);
    {
        std::lock_guard<std::mutex> lock(transport->mutex);
        ODS_CHECK(transport->published.size() == 1);
        ODS_CHECK(transport->published[0].second.payload["status"] == "ERROR");
        ODS_CHECK(transport->published[0].second.payload["error"]["code"] == "OUT_OF_BUFFER");
    }
    ODS_CHECK(api.requests() == before);

    // Dentro do que foi tocado, o mesmo replay parado ainda serve.
    snapshot_at(3.0);
    {
        std::lock_guard<std::mutex> lock(transport->mutex);
        ODS_CHECK(transport->published.size() == 3);
        ODS_CHECK(transport->published[2].first == "ods.s4.clip");
    }
    ODS_CHECK(api.lastQuery() == "rec-epi-01?2395-3395");
    std::filesystem::remove_all(mediaDir);
}

} // namespace

int main() {
    test_client_builds_route_and_validates_the_answer();
    test_client_reports_p6_down();
    test_handler_feeds_the_timeline_only_with_p6_replay();
    test_source_and_use_case_turn_a_window_into_a_clip();
    test_capture_command_end_to_end();
    test_capture_command_cuts_a_recording_directly();
    test_http_post_event_with_p6_input();
    test_events_only_use_their_own_source();
    test_stopped_replay_is_not_reused_for_later_requests();
    std::cout << "test_p6_http_source: OK\n";
    return 0;
}
