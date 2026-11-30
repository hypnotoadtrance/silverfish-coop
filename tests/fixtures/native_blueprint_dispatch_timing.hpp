#pragma once

#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace silverfish::fixture::blueprint_dispatch_timing
{
    struct FrameTiming
    {
        std::int64_t pre_callbacks_ns{}, original_ns{}, post_callbacks_ns{};
        std::uint32_t calls{}, prevented_calls{}, interaction_ticks{};
    };

    namespace detail
    {
        namespace Hooks = RC::Unreal::Hook;
        using Clock = std::chrono::steady_clock;

        enum class Phase { pre_callbacks, original, skipped_original, post_callbacks };

        // The callback data address is only an identity token for its open invocation.
        struct Invocation
        {
            const void* token{};
            Phase phase{};
        };

        class FrameAccumulator
        {
            std::array<Invocation, 64> stack{};
            std::size_t depth{};
            FrameTiming timing;
            Clock::time_point last{};
            bool open{};
            bool valid{};

            constexpr bool accrue(Clock::time_point now) noexcept
            {
                if (now < last)
                {
                    valid = false;
                    return false;
                }
                if (depth)
                {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count();
                    switch (stack[depth - 1].phase)
                    {
                    case Phase::pre_callbacks: timing.pre_callbacks_ns += elapsed; break;
                    case Phase::original: timing.original_ns += elapsed; break;
                    case Phase::skipped_original: break;
                    case Phase::post_callbacks: timing.post_callbacks_ns += elapsed; break;
                    }
                }
                last = now;
                return true;
            }

            constexpr bool match(const void* token, Phase expected) noexcept
            {
                if (!depth || stack[depth - 1].token != token || stack[depth - 1].phase != expected)
                {
                    valid = false;
                    return false;
                }
                return true;
            }

        public:
            constexpr bool running() const noexcept { return open && valid; }

            constexpr void count_interaction_tick() noexcept { ++timing.interaction_ticks; }

            constexpr void reset() noexcept
            {
                if (open)
                {
                    // The caller must consume or end every frame before opening another.
                    valid = false;
                    return;
                }
                depth = 0;
                timing = {};
                last = {};
                open = valid = true;
            }

            constexpr std::optional<FrameTiming> snapshot() noexcept
            {
                const bool complete = running() && depth == 0;
                open = false;
                if (!complete) return std::nullopt;
                return timing;
            }

            constexpr void pre_head(const void* token, Clock::time_point now) noexcept
            {
                if (depth == stack.size())
                {
                    valid = false;
                    return;
                }
                // Switch clocks to the child. A nested dispatch is counted once in
                // its own phases, even when entered from a parent's pre or post list.
                if (accrue(now)) stack[depth++] = {token, Phase::pre_callbacks};
            }

            constexpr void pre_tail(const void* token, bool prevented, Clock::time_point now) noexcept
            {
                if (!match(token, Phase::pre_callbacks) || !accrue(now)) return;
                stack[depth - 1].phase = prevented ? Phase::skipped_original : Phase::original;
                if (prevented) ++timing.prevented_calls;
            }

            constexpr void post_head(const void* token, bool prevented, Clock::time_point now) noexcept
            {
                const auto expected = prevented ? Phase::skipped_original : Phase::original;
                if (!match(token, expected) || !accrue(now)) return;
                stack[depth - 1].phase = Phase::post_callbacks;
            }

            constexpr void post_tail(const void* token, Clock::time_point now) noexcept
            {
                if (!match(token, Phase::post_callbacks) || !accrue(now)) return;
                --depth;
                ++timing.calls;
            }
        };

        inline const auto hook_owner = STR("SilverfishCoopPrivateProof");
        inline Hooks::GlobalCallbackId first_pre = Hooks::ERROR_ID;
        inline Hooks::GlobalCallbackId first_post = Hooks::ERROR_ID;
        inline Hooks::GlobalCallbackId last_pre = Hooks::ERROR_ID;
        inline Hooks::GlobalCallbackId last_post = Hooks::ERROR_ID;
        inline thread_local FrameAccumulator frame;
        inline thread_local bool armed{};
        inline thread_local bool unfiltered_interaction_tick{};

        inline void remove(Hooks::GlobalCallbackId& callback)
        {
            if (callback != Hooks::ERROR_ID) Hooks::UnregisterCallback(callback);
            callback = Hooks::ERROR_ID;
        }
    }

    // Register these no-op mutable observers before the project's feature hooks.
    // UE4SS orders mutable callbacks by registration, before any read-only callbacks.
    inline bool install_heads()
    {
        using namespace detail;
        if (first_pre != Hooks::ERROR_ID || first_post != Hooks::ERROR_ID)
            return first_pre != Hooks::ERROR_ID && first_post != Hooks::ERROR_ID;
        first_pre = Hooks::RegisterProcessLocalScriptFunctionPreCallback(
            [](auto& invocation, auto*, auto&, void*) {
                if (frame.running()) frame.pre_head(&invocation, Clock::now());
            }, {false, false, hook_owner, STR("Measure private script pre-list start")});
        if (first_pre == Hooks::ERROR_ID) return false;
        first_post = Hooks::RegisterProcessLocalScriptFunctionPostCallback(
            [](auto& invocation, auto*, auto&, void*) {
                if (frame.running())
                    frame.post_head(&invocation, invocation.OriginalFunctionCallPrevented(), Clock::now());
            }, {false, false, hook_owner, STR("Measure private script post-list start")});
        return first_post != Hooks::ERROR_ID;
    }

    // Arm on the game thread after the feature hooks for this visit are installed.
    // The tails bound the hooks present at the first arm and remain dormant between
    // windows. Later read-only registrations may follow the tails.
    inline bool arm(bool unfiltered_interaction_tick = false)
    {
        using namespace detail;
        if (armed || !RC::Unreal::IsInGameThreadRaw() ||
            first_pre == Hooks::ERROR_ID || first_post == Hooks::ERROR_ID) return false;
        if (last_pre == Hooks::ERROR_ID && last_post == Hooks::ERROR_ID)
        {
            last_pre = Hooks::RegisterProcessLocalScriptFunctionPreCallback(
                [](auto& invocation, auto*, auto&, void*) {
                    if (frame.running())
                        frame.pre_tail(&invocation, invocation.OriginalFunctionCallPrevented(), Clock::now());
                }, {false, true, hook_owner, STR("Measure private script pre-list end")});
            if (last_pre == Hooks::ERROR_ID) return false;
            last_post = Hooks::RegisterProcessLocalScriptFunctionPostCallback(
                [](auto& invocation, auto*, auto&, void*) {
                    if (frame.running()) frame.post_tail(&invocation, Clock::now());
                }, {false, true, hook_owner, STR("Measure private script post-list end")});
        }
        if (last_pre == Hooks::ERROR_ID || last_post == Hooks::ERROR_ID) return false;
        detail::unfiltered_interaction_tick = unfiltered_interaction_tick;
        armed = true;
        return true;
    }

    [[nodiscard]] inline bool route_unfiltered_interaction_tick() noexcept
    {
        if (!detail::frame.running()) return false;
        detail::frame.count_interaction_tick();
        return detail::unfiltered_interaction_tick;
    }

    inline void reset_frame() noexcept
    {
        if (detail::armed) detail::frame.reset();
    }

    inline std::optional<FrameTiming> snapshot_frame() noexcept
    {
        return detail::armed ? detail::frame.snapshot() : std::nullopt;
    }

    // UE4SS unregistration waits for running callbacks. End the window here
    // and remove the dormant observers outside hook callbacks at module teardown.
    inline void disarm() noexcept
    {
        detail::armed = detail::unfiltered_interaction_tick = false;
        detail::frame = {};
    }

    inline void uninstall()
    {
        using namespace detail;
        disarm();
        remove(last_post);
        remove(last_pre);
        remove(first_post);
        remove(first_pre);
    }
}
