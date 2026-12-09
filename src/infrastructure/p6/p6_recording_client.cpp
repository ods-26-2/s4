#include "s4/infrastructure/p6/p6_recording_client.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <thread>

namespace ods::s4::infrastructure {

namespace {

// recording_id vai para o CAMINHO da URL: so os caracteres que o P6 usa nos
// seus ids (rec-001, rec-epi-01, rec-<hex>), para nao abrir espaco para "../".
bool valid_recording_id(const std::string& id) {
    if (id.empty() || id.size() > 128 || id == "." || id == "..") {
        return false;
    }
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::pair<time_t, time_t> split_seconds(double seconds) {
    const double whole = std::floor(seconds);
    return {static_cast<time_t>(whole), static_cast<time_t>((seconds - whole) * 1e6)};
}

void configure(httplib::Client& client, const HttpP6RecordingClient::Options& options) {
    const auto connect = split_seconds(options.connectTimeoutSeconds);
    const auto read = split_seconds(options.readTimeoutSeconds);
    client.set_connection_timeout(connect.first, connect.second);
    client.set_read_timeout(read.first, read.second);
    client.set_keep_alive(false);
}

std::string snippet(const std::string& body) {
    std::string text = body.substr(0, 160);
    for (char& c : text) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    return text;
}

} // namespace

bool looks_like_mp4(const std::vector<std::uint8_t>& bytes) {
    return bytes.size() >= 8 && bytes[4] == 'f' && bytes[5] == 't' && bytes[6] == 'y' &&
           bytes[7] == 'p';
}

HttpP6RecordingClient::HttpP6RecordingClient(Options options) : m_options(std::move(options)) {
    std::string base = m_options.baseUrl;
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    const std::string scheme = "http://";
    if (base.rfind(scheme, 0) != 0 || base.size() == scheme.size()) {
        // https exigiria o cpp-httplib com OpenSSL; a API do P6 e http na porta 8080.
        throw domain::ODSBaseException("P6 URL must start with http:// (got '" +
                                       m_options.baseUrl + "')");
    }
    const std::size_t pathStart = base.find('/', scheme.size());
    m_schemeHostPort = pathStart == std::string::npos ? base : base.substr(0, pathStart);
    m_pathPrefix = pathStart == std::string::npos ? std::string{} : base.substr(pathStart);
    m_options.baseUrl = base;
    if (m_options.attempts < 1) {
        m_options.attempts = 1;
    }
}

std::string HttpP6RecordingClient::cutPath(
    const std::string& recordingId,
    std::int64_t startMs,
    std::int64_t endMs
) const {
    return m_pathPrefix + "/recordings/" + recordingId + "/stream?start_ms=" +
           std::to_string(startMs) + "&end_ms=" + std::to_string(endMs);
}

std::vector<std::uint8_t> HttpP6RecordingClient::fetchCut(
    const std::string& recordingId,
    std::int64_t startMs,
    std::int64_t endMs
) {
    if (!valid_recording_id(recordingId)) {
        throw P6UnavailableError("P6 recording_id is not usable in a URL: '" + recordingId + "'");
    }
    if (startMs < 0 || endMs <= startMs) {
        throw P6UnavailableError("invalid P6 cut [" + std::to_string(startMs) + ", " +
                                 std::to_string(endMs) + "] ms");
    }
    const std::string path = cutPath(recordingId, startMs, endMs);
    std::string lastError;
    for (int attempt = 1; attempt <= m_options.attempts; ++attempt) {
        httplib::Client client(m_schemeHostPort);
        configure(client, m_options);

        const auto result = client.Get(path);
        if (!result) {
            lastError = "no response from P6 at " + m_options.baseUrl + " (" +
                        httplib::to_string(result.error()) + ")";
        } else if (result->status != 200) {
            lastError = "P6 answered HTTP " + std::to_string(result->status) + " for " + path +
                        ": " + snippet(result->body);
            if (result->status >= 400 && result->status < 500) {
                break;  // pedido errado: repetir nao muda a resposta
            }
        } else {
            std::vector<std::uint8_t> bytes(result->body.begin(), result->body.end());
            if (looks_like_mp4(bytes)) {
                return bytes;
            }
            // O P6 responde 200 antes de saber se o ffmpeg conseguiu cortar:
            // corpo vazio ou que nao e MP4 e falha do recorte, nao clipe.
            lastError = "P6 answered 200 for " + path + " but the body is not an MP4 (" +
                        std::to_string(bytes.size()) + " bytes)";
        }
        if (attempt < m_options.attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    throw P6UnavailableError(lastError);
}

P6RecordingInfo HttpP6RecordingClient::describeRecording(const std::string& recordingId) {
    if (!valid_recording_id(recordingId)) {
        throw P6RecordingNotFoundError("P6 recording_id is not usable in a URL: '" + recordingId + "'");
    }
    const std::string path = m_pathPrefix + "/recordings/" + recordingId;
    std::string lastError;
    for (int attempt = 1; attempt <= m_options.attempts; ++attempt) {
        httplib::Client client(m_schemeHostPort);
        configure(client, m_options);

        const auto result = client.Get(path);
        if (!result) {
            lastError = "no response from P6 at " + m_options.baseUrl + " (" +
                        httplib::to_string(result.error()) + ")";
        } else if (result->status == 404) {
            throw P6RecordingNotFoundError("P6 has no recording '" + recordingId + "' (HTTP 404 for " +
                                           path + ")");
        } else if (result->status != 200) {
            lastError = "P6 answered HTTP " + std::to_string(result->status) + " for " + path +
                        ": " + snippet(result->body);
            if (result->status >= 400 && result->status < 500) {
                break;
            }
        } else {
            const auto body = nlohmann::json::parse(result->body, nullptr, false);
            if (!body.is_object()) {
                throw P6UnavailableError("P6 answered 200 for " + path + " but the body is not JSON: " +
                                         snippet(result->body));
            }
            P6RecordingInfo info;
            info.recordingId = recordingId;
            if (body.contains("source_id") && body["source_id"].is_string()) {
                info.sourceId = body["source_id"].get<std::string>();
            }
            if (body.contains("duration_ms") && body["duration_ms"].is_number()) {
                const double duration = body["duration_ms"].get<double>();
                info.durationMs = duration > 0.0 ? static_cast<std::int64_t>(duration) : 0;
            }
            return info;
        }
        if (attempt < m_options.attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    throw P6UnavailableError(lastError);
}

} // namespace ods::s4::infrastructure
