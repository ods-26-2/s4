#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "s4/domain/errors/domain_error.hpp"

namespace ods::s4::infrastructure {

// O P6 nao entregou o trecho (fora do ar, erro HTTP, corpo que nao e MP4).
// Os handlers do barramento ja respondem OUT_OF_BUFFER para a familia de
// MediaBufferEmptyError, com a mensagem dizendo o que o P6 fez; a API HTTP
// responde 503.
class P6UnavailableError : public domain::MediaSourceUnavailableError {
public:
    explicit P6UnavailableError(const std::string& message)
        : domain::MediaSourceUnavailableError(message) {}
};

// Porta para o recorte de uma gravacao do P6.
class IP6RecordingClient {
public:
    virtual ~IP6RecordingClient() = default;

    // Trecho [startMs, endMs] do arquivo da gravacao, como o P6 devolve (MP4).
    // Lanca P6UnavailableError quando o P6 nao entrega um MP4.
    [[nodiscard]] virtual std::vector<std::uint8_t> fetchCut(
        const std::string& recordingId,
        std::int64_t startMs,
        std::int64_t endMs
    ) = 0;

    // Endereco do P6, so para log e mensagens de erro.
    [[nodiscard]] virtual std::string describe() const = 0;
};

// Cliente da API HTTP do P6 (scripts/p6_http.py no repositorio do P6):
//   GET <base>/recordings/<recording_id>/stream?start_ms=<ms>&end_ms=<ms>
// O P6 recorta com ffmpeg -c copy e responde 200 com um MP4 fragmentado.
class HttpP6RecordingClient : public IP6RecordingClient {
public:
    struct Options {
        // Ex.: http://10.128.0.5:8080 (sem barra no fim; um prefixo de caminho e aceito).
        std::string baseUrl;
        double connectTimeoutSeconds{3.0};
        double readTimeoutSeconds{30.0};
        // Tentativas para falha de rede ou 5xx. 4xx nao repete: o pedido esta errado.
        int attempts{2};
    };

    explicit HttpP6RecordingClient(Options options);

    [[nodiscard]] std::vector<std::uint8_t> fetchCut(
        const std::string& recordingId,
        std::int64_t startMs,
        std::int64_t endMs
    ) override;

    [[nodiscard]] std::string describe() const override { return m_options.baseUrl; }

    // Monta o caminho da rota do recorte; publico para teste.
    [[nodiscard]] std::string cutPath(const std::string& recordingId,
                                      std::int64_t startMs,
                                      std::int64_t endMs) const;

private:
    Options m_options;
    std::string m_schemeHostPort;
    std::string m_pathPrefix;
};

// Um MP4 (ISO-BMFF) comeca com uma caixa ftyp: tamanho (4 bytes) + "ftyp".
[[nodiscard]] bool looks_like_mp4(const std::vector<std::uint8_t>& bytes);

} // namespace ods::s4::infrastructure
