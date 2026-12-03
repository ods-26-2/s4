#pragma once

#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>

namespace ods::s4::application {

inline std::string to_iso8601(std::chrono::system_clock::time_point timestamp) {
    using namespace std::chrono;

    const auto millis = duration_cast<milliseconds>(timestamp.time_since_epoch());
    const std::time_t rawTime = system_clock::to_time_t(timestamp);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &rawTime);
#else
    gmtime_r(&rawTime, &tm);
#endif

    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S");
    out << '.' << std::setw(3) << std::setfill('0') << (millis.count() % 1000) << 'Z';
    return out.str();
}

// O caminho inverso, para os instantes que chegam pelo barramento (started_at
// do S2, at/start_at/end_at dos comandos). Aceita "AAAA-MM-DDTHH:MM:SS",
// fracao de segundo opcional (ate nanossegundos) e fuso "Z" ou "+HH:MM" /
// "-HH:MM". Qualquer outra coisa devolve nullopt: quem chama decide o que
// fazer com um instante ilegivel, em vez de receber um horario inventado.
inline std::optional<std::chrono::system_clock::time_point> from_iso8601(const std::string& text) {
    using namespace std::chrono;

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, consumed = 0;
    if (std::sscanf(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d%n",
                    &year, &month, &day, &hour, &minute, &second, &consumed) != 6 ||
        consumed != 19 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 60) {
        return std::nullopt;
    }

    std::size_t pos = 19;
    long long fractionNs = 0;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        long long scale = 100000000LL;
        const std::size_t digitsStart = pos;
        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
            fractionNs += (text[pos] - '0') * scale;
            scale /= 10;
            ++pos;
        }
        if (pos == digitsStart) {
            return std::nullopt;
        }
    }

    long long offsetSeconds = 0;
    if (pos < text.size() && (text[pos] == 'Z' || text[pos] == 'z') && pos + 1 == text.size()) {
        // UTC
    } else if (pos + 6 == text.size() && (text[pos] == '+' || text[pos] == '-') &&
               text[pos + 3] == ':') {
        int offHour = 0, offMinute = 0;
        if (std::sscanf(text.c_str() + pos + 1, "%2d:%2d", &offHour, &offMinute) != 2) {
            return std::nullopt;
        }
        offsetSeconds = (offHour * 3600LL + offMinute * 60LL) * (text[pos] == '+' ? 1 : -1);
    } else {
        return std::nullopt;
    }

    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
#if defined(_WIN32)
    const std::time_t utc = _mkgmtime(&tm);
#else
    const std::time_t utc = timegm(&tm);
#endif
    if (utc == static_cast<std::time_t>(-1)) {
        return std::nullopt;
    }
    return system_clock::time_point(duration_cast<system_clock::duration>(
        seconds(static_cast<long long>(utc) - offsetSeconds) + nanoseconds(fractionNs)));
}

} // namespace ods::s4::application