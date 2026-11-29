#pragma once

#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace silverfish::stock_recoil
{
    using Axes = std::array<double, 3>;

    inline bool valid(const Axes& location, const Axes& rotation, double recovery)
    {
        const auto bounded = [](const Axes& axes, double limit) {
            return std::ranges::all_of(axes, [limit](double value) {
                return std::isfinite(value) && std::abs(value) <= limit;
            });
        };
        return bounded(location, 30.) && bounded(rotation, 45.) &&
            std::isfinite(recovery) && recovery >= .02 && recovery <= 1.5;
    }

    inline std::optional<Axes> compose(const Axes& first, const Axes& second)
    {
        namespace reflect = weather_reflection;
        constexpr auto rotator = STR("/Script/CoreUObject.Rotator");
        auto* library = reflect::find(STR("/Script/Engine.Default__KismetMathLibrary"));
        reflect::Call call{library, STR("/Script/Engine.KismetMathLibrary:ComposeRotators"), 3, 3 * sizeof(Axes), true};
        if (!call.structure(STR("A"), 0, sizeof(Axes), rotator) ||
            !call.structure(STR("B"), sizeof(Axes), sizeof(Axes), rotator)) return {};
        auto* result = call.param<RC::Unreal::FStructProperty>(STR("ReturnValue"), 2 * sizeof(Axes), sizeof(Axes), true);
        if (!result || result->GetStruct().Get() != reflect::find<RC::Unreal::UScriptStruct>(rotator)) return {};
        call.copy_at(0, first);
        call.copy_at(sizeof(Axes), second);
        call.invoke(library);
        return *result->ContainerPtrToValuePtr<Axes>(call.data.data());
    }
}
