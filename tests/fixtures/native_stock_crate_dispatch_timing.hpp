#pragma once

#include "shared_loot.hpp"

#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>

namespace silverfish::fixture::stock_crate_dispatch_timing
{
    namespace detail
    {
        namespace U = RC::Unreal;
        namespace Hooks = U::Hook;
        using Iteration = Hooks::TCallbackIterationData<void>;
        using Clock = std::chrono::steady_clock;

        enum Edge { pre_head, pre_tail, post_head, post_tail };

        struct Dispatch
        {
            U::FWeakObjectPtr crate, function;
            std::array<U::UObject*, 2> actors{};
            const void* invocation{};
            const void* parameters{};
            std::array<Clock::time_point, 4> edges{};
            Clock::time_point graph_begin{}, graph_end{};
            unsigned next{};
            bool armed{}, invalid{}, prevented{};
        };

        inline thread_local Dispatch dispatch;
        inline constexpr auto owner = STR("SilverfishCoopPrivateProof");
        inline std::array<Hooks::GlobalCallbackId, 2> heads{Hooks::ERROR_ID, Hooks::ERROR_ID};
        inline std::array<Hooks::GlobalCallbackId, 2> tails{Hooks::ERROR_ID, Hooks::ERROR_ID};

        inline void remove(std::array<Hooks::GlobalCallbackId, 2>& callbacks)
        {
            for (auto& callback : callbacks)
            {
                if (callback != Hooks::ERROR_ID) Hooks::UnregisterCallback(callback);
                callback = Hooks::ERROR_ID;
            }
        }

        inline void observe(Edge edge, const Iteration& call, U::UObject* crate, U::UFunction* function, const void* parameters)
        {
            auto& sample = dispatch;
            if (!sample.armed || sample.invalid || sample.next == sample.edges.size() || !crate || !function || !parameters ||
                crate != sample.crate.Get() || function != sample.function.Get())
                return;

            if (edge == pre_head)
            {
                if (sample.invocation || !shared_loot::permits_stock_interaction(
                    crate, sample.actors[0], sample.actors[1], function)) return;
            }
            else if (sample.invocation != &call || sample.parameters != parameters) return;

            // The active stock transaction already verified the two input object
            // fields. Compare their values without resolving the Box after destruction.
            std::array<U::UObject*, 2> actors;
            std::memcpy(actors.data(), parameters, sizeof(actors));
            if (actors != sample.actors && edge == pre_head) return;
            if (actors != sample.actors || edge != sample.next)
            {
                sample.invalid = true;
                return;
            }
            sample.invocation = &call;
            sample.parameters = parameters;
            sample.edges[sample.next++] = Clock::now();
            if (edge == pre_tail) sample.prevented = call.OriginalFunctionCallPrevented();
        }

        inline std::int64_t elapsed(Clock::time_point start, Clock::time_point end)
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
        }
    }

    // UE4SS schedules mutable-priority registrations before read-only callbacks.
    // Register before the feature hooks, using only const callback access.
    inline bool install_heads()
    {
        using namespace detail;
        if (heads[0] != Hooks::ERROR_ID) return heads[1] != Hooks::ERROR_ID;
        const auto options = Hooks::FCallbackOptions{false, false, owner, STR("Observe stock crate dispatch list start")};
        heads[0] = Hooks::RegisterProcessEventPreCallback(
            [](const Iteration& call, auto* self, auto* function, void* parameters) {
                observe(pre_head, call, self, function, parameters);
            }, options);
        heads[1] = Hooks::RegisterProcessEventPostCallback(
            [](const Iteration& call, auto* self, auto* function, void* parameters) {
                observe(post_head, call, self, function, parameters);
            }, options);
        if (heads[0] != Hooks::ERROR_ID && heads[1] != Hooks::ERROR_ID) return true;
        remove(heads);
        return false;
    }

    inline void disarm()
    {
        detail::dispatch = {};
        detail::remove(detail::tails);
    }

    inline void uninstall()
    {
        disarm();
        detail::remove(detail::heads);
    }

    inline void arm(detail::U::UObject* crate, detail::U::UObject* pawn, detail::U::UObject* box,
                    detail::U::UFunction* function)
    {
        using namespace detail;
        if (!crate || !pawn || !box || !function || heads[0] == Hooks::ERROR_ID || heads[1] == Hooks::ERROR_ID)
            return;
        const auto options = Hooks::FCallbackOptions{false, true, owner, STR("Observe stock crate dispatch list end")};
        tails[0] = Hooks::RegisterProcessEventPreCallback(
            [](const Iteration& call, auto* self, auto* method, void* parameters) {
                observe(pre_tail, call, self, method, parameters);
            }, options);
        tails[1] = Hooks::RegisterProcessEventPostCallback(
            [](const Iteration& call, auto* self, auto* method, void* parameters) {
                observe(post_tail, call, self, method, parameters);
            }, options);
        if (tails[0] == Hooks::ERROR_ID || tails[1] == Hooks::ERROR_ID)
        {
            disarm();
            return;
        }
        dispatch.crate = crate;
        dispatch.function = function;
        dispatch.actors = {pawn, box};
        dispatch.armed = true;
    }

    inline void observe_graph_boundary(bool ending)
    {
        using namespace detail;
        if (dispatch.next != post_head || dispatch.invalid || dispatch.prevented) return;
        auto& mark = ending ? dispatch.graph_end : dispatch.graph_begin;
        if (mark == Clock::time_point{}) mark = Clock::now();
    }

    inline std::string result()
    {
        using namespace detail;
        constexpr auto tag = "\tprocess-event-v1\t";
        const auto& sample = dispatch;
        if (!sample.armed) return std::string(tag) + "unavailable";
        if (sample.invalid) return std::string(tag) + "unpaired";
        if (!sample.next) return std::string(tag) + "unobserved";
        if (sample.prevented) return std::string(tag) + "prevented";
        if (sample.next != sample.edges.size()) return std::string(tag) + "unpaired";
        const auto& edges = sample.edges;
        // These are bounded observations. The outer intervals can also contain
        // nested calls. Later read-only registrations may follow the tails.
        const bool split = edges[pre_tail] <= sample.graph_begin && sample.graph_begin <= sample.graph_end &&
            sample.graph_end <= edges[post_head];
        auto row = std::format("{}{}\t{}\t{}\t{}", tag, split ? "split" : "outer",
            elapsed(edges[pre_head], edges[pre_tail]), elapsed(edges[pre_tail], edges[post_head]),
            elapsed(edges[post_head], edges[post_tail]));
        if (split)
            row += std::format("\t{}\t{}\t{}", elapsed(edges[pre_tail], sample.graph_begin),
                elapsed(sample.graph_begin, sample.graph_end), elapsed(sample.graph_end, edges[post_head]));
        return row;
    }
}
