#include "s4/infrastructure/p6/p6_replay_timeline.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace ods::s4::infrastructure {

namespace {

using domain::Nanoseconds;

constexpr double kNsPerMs = 1e6;
// Intervalo minimo entre duas ancoras para medir a velocidade real do replay.
// O P6 toca abaixo do tempo real (decodifica com o OpenCV e dorme 1/fps), e a
// velocidade medida entre os estados e mais fiel que o speed_factor nominal.
constexpr double kMinRateIntervalMs = 300.0;

double ms_between(Nanoseconds from, Nanoseconds to) {
    return static_cast<double>(to - from) / kNsPerMs;
}

// Velocidade (ms de arquivo por ms de parede) entre duas ancoras da mesma
// passagem; sem intervalo confiavel, a nominal da primeira.
double interval_rate(const P6ReplayAnchor& a, const P6ReplayAnchor& b) {
    const double dt = ms_between(a.atNs, b.atNs);
    if (dt >= kMinRateIntervalMs && b.positionMs >= a.positionMs) {
        return static_cast<double>(b.positionMs - a.positionMs) / dt;
    }
    return a.speed;
}

// Tolerancia para uma ancora nova destoar da posicao prevista pela anterior.
// O P6 toca ~7% abaixo do tempo real e congela ~1 s num SEEK: isso cabe aqui.
// Um salto maior dentro da MESMA passagem e estado velho (ver onState).
constexpr double kJumpToleranceMs = 2500.0;
constexpr double kJumpToleranceFraction = 0.10;

// source_id vem de equipes diferentes ("VER6", "ver6"): compara sem caixa.
bool same_source(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool known_state(const std::string& state) {
    return state == "PLAYING" || state == "PAUSED" || state == "STOPPED";
}

} // namespace

P6ReplayTimeline::P6ReplayTimeline() : P6ReplayTimeline(Options{}) {}

P6ReplayTimeline::P6ReplayTimeline(Options options) : m_options(options) {}

P6ReplayPass& P6ReplayTimeline::passForLocked(const std::string& sessionId, Nanoseconds startNs) {
    auto found = std::find_if(m_passes.begin(), m_passes.end(),
                              [&](const P6ReplayPass& p) { return p.sessionId == sessionId; });
    if (found != m_passes.end()) {
        return *found;
    }
    P6ReplayPass pass;
    pass.sessionId = sessionId;
    pass.startedAtNs = startNs;
    // As mensagens chegam por dois topicos e podem chegar fora de ordem: a
    // passagem entra na posicao do seu inicio, nao no fim da fila.
    auto position = std::upper_bound(
        m_passes.begin(), m_passes.end(), startNs,
        [](Nanoseconds value, const P6ReplayPass& p) { return value < p.startedAtNs; });
    return *m_passes.insert(position, std::move(pass));
}

void P6ReplayTimeline::closeOlderPassesLocked(const P6ReplayPass& newest) {
    for (auto& pass : m_passes) {
        if (&pass == &newest || pass.startedAtNs >= newest.startedAtNs) {
            continue;
        }
        // Uma passagem acaba quando a seguinte comeca; um STOP anterior vale.
        if (!pass.endedAtNs || *pass.endedAtNs > newest.startedAtNs) {
            pass.endedAtNs = newest.startedAtNs;
        }
    }
}

void P6ReplayTimeline::pruneLocked(Nanoseconds nowNs) {
    // Nunca descarta a passagem mais recente: ela e a que esta tocando.
    while (m_passes.size() > 1 &&
           coverEndLocked(m_passes.front(), nowNs) < nowNs - m_options.historyNs) {
        m_passes.pop_front();
    }
}

void P6ReplayTimeline::onSessionStarted(
    const std::string& sessionId,
    const std::string& recordingId,
    const std::string& sourceId,
    const std::string& reason,
    Nanoseconds startedAtNs
) {
    if (sessionId.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    P6ReplayPass* pass = &passForLocked(sessionId, startedAtNs);
    if (startedAtNs < pass->startedAtNs) {
        // O estado chegou antes do marcador: o inicio verdadeiro e o do marcador.
        P6ReplayPass moved = std::move(*pass);
        m_passes.erase(std::find_if(m_passes.begin(), m_passes.end(),
                                    [&](const P6ReplayPass& p) { return p.sessionId == sessionId; }));
        moved.startedAtNs = startedAtNs;
        auto position = std::upper_bound(
            m_passes.begin(), m_passes.end(), startedAtNs,
            [](Nanoseconds value, const P6ReplayPass& p) { return value < p.startedAtNs; });
        pass = &*m_passes.insert(position, std::move(moved));
    }
    if (!recordingId.empty()) pass->recordingId = recordingId;
    if (!sourceId.empty()) pass->sourceId = sourceId;
    // START, LOOP e RESTART comecam o arquivo do inicio, mas o primeiro
    // ods.p6.replay.state so chega ~1 s depois. Sem esta ancora implicita, esse
    // primeiro segundo ficaria sem posicao. SEEK traz o estado na hora.
    const bool fromBeginning = reason == "START" || reason == "LOOP" || reason == "RESTART";
    const bool hasEarlierAnchor = !pass->anchors.empty() && pass->anchors.front().atNs <= startedAtNs;
    if (fromBeginning && !hasEarlierAnchor) {
        P6ReplayAnchor anchor;
        anchor.atNs = startedAtNs;
        anchor.positionMs = 0;
        anchor.playing = true;
        anchor.speed = 1.0;
        // No LOOP a velocidade continua a da passagem anterior.
        for (const auto& other : m_passes) {
            if (reason == "LOOP" && &other != pass && other.startedAtNs < startedAtNs &&
                !other.anchors.empty()) {
                anchor.speed = other.anchors.back().speed;
            }
        }
        pass->anchors.insert(pass->anchors.begin(), anchor);
    }
    closeOlderPassesLocked(*pass);
    pruneLocked(startedAtNs);
}

void P6ReplayTimeline::onState(
    const std::string& sessionId,
    const std::string& recordingId,
    const std::string& sourceId,
    const std::string& state,
    std::int64_t positionMs,
    std::int64_t durationMs,
    double speedFactor,
    Nanoseconds atNs
) {
    if (sessionId.empty() || !known_state(state)) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_statesReceived;
    P6ReplayPass& pass = passForLocked(sessionId, atNs);
    if (!recordingId.empty()) pass.recordingId = recordingId;
    if (!sourceId.empty()) pass.sourceId = sourceId;
    if (durationMs > 0) pass.durationMs = durationMs;

    P6ReplayAnchor anchor;
    anchor.atNs = atNs;
    anchor.positionMs = std::max<std::int64_t>(0, positionMs);
    anchor.playing = state == "PLAYING";
    anchor.speed = speedFactor > 0.0 ? speedFactor : 1.0;
    auto position = std::upper_bound(
        pass.anchors.begin(), pass.anchors.end(), atNs,
        [](Nanoseconds value, const P6ReplayAnchor& a) { return value < a.atNs; });
    const bool appended = position == pass.anchors.end();
    position = pass.anchors.insert(position, anchor);

    // Corrida no P6: no SEEK (e no LOOP) ele chega a publicar o estado ja com o
    // session_id novo e a posicao ANTIGA, e so depois a posicao certa (medido:
    // SEEK para 61000 publicou 15375 e, 0,2 s depois, 61000). Dentro de uma
    // passagem a posicao e continua, entao um salto maior que a tolerancia
    // desmente as ancoras anteriores: ficam so a nova e as seguintes.
    if (appended && pass.anchors.size() > 1) {
        const P6ReplayAnchor& previous = *(position - 1);
        const double elapsedMs = ms_between(previous.atNs, atNs);
        const double predicted = static_cast<double>(previous.positionMs) +
                                 (previous.playing ? elapsedMs * previous.speed : 0.0);
        const double tolerance = kJumpToleranceMs + kJumpToleranceFraction * elapsedMs;
        if (std::abs(static_cast<double>(anchor.positionMs) - predicted) > tolerance) {
            pass.anchors.erase(pass.anchors.begin(), position);
        }
    }

    if (state == "STOPPED" && (!pass.endedAtNs || *pass.endedAtNs > atNs)) {
        pass.endedAtNs = atNs;
    }
    closeOlderPassesLocked(pass);
    pruneLocked(atNs);
}

Nanoseconds P6ReplayTimeline::coverStartLocked(const P6ReplayPass& pass) const {
    if (pass.anchors.empty()) {
        return pass.startedAtNs;
    }
    return std::min(pass.startedAtNs, pass.anchors.front().atNs);
}

Nanoseconds P6ReplayTimeline::coverEndLocked(const P6ReplayPass& pass, Nanoseconds nowNs) const {
    const Nanoseconds start = coverStartLocked(pass);
    if (pass.anchors.empty()) {
        return start;
    }
    const P6ReplayAnchor& last = pass.anchors.back();
    Nanoseconds end;
    if (last.playing) {
        // Tocando: confiavel ate um pouco alem do ultimo estado, nunca alem de agora.
        end = std::max(last.atNs, std::min(nowNs, last.atNs + m_options.extrapolationNs));
    } else {
        // Pausado: o quadro parado vale ate agora (o P6 nao publica estado
        // enquanto esta pausado).
        end = std::max(nowNs, last.atNs);
    }
    // Encerrada (STOP, ou a passagem seguinte comecou): nunca passa do fim.
    if (pass.endedAtNs) {
        end = std::min(end, *pass.endedAtNs);
    }
    return std::max(end, start);
}

double P6ReplayTimeline::positionLocked(const P6ReplayPass& pass, Nanoseconds atNs) const {
    const auto& anchors = pass.anchors;
    if (anchors.empty()) {
        return 0.0;
    }
    double position;
    auto next = std::upper_bound(
        anchors.begin(), anchors.end(), atNs,
        [](Nanoseconds value, const P6ReplayAnchor& a) { return value < a.atNs; });
    if (next == anchors.begin()) {
        // Antes do primeiro estado (o P6 so publica o primeiro ~1 s depois do
        // START): volta a partir dele na velocidade medida.
        const P6ReplayAnchor& first = anchors.front();
        if (!first.playing) {
            position = static_cast<double>(first.positionMs);
        } else {
            const double rate = anchors.size() > 1 ? interval_rate(first, anchors[1]) : first.speed;
            position = static_cast<double>(first.positionMs) - ms_between(atNs, first.atNs) * rate;
        }
    } else if (next == anchors.end()) {
        const P6ReplayAnchor& last = anchors.back();
        if (!last.playing) {
            position = static_cast<double>(last.positionMs);
        } else {
            double rate = last.speed;
            if (anchors.size() > 1) {
                const P6ReplayAnchor& previous = anchors[anchors.size() - 2];
                if (previous.playing) {
                    // Velocidade medida, corrigida se o speed_factor mudou na ultima ancora.
                    rate = interval_rate(previous, last) * (last.speed / previous.speed);
                }
            }
            position = static_cast<double>(last.positionMs) + ms_between(last.atNs, atNs) * rate;
        }
    } else {
        const P6ReplayAnchor& a = *(next - 1);
        const P6ReplayAnchor& b = *next;
        if (!a.playing) {
            position = static_cast<double>(a.positionMs);
        } else if (b.positionMs >= a.positionMs && b.atNs > a.atNs) {
            const double fraction = static_cast<double>(atNs - a.atNs) / static_cast<double>(b.atNs - a.atNs);
            position = static_cast<double>(a.positionMs) +
                       static_cast<double>(b.positionMs - a.positionMs) * fraction;
        } else {
            position = static_cast<double>(a.positionMs) + ms_between(a.atNs, atNs) * a.speed;
        }
    }
    position = std::max(0.0, position);
    if (pass.durationMs > 0) {
        position = std::min(position, static_cast<double>(pass.durationMs));
    }
    return position;
}

P6TimelineCoverage P6ReplayTimeline::coverage(Nanoseconds nowNs) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    P6TimelineCoverage result;
    result.statesReceived = m_statesReceived;
    for (const auto& pass : m_passes) {
        result.anchors += pass.anchors.size();
        if (pass.anchors.empty()) {
            continue;
        }
        const Nanoseconds start = coverStartLocked(pass);
        const Nanoseconds end = coverEndLocked(pass, nowNs);
        if (end <= start) {
            continue;
        }
        if (!result.any || start < result.oldestNs) result.oldestNs = start;
        if (!result.any || end >= result.newestNs) {
            result.newestNs = end;
            result.sessionId = pass.sessionId;
            result.recordingId = pass.recordingId;
            result.sourceId = pass.sourceId;
        }
        result.any = true;
    }
    return result;
}

bool P6ReplayTimeline::stalled(Nanoseconds nowNs) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    const P6ReplayPass* latest = nullptr;
    for (const auto& pass : m_passes) {
        if (!pass.anchors.empty()) latest = &pass;
    }
    if (latest == nullptr || latest->endedAtNs) {
        return true;
    }
    const P6ReplayAnchor& last = latest->anchors.back();
    return !last.playing || nowNs - last.atNs > m_options.staleNs;
}

