// Linha do tempo do replay do P6 (modo --p6-http-url): instante de parede ->
// posicao no arquivo, a partir de ods.session.started e ods.p6.replay.state.
// Os numeros dos cenarios vem do P6 real (commit 921cc84), medidos rodando o
// listener dele com um Kafka local.
#include "tests/ods_check.hpp"

#include <cstdint>
#include <iostream>
#include <string>

#include "s4/infrastructure/p6/p6_replay_timeline.hpp"

using namespace ods::s4;
using domain::Nanoseconds;
using infrastructure::P6ReplayTimeline;

namespace {

constexpr Nanoseconds kMs = 1000000;
constexpr Nanoseconds kSecond = 1000 * kMs;
// Um instante qualquer de 2026 em ns desde a epoch.
constexpr Nanoseconds kT0 = 1796649000LL * kSecond;

Nanoseconds at(double seconds) {
    return kT0 + static_cast<Nanoseconds>(seconds * static_cast<double>(kSecond));
}

void playing(P6ReplayTimeline& t, const std::string& session, double seconds, std::int64_t positionMs,
             double speed = 1.0) {
    t.onState(session, "rec-epi-01", "cam-epi", "PLAYING", positionMs, 64000, speed, at(seconds));
}

bool near(std::int64_t value, std::int64_t expected, std::int64_t tolerance) {
    const std::int64_t diff = value > expected ? value - expected : expected - value;
    if (diff > tolerance) {
        std::cerr << "  valor " << value << ", esperado " << expected << " +/- " << tolerance << '\n';
    }
    return diff <= tolerance;
}

// START: o primeiro estado so chega ~1 s depois (o P6 tique a cada 1 s) e o
// replay anda ~7% abaixo do tempo real. A ancora implicita do START cobre o
// primeiro segundo e a velocidade e a medida, nao a nominal.
void test_start_interpolates_and_extrapolates_with_measured_rate() {
    P6ReplayTimeline t;
    t.onSessionStarted("A", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "A", 1.04, 875);
    playing(t, "A", 2.07, 1833);
    playing(t, "A", 3.10, 2791);

    ODS_CHECK(t.positionAt("A", at(0.0)) == 0);
    ODS_CHECK(near(*t.positionAt("A", at(0.52)), 437, 5));     // entre o START e o 1o estado
    ODS_CHECK(near(*t.positionAt("A", at(1.555)), 1354, 5));   // entre dois estados
    // Alem do ultimo estado: 0,5 s na velocidade medida (958 ms por 1030 ms).
    ODS_CHECK(near(*t.positionAt("A", at(3.60)), 2791 + 465, 10));

    const auto coverage = t.coverage(at(3.60));
    ODS_CHECK(coverage.any);
    ODS_CHECK(coverage.oldestNs == at(0.0));
    ODS_CHECK(coverage.newestNs == at(3.60));  // tocando: cobre ate agora
    ODS_CHECK(coverage.sessionId == "A");
    ODS_CHECK(!t.stalled(at(3.60)));

    // Janela de parede -> recorte do arquivo.
    const auto cut = t.plan(at(1.0), at(3.0), at(3.60));
    ODS_CHECK(cut.has_value());
    ODS_CHECK(cut->recordingId == "rec-epi-01");
    ODS_CHECK(cut->sessionId == "A");
    ODS_CHECK(cut->sourceId == "cam-epi");
    ODS_CHECK(near(cut->startMs, 841, 5));
    ODS_CHECK(near(cut->endMs, 2698, 5));
    ODS_CHECK(!cut->truncatedAtStart && !cut->truncatedAtEnd);
}

// Sem estado novo por mais de extrapolationNs, a cobertura para no ultimo
// estado + 1,5 s; passados 3 s, o replay conta como parado.
void test_stale_replay_stops_coverage_and_is_stalled() {
    P6ReplayTimeline t;
    t.onSessionStarted("A", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "A", 1.0, 950);
    ODS_CHECK(t.coverage(at(10.0)).newestNs == at(2.5));
    ODS_CHECK(!t.stalled(at(3.9)));
    ODS_CHECK(t.stalled(at(4.1)));
}

// PAUSE: posicao parada; o recorte pedido durante a pausa tem 1 s a partir do
// quadro parado (o P6 recusa end_ms <= start_ms). Enquanto pausado o P6 nao
// publica estado, entao a cobertura segue ate agora.
void test_pause_freezes_position_and_cut_has_minimum_length() {
    P6ReplayTimeline t;
    t.onSessionStarted("A", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "A", 1.0, 950);
    playing(t, "A", 11.0, 10400);
    t.onState("A", "rec-epi-01", "cam-epi", "PAUSED", 11000, 64000, 1.0, at(11.6));

    ODS_CHECK(t.stalled(at(14.0)));
    ODS_CHECK(t.coverage(at(14.0)).newestNs == at(14.0));
    ODS_CHECK(t.positionAt("A", at(13.0)) == 11000);
    const auto cut = t.plan(at(12.0), at(14.0), at(14.0));
    ODS_CHECK(cut.has_value());
    ODS_CHECK(cut->startMs == 11000);
    ODS_CHECK(cut->endMs == 12000);

    // RESUME: volta a andar da mesma posicao, na mesma sessao.
    playing(t, "A", 15.0, 11000);
    playing(t, "A", 16.0, 11958);
    ODS_CHECK(t.positionAt("A", at(14.5)) == 11000);
    ODS_CHECK(near(*t.positionAt("A", at(15.5)), 11479, 5));
}

// SEEK no P6 real: o primeiro estado da sessao nova saiu com a posicao ANTIGA
// (15375) e so 0,2 s depois com a nova (61000). A ancora velha e descartada,
// senao o recorte iria de 15 s a 64 s.
void test_seek_drops_stale_position_published_with_new_session() {
    P6ReplayTimeline t;
    t.onSessionStarted("A", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "A", 14.0, 13000);
    t.onSessionStarted("B", "rec-epi-01", "cam-epi", "SEEK", at(14.5));
    playing(t, "B", 14.51, 15375);  // estado velho com a sessao nova
    playing(t, "B", 14.75, 61000);
    playing(t, "B", 14.76, 61000);
    playing(t, "B", 15.80, 61958);

    ODS_CHECK(near(*t.positionAt("B", at(14.75)), 61000, 1));
    const auto cut = t.plan(at(14.6), at(15.8), at(15.8));
    ODS_CHECK(cut.has_value());
    ODS_CHECK(cut->sessionId == "B");
    ODS_CHECK(cut->startMs >= 60800);
    ODS_CHECK(near(cut->endMs, 61958, 5));
}

// LOOP: cada volta e uma passagem nova. Uma janela que atravessa o fim do
// video fica com a passagem que mais a cobre e e cortada no limite dela.
void test_loop_window_uses_the_pass_that_covers_most_and_is_cut_to_it() {
    P6ReplayTimeline t;
    t.onSessionStarted("B", "rec-epi-01", "cam-epi", "SEEK", at(10.0));
    playing(t, "B", 10.0, 61000);
    playing(t, "B", 11.0, 61958);
    playing(t, "B", 12.0, 62916);
    playing(t, "B", 13.0, 63875);
    t.onSessionStarted("C", "rec-epi-01", "cam-epi", "LOOP", at(13.3));
    playing(t, "C", 14.0, 625);
    playing(t, "C", 15.0, 1583);

    // [10,5 ; 14,5]: 2,8 s na passagem B, 1,2 s na C -> B, cortada em 13,3 s.
    const auto cut = t.plan(at(10.5), at(14.5), at(15.0));
    ODS_CHECK(cut.has_value());
    ODS_CHECK(cut->sessionId == "B");
    ODS_CHECK(cut->endNs == at(13.3));
    ODS_CHECK(cut->truncatedAtEnd && !cut->truncatedAtStart);
    ODS_CHECK(cut->endMs <= 64000);
    ODS_CHECK(near(cut->endMs, 64000, 300));

    // [13,5 ; 15,0]: so a passagem C; o comeco vem da ancora implicita do LOOP.
    const auto next = t.plan(at(13.5), at(15.0), at(15.0));
    ODS_CHECK(next.has_value());
    ODS_CHECK(next->sessionId == "C");
    ODS_CHECK(near(next->startMs, 178, 20));
    ODS_CHECK(near(next->endMs, 1583, 5));
}

// STOP encerra a passagem: o replay fica parado e nada alem do STOP e coberto.
void test_stop_ends_the_pass() {
    P6ReplayTimeline t;
    t.onSessionStarted("C", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "C", 1.0, 950);
    playing(t, "C", 2.0, 1900);
    t.onState("C", "rec-epi-01", "cam-epi", "STOPPED", 1950, 64000, 1.0, at(2.05));

    ODS_CHECK(t.stalled(at(3.0)));
    ODS_CHECK(t.coverage(at(30.0)).newestNs == at(2.05));
    ODS_CHECK(!t.plan(at(10.0), at(12.0), at(30.0)).has_value());
    const auto cut = t.plan(at(0.5), at(5.0), at(30.0));
    ODS_CHECK(cut.has_value());
    ODS_CHECK(cut->endNs == at(2.05));
    ODS_CHECK(cut->truncatedAtEnd);
}

// Os dois topicos chegam em ordem qualquer: o estado antes do marcador da
// sessao. O inicio da passagem e o do marcador.
void test_state_before_session_marker() {
    P6ReplayTimeline t;
    playing(t, "A", 1.04, 875);
    t.onSessionStarted("A", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "A", 2.07, 1833);
    ODS_CHECK(t.coverage(at(2.07)).oldestNs == at(0.0));
    ODS_CHECK(t.positionAt("A", at(0.0)) == 0);
}

// Sem replay nenhum: nada coberto, nada a recortar, replay "parado".
void test_empty_timeline() {
    P6ReplayTimeline t;
    ODS_CHECK(!t.coverage(at(1.0)).any);
    ODS_CHECK(t.stalled(at(1.0)));
    ODS_CHECK(!t.plan(at(0.0), at(1.0), at(1.0)).has_value());
    // Estado desconhecido e sessao vazia sao ignorados.
    t.onState("A", "rec-epi-01", "cam-epi", "BUFFERING", 100, 64000, 1.0, at(1.0));
    t.onState("", "rec-epi-01", "cam-epi", "PLAYING", 100, 64000, 1.0, at(1.0));
    ODS_CHECK(!t.coverage(at(1.0)).any);
}

// Historico limitado: passagens antigas saem, a mais recente fica.
void test_history_is_pruned() {
    P6ReplayTimeline::Options options;
    options.historyNs = 60 * kSecond;
    P6ReplayTimeline t(options);
    t.onSessionStarted("A", "rec-epi-01", "cam-epi", "START", at(0.0));
    playing(t, "A", 1.0, 950);
    t.onState("A", "rec-epi-01", "cam-epi", "STOPPED", 1000, 64000, 1.0, at(1.1));
    t.onSessionStarted("B", "rec-epi-01", "cam-epi", "START", at(200.0));
    playing(t, "B", 201.0, 950);
    ODS_CHECK(!t.positionAt("A", at(1.0)).has_value());
    ODS_CHECK(t.positionAt("B", at(201.0)).has_value());
}

// Caso do A3: o P6 tocou o rec-epi-01 (cam-epi) e depois o rec-ver6-01
// (VER6). Um evento do VER6 so pode sair do replay do VER6, mesmo que a
// janela caia no horario do EPI (ai nao sai clipe nenhum).
void test_plan_filters_by_source_and_session() {
    P6ReplayTimeline t;
    t.onSessionStarted("epi", "rec-epi-01", "cam-epi", "START", at(0.0));
    for (int s = 1; s <= 9; ++s) {
        t.onState("epi", "rec-epi-01", "cam-epi", "PLAYING", 950 * s, 64000, 1.0, at(s));
    }
    t.onSessionStarted("ver6", "rec-ver6-01", "VER6", "START", at(10.0));
    for (int s = 11; s <= 20; ++s) {
        t.onState("ver6", "rec-ver6-01", "VER6", "PLAYING", 950 * (s - 10), 30000, 1.0, at(s));
    }
    const Nanoseconds now = at(20.0);
    ODS_CHECK(t.coverage(now).sourceId == "VER6");

    const auto ver6 = t.plan(at(12.0), at(15.0), now, "VER6");
    ODS_CHECK(ver6.has_value() && ver6->recordingId == "rec-ver6-01" && ver6->sessionId == "ver6");
    ODS_CHECK(t.plan(at(12.0), at(15.0), now, "ver6").has_value());       // sem diferenciar caixa
    ODS_CHECK(!t.plan(at(2.0), at(5.0), now, "VER6").has_value());        // so EPI nesse horario
    const auto epi = t.plan(at(2.0), at(5.0), now, "cam-epi");
    ODS_CHECK(epi.has_value() && epi->recordingId == "rec-epi-01");
    ODS_CHECK(!t.plan(at(12.0), at(15.0), now, "cam-epi").has_value());   // so VER6 nesse horario

    // Sem camera: a passagem que mais cobre (VER6, 3 s contra 2 s do EPI).
    ODS_CHECK(t.plan(at(8.0), at(13.0), now)->recordingId == "rec-ver6-01");
    // session_id do P6 escolhe a passagem exata, cortada no fim dela.
    const auto bySession = t.plan(at(8.0), at(13.0), now, "VER6", "epi");
    ODS_CHECK(bySession.has_value() && bySession->recordingId == "rec-epi-01");
    ODS_CHECK(bySession->endNs == at(10.0) && bySession->truncatedAtEnd);
    // session_id que nao e de replay do P6 nao restringe: vale a camera.
    ODS_CHECK(t.plan(at(12.0), at(15.0), now, "VER6", "sessao-ao-vivo")->recordingId == "rec-ver6-01");
}

} // namespace

int main() {
    test_start_interpolates_and_extrapolates_with_measured_rate();
    test_stale_replay_stops_coverage_and_is_stalled();
    test_pause_freezes_position_and_cut_has_minimum_length();
    test_seek_drops_stale_position_published_with_new_session();
    test_loop_window_uses_the_pass_that_covers_most_and_is_cut_to_it();
    test_stop_ends_the_pass();
    test_state_before_session_marker();
    test_empty_timeline();
    test_history_is_pruned();
    test_plan_filters_by_source_and_session();
    std::cout << "test_p6_timeline: OK\n";
    return 0;
}
