#pragma once

#include <string_view>

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_stock_prop_motion
{
    // Use the admitted ordinary listen-host snapshot on the game thread.
    void observe_ordinary_host(const session_observation::Snapshot& snapshot, std::string_view scope);
    void clear_ordinary_host();
}
