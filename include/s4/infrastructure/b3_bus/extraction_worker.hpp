#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace ods::s4::infrastructure {

// Executa as extracoes de clipe FORA da thread do consumidor Kafka.
//
// Antes, o mesmo consumidor que le ods.s4.clip.query esperava a janela
// pos-evento de cada ods.s2.event (ate 20 s) e de cada capture.command (ate
// 10 s): numa rajada de eventos as consultas ficavam minutos na fila e
// expiravam do lado de quem perguntou. Agora os handlers so validam,
// respondem o que da para responder na hora e enfileiram a extracao aqui.
//
// Uma thread so, de proposito: as extracoes saem na ordem em que os pedidos
// chegaram, a deduplicacao por event_id (S2) continua valendo sem corrida, e
// a janela de cada evento ja esta no buffer quando a vez dela chega.
//
// O offset do Kafka e confirmado quando o pedido entra na fila. Um S4 que
// cai com pedidos pendentes perde esses pedidos — como perderia o proprio
// buffer de RAM, onde estava o video deles.
class ExtractionWorker {
public:
    using Job = std::function<void()>;

    explicit ExtractionWorker(std::size_t maxPending = 256);
    ~ExtractionWorker();

    ExtractionWorker(const ExtractionWorker&) = delete;
    ExtractionWorker& operator=(const ExtractionWorker&) = delete;

    // Enfileira. Devolve false (e nao enfileira) com a fila cheia ou depois
    // de stop(): quem chama decide como avisar.
    [[nodiscard]] bool submit(Job job);

    // Para de aceitar, termina a extracao em curso e descarta as pendentes.
    // Idempotente.
    void stop();

    // Bloqueia ate a fila esvaziar e nenhuma extracao estar rodando (testes).
    void waitIdle();

    [[nodiscard]] std::size_t pending() const;

private:
    void run();

    mutable std::mutex m_mutex;
    std::condition_variable m_hasWork;
    std::condition_variable m_idle;
    std::deque<Job> m_jobs;
    std::size_t m_maxPending;
    bool m_stopping{false};
    bool m_busy{false};
    std::thread m_thread;
};

} // namespace ods::s4::infrastructure
