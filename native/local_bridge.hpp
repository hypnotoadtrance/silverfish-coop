#pragma once

#include "shared_loot.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UEngine; class UPendingNetGame; class UWorld; }

namespace silverfish::local_bridge
{
    bool queue_input(std::string record);
    bool publish_weapon_cue(std::string_view area, std::string_view record, int remaining_ms = 250);
    void append_status_text(std::string& row, std::string_view text);
    void append_status_number(std::string& row, double value);
    struct IsolatedScriptFrame
    {
        std::int64_t sequence{}, engine_us{};
        std::uint32_t calls{}, prevented_calls{};
        std::int64_t pre_callbacks_ns{}, dispatch_body_ns{}, post_callbacks_ns{};
    };

    struct IsolatedScriptSample
    {
        std::int64_t complete_frames{}, unpaired_frames{};
        std::uint64_t calls{}, interaction_ticks{};
        std::int64_t pre_callbacks_ns{}, dispatch_body_ns{}, post_callbacks_ns{};
        std::optional<IsolatedScriptFrame> longest_frame, longest_engine_frame;
    };

    enum class IsolatedTickMode { frame, script_dispatch, script_dispatch_unfiltered, natural_collection };

    struct IsolatedCollectionSample
    {
        std::int64_t observed_frames{}, last_live_us{}, first_stale_us{};
        std::int64_t frame_sequence{}, frame_begin_us{}, engine_begin_us{}, engine_end_us{}, frame_end_us{};
    };

    struct IsolatedTickSample
    {
        std::int64_t intervals, p50_us, p99_us, max_us, max_pre_us, max_engine_us, viewport_frames;
        std::int64_t longest_frame_engine_us, longest_frame_between_us, max_resident_us, max_dispatch_us;
        std::int64_t max_crate_roll_us, max_crate_receipt_us;
        shared_loot::ResidentOpenPhases crate_open;
        bool crate_roll_dispatched_early;
        std::uint32_t pid, game_thread_tid;
        std::int64_t first_frame_begin_us, last_frame_end_us;
        std::int64_t longest_frame_sequence, longest_frame_begin_us, longest_frame_end_us;
        std::int64_t longest_frame_viewport_calls, longest_frame_viewport_us;
        std::uint64_t longest_frame_cycles, longest_frame_pre_cycles, longest_frame_engine_cycles;
        std::uint64_t longest_frame_between_cycles, longest_frame_viewport_cycles;
        std::int64_t longest_frame_title_engine_us, longest_frame_title_between_us;
        std::uint64_t longest_frame_title_engine_cycles, longest_frame_title_between_cycles;
        std::optional<IsolatedScriptSample> script_dispatch;
        std::optional<IsolatedCollectionSample> natural_collection;
    };
    bool start_isolated_tick_sample(IsolatedTickMode mode = IsolatedTickMode::frame);
    std::optional<IsolatedTickSample> finish_isolated_tick_sample();

    struct IsolatedTitleTickMark
    {
        std::int64_t frame_begin_us{}, micros{};
        std::uint64_t cycles{};
    };
    [[nodiscard]] IsolatedTitleTickMark begin_isolated_title_tick();
    void finish_isolated_title_tick(IsolatedTitleTickMark mark);

    void initialize();
    void install_native_dispatch();
    void uninstall_native_dispatch();
    void tick_native_title(RC::Unreal::UEngine* engine);
    bool native_title_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen,
        std::wstring_view host, int port, RC::Unreal::UPendingNetGame* pending);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void release_script_driver();
    void stop();
}
