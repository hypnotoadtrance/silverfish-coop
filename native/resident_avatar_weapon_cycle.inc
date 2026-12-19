    constexpr auto cycle_animation_path = STR("/Script/Engine.AnimSequence");
    constexpr auto cycle_sound_type = STR("/Script/Engine.SoundBase");
    constexpr auto cycle_attenuation_type = STR("/Script/Engine.SoundAttenuation");
    constexpr auto cycle_attenuation_path =
        STR("/Game/Assets/Sounds/SoundClasses/SmallSound_Attenuation.SmallSound_Attenuation");

    struct CycleSound
    {
        U::FWeakObjectPtr sound;
        float time{}, volume{}, pitch{};
    };

    struct WeaponCycle
    {
        U::FWeakObjectPtr listener, asset, attenuation, mesh, instance, rig, pawn;
        Clock::time_point started{};
        float length{};
        std::vector<CycleSound> sounds;
        std::size_t next_sound{};
        std::uint8_t previous_tick{};
        bool reload{};
    };

    U::FEnumProperty* cycle_tick_option(U::UObject* rig)
    {
        auto* option = property<U::FEnumProperty>(rig, STR("VisibilityBasedAnimTickOption"));
        return option && option->GetSize() == 1 &&
            option->GetEnum().Get() == reflect::find<U::UEnum>(STR("/Script/Engine.EVisibilityBasedAnimTickOption")) &&
            U::CastField<U::FByteProperty>(option->GetUnderlyingProperty()) ? option : nullptr;
    }

    bool cycle_tick(U::UObject* rig, bool enabled)
    {
        Call call{rig, STR("/Script/Engine.ActorComponent:SetComponentTickEnabled"), 1};
        return call.boolean(STR("bEnabled"), enabled) && call.run();
    }

    bool cycle_seek(U::UObject* rig, U::AActor* pawn, float time)
    {
        // A stock animation can initialize another instance after the cycle
        // started. Qualify the current rig before advancing its pose.
        if (!silverfish::resident_avatar_view::keep_animation_updates_on_game_thread(rig, pawn)) return false;
        reflect::Call call{rig, STR("/Script/Engine.SkeletalMeshComponent:SetPosition"), 2, sizeof(float) + 1};
        if (!call.param<U::FFloatProperty>(STR("InPos"), 0, sizeof(float)) ||
            !call.set_bool(STR("bFireNotifies"), sizeof(float), false)) return false;
        call.copy_at(0, time);
        call.invoke(rig);
        return true;
    }

    U::UObject* cycle_instance(U::UObject* rig)
    {
        auto* node = object(rig, STR("AnimScriptInstance"));
        return reflect::exact(node, STR("/Script/Engine.AnimSingleNodeInstance")) &&
            node->GetOuterPrivate() == rig ? node : nullptr;
    }

    bool owns_cycle_rig(const WeaponCycle& cycle, U::UObject* rig, U::UObject* pawn)
    {
        return U::IsInGameThreadRaw() && rig && pawn && cycle.rig.Get() == rig && cycle.pawn.Get() == pawn &&
            reflect::live(rig) && reflect::live(pawn) && reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false &&
            rig->GetOuterPrivate() == pawn && reflect::object_field(pawn, STR("Mesh")) != rig;
    }

    void stop_weapon_cycle(U::UObject* rig, WeaponCycle& cycle)
    {
        auto old = std::exchange(cycle, {});
        auto* pawn = old.pawn.Get();
        if (!old.length || !owns_cycle_rig(old, rig, pawn) || reflect::owner(rig) != pawn ||
            !owns_cycle_rig(old, rig, pawn)) return;
        if (auto* option = cycle_tick_option(rig))
            *option->ContainerPtrToValuePtr<std::uint8_t>(rig) = old.previous_tick;
        cycle_tick(rig, false);
    }

    std::vector<CycleSound> reload_sounds(U::UObject* sequence, float length)
    {
        constexpr auto notify_class = STR("/Script/Engine.AnimNotify_PlaySound");
        auto* events = property<U::FArrayProperty>(sequence, STR("Notifies"));
        auto* inner = events ? U::CastField<U::FStructProperty>(events->GetInner()) : nullptr;
        auto* type = inner ? inner->GetStruct().Get() : nullptr;
        if (!type || type != reflect::find<U::UScriptStruct>(STR("/Script/Engine.AnimNotifyEvent"))) return {};
        auto* notify = reflect::field<U::FObjectProperty>(type, STR("Notify"));
        auto* time = reflect::field<U::FFloatProperty>(type, STR("LinkValue"));
        auto* method = reflect::field<U::FProperty>(type, STR("LinkMethod"));
        auto* method_enum = method ? U::CastField<U::FEnumProperty>(method) : nullptr;
        if (!notify || !time || !method || method->GetSize() != 1 ||
            (!U::CastField<U::FByteProperty>(method) &&
                (!method_enum || !U::CastField<U::FByteProperty>(method_enum->GetUnderlyingProperty()))))
            return {};
        U::FScriptArrayHelper rows(events, events->ContainerPtrToValuePtr<void>(sequence));
        if (rows.Num() < 0 || rows.Num() > 64) return {};
        std::vector<CycleSound> result;
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            const auto at = time->GetPropertyValueInContainer(row);
            auto* effect = read_object(notify, row);
            if (effect == nullptr || !reflect::exact(effect, notify_class) ||
                *method->ContainerPtrToValuePtr<std::uint8_t>(row) != 0 ||
                !std::isfinite(at) || at < 0.f || at > length) continue;
            auto* sound = object(effect, STR("Sound"));
            auto* volume = property<U::FFloatProperty>(effect, STR("VolumeMultiplier"));
            auto* pitch = property<U::FFloatProperty>(effect, STR("PitchMultiplier"));
            if (!is_a(sound, cycle_sound_type) || !volume || !pitch) continue;
            const auto loud = volume->GetPropertyValueInContainer(effect);
            const auto tone = pitch->GetPropertyValueInContainer(effect);
            if (std::isfinite(loud) && loud >= 0.f && loud <= 10.f &&
                std::isfinite(tone) && tone > 0.f && tone <= 10.f)
                result.push_back({sound, at, loud, tone});
        }
        std::ranges::stable_sort(result, {}, &CycleSound::time);
        return result;
    }

    void play_reload_sound(U::UObject* rig, U::UObject* source, U::UObject* listener,
        U::UObject* attenuation, const CycleSound& media)
    {
        auto* sound = media.sound.Get();
        if (!sound || !attenuation) return;
        Call locate{rig, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1};
        const auto point = locate.structure_result<Vector>(vector_struct);
        if (!point || !std::ranges::all_of(*point, [](double axis) {
            return std::isfinite(axis) && std::abs(axis) <= 1.e7;
        })) return;
        auto* statics = reflect::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflect::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (!play.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !play.object(STR("Sound"), 8, cycle_sound_type) ||
            !play.structure(STR("Location"), 0x10, sizeof(Vector), vector_struct) ||
            !play.structure(STR("Rotation"), 0x28, sizeof(Vector), rotator_struct) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float)) ||
            !play.object(STR("AttenuationSettings"), 0x50, cycle_attenuation_type) ||
            !play.object(STR("OwningActor"), 0x60, STR("/Script/Engine.Actor"))) return;
        play.copy_at(0, listener);
        play.copy_at(8, sound);
        play.copy_at(0x10, *point);
        play.copy_at(0x40, media.volume);
        play.copy_at(0x44, media.pitch);
        play.copy_at(0x50, attenuation);
        play.copy_at(0x60, source);
        play.invoke(statics);
    }

    void advance_weapon_cycle(U::UWorld* world, U::AActor* pawn, U::UObject* rig, WeaponCycle& cycle, Clock::time_point now)
    {
        if (!cycle.length) return;
        auto* clip = cycle.asset.Get();
        auto* listener = cycle.listener.Get();
        auto* mesh = cycle.mesh.Get();
        auto* instance = cycle.instance.Get();
        const auto elapsed = std::clamp(std::chrono::duration<float>(now - cycle.started).count(), 0.f, cycle.length);
        // Seeking calls the stock animation setter. Recheck ownership before
        // presenting any remaining cues from the previous instance.
        const auto current = [&] {
            return owns_cycle_rig(cycle, rig, pawn) && clip && cycle.asset.Get() == clip &&
                listener && cycle.listener.Get() == listener && reflect::live_actor(listener, world) &&
                reflect::flag(pawn, STR("Dead")) == false && mesh && cycle.mesh.Get() == mesh &&
                object(rig, STR("SkinnedAsset")) == mesh && instance && cycle.instance.Get() == instance &&
                cycle_instance(rig) == instance && object(instance, STR("CurrentAsset")) == clip;
        };
        if (!current() || !cycle_seek(rig, pawn, elapsed) || !current())
        {
            stop_weapon_cycle(rig, cycle);
            return;
        }
        while (cycle.next_sound < cycle.sounds.size() && cycle.sounds[cycle.next_sound].time <= elapsed)
        {
            const auto media = cycle.sounds[cycle.next_sound++];
            if (elapsed - media.time <= .25f)
            {
                play_reload_sound(rig, pawn, listener, cycle.attenuation.Get(), media);
                if (!current())
                {
                    stop_weapon_cycle(rig, cycle);
                    return;
                }
            }
        }
        // Give the component one additional engine tick to present the final pose.
        if (now - cycle.started > std::chrono::duration<float>{cycle.length + .04f}) stop_weapon_cycle(rig, cycle);
    }

    template <typename IsMounted>
    bool start_weapon_cycle(U::AActor* listener, U::UObject* rig, U::UClass* weapon,
        std::string_view clip_path, WeaponCycle& cycle, IsMounted&& is_mounted)
    {
        constexpr auto weapon_base = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C");
        auto* base = reflect::find<U::UClass>(weapon_base);
        if (!reflect::live(rig) || !base || !weapon || !weapon->IsChildOf(base)) return false;
        auto* defaults = weapon->GetClassDefaultObject().Get();
        U::UObject* clip{};
        bool reload{};
        for (const auto* field : {STR("Reload_Wet_Anim"), STR("Reload_Dry_Anim"), STR("Anim_Primary")})
        {
            auto* authored = object(defaults, field);
            if (is_a(authored, cycle_animation_path) && RC::to_utf8_string(authored->GetPathName()) == clip_path)
            {
                clip = authored;
                reload = std::wstring_view{field} != STR("Anim_Primary");
                break;
            }
        }
        auto* skeleton = object(clip, STR("Skeleton"));
        auto* skin = object(rig, STR("SkinnedAsset"));
        if (!skeleton || !is_a(skin, STR("/Script/Engine.SkeletalMesh")) ||
            object(skin, STR("Skeleton")) != skeleton) return false;
        const U::FWeakObjectPtr live_rig{rig}, live_skin{skin}, live_clip{clip}, live_listener{listener};
        const auto ready = [&] {
            return live_rig.Get() == rig && live_skin.Get() == skin && live_clip.Get() == clip &&
                live_listener.Get() == listener && object(rig, STR("SkinnedAsset")) == skin && is_mounted();
        };
        reflect::Call length_query{clip, STR("/Script/Engine.AnimationAsset:GetPlayLength"), 1, sizeof(float)};
        auto* length_out = length_query.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!length_out) return false;
        length_query.invoke(clip);
        const auto length = length_out->GetPropertyValueInContainer(length_query.data.data());
        if (!std::isfinite(length) || length <= 0.f || length > 5.f) return false;
        auto sounds = reload ? reload_sounds(clip, length) : std::vector<CycleSound>{};
        auto* attenuation = sounds.empty() ? nullptr : reflect::find(cycle_attenuation_path);
        if (!sounds.empty() && !attenuation)
            attenuation = U::FSoftObjectPath{U::FString{cycle_attenuation_path}}.TryLoad();
        // Asset loading can outlive the attachment while both objects stay live.
        if (!ready()) return false;

        Call mode{rig, STR("/Script/Engine.SkeletalMeshComponent:SetAnimationMode"), 2};
        if (!mode.byte(STR("InAnimationMode"), 1) || !mode.boolean(STR("bForceInitAnimScriptInstance"), false))
            return false;
        stop_weapon_cycle(rig, cycle);
        if (!ready()) return false;
        auto* pawn = U::Cast<U::AActor>(reflect::owner(rig));
        // The mode setter can replace the current animation instance.
        if (!silverfish::resident_avatar_view::keep_animation_updates_on_game_thread(rig, pawn) || !mode.run() || !ready() ||
            !silverfish::resident_avatar_view::keep_animation_updates_on_game_thread(rig, pawn)) return false;
        auto* instance = cycle_instance(rig);
        const U::FWeakObjectPtr live_instance{instance};
        const auto owns_clip = [&] {
            return ready() && instance && live_instance.Get() == instance &&
                cycle_instance(rig) == instance && object(instance, STR("CurrentAsset")) == clip;
        };
        Call set{rig, STR("/Script/Engine.SkeletalMeshComponent:SetAnimation"), 1};
        // Stop and the initial seek can change the active stock animation.
        // Change the component tick settings only while this cycle still owns it.
        if (!instance || !set.reference(STR("NewAnimToPlay"), clip) || !set.run() || !owns_clip() ||
            !reflect::invoke_empty(rig, STR("/Script/Engine.SkeletalMeshComponent:Stop")) || !owns_clip() ||
            !cycle_seek(rig, pawn, 0.f) || !owns_clip()) return false;
        auto* option = cycle_tick_option(rig);
        if (!option) return false;
        cycle = {listener, clip, is_a(attenuation, cycle_attenuation_type) ? attenuation : nullptr,
            skin, instance, rig, pawn, Clock::now(),
            length, std::move(sounds), 0, *option->ContainerPtrToValuePtr<std::uint8_t>(rig), reload};
        *option->ContainerPtrToValuePtr<std::uint8_t>(rig) = 0;
        if (cycle_tick(rig, true)) return true;
        stop_weapon_cycle(rig, cycle);
        return false;
    }
