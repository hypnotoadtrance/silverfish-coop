// Compiled only into the private Crossroads fixture, inside fresh_host_avatar.
struct CrossroadsScene
{
    U::FWeakObjectPtr world, latch, tv, music, jammer, bottle, boar, partner, glass, stranger;
    std::vector<std::string> rows;
    std::vector<U::FWeakObjectPtr> cabinets;
    unsigned sequence{820}, jammer_lane{}, glass_lane{};

    void refresh(U::UWorld* current, U::AActor* local)
    {
        world = current;
        latch = U::FWeakObjectPtr{};
        tv = music = U::FWeakObjectPtr{};
        stranger = partner = glass = jammer = bottle = boar = U::FWeakObjectPtr{};
        rows.clear();
        cabinets.clear();
        auto* type = reflection::find<U::UClass>(STR("/Script/Engine.Actor"));
        if (!type) return;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* value, int, int) {
            if (!reflection::live(value) || !value->IsA(type)) return RC::LoopAction::Continue;
            auto* actor = static_cast<U::AActor*>(value);
            if (actor->GetWorld() != current || !reflection::live_actor(actor, current)) return RC::LoopAction::Continue;
            const auto name = RC::to_utf8_string(actor->GetName());
            const auto has = [&](std::string_view part) { return name.find(part) != name.npos; };
            if (reflection::exact(actor, stock_pawn))
            {
                if (actor != local) partner = actor;
            }
            else if (has("NPC_") && !has("Controler") && !has("RallyPoint") &&
                     reflection::flag(actor, STR("Alive")) == true &&
                     (fixture_map.ends_with("Observitory_P") ?
                         silverfish::campaign_npc::is_authored_stock_character_npc(actor) :
                         reflection::member<U::FByteProperty>(actor, STR("Faction")) &&
                     reflection::member<U::FByteProperty>(actor, STR("Faction"))->GetPropertyValueInContainer(actor) == 8 &&
                     !has("Bandit") && !has("WildBoar")))
                stranger = actor;
            else if (name == "Prop_AcidBottle_C_11") glass = actor;
            else if (name == "DoorLatch_BP_C_2") latch = actor;
            else if (has("SignalJammer_BP")) jammer = actor;
            else if (name == "Prop_AcidBottle_C_17") bottle = actor;
            else if (has("NPC_WildBoar")) boar = actor;
            // Placed actors keep their old names after an editor class change.
            // On Crossroads two wardrobes are named LootCabnet_Large.
            else if (const auto kind = RC::to_utf8_string(actor->GetClassPrivate()->GetName());
                     kind.starts_with("Loot_Wardrobe_") || kind.starts_with("Loot_Fridge_") ||
                     kind.starts_with("Loot_Trunk_") || kind.starts_with("Loot_ArtifactChest_") ||
                     kind.starts_with("LootCrate_Large_"))
                cabinets.emplace_back(actor);
            else if (has("MusicBox_BP"))
            {
                if (!music.Get() || actor->GetName() < music.Get()->GetName()) music = actor;
            }
            else if (has("Prop_TV_"))
            {
                if (!tv.Get() || actor->GetName() < tv.Get()->GetName()) tv = actor;
            }
            else if (!has("DoorLatch") && !has("Boar") && !has("Pig") && !has("Jamm") &&
                !has("NPC_") && !has("Signal") && !has("Bottle") && !has("Barrel") &&
                !has("Spawn") && !has("Squad") && !has("Animal") && !has("Wildlife") && !has("Prop_Radio")) return RC::LoopAction::Continue;
            if (has("Controler") || has("RallyPoint")) return RC::LoopAction::Continue;
            const auto p = actor->K2_GetActorLocation();
            const auto point = std::format("{}@{:.0f},{:.0f},{:.0f}", name, p.X(), p.Y(), p.Z());
            if (point.size() < 125 && rows.size() < 1024) rows.push_back(point);
            return RC::LoopAction::Continue;
        });
        std::ranges::sort(rows);
    }
};

