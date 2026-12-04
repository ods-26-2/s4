#include "tests/ods_check.hpp"

#include <string>

#include "s4/infrastructure/gstreamer/appsink_frame_source.hpp"

using namespace ods::s4;

namespace {

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

} // namespace

int main() {
    const auto fast = infrastructure::GStreamerAppsinkFrameSource::fileReplayH264Pipeline(
        "/tmp/a.mp4"
    );
    ODS_CHECK(contains(fast, "filesrc location=\"/tmp/a.mp4\""));
    ODS_CHECK(contains(fast, "qtdemux"));
    ODS_CHECK(contains(fast, "h264parse"));
    ODS_CHECK(contains(fast, "appsink name=ods_sink"));
    ODS_CHECK(contains(fast, "sync=false"));

    const auto realtime = infrastructure::GStreamerAppsinkFrameSource::fileReplayH264Pipeline(
        "/tmp/a.mp4",
        true
    );
    ODS_CHECK(contains(realtime, "sync=true"));
    ODS_CHECK(!contains(realtime, "sync=false"));

    const auto spaced = infrastructure::GStreamerAppsinkFrameSource::fileReplayH264Pipeline(
        "/tmp/a b.mp4"
    );
    ODS_CHECK(contains(spaced, "location=\"/tmp/a b.mp4\""));

    return 0;
}
