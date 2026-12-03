#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace silverfish::native_host_resume { struct OrdinaryObservation; }

namespace silverfish::native_dream_travel
{
    struct Route
    {
        std::string destination, tarot, return_map, return_bed;
    };

    struct Effects
    {
        std::string_view status;
        int before{}, after{};
        int presentation_ms{};
    };

    bool is_dream_map(std::string_view map);
    bool prepare_duration(const native_host_resume::OrdinaryObservation&, std::string_view kind);
    std::optional<Route> inspect(const native_host_resume::OrdinaryObservation&, std::string_view kind,
        std::string_view& diagnostic);
    Effects apply(const native_host_resume::OrdinaryObservation&, std::string_view operation,
        std::string_view kind, std::string_view destination, std::string_view tarot, bool present);
}
