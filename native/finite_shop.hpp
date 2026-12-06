#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class UObject;
    class UFunction;
    class UWorld;
}

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::finite_shop
{
    enum class Operation { list, quote_sale, sell, buy, buy_quantity };

    struct Request
    {
        Operation operation{};
        std::string_view pawn, merchant, guid;
        int quantity{}, price{}, wallet{};
        std::uint64_t screen{};
    };

    struct Result
    {
        bool accepted{};
        std::string message, rows;
    };

    // The worker authenticates the character against the current merchant visit before calling.
    Result transact_stock(const session_observation::Snapshot& host, const Request& request);
    std::string stock_revision_rows(const session_observation::Snapshot& host);
    bool supports_stock_counter(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor);
    // The caller must verify ownership of the stock ShopScreen before adopting it.
    bool supports_mounted_shop(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void observe_stock_save(RC::Unreal::UObject* shop, RC::Unreal::UFunction* action);
}
