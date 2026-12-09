#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "s4/domain/value_objects/capture_window.hpp"

namespace ods::s4::infrastructure {

// Linha do tempo do replay do P6, montada a partir do barramento.
//
// O P6 nao manda pixels: ele "toca" um MP4 gravado e publica no Kafka onde
// esta no arquivo (ods.p6.replay.state, a cada ~1 s e a cada mudanca) e quando
// uma passagem comeca (ods.session.started: START, SEEK, LOOP, RESTART). Esta
// classe guarda essas ancoras e responde a pergunta que o S4 precisa fazer
// para pedir o recorte ao P6: "a janela de parede [inicio, fim] corresponde a
// qual trecho de qual arquivo?".
//
// Todos os instantes sao ns desde a epoch Unix no relogio de PAREDE (o mesmo
// do captured_at dos pedidos e do P6). Uma passagem e o que o P6 toca entre
// dois ods.session.started: dentro dela a posicao no arquivo e continua; entre
// duas passagens ha um salto (pulo, volta do loop).
struct P6ReplayAnchor {
    domain::Nanoseconds atNs{0};
    std::int64_t positionMs{0};
    bool playing{false};
    double speed{1.0};
};

struct P6ReplayPass {
    std::string sessionId;
    std::string recordingId;
    std::string sourceId;
    domain::Nanoseconds startedAtNs{0};
    std::optional<domain::Nanoseconds> endedAtNs;
    std::int64_t durationMs{0};
    std::vector<P6ReplayAnchor> anchors;
};

// O trecho do arquivo do P6 que responde a uma janela de parede.
struct P6CutPlan {
    std::string recordingId;
    std::string sessionId;
    std::string sourceId;
    std::int64_t startMs{0};
    std::int64_t endMs{0};
    // Janela efetiva, ja cortada aos limites da passagem escolhida.
    domain::Nanoseconds startNs{0};
    domain::Nanoseconds endNs{0};
    bool truncatedAtStart{false};
    bool truncatedAtEnd{false};
};

struct P6TimelineCoverage {
    bool any{false};
    domain::Nanoseconds oldestNs{0};
    domain::Nanoseconds newestNs{0};
    std::string sessionId;
    std::string recordingId;
    std::string sourceId;
    std::size_t anchors{0};
    std::uint64_t statesReceived{0};
};

class P6ReplayTimeline {
public:
    struct Options {
        // Quanto tempo de historico o S4 ainda sabe mapear para o arquivo.
        domain::Nanoseconds historyNs{900 * domain::kNanosecondsPerSecond};
        // Ate quanto alem do ultimo estado a posicao ainda e confiavel. O P6
        // publica o estado a cada ~1 s; passar disso sem estado novo e sinal
        // de que o replay parou ou o P6 caiu.
        domain::Nanoseconds extrapolationNs{domain::kNanosecondsPerSecond * 3 / 2};
        // Sem estado ha mais que isto (tocando): replay considerado parado.
        domain::Nanoseconds staleNs{3 * domain::kNanosecondsPerSecond};
        // Menor recorte pedido ao P6 (replay pausado tem posicao parada).
        std::int64_t minCutMs{1000};
    };

    P6ReplayTimeline();
    explicit P6ReplayTimeline(Options options);

    // ods.session.started do P6 (mode REPLAY): comeca uma passagem nova.
    // reason: START, SEEK, LOOP, RESTART ou PLAY (como o P6 publica).
    void onSessionStarted(const std::string& sessionId,
                          const std::string& recordingId,
                          const std::string& sourceId,
                          const std::string& reason,
                          domain::Nanoseconds startedAtNs);

    // ods.p6.replay.state: uma ancora (instante -> posicao no arquivo).
    // state: PLAYING, PAUSED ou STOPPED. Estados de outro valor sao ignorados.
    void onState(const std::string& sessionId,
                 const std::string& recordingId,
                 const std::string& sourceId,
                 const std::string& state,
                 std::int64_t positionMs,
                 std::int64_t durationMs,
                 double speedFactor,
                 domain::Nanoseconds atNs);

    // Faixa de parede que o S4 consegue mapear agora.
    [[nodiscard]] P6TimelineCoverage coverage(domain::Nanoseconds nowNs) const;

    // O replay parou de avancar (pausado, parado, sem estado recente ou nunca
    // comecou)? Nesse caso nao adianta esperar pelo pos-evento.
    [[nodiscard]] bool stalled(domain::Nanoseconds nowNs) const;

    // Trecho do arquivo para a janela [startNs, endNs]. Escolhe a passagem que
    // mais cobre a janela e corta a janela aos limites dela. Sem passagem que
    // cubra parte da janela, devolve nullopt.
    //
    // sessionId/sourceId restringem as passagens candidatas: com sessionId de
    // uma passagem conhecida, so ela; senao, com sourceId, so as passagens
    // dessa camera (sem diferenciar maiusculas). Uma janela que so tem replay
    // de OUTRA camera devolve nullopt, nunca o video de outra equipe.
    [[nodiscard]] std::optional<P6CutPlan> plan(domain::Nanoseconds startNs,
                                                domain::Nanoseconds endNs,
                                                domain::Nanoseconds nowNs,
                                                const std::string& sourceId = {},
                                                const std::string& sessionId = {}) const;

    // Posicao (ms) no arquivo de uma passagem num instante; exposta para teste.
    [[nodiscard]] std::optional<std::int64_t> positionAt(const std::string& sessionId,
                                                         domain::Nanoseconds atNs) const;

private:
    P6ReplayPass& passForLocked(const std::string& sessionId, domain::Nanoseconds startNs);
    void closeOlderPassesLocked(const P6ReplayPass& newest);
    void pruneLocked(domain::Nanoseconds nowNs);
    [[nodiscard]] domain::Nanoseconds coverStartLocked(const P6ReplayPass& pass) const;
    [[nodiscard]] domain::Nanoseconds coverEndLocked(const P6ReplayPass& pass,
                                                     domain::Nanoseconds nowNs) const;
    [[nodiscard]] double positionLocked(const P6ReplayPass& pass, domain::Nanoseconds atNs) const;

    Options m_options;
    mutable std::mutex m_mutex;
    std::deque<P6ReplayPass> m_passes;  // em ordem de inicio
    std::uint64_t m_statesReceived{0};
};

} // namespace ods::s4::infrastructure