std::optional<P6CutPlan> P6ReplayTimeline::plan(
    Nanoseconds startNs,
    Nanoseconds endNs,
    Nanoseconds nowNs,
    const std::string& sourceId,
    const std::string& sessionId
) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    // session_id de uma passagem conhecida identifica o replay exato; vale mais
    // que a camera (um session_id que nao e do P6, como o de uma sessao ao vivo,
    // nao restringe nada).
    const bool bySession = !sessionId.empty() &&
        std::any_of(m_passes.begin(), m_passes.end(),
                    [&](const P6ReplayPass& p) { return p.sessionId == sessionId; });
    const P6ReplayPass* best = nullptr;
    Nanoseconds bestOverlap = 0;
    for (const auto& pass : m_passes) {
        if (pass.anchors.empty() || pass.recordingId.empty()) {
            continue;
        }
        if (bySession ? pass.sessionId != sessionId
                      : (!sourceId.empty() && !same_source(pass.sourceId, sourceId))) {
            continue;
        }
        const Nanoseconds coverStart = coverStartLocked(pass);
        const Nanoseconds coverEnd = coverEndLocked(pass, nowNs);
        const Nanoseconds overlap = std::min(coverEnd, endNs) - std::max(coverStart, startNs);
        // Empate: a passagem mais recente (as passagens estao em ordem de inicio).
        if (overlap > 0 && overlap >= bestOverlap) {
            best = &pass;
            bestOverlap = overlap;
        }
    }
    if (best == nullptr) {
        return std::nullopt;
    }

    P6CutPlan cut;
    cut.recordingId = best->recordingId;
    cut.sessionId = best->sessionId;
    cut.sourceId = best->sourceId;
    cut.startNs = std::max(startNs, coverStartLocked(*best));
    cut.endNs = std::min(endNs, coverEndLocked(*best, nowNs));
    cut.truncatedAtStart = cut.startNs > startNs;
    cut.truncatedAtEnd = cut.endNs < endNs;

    std::int64_t startMs = static_cast<std::int64_t>(std::floor(positionLocked(*best, cut.startNs)));
    std::int64_t endMs = static_cast<std::int64_t>(std::ceil(positionLocked(*best, cut.endNs)));
    const std::int64_t duration = best->durationMs;
    // Replay pausado (ou janela curtissima): posicao quase parada. O P6 recusa
    // end_ms <= start_ms, e um recorte de 1 s ainda mostra o quadro certo.
    if (endMs - startMs < m_options.minCutMs) {
        endMs = startMs + m_options.minCutMs;
    }
    if (duration > 0 && endMs > duration) {
        endMs = duration;
        startMs = std::min(startMs, std::max<std::int64_t>(0, duration - m_options.minCutMs));
    }
    if (endMs <= startMs) {
        return std::nullopt;
    }
    cut.startMs = startMs;
    cut.endMs = endMs;
    return cut;
}

std::optional<std::int64_t> P6ReplayTimeline::positionAt(
    const std::string& sessionId,
    Nanoseconds atNs
) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& pass : m_passes) {
        if (pass.sessionId == sessionId && !pass.anchors.empty()) {
            return static_cast<std::int64_t>(std::llround(positionLocked(pass, atNs)));
        }
    }
    return std::nullopt;
}

} // namespace ods::s4::infrastructure
