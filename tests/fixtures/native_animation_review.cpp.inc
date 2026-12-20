// Included only in a disposable pair. Override one peer's presentation inputs,
// then record the asset the engine actually bound to its live single-node rig.
namespace
{
    std::string review_step, observed_clip;
    bool review_first{};
    bool lean_base_seen{}, lean_setter_seen{};
    int samples{};
    Clock::time_point first_sample{};
    void review_pose(Pose& pose, const view::Components& rig, motion::Peer peer, Clock::time_point now)
    {
        const auto& step = review_step;
        if (!step.empty())
        {
            motion::Sample sample{motion::grounded, motion::Aim{0, quantize(rig.pawn->K2_GetActorRotation().GetYaw())}};
            peer.incapacitated = step == "down" || step == "crawl";
            peer.health = step == "hit" ? 70 : 100;
            if (step == "walk" || step == "run" || step == "walk-aim" || step == "crouch-empty-walk" || step == "crouch-walk" || step == "crawl")
                sample.flags |= motion::moving;
            if (step == "run") sample.flags |= motion::sprinting;
            if (step.starts_with("crouch")) sample.flags |= motion::crouched;
            if (step.ends_with("aim")) sample.flags |= motion::aiming;
            if (step == "lean-aim") { sample.lean = 1800; sample.aim->pitch = 1400; }
            if (step == "interact" || step == "hold") sample.flags = motion::interacting;
            if (step == "air") sample.flags = motion::falling;
            if (step == "ladder") sample.flags = motion::climbing;
            if (step == "climb") sample.flags = motion::climbing | motion::moving;
            if (step == "float") sample.flags = motion::swimming;
            if (step == "swim") sample.flags = motion::swimming | motion::moving;
            if (step == "sprint-swim") sample.flags = motion::swimming | motion::moving | motion::sprinting;
            if (step == "pistol" || step == "offhand") peer.held = avatar::Held::handgun;
            else if (step == "unarmed" || step.starts_with("crouch-empty")) peer.held = avatar::Held::none;
            else peer.held = avatar::Held::long_gun;
            peer.offhand_light = step == "offhand";
            peer.sample = sample;
            if (review_first)
            {
                review_first = false;
                auto play = [&](motion::Action action, double length) {
                    motion::signal(rig.pawn->GetWorld(), playing.visit, peer.player_id, action, length);
                };
                if (step == "reload") play(motion::Action::reload, 1.4);
                if (step == "throw") play(motion::Action::toss, .8);
                if (step == "use") play(motion::Action::use, .65);
            }
        }
        animate(pose, rig, peer, now);
        if (step == "lean-aim")
        {
            lean_base_seen |= pose.lean.base.has_value();
            lean_setter_seen |= body_writer.ready();
            const auto* angles = structure<Axes>(rig.body, STR("RelativeRotation"), rotator_type);
            if (std::abs(pose.lean.roll) < 5. || !angles ||
                std::hypot((*angles)[0], (*angles)[2]) < 5.) return;
        }
        if (!step.empty() && !samples++) first_sample = now;
        if (step == "unarmed" || step.starts_with("crouch-empty")) pose.stowed = true;
        if (step.empty() || !player.ready() || !live(rig.body)) return;
        auto* node = player.single_node(rig.body);
        auto* current = node ? read(player.current, node) : nullptr;
        if (live(current) && ((pose.active && pose.active->clip.Get() == current) ||
            (pose.clip && playing.assets[static_cast<std::size_t>(*pose.clip)].Get() == current)))
        {
            const auto name = RC::to_utf8_string(current->GetName());
            if (observed_clip.find(name) == std::string::npos && observed_clip.size() < 180)
                observed_clip += (observed_clip.empty() ? "" : ",") + name;
        }
    }
}

std::string pair_animation(std::string_view step)
{
    if (step == "read")
    {
        if (review_step == "lean-aim" && observed_clip.empty())
            return !lean_base_seen ? "missing-base" : !lean_setter_seen ? "missing-setter" : "missing-tilt";
        if (review_step == "walk" && samples > 1)
            return observed_clip + std::format(",updates-{}", int((samples - 1) /
                std::max(.01, std::chrono::duration<double>(Clock::now() - first_sample).count())));
        return observed_clip.empty() ? "missing" : observed_clip;
    }
    lean_base_seen = lean_setter_seen = false;
    samples = 0;
    review_step = step == "end" ? "" : std::string(step);
    review_first = true;
    observed_clip.clear();
    return "queued";
}
