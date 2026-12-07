#include "s4/infrastructure/b3_bus/handlers/p6_timeline_handler.hpp"

#include <chrono>
#include <iostream>
#include <optional>

#include <nlohmann/json.hpp>

#include "s4/application/dtos/iso_time_utils.hpp"

namespace ods::s4::infrastructure {

namespace {

using domain::Nanoseconds;

Nanoseconds to_ns(std::chrono::system_clock::time_point at) {
    return static_cast<Nanoseconds>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count());
}

std::optional<Nanoseconds> iso_ns(const std::string& text) {
    if (text.empty()) {
        return std::nullopt;
    }
    const auto parsed = application::from_iso8601(text);
    if (!parsed) {
        return std::nullopt;
    }
    return to_ns(*parsed);
}

// captured_at do envelope; senao published_at; senao a chegada no S4.
Nanoseconds message_instant(const B3Envelope& envelope) {
    if (envelope.capturedAt) {
        if (const auto captured = iso_ns(*envelope.capturedAt)) {
            return *captured;
        }
    }
    if (const auto published = iso_ns(envelope.publishedAt)) {
        return *published;
    }
    return to_ns(std::chrono::system_clock::now());
}

std::string string_field(const nlohmann::json& payload, const char* key) {
    if (payload.is_object() && payload.contains(key) && payload[key].is_string()) {
        return payload[key].get<std::string>();
    }
    return {};
}

std::string session_of(const B3Envelope& envelope) {
    if (envelope.sessionId && !envelope.sessionId->empty()) {
        return *envelope.sessionId;
    }
    return string_field(envelope.payload, "session_id");
}

} // namespace

P6TimelineHandler::P6TimelineHandler(std::shared_ptr<P6ReplayTimeline> timeline)
    : m_timeline(std::move(timeline)), m_log(std::make_shared<LogState>()) {}

void P6TimelineHandler::operator()(const std::string& topic, const B3Envelope& envelope) {
    (void)topic;
    if (!m_timeline || envelope.producer != "P6") {
        return;
    }
    try {
        const auto& p = envelope.payload;
        const std::string sessionId = session_of(envelope);
        if (sessionId.empty()) {
            return;
        }

        if (envelope.schema == "ods.session.started") {
            if (string_field(p, "mode") != "REPLAY") {
                return;
            }
            std::string sourceId = envelope.sourceId.value_or("");
            if (p.contains("sources") && p["sources"].is_array() && !p["sources"].empty() &&
                p["sources"][0].is_string()) {
                sourceId = p["sources"][0].get<std::string>();
            }
            const std::string reason = string_field(p, "reason");
            const std::string recordingId = string_field(p, "recording_id");
            // started_at do payload e o inicio da passagem; sem ele, o envelope.
            Nanoseconds startedAt = message_instant(envelope);
            if (const auto started = iso_ns(string_field(p, "started_at"))) {
                startedAt = *started;
            }
            m_timeline->onSessionStarted(sessionId, recordingId, sourceId, reason, startedAt);
            std::cerr << "[S4/P6] replay session " << sessionId << " (" << reason << ") of "
                      << recordingId << " from " << sourceId << std::endl;
            return;
        }

        if (envelope.schema != "ods.p6.replay.state") {
            return;
        }
        const std::string state = string_field(p, "state");
        const std::string recordingId = string_field(p, "recording_id");
        const std::int64_t positionMs = p.value("position_ms", static_cast<std::int64_t>(0));
        const std::int64_t durationMs = p.value("duration_ms", static_cast<std::int64_t>(0));
        const double speed = p.value("speed_factor", 1.0);
        m_timeline->onState(sessionId, recordingId, envelope.sourceId.value_or(""), state,
                            positionMs, durationMs, speed, message_instant(envelope));

        const std::string key = sessionId + "|" + state + "|" + std::to_string(speed);
        std::lock_guard<std::mutex> lock(m_log->mutex);
        if (key != m_log->lastKey) {
            m_log->lastKey = key;
            std::cerr << "[S4/P6] replay " << recordingId << " " << state << " at "
                      << positionMs << " ms (speed " << speed << ", session " << sessionId << ")"
                      << std::endl;
        }
    } catch (const std::exception& error) {
        std::cerr << "[S4/P6] ignored malformed P6 message (" << envelope.schema << "): "
                  << error.what() << std::endl;
    }
}

} // namespace ods::s4::infrastructure
