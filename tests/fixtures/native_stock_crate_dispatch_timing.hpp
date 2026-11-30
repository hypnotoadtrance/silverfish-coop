#pragma once

#include "shared_loot.hpp"

#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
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
        enum ScriptSource { local_script, internal_script, script_source_count };

        struct ScriptPre
        {
            const U::FFrame* frame{};
            const Iteration* invocation{};
            const void* locals{};
            Clock::time_point head{}, tail{};
            bool unpaired{}, prevented{};
        };

        struct Dispatch
        {
            U::FWeakObjectPtr crate, function, graph;
            U::FIntProperty* entry{};
            std::array<U::UObject*, 2> actors{};
            const void* invocation{};
            const void* parameters{};
            std::array<Clock::time_point, 4> edges{};
            // Wrapper, then graph entry. Each can cross either UE4SS script detour.
            std::array<ScriptPre, 2 * script_source_count> script_pre{};
            Clock::time_point graph_begin{}, graph_end{};
            unsigned next{};
            bool armed{}, invalid{}, prevented{};
        };

        inline thread_local Dispatch dispatch;
        inline constexpr auto owner = STR("SilverfishCoopPrivateProof");
        inline std::array<Hooks::GlobalCallbackId, 2> heads{Hooks::ERROR_ID, Hooks::ERROR_ID};
        inline std::array<Hooks::GlobalCallbackId, script_source_count> script_heads{Hooks::ERROR_ID, Hooks::ERROR_ID};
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

        inline void observe_script(bool tail, unsigned source, const Iteration& call, U::UObject* self, U::FFrame& frame)
        {
            auto& sample = dispatch;
            if (!sample.armed || sample.next != post_head || sample.invalid || sample.prevented ||
                !self || self != sample.crate.Get() || frame.Object() != self)
                return;
            const auto* node = frame.Node();
            const auto* locals = frame.Locals();
            if (!node || !locals) return;
            const bool graph = node == sample.graph.Get();
            if (graph)
            {
                if (!sample.entry || reinterpret_cast<std::uintptr_t>(locals) % alignof(std::int32_t) != 0 ||
                    sample.entry->GetPropertyValueInContainer(locals) != 886)
                    return;
            }
            else
            {
                if (node != sample.function.Get()) return;
                // The paired ProcessEvent already qualified the exact stock input schema.
                std::array<U::UObject*, 2> actors;
                std::memcpy(actors.data(), locals, sizeof(actors));
                if (actors != sample.actors) return;
            }

            auto& edges = sample.script_pre[(graph ? script_source_count : 0) + source];
            if (edges.unpaired) return;
            if (!tail && !edges.frame)
            {
                edges.frame = &frame;
                edges.invocation = &call;
                edges.locals = locals;
                edges.head = Clock::now();
            }
            else if (tail && edges.tail == Clock::time_point{} && edges.frame == &frame &&
                     edges.invocation == &call && edges.locals == locals)
            {
                edges.tail = Clock::now();
                edges.prevented = call.OriginalFunctionCallPrevented();
            }
            else edges.unpaired = true;
        }

        inline void append_script_spans(std::string& row, const Dispatch& sample)
        {
            row += "\tvm-pre-v1";
            const auto start = sample.edges[pre_tail];
            const auto end = sample.edges[post_head];
            for (auto index = 0u; index < sample.script_pre.size(); ++index)
            {
                const auto& section = sample.script_pre[index];
                if (script_heads[index % script_source_count] == Hooks::ERROR_ID ||
                    (index >= script_source_count && !sample.entry))
                    row += "\tunavailable\t0\t0";
                else if (section.unpaired || (section.frame &&
                         !(start <= section.head && section.head <= section.tail && section.tail <= end)))
                    row += "\tunpaired\t0\t0";
                else if (section.prevented)
                    row += "\tprevented\t0\t0";
                else if (!section.frame)
                    row += "\tunobserved\t0\t0";
                else
                    row += std::format("\tobserved\t{}\t{}", elapsed(start, section.head), elapsed(start, section.tail));
            }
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
        if (heads[0] == Hooks::ERROR_ID || heads[1] == Hooks::ERROR_ID)
        {
            remove(heads);
            return false;
        }
        script_heads[local_script] = Hooks::RegisterProcessLocalScriptFunctionPreCallback(
            [](const Iteration& call, auto* self, U::FFrame& frame, void*) {
                observe_script(false, local_script, call, self, frame);
            }, options);
        script_heads[internal_script] = Hooks::RegisterProcessInternalPreCallback(
            [](const Iteration& call, auto* self, U::FFrame& frame, void*) {
                observe_script(false, internal_script, call, self, frame);
            }, options);
        return true;
    }

    inline void disarm()
    {
        detail::dispatch = {};
        detail::remove(detail::tails);
    }

    inline void uninstall()
    {
        disarm();
        detail::remove(detail::script_heads);
        detail::remove(detail::heads);
    }

    inline void arm(detail::U::UObject* crate, detail::U::UObject* pawn, detail::U::UObject* box,
                    detail::U::UFunction* function, detail::U::UFunction* graph)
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
        if (graph && graph->GetNumParms() == 1 && graph->GetParmsSize() == sizeof(std::int32_t))
        {
            auto* entry = U::CastField<U::FIntProperty>(graph->GetPropertyByNameInChain(STR("EntryPoint")));
            if (entry && entry->GetArrayDim() == 1 && entry->GetOffset_Internal() == 0 &&
                entry->HasAnyPropertyFlags(U::CPF_Parm) &&
                !entry->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm))
            {
                dispatch.graph = graph;
                dispatch.entry = entry;
            }
        }
        dispatch.armed = true;
    }

    inline void observe_script_tail(unsigned source, const detail::Iteration& call, detail::U::UObject* self,
                                    detail::U::FFrame& frame)
    {
        if (source < detail::script_source_count) detail::observe_script(true, source, call, self, frame);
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
        append_script_spans(row, sample);
        return row;
    }
}
