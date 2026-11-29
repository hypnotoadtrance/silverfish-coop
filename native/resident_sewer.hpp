#pragma once

#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_resident_sewer
{
    inline constexpr std::string_view area = "/Game/Classes/Maps/Maps_Dungeons/Cistern_P";
    inline constexpr std::string_view authority_action = "native-resident-sewer-authority";
    inline constexpr std::string_view view_action = "native-resident-sewer-view";
    inline constexpr std::string_view settlement_action = "native-resident-sewer-settle";
    // Leave room for the escaped receipt envelope in the 32 KiB action frame.
    inline constexpr std::size_t maximum_body = 14 * 1024;

    void publish_input(const session_observation::Snapshot& connection, std::string_view session,
        std::string_view visit, std::string_view scope, bool (*send)(std::string));
    void clear_guest();
    std::string dispatch(RC::Unreal::UWorld* world, std::span<const std::string_view> fields,
        std::string_view body, bool host);
}
