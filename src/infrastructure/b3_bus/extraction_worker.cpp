#include "s4/infrastructure/b3_bus/extraction_worker.hpp"

#include <exception>
#include <iostream>
#include <utility>

namespace ods::s4::infrastructure {

ExtractionWorker::ExtractionWorker(std::size_t maxPending)
    : m_maxPending(maxPending == 0 ? 1 : maxPending),
      m_thread([this] { run(); }) {}

ExtractionWorker::~ExtractionWorker() {
    stop();
}

bool ExtractionWorker::submit(Job job) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping || m_jobs.size() >= m_maxPending) {
            return false;
        }
        m_jobs.push_back(std::move(job));
    }
    m_hasWork.notify_one();
    return true;
}

void ExtractionWorker::stop() {
    std::size_t dropped = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            return;
        }
        m_stopping = true;
        dropped = m_jobs.size();
        m_jobs.clear();
    }
    m_hasWork.notify_all();
    m_idle.notify_all();
    if (m_thread.joinable()) {
        m_thread.join();
    }
    if (dropped > 0) {
        std::cerr << "[S4] extraction worker stopped; " << dropped
                  << " pending capture(s) dropped" << std::endl;
    }
}

void ExtractionWorker::waitIdle() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_idle.wait(lock, [this] { return m_stopping || (m_jobs.empty() && !m_busy); });
}

std::size_t ExtractionWorker::pending() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_jobs.size();
}

void ExtractionWorker::run() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_hasWork.wait(lock, [this] { return m_stopping || !m_jobs.empty(); });
            if (m_stopping) {
                return;
            }
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
            m_busy = true;
        }
        try {
            job();
        } catch (const std::exception& error) {
            // Os handlers ja tratam os erros que conhecem; isto e a rede de
            // seguranca para a thread nao morrer com a fila cheia de pedidos.
            std::cerr << "[S4] capture failed: " << error.what() << std::endl;
        } catch (...) {
            std::cerr << "[S4] capture failed with an unknown error" << std::endl;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_busy = false;
        }
        m_idle.notify_all();
    }
}

} // namespace ods::s4::infrastructure
