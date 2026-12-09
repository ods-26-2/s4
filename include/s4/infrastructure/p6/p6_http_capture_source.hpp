#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "s4/application/services/capture_buffer_reader.hpp"
#include "s4/application/services/media_muxer.hpp"
#include "s4/domain/services/clock.hpp"
#include "s4/domain/services/media_buffer_reader.hpp"
#include "s4/infrastructure/p6/p6_recording_client.hpp"
#include "s4/infrastructure/p6/p6_replay_timeline.hpp"

namespace ods::s4::infrastructure {

// P6 como entrada do S4 (modo --p6-http-url).
//
// Ocupa o lugar do ring buffer: os handlers (ods.s4.capture.command,
// ods.s2.event), a API HTTP e o caso de uso ExtractClip so conhecem a porta
// ICaptureBufferReader, entao nada alem do main muda de modo.
//
//   relogio de captura = relogio de parede (ns desde a epoch Unix)
//   "o que o buffer cobre" = o que a linha do tempo do replay do P6 sabe mapear
//   extrair uma janela = mapear para recording_id + [start_ms, end_ms] e pedir
//                        o recorte a API HTTP do P6
//
// O recorte volta como MP4 pronto (ExtractedSegment::container): nao passa
// pelo muxer do S4, so pelo hash e pelo repositorio, como qualquer clipe.
class P6HttpCaptureSource : public application::ICaptureBufferReader,
                            public domain::IMediaBufferReader {
public:
    P6HttpCaptureSource(std::shared_ptr<P6ReplayTimeline> timeline,
                        std::shared_ptr<IP6RecordingClient> client,
                        std::shared_ptr<domain::IClock> clock = nullptr);

    // --- ICaptureBufferReader ------------------------------------------------
    [[nodiscard]] application::ExtractedSegment extractCaptureWindow(
        const domain::CaptureWindow& window,
        double waitTimeoutSeconds
    ) override;
    [[nodiscard]] domain::BufferStats bufferStats() const override;
    [[nodiscard]] domain::Nanoseconds newestCaptureTsNs() const override;
    [[nodiscard]] std::chrono::system_clock::time_point toWallClock(
        domain::Nanoseconds captureTsNs) const override;
    [[nodiscard]] domain::Nanoseconds toCaptureTsNs(
        std::chrono::system_clock::time_point wallClock) const override;
    [[nodiscard]] bool sourceStalled() const override;
    // Restringe o recorte a camera/sessao do pedido: o evento do VER6 so sai
    // de um replay do VER6.
    [[nodiscard]] application::ExtractedSegment extractCaptureWindowFor(
        const domain::CaptureWindow& window,
        double waitTimeoutSeconds,
        const application::CaptureSelector& selector
    ) override;
    [[nodiscard]] std::string activeSourceId() const override;
    // Replay parado nao vira "ultimo trecho tocado": ver a porta.
    [[nodiscard]] bool anchorsStalledRequestsAtNewest() const override { return false; }

    // --- IMediaBufferReader (caminho legado start_ms/end_ms do POST) ---------
    // Nao existe quadro solto no modo P6: o caminho legado recebe a recusa.
    [[nodiscard]] std::vector<std::vector<std::uint8_t>> readWindow(
        TimePoint start, TimePoint end) const override;

    [[nodiscard]] const std::shared_ptr<P6ReplayTimeline>& timeline() const { return m_timeline; }

    // Mesmo limite do ring buffer (--max-post): janela que termina mais que
    // isto alem do momento mais recente do replay e recusada na hora
    // (OUT_OF_BUFFER), em vez de prender o pedido esperando.
    void setMaxPostSeconds(double seconds) { m_maxPostSeconds = seconds; }

private:
    [[nodiscard]] domain::Nanoseconds nowNs() const;

    std::shared_ptr<P6ReplayTimeline> m_timeline;
    std::shared_ptr<IP6RecordingClient> m_client;
    std::shared_ptr<domain::IClock> m_clock;
    double m_maxPostSeconds{10.0};
};

// Muxer do modo P6: o recorte ja chega em MP4, entao so repassa os bytes.
// Recusa segmento sem container, em vez de inventar um arquivo.
class P6ContainerMuxer : public application::IMediaMuxer {
public:
    [[nodiscard]] std::vector<std::uint8_t> mux(const application::ExtractedSegment& segment) override;
    [[nodiscard]] const char* containerName() const override { return "mp4"; }
};

} // namespace ods::s4::infrastructure
