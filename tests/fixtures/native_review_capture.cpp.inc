// Private fixture only. No network command, arbitrary console input or desktop capture.
namespace review_video
{
    namespace U = RC::Unreal;
    namespace reflected = silverfish::weather_reflection;

    bool enabled()
    {
        static const bool requested = timing_fixture_enabled() &&
            std::wstring_view{GetCommandLineW()}.find(L" -SilverfishReviewVideo ") != std::wstring_view::npos;
        return requested;
    }

    std::optional<U::FWeakObjectPtr> observer, subject, controller;
    std::chrono::steady_clock::time_point framing_until{};

    bool paired_framing{}, measuring{}, profile{};

    void frame_camera(U::UWorld* world)
    {
        if (std::chrono::steady_clock::now() >= framing_until || !observer || !subject || !controller) return;
        auto* local = observer->Get();
        auto* peer = static_cast<U::AActor*>(subject->Get());
        auto* control = controller->Get();
        if (!reflected::live_actor(local, world) || !reflected::live_actor(peer, world) ||
            !reflected::live_actor(control, world)) return;
        auto* camera = reflected::object_field(local, STR("Camera"));
        if (!reflected::live(camera) || camera->GetOuterPrivate() != local) return;
        const auto target = peer->K2_GetActorLocation();
        constexpr auto degrees = 57.29577951308232;
        // When both seats frame each other, following the other controller's
        // yaw would turn the two cameras into a feedback loop.
        const auto origin = static_cast<U::AActor*>(local)->K2_GetActorLocation();
        const auto angle = paired_framing ? std::atan2(origin.Y() - target.Y(), origin.X() - target.X()) + (profile ? .72 : 0.) :
            peer->K2_GetActorRotation().GetYaw() / degrees;
        const auto dx = 215. * std::cos(angle) - (paired_framing ? 0. : 54.) * std::sin(angle);
        const auto dy = 215. * std::sin(angle) + (paired_framing ? 0. : 54.) * std::cos(angle);
        const std::array<double, 3> eye{target.X() + dx, target.Y() + dy, target.Z() + 45.};
        for (const auto n : eye) if (!std::isfinite(n)) return;
        const std::array<double, 3> aim{degrees * std::atan2(-35., std::hypot(dx, dy)),
                                        degrees * std::atan2(-dy, -dx), 0.};
        reflected::Call turn{control, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(aim)};
        if (!turn.structure(STR("NewRotation"), 0, sizeof(aim), STR("/Script/CoreUObject.Rotator"))) return;
        turn.copy_at(0, aim);
        turn.invoke(control);
        // The controller alone may not turn the view until the next frame.
        // Set rotation and position on the same sample for the observer.
        using namespace silverfish::native_guest_melee;
        StockCameraPose previous{};
        (void)apply_stock_camera_pose(camera, control, StockCameraPose{aim, eye}, previous);
    }

    void tick(U::UEngine* engine)
    {
        if (!enabled() || !engine || !U::IsInGameThreadRaw()) return;
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        const auto now = Clock::now();
        // Spend the same fixed screenshot budget on action rather than
        // title/loading screens. Camera updates only run for captured frames.
        static unsigned remaining = 600;
        static const auto end = now + 180s;
        static auto next = now;
        if (measuring || now < next || now >= end || !remaining) return;
        --remaining;
#ifdef SILVERFISH_TEST_CAMPAIGN
        next = now + 300ms;
#else
        next = now + (!observer && !paired_framing ? 350ms : 200ms);
#endif
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (!reflected::live(world)) return;
        frame_camera(world);
        auto* library = reflected::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        reflected::Call shot{library, STR("/Script/Engine.KismetSystemLibrary:ExecuteConsoleCommand"), 3, 32, true};
        if (!shot.param<U::FObjectProperty>(STR("WorldContextObject"), 0, 8) ||
            !shot.param<U::FStrProperty>(STR("Command"), 8, sizeof(U::FString)) ||
            !shot.param<U::FObjectProperty>(STR("SpecificPlayer"), 24, 8)) return;
        // Only the game's own viewport, under this seat's disposable -userdir.
        U::FString command{STR("Shot ShowUI")};
        shot.copy_at(0, world);
        shot.copy_at(8, command);
        shot.invoke(library);
    }

    // Use the stock first-person camera for the final inspection. Moving
    // the local pawn would invite movement correction during guest admission.
    void face_peer(const silverfish::session_observation::Pawn& local, U::AActor* peer, bool finished = false)
    {
        // Camera offsets change the local contact trace. In input tests keep
        // the participant at its stock viewpoint and frame only the observer.
        if (!enabled() || !local.actor || !peer ||
            (!finished && std::wstring_view{GetCommandLineW()}.find(L" -SilverfishReviewPlayerView ") != std::wstring_view::npos))
            return;
        observer.emplace(local.actor);
        subject.emplace(peer);
        controller.emplace(local.controller);
        framing_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    }
}
