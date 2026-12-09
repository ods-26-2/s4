
#include "s4/infrastructure/b3_bus/kafka_event_transport.hpp"
#include "s4/infrastructure/b3_bus/message_router.hpp"
#include "s4/infrastructure/b3_bus/clip_payload.hpp"
#include "s4/infrastructure/b3_bus/extraction_worker.hpp"
#include "s4/infrastructure/b3_bus/handlers/session_started_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/s2_event_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/capture_command_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/clip_query_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/p6_replay_handler.hpp"
#include "s4/infrastructure/b3_bus/handlers/p6_timeline_handler.hpp"
#include "s4/infrastructure/p6/p6_http_capture_source.hpp"
#include "s4/infrastructure/gstreamer/p6_replay_frame_source.hpp"
#include "s4/application/use_cases/extract_clip.hpp"
#include "s4/application/use_cases/purge_media.hpp"
#include "s4/domain/strategies/disk_quota_fifo_strategy.hpp"
#include "s4/domain/strategies/lgpd_retention_strategy.hpp"
#include "s4/infrastructure/database/sqlite_media_clip_repository.hpp"
#include "s4/infrastructure/filesystem/file_storage.hpp"
#include "s4/infrastructure/gstreamer/ring_buffer_ram_facade.hpp"
#include "s4/infrastructure/retention/json_lines_purge_log.hpp"
#include "s4/infrastructure/retention/purge_daemon.hpp"
#include "s4/infrastructure/retention/media_directory_usage_provider.hpp"
#include "s4/infrastructure/retention/statvfs_disk_usage_provider.hpp"
#include "s4/infrastructure/retention/system_clock.hpp"
#include "s4/infrastructure/ringbuffer/fake_p4_producer.hpp"
#include "s4/infrastructure/ringbuffer/synthetic_frame_source.hpp"
#include "s4/infrastructure/gstreamer/software_h264_encoder.hpp"
#include "s4/presentation/http/clip_descriptor_http_server.hpp"

#if ODS_S4_WITH_GSTREAMER
#include "s4/infrastructure/gstreamer/appsink_frame_source.hpp"
#include "s4/infrastructure/gstreamer/gstreamer_mp4_muxer.hpp"
#include "s4/infrastructure/gstreamer/p4_raw_frame_encoder_source.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

volatile std::sig_atomic_t g_stopRequested = 0;

void on_signal(int) {
    g_stopRequested = 1;
}

void print_usage(const char* program) {
    std::cerr << "usage: " << program
              << " [--port PORT] [--db PATH] [--media-dir PATH]\n"
                 "       [--source FILE | --p4-fake | --p4-shm SOCKET] [--scenario] [--camera ID]\n"
                 "       [--width W] [--height H] [--fps F]\n"
                 "       [--encoder-preset NAME] [--encoder-bitrate BPS] [--gop N] [--encoder-threads N]\n"
                 "       [--window-seconds N] [--bitrate BPS]\n"
                 "       [--pre-roll-seconds N] [--max-rule-persistence-seconds N]\n"
                 "       [--event-latency-seconds N] [--max-post-seconds N]\n"
                 "       [--retention-days DAYS] [--snapshot-retention-days DAYS]\n"
                 "       [--quota-trigger RATIO] [--quota-target RATIO] [--media-quota-bytes BYTES]\n"
                 "       [--sweep-interval SECONDS] [--disk-check-interval SECONDS] [--purge-log PATH]\n"
                 "\n"
                 "  --source FILE     replay de um MP4 H.264 existente, em vez da\n"
                 "                    fonte sintetica. E o caminho que produz um clipe\n"
                 "                    MP4 de verdade a partir de video de verdade.\n"
                 "  --source-realtime  toca o replay em tempo real, para o relogio de\n"
                 "                    captura acompanhar o de parede\n"
                 "  --source-loop     repete o replay ao chegar ao fim; o relogio de\n"
                 "                    captura continua monotonico entre os ciclos\n"
                 "  --scenario        extrai um clipe de demonstracao na subida e\n"
                 "                    imprime o descriptor. Sem este flag o daemon so\n"
                 "                    serve a API.\n"
                 "  --p4-fake         S4.1/6c: P4 falso em processo (NV12 cru + ods.p4.frame),\n"
                 "                    codificado pelo x264enc; captured_at e sessao oficiais\n"
                 "  --p4-shm SOCKET   S4.1/6c: NV12 cru de P4 via shmsink, codificado pelo\n"
                 "                    x264enc; sem metadados, a sessao vem do marcador\n"
                 "  --p6-replay       fonte controlada pelo P6: recebe ods.session.started\n"
                 "                    e ods.p6.replay.state e toca o MP4 do cenario\n"
                 "  --replay-dir DIR  diretorio com <recording_id>.mp4 (ex.: /recordings,\n"
                 "                    montado do bucket GCS)\n"
                 "  --replay-cache-dir DIR  copia local dos MP4 (para seek rapido;\n"
                 "                    padrao: vazio = toca direto do replay-dir)\n"
                 "  --p6-http-url URL P6 como entrada: segue o replay do P6 pelo Kafka\n"
                 "                    (ods.session.started + ods.p6.replay.state) e pede\n"
                 "                    o recorte de cada clipe a API HTTP do P6\n"
                 "                    (ex.: http://10.128.0.5:8080). Exige o Kafka.\n"
                 "  Fonte de video tambem por ambiente (flags tem precedencia):\n"
                 "    ODS_S4_SOURCE, ODS_S4_P4_SHM, ODS_S4_P6_HTTP_URL, ODS_S4_WIDTH,\n"
                 "    ODS_S4_HEIGHT, ODS_S4_FPS\n"
                 "  --width/--height/--fps  formato combinado com P4 (padrao: 1280x720@30)\n"
                 "  --encoder-preset NAME  ultrafast|superfast|veryfast|faster|fast (padrao: ultrafast)\n"
                 "  --encoder-bitrate BPS  bitrate do x264enc; dimensiona o buffer nos\n"
                 "                    modos --p4-* (padrao: 4000000)\n"
                 "  --gop N           quadros entre keyframes (padrao: 30)\n"
                 "  --encoder-threads N  threads do x264 (padrao: 0 = automatico)\n"
                 "  --camera ID        id da camera (padrao: cam0)\n"
                 "  --window-seconds N  segundos de ring buffer (padrao: o maior entre 30\n"
                 "                    e a profundidade exigida; explicito e menor: erro)\n"
                 "  --bitrate BPS     bitrate nominal usado para dimensionar o\n"
                 "                    ring buffer em --source/sintetica (padrao: 134400)\n"
                 "  --pre-roll-seconds N  pre-rolagem dos clipes (padrao: 5)\n"
                 "  --max-rule-persistence-seconds N  maior min_duration + debounce entre\n"
                 "                    as regras da build (padrao: 8)\n"
                 "  --event-latency-seconds N  folga de entrega do evento S2 -> S4 (padrao: 2)\n"
                 "  --max-post-seconds N  post_s maximo de um pedido (padrao: 10)\n"
                 "\n"
                 "  --retention-days N   dias que um clipe fica guardado (padrao: 7, LGPD;\n"
                 "                    aceita fracao: 0.001 = 86 s, para demonstracao)\n"
                 "  --snapshot-retention-days N  prazo dos snapshots (padrao: o dos clipes)\n"
                 "  --media-quota-bytes N  teto do diretorio de midias do S4; vale o mais\n"
                 "                    apertado entre ele e o NVMe (padrao: 0 = so o NVMe)\n"
                 "  --quota-trigger R     ocupacao do NVMe que dispara o expurgo (padrao: 0.85)\n"
                 "  --quota-target R      ocupacao a que o expurgo volta (padrao: 0.80)\n"
                 "  --sweep-interval N      segundos entre varreduras de prazo (padrao: 3600)\n"
                 "  --disk-check-interval N  segundos entre consultas de statvfs (padrao: 30)\n"
                 "  --purge-log PATH        log JSONL do expurgo (padrao: ao lado do banco)\n"
                 "\n"
                 "  --kafka-brokers HOSTS   broker(s) do barramento B3, fornecidos pela\n"
                 "                    equipe de integracao; tambem ODS_S4_KAFKA_BROKERS\n"
                 "                    (sem broker o S4 sobe e atende apenas a API HTTP)\n"
                 "  --kafka-group-id ID     group.id do consumidor S4 (env ODS_S4_KAFKA_GROUP_ID)\n"
                 "  --kafka-client-id ID    client.id do S4 (env ODS_S4_KAFKA_CLIENT_ID)\n"
                 "  --kafka-disabled        nao conecta ao barramento mesmo com broker definido\n"
                 "  Seguranca (opcional, repassada ao librdkafka):\n"
                 "    ODS_S4_KAFKA_SECURITY_PROTOCOL, ODS_S4_KAFKA_SASL_MECHANISM,\n"
                 "    ODS_S4_KAFKA_SASL_USERNAME, ODS_S4_KAFKA_SASL_PASSWORD,\n"
                 "    ODS_S4_KAFKA_SSL_CA_LOCATION\n";
}

