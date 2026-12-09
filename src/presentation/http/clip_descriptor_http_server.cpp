#include "s4/presentation/http/clip_descriptor_http_server.hpp"

#include "s4/application/dtos/clip_descriptor_dto.hpp"
#include "s4/domain/errors/domain_error.hpp"
#include "s4/presentation/http/clip_descriptor_controller.hpp"

#include "httplib.h"

#ifdef _WIN32
#include <rpc.h>
#else
#include <uuid/uuid.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <thread>

namespace ods::s4::presentation {

namespace {

// Teto de espera pelo pos-evento no relogio de captura. Acima disso a thread do
// servidor ficaria presa esperando frames que talvez nunca cheguem (stream
// parado), e o cliente veria um timeout em vez de um erro explicito.
constexpr double kCaptureWindowWaitTimeoutSeconds = 10.0;

std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                out += c;
                break;
        }
    }
    return out;
}

std::string format_double(double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(6) << value;
    return out.str();
}

std::string media_content_type(const std::string& path) {
    std::string extension = std::filesystem::path(path).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (extension == ".mp4") return "video/mp4";
    if (extension == ".jpg" || extension == ".jpeg") return "image/jpeg";
    if (extension == ".png") return "image/png";
    return "application/octet-stream";
}

// Sem vetor de path traversal: o caminho vem do banco, mas o diretorio de
// midia e a fronteira do que esta API pode servir.
bool is_within_directory(const std::filesystem::path& file,
                         const std::filesystem::path& directory) {
    if (directory.empty()) {
        return true;
    }
    std::error_code ec;
    const auto canonicalDir = std::filesystem::weakly_canonical(directory, ec);
    if (ec) return false;
    const auto canonicalFile = std::filesystem::weakly_canonical(file, ec);
    if (ec) return false;
    const std::string dir = canonicalDir.generic_string();
    const std::string path = canonicalFile.generic_string();
    if (path == dir) return true;
    return path.size() > dir.size() &&
           path.compare(0, dir.size(), dir) == 0 &&
           path[dir.size()] == '/';
}

std::string cors_origin_from_env() {
    const char* value = std::getenv("ODS_S4_CORS_ORIGIN");
    return (value == nullptr || *value == '\0') ? std::string{"*"} : std::string{value};
}

std::string generate_event_id() {
#ifdef _WIN32
    UUID uuid;
    UuidCreate(&uuid);
    RPC_CSTR str;
    UuidToStringA(&uuid, &str);
    std::string s(reinterpret_cast<char*>(str));
    RpcStringFreeA(&str);
    return std::string("event-") + s;
#else
    uuid_t uuid;
    char buffer[37];
    uuid_generate_random(uuid);
    uuid_unparse_lower(uuid, buffer);
    return std::string("event-") + buffer;
#endif
}

