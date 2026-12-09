#pragma once

#include <chrono>
#include <string>

#include "s4/application/dtos/extracted_segment.hpp"
#include "s4/domain/entities/ring_buffer.hpp"
#include "s4/domain/value_objects/capture_window.hpp"

namespace ods::s4::application {

// De QUAL fonte o trecho tem que sair. Vazio = qualquer uma.
//
// Importa quando o buffer cobre varias fontes ao longo do tempo: no modo
// --p6-http-url o P6 toca cenarios de equipes diferentes (rec-epi-01, o do
// VER6...), e um evento do VER6 nao pode virar um recorte do cenario que por
// acaso estava tocando naquela hora. Fontes de uma camera so (o ring buffer)
// ignoram o seletor.
struct CaptureSelector {
    std::string sourceId;    // source_id do evento/comando
    std::string sessionId;   // session_id do evento/comando, quando veio
    std::string requestTag;  // so para o log: clip_id/event_id do pedido
};

// Porta de leitura do ring buffer NO RELOGIO DE CAPTURA.
//
// Por que uma porta alem de domain::IMediaBufferReader?
//
// IMediaBufferReader e o contrato do S4.2 em tempo de PAREDE (system_clock):
// ele existe desde o comeco, e a API REST ja o consome. Ele nao serve para o
// fluxo deterministico porque o relogio de parede nao e a base do buffer.
//
// Quando um evento chega, o operador nao consegue saber qual o capture_ts que
// o buffer vai registrar daqui a dois segundos — e o que importa e o instante
// do evento EM TERMOS DE CAPTURA. Esta porta responde a janela em torno de um
// capture_ts e, diferentemente de readWindow(), ESPERA o fim da janela: o
// trecho posterior ao evento ainda esta sendo capturado no instante do disparo.
//
// A porta vive em application (e nao em domain) porque o tipo de retorno,
// ExtractedSegment, tambem e um DTO de application. A inversao continua
// correta: quem implementa (RingBufferRAMFacade) depende do contrato, nunca o
// contrario.
class ICaptureBufferReader {
public:
    virtual ~ICaptureBufferReader() = default;

    // Trecho que cobre [window.startNs, window.endNs] no relogio de captura.
    //
    // waitTimeoutSeconds > 0 bloqueia ate a janela ser alcancada (ou o
    // timeout): e o que permite a API responder 201 com o pos-evento dentro
    // do clipe. Com timeout esgotado devolve o que existe e marca
    // isTruncatedAtEnd, em vez de falhar.
    [[nodiscard]] virtual ExtractedSegment extractCaptureWindow(
        const domain::CaptureWindow& window,
        double waitTimeoutSeconds
    ) = 0;

    // Estado do buffer, usado pela API para expor a faixa de capture_ts
    // realmente disponivel — sem isso o cliente nao tem como alinhar uma
    // janela e so pode chutar.
    [[nodiscard]] virtual domain::BufferStats bufferStats() const = 0;

    // Instante de captura mais recente. Permite que a API trate "agora" sem
    // o cliente precisar consultar /buffer/stats antes de todo evento.
    [[nodiscard]] virtual domain::Nanoseconds newestCaptureTsNs() const = 0;

    // Conversao de volta para o relogio de parede, so para montar o descritor
    // do clipe (que e em ISO-8601 de parede). Fica na porta de proposito: a
    // traducao entre os dois relogios acontece em UM lugar do componente
    // (CaptureClockBridge) e nao se espalha pelos casos de uso.
    [[nodiscard]] virtual std::chrono::system_clock::time_point toWallClock(
        domain::Nanoseconds captureTsNs
    ) const = 0;

    // O caminho inverso: o instante de um evento do S2 (started_at) ou de um
    // comando (at, start_at, end_at) chega em relogio de parede e precisa
    // virar capture_ts para a janela cair no instante certo. A traducao do
    // componente e linear (uma ancora + soma), entao o padrao inverte
    // toWallClock em torno do quadro mais recente; o buffer real sobrescreve
    // com a propria ancora.
    [[nodiscard]] virtual domain::Nanoseconds toCaptureTsNs(
        std::chrono::system_clock::time_point wallClock
    ) const {
        const domain::Nanoseconds newest = newestCaptureTsNs();
        return newest + static_cast<domain::Nanoseconds>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                wallClock - toWallClock(newest)).count());
    }

    // A fonte parou de entregar quadros (replay que terminou, camera caida)?
    // Nesse caso o pos-evento nunca vai chegar: quem extrai nao deve esperar
    // por ele, e o instante pedido pode nem existir no buffer.
    [[nodiscard]] virtual bool sourceStalled() const { return false; }

    // Como extractCaptureWindow, mas restrito a fonte/sessao do pedido. Quem
    // so tem uma fonte (o ring buffer) ignora o seletor.
    [[nodiscard]] virtual ExtractedSegment extractCaptureWindowFor(
        const domain::CaptureWindow& window,
        double waitTimeoutSeconds,
        const CaptureSelector& selector
    ) {
        (void)selector;
        return extractCaptureWindow(window, waitTimeoutSeconds);
    }

    // Camera da fonte que esta tocando agora, para rotular o clipe de um
    // pedido que nao disse a camera. Vazio = a fonte nao sabe (vale --camera).
    [[nodiscard]] virtual std::string activeSourceId() const { return {}; }

    // Com a fonte parada e um pedido fora do que o buffer tem, vale usar os
    // quadros mais recentes? No ring buffer sim (o replay que acabou ainda e
    // o video daquela camera). No P6 nao: replay parado e cenario trocado sao
    // normais, e o ultimo trecho tocado pode ser de outra equipe e de minutos
    // antes -- melhor OUT_OF_BUFFER que um clipe do instante errado.
    [[nodiscard]] virtual bool anchorsStalledRequestsAtNewest() const { return true; }
};

} // namespace ods::s4::application
