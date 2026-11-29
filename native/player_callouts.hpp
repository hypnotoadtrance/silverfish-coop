#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class AActor; class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }
namespace silverfish::native_host_guest_save { struct LiveGuest; }

namespace silverfish::native_player_callouts
{
    enum class Kind { hurt, cough, gasp, drown, death, stunned };
    using Point = std::array<double, 3>;

    std::optional<Kind> parse_kind(std::string_view name);
    std::string_view kind_name(Kind kind);

    // Each observer supplies the exact native role and current stock visit on the game thread.
    void observe_host(const session_observation::Snapshot&, std::span<const native_host_guest_save::LiveGuest>,
        std::string_view scope);
    void observe_guest(const session_observation::Snapshot&, RC::Unreal::UObject* private_save, std::string_view visit);
    void retire();
    void append_status(std::string& frame);

    struct Cue
    {
        std::string_view nonce;
        Kind kind;
        std::string_view personality;
        double pitch{};
        Point origin{};
    };

    enum class Playback { unavailable, played, duplicate };
    // Admission and listener identity come from the native command owner. The cue's
    // nonce is acknowledged once an engine playback call succeeds in the current visit.
    Playback play(RC::Unreal::UWorld* world, RC::Unreal::AActor* listener, std::string_view visit, const Cue&);

    // Use around victim-local feedback that calls stock Speak from a co-op receipt.
    class SuppressCapture
    {
    public:
        SuppressCapture();
        ~SuppressCapture();
        SuppressCapture(const SuppressCapture&) = delete;
        SuppressCapture& operator=(const SuppressCapture&) = delete;

    private:
        bool previous{};
    };

    void install_hooks();
    void uninstall_hooks();
}
