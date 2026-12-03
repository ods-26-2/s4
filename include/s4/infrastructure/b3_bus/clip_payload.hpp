#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "s4/domain/entities/media_clip.hpp"
#include "s4/infrastructure/b3_bus/envelope.hpp"

namespace ods::s4::infrastructure {

// Payload 6c de um clipe (ods.s4.clip e cada item de clip.query.reply).
//
// Um lugar so para os tres handlers: o que o S4 publica quando o clipe nasce e
// o que responde quando alguem pergunta depois tem de ser o MESMO descritor —
// inclusive o expires_at, que e uma promessa (depois dele o media_uri nao
// resolve) e por isso vem do valor gravado no banco, nunca do relogio de agora.
nlohmann::json clip_payload(const domain::MediaClip& clip);

// "s4://clips/<arquivo>": a referencia que o contrato publica no lugar do
// caminho local do NVMe.
std::string clip_media_uri(const domain::MediaClip& clip);

// O que muda de um caminho de captura para outro no envelope de ods.s4.clip.
struct ClipEventContext {
    std::string sourceId;                     // camera do clipe
    std::string sessionId;                    // normalizado para UUID no envelope
    std::optional<std::string> correlationId; // event_id, ou message_id do comando
    std::optional<std::string> capturedAt;    // padrao: inicio da janela gravada
};

// Envelope completo de ods.s4.clip (perfil EV-SERVICO da 6c). Os tres caminhos
// que concluem um clipe — evento do S2, ods.s4.capture.command e a rota HTTP —
// publicam por aqui, para que o descritor anunciado seja sempre o mesmo,
// inclusive o event_id (null quando a captura nao tem evento).
B3Envelope clip_event_envelope(const domain::MediaClip& clip, const ClipEventContext& context);

} // namespace ods::s4::infrastructure
