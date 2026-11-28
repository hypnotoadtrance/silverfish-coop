#pragma once

#include "title_entry.hpp"

#include <string_view>

namespace RC::Unreal { class UEngine; }

namespace silverfish::native_title_guest_creator
{
    void begin(const native_title_entry::Input& input, std::string_view scope, std::string_view attempt);
    void tick(RC::Unreal::UEngine* engine);
    void retire();
}