TitleResult crossroads_check(U::UWorld* world, std::string_view scope, std::string_view action)
{
    static CrossroadsScene scene;
    static std::string result;
    const bool host = action.starts_with("host-");
    if (!host && !action.starts_with("guest-")) return reject("crossroads_bad_seat");
    action.remove_prefix(host ? 5 : 6);
    if (action == "wipe-read" || action == "wipe-submit")
    {
        result = pair_wipe_chooser(world, action == "wipe-submit");
        return {true, action == "wipe-submit", result};
    }
    const auto stock = observation::observe(world, host ? observation::Seat::host : observation::Seat::guest, fixture_map, false);
    if (!stock || stock->pawns.empty()) return reject("crossroads_observation_unavailable");
    const auto visit = host ? std::nullopt : silverfish::native_guest_join::ordinary_visit(*stock);
    if (!host && (!visit || visit->scope != scope)) return reject("crossroads_guest_unavailable");
    auto& local = stock->pawns.front();
    const door::Seat seat{world, stock->driver, stock->server_connection, stock->controller, local.actor,
        host ? object_field(local.actor, STR("Save")) : visit->save};
    if (!door::qualified_seat(seat)) return reject("crossroads_seat_unavailable");
    if (scene.world.Get() != world || action == "scan") scene.refresh(world, local.actor);
    if (action.starts_with("anim-"))
    {
        review_video::measuring = action == "anim-pace";
        review_video::profile = action == "anim-profile-aim";
        auto* peer = U::Cast<U::AActor>(scene.partner.Get());
        if (!reflection::live_actor(peer, world)) return reject("review_peer_missing");
        review_video::paired_framing = action != "anim-end";
        if (action != "anim-end") review_video::face_peer(local, peer, true);
        else review_video::framing_until = {};
        if (action == "anim-bite")
        {
            namespace equipment = silverfish::resident_avatar_equipment;
            const auto id = silverfish::native_stock_footsteps::player_id(world, peer);
            const auto point = peer->K2_GetActorLocation();
            if (!id || !(equipment::play_consumable(world, local.actor, avatar_projection.visit, *id,
                "/Game/Classes/Items/Item_BrownMushroom.Item_BrownMushroom_C",
                {point.X(), point.Y(), point.Z()}) & equipment::use_visual)) return reject("missing_food_mesh");
        }
        result = pair_animation(action.substr(5));
        return {true, false, result};
    }
    if (action == "cabinet-observer")
    {
        // Exercise each observer path on a disposable, previously unopened
        // stock actor. Do not spawn new loot or change a campaign save.
        namespace crates = silverfish::shared_loot;
        result.clear();
        std::vector<std::string> inspected;
        for (const auto& handle : scene.cabinets)
        {
            auto* cabinet = handle.Get();
            if (!reflection::live_actor(cabinet, world) || reflection::flag(cabinet, STR("Looted")) != false ||
                reflection::flag(cabinet, STR("Locked")) == true) continue;
            const auto name = crates::resident_crate_identity(world, cabinet);
            const auto type = RC::to_utf8_string(cabinet->GetClassPrivate()->GetName());
            if (name.empty() || std::ranges::find(inspected, type) != inspected.end()) continue;
            if (host)
            {
                auto error = crates::adopt_resident_crate(world, cabinet, local.actor);
                if (!error.empty()) return reject(error);
            }
            else if (!crates::project_resident_crate(world, local.actor, name))
                return reject("cabinet_projection_failed");
            if (!handle.Get() || reflection::flag(cabinet, STR("Looted")) != true)
                return reject("cabinet_not_open");
            inspected.push_back(type);
            if (!result.empty()) result += ",";
            result += type;
        }
        if (result.empty()) return reject("no_cabinet_available");
        return {true, true, result};
    }
    if (host && action == "populate")
    {
        const auto spawn = [](bool present, bool created) { return present ? "existing" : created ? "spawned" : "missing"; };
        const auto npc_status = spawn(scene.stranger.Get() != nullptr, !scene.stranger.Get() && crossroads_spawn(world, false));
        const auto boar_status = spawn(scene.boar.Get() != nullptr, !scene.boar.Get() && crossroads_spawn(world, true));
        result = std::format("{}|{}", npc_status, boar_status);
        return {true, true, result};
    }
    if (action == "scan" || action.starts_with("page-"))
    {
        std::size_t index{};
        if (action != "scan")
        {
            const auto end = action.data() + action.size();
            const auto parsed = std::from_chars(action.data() + 5, end, index);
            if (parsed.ec != std::errc{} || parsed.ptr != end) return reject("crossroads_bad_page");
        }
        result = std::to_string(scene.rows.size());
        while (index < scene.rows.size() && result.size() + scene.rows[index].size() < 430)
            result += "|" + scene.rows[index++];
        return {true, false, result};
    }
    U::UObject* peer_save{};
    auto guest = [&]() -> U::AActor* {
        if (!host) return local.actor;
        const auto session = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
        if (!session || session->scope != scope || !session->roster) return nullptr;
        const auto peers = silverfish::native_host_guest_save::live_guests(*session->roster, seat.save, scope);
        if (peers.size() != 1) return nullptr;
        peer_save = peers.front().save;
        return peers.front().pawn;
    };
#ifdef SILVERFISH_TEST_MERCHANT
    if (action.starts_with("shop-"))
    {
        auto* collector = guest();
        if (!reflection::live_actor(collector, world)) return reject("merchant_collector_missing");
        result = pair_merchant(world, collector, host ? peer_save : seat.save, host,
            host ? std::string_view{} : std::string_view{visit->visit}, action.substr(5));
        return {true, action != "shop-read", result};
    }
#endif
    if (action.starts_with("ammo-"))
    {
        auto* collector = guest();
        if (!reflection::live_actor(collector, world)) return reject("ammo_collector_missing");
        return ammo_handoff(seat, collector, host ? peer_save : seat.save, host, action);
    }
    if (host && (action == "assist-down-host" || action == "assist-down-guest"))
    {
        const bool self = action == "assist-down-host";
        auto* casualty = self ? local.actor : guest();
        if (!casualty || !silverfish::native_death::resident_passive_fatal(
                world, casualty, self ? seat.save : peer_save, true)) return reject("assist_down_failed");
        return {true, true, "down"};
    }
    if (action.starts_with("assist-"))
    {
        namespace input = silverfish::native_interaction_input;
        auto* peer = U::Cast<U::AActor>(scene.partner.Get());
        if (!reflection::live_actor(peer, world)) return reject("assist_no_peer");
        if (action == "assist-face")
        {
            review_video::paired_framing = true;
            review_video::face_peer(local, peer, true);
            result = std::string(input::probe_resident_revive_fixture(local.actor, peer));
        }
        else if (action == "assist-press" || action == "assist-release")
        {
            if (!input::inject_resident_revive_fixture(local.actor, action == "assist-press"))
                return reject("assist_input_unavailable");
            result = "sent";
        }
        else if (action == "assist-state")
            result = silverfish::native_resident_party_view::downed(world, local.actor) ? "down" : "up";
        else result = std::string(input::resident_revive_fixture_status(local.actor));
        return {true, true, result};
    }
    if (host && action == "wipe-down")
    {
        auto* peer = guest();
        using silverfish::native_death::resident_passive_fatal;
        if (!peer || !resident_passive_fatal(world, peer, peer_save, false) ||
            !resident_passive_fatal(world, local.actor, seat.save, false))
            return reject("wipe_pair_not_standing");
        if (!resident_passive_fatal(world, peer, peer_save, true) ||
            !resident_passive_fatal(world, local.actor, seat.save, true)) return reject("wipe_down_failed");
        return {true, true, "down"};
    }
    if (action == "jump" || action == "jump-input")
    {
        auto* pawn = guest();
        if (!reflection::live_actor(pawn, world)) return reject("crossroads_jump_pawn");
        auto* save = host ? peer_save : visit->save;
        auto* movement = object_field(pawn, STR("CharacterMovement"));
        auto* velocity = reflection::member<U::FFloatProperty>(movement, STR("JumpZVelocity"));
        std::int32_t count{};
        if (!velocity || !silverfish::native_enemy_loot::count_save_passive(save, U::FName{STR("DoubleJump")}, count))
            return reject("crossroads_jump_unavailable");
        if (!host && action == "jump-input")
        {
            auto* jump = reflection::find<U::UFunction>(STR("/Script/Engine.Character:Jump"));
            if (!jump || jump->GetNumParms() || jump->GetParmsSize()) return reject("crossroads_jump_schema");
            pawn->ProcessEvent(jump, nullptr);
        }
        result = std::format("{}|{:.1f}|{:.1f}", count, velocity->GetPropertyValueInContainer(movement),
            pawn->K2_GetActorLocation().Z());
        return {true, false, result};
    }
    if (action == "prepare" || action == "pipe")
    {
        auto* pawn = guest();
        if (!reflection::live_actor(pawn, world)) return reject("crossroads_peer_unavailable");
        auto* save = host ? peer_save : visit->save;
        if (!reflection::live(save) || (host && save == seat.save)) return reject("crossroads_peer_save");
        return encounter_slot(pawn, save, true, host, nullptr, action == "pipe", true);
    }
    auto* latch = scene.latch.Get();
    auto* linked = reflection::live_actor(latch, world) ? object_field(latch, STR("Door")) : nullptr;
    auto* tv = scene.tv.Get();
    const bool music = action.starts_with("music-");
    const bool television = action.starts_with("tv-");
    const bool jammer = action.starts_with("jammer-");
    const bool boar = action.starts_with("boar-");
    const bool bottle = action.starts_with("bottle-");
    const bool player = action.starts_with("player-"), glass = action.starts_with("glass-");
    const bool npc = action.starts_with("npc-");
    if (action.starts_with("boar-bind-") || action.starts_with("npc-bind-"))
    {
        const auto key = action.substr(boar ? 10 : 9);
        auto* candidate = silverfish::campaign_npc::resolve_resident_npc(world, key);
        if (!reflection::live_actor(candidate, world) ||
            (boar && !reflection::exact(candidate, STR("/Game/Classes/NPCs/NPC_WildBoar.NPC_WildBoar_C"))))
            return {true, false, "pending"};
        (boar ? scene.boar : scene.stranger) = candidate;
    }
    auto* target = npc ? scene.stranger.Get() :
        player ? (host ? local.actor : scene.partner.Get()) : glass ? scene.glass.Get() : jammer ? scene.jammer.Get() : bottle ? scene.bottle.Get() :
        boar ? scene.boar.Get() : music ? scene.music.Get() : television ? tv : linked;
    if ((jammer || boar || npc || bottle || player || glass) && !reflection::live_actor(target, world))
        return {true, false, "absent"};
    if (!reflection::live_actor(target, world)) return reject(television ? "crossroads_no_tv" : "crossroads_no_door");
    auto* actor = static_cast<U::AActor*>(target);
    const auto bit = [&](const U::TCHAR* key) {
        auto flag = reflection::flag(actor, key);
        return flag ? (*flag ? 1 : 0) : -1;
    };
    if (action == "approach" || action.ends_with("-approach"))
    {
        const auto center = actor->K2_GetActorLocation();
        review_video::framing_until = {};
        auto* pawn = guest();
        if (!reflection::live_actor(pawn, world)) return reject("crossroads_peer_unavailable");
        const auto place = [&](U::AActor* player, double distance, int start) {
            for (auto dz : {65., 5., 140.})
                for (int i = 0; i < 8; ++i)
                {
                    const auto a = (i + start) * .7853981634;
                    if (player->K2_TeleportTo({center.X()+distance*std::cos(a),center.Y()+distance*std::sin(a),center.Z()+dz},
                        player->K2_GetActorRotation())) return true;
                }
            return false;
        };
        // Give the rifle enough clearance for the stock obstruction check.
        // Rotate around the platform if a beam still blocks the muzzle.
        const int lane = jammer ? int(scene.jammer_lane++ % 8) : 0;
        const double observer = boar || npc ? 510. : jammer ? 400. : 220.;
        if (!player && host && !place(local.actor, observer, television ? 3 : 4)) return reject("crossroads_host_position");
        // The acid bottle is on a tall cabinet. A ground-level guest strikes
        // its door. Start above the cabinet and check the real blade trace
        // after landing. Never move the bottle or force an impact.
        if (glass)
        {
            const auto side = int(scene.glass_lane++ % 4);
            constexpr int lanes[]{2, 6, 0, 4};
            for (int i = 0; i < 8; ++i)
            {
                const auto angle = (lanes[side] + i) * .7853981634;
                if (pawn->K2_TeleportTo({center.X()+46.*std::cos(angle), center.Y()+46.*std::sin(angle),
                        center.Z()+110.}, pawn->K2_GetActorRotation())) return {true, true, "positioned"};
            }
            return reject("crossroads_no_cabinet_position");
        }
        const double spacing = boar || npc ? 405. : action == "player-ranged-approach" ? 290. : jammer ? 290. : 110.;
        if (!place(pawn, action == "tv-shot-approach" ? 245. : spacing, television ? 4 : lane)) return reject("crossroads_guest_position");
        return {true, true, "positioned"};
    }
    if (music)
    {
        if (host && action == "music-toggle")
        {
            auto* hit = object_field(actor, STR("Box"));
            auto* call = actor->GetFunctionByNameInChain(STR("SendInteractionToActor"));
            if (!reflection::live(hit) || !call || call->GetNumParms() != 2 || call->GetParmsSize() != 16)
                return reject("music_box_schema");
            std::array<U::UObject*, 2> args{local.actor, hit};
            actor->ProcessEvent(call, args.data());
        }
        if (host) review_video::face_peer(local, actor);
        result = std::format("{}|{}", RC::to_utf8_string(actor->GetName()), bit(STR("Running")));
        return {true, action == "music-toggle", result};
    }
    if (npc && action == "npc-threat")
    {
        auto* list = reflection::member<U::FArrayProperty>(actor, STR("TargetList"));
        auto* row = list ? U::CastField<U::FStructProperty>(list->GetInner()) : nullptr;
        auto* remembered = row ? reflection::field<U::FObjectProperty>(row->GetStruct().Get(),
            STR("CombatTarget_7_5EB8D2544EEE9E5E6FB88485135FB2B4")) : nullptr;
        if (!remembered) return reject("threat_list_schema");
        U::FScriptArrayHelper targets(list, list->ContainerPtrToValuePtr<void>(actor));
        bool seen{};
        for (int i = 0; i < targets.Num(); ++i)
            seen |= remembered->GetObjectPropertyValue(remembered->ContainerPtrToValuePtr<void>(targets.GetRawPtr(i))) == scene.partner.Get();
        result = std::format("{}|{}|{}", bit(STR("Agro")), bit(STR("Is_Aiming")), int(seen));
        return {true, false, result};
    }
    if (action == "tv-playback")
    {
        // The bridge reports a broken TV as off. Also read the real player,
        // as an open stream could keep playing after the interaction box goes.
        auto* media = reflection::find(STR("/Game/Assets/Videos/TV_MediaPlayer.TV_MediaPlayer"));
        if (!reflection::live(media)) return reject("crossroads_no_tv_player");
        const auto playing = reflection::read_bool(media, STR("/Script/MediaAssets.MediaPlayer:IsPlaying"));
        reflection::Call get{media, STR("/Script/MediaAssets.MediaPlayer:GetUrl"), 1, sizeof(U::FString)};
        if (!playing || !get.param<U::FStrProperty>(STR("ReturnValue"), 0, sizeof(U::FString), true))
            return reject("crossroads_tv_playback_schema");
        U::FString url;
        media->ProcessEvent(get.target, &url);
        const auto state = power::read(seat, RC::to_utf8_string(actor->GetFullName()));
        if (!state) return reject("crossroads_no_tv_state");
        // K2_DestroyComponent removes the box from the actor before the
        // Blueprint releases its reference. Only an owned box can take input.
        auto* box_type = reflection::find<U::UClass>(STR("/Script/Engine.BoxComponent"));
        if (!box_type) return reject("crossroads_box_schema");
        auto* box = object_field(actor, STR("Box"));
        const auto boxes = actor->K2_GetComponentsByClass(box_type);
        if (boxes.Num() < 0 || boxes.Num() > 16) return reject("crossroads_box_count");
        bool interactive{};
        for (int i = 0; i < boxes.Num(); ++i)
            if (boxes[i] == box && reflection::live(box)) interactive = true;
        auto* health = reflection::member<U::FDoubleProperty>(actor, STR("Health"));
        const auto light = reflection::flag(object_field(actor, STR("RectLight")), STR("bVisible"));
        result = std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
            RC::to_utf8_string(actor->GetName()), bit(STR("Working")), int(interactive),
            int(state->powered), int(state->lamp == power::LampCondition::broken), state->media,
            int(*playing), int(url.Len() > 0), int(object_field(actor, STR("MediaPlayer_Ref")) == media),
            health ? health->GetPropertyValueInContainer(actor) : -1., bit(STR("Power")), light ? int(*light) : -1);
        if (host || state->lamp == power::LampCondition::broken) review_video::face_peer(local, actor, true);
        return {true, false, result};
    }
    if (jammer || boar || npc || bottle || player || glass || action == "tv-input")
    {
        namespace items = silverfish::native_guest_item;
        if (npc && action == "npc-hit" && host)
        {
            if (!crossroads_host_contact(local.actor, actor)) return reject("crossroads_stock_contact_unavailable");
            return {true, true, "contact"};
        }
        if (!host && (action.ends_with("-swing") || action.ends_with("-aim")))
        {
            namespace attacks = silverfish::native_guest_melee;
            auto* pawn = local.actor;
            auto* held = object_field(pawn, STR("EquipedItem"));
            if (!attacks::ordinary_weapon(held)) return reject("crossroads_pipe_not_ready");
            auto* camera = object_field(pawn, STR("Camera"));
            reflection::Call eye_at{camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, 24};
            auto* output = eye_at.param<U::FStructProperty>(STR("ReturnValue"), 0, 24, true);
            if (!output || output->GetStruct().Get() != reflection::find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")))
                return reject("crossroads_eye_schema");
            eye_at.invoke(camera);
            std::array<double, 3> eye{};
            std::memcpy(eye.data(), eye_at.data.data(), sizeof(eye));
            const auto p = actor->K2_GetActorLocation();
            const double x = p.X()-eye[0], y = p.Y()-eye[1], z = p.Z()-eye[2];
            const auto distance = std::hypot(x,y,z);
            if (!std::isfinite(distance) || distance > 230.) return reject("crossroads_melee_out_of_reach");
            constexpr auto deg = 57.29577951308232;
            const std::array<double, 3> aim{deg*std::atan2(z,std::hypot(x,y)),deg*std::atan2(y,x),0.};
            reflection::Call turn{stock->controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(aim)};
            if (!turn.structure(STR("NewRotation"), 0, sizeof(aim), STR("/Script/CoreUObject.Rotator")))
                return reject("crossroads_rotation_schema");
            turn.copy_at(0, aim);
            turn.invoke(stock->controller);
            attacks::StockCameraPose previous{};
            if (!attacks::apply_stock_camera_pose(camera, stock->controller, attacks::StockCameraPose{aim, {}}, previous))
                return reject("crossroads_melee_camera");
            if (action.ends_with("-aim")) return {true, true, "aim"};
            auto* selected = attacks::fixture_first_combo_contact(pawn, held);
            if ((player || glass) && (!reflection::live(selected) || selected->GetOuterPrivate() != target))
            {
                result = std::format("blocked|{}|{:.1f}", selected ? RC::to_utf8_string(selected->GetName()) : "-", distance);
                return {true, false, result};
            }
            const auto id = items::local_equipped_identity(pawn, held);
            if (id.empty() || !attacks::present_local_input(pawn, held, true, id) ||
                !attacks::present_local_input(pawn, held, false, id)) return reject("crossroads_melee_rejected");
            return {true, true, "swing"};
        }
        if (player && !action.ends_with("-input"))
        {
            auto* hp = reflection::member<U::FDoubleProperty>(seat.save, STR("PlayerHealth"));
            if (!hp) return reject("crossroads_hp_missing");
            result = std::format("{}|{:.3f}|{}", RC::to_utf8_string(actor->GetName()), hp->GetPropertyValueInContainer(seat.save),
                host && silverfish::native_death::friendly_fire_pair(guest(), local.actor) ? 1 : 0);
            return {true, false, result};
        }
        if (!host && action.ends_with("-input"))
        {
            auto* pawn = local.actor;
            auto* held = object_field(pawn, STR("EquipedItem"));
            if (!reflection::exact(held, encounter_path)) return reject("encounter_equip_pending");
            const auto identity = items::local_equipped_identity(pawn, held);
            if (identity.empty()) return reject("encounter_equipment_identity");
            const auto input = weapon_input::press_ordinary_fixture(pawn, visit->save, identity, actor);
            if (!input.accepted) return reject(input.message);
            result = std::format("input|{}|{}|{}|{}", input.sequence, input.before, input.after, input.projectile_births);
            return {true, true, result};
        }
        auto* health = reflection::member<U::FDoubleProperty>(actor, STR("Health"));
        const auto p = actor->K2_GetActorLocation();
        result = std::format("{}|{}|{}|{}|{}|{:.0f},{:.0f},{:.0f}", items::shared_contact_identity(actor),
            health ? health->GetPropertyValueInContainer(actor) : -1., bit(STR("Alive")),
            bit(STR("bHidden")), actor->GetActorEnableCollision() ? 1 : 0, p.X(),p.Y(),p.Z());
        if (npc || boar)
        {
            const auto key = silverfish::campaign_npc::resident_npc_key(world, actor);
            auto* enemy = object_field(actor, STR("CombatTarget"));
            const auto id = [](U::UWorld* map, U::UObject* value) {
                return silverfish::native_stock_footsteps::player_id(map, U::Cast<U::AActor>(value)).value_or(-1);
            };
            result += std::format("|{}|{}|{}|{}|{}", key, RC::to_utf8_string(actor->GetName()),
                enemy ? RC::to_utf8_string(enemy->GetName()) : "-", id(world, enemy), id(world, local.actor));
        }
        if (host) review_video::face_peer(local, actor);
        return {true, false, result};
    }
    const bool hinge = action == "open" || action == "close";
    const bool device = action == "unlock" || action == "lock" || action == "tv-on" || action == "tv-off";
    if (hinge || device)
    {
        if (host) return reject("crossroads_guest_input_required");
        auto* component = object_field(hinge || television ? actor : latch, television ? STR("Box") : STR("Box_Knob"));
        if (!reflection::live(component)) return reject("crossroads_component_missing");
        if (hinge)
        {
            const auto intent = door::from_press(seat, component);
            if (!intent) return reject("crossroads_door_unavailable");
            if (intent->open != (action == "open")) return reject("crossroads_door_wrong_baseline");
        }
        door_input::ResidentPress press{};
        press.sequence = ++scene.sequence;
        press.pawn = seat.pawn;
        press.component = component;
        if (device) press.desired_power = action == "lock" || action == "tv-on";
        std::string board, shop;
        publish_resident_stock_presses(seat, *stock, *visit, board, shop, &press);
    }
    else if (action != "read" && action != "tv-read") return reject("crossroads_unknown_action");
    const auto p = actor->K2_GetActorLocation(), q = local.actor->K2_GetActorLocation();
    const auto name = RC::to_utf8_string(actor->GetName());
    const auto distance = std::hypot(q.X()-p.X(), q.Y()-p.Y(), q.Z()-p.Z());
    if (television)
    {
        const auto state = power::read(seat, RC::to_utf8_string(actor->GetFullName()));
        result = std::format("{}|{}|{}|{:.0f}", name, bit(STR("Power")), state ? state->media : "?", distance);
    }
    else result = std::format("{}|{}|{}|{:.0f}", name, bit(STR("Locked")), bit(STR("Open")), distance);
    if (host) review_video::face_peer(local, actor);
    // Stage the guest only during playback inspection. The shot approach
    // clears this framing before stock projectile aim and contact capture.
    if (!host && action == "tv-read") review_video::face_peer(local, actor, true);
    return {true, hinge || device, result};
}
