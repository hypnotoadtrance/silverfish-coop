#pragma once

#include <cstdint>
#include <optional>

namespace RC::LuaMadeSimple
{
    class Lua;
}
namespace RC::Unreal { class UObject; }

namespace silverfish
{
    struct StockVitals
    {
        double health{}, regen{}, food{}, stim{}, rads{};
        std::int32_t fatigue{}, intox{}, sickness{};
    };

    // Read the stock Save only if it is still the supplied pawn's exact save.
    std::optional<StockVitals> read_stock_vitals(RC::Unreal::UObject* pawn, RC::Unreal::UObject* expected_save);
    void register_native_save_copy_lua(RC::LuaMadeSimple::Lua& lua);
}
