#pragma once

#include "save_scope.hpp"

namespace silverfish::native_stock_creator_fixture
{
    native_save_scope::TitleResult run(RC::Unreal::UWorld* world, std::string_view scope, std::string_view action);
    native_save_scope::TitleResult run_guest(RC::Unreal::UWorld* world, std::string_view scope, std::string_view action,
                                            std::string_view value = {});
}
