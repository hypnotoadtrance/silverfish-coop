    namespace melee_reflect = silverfish::weather_reflection;
    constexpr auto npc_slot_path = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:Slot_Anim");
    constexpr auto npc_anim_instance = STR("/Script/Engine.AnimInstance");
    constexpr auto npc_sequence = STR("/Script/Engine.AnimSequence");
    constexpr auto npc_sequence_base = STR("/Script/Engine.AnimSequenceBase");
    constexpr auto npc_montage = STR("/Script/Engine.AnimMontage");
    constexpr auto npc_montage_pause = STR("/Script/Engine.AnimInstance:Montage_Pause");
    constexpr auto npc_montage_playing = STR("/Script/Engine.AnimInstance:Montage_IsPlaying");
    constexpr auto npc_montage_active = STR("/Script/Engine.AnimInstance:Montage_IsActive");
    constexpr auto npc_montage_seek = STR("/Script/Engine.AnimInstance:Montage_SetPosition");
    constexpr auto npc_montage_stop = STR("/Script/Engine.AnimInstance:Montage_Stop");
    constexpr auto npc_swing_limit = 24u;
    constexpr auto npc_swing_expiration = std::chrono::milliseconds{600};

    struct NpcSwing
    {
        U::FWeakObjectPtr actor, stock_montage;
        unsigned number{};
        std::string authored, path;
        double rate{}, blend_in{}, blend_out{};
        Clock::time_point born;
    };
    struct NpcSwingView
    {
        U::FWeakObjectPtr actor, mesh, animator, montage;
        unsigned number{};
        double rate{}, blend_out{}, length{};
        Clock::time_point born;
    };
    std::deque<NpcSwing> host_swing_cues, guest_swing_cues;
    std::unordered_map<U::UObject*, NpcSwingView> npc_swings;

    bool valid_npc_swing(std::string_view path, double rate, double blend_in, double blend_out)
    {
        return silverfish::content_paths::asset(path, 192) && rate >= .1 && rate <= 8 &&
            blend_in >= 0 && blend_in <= 1 && blend_out >= 0 && blend_out <= 1;
    }

    bool local_swing_actor(U::UObject* actor, U::UWorld* world, Seat seat)
    {
        auto* base = find<U::UClass>(npc_base);
        return exact_identity_npc(actor, world, seat) && base && actor->IsA(base) &&
            bool_field(actor, STR("bReplicates"), true) && bool_field(actor, STR("Alive"), true) &&
            bool_field(actor, STR("bActorIsBeingDestroyed"), false);
    }

    U::UObject* npc_swing_clip(U::UObject* actor, std::string_view path)
    {
        auto* array = field<U::FArrayProperty>(actor, STR("Anim_Melee"));
        auto* inner = array ? U::CastField<U::FObjectProperty>(array->GetInner()) : nullptr;
        auto* sequence = find<U::UClass>(npc_sequence);
        if (!inner || inner->GetSize() != sizeof(void*) || !sequence ||
            !inner->GetPropertyClass().Get() || !sequence->IsChildOf(inner->GetPropertyClass().Get())) return nullptr;
        U::FScriptArrayHelper clips(array, array->ContainerPtrToValuePtr<void>(actor));
        if (clips.Num() > 32) return nullptr;
        for (int i = 0; i < clips.Num(); ++i)
        {
            auto* clip = inner->GetObjectPropertyValue(clips.GetRawPtr(i));
            if (live(clip) && clip->GetClassPrivate() == sequence && RC::to_utf8_string(clip->GetPathName()) == path)
                return clip;
        }
        return nullptr;
    }

    bool passive_npc_clip(U::UObject* clip)
    {
        if (!bool_field(clip, STR("bEnableRootMotion"), false)) return false;
        auto* notifies = field<U::FArrayProperty>(clip, STR("Notifies"));
        auto* entry = notifies ? U::CastField<U::FStructProperty>(notifies->GetInner()) : nullptr;
        auto* layout = entry ? entry->GetStruct().Get() : nullptr;
        if (!layout || layout != find<U::UScriptStruct>(STR("/Script/Engine.AnimNotifyEvent"))) return false;
        auto* notify = field<U::FObjectProperty>(layout, STR("Notify"));
        auto* state = field<U::FObjectProperty>(layout, STR("NotifyStateClass"));
        if (!notify || !state) return false;
        U::FScriptArrayHelper events(notifies, notifies->ContainerPtrToValuePtr<void>(clip));
        if (events.Num() > 64) return false;
        for (int i = 0; i < events.Num(); ++i)
            if (get_object(notify, events.GetRawPtr(i)) || get_object(state, events.GetRawPtr(i))) return false;
        return true;
    }

    std::optional<bool> npc_montage_flag(U::UObject* animator, U::UObject* montage, const U::TCHAR* path)
    {
        melee_reflect::Call call{animator, path, 2, sizeof(void*) + 1};
        auto* result = call.param<U::FBoolProperty>(STR("ReturnValue"), sizeof(void*), 1, true);
        if (!result || !exact(montage, npc_montage) || !call.object(STR("Montage"), 0, npc_montage)) return {};
        call.copy_at(0, montage);
        call.invoke(animator);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    bool seek_npc_montage(U::UObject* animator, U::UObject* montage, float position)
    {
        melee_reflect::Call seek{animator, npc_montage_seek, 2, sizeof(void*) + sizeof(float)};
        if (!seek.object(STR("Montage"), 0, npc_montage) ||
            !seek.param<U::FFloatProperty>(STR("NewPosition"), sizeof(void*), sizeof(float))) return false;
        seek.copy_at(0, montage);
        seek.copy_at(sizeof(void*), position);
        seek.invoke(animator);
        return true;
    }

    void stop_npc_montage(const NpcSwingView& view, float blend)
    {
        auto* mesh = view.mesh.Get();
        auto* animator = view.animator.Get();
        auto* montage = view.montage.Get();
        if (!live(animator) || !exact(montage, npc_montage) || object(mesh, STR("AnimScriptInstance")) != animator ||
            melee_reflect::owner(mesh) != view.actor.Get()) return;
        melee_reflect::Call stop{animator, npc_montage_stop, 2, 2 * sizeof(void*)};
        if (!stop.object(STR("Montage"), sizeof(void*), npc_montage) ||
            !stop.param<U::FFloatProperty>(STR("InBlendOutTime"), 0, sizeof(float))) return;
        stop.copy_at(0, blend);
        stop.copy_at(sizeof(void*), montage);
        stop.invoke(animator);
    }

    struct NpcSlotArgs
    {
        U::UObject* asset;
        U::FName slot;
        float blend_in, blend_out, rate;
        int loops;
        float blend_trigger, start;
        U::UObject* result;
    };

    enum class NpcSwingResult { wait, declined, shown };

    NpcSwingResult start_npc_swing(U::UWorld* world, const NpcSwing& cue, Clock::time_point now)
    {
        U::UObject* actor{};
        if (!cue.authored.empty())
        {
            // Live placed NPCs have no runtime marker. Only resolve the exact
            // placed actor in the current persistent or visible streaming level.
            actor = silverfish::native_zone::find_level_actor(world, cue.authored);
            if (!actor) return NpcSwingResult::wait;
            if (!silverfish::campaign_npc::is_authored_stock_character_npc(actor)) return NpcSwingResult::declined;
        }
        else
        {
            const auto bound = identities.numbers.find(cue.number);
            if (bound == identities.numbers.end()) return NpcSwingResult::wait;
            actor = bound->second;
            const auto identity = identities.actors.find(actor);
            if (identity == identities.actors.end() || !binding_live(identity->second, world))
                return NpcSwingResult::wait;
            if (corpse_pitch_index(static_cast<U::AActor*>(identity->second.marker.Get())->K2_GetActorRotation()) >= 0)
                return NpcSwingResult::declined;
        }
        if (!local_swing_actor(actor, world, Seat::Client)) return NpcSwingResult::declined;
        auto* clip = npc_swing_clip(actor, cue.path);
        auto* mesh = object(actor, STR("Mesh"));
        auto* animator = object(mesh, STR("AnimScriptInstance"));
        auto* skeleton = object(clip, STR("Skeleton"));
        auto* mesh_type = find<U::UClass>(STR("/Script/Engine.SkeletalMeshComponent"));
        auto* anim_type = find<U::UClass>(npc_anim_instance);
        if (!live(mesh) || !mesh_type || !mesh->IsA(mesh_type) || melee_reflect::owner(mesh) != actor ||
            !live(animator) || !anim_type || !animator->IsA(anim_type) || animator->GetOuterPrivate() != mesh)
            return NpcSwingResult::wait;
        if (!clip || !passive_npc_clip(clip) || !live(skeleton) ||
            object(object(mesh, STR("SkinnedAsset")), STR("Skeleton")) != skeleton ||
            melee_reflect::read_bool(mesh, STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics")) != false)
            return NpcSwingResult::declined;
        melee_reflect::Call length{clip, STR("/Script/Engine.AnimationAsset:GetPlayLength"), 1, sizeof(float)};
        auto* duration = length.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!duration) return NpcSwingResult::declined;
        length.invoke(clip);
        const auto seconds = duration->GetPropertyValueInContainer(length.data.data());
        const auto position = std::chrono::duration<double>(now - cue.born).count() * cue.rate;
        if (!std::isfinite(seconds) || seconds <= position || seconds > 12.f) return NpcSwingResult::declined;

        melee_reflect::Call play{animator, STR("/Script/Engine.AnimInstance:PlaySlotAnimationAsDynamicMontage"),
            9, sizeof(NpcSlotArgs)};
        melee_reflect::Call pause{animator, npc_montage_pause, 1, sizeof(void*)};
        const auto slot = U::FName{STR("DefaultSlot"), U::FNAME_Find};
        if (slot.IsNone() || !play.object(STR("Asset"), offsetof(NpcSlotArgs, asset), npc_sequence_base) ||
            !play.param<U::FNameProperty>(STR("SlotNodeName"), offsetof(NpcSlotArgs, slot), sizeof(U::FName)) ||
            !play.param<U::FFloatProperty>(STR("BlendInTime"), offsetof(NpcSlotArgs, blend_in), sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("BlendOutTime"), offsetof(NpcSlotArgs, blend_out), sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("InPlayRate"), offsetof(NpcSlotArgs, rate), sizeof(float)) ||
            !play.param<U::FIntProperty>(STR("LoopCount"), offsetof(NpcSlotArgs, loops), sizeof(int)) ||
            !play.param<U::FFloatProperty>(STR("BlendOutTriggerTime"), offsetof(NpcSlotArgs, blend_trigger), sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("InTimeToStartMontageAt"), offsetof(NpcSlotArgs, start), sizeof(float)) ||
            !play.object(STR("ReturnValue"), offsetof(NpcSlotArgs, result), npc_montage, true) ||
            !pause.object(STR("Montage"), 0, npc_montage) ||
            (npc_swings.size() >= npc_swing_limit && !npc_swings.contains(animator))) return NpcSwingResult::declined;

        if (const auto old = npc_swings.find(animator); old != npc_swings.end())
        {
            stop_npc_montage(old->second, 0.f);
            npc_swings.erase(old);
        }
        const NpcSlotArgs args{clip, slot, static_cast<float>(cue.blend_in), static_cast<float>(cue.blend_out),
            static_cast<float>(cue.rate), 1, -1.f, static_cast<float>(position), nullptr};
        play.copy_at(0, args);
        play.invoke(animator);
        auto* montage = play.output(offsetof(NpcSlotArgs, result));
        if (!exact(montage, npc_montage)) return NpcSwingResult::declined;
        NpcSwingView view{actor, mesh, animator, montage, cue.number, cue.rate, cue.blend_out, seconds, cue.born};
        // Leave locomotion on the stock AnimInstance. Move only this paused slot so
        // crossing a Punch or Swing frame never advances the stock notify timeline.
        pause.copy_at(0, montage);
        pause.invoke(animator);
        if (npc_montage_flag(animator, montage, npc_montage_playing) != false ||
            npc_montage_flag(animator, montage, npc_montage_active) != true)
        {
            stop_npc_montage(view, 0.f);
            return NpcSwingResult::declined;
        }
        npc_swings.emplace(animator, view);
        return NpcSwingResult::shown;
    }

    bool guard_npc_melee_notify(Iteration& call, U::UObject* receiver, U::UFunction* function)
    {
        if (npc_swings.empty() || !function || call.OriginalFunctionCallPrevented()) return false;
        const auto found = npc_swings.find(receiver);
        if (found == npc_swings.end() || found->second.animator.Get() != receiver ||
            !function->GetFName().ToString().starts_with(STR("AnimNotify_"))) return false;
        call.PreventOriginalFunctionCall();
        return call.OriginalFunctionCallPrevented();
    }

    bool send_npc_swing(const NpcSwing& cue, U::UWorld* world)
    {
        auto* actor = cue.actor.Get();
        auto* montage = cue.stock_montage.Get();
        if (!local_swing_actor(actor, world, Seat::Host) || object(actor, STR("CurrentSlotAnimation")) != montage ||
            !exact(montage, npc_montage)) return false;
        std::string identity;
        if (silverfish::campaign_npc::is_authored_stock_character_npc(actor))
        {
            identity = RC::to_utf8_string(actor->GetPathName());
            if (silverfish::native_zone::find_level_actor(world, identity) != actor) return false;
        }
        else
        {
            const auto found = identities.actors.find(actor);
            if (found == identities.actors.end() || !binding_live(found->second, world)) return false;
            identity = std::to_string(found->second.number);
        }
        const auto row = std::format("npc-melee|{}|{}|{:.4f}|{:.4f}|{:.4f}",
            identity, cue.path, cue.rate, cue.blend_in, cue.blend_out);
        return silverfish::native_guest_primary_input::publish_resident_weapon_cue(
            silverfish::session_observation::world_package(world), row);
    }

    void capture_npc_swing(Iteration& call, U::UObject* actor, U::FFrame& frame)
    {
        static const U::FName slot_name{STR("Slot_Anim"), U::FNAME_Add};
        auto* function = frame.Node();
        if (identities.seat != Seat::Host || !function || function->GetFName() != slot_name ||
            frame.Object() != actor || call.OriginalFunctionCallPrevented() || !frame.Locals() ||
            !U::IsInGameThreadRaw() || !silverfish::native_host_resume::ordinary_active() ||
            function != find<U::UFunction>(npc_slot_path) || function->GetNumParms() != 5 ||
            function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native)) return;
        auto* world = U::Cast<U::UWorld>(identities.world.Get());
        if (!identity_current(world) || !local_swing_actor(actor, world, Seat::Host)) return;
        const auto parameter = [function]<class T>(const U::TCHAR* name, std::size_t size) -> T* {
            auto* value = field<T>(function, name);
            return value && value->GetOffset_Internal() >= 0 &&
                static_cast<std::size_t>(value->GetOffset_Internal()) + size <= function->GetParmsSize() &&
                value->GetSize() == size && value->HasAnyPropertyFlags(U::CPF_Parm) &&
                !value->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ? value : nullptr;
        };
        auto* argument = parameter.operator()<U::FObjectProperty>(STR("Asset"), sizeof(void*));
        auto* rate = parameter.operator()<U::FFloatProperty>(STR("InPlayRate"), sizeof(float));
        auto* blend_in = parameter.operator()<U::FFloatProperty>(STR("BlendInTime"), sizeof(float));
        auto* blend_out = parameter.operator()<U::FFloatProperty>(STR("BlendOutTime"), sizeof(float));
        if (!argument || !rate || !blend_in || !blend_out) return;
        auto* clip = get_object(argument, frame.Locals());
        auto* montage = object(actor, STR("CurrentSlotAnimation"));
        auto* animator = object(object(actor, STR("Mesh")), STR("AnimScriptInstance"));
        if (!exact(clip, npc_sequence) || !exact(montage, npc_montage) ||
            npc_montage_flag(animator, montage, npc_montage_playing) != true) return;
        auto path = RC::to_utf8_string(clip->GetPathName());
        const auto speed = rate->GetPropertyValueInContainer(frame.Locals());
        const auto first = blend_in->GetPropertyValueInContainer(frame.Locals());
        const auto last = blend_out->GetPropertyValueInContainer(frame.Locals());
        if (!valid_npc_swing(path, speed, first, last) || npc_swing_clip(actor, path) != clip) return;
        NpcSwing cue{actor, montage, {}, {}, std::move(path), speed, first, last, Clock::now()};
        if (!send_npc_swing(cue, world))
        {
            std::erase_if(host_swing_cues, [actor](const auto& pending) { return pending.actor.Get() == actor; });
            if (host_swing_cues.size() < npc_swing_limit) host_swing_cues.push_back(std::move(cue));
        }
    }

    void maintain_npc_melee(U::UWorld* world, Seat seat)
    {
        const auto now = Clock::now();
        if (seat == Seat::Host)
        {
            std::erase_if(host_swing_cues, [&](const auto& cue) {
                return !cue.actor.Get() || now - cue.born >= npc_swing_expiration || send_npc_swing(cue, world);
            });
            return;
        }
        for (auto item = npc_swings.begin(); item != npc_swings.end();)
        {
            const auto& view = item->second;
            auto* actor = view.actor.Get();
            auto* mesh = view.mesh.Get();
            auto* animator = view.animator.Get();
            auto* montage = view.montage.Get();
            const auto position = std::chrono::duration<double>(now - view.born).count() * view.rate;
            const auto bound = identities.actors.find(actor);
            const bool identity_matches = view.number
                ? bound != identities.actors.end() && bound->second.number == view.number && binding_live(bound->second, world)
                : silverfish::campaign_npc::is_authored_stock_character_npc(actor);
            const bool current = identity_matches && local_swing_actor(actor, world, Seat::Client) &&
                object(actor, STR("Mesh")) == mesh && object(mesh, STR("AnimScriptInstance")) == animator &&
                npc_montage_flag(animator, montage, npc_montage_active) == true &&
                npc_montage_flag(animator, montage, npc_montage_playing) == false;
            if (!current || position >= view.length || !seek_npc_montage(animator, montage, static_cast<float>(position)))
            {
                stop_npc_montage(view, current ? static_cast<float>(view.blend_out) : 0.f);
                item = npc_swings.erase(item);
            }
            else ++item;
        }
        std::erase_if(guest_swing_cues, [&](const auto& cue) {
            return now - cue.born >= npc_swing_expiration || start_npc_swing(world, cue, now) != NpcSwingResult::wait;
        });
    }

    void clear_npc_melee()
    {
        for (const auto& [animator, view] : npc_swings) stop_npc_montage(view, 0.f);
        npc_swings.clear();
        host_swing_cues.clear();
        guest_swing_cues.clear();
    }