bool is_valid_event_id(const std::string& id) {
    if (id.empty()) {
        return false;
    }
    for (const char c : id) {
        const auto uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

std::string extract_json_string(const std::string& body, const std::string& key) {
    const std::string pattern = "\"" + key + "\"";
    const std::size_t keyPos = body.find(pattern);
    if (keyPos == std::string::npos) {
        return {};
    }
    const std::size_t colon = body.find(':', keyPos + pattern.size());
    if (colon == std::string::npos) {
        return {};
    }
    const std::size_t quote1 = body.find('"', colon + 1);
    if (quote1 == std::string::npos) {
        return {};
    }
    const std::size_t quote2 = body.find('"', quote1 + 1);
    if (quote2 == std::string::npos) {
        return {};
    }
    return body.substr(quote1 + 1, quote2 - quote1 - 1);
}

std::optional<long long> extract_json_int(const std::string& body, const std::string& key) {
    const std::string pattern = "\"" + key + "\"";
    const std::size_t keyPos = body.find(pattern);
    if (keyPos == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t colon = body.find(':', keyPos + pattern.size());
    if (colon == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t valueBegin = body.find_first_not_of(" \t\r\n", colon + 1);
    if (valueBegin == std::string::npos) {
        return std::nullopt;
    }
    std::size_t end = valueBegin;
    while (end < body.size() &&
           (std::isdigit(static_cast<unsigned char>(body[end])) || body[end] == '-')) {
        ++end;
    }
    if (end == valueBegin) {
        return std::nullopt;
    }
    try {
        return std::stoll(body.substr(valueBegin, end - valueBegin));
    } catch (...) {
        return std::nullopt;
    }
}

// Campos aceitos por POST /api/v1/events, ja validados.
struct EventRequest {
    std::string eventId;
    // Camera de onde o trecho tem que sair (opcional; no modo --p6-http-url so
    // o replay dessa camera serve).
    std::string sourceId;
    // Janela em relogio de CAPTURA (ns). Ausente = "agora" no relogio de captura.
    bool hasCaptureTs{false};
    domain::Nanoseconds captureTsNs{0};
    double preSeconds{0.0};
    double postSeconds{0.0};
    // Caminho legado: janela em relogio de PAREDE (ms desde a epoch).
    bool hasWallClockWindow{false};
    std::chrono::system_clock::time_point wallStart{};
    std::chrono::system_clock::time_point wallEnd{};
};

class InvalidEventRequest : public std::runtime_error {
public:
    explicit InvalidEventRequest(const std::string& what) : std::runtime_error(what) {}
};

std::optional<double> extract_json_double(const std::string& body, const std::string& key) {
    const std::string pattern = "\"" + key + "\"";
    const std::size_t keyPos = body.find(pattern);
    if (keyPos == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t colon = body.find(':', keyPos + pattern.size());
    if (colon == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t begin = body.find_first_not_of(" \t\r\n", colon + 1);
    if (begin == std::string::npos) {
        return std::nullopt;
    }
    std::size_t end = begin;
    while (end < body.size() &&
           (std::isdigit(static_cast<unsigned char>(body[end])) || body[end] == '-' ||
            body[end] == '+' || body[end] == '.' || body[end] == 'e' || body[end] == 'E')) {
        ++end;
    }
    if (end == begin) {
        return std::nullopt;
    }
    try {
        return std::stod(body.substr(begin, end - begin));
    } catch (...) {
        return std::nullopt;
    }
}

EventRequest parse_event_request(const std::string& body) {
    EventRequest request;
    request.eventId = extract_json_string(body, "event_id");
    request.sourceId = extract_json_string(body, "source_id");

    const auto captureTs = extract_json_int(body, "capture_ts_ns");
    if (captureTs.has_value()) {
        request.hasCaptureTs = true;
        request.captureTsNs = static_cast<domain::Nanoseconds>(*captureTs);
    }
    if (const auto pre = extract_json_double(body, "pre_window_seconds"); pre.has_value()) {
        request.preSeconds = *pre;
    }
    if (const auto post = extract_json_double(body, "post_window_seconds"); post.has_value()) {
        request.postSeconds = *post;
    }
    if (request.preSeconds < 0.0 || request.postSeconds < 0.0) {
        throw InvalidEventRequest("pre_window_seconds and post_window_seconds must not be negative");
    }

    const auto startMs = extract_json_int(body, "start_ms");
    const auto endMs = extract_json_int(body, "end_ms");
    if (startMs.has_value() && endMs.has_value()) {
        request.hasWallClockWindow = true;
        using Clock = std::chrono::system_clock;
        request.wallStart = Clock::time_point(std::chrono::milliseconds(*startMs));
        request.wallEnd = Clock::time_point(std::chrono::milliseconds(*endMs));
        if (request.wallStart >= request.wallEnd) {
            throw InvalidEventRequest("start_ms must be earlier than end_ms");
        }
    }
    return request;
}

std::string buffer_stats_to_json(const domain::BufferStats& stats) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"capacity_bytes\": " << stats.capacityBytes << ",\n";
    out << "  \"bytes_used\": " << stats.bytesUsed << ",\n";
    out << "  \"fill_ratio\": " << format_double(stats.fillRatio()) << ",\n";
    out << "  \"frames_stored\": " << stats.framesStored << ",\n";
    out << "  \"frames_ingested_total\": " << stats.framesIngestedTotal << ",\n";
    out << "  \"frames_evicted_total\": " << stats.framesEvictedTotal << ",\n";
    out << "  \"has_frames\": " << (stats.hasFrames ? "true" : "false") << ",\n";
    out << "  \"session_id\": \"" << json_escape(stats.sessionId) << "\",\n";
    out << "  \"span_seconds\": " << format_double(stats.spanSeconds()) << ",\n";
    // A faixa de capture_ts e o que permite a um cliente alinhar uma janela sem
    // chutar: ela esta no mesmo relogio de capture_ts_ns aceito no evento.
    out << "  \"oldest_capture_ts_ns\": " << stats.oldestCaptureTsNs << ",\n";
    out << "  \"newest_capture_ts_ns\": " << stats.newestCaptureTsNs << "\n";
    out << "}";
    return out.str();
}

std::string to_json(const application::ClipDescriptorDTO& dto) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"clip_id\": \"" << json_escape(dto.clipId) << "\",\n";
    // Mesmo campo e mesma regra do payload de ods.s4.clip: null sem evento.
    if (dto.eventId.empty()) {
        out << "  \"event_id\": null,\n";
    } else {
        out << "  \"event_id\": \"" << json_escape(dto.eventId) << "\",\n";
    }
    out << "  \"file_uri\": \"" << json_escape(dto.fileUri) << "\",\n";
    out << "  \"start_time\": \"" << json_escape(dto.startTimeIso) << "\",\n";
    out << "  \"end_time\": \"" << json_escape(dto.endTimeIso) << "\",\n";
    out << "  \"points_of_interest\": [";
    for (std::size_t i = 0; i < dto.pointsOfInterest.size(); ++i) {
        const auto& point = dto.pointsOfInterest[i];
        if (i > 0) {
            out << ',';
        }
        out << "\n    {";
        out << "\"x\": " << format_double(point.x);
        out << ", \"y\": " << format_double(point.y);
        out << ", \"label\": \"" << json_escape(point.label) << "\"";
        out << "}";
    }
    if (!dto.pointsOfInterest.empty()) {
        out << '\n';
    }
    out << "],\n";
    out << "  \"sha256_hash\": \"" << json_escape(dto.sha256Hash) << "\",\n";
    out << "  \"is_retained\": " << (dto.isRetained ? "true" : "false") << ",\n";
    out << "  \"is_locked_for_audit\": " << (dto.isLockedForAudit ? "true" : "false") << ",\n";
    out << "  \"media_type\": \"" << json_escape(dto.mediaType) << "\",\n";
    if (dto.expiresAtIso.empty()) {
        out << "  \"expires_at\": null\n";
    } else {
        out << "  \"expires_at\": \"" << json_escape(dto.expiresAtIso) << "\"\n";
    }
    out << "}";
    return out.str();
}

} // namespace

struct ClipDescriptorHttpServer::Impl {
    std::shared_ptr<domain::IMediaClipRepository> repository;
    std::shared_ptr<ClipDescriptorController> controller;
    std::shared_ptr<application::ExtractClipUseCase> clipUseCase;
    std::string mediaDir;
    ClipDescriptorHttpServer::ClipCreatedHandler onClipCreated;
    httplib::Server server;
    std::thread thread;
    std::atomic<bool> running{false};
    int boundPort{0};

    // O clipe ja esta gravado quando o aviso sai: um erro ao anuncia-lo vai
    // para o log, e a resposta HTTP continua sendo 201.
    void notifyClipCreated(const domain::MediaClip& clip) const {
        if (!onClipCreated) {
            return;
        }
        try {
            onClipCreated(clip);
        } catch (const std::exception& error) {
            std::cerr << "[S4] clip " << clip.clipId()
                      << " saved, but announcing it failed: " << error.what() << '\n';
        }
    }
};

ClipDescriptorHttpServer::ClipDescriptorHttpServer(
    std::shared_ptr<domain::IMediaClipRepository> repository,
    std::shared_ptr<application::ExtractClipUseCase> clipUseCase,
    std::string mediaDir
) : m_impl(std::make_shared<Impl>()) {
    m_impl->repository = std::move(repository);
    m_impl->clipUseCase = std::move(clipUseCase);
    m_impl->mediaDir = std::move(mediaDir);
    m_impl->controller = std::make_shared<ClipDescriptorController>(m_impl->repository);

    const std::string corsOrigin = cors_origin_from_env();
    httplib::Headers defaultHeaders;
    defaultHeaders.emplace("Access-Control-Allow-Origin", corsOrigin);
    defaultHeaders.emplace("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    defaultHeaders.emplace("Access-Control-Allow-Headers", "Content-Type");
    defaultHeaders.emplace("Access-Control-Max-Age", "86400");
    defaultHeaders.emplace("Vary", "Origin");
    m_impl->server.set_default_headers(std::move(defaultHeaders));
    m_impl->server.Options(R"(/api/v1/.*)", [corsOrigin](
        const httplib::Request&, httplib::Response& response
    ) {
        response.status = 204;
        response.set_header("Access-Control-Allow-Origin", corsOrigin);
        response.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        response.set_header("Access-Control-Allow-Headers", "Content-Type");
    });

    m_impl->server.Get("/healthz", [](const httplib::Request&, httplib::Response& response) {
        response.status = 200;
        response.set_content(R"({"status": "ok"})", "application/json");
    });

    m_impl->server.Get(R"(/api/v1/clips/[A-Za-z0-9_-]+/media)",
        [this](const httplib::Request& request, httplib::Response& response) {
            try {
                const std::string& path = request.path;
                const std::size_t mediaPos = path.rfind("/media");
                const std::size_t idEnd = mediaPos == std::string::npos ? path.size() : mediaPos;
                const std::size_t idBegin = path.rfind('/', idEnd - 1);
                const std::string clipId =
                    idBegin == std::string::npos ? std::string{} : path.substr(idBegin + 1, idEnd - idBegin - 1);

                const auto descriptor = m_impl->controller->getClipDescriptor(clipId);
                if (!descriptor.has_value()) {
                    response.status = 404;
                    response.set_content(R"({"error":"clip not found"})", "application/json");
                    return;
                }
                if (!descriptor->isAvailable) {
                    response.status = 410;
                    response.set_content(
                        R"({"status":"ERROR","error":{"code":"CLIP_EXPIRED","message":"clip expired or purged by the retention policy"}})",
                        "application/json"
                    );
                    return;
                }
                const std::filesystem::path filePath(descriptor->fileUri);
                std::error_code ec;
                if (!std::filesystem::is_regular_file(filePath, ec) ||
                    !is_within_directory(filePath, m_impl->mediaDir)) {
                    response.status = 404;
                    response.set_content(
                        R"({"error":"media file not found"})", "application/json"
                    );
                    return;
                }
                // O cpp-httplib escolhe 200/206 conforme Range. O tipo vem da
                // extensao para o navegador tocar o MP4 direto.
                response.set_header("Cache-Control", "private, max-age=60");
                response.set_file_content(filePath.string(), media_content_type(filePath.string()));
            } catch (const std::exception& error) {
                response.status = 500;
                response.set_content(
                    "{\"error\":\"" + json_escape(error.what()) + "\"}",
                    "application/json"
                );
            }
        });

    m_impl->server.Get(R"(/api/v1/clips/[A-Za-z0-9_-]+)",
        [this](const httplib::Request& request, httplib::Response& response) {
            try {
                const auto& path = request.path;
                const std::size_t clipIdBegin = path.rfind('/');
                const std::string clipId =
                    clipIdBegin == std::string::npos ? std::string{} : path.substr(clipIdBegin + 1);

                const auto descriptor = m_impl->controller->getClipDescriptor(clipId);
                if (!descriptor.has_value()) {
                    response.status = 404;
                    response.set_content(R"({"error":"clip not found"})", "application/json");
                    return;
                }
                // 6c: depois de expires_at (ou do expurgo) o clipe nao resolve
                // mais. 410 diz "existiu e foi descartado", sem o caminho do arquivo.
                if (!descriptor->isAvailable) {
                    response.status = 410;
                    response.set_content(
                        R"({"status":"ERROR","error":{"code":"CLIP_EXPIRED","message":"clip expired or purged by the retention policy"}})",
                        "application/json");
                    return;
                }
                response.status = 200;
                response.set_content(to_json(*descriptor), "application/json; charset=utf-8");
            } catch (const std::exception& error) {
                response.status = 500;
                response.set_content(
                    "{\"error\":\"" + json_escape(error.what()) + "\"}",
                    "application/json"
                );
            }
        });

    if (m_impl->clipUseCase) {
        // Faixa de capture_ts realmente disponivel. Sem este endpoint o
        // cliente nao tem como saber em que relogio a janela deve ser pedida.
        m_impl->server.Get("/api/v1/buffer/stats", [this](
            const httplib::Request&, httplib::Response& response
        ) {
            try {
                const auto captureBuffer = m_impl->clipUseCase->captureBuffer();
                if (!captureBuffer) {
                    response.status = 501;
                    response.set_content(
                        R"({"error":"buffer statistics require a capture buffer"})",
                        "application/json"
                    );
                    return;
                }
                response.status = 200;
                response.set_content(
                    buffer_stats_to_json(captureBuffer->bufferStats()),
                    "application/json; charset=utf-8"
                );
            } catch (const std::exception& error) {
                response.status = 500;
                response.set_content(
                    "{\"error\":\"" + json_escape(error.what()) + "\"}",
                    "application/json"
                );
            }
        });

        m_impl->server.Post("/api/v1/events",
            [this](const httplib::Request& request, httplib::Response& response) {
                try {
                    const EventRequest parsed = parse_event_request(request.body);

                    std::string eventId = parsed.eventId;
                    if (eventId.empty()) {
                        eventId = generate_event_id();
                    }
                    if (!is_valid_event_id(eventId)) {
                        response.status = 400;
                        response.set_content(R"({"error":"invalid event_id"})", "application/json");
                        return;
                    }

                    const std::string outputPath =
                        (std::filesystem::path(m_impl->mediaDir) / (eventId + ".mp4")).string();

                    // Caminho do fluxo real: janela no relogio de captura,
                    // esperando o pos-evento, e um container MP4 de verdade.
                    if (m_impl->clipUseCase->supportsCaptureWindows() && !parsed.hasWallClockWindow) {
                        const auto captureBuffer = m_impl->clipUseCase->captureBuffer();
                        const domain::Nanoseconds eventTs = parsed.hasCaptureTs
                            ? parsed.captureTsNs
                            : captureBuffer->newestCaptureTsNs();
                        if (eventTs == 0) {
                            response.status = 409;
                            response.set_content(
                                R"({"error":"no frames captured yet; the buffer clock is not started"})",
                                "application/json"
                            );
                            return;
                        }
                        const domain::CaptureWindow window = domain::CaptureWindow::around(
                            eventTs,
                            parsed.preSeconds,
                            parsed.postSeconds
                        );
                        // Teto de espera pelo fim da janela: sem ele, um
                        // post_window_seconds grande prenderia a thread do
                        // servidor ate o timeout do cliente.
                        const auto clip = m_impl->clipUseCase->executeCaptureWindow(
                            eventId, window, outputPath, kCaptureWindowWaitTimeoutSeconds, {},
                            domain::MediaKind::VideoClip,
                            application::CaptureSelector{parsed.sourceId, {}, "http event_id=" + eventId}
                        );
                        m_impl->notifyClipCreated(clip);
                        const auto descriptor = m_impl->controller->getClipDescriptor(clip.clipId());
                        response.status = 201;
                        response.set_content(
                            to_json(*descriptor), "application/json; charset=utf-8"
                        );
                        return;
                    }

                    // Caminho legado: janela explicita em relogio de parede.
                    using Clock = std::chrono::system_clock;
                    auto start = Clock::now() - std::chrono::seconds(1);
                    auto end = Clock::now();
                    if (parsed.hasWallClockWindow) {
                        start = parsed.wallStart;
                        end = parsed.wallEnd;
                    }
                    if (start >= end) {
                        response.status = 400;
                        response.set_content(
                            R"({"error":"start_ms must be earlier than end_ms"})",
                            "application/json"
                        );
                        return;
                    }

                    const domain::TimeWindow timeWindow(start, end);
                    const auto clip = m_impl->clipUseCase->execute(eventId, timeWindow, outputPath);
                    m_impl->notifyClipCreated(clip);
                    const auto descriptor = m_impl->controller->getClipDescriptor(clip.clipId());
                    response.status = 201;
                    response.set_content(to_json(*descriptor), "application/json; charset=utf-8");
                } catch (const InvalidEventRequest& error) {
                    response.status = 400;
                    response.set_content(
                        "{\"error\":\"" + json_escape(error.what()) + "\"}",
                        "application/json"
                    );
                } catch (const domain::OutOfBufferError& error) {
                    // S4.1 / 6c (ods.s4.capture.command): janela ja expulsa do
                    // buffer, ou com fim alem do post_s maximo, e erro tipado do
                    // pedido, nao falha do servidor. Corpo no formato comum de
                    // reply da 6c. So o caminho por relogio de captura chega
                    // aqui; o legado (start_ms/end_ms) segue com lista vazia -> 500.
                    response.status = 422;
                    response.set_content(
                        std::string("{\"status\":\"ERROR\",\"error\":{\"code\":\"") +
                            domain::OutOfBufferError::kCode + "\",\"message\":\"" +
                            json_escape(error.what()) + "\"}}",
                        "application/json"
                    );
                } catch (const domain::MediaSourceUnavailableError& error) {
                    // Modo --p6-http-url: o P6 nao entregou o recorte. Nao e
                    // falha do S4 (500) e pode passar: 503, no mesmo formato de
                    // erro da 6c e com o mesmo codigo do barramento.
                    response.status = 503;
                    response.set_content(
                        std::string("{\"status\":\"ERROR\",\"error\":{\"code\":\"") +
                            domain::OutOfBufferError::kCode + "\",\"message\":\"" +
                            json_escape(error.what()) + "\"}}",
                        "application/json"
                    );
                } catch (const std::exception& error) {
                    response.status = 500;
                    response.set_content(
                        "{\"error\":\"" + json_escape(error.what()) + "\"}",
                        "application/json"
                    );
                }
            });
    }
}

ClipDescriptorHttpServer::~ClipDescriptorHttpServer() {
    stop();
}

void ClipDescriptorHttpServer::setOnClipCreated(ClipCreatedHandler handler) {
    m_impl->onClipCreated = std::move(handler);
}

bool ClipDescriptorHttpServer::bind(int port) {
    if (port == 0) {
        m_impl->boundPort = m_impl->server.bind_to_any_port("0.0.0.0");
        return m_impl->boundPort > 0;
    }
    m_impl->boundPort = port;
    return m_impl->server.bind_to_port("0.0.0.0", port);
}

bool ClipDescriptorHttpServer::start() {
    if (m_impl->running.load()) {
        return true;
    }
    if (m_impl->boundPort <= 0) {
        return false;
    }
    m_impl->running.store(true);
    m_impl->thread = std::thread([this] {
        m_impl->server.listen_after_bind();
    });
    return true;
}

void ClipDescriptorHttpServer::stop() {
    if (!m_impl->running.exchange(false)) {
        return;
    }
    m_impl->server.stop();
    if (m_impl->thread.joinable()) {
        m_impl->thread.join();
    }
}

int ClipDescriptorHttpServer::port() const {
    return m_impl->boundPort;
}

bool ClipDescriptorHttpServer::running() const {
    return m_impl->running.load();
}

} // namespace ods::s4::presentation