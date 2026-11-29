    constexpr auto drum_particle_path = STR("/Game/Assets/PFX/NI_FireMolotov.NI_FireMolotov");
    constexpr auto drum_particle_type = STR("/Script/Niagara.NiagaraSystem");
    constexpr auto drum_component_type = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto drum_vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto drum_rotation_type = STR("/Script/CoreUObject.Rotator");
    constexpr std::size_t drum_fields_limit = 4, drum_parts_limit = 64, drum_field_bytes = 6400;
    constexpr std::uint32_t drum_revision_limit = 2147483647;

    struct PublishedDrumFire
    {
        DrumFire source;
        std::array<U::FWeakObjectPtr, drum_parts_limit> particles;
        std::size_t next_particle{};
        std::uint32_t id{};
        std::array<double, 2> center{};
    };

    struct HostDrumFire
    {
        U::FWeakObjectPtr world;
        std::array<PublishedDrumFire, drum_fields_limit> fields;
        Clock::time_point next_sample;
        std::uint32_t revision{}, next_id{};
        std::string content, row;
    };

    struct DrumParticleView
    {
        std::uint64_t id{};
        std::array<double, 2> center;
        std::array<double, 9> transform;
        bool operator==(const DrumParticleView&) const = default;
    };

    struct RenderedDrumParticle
    {
        U::FWeakObjectPtr component;
        DrumParticleView view;
    };

    struct GuestDrumFire
    {
        U::FWeakObjectPtr world, pawn, asset;
        std::string visit;
        std::uint32_t revision{};
        Clock::time_point expires{}, next_render{};
        std::vector<DrumParticleView> wanted;
        std::vector<RenderedDrumParticle> rendered;
        bool settled{};
    };

    thread_local HostDrumFire host_ground_fire;
    thread_local GuestDrumFire guest_ground_fire;

    template <typename T>
    bool parse_drum_number(std::string_view text, T& value)
    {
        if (text.empty() || text.size() > 15 ||
            !std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || c == '.' || c == '-'; }))
            return false;
        const auto last = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), last, value);
        return parsed.ec == std::errc{} && parsed.ptr == last;
    }

    std::string_view drum_column(std::string_view& line, char delimiter)
    {
        const auto end = line.find(delimiter);
        const auto first = line.substr(0, end);
        line = end == line.npos ? std::string_view{} : line.substr(end + 1);
        return first;
    }

    bool valid_drum_transform(const std::array<double, 9>& pose)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
            if (!(std::abs(pose[axis]) <= 1e7 && std::abs(pose[axis + 3]) <= 360 &&
                pose[axis + 6] >= .001 && pose[axis + 6] <= 10))
                return false;
        return true;
    }

    const std::string& sample_resident_drum_fire(U::UWorld* world)
    {
        auto& state = host_ground_fire;
        if (state.world.Get() != world)
        {
            state = {};
            state.world = world;
        }
        const auto now = Clock::now();
        if (now < state.next_sample) return state.row;
        state.next_sample = now + std::chrono::milliseconds(100);

        for (auto& field : state.fields)
            if (!field.source.actor.Get()) field = {};
        for (auto& fire : drum_fires)
        {
            auto* actor = U::Cast<U::AActor>(fire.actor.Get());
            if (!actor || fire.world.Get() != world)
            {
                fire = {};
                continue;
            }
            auto slot = std::ranges::find_if(state.fields, [](const auto& field) { return !field.id; });
            const auto position = actor->K2_GetActorLocation();
            if (slot != state.fields.end() && state.next_id < drum_revision_limit &&
                std::abs(position.X()) <= 1e7 && std::abs(position.Y()) <= 1e7)
            {
                slot->source = fire;
                slot->id = ++state.next_id;
                slot->center = {position.X(), position.Y()};
            }
            fire = {};
        }
        if (!state.revision && !state.next_id) return state.row;
        std::string content;
        for (auto& field : state.fields)
        {
            const auto particles = field.id ? sample_drum_particles(field.source) : std::nullopt;
            if (!particles || particles->empty()) continue;
            std::string parts;
            for (const auto& particle : *particles)
            {
                auto* component = particle.component.Get();
                if (!component || !valid_drum_transform(particle.transform)) continue;
                const auto seen = std::ranges::find_if(field.particles, [component](const auto& weak) {
                    return weak.Get() == component;
                });
                auto index = static_cast<std::size_t>(seen - field.particles.begin());
                if (index == field.particles.size())
                {
                    if (field.next_particle == field.particles.size()) continue;
                    index = field.next_particle++;
                    field.particles[index] = particle.component;
                }
                const auto& [x, y, z, pitch, yaw, roll, sx, sy, sz] = particle.transform;
                std::array<char, 160> text{};
                const auto size = std::snprintf(text.data(), text.size(),
                    "%zu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f", index + 1, x, y, z, pitch, yaw, roll, sx, sy, sz);
                if (size <= 0 || static_cast<std::size_t>(size) >= text.size()) continue;
                if (!parts.empty()) parts.push_back(';');
                parts.append(text.data(), size);
            }
            if (parts.empty()) continue;
            std::array<char, 64> header{};
            const auto size = std::snprintf(header.data(), header.size(), "%u|%.3f,%.3f|", field.id, field.center[0], field.center[1]);
            if (size <= 0 || static_cast<std::size_t>(size) >= header.size() || size + parts.size() > drum_field_bytes)
                continue;
            content.push_back('\t');
            content.append(header.data(), size).append(parts);
        }
        if (content != state.content && state.revision < drum_revision_limit)
        {
            state.content = std::move(content);
            state.row = "native-drum-fire-host\t" + std::to_string(++state.revision) + state.content + "\n";
        }
        return state.row;
    }

    bool parse_resident_drum_fire(std::string_view body, std::vector<DrumParticleView>& wanted)
    {
        if (body == "-") return true;
        if (body.empty() || body.back() == '~' || body.size() > drum_fields_limit * (drum_field_bytes + 1)) return false;
        std::vector<std::uint32_t> fields;
        while (!body.empty())
        {
            auto field = drum_column(body, '~');
            if (fields.size() == drum_fields_limit || field.empty() || field.size() > drum_field_bytes)
                return false;
            std::uint32_t field_id{};
            if (!parse_drum_number(drum_column(field, '|'), field_id) || !field_id || field_id > drum_revision_limit ||
                std::ranges::find(fields, field_id) != fields.end()) return false;
            fields.push_back(field_id);
            auto center = drum_column(field, '|');
            if (center.empty() || center.back() == ',') return false;
            std::array<double, 2> center_xy{};
            for (auto& axis : center_xy)
                if (!parse_drum_number(drum_column(center, ','), axis) || std::abs(axis) > 1e7) return false;
            if (!center.empty() || field.empty() || field.back() == ';') return false;
            std::array<bool, drum_parts_limit> seen{};
            while (!field.empty())
            {
                auto part = drum_column(field, ';');
                if (part.empty() || part.back() == ',') return false;
                std::uint32_t number{};
                if (!parse_drum_number(drum_column(part, ','), number) || !number || number > drum_parts_limit ||
                    seen[number - 1]) return false;
                seen[number - 1] = true;
                DrumParticleView particle{static_cast<std::uint64_t>(field_id) * 128 + number, center_xy, {}};
                for (auto& value : particle.transform)
                    if (!parse_drum_number(drum_column(part, ','), value)) return false;
                if (!part.empty() || !valid_drum_transform(particle.transform)) return false;
                wanted.push_back(particle);
            }
        }
        return true;
    }

    void destroy_drum_projection(U::UObject* component)
    {
        if (!reflected::exact(component, drum_component_type)) return;
        reflected::Call destroy{component, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
        if (!destroy.object(STR("Object"), 0, STR("/Script/CoreUObject.Object"))) return;
        destroy.copy_at(0, reflected::owner(component));
        destroy.invoke(component);
    }

    void clear_guest_drum_fire()
    {
        for (const auto& rendered : guest_ground_fire.rendered)
            destroy_drum_projection(rendered.component.Get());
        guest_ground_fire = {};
    }

    U::UObject* load_drum_particles()
    {
        auto* asset = reflected::find(drum_particle_path);
        if (reflected::exact(asset, drum_particle_type)) return asset;
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!reflected::exact(registry, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        auto& typed = *static_cast<U::UAssetRegistry*>(registry);
        auto entry = typed.GetAssetByObjectPath(U::FName{drum_particle_path, U::FNAME_Add});
        asset = entry.PackageName().IsNone() ? nullptr : U::UAssetRegistryHelpers::GetAsset(entry);
        return reflected::exact(asset, drum_particle_type) && asset->GetPathName() == drum_particle_path ? asset : nullptr;
    }

    bool position_drum_particles(U::UObject* component, const DrumParticleView& view)
    {
        if (!reflected::exact(component, drum_component_type)) return false;
        const auto set_center_path = STR("/Script/Niagara.NiagaraComponent:SetVariableVec2");
        constexpr auto vector_offset = (sizeof(U::FName) + 7) & ~std::size_t{7};
        reflected::Call center{component, set_center_path, 2, vector_offset + sizeof(view.center)};
        if (!center.param<U::FNameProperty>(STR("InVariableName"), 0, sizeof(U::FName)) ||
            !center.structure(STR("InValue"), vector_offset, sizeof(view.center), STR("/Script/CoreUObject.Vector2D")))
            return false;
        static const U::FName center_name{STR("User.Center"), U::FNAME_Add};
        center.copy_at(0, center_name);
        center.copy_at(vector_offset, view.center);
        center.invoke(component);
        return true;
    }

    bool move_drum_projection(U::UObject* component, const DrumParticleView& view)
    {
        constexpr auto path = STR("/Script/Engine.SceneComponent:K2_SetWorldLocationAndRotation");
        auto* function = reflected::find<U::UFunction>(path);
        auto* scene = reflected::find<U::UClass>(STR("/Script/Engine.SceneComponent"));
        if (!reflected::exact(component, drum_component_type) || !function || !scene ||
            function->GetOuterPrivate() != scene || !component->IsA(scene) || function->GetNumParms() != 5 ||
            function->GetParmsSize() != 0x131 || function->GetReturnProperty() ||
            !function->HasAnyFunctionFlags(U::FUNC_Native) || function->HasAnyFunctionFlags(U::FUNC_Net)) return false;
        const auto axis = [function](const U::TCHAR* name, int offset, int size, const U::TCHAR* path) {
            auto* field = reflected::field<U::FStructProperty>(function, name);
            return field && field->GetOffset_Internal() == offset && field->GetSize() == size &&
                field->GetStruct().Get() == reflected::find<U::UScriptStruct>(path) &&
                field->HasAnyPropertyFlags(U::CPF_Parm) ? field : nullptr;
        };
        const auto toggle = [function](const U::TCHAR* name, int offset) {
            auto* field = reflected::field<U::FBoolProperty>(function, name);
            return field && field->GetOffset_Internal() == offset && field->HasAnyPropertyFlags(U::CPF_Parm) ? field : nullptr;
        };
        auto* hit = axis(STR("SweepHitResult"), 0x38, 0xf8, STR("/Script/Engine.HitResult"));
        auto* teleport = toggle(STR("bTeleport"), 0x130);
        reflected::Call scale{component, STR("/Script/Engine.SceneComponent:SetWorldScale3D"), 1, 24};
        if (!axis(STR("NewLocation"), 0, 24, drum_vector_type) || !axis(STR("NewRotation"), 0x18, 24, drum_rotation_type) ||
            !hit || !hit->HasAnyPropertyFlags(U::CPF_OutParm) || !toggle(STR("bSweep"), 0x30) || !teleport ||
            !scale.structure(STR("NewScale"), 0, 24, drum_vector_type)) return false;
        alignas(16) std::array<std::byte, 0x140> parameters{};
        hit->InitializeValue_InContainer(parameters.data());
        std::memcpy(parameters.data(), view.transform.data(), 48);
        teleport->SetPropertyValueInContainer(parameters.data(), true);
        component->ProcessEvent(function, parameters.data());
        hit->DestroyValue_InContainer(parameters.data());
        if (!reflected::exact(component, drum_component_type)) return false;
        scale.copy_at(0, std::array{view.transform[6], view.transform[7], view.transform[8]});
        scale.invoke(component);
        return position_drum_particles(component, view);
    }

    U::UObject* spawn_drum_projection(U::UObject* pawn, U::UObject* asset, const DrumParticleView& view)
    {
        auto* library = reflected::find(STR("/Script/Niagara.Default__NiagaraFunctionLibrary"));
        reflected::Call spawn{library, STR("/Script/Niagara.NiagaraFunctionLibrary:SpawnSystemAtLocation"), 10, 0x68, true};
        const auto* pool = spawn.param<U::FEnumProperty>(STR("PoolingMethod"), 0x5a, 1);
        if (!spawn.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !spawn.object(STR("SystemTemplate"), 8, drum_particle_type) ||
            !spawn.structure(STR("Location"), 0x10, 24, drum_vector_type) ||
            !spawn.structure(STR("Rotation"), 0x28, 24, drum_rotation_type) ||
            !spawn.structure(STR("Scale"), 0x40, 24, drum_vector_type) ||
            !spawn.set_bool(STR("bAutoDestroy"), 0x58, true) || !spawn.set_bool(STR("bAutoActivate"), 0x59, false) ||
            !pool || pool->GetEnum().Get() != reflected::find<U::UEnum>(STR("/Script/Niagara.ENCPoolMethod")) ||
            !spawn.set_bool(STR("bPreCullCheck"), 0x5b, false) ||
            !spawn.object(STR("ReturnValue"), 0x60, drum_component_type, true)) return nullptr;
        spawn.copy_at(0, pawn);
        spawn.copy_at(8, asset);
        for (std::size_t axis = 0; axis < 3; ++axis)
            spawn.copy_at(0x10 + axis * 24, std::array{view.transform[axis * 3], view.transform[axis * 3 + 1], view.transform[axis * 3 + 2]});
        spawn.invoke(library);
        auto* created = spawn.output(0x60);
        reflected::Call activate{created, STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
        if (reflected::exact(created, drum_component_type) && reflected::object_field(created, STR("Asset")) == asset &&
            activate.set_bool(STR("bReset"), 0, false) && position_drum_particles(created, view))
        {
            activate.invoke(created);
            return created;
        }
        destroy_drum_projection(created);
        return nullptr;
    }

    void maintain_guest_drum_fire(U::UWorld* world, U::UObject* pawn)
    {
        auto& view = guest_ground_fire;
        if (view.visit.empty()) return;
        if (view.world.Get() != world || view.pawn.Get() != pawn || !reflected::live_actor(pawn, world))
        {
            clear_guest_drum_fire();
            return;
        }
        const auto now = Clock::now();
        if (now < view.next_render || (view.settled && (view.wanted.empty() || now < view.expires))) return;
        view.next_render = now + std::chrono::milliseconds(50);
        if (now >= view.expires) view.wanted.clear();
        std::size_t budget = 4;
        for (auto row = view.rendered.begin(); row != view.rendered.end();)
        {
            auto* component = row->component.Get();
            if (!component)
            {
                row = view.rendered.erase(row);
                continue;
            }
            const auto wanted = std::ranges::find(view.wanted, row->view.id, &DrumParticleView::id);
            if (budget && (wanted == view.wanted.end() || *wanted != row->view))
            {
                --budget;
                if (wanted == view.wanted.end())
                {
                    reflected::invoke_empty(component, STR("/Script/Engine.ActorComponent:Deactivate"));
                    row = view.rendered.erase(row);
                    continue;
                }
                if (move_drum_projection(component, *wanted)) row->view = *wanted;
            }
            ++row;
        }
        if (!budget || view.wanted.empty())
        {
            view.settled = view.wanted.empty() && view.rendered.empty();
            return;
        }
        auto* asset = view.asset.Get();
        if (!asset)
        {
            asset = load_drum_particles();
            if (!asset)
            {
                view.next_render = now + std::chrono::seconds(1);
                return;
            }
            view.asset = asset;
        }
        for (const auto& wanted : view.wanted)
        {
            if (!budget) break;
            if (std::ranges::any_of(view.rendered, [&](const auto& row) { return row.view.id == wanted.id; })) continue;
            --budget;
            if (auto* component = spawn_drum_projection(pawn, asset, wanted))
                view.rendered.push_back({component, wanted});
            else
            {
                view.next_render = now + std::chrono::milliseconds(250);
                break;
            }
        }
        view.settled = view.wanted.size() == view.rendered.size() && std::ranges::all_of(view.rendered, [&](const auto& row) {
            return std::ranges::find(view.wanted, row.view) != view.wanted.end();
        });
    }