// S4.1 — de onde vem o video.
enum class CaptureInput { Synthetic, FileReplay, P4Fake, P4Shm, P6Replay, P6Http };

struct CaptureOptions {
    CaptureInput input{CaptureInput::Synthetic};
    std::string sourcePath;
    std::string p4ShmSocket;
    std::string replayDir;
    std::string replayCacheDir;
    // --p6-http-url: base da API HTTP do P6 (o video de cada clipe vem dela).
    std::string p6HttpUrl;
    bool replayRealtime{false};
    bool replayLoop{false};
    std::uint32_t width{1280};
    std::uint32_t height{720};
    double fps{30.0};
    ods::s4::infrastructure::SoftwareH264EncoderSettings encoder;
};

// S4.1 item 5 — o que as regras da build exigem do buffer. Padroes do exemplo
// da 6c (luva): 5 s de pre-rolagem, evento ~8 s depois do inicio da condicao.
struct DepthOptions {
    double preRollSeconds{5.0};
    double longestRulePersistenceSeconds{8.0};
    double eventLatencySeconds{2.0};
    double maxPostSeconds{10.0};
    std::optional<double> explicitWindowSeconds;
};

constexpr double kDefaultWindowSeconds = 30.0;

// Janela explicita menor que a exigida e erro (a fachada recusa); sem janela
// explicita, cresce ate a exigida para nao cortar o comeco de nenhum clipe.
double resolve_window_seconds(
    const DepthOptions& depth,
    const ods::s4::domain::BufferDepthRequirement& requirement
) {
    if (depth.explicitWindowSeconds.has_value()) {
        return *depth.explicitWindowSeconds;
    }
    return std::max(kDefaultWindowSeconds, requirement.requiredSeconds());
}

// S4.3 — parametros do expurgo. Os padroes sao os do guia: 7 dias (LGPD) e
// gatilho de 85% do NVMe.
struct RetentionOptions {
    double retentionDays{7.0};
    // Snapshot com prazo proprio (item 10). Sem o flag, segue o dos clipes.
    std::optional<double> snapshotRetentionDays;
    // Teto em bytes para o diretorio de midias do S4 (item 12). 0 = desligado:
    // so o statvfs do NVMe inteiro conta.
    std::uintmax_t mediaQuotaBytes{0};
    double quotaTrigger{ods::s4::domain::QuotaPolicy::kDefaultTriggerRatio};
    double quotaTarget{ods::s4::domain::QuotaPolicy::kDefaultTargetRatio};
    long long sweepIntervalSeconds{3600};
    long long diskCheckIntervalSeconds{30};
    std::string purgeLogPath;
};

// Os dois shared_ptr chegam POR COPIA e sao movidos para dentro do caso de uso.
// O chamador tambem precisa deles: o extrator de clipes usa o mesmo repositorio
// e o mesmo FileStorage, e um std::move no call site deixaria o extrator com
// ponteiro nulo — sintoma: expurgo funcionando e API sem responder.
ods::s4::domain::RetentionPolicy make_retention_policy(const RetentionOptions& options) {
    const auto toSeconds = [](double days) {
        return std::chrono::seconds(static_cast<long long>(days * 24 * 3600));
    };
    return ods::s4::domain::RetentionPolicy(
        toSeconds(options.retentionDays),
        toSeconds(options.snapshotRetentionDays.value_or(options.retentionDays)));
}

