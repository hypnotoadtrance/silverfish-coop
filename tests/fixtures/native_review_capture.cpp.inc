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
        const auto angle = peer->K2_GetActorRotation().GetYaw() / degrees;
        const auto dx = 215. * std::cos(angle) - 54. * std::sin(angle);
        const auto dy = 215. * std::sin(angle) + 54. * std::cos(angle);
        const std::array<double, 3> eye{target.X() + dx, target.Y() + dy, target.Z() + 45.};
        for (const auto n : eye) if (!std::isfinite(n)) return;
        const std::array<double, 3> aim{degrees * std::atan2(-35., std::hypot(dx, dy)),
                                        degrees * std::atan2(-dy, -dx), 0.};
        reflected::Call turn{control, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(aim)};
        reflected::Call move{camera, STR("/Script/Engine.SceneComponent:K2_SetWorldLocation"), 4, 0x119};
        auto* hit = move.structure(STR("SweepHitResult"), 0x20, 0xf8, STR("/Script/Engine.HitResult"));
        if (!turn.structure(STR("NewRotation"), 0, sizeof(aim), STR("/Script/CoreUObject.Rotator")) ||
            !move.structure(STR("NewLocation"), 0, sizeof(eye), STR("/Script/CoreUObject.Vector")) ||
            !move.set_bool(STR("bSweep"), 0x18, false) || !move.set_bool(STR("bTeleport"), 0x118, true) ||
            !hit || !hit->HasAnyPropertyFlags(U::CPF_OutParm)) return;
        turn.copy_at(0, aim);
        turn.invoke(control);
        hit->InitializeValue_InContainer(move.data.data());
        move.copy_at(0, eye);
        move.invoke(camera);
        hit->DestroyValue_InContainer(move.data.data());
    }

    void tick(U::UEngine* engine)
    {
        if (!enabled() || !engine || !U::IsInGameThreadRaw()) return;
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        const auto now = Clock::now();
        static const auto end = now + 120s;
        static auto next = now;
        if (now < next || now >= end) return;
        next = now + 200ms;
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
    void face_peer(const silverfish::session_observation::Pawn& local, U::AActor* peer)
    {
        if (!enabled() || !local.actor || !peer) return;
        observer.emplace(local.actor);
        subject.emplace(peer);
        controller.emplace(local.controller);
        framing_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    }
}
