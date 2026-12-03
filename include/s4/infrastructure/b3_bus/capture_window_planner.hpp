#pragma once

#include <chrono>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "s4/application/services/capture_buffer_reader.hpp"
#include "s4/domain/value_objects/capture_window.hpp"

namespace ods::s4::infrastructure {

using WallClock = std::chrono::system_clock::time_point;

// A janela de captura de um evento do S2 ou de um comando, decidida ANTES da
// extracao e sem esperar nada. E aqui (e so aqui, nos handlers do barramento)
// que o instante pedido — started_at, at, start_at/end_at — vira capture_ts.
struct PlannedWindow {
    domain::CaptureWindow window;
    // A fonte parou (o replay de teste da nuvem) e o instante pedido nao
    // existe no buffer: a janela foi ancorada no quadro mais recente, o unico
    // video disponivel. Quem chama registra isso no log.
    bool anchoredAtNewestFrame{false};
};

// [instante - pre, instante + post]. Sem instante, usa o quadro mais recente
// (o comportamento anterior a esta correcao).
//
// Lanca domain::WindowNotInBufferError (OUT_OF_BUFFER) na hora quando o buffer
// esta vazio ou a janela ja foi expulsa — com a fonte viva. Com a fonte
// parada, ancora no quadro mais recente em vez de recusar.
PlannedWindow plan_window_around(
    const application::ICaptureBufferReader& buffer,
    std::optional<WallClock> instant,
    double preSeconds,
    double postSeconds
);

// Janela explicita [inicio, fim] (start_at/end_at de um comando CLIP). Mesmas
// regras de recusa e de fonte parada. Lanca domain::InvalidTimeWindowError se
// o fim nao vier depois do inicio.
PlannedWindow plan_window_between(
    const application::ICaptureBufferReader& buffer,
    WallClock start,
    WallClock end
);

// payload[key] como instante ISO-8601; nullopt se ausente, nulo ou ilegivel.
std::optional<WallClock> instant_field(const nlohmann::json& payload, const char* key);

// Segundos entre um published_at ISO-8601 e agora (para o log de diagnostico);
// nullopt se o texto for ilegivel.
std::optional<double> seconds_since(const std::string& isoTimestamp);

} // namespace ods::s4::infrastructure