std::unique_ptr<ods::s4::infrastructure::PurgeDaemon> make_purge_daemon(
    const RetentionOptions& options,
    const ods::s4::domain::RetentionPolicy& retention,
    std::shared_ptr<ods::s4::domain::IMediaClipRepository> repository,
    std::shared_ptr<ods::s4::domain::IFileStorage> fileStorage,
    const std::string& mediaDir
) {
    using namespace ods::s4;
    const domain::QuotaPolicy quota(options.quotaTrigger, options.quotaTarget);
    std::shared_ptr<domain::IDiskUsageProvider> diskUsage =
        std::make_shared<infrastructure::StatvfsDiskUsageProvider>(mediaDir);
    if (options.mediaQuotaBytes > 0) {
        diskUsage = std::make_shared<infrastructure::MostPressingDiskUsageProvider>(
            std::vector<std::shared_ptr<const domain::IDiskUsageProvider>>{
                diskUsage,
                std::make_shared<infrastructure::MediaDirectoryUsageProvider>(
                    mediaDir, options.mediaQuotaBytes),
            });
    }

    auto purgeMedia = std::make_shared<application::PurgeMediaUseCase>(
        std::move(repository), std::move(fileStorage), diskUsage,
        std::make_shared<infrastructure::JsonLinesPurgeLog>(options.purgeLogPath),
        std::make_shared<infrastructure::SystemClock>(),
        std::vector<std::shared_ptr<const domain::IRetentionStrategy>>{
            std::make_shared<domain::LgpdRetentionStrategy>(retention),
            std::make_shared<domain::DiskQuotaFifoStrategy>(quota),
        });

    infrastructure::PurgeDaemonConfig config;
    config.retentionSweepInterval = std::chrono::seconds(options.sweepIntervalSeconds);
    config.diskCheckInterval = std::chrono::seconds(options.diskCheckIntervalSeconds);
    return std::make_unique<infrastructure::PurgeDaemon>(purgeMedia, diskUsage, quota, config);
}

// Quanto tempo o daemon espera a ingestao chegar num estado utilizavel antes
// de desistir. Em replay de arquivo isso e irrelevante (o arquivo inteiro cabe
// em centenas de milissegundos); numa camera real e o tempo que ela leva para
// encher a janela.
constexpr int kCaptureSettleTimeoutSeconds = 30;

// Quantas medicoes consecutivas precisam concordar para a ingestao ser
// considerada parada. Tres leituras com 100 ms de intervalo: um stream que
// parou e um stream que engasgou por mais de um quarto de segundo nao sao a
// mesma coisa, e esperar um unico zero seria correr.
constexpr int kStablePollsRequired = 3;
constexpr int kPollIntervalMs = 100;

// Espera o ring buffer ter material suficiente E, quando a fonte e finita,
// parar de crescer.
//
// A segunda condicao so se aplica ao replay de arquivo, e ai ela nao e um
// detalhe: o replay entrega os 10 minutos de video em ~500 ms, entao o primeiro
// poll pode encontrar o buffer ainda enchendo, com o "instante mais recente"
// parado no meio da gravacao. O cenario ancoraria num ponto que muda de
// execucao para execucao e produziria um clipe diferente a cada rodada — o smoke
// test acusaria hash instavel sem que nada estivesse obviamente quebrado.
//
// Numa fonte continua (camera ao vivo ou a sintetica do demo) a ingestao nunca
// para, e exigir que pare seria exigir o impossivel: o cenário ficaria 30
// segundos esperando e depois desistiria sem extrair nada. E o deadline que
// governa, porque o que importa ali e "ja tenho N segundos", nao "ja terminou".
bool wait_for_capture_to_settle(
    const std::shared_ptr<ods::s4::infrastructure::RingBufferRAMFacade>& mediaBuffer,
    double minSpanSeconds,
    bool sourceIsFinite
) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(kCaptureSettleTimeoutSeconds);
    std::uint64_t previousIngested = 0;
    double previousSpan = -1.0;
    int stablePolls = 0;

    while (std::chrono::steady_clock::now() < deadline && g_stopRequested == 0) {
        const auto stats = mediaBuffer->bufferStats();
        if (stats.hasFrames && stats.spanSeconds() >= minSpanSeconds) {
            if (!sourceIsFinite) {
                // So ter material basta: a janela [T - pre, T] que o cenario
                // pede ja esta no buffer, e o "depois do evento" e o proprio
                // instante mais recente.
                return true;
            }
            if (stats.framesIngestedTotal == previousIngested &&
                stats.spanSeconds() == previousSpan) {
                ++stablePolls;
            } else {
                stablePolls = 0;
            }
            previousIngested = stats.framesIngestedTotal;
            previousSpan = stats.spanSeconds();
            if (stablePolls >= kStablePollsRequired) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollIntervalMs));
    }
    return false;
}

// Extrai um clipe de demonstracao e imprime o descriptor.
//
// O instante do evento e escolhido DENTRO do intervalo que o ring buffer
// realmente guarda, e nao "agora". Isso nao e um detalhe: em replay de arquivo
// o video inteiro e consumido em centenas de milissegundos e o processo chega
// ao EOS, depois do qual o relogio de captura CONGELA. Um cenario ancorado no
// instante mais recente pediria um "depois do evento" que nunca existe, e a
// extracao ficaria esperando ate o timeout — foi exatamente assim que a suite
// E2E ficou flaky antes de o instante passar a ser derivado do buffer.
//
// Em camera real o relogio de captura continua avancando, e ancorar no buffer
// continua correto: a janela [T - pre, T] e exatamente o que se quer guardar
// em torno de um evento.
void run_demo_scenario(
    const std::shared_ptr<ods::s4::application::ExtractClipUseCase>& extractClip,
    const std::shared_ptr<ods::s4::infrastructure::RingBufferRAMFacade>& mediaBuffer,
    const std::string& mediaDir,
    int port,
    bool sourceIsFinite,
    bool sourceIsSynthetic
) {
    using ods::s4::domain::kNanosecondsPerSecond;

    constexpr double kPreSeconds = 1.0;
    constexpr double kPostSeconds = 0.5;

    const double needed = kPreSeconds + kPostSeconds;
    if (sourceIsFinite) {
        std::cout << "Waiting for the ring buffer to hold at least " << needed
                  << " s and stop growing...\n";
    } else {
        std::cout << "Waiting for the ring buffer to hold at least " << needed
                  << " s...\n";
    }
    std::cout.flush();

    if (!wait_for_capture_to_settle(mediaBuffer, needed, sourceIsFinite)) {
        const auto stats = mediaBuffer->bufferStats();
        std::cerr << "ring buffer never settled holding " << needed << " s of video"
                  << " (has_frames=" << (stats.hasFrames ? "yes" : "no")
                  << ", span=" << stats.spanSeconds() << " s, ingested="
                  << stats.framesIngestedTotal << ", rejected-by-domain=see log)\n";
        return;
    }

    const auto stats = mediaBuffer->bufferStats();
    std::cout << "buffer: " << stats.framesStored << " frames, " << stats.bytesUsed
              << "/" << stats.capacityBytes << " bytes, span " << stats.spanSeconds()
              << " s, session " << stats.sessionId << '\n';
    std::cout.flush();

    // Fim da janela = instante mais recente guardado. Assim o "depois do
    // evento" ja chegou e a extracao nao precisa esperar.
    const auto eventTsNs = stats.newestCaptureTsNs -
        static_cast<ods::s4::domain::Nanoseconds>(kPostSeconds * kNanosecondsPerSecond);
    const auto window = ods::s4::domain::CaptureWindow::around(
        eventTsNs, kPreSeconds, kPostSeconds
    );

    const std::string outputPath =
        (std::filesystem::path(mediaDir) / "event-demo.mp4").string();
    try {
        const auto clip = extractClip->executeCaptureWindow(
            "event-demo", window, outputPath
        );
        std::cout << "clip_id: " << clip.clipId() << '\n';
        std::cout << "file:    " << clip.filePath() << '\n';
        std::cout << "sha256:  " << clip.sha256Hash() << '\n';
        std::cout << "GET http://<ip-da-jetson>:" << port << "/api/v1/clips/"
                  << clip.clipId() << "\n";
        std::cout.flush();
    } catch (const std::exception& error) {
        std::cerr << "clip extraction failed: " << error.what() << '\n';
        if (sourceIsSynthetic) {
            // A fonte sintetica alimenta o ring buffer com bytes que NAO sao
            // H.264 codificado: existe para exercitar janela, eviccao e
            // alinhamento a keyframe, nao para virar container. O muxer
            // (appsrc ! h264parse ! mp4mux) nao tem o que parsear, e o
            // resultado seria um arquivo que so parece MP4. Dizer isso e
            // melhor que devolver um .mp4 invalido e chamar de evidencia.
            std::cerr << "a fonte sintetica nao produz H.264 real, entao nao ha "
                         "container a extrair aqui; para o clipe de video de "
                         "verdade, rode com --source <arquivo.mp4> ou --p4-fake\n";
        }
    }
}

} // namespace


