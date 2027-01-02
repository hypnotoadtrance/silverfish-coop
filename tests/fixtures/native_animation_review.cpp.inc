// Included only in a disposable pair. Override one peer's presentation inputs,
// then record the asset the engine actually bound to its live single-node rig.
bool pair_food_contact();
bool pair_rifle_visible();
std::optional<int> pair_lens_gap_mm(bool& raising);
namespace
{
    std::string review_step, observed_clip;
    bool review_first{};
    bool lean_base_seen{}, lean_setter_seen{};
    int samples{};
    Clock::time_point first_sample{}, last_sample{};
    std::vector<double> gaps;
    int advancing{}, intermediate{}, switches{};
    int lifting{}, lowering{}, unreadable{}, rifle_checks{}, rifle_missing{};
    std::vector<int> wrist_gaps;
    bool phase_verified{}, partial_lower{}, lower_crouched{}, lower_standing{};
    std::optional<float> cursor;
    U::FWeakObjectPtr last_clip;
    void review_pose(Pose& pose, const view::Components& rig, motion::Peer peer, Clock::time_point now)
    {
        const auto& step = review_step;
        // Projection updates equipment after motion. Inspect the previous
        // displayed sample before changing the pose on this tick.
        if (step == "binoc-aim" || step == "binoc-reverse-aim" || step == "binoc-lower")
        {
            bool raising{};
            if (const auto gap = pair_lens_gap_mm(raising))
            {
                if (*gap < 0) ++unreadable;
                else
                {
                    if (raising) ++lifting;
                    else
                    {
                        ++lowering;
                        // The brief wrist gap was at the stance handoff. A
                        // standing-only release cannot prove this case.
                        lower_crouched |= pose.low;
                        lower_standing |= lower_crouched && !pose.low;
                    }
                    wrist_gaps.push_back(*gap);
                }
            }
        }
        if (step == "pulse" || step == "crouch")
        {
            ++rifle_checks;
            if (!pair_rifle_visible()) ++rifle_missing;
        }
        if (!step.empty())
        {
            motion::Sample sample{motion::grounded, motion::Aim{0, quantize(rig.pawn->K2_GetActorRotation().GetYaw())}};
            peer.incapacitated = step == "down" || step == "crawl";
            peer.health = step == "hit" ? 70 : 100;
            if (step == "walk" || step == "run" || step == "walk-aim" || step == "crouch-empty-walk" || step == "crouch-walk" || step == "crawl")
                sample.flags |= motion::moving;
            if (step == "run" || step == "land-run") sample.flags |= motion::moving | motion::sprinting;
            if (step == "stride-aim") sample.flags |= motion::moving;
            if (step == "pan") sample.aim->yaw = quantize(rig.pawn->K2_GetActorRotation().GetYaw() + .25);
            if (step == "bite") { sample.aim->pitch = 1800; sample.lean = -1200; }
            if (step == "pace") sample.flags |= motion::moving;
            if (step == "pulse" && (!samples || now - first_sample < std::chrono::milliseconds{48}))
                sample.flags |= motion::crouched;
            if (step.starts_with("crouch")) sample.flags |= motion::crouched;
            if (step.ends_with("aim")) sample.flags |= motion::aiming;
            if (step == "lean-aim") { sample.lean = 1800; sample.aim->pitch = 1400; }
            if (step == "lean-down-aim") { sample.lean = -1800; sample.aim->pitch = -2100; }
            if (step == "interact" || step == "hold") sample.flags = motion::interacting;
            if (step == "air" || step == "air-run") sample.flags = motion::falling;
            if (step == "ladder" || step == "stop-climb") sample.flags = motion::climbing;
            if (step == "climb" || step == "resume-climb") sample.flags = motion::climbing | motion::moving;
            if (step == "float") sample.flags = motion::swimming;
            if (step == "swim") sample.flags = motion::swimming | motion::moving;
            if (step == "sprint-swim") sample.flags = motion::swimming | motion::moving | motion::sprinting;
            if (step.starts_with("melee")) peer.held = avatar::Held::utility;
            else if (step == "pistol" || step == "offhand") peer.held = avatar::Held::handgun;
            else if (step == "unarmed" || step == "rise-empty" || step.starts_with("crouch-empty")) peer.held = avatar::Held::none;
            else peer.held = avatar::Held::long_gun;
            if (step.starts_with("binoc"))
            {
                peer.held = avatar::Held::optic;
                peer.equipment = motion::binoculars;
                if (step == "binoc-reverse-aim" && (!samples || now - first_sample < std::chrono::milliseconds{120}))
                    sample.flags &= ~motion::aiming;
                if (step == "binoc-up-aim") sample.aim->pitch = 2300;
                if (step == "binoc-scan-aim") sample.aim->yaw = quantize(rig.pawn->K2_GetActorRotation().GetYaw() + 35.);
                if (step == "binoc-down-aim") sample.aim->pitch = -2200;
                if (step == "binoc-walk-aim") sample.flags |= motion::moving;
                if (step == "binoc-low-aim") sample.flags |= motion::crouched;
            }
            peer.offhand_light = step == "offhand";
            peer.sample = sample;
            if (review_first)
            {
                review_first = false;
                auto play = [&](motion::Action action, double length) {
                    motion::signal(rig.pawn->GetWorld(), playing.visit, peer.player_id, action, length);
                };
                if (step == "melee-slash") queue(pose, {Clip::slash, now, .55});
                if (step == "melee-back") queue(pose, {Clip::backhand, now, .55});
                if (step == "melee-down") queue(pose, {Clip::overhead, now, .55});
                if (step == "reload") play(motion::Action::reload, 1.4);
                if (step == "throw") play(motion::Action::toss, .8);
                if (step == "use") play(motion::Action::use, .65);
            }
        }
        // Read the actual single node immediately before and after a live
        // asset change. Clip names alone cannot reveal a reset to frame zero.
        const auto phase = [&]() -> std::optional<float> {
            if (!pose.clip) return {};
            const PlaybackBinding b{rig.pawn->GetWorld(), rig.pawn, rig.body, pose.mesh.Get(), pose.instance.Get(), peer.player_id};
            return b.phase(playing.assets[static_cast<std::size_t>(*pose.clip)].Get());
        };
        const bool check_phase = step == "stride-aim" || step == "sprint-swim";
        const auto before = check_phase ? phase() : std::nullopt;
        const auto previous = pose.clip;
        animate(pose, rig, peer, now);
        if (before && previous != pose.clip)
            if (const auto after = phase()) phase_verified = std::abs(*after - *before) < .002f;
        if (step == "bite" && pair_food_contact()) ++intermediate;
        if (step == "land-run" && pose.lean.applied_forward > .15) ++intermediate;
        if (step == "pan" && pose.angles && peer.sample && peer.sample->aim &&
            std::abs(std::remainder((*pose.angles)[1] - peer.sample->aim->yaw / 100., 360.)) < .001) ++intermediate;
        if (step == "binoc-reverse-aim" && !pose.aiming && pose.lean.forward > .1 && pose.lean.forward < 9.9)
            partial_lower = true;
        if (step == "binoc-aim" && pose.lean.forward > 10.3) ++intermediate;
        if (step == "binoc-scan-aim" && std::abs(pose.lean.roll) > 2.) ++intermediate;
        if (step == "binoc-lower" && pose.lean.forward > .1) return;
        if (step == "lean-aim" || step == "lean-down-aim")
        {
            lean_base_seen |= pose.lean.base.has_value();
            lean_setter_seen |= body_writer.ready();
            const auto* angles = structure<Axes>(rig.body, STR("RelativeRotation"), rotator_type);
            if (std::abs(pose.lean.roll) < 5. || !angles ||
                std::hypot((*angles)[0], (*angles)[2]) < 5.) return;
        }
        if (!step.empty())
        {
            if (!samples++) first_sample = now;
            else gaps.push_back(std::chrono::duration<double, std::milli>(now - last_sample).count());
            last_sample = now;
            if ((step == "walk" && pose.axis > .05 && pose.axis < .95) ||
                (step == "run" && pose.axis > 1.05 && pose.axis < 1.95) ||
                (step == "crouch" && pose.stance > .05 && pose.stance < .95) ||
                (step == "rise-empty" && pose.stance > .05 && pose.stance < .95)) ++intermediate;
        }
        if (step == "stow" || step == "unarmed" || step == "rise-empty" || step.starts_with("crouch-empty")) pose.stowed = true;
        if (step.empty() || !player.ready() || !live(rig.body)) return;
        auto* node = player.single_node(rig.body);
        auto* current = node ? read(player.current, node) : nullptr;
        if (live(current) && ((pose.active && pose.active->clip.Get() == current) ||
            (pose.clip && playing.assets[static_cast<std::size_t>(*pose.clip)].Get() == current)))
        {
            if (last_clip.Get() && last_clip.Get() != current) ++switches;
            last_clip = current;
            reflect::Call read_time{rig.body, STR("/Script/Engine.SkeletalMeshComponent:GetPosition"), 1, sizeof(float)};
            if (auto* value = read_time.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true))
            {
                read_time.invoke(rig.body);
                const float seconds = value->GetPropertyValueInContainer(read_time.data.data());
                if (cursor && *cursor != seconds) ++advancing;
                cursor = seconds;
            }
            const auto name = RC::to_utf8_string(current->GetName());
            if (observed_clip.find(name) == std::string::npos && observed_clip.size() < 180)
                observed_clip += (observed_clip.empty() ? "" : ",") + name;
        }
    }
}

