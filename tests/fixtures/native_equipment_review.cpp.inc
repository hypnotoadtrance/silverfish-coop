// Live display checks for the disposable Crossroads pair only.
bool pair_binoculars();
std::string_view pair_review_step();
std::string pair_aim_direction()
{
    for (const auto& [id, view] : views)
    {
        auto* rig = view.weapon_rig.Get();
        if (!rig || !view.sight || !view.held.ends_with("Wep_BattleRifle_01_C")) return ",no-aim";
        Call origin{rig, STR("/Script/Engine.SceneComponent:K2_GetComponentToWorld"), 1};
        const auto aim = origin.structure_result<Transform>(transform_struct);
        if (!aim) return ",no-rotation";
        // The stock Battle Rifle has Arrow_Muzzle directly on Wep_Skeli
        // with a 90 degree yaw. Compare its live +Y axis to the sight line.
        const auto y = arms::rotate(aim->Rotation, {0., 1., 0.});
        const auto p = (*view.sight)[0], a = (*view.sight)[1];
        const auto deg = 57.295779513;
        const auto direction = arms::V{std::cos(a/deg)*std::cos(p/deg), std::sin(a/deg)*std::cos(p/deg), std::sin(p/deg)};
        const auto error = std::acos(std::clamp(arms::dot(direction, y), -1., 1.))*deg;
        if (!std::isfinite(error)) return ",no-direction";
        return std::format(",centidegrees-{}", int(std::lround(error * 100.)));
    }
    return ",no-weapon";
}
bool pair_food_contact()
{
    for (const auto& use : consumables)
    {
        if (!use.oral || !use.layer.covered) continue;
        const auto elapsed = std::chrono::duration<double>(Clock::now() - use.start).count();
        if (elapsed < .36 || elapsed > use.duration + .28) continue;
        const auto rig = silverfish::resident_avatar_view::components(U::Cast<U::UWorld>(use.world.Get()), use.player_id);
        const auto food = silverfish::resident_avatar_view::head_bounds(use.prop.Get());
        auto* arm = use.layer.pose.Get();
        if (!rig || !food || !arm || reflect::flag(arm, STR("bVisible")) != true) return false;
        Call origin{rig->head_pivot, STR("/Script/Engine.SceneComponent:K2_GetComponentToWorld"), 1};
        const auto face = origin.structure_result<Transform>(transform_struct);
        Call query{arm, STR("/Script/Engine.SceneComponent:GetSocketLocation"), 2};
        if (!face || !query.fname(STR("InSocketName"), literal(STR("RightHand")))) return false;
        const auto hand = query.structure_result<Vector>(vector_struct);
        if (!hand) return false;
        const auto& c = food->center;
        const auto mouth = arms::plus(face->Translation, arms::rotate(face->Rotation, {21., 0., -10.}));
        return std::hypot(c[0]-mouth.X, c[1]-mouth.Y, c[2]-mouth.Z) < 10. &&
               std::hypot(c[0]-(*hand)[0], c[1]-(*hand)[1], c[2]-(*hand)[2]) < 17.;
    }
    return false;
}
bool pair_lenses_settled(bool raised)
{
    for (const auto& [id, view] : views)
    {
        const auto& lens = view.lenses;
        auto* mesh = lens.mesh.Get();
        const auto avatar = silverfish::resident_avatar_view::components(U::Cast<U::UWorld>(view.world.Get()), id);
        if (mesh && avatar && lens.raised == raised && lens.covered == raised && lens.start == Clock::time_point{} &&
            object(mesh, STR("AttachParent")) == (raised ? avatar->head_pivot : lens.grip.Get()) &&
            reflect::flag(mesh, STR("bVisible")) == true) return true;
    }
    return false;
}