int main(int argc, char* argv[]) {
    int port = 18084;
    std::string dbPath = "/tmp/s4_media_evidence.db";
    std::string mediaDir = "/tmp/s4_media_evidence";
    // S4.1/S4.4 — captura e replay.
    CaptureOptions capture;
    DepthOptions depth;
    std::string cameraId = "cam0";
    long long bitrateBps = 134400;
    bool runScenario = false;
    // O broker vem do ambiente/flag. A equipe de integracao opera o barramento;
    // este repositorio nao embute endereco de nuvem nem de localhost.
    auto kafkaConfig = ods::s4::infrastructure::kafka_config_from_env();
    bool kafkaDisabled = false;
    // S4.3 — expurgo.
    RetentionOptions retentionOptions;

    // Fonte de captura tambem por ambiente: o compose da Jetson nao consegue
    // escolher flags condicionalmente, mas consegue definir ODS_S4_*.
    const auto read_env = [](const char* name) -> std::string {
        const char* value = std::getenv(name);
        return value == nullptr ? std::string{} : std::string{value};
    };
    const std::string envSource = read_env("ODS_S4_SOURCE");
    const std::string envP4Shm = read_env("ODS_S4_P4_SHM");
    const std::string envP6Replay = read_env("ODS_S4_P6_REPLAY");
    const std::string envReplayDir = read_env("ODS_S4_REPLAY_DIR");
    const std::string envReplayCacheDir = read_env("ODS_S4_REPLAY_CACHE_DIR");
    const std::string envP6HttpUrl = read_env("ODS_S4_P6_HTTP_URL");
    if (!envSource.empty() && !envP4Shm.empty()) {
        std::cerr << "define only ODS_S4_SOURCE or ODS_S4_P4_SHM, not both\n";
        return 1;
    }
    try {
        if (!envP6HttpUrl.empty()) {
            capture.input = CaptureInput::P6Http;
            capture.p6HttpUrl = envP6HttpUrl;
        } else if (!envP6Replay.empty() && envP6Replay != "0" &&
            envP6Replay != "false" && envP6Replay != "FALSE") {
            capture.input = CaptureInput::P6Replay;
        } else if (!envSource.empty()) {
            capture.input = CaptureInput::FileReplay;
            capture.sourcePath = envSource;
        } else if (!envP4Shm.empty()) {
            capture.input = CaptureInput::P4Shm;
            capture.p4ShmSocket = envP4Shm;
        }
        if (!envReplayDir.empty()) {
            capture.replayDir = envReplayDir;
        }
        if (!envReplayCacheDir.empty()) {
            capture.replayCacheDir = envReplayCacheDir;
        }
        const std::string envWidth = read_env("ODS_S4_WIDTH");
        const std::string envHeight = read_env("ODS_S4_HEIGHT");
        const std::string envFps = read_env("ODS_S4_FPS");
        if (!envWidth.empty()) {
            capture.width = static_cast<std::uint32_t>(std::stoul(envWidth));
        }
        if (!envHeight.empty()) {
            capture.height = static_cast<std::uint32_t>(std::stoul(envHeight));
        }
        if (!envFps.empty()) {
            capture.fps = std::stod(envFps);
        }
    } catch (const std::logic_error&) {
        std::cerr << "invalid ODS_S4_WIDTH/HEIGHT/FPS\n";
        return 1;
    }

    try {
        for (int i = 1; i < argc; ++i) {
            const std::string argument = argv[i];
            const auto read_value = [&](const char* flag) -> bool {
                if (argument == flag && i + 1 < argc) {
                    ++i;
                    return true;
                }
                return false;
            };
            if (read_value("--port")) {
                port = std::stoi(argv[i]);
            } else if (read_value("--db")) {
                dbPath = argv[i];
            } else if (read_value("--media-dir")) {
                mediaDir = argv[i];
            } else if (read_value("--source")) {
                capture.input = CaptureInput::FileReplay;
                capture.sourcePath = argv[i];
            } else if (argument == "--source-realtime") {
                capture.replayRealtime = true;
            } else if (argument == "--source-loop") {
                capture.replayLoop = true;
            } else if (argument == "--p4-fake") {
                capture.input = CaptureInput::P4Fake;
            } else if (read_value("--p4-shm")) {
                capture.input = CaptureInput::P4Shm;
                capture.p4ShmSocket = argv[i];
            } else if (argument == "--p6-replay") {
                capture.input = CaptureInput::P6Replay;
            } else if (read_value("--p6-http-url")) {
                capture.input = CaptureInput::P6Http;
                capture.p6HttpUrl = argv[i];
            } else if (read_value("--replay-dir")) {
                capture.replayDir = argv[i];
            } else if (read_value("--replay-cache-dir")) {
                capture.replayCacheDir = argv[i];
            } else if (read_value("--width")) {
                capture.width = static_cast<std::uint32_t>(std::stoul(argv[i]));
            } else if (read_value("--height")) {
                capture.height = static_cast<std::uint32_t>(std::stoul(argv[i]));
            } else if (read_value("--fps")) {
                capture.fps = std::stod(argv[i]);
            } else if (read_value("--encoder-preset")) {
                capture.encoder.speedPreset = ods::s4::infrastructure::parse_x264_speed_preset(argv[i]);
            } else if (read_value("--encoder-bitrate")) {
                capture.encoder.bitrateBps = static_cast<std::size_t>(std::stoull(argv[i]));
            } else if (read_value("--gop")) {
                capture.encoder.keyframeInterval = std::stoi(argv[i]);
            } else if (read_value("--encoder-threads")) {
                capture.encoder.threads = std::stoi(argv[i]);
            } else if (read_value("--camera")) {
                cameraId = argv[i];
            } else if (read_value("--window-seconds")) {
                depth.explicitWindowSeconds = std::stod(argv[i]);
            } else if (read_value("--pre-roll-seconds")) {
                depth.preRollSeconds = std::stod(argv[i]);
            } else if (read_value("--max-rule-persistence-seconds")) {
                depth.longestRulePersistenceSeconds = std::stod(argv[i]);
            } else if (read_value("--event-latency-seconds")) {
                depth.eventLatencySeconds = std::stod(argv[i]);
            } else if (read_value("--max-post-seconds")) {
                depth.maxPostSeconds = std::stod(argv[i]);
            } else if (read_value("--bitrate")) {
                bitrateBps = std::stoll(argv[i]);
            } else if (read_value("--kafka-brokers")) {
                kafkaConfig.brokers = argv[i];
            } else if (read_value("--kafka-group-id")) {
                kafkaConfig.groupId = argv[i];
            } else if (read_value("--kafka-client-id")) {
                kafkaConfig.clientId = argv[i];
            } else if (argument == "--kafka-disabled") {
                kafkaDisabled = true;
            } else if (argument == "--scenario") {
                runScenario = true;
            } else if (read_value("--retention-days")) {
                retentionOptions.retentionDays = std::stod(argv[i]);
            } else if (read_value("--snapshot-retention-days")) {
                retentionOptions.snapshotRetentionDays = std::stod(argv[i]);
            } else if (read_value("--media-quota-bytes")) {
                retentionOptions.mediaQuotaBytes = std::stoull(argv[i]);
            } else if (read_value("--quota-trigger")) {
                retentionOptions.quotaTrigger = std::stod(argv[i]);
            } else if (read_value("--quota-target")) {
                retentionOptions.quotaTarget = std::stod(argv[i]);
            } else if (read_value("--sweep-interval")) {
                retentionOptions.sweepIntervalSeconds = std::stoll(argv[i]);
            } else if (read_value("--disk-check-interval")) {
                retentionOptions.diskCheckIntervalSeconds = std::stoll(argv[i]);
            } else if (read_value("--purge-log")) {
                retentionOptions.purgeLogPath = argv[i];
            } else {
                print_usage(argv[0]);
                return 1;
            }
        }
    } catch (const std::logic_error&) {
        // std::stoi/stod com texto nao numerico ou fora da faixa.
        print_usage(argv[0]);
        return 1;
    } catch (const ods::s4::domain::ODSBaseException& error) {
        // --encoder-preset com nome desconhecido.
        std::cerr << error.what() << '\n';
        return 1;
    }
    const bool kafkaEnabled = !kafkaDisabled && kafkaConfig.enabled();
    if (retentionOptions.sweepIntervalSeconds <= 0 || retentionOptions.diskCheckIntervalSeconds <= 0) {
        std::cerr << "--sweep-interval and --disk-check-interval must be positive\n";
        return 1;
    }
    if (retentionOptions.purgeLogPath.empty()) {
        // Ao lado do banco: no container, os dois ficam no volume /data.
        retentionOptions.purgeLogPath =
            (std::filesystem::path(dbPath).parent_path() / "s4_purge_log.jsonl").string();
    }

    if (capture.input == CaptureInput::FileReplay &&
        !std::filesystem::is_regular_file(capture.sourcePath)) {
        std::cerr << "--source is not a readable file: '" << capture.sourcePath << "'\n";
        return 1;
    }
    const bool encodesInS4 =
        capture.input == CaptureInput::P4Fake || capture.input == CaptureInput::P4Shm;
    std::optional<ods::s4::domain::RawVideoFormat> rawFormat;
    std::optional<ods::s4::domain::BufferDepthRequirement> depthRequirement;
    try {
        if (encodesInS4) {
            capture.encoder.validate();
            rawFormat.emplace(capture.width, capture.height, capture.fps);
        }
        // GOP em segundos: o do encoder quando o S4 codifica; 1 s nos demais
        // modos (a fonte sintetica do demo e o MP4 de teste tem keyframe/s).
        const double gopSeconds = encodesInS4 ? capture.encoder.gopSeconds(capture.fps) : 1.0;
        depthRequirement.emplace(depth.preRollSeconds, depth.longestRulePersistenceSeconds,
                                 depth.eventLatencySeconds, depth.maxPostSeconds, gopSeconds);
    } catch (const ods::s4::domain::ODSBaseException& error) {
        std::cerr << "invalid capture settings: " << error.what() << '\n';
        return 1;
    }
    const double windowSeconds = resolve_window_seconds(depth, *depthRequirement);

    std::error_code errorCode;
    std::filesystem::create_directories(mediaDir, errorCode);
    if (errorCode) {
        std::cerr << "cannot create media directory '" << mediaDir << "': "
                  << errorCode.message() << '\n';
        return 1;
    }

    auto repository = std::make_shared<ods::s4::infrastructure::SQLiteMediaClipRepository>(dbPath);

    // S4.1 — ring buffer real em /dev/shm. A fonte sintetica mantem o demo
    // rodando sem camera; com --source, um MP4 real e replayado. Nada mais
    // nesta funcao muda: o ExtractClipUseCase so conhece a porta
    // IMediaBufferReader, entao trocar a fonte nao toca no resto do fluxo.
    ods::s4::application::RingBufferConfig bufferConfig;
    bufferConfig.cameraId = cameraId;
    bufferConfig.windowSeconds = windowSeconds;
    // Quando o S4 codifica, a arena e dimensionada pelo bitrate do PROPRIO
    // encoder; nos demais modos, pelo --bitrate nominal da fonte.
    bufferConfig.bitrateBps = encodesInS4 ? capture.encoder.bitrateBps
                                          : static_cast<std::size_t>(bitrateBps);
    bufferConfig.width = encodesInS4 ? capture.width : 320;
    bufferConfig.height = encodesInS4 ? capture.height : 240;
    bufferConfig.maxPostSeconds = depth.maxPostSeconds;
    bufferConfig.depthRequirement = depthRequirement;
    // Daemon: apos uma queda, o /dev/shm da execucao anterior pode ter ficado
    // para tras e impediria a subida. Uma instancia por camera, entao limpar e
    // o comportamento correto aqui.
    bufferConfig.replaceStaleSegment = true;

    std::unique_ptr<ods::s4::domain::IFrameSource> frameSource;
    std::string sessionId;
    ods::s4::infrastructure::P6ReplayFrameSource* p6ReplaySource = nullptr;
#if ODS_S4_WITH_GSTREAMER
    // Ponteiro de quem entrega quadros de P4; a fachada e dona da fonte.
    ods::s4::infrastructure::P4RawFrameEncoderSource* p4Source = nullptr;
#endif

    if (encodesInS4) {
#if ODS_S4_WITH_GSTREAMER
        if (capture.input == CaptureInput::P4Fake) {
            auto source = std::make_unique<ods::s4::infrastructure::P4RawFrameEncoderSource>(
                cameraId, *rawFormat, capture.encoder);
            p4Source = source.get();
            frameSource = std::move(source);
        } else {
            // Sessao vazia: o shm nao carrega ods.p4.frame; os quadros herdam
            // a sessao do marcador ods.session.started.
            frameSource = std::make_unique<ods::s4::infrastructure::GStreamerAppsinkFrameSource>(
                ods::s4::infrastructure::GStreamerAppsinkFrameSource::p4RawShmPipeline(
                    capture.p4ShmSocket, *rawFormat, capture.encoder),
                "");
        }
#else
        std::cerr << "--p4-fake/--p4-shm require GStreamer; rebuild with -DODS_S4_WITH_GSTREAMER=ON\n";
        return 1;
#endif
    } else if (capture.input == CaptureInput::P6Replay) {
#if ODS_S4_WITH_GSTREAMER
        // O P6 publica a sessao/estado; o arquivo vem do bucket montado
        // (gcsfuse). O cache local evita seek em objeto remoto.
        const std::string replayDir =
            capture.replayDir.empty() ? "/recordings" : capture.replayDir;
        const std::string cacheDir = capture.replayCacheDir;
        auto resolver = [replayDir, cacheDir](const std::string& recordingId) -> std::string {
            namespace fs = std::filesystem;
            if (recordingId.empty()) {
                return {};
            }
            const fs::path source = fs::path(replayDir) / (recordingId + ".mp4");
            std::error_code ec;
            if (!fs::is_regular_file(source, ec)) {
                std::cerr << "[S4/P6] recording file not found: " << source << '\n';
                return {};
            }
            if (cacheDir.empty()) {
                return source.string();
            }
            fs::create_directories(cacheDir, ec);
            const fs::path cached = fs::path(cacheDir) / (recordingId + ".mp4");
            const auto sourceSize = fs::file_size(source, ec);
            const auto cachedSize = fs::is_regular_file(cached, ec)
                ? fs::file_size(cached, ec)
                : std::uintmax_t{0};
            if (cachedSize != sourceSize) {
                ec.clear();
                fs::copy_file(source, cached, fs::copy_options::overwrite_existing, ec);
            }
            return fs::is_regular_file(cached, ec) ? cached.string() : source.string();
        };
        auto source = std::make_unique<ods::s4::infrastructure::P6ReplayFrameSource>(
            cameraId, resolver
        );
        p6ReplaySource = source.get();
        frameSource = std::move(source);
        sessionId.clear();
#else
        std::cerr << "--p6-replay requires GStreamer; rebuild with -DODS_S4_WITH_GSTREAMER=ON\n";
        return 1;
#endif
    } else if (capture.input == CaptureInput::P6Http) {
        // Sem fonte de quadros nem ring buffer: o video de cada clipe vem
        // recortado da API HTTP do P6 (ver P6HttpCaptureSource abaixo).
    } else if (capture.input == CaptureInput::Synthetic) {
        ods::s4::infrastructure::SyntheticSourceOptions sourceOptions;
        sourceOptions.fps = 15.0;
        sourceOptions.gop = 15;
        sourceOptions.keyframeBytes = 6000;
        sourceOptions.deltaBytes = 1200;
        sourceOptions.sessionId = "exec-demo-1";
        sessionId = sourceOptions.sessionId;
        frameSource = std::make_unique<ods::s4::infrastructure::SyntheticFrameSource>(sourceOptions);
    } else {
#if ODS_S4_WITH_GSTREAMER
        // A fonte de replay e marcada com um id de sessao proprio: o ring
        // buffer invalida o conteudo anterior quando a sessao muda, e um id
        // estavel distingue "restartei a mesma fonte" de "comecei outra
        // gravacao". O id deriva do proprio arquivo, entao dois daemons do
        // mesmo video nao se confundem.
        sessionId = "replay-" +
            std::filesystem::path(capture.sourcePath).filename().string();
        frameSource = std::make_unique<ods::s4::infrastructure::GStreamerAppsinkFrameSource>(
            ods::s4::infrastructure::GStreamerAppsinkFrameSource::fileReplayH264Pipeline(
                capture.sourcePath,
                capture.replayRealtime
            ),
            sessionId,
            capture.replayLoop,
            true
        );
#else
        std::cerr << "--source requires GStreamer; rebuild with -DODS_S4_WITH_GSTREAMER=ON\n";
        return 1;
#endif
    }

    std::shared_ptr<ods::s4::infrastructure::RingBufferRAMFacade> mediaBuffer;
    // As portas de leitura do video: o ring buffer, ou o P6 no modo --p6-http-url.
    // O caso de uso, os handlers e a API so conhecem as portas.
    std::shared_ptr<ods::s4::application::ICaptureBufferReader> captureReader;
    std::shared_ptr<ods::s4::domain::IMediaBufferReader> legacyReader;
    std::shared_ptr<ods::s4::infrastructure::P6ReplayTimeline> p6Timeline;
    // Modo P6: o mesmo cliente tambem atende o recorte direto por recording_id
    // do ods.s4.capture.command (reconstruir evidencias sem replay).
    std::shared_ptr<ods::s4::infrastructure::IP6RecordingClient> p6Recordings;
    if (capture.input == CaptureInput::P6Http) {
        if (!kafkaEnabled) {
            // Sem o barramento o S4 nao sabe o que o P6 esta tocando.
            std::cerr << "--p6-http-url needs the Kafka bus (ods.session.started and "
                         "ods.p6.replay.state); remove --kafka-disabled\n";
            return 1;
        }
        try {
            ods::s4::infrastructure::HttpP6RecordingClient::Options clientOptions;
            clientOptions.baseUrl = capture.p6HttpUrl;
            auto p6Client =
                std::make_shared<ods::s4::infrastructure::HttpP6RecordingClient>(clientOptions);
            p6Timeline = std::make_shared<ods::s4::infrastructure::P6ReplayTimeline>();
            auto p6Source = std::make_shared<ods::s4::infrastructure::P6HttpCaptureSource>(
                p6Timeline, p6Client);
            p6Source->setMaxPostSeconds(depth.maxPostSeconds);
            p6Recordings = p6Client;
            captureReader = p6Source;
            legacyReader = p6Source;
        } catch (const ods::s4::domain::ODSBaseException& error) {
            std::cerr << "invalid --p6-http-url: " << error.what() << std::endl;
            return 1;
        }
    } else {
        try {
            mediaBuffer = std::make_shared<ods::s4::infrastructure::RingBufferRAMFacade>(
                std::move(bufferConfig), std::move(frameSource)
            );
        } catch (const ods::s4::domain::ODSBaseException& error) {
            // Inclui InsufficientBufferDepthError: --window-seconds explicito menor
            // que pre-rolagem + persistencia + latencia + post_s + GOP.
            std::cerr << "cannot start the S4.1 ring buffer: " << error.what() << std::endl;
            return 1;
        }
        captureReader = mediaBuffer;
        legacyReader = mediaBuffer;
    }
    auto fileStorage = std::make_shared<ods::s4::infrastructure::FileStorage>();

    // As duas portas do fluxo real (janela em relogio de captura + mux para MP4)
    // sao injetadas aqui, e nao dentro do caso de uso. Sem GStreamer elas ficam
    // nulas: o daemon continua servindo a API e executeCaptureWindow falha com
    // MediaMuxError, em vez de inventar um container.
    std::shared_ptr<ods::s4::application::IMediaMuxer> muxer;
    if (capture.input == CaptureInput::P6Http) {
        // O recorte do P6 ja e um MP4: so repassa os bytes.
        muxer = std::make_shared<ods::s4::infrastructure::P6ContainerMuxer>();
    } else {
#if ODS_S4_WITH_GSTREAMER
        muxer = std::make_shared<ods::s4::infrastructure::GStreamerMp4Muxer>();
#endif
    }

    auto extractClip = std::make_shared<ods::s4::application::ExtractClipUseCase>(
        repository, legacyReader, fileStorage, captureReader, muxer
    );

    // S4.3 — expurgo automatico (LGPD + cota do NVMe), em thread propria.
    // repository e fileStorage sao entregues por copia: o extrator de clipes
    // usa os mesmos dois.
    std::unique_ptr<ods::s4::infrastructure::PurgeDaemon> purgeDaemon;
    try {
        const auto retention = make_retention_policy(retentionOptions);
        // O expires_at publicado em ods.s4.clip sai desta mesma politica.
        extractClip->setRetentionPolicy(retention);
        purgeDaemon = make_purge_daemon(retentionOptions, retention, repository, fileStorage, mediaDir);
    } catch (const ods::s4::domain::ODSBaseException& error) {
        std::cerr << "invalid retention settings: " << error.what() << std::endl;
        return 1;
    }

    // Todo clipe novo acorda o daemon: ele pode ter passado o disco do
    // gatilho de cota, e a varredura nao espera o proximo statvfs.
    extractClip->setOnClipSaved(
        [daemon = purgeDaemon.get()](const ods::s4::domain::MediaClip&) { daemon->requestSweep(); });

    if (mediaBuffer) {
        mediaBuffer->startCapture(sessionId);
    }
    purgeDaemon->start();

    // P4 falso em processo: anuncia a sessao (ods.session.started) e entrega
    // quadros crus com ods.p4.frame no ritmo da camera.
    std::unique_ptr<ods::s4::infrastructure::FakeP4Feed> fakeP4;
#if ODS_S4_WITH_GSTREAMER
    if (p4Source != nullptr) {
        ods::s4::infrastructure::FakeP4Options fakeOptions;
        fakeOptions.sourceId = cameraId;
        fakeOptions.format = *rawFormat;
        fakeP4 = std::make_unique<ods::s4::infrastructure::FakeP4Feed>(
            fakeOptions,
            [p4Source](const ods::s4::domain::P4FrameMetadata& metadata,
                       const std::uint8_t* data, std::size_t length) {
                p4Source->submit(metadata, data, length);
            },
            [mediaBuffer](const ods::s4::domain::SessionStarted& marker) {
                mediaBuffer->onSessionStarted(marker);
            });
        fakeP4->start();
    }
#endif

    ods::s4::presentation::ClipDescriptorHttpServer server(repository, extractClip, mediaDir);
    // Kafka/B3 event bus integration
    std::shared_ptr<ods::s4::infrastructure::IEventTransport> kafkaTransport;
    std::shared_ptr<ods::s4::infrastructure::MessageRouter> messageRouter;
    std::shared_ptr<ods::s4::infrastructure::ExtractionWorker> extractionWorker;
    if (kafkaEnabled) {
#ifdef ODS_S4_WITH_KAFKA
        try {
            kafkaTransport = std::make_shared<ods::s4::infrastructure::KafkaEventTransport>(kafkaConfig);
        } catch (const std::exception& error) {
            // O barramento e um complemento: sem ele a API HTTP e a captura
            // continuam funcionando. O erro fica visivel no log.
            std::cerr << "Kafka disabled after initialization error: "
                      << error.what() << '\n';
        }
#else
        std::cerr << "Kafka requested but not compiled (ODS_S4_WITH_KAFKA disabled)\n";
#endif
        if (kafkaTransport) {
            // As extracoes (que esperam o pos-evento) rodam fora da thread do
            // consumidor: uma rajada de ods.s2.event nao segura mais as
            // consultas ods.s4.clip.query atras dela.
            extractionWorker = std::make_shared<ods::s4::infrastructure::ExtractionWorker>();
            ods::s4::infrastructure::S2CaptureOptions s2Options;
            s2Options.preSeconds = depth.preRollSeconds;
            // Evento mais velho que o buffer nao tem mais video; 60 s cobre a
            // latencia de entrega com folga.
            s2Options.maxEventAgeSeconds = std::max(60.0, bufferConfig.windowSeconds);
            messageRouter = std::make_shared<ods::s4::infrastructure::MessageRouter>(kafkaTransport);
            if (p6ReplaySource != nullptr) {
                // Modo replay P6: o mesmo handler traduz sessao e estado.
                ods::s4::infrastructure::P6ReplayHandler p6Handler(
                    mediaBuffer, p6ReplaySource, cameraId);
                messageRouter->register_handler("ods.session.started", p6Handler);
                messageRouter->register_handler("ods.p6.replay.state", p6Handler);
            } else if (p6Timeline) {
                // P6 como entrada: o replay do P6 diz o que o "video ao vivo"
                // mostra; cada clipe e recortado da API HTTP dele.
                ods::s4::infrastructure::P6TimelineHandler p6Handler(p6Timeline);
                messageRouter->register_handler("ods.session.started", p6Handler);
                messageRouter->register_handler("ods.p6.replay.state", p6Handler);
            } else if (capture.input == CaptureInput::P4Shm ||
                       capture.input == CaptureInput::P4Fake) {
                // Ao vivo (P4): a sessao dos quadros vem do marcador.
                messageRouter->register_handler("ods.session.started",
                    ods::s4::infrastructure::SessionStartedHandler(mediaBuffer));
            }
            // --source e fonte sintetica: o proprio S4 da a sessao dos quadros.
            // Um ods.session.started de outro componente (ex.: o P6 tocando um
            // cenario de cam0) zeraria o buffer, e todos os quadros seguintes
            // seriam rejeitados como "sessao encerrada" ate o S4 reiniciar.
            messageRouter->register_handler("ods.s2.event",
                ods::s4::infrastructure::S2EventHandler(extractClip, repository, kafkaTransport, cameraId,
                                                        mediaDir, extractionWorker, s2Options));
            messageRouter->register_handler("ods.s4.capture.command",
                ods::s4::infrastructure::CaptureCommandHandler(extractClip, repository, kafkaTransport, cameraId,
                                                               mediaDir, extractionWorker, p6Recordings));
            messageRouter->register_handler("ods.s4.clip.query",
                ods::s4::infrastructure::ClipQueryHandler(repository, kafkaTransport));
            messageRouter->start();
            // POST /api/v1/events tambem conclui um clipe, e a 6c publica
            // ods.s4.clip para TODO clipe, nao so para os pedidos pelo barramento.
            // O correlation_id e o event_id do POST (sempre presente: a rota
            // gera um UUID quando o pedido nao traz um).
            server.setOnClipCreated(
                [kafkaTransport, extractClip, cameraId](const ods::s4::domain::MediaClip& clip) {
                    std::string clipSession;
                    std::string clipSource = cameraId;
                    if (const auto buffer = extractClip->captureBuffer()) {
                        clipSession = buffer->bufferStats().sessionId;
                        // Modo P6: a camera do cenario que esta tocando.
                        if (const std::string active = buffer->activeSourceId(); !active.empty()) {
                            clipSource = active;
                        }
                    }
                    kafkaTransport->publish("ods.s4.clip",
                        ods::s4::infrastructure::clip_event_envelope(
                            clip, {clipSource, clipSession, clip.eventId(), std::nullopt}));
                    std::cerr << "HTTP clip published: clip_id=" << clip.clipId()
                              << " event_id=" << clip.eventId() << std::endl;
                });
            std::cout << "Kafka/B3 bus enabled: " << kafkaConfig.brokers
                      << " (group " << kafkaConfig.groupId << ")\n";
        }
    } else {
        std::cout << "Kafka/B3 bus disabled by --kafka-disabled (default broker: "
                  << kafkaConfig.brokers << ")\n";
    }
    if (!server.bind(port)) {
        std::cerr << "cannot bind to port " << port << '\n';
        return 1;
    }
    port = server.port();
    if (!server.start()) {
        std::cerr << "cannot start HTTP server\n";
        return 1;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::cout << "S4 Media Evidence listening on http://0.0.0.0:" << port
              << "/api/v1/clips/{id} (acesse pelo IP da Jetson)\n";
    std::cout << "Simulate an event: POST http://<ip-da-jetson>:" << port
              << "/api/v1/events\n";
    std::cout << "Purge daemon: retention " << retentionOptions.retentionDays << " d (snapshot "
              << retentionOptions.snapshotRetentionDays.value_or(retentionOptions.retentionDays)
              << " d), quota "
              << retentionOptions.quotaTrigger * 100 << "% -> " << retentionOptions.quotaTarget * 100
              << "%, log " << retentionOptions.purgeLogPath;
    if (retentionOptions.mediaQuotaBytes > 0) {
        std::cout << ", media quota " << retentionOptions.mediaQuotaBytes << " B";
    }
    std::cout << '\n';
    if (mediaBuffer) {
        const auto& activeBufferConfig = mediaBuffer->config();
        std::cout << "Ring buffer: " << activeBufferConfig.windowSeconds << " s ("
                  << depthRequirement->describe() << " required), "
                  << activeBufferConfig.capacity().megabytes() << " MB, max post "
                  << activeBufferConfig.maxPostSeconds << " s\n";
    }
    switch (capture.input) {
        case CaptureInput::FileReplay:
            std::cout << "Replaying '" << capture.sourcePath << "' into the ring buffer"
                      << (capture.replayRealtime ? " in real time" : "")
                      << (capture.replayLoop ? ", looped" : "") << "\n";
            break;
        case CaptureInput::P4Fake:
            std::cout << "Encoding fake P4 frames (" << capture.width << "x" << capture.height
                      << "@" << capture.fps << ", " << capture.encoder.gstElement() << ")\n";
            break;
        case CaptureInput::P4Shm:
            std::cout << "Encoding raw P4 frames from shm '" << capture.p4ShmSocket << "' ("
                      << capture.encoder.gstElement() << ")\n";
            break;
        case CaptureInput::P6Replay:
            std::cout << "Replaying P6 scenarios from '"
                      << (capture.replayDir.empty() ? "/recordings" : capture.replayDir)
                      << "' under ods.session.started / ods.p6.replay.state\n";
            break;
        case CaptureInput::P6Http:
            std::cout << "P6 input: following the P6 replay on the bus and cutting each clip from "
                      << capture.p6HttpUrl << "/recordings/<recording_id>/stream\n";
            break;
        case CaptureInput::Synthetic:
            std::cout << "Recording synthetic feed\n";
            break;
    }
    std::cout.flush();

    if (runScenario && !mediaBuffer) {
        std::cerr << "--scenario needs the ring buffer; ignored with --p6-http-url\n";
    } else if (runScenario) {
        // So o replay de arquivo tem fim; a fonte sintetica e a camera seguem
        // ingerindo para sempre, e exigir que pare deixaria o demo sem clipe.
        run_demo_scenario(extractClip, mediaBuffer, mediaDir, port,
                          capture.input == CaptureInput::FileReplay,
                          capture.input == CaptureInput::Synthetic);
    }

    std::cout << "Idle until SIGINT...\n";
    std::cout.flush();

    while (g_stopRequested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // A fila para ANTES do transporte: a extracao em curso termina e o clipe
    // dela ainda sai no flush do produtor; os pedidos pendentes sao descartados
    // (o video deles estava no buffer de RAM, que vai junto).
    if (extractionWorker) {
        extractionWorker->stop();
    }
    if (messageRouter) {
        messageRouter->stop();
    }
    if (kafkaTransport) {
        kafkaTransport->stop();
    }
    if (fakeP4) {
        fakeP4->stop();
    }
    purgeDaemon->stop();
    if (mediaBuffer) {
        mediaBuffer->stopCapture();
    }
    server.stop();
    return 0;
}