std::string_view pair_review_step() { return review_step; }
std::string pair_aim_direction();
bool pair_binoculars() { return review_step.starts_with("binoc"); }
bool pair_lenses_settled(bool raised);

std::string pair_animation(std::string_view step)
{
    if (step == "read")
    {
        if ((review_step == "stride-aim" || review_step == "sprint-swim") && !phase_verified)
            return "stride-reset," + observed_clip;
        if (review_step == "binoc-reverse-aim" && !partial_lower) return "missing-reversal";
        if (review_step == "binoc-lower" && !lower_standing) return "missing-rise-during-lowering";
        if (pair_binoculars() && !pair_lenses_settled(review_step.ends_with("aim"))) return "missing-lenses";
        if (review_step == "lean-aim" && observed_clip.empty())
            return !lean_base_seen ? "missing-base" : !lean_setter_seen ? "missing-setter" : "missing-tilt";
        if (!observed_clip.empty() && !gaps.empty())
        {
            std::ranges::sort(gaps);
            std::string equipment;
            if (review_step == "binoc-aim" || review_step == "binoc-reverse-aim" || review_step == "binoc-lower")
            {
                std::ranges::sort(wrist_gaps);
                const auto p90 = wrist_gaps.empty() ? 0 : wrist_gaps[(wrist_gaps.size()-1)*9/10];
                equipment = std::format(",lifts-{},lowers-{},unreadable-{},wrist90mm-{},wristmaxmm-{}",
                    lifting, lowering, unreadable, p90, wrist_gaps.empty() ? 0 : wrist_gaps.back());
            }
            if (review_step == "pulse" || review_step == "crouch")
                equipment = std::format(",riflechecks-{},riflemissing-{}", rifle_checks, rifle_missing);
            const auto seconds = std::max(.01, std::chrono::duration<double>(last_sample - first_sample).count());
            return observed_clip + std::format(",updates-{},p95ms-{},cursor-{},mid-{},changes-{}",
                int(gaps.size() / seconds), int(std::ceil(gaps[gaps.size() * 95 / 100])),
                int(advancing / seconds), intermediate, switches) +
                (review_step.ends_with("aim") && !pair_binoculars() ? pair_aim_direction() : std::string{}) + equipment;
        }
        return observed_clip.empty() ? "missing" : observed_clip;
    }
    lean_base_seen = lean_setter_seen = false;
    phase_verified = partial_lower = lower_crouched = lower_standing = false;
    samples = advancing = intermediate = switches = 0;
    lifting = lowering = unreadable = rifle_checks = rifle_missing = 0;
    wrist_gaps.clear();
    last_clip.Reset();
    gaps.clear();
    cursor.reset();
    review_step = step == "end" ? "" : std::string(step);
    review_first = true;
    observed_clip.clear();
    return "queued";
}
