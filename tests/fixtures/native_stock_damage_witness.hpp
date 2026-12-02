#pragma once

#include "npc_barter.hpp"

#include <Unreal/FFrame.hpp>
#include <Unreal/Hooks.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace silverfish::fixture::stock_damage
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    using Iteration = H::TCallbackIterationData<void>;

    struct Hit
    {
        std::string method, source;
        double before{}, after{};
    };

    struct Seat
    {
        U::FWeakObjectPtr pawn, save;
        U::FDoubleProperty* health{};
        std::vector<Hit> hits;
        const void* pending{};
        Hit entering;

        std::optional<double> current_health() const
        {
            auto* profile = save.Get();
            if (!pawn.Get() || !profile || npc_barter::child(pawn.Get(), STR("Save")) != profile) return {};
            const auto value = health->GetPropertyValueInContainer(profile);
            return std::isfinite(value) ? std::optional{value} : std::nullopt;
        }
    };

    inline std::array<Seat, 2> seats;
    inline std::array<U::FWeakObjectPtr, 3> methods;

    inline Seat* find_seat(U::UObject* pawn)
    {
        for (auto& seat : seats)
            if (pawn && pawn == seat.pawn.Get()) return &seat;
        return nullptr;
    }

    inline void enter(const Iteration& call, U::UObject* pawn, U::UFunction* method, void* args, const void* id)
    {
        if (!U::IsInGameThreadRaw() || !method || !args || call.OriginalFunctionCallPrevented()) return;
        auto* seat = find_seat(pawn);
        if (!seat || seat->pending || seat->hits.size() >= 24) return;
        const auto qualified = std::ranges::find_if(methods, [method](const auto& known) { return known.Get() == method; });
        if (qualified == methods.end()) return;
        const auto before = seat->current_health();
        if (!before) return;
        auto* instigator = npc_barter::property<U::FObjectProperty>(
            method, qualified == methods.begin() + 1 ? STR("Instagator") : STR("Instigator"));
        auto* source = instigator && instigator->HasAnyPropertyFlags(U::CPF_Parm) &&
            !instigator->HasAnyPropertyFlags(U::CPF_ReturnParm | U::CPF_OutParm)
            ? instigator->GetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args)) : nullptr;
        seat->entering = {RC::to_utf8_string(method->GetName()),
            npc_barter::live(source) ? RC::to_utf8_string(source->GetPathName()) : "-", *before, *before};
        seat->pending = id;
    }

    inline void leave(const Iteration& call, U::UObject* pawn, const void* id)
    {
        if (!U::IsInGameThreadRaw()) return;
        auto* seat = find_seat(pawn);
        if (!seat || seat->pending != id) return;
        seat->pending = nullptr;
        const auto after = seat->current_health();
        if (call.OriginalFunctionCallPrevented() || !after || *after >= seat->entering.before) return;
        seat->entering.after = *after;
        seat->hits.push_back(std::move(seat->entering));
    }

    inline bool start(U::UObject* first, U::UObject* second = nullptr)
    {
        const auto bind = [](U::UObject* pawn) -> Seat {
            auto* save = npc_barter::child(pawn, STR("Save"));
            auto* health = npc_barter::property<U::FDoubleProperty>(save, STR("PlayerHealth"));
            return health ? Seat{pawn, save, health} : Seat{};
        };
        auto owner = bind(first);
        auto peer = bind(second);
        if (!owner.health || (second && !peer.health)) return false;
        static const std::array callbacks{
            H::RegisterProcessEventPreCallback(
                [](const Iteration& call, U::UObject* pawn, U::UFunction* method, void* args) {
                    enter(call, pawn, method, args, &call);
                }, {false, false, STR("SilverfishPrivateStockDamage"), STR("Read incoming reflected damage")}),
            H::RegisterProcessEventPostCallback(
                [](const Iteration& call, U::UObject* pawn, U::UFunction*, void*) { leave(call, pawn, &call); },
                {false, false, STR("SilverfishPrivateStockDamage"), STR("Read reflected damage result")}),
            H::RegisterProcessLocalScriptFunctionPreCallback(
                [](const Iteration& call, U::UObject* pawn, U::FFrame& frame, void*) {
                    enter(call, pawn, frame.Node(), frame.Locals(), &frame);
                }, {false, false, STR("SilverfishPrivateStockDamage"), STR("Read incoming Blueprint damage")}),
            H::RegisterProcessLocalScriptFunctionPostCallback(
                [](const Iteration& call, U::UObject* pawn, U::FFrame& frame, void*) { leave(call, pawn, &frame); },
                {false, false, STR("SilverfishPrivateStockDamage"), STR("Read Blueprint damage result")}),
        };
        if (std::ranges::find(callbacks, H::ERROR_ID) != callbacks.end()) return false;
        const auto resolve = [first](const U::TCHAR* name) {
            return first->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find});
        };
        methods = {resolve(STR("DealDamage")), resolve(STR("Deal_DirectDamage")), resolve(STR("RadDamage"))};
        if (!methods[0].Get() || !methods[1].Get()) return false;
        seats = {std::move(owner), std::move(peer)};
        return true;
    }

    inline std::string describe(const Seat& seat)
    {
        std::string text;
        for (const auto& hit : seat.hits)
        {
            if (!text.empty()) text.append(";");
            text.append(std::format("{}|{}|{:.8f}|{:.8f}", hit.method, hit.source, hit.before, hit.after));
        }
        return text.empty() ? "-" : text;
    }
}
