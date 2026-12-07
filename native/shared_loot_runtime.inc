    namespace
    {
        using RuntimeClock = std::chrono::steady_clock;
        using RuntimeSeat = session_observation::Seat;
        constexpr double crate_marker_height = 458752.;
        constexpr unsigned crate_marker_limit = 65535;
        constexpr std::size_t crate_runtime_limit = 256;
        constexpr auto marker_class = STR("/Script/Engine.TargetPoint");

        struct RuntimeCrateCandidate
        {
            Unreal::FWeakObjectPtr object;
            RuntimeClock::time_point earliest, expires;
        };

        struct RuntimeCrateBinding
        {
            Unreal::FWeakObjectPtr actor, marker, level;
            Unreal::UObject* address{};
            std::string name;
            bool streamed{};
        };

        struct ObservedPlacement
        {
            struct Presentation
            {
                Unreal::FWeakObjectPtr save, previous;
                std::optional<double> lid;
                JunkSlots junk;
                bool first_roll{};
            };
            Unreal::FWeakObjectPtr actor, level;
            bool streamed{}, timed{};
            const authored_loot::Profile* vehicle{};
            std::size_t slots{};
            RuntimeClock::time_point retry_at{};
            std::optional<Presentation> pending;
        };

        struct RuntimeCrates
        {
            Unreal::FWeakObjectPtr world, driver, server, base, marker_type;
            RuntimeSeat seat{};
            std::string visit, area;
            bool ready{}, censused{};
            RuntimeClock::time_point next_sample{};
            std::deque<RuntimeCrateCandidate> pending;
            std::deque<Unreal::FWeakObjectPtr> retiring;
            std::deque<std::string> ended;
            std::unordered_map<unsigned, RuntimeCrateBinding> ids;
            std::unordered_map<Unreal::UObject*, unsigned> actors;
            std::unordered_map<std::string, ObservedPlacement> placements;
        };

        thread_local RuntimeCrates runtime_crates;
        thread_local Unreal::FWeakObjectPtr runtime_serial_world;
        thread_local unsigned runtime_serial{};
        std::array runtime_crate_hooks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};

        bool runtime_scope(Unreal::UWorld* world)
        {
            auto* driver = runtime_crates.driver.Get();
            auto* server = runtime_crates.server.Get();
            return runtime_crates.ready && live(world) && world == runtime_crates.world.Get() && live(driver) &&
                object_field(world, STR("NetDriver")) == driver && object_field(driver, STR("World")) == world &&
                field<Unreal::FObjectProperty>(driver, STR("ServerConnection")) &&
                object_field(driver, STR("ServerConnection")) == server &&
                (runtime_crates.seat == RuntimeSeat::host ? !server : live(server) &&
                    object_field(server, STR("Driver")) == driver);
        }

        unsigned crate_marker_number(Unreal::UObject* actor, Unreal::UWorld* world, bool host)
        {
            if (!live(actor) || !runtime_crates.marker_type.Get() || actor->GetClassPrivate() != runtime_crates.marker_type.Get() ||
                actor->HasAnyFlags(Unreal::RF_WasLoaded) || actor->GetWorld() != world ||
                !read_bool(actor, STR("bActorIsBeingDestroyed"), false)) return 0;
            auto* role = field<Unreal::FByteProperty>(actor, STR("Role"));
            if (!role || role->GetPropertyValueInContainer(actor) != (host ? 3 : 1)) return 0;
            const double offset = static_cast<Unreal::AActor*>(actor)->K2_GetActorLocation().Z() - crate_marker_height;
            if (!std::isfinite(offset)) return 0;
            const auto ordinal = std::round(offset);
            return ordinal >= 1. && ordinal <= crate_marker_limit && std::abs(offset - ordinal) < .25
                ? static_cast<unsigned>(ordinal) : 0;
        }

        bool runtime_crate_visible(Unreal::UObject* actor, Unreal::UWorld* world, bool host)
        {
            auto* role = field<Unreal::FByteProperty>(actor, STR("Role"));
            return live(actor) && runtime_crates.base.Get() && actor->IsA(static_cast<Unreal::UClass*>(runtime_crates.base.Get())) &&
                !actor->HasAnyFlags(Unreal::RF_WasLoaded) && read_bool(actor, STR("bActorIsBeingDestroyed"), false) &&
                role && role->GetPropertyValueInContainer(actor) == (host ? 3 : 1) &&
                crate_level_world(static_cast<Unreal::AActor*>(actor)) == world &&
                native_zone::visible_actor_level(static_cast<Unreal::AActor*>(actor), world);
        }

        void destroy_runtime_marker(Unreal::UObject* marker, Unreal::UWorld* world)
        {
            if (crate_marker_number(marker, world, true)) static_cast<Unreal::AActor*>(marker)->K2_DestroyActor();
        }

        void enqueue_runtime_crate(Unreal::AActor* actor);

        void release_runtime_binding(unsigned number, bool reacquire = false)
        {
            auto& registry = runtime_crates;
            const auto entry = registry.ids.find(number);
            if (entry == registry.ids.end()) return;
            if (registry.seat == RuntimeSeat::host)
            {
                if (registry.ended.size() == crate_runtime_limit) registry.ended.pop_front();
                registry.ended.push_back(entry->second.name);
                if (registry.retiring.size() < crate_runtime_limit) registry.retiring.push_back(entry->second.marker);
            }
            const auto marker = entry->second.marker;
            registry.actors.erase(entry->second.address);
            runtime_index.erase(entry->second.address);
            registry.ids.erase(entry);
            if (reacquire && registry.seat == RuntimeSeat::guest)
                enqueue_runtime_crate(Unreal::Cast<Unreal::AActor>(marker.Get()));
        }

        void enqueue_runtime_crate(Unreal::AActor* actor)
        {
            auto& registry = runtime_crates;
            if (!Unreal::IsInGameThreadRaw() || !registry.ready || !live(actor) ||
                actor->HasAnyFlags(Unreal::RF_WasLoaded) || registry.pending.size() >= crate_runtime_limit) return;
            const bool host = registry.seat == RuntimeSeat::host;
            if (host ? !registry.base.Get() || !actor->IsA(static_cast<Unreal::UClass*>(registry.base.Get()))
                     : actor->GetClassPrivate() != registry.marker_type.Get()) return;
            auto* world = static_cast<Unreal::UWorld*>(registry.world.Get());
            if (!world || crate_level_world(actor) != world ||
                (!host && !crate_marker_number(actor, world, false)) ||
                std::ranges::any_of(registry.pending, [actor](const auto& queued) { return queued.object.Get() == actor; }))
                return;
            if (const auto present = registry.actors.find(actor); present != registry.actors.end())
            {
                if (registry.ids.at(present->second).actor.Get() == actor) return;
                release_runtime_binding(present->second);
            }
            const auto now = RuntimeClock::now();
            registry.pending.push_back({actor, now, now + std::chrono::seconds(12)});
        }

        bool bind_runtime_candidate(Unreal::AActor* candidate, Unreal::UWorld* world)
        {
            auto& registry = runtime_crates;
            const bool host = registry.seat == RuntimeSeat::host;
            auto* actor = host ? static_cast<Unreal::UObject*>(candidate) : object_field(candidate, STR("Owner"));
            if (!runtime_crate_visible(actor, world, host)) return false;
            auto* level = static_cast<Unreal::AActor*>(actor)->GetLevel();
            const bool streamed = level != object_field(world, STR("PersistentLevel"));
            if (registry.actors.contains(actor) || registry.ids.size() >= crate_runtime_limit) return true;
            const auto* family = container_family(actor->GetClassPrivate());
            if (!family) return true;
            const unsigned number = host ? runtime_serial + 1 : crate_marker_number(candidate, world, false);
            if (!number || number > crate_marker_limit || registry.ids.contains(number)) return false;
            auto* offered = field<Unreal::FBoolProperty>(actor, STR("GuaranteeSpawn"));
            if (!offered) return true;
            authored_loot::Profile shape{};
            shape.stock_class = family;
            shape.discovery_index = 1;
            shape.runtime_id = static_cast<std::uint16_t>(number);
            shape.guarantee_spawn = offered->GetPropertyValueInContainer(actor);
            if (!check_crate_settings(actor, &shape)) return false;
            auto* marker = candidate;
            if (host)
            {
                namespace reflection = weather_reflection;
                const Unreal::FWeakObjectPtr source{actor};
                if (!read_bool(actor, STR("bReplicates"), true))
                {
                    reflection::Call replicate{actor, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
                    if (!replicate.set_bool(STR("bInReplicates"), 0, true)) return false;
                    replicate.invoke(actor);
                }
                if (source.Get() != actor || !read_bool(actor, STR("bReplicates"), true)) return false;
                marker = native_stock_actor_reference::spawn(world, static_cast<Unreal::AActor*>(actor), crate_marker_height + number);
                if (!marker || source.Get() != actor || !native_stock_actor_reference::publish(marker))
                {
                    destroy_runtime_marker(marker, world);
                    return false;
                }
            }
            const auto* profile = bind_runtime_crate(actor, world, static_cast<std::uint16_t>(number));
            auto name = profile ? resident_container_name(actor, *profile) : std::string{};
            if (name.empty() || name.size() > max_container_identity)
            {
                if (host) destroy_runtime_marker(marker, world);
                if (profile) runtime_index.erase(actor);
                return true;
            }
            if (host) runtime_serial = number;
            registry.ids.emplace(number, RuntimeCrateBinding{actor, marker, level, actor, std::move(name), streamed});
            registry.actors.emplace(actor, number);
            return true;
        }

        void install_runtime_crate_hooks()
        {
            runtime_crate_hooks[0] = Hook::RegisterBeginPlayPostCallback(
                [](Iteration&, Unreal::AActor* actor)
                {
                    if (!Unreal::IsInGameThreadRaw()) return;
                    auto& registry = runtime_crates;
                    if (!live(actor) || !actor->HasAnyFlags(Unreal::RF_WasLoaded))
                    {
                        enqueue_runtime_crate(actor);
                        return;
                    }
                    auto* base = Unreal::Cast<Unreal::UClass>(registry.base.Get());
                    auto* world = Unreal::Cast<Unreal::UWorld>(registry.world.Get());
                    if (registry.placements.empty() || !base || !actor->IsA(base) || !runtime_scope(world) ||
                        crate_level_world(actor) != world) return;
                    const auto* profile = resident_crate_profile(actor, world);
                    if (!profile || !profile->discovery_index) return;
                    const auto name = resident_container_name(actor, *profile);
                    if (registry.placements.contains(name)) remember_resident_placement(world, actor, *profile, name);
                },
                {false, false, owner, STR("Observe stock runtime crate births")});
            runtime_crate_hooks[1] = Hook::RegisterProcessEventPostCallback(
                [](const Iteration& call, Unreal::UObject* actor, Unreal::UFunction* function, void*)
                {
                    if (!runtime_crates.ready || runtime_crates.seat != RuntimeSeat::guest || !function ||
                        call.OriginalFunctionCallPrevented() ||
                        function->GetFName() != Unreal::FName{STR("OnRep_Owner"), Unreal::FNAME_Find} ||
                        !live(actor) || actor->GetClassPrivate() != runtime_crates.marker_type.Get() ||
                        function != find<Unreal::UFunction>(STR("/Script/Engine.Actor:OnRep_Owner"))) return;
                    enqueue_runtime_crate(static_cast<Unreal::AActor*>(actor));
                }, {false, false, owner, STR("Observe replicated stock crate owner references")});
            runtime_crate_hooks[2] = Hook::RegisterEndPlayPreCallback(
                [](Iteration&, Unreal::AActor* actor, Unreal::EEndPlayReason reason)
                {
                    auto& registry = runtime_crates;
                    if (!Unreal::IsInGameThreadRaw() || !registry.ready) return;
                    const auto binding = registry.actors.find(actor);
                    if (binding == registry.actors.end()) return;
                    const auto& entry = registry.ids.at(binding->second);
                    if (registry.seat == RuntimeSeat::host && entry.streamed &&
                        reason == Unreal::EEndPlayReason::RemovedFromWorld)
                        return; // The loaded-level readback distinguishes hiding from an actual unload.
                    release_runtime_binding(binding->second, entry.streamed);
                }, {false, false, owner, STR("Retire stock runtime crate identities")});
        }
    }

    static std::string resident_container_name(Unreal::UObject* actor, const authored_loot::Profile& profile)
    {
        if (!profile.discovery_index) return RC::to_utf8_string(actor->GetFullName());
        const std::basic_string_view<Unreal::TCHAR> stock{profile.stock_class->actor_class}, world{profile.world};
        const auto delimiter = stock.rfind(STR('.'));
        if (delimiter == stock.npos) return {};
        auto type = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
        auto name = RC::to_utf8_string(stock.substr(delimiter + 1)) + " " + type + " ";
        if (!profile.runtime_id)
        {
            auto* placed = static_cast<Unreal::AActor*>(actor);
            auto* parent = crate_level_world(placed);
            if (!live(parent)) return {};
            if (placed->GetLevel() != object_field(parent, STR("PersistentLevel")))
                name += session_observation::world_package(parent) + '|';
            return name + RC::to_utf8_string(actor->GetPathName());
        }
        const auto parent_package = RC::to_utf8_string(world.substr(0, world.find(STR('.'))));
        name += "runtime:" + parent_package + ":" + std::to_string(profile.runtime_id);
        auto* level = static_cast<Unreal::AActor*>(actor)->GetLevel();
        if (level != object_field(runtime_crates.world.Get(), STR("PersistentLevel")))
        {
            if (!live(level)) return {};
            const auto path = RC::to_utf8_string(level->GetPathName());
            constexpr std::string_view suffix = ":PersistentLevel";
            if (!path.ends_with(suffix)) return {};
            const auto object = std::string_view{path}.substr(0, path.size() - suffix.size());
            const auto package = object.substr(0, object.find('.'));
            if (!content_paths::object_path(object, 512) || !world_path::package(package) || package == parent_package)
                return {};
            name.append("|").append(path);
        }
        return name;
    }

    static void remember_resident_placement(Unreal::UWorld* world, Unreal::AActor* actor,
        const authored_loot::Profile& profile, std::string_view name)
    {
        if (!profile.discovery_index || profile.runtime_id || name.empty() || !runtime_scope(world)) return;
        auto& observed = runtime_crates.placements;
        auto key = std::string{name};
        if (observed.size() >= crate_runtime_limit && !observed.contains(key))
        {
            const auto absent = std::ranges::find_if(observed, [](const auto& row) {
                return !row.second.actor.Get() && !row.second.pending;
            });
            if (absent == observed.end()) return;
            observed.erase(absent);
        }
        auto* level = actor->GetLevel();
        const bool streamed = level != object_field(world, STR("PersistentLevel"));
        auto& entry = observed[std::move(key)];
        entry.actor = actor;
        entry.level = level;
        entry.streamed = streamed;
        entry.timed = streamed && crate_replenish_mode(actor) == 1;
        entry.vehicle = is_resident_vehicle(profile) ? &profile : nullptr;
        entry.slots = profile.stock_class->slots;
        entry.retry_at = {};
        if (!entry.timed && entry.pending && !entry.pending->first_roll) entry.pending.reset();
    }

    static Unreal::FName detached_crate_flag(std::string_view name, Unreal::EFindName find_name)
    {
        if (name.size() > max_container_identity || !name.contains('|')) return {};
        const auto key = STR("SFCoopPendingCrate|") + RC::to_wstring(name);
        return Unreal::FName{key.c_str(), find_name};
    }

    static bool restore_detached_crate_roll(Unreal::UWorld* world, Unreal::UObject* save, std::string_view name)
    {
        if (!runtime_scope(world) || runtime_crates.seat != RuntimeSeat::host ||
            object_field(object_field(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) != save) return false;
        auto& placements = runtime_crates.placements;
        const auto key = std::string{name};
        const auto observed = placements.find(key);
        if (observed != placements.end() && observed->second.pending && observed->second.pending->first_roll)
            return observed->second.pending->save.Get() == save;
        const auto flag = detached_crate_flag(name, Unreal::FNAME_Find);
        resident_wallet::detail::Flags flags;
        if (flag.IsNone() || !flags.bind(save)) return false;
        const auto value = flags.read(flag);
        if (!value || (observed == placements.end() && placements.size() >= crate_runtime_limit)) return false;
        auto& placement = placements[key];
        placement.streamed = true;
        const auto lid = *value ? std::optional<double>{*value / 1000000.} : std::nullopt;
        placement.pending.emplace(ObservedPlacement::Presentation{save, {}, lid, {}, true});
        return true;
    }

    CrateReplenishment streamed_crate_roll_status(Unreal::UWorld* world, Unreal::UObject* save, std::string_view name)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(world)) return CrateReplenishment::unavailable;
        if (restore_detached_crate_roll(world, save, name)) return CrateReplenishment::retained;
        const auto known = runtime_crates.placements.find(std::string{name});
        const bool observed = runtime_scope(world) && runtime_crates.seat == RuntimeSeat::host &&
            known != runtime_crates.placements.end();
        const auto key = named_crate_activation(session_observation::world_package(world), name);
        const auto status = read_streamed_crate_roll(world, save, key);
        if (status != CrateReplenishment::expired) return status;
        if (!observed) return CrateReplenishment::unavailable;
        return known->second.timed ? status : CrateReplenishment::retained;
    }

    std::size_t timed_crate_rollover_capacity(Unreal::UWorld* world, Unreal::UObject* save,
        std::string_view name, std::optional<double> angle)
    {
        if (streamed_crate_roll_status(world, save, name) != CrateReplenishment::expired) return 0;
        const auto& placement = runtime_crates.placements.at(std::string{name});
        if ((placement.vehicle != nullptr) != angle.has_value() ||
            (angle && !vehicle_roll_valid(*placement.vehicle, *angle))) return 0;
        return placement.slots;
    }

    std::string_view activate_timed_crate_rollover(Unreal::UWorld* world, Unreal::UObject* save,
        std::string_view name, std::optional<double> angle, const JunkSlots& junk)
    {
        if (!timed_crate_rollover_capacity(world, save, name, angle)) return "native_loot_replenishment_pending";
        const auto key = named_crate_activation(session_observation::world_package(world), name);
        const TemporaryActivations activations{field<Unreal::FArrayProperty>(save, STR("TempActivations"))};
        if (!activations || key.empty()) return "native_loot_replenishment_pending";
        auto rows = activations.rows(save);
        const auto count = rows.Num();
        if (count < 0 || count >= TemporaryActivations::max_count || activations.find(rows, key) >= 0)
            return "native_loot_replenishment_pending";
        // Resolve_Respawn will read this exact stock key when the host loads the room.
        const auto added = rows.AddValue();
        activations.item->SetPropertyValue(rows.GetRawPtr(added), Unreal::FString{key});
        if (rows.Num() != count + 1 || activations.find(rows, key) != added)
            return "mutation_unverified_native_loot_rollover_activation";
        auto& placement = runtime_crates.placements.at(std::string{name});
        if (angle || std::ranges::any_of(junk, [](const auto& item) { return !item.empty(); }))
            placement.pending.emplace(ObservedPlacement::Presentation{save, placement.actor, angle, junk});
        else placement.pending.reset();
        return {};
    }

    static const authored_loot::StockClass* detached_crate_family(Unreal::UWorld* world, std::string_view name)
    {
        if (!Unreal::IsInGameThreadRaw() || !runtime_scope(world) || runtime_crates.seat != RuntimeSeat::host ||
            name.size() > max_container_identity) return nullptr;
        const auto family_end = name.find(' ');
        if (family_end == name.npos) return nullptr;
        const auto class_end = name.find(' ', family_end + 1);
        if (class_end == name.npos) return nullptr;
        const auto class_path = name.substr(family_end + 1, class_end - family_end - 1);
        const auto source = name.substr(class_end + 1);
        const auto separator = source.find('|');
        if (!content_paths::object_path(class_path, 512) || !class_path.ends_with("_C") ||
            separator == source.npos || source.substr(0, separator) != runtime_crates.area ||
            !native_zone::registered_streamed_actor_unavailable(world, source.substr(separator + 1))) return nullptr;

        const auto declared = name.substr(0, family_end);
        const auto stock = std::ranges::find_if(authored_loot::stock_classes, [declared](const auto* entry) {
            const std::basic_string_view<Unreal::TCHAR> path{entry->actor_class};
            return RC::to_utf8_string(path.substr(path.rfind(STR('.')) + 1)) == declared;
        });
        if (stock == authored_loot::stock_classes.end() || !discoverable_container_family(*stock, true)) return nullptr;
        auto* declared_type = find<Unreal::UClass>(RC::to_wstring(class_path).c_str());
        return !declared_type || container_family(declared_type, true) == *stock ? *stock : nullptr;
    }

    std::size_t detached_crate_capacity(Unreal::UWorld* world, std::string_view name, std::optional<double> angle)
    {
        const auto* stock = detached_crate_family(world, name);
        if (!stock) return 0;
        const bool vehicle = stock == &authored_loot::car_01 || stock == &authored_loot::car_02;
        if (vehicle != angle.has_value() ||
            (angle && !vehicle_roll_valid(authored_loot::Profile{.stock_class = stock}, *angle))) return 0;
        const auto& placements = runtime_crates.placements;
        return placements.size() < crate_runtime_limit || placements.contains(std::string{name}) ? stock->slots : 0;
    }

    std::size_t retained_detached_crate_capacity(Unreal::UWorld* world, Unreal::UObject* save, std::string_view name)
    {
        const auto* stock = detached_crate_family(world, name);
        return stock && streamed_crate_roll_status(world, save, name) == CrateReplenishment::retained ? stock->slots : 0;
    }

    std::string_view remember_detached_crate_roll(Unreal::UWorld* world, Unreal::UObject* save,
        std::string_view name, std::optional<double> angle, const JunkSlots& junk)
    {
        const auto capacity = detached_crate_capacity(world, name, angle);
        if (!capacity || !live(save) || object_field(object_field(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) != save)
            return "native_loot_outcome_crate_unavailable";
        const auto known = runtime_crates.placements.find(std::string{name});
        if (known != runtime_crates.placements.end() && known->second.timed && replenish_enabled(save) == true)
            return activate_timed_crate_rollover(world, save, name, angle, junk);
        const auto flag = detached_crate_flag(name, Unreal::FNAME_Add);
        resident_wallet::detail::Flags flags;
        if (flag.IsNone() || !flags.bind(save) || flags.read(flag)) return "native_loot_outcome_crate_unavailable";
        // Keep the accepted result on the in-memory stock save. A normal save
        // can carry it across visits even if no host actor has loaded yet.
        const auto value = angle ? static_cast<int>(std::lround(*angle * 1000000.)) : 0;
        if (!flags.write(flag, value)) return "mutation_unverified_native_loot_outcome_crate_flag";
        auto& placement = runtime_crates.placements[std::string{name}];
        placement.streamed = true;
        placement.slots = capacity;
        placement.pending.emplace(ObservedPlacement::Presentation{save, {}, angle, junk, true});
        return {};
    }

    static const authored_loot::Profile* resident_runtime_profile(Unreal::UObject* actor)
    {
        const auto& registry = runtime_crates;
        auto* world = static_cast<Unreal::UWorld*>(registry.world.Get());
        const auto known = registry.actors.find(actor);
        if (known == registry.actors.end() || !runtime_scope(world)) return nullptr;
        const auto& binding = registry.ids.at(known->second);
        auto* marker = binding.marker.Get();
        if (binding.actor.Get() != actor || binding.level.Get() != static_cast<Unreal::AActor*>(actor)->GetLevel() ||
            object_field(marker, STR("Owner")) != actor ||
            crate_marker_number(marker, world, registry.seat == RuntimeSeat::host) != known->second)
            return nullptr;
        return runtime_profile(actor);
    }

    static Unreal::UObject* find_runtime_container(Unreal::UWorld* world, std::string_view name)
    {
        if (!runtime_scope(world)) return nullptr;
        const auto source = name.substr(0, name.find('|'));
        const auto tail = source.substr(source.rfind(':') + 1);
        if (tail.empty() || tail.size() > 5 || tail.front() == '0') return nullptr;
        unsigned number{};
        const auto result = std::from_chars(tail.data(), tail.data() + tail.size(), number);
        if (result.ec != std::errc{} || result.ptr != tail.data() + tail.size() || !number) return nullptr;
        const auto match = runtime_crates.ids.find(number);
        if (match == runtime_crates.ids.end() || match->second.name != name) return nullptr;
        auto* actor = match->second.actor.Get();
        return resident_crate_profile(actor, world) ? actor : nullptr;
    }

    static void reset_resident_runtime_crates()
    {
        if (!Unreal::IsInGameThreadRaw()) return;
        auto& registry = runtime_crates;
        auto* world = static_cast<Unreal::UWorld*>(registry.world.Get());
        for (auto& [_, binding] : registry.ids)
        {
            runtime_index.erase(binding.address);
            if (registry.seat == RuntimeSeat::host && runtime_scope(world)) destroy_runtime_marker(binding.marker.Get(), world);
        }
        if (registry.seat == RuntimeSeat::host && runtime_scope(world))
            for (const auto& marker : registry.retiring) destroy_runtime_marker(marker.Get(), world);
        registry = {};
    }

    void clear_resident_runtime_crates(RuntimeSeat seat)
    {
        if (runtime_crates.seat == seat) reset_resident_runtime_crates();
    }

    void append_resident_runtime_crates(std::string& frame, const session_observation::Snapshot& connection,
        RuntimeSeat seat, std::string_view visit)
    {
        auto& registry = runtime_crates;
        auto* world = connection.world;
        if (!Unreal::IsInGameThreadRaw() || visit.empty() || !live(world) || !live(connection.driver) ||
            connection.pawns.empty() || std::ranges::find(runtime_crate_hooks, Hook::ERROR_ID) != runtime_crate_hooks.end()) return;
        const bool host = seat == RuntimeSeat::host;
        if (registry.world.Get() != world || registry.driver.Get() != connection.driver ||
            registry.server.Get() != connection.server_connection || registry.seat != seat || registry.visit != visit)
        {
            reset_resident_runtime_crates();
            registry.world = world;
            registry.driver = connection.driver;
            registry.server = connection.server_connection;
            registry.seat = seat;
            registry.visit = visit;
            registry.area = connection.map;
            registry.base = find<Unreal::UClass>(parent_class);
            registry.marker_type = find<Unreal::UClass>(marker_class);
            registry.ready = true;
        }
        // Classes may load after the first native status on a title-started world.
        if (!registry.base.Get()) registry.base = find<Unreal::UClass>(parent_class);
        if (!registry.marker_type.Get()) registry.marker_type = find<Unreal::UClass>(marker_class);
        if (!runtime_scope(world) || !registry.base.Get() || !registry.marker_type.Get()) return;
        if (host && runtime_serial_world.Get() != world)
        {
            runtime_serial_world = world;
            runtime_serial = 0;
        }
        const auto now = RuntimeClock::now();
        const bool sampling = now >= registry.next_sample;
        if (sampling)
        {
            registry.next_sample = now + std::chrono::milliseconds(50);
            if (host && !connection.clients)
            {
                // The next guest can arrive after pending births in the empty lobby have expired.
                registry.censused = false;
            }
            else if (!registry.censused)
            {
                std::vector<Unreal::AActor*> actors;
                auto* type = static_cast<Unreal::UClass*>(host ? registry.base.Get() : registry.marker_type.Get());
                Unreal::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
                for (auto* actor : actors) enqueue_runtime_crate(actor);
                registry.censused = true;
            }
            for (std::size_t count = 0; count < 4 && !registry.retiring.empty(); ++count)
            {
                const auto marker = registry.retiring.front();
                registry.retiring.pop_front();
                destroy_runtime_marker(marker.Get(), world);
            }
            const auto to_check = std::min<std::size_t>(registry.pending.size(), 8);
            for (std::size_t count = 0; count < to_check; ++count)
            {
                auto entry = registry.pending.front();
                registry.pending.pop_front();
                auto* actor = Unreal::Cast<Unreal::AActor>(entry.object.Get());
                // A persistent marker may arrive while its owner's sublevel is hidden for an arbitrary time.
                if (!live(actor) || (host && now >= entry.expires)) continue;
                if ((!host || connection.clients) && now >= entry.earliest)
                {
                    if (bind_runtime_candidate(actor, world)) continue;
                    entry.earliest = now + std::chrono::milliseconds(125);
                }
                registry.pending.push_back(entry);
            }
        }
        for (auto next = registry.ids.begin(); next != registry.ids.end();)
        {
            const auto& [number, entry] = *next++;
            auto* crate = entry.actor.Get();
            auto* marker = entry.marker.Get();
            auto* level = entry.level.Get();
            if (!live(crate) || !live(level) || static_cast<Unreal::AActor*>(crate)->GetLevel() != level ||
                (!host && object_field(marker, STR("Owner")) != crate))
            {
                release_runtime_binding(number, entry.streamed);
                continue;
            }
            if (entry.streamed && (object_field(level, STR("OwningWorld")) != world ||
                !read_bool(level, STR("bIsVisible"), true)))
            {
                if (host && sampling && !native_zone::loaded_actor_level(static_cast<Unreal::AActor*>(crate), world))
                    release_runtime_binding(number);
                continue;
            }
            if (!entry.streamed && !runtime_crate_visible(crate, world, host)) continue;
            frame.append("native-loot-crate-state\t").append(entry.name)
                .append(read_bool(crate, STR("Looted"), true) ? "\texhausted" : "\tready").append("\t0\t-\t-\n");
        }
        std::size_t rebound{};
        for (auto& [name, entry] : registry.placements)
        {
            const auto visible = [&] {
                auto* crate = Unreal::Cast<Unreal::AActor>(entry.actor.Get());
                auto* level = entry.level.Get();
                return live(crate) && live(level) && crate->GetLevel() == level &&
                    read_bool(crate, STR("bActorIsBeingDestroyed"), false) &&
                    (!entry.streamed || (object_field(level, STR("OwningWorld")) == world &&
                        read_bool(level, STR("bIsVisible"), true)));
            };
            if (!visible())
            {
                // BeginPlay may run before the streamed level is visible. Retry only
                // identities that this seat already observed in the current visit.
                if (!entry.streamed || !sampling || rebound == 2 || now < entry.retry_at) continue;
                ++rebound;
                entry.retry_at = now + std::chrono::seconds(1);
                if (!find_resident_crate(world, name, true) || !visible()) continue;
            }
            auto* crate = Unreal::Cast<Unreal::AActor>(entry.actor.Get());
            bool exhausted = read_bool(crate, STR("Looted"), true);
            if (host && sampling && entry.pending && entry.pending->first_roll && entry.pending->previous.Get() != crate)
            {
                const auto& local = connection.pawns.front();
                if (entry.pending->save.Get() != local.save) entry.pending.reset();
                else if (!read_bool(crate, STR("Locked"), true) ||
                    native_loot_crate_input::apply_detached_crate_unlock(world, crate))
                {
                    const auto adoption = exhausted ? std::string_view{} :
                        adopt_resident_crate(world, crate, local.actor, entry.pending->lid);
                    if (adoption.empty() && (!exhausted || !entry.pending->lid ||
                        project_vehicle_lid(world, crate, local.actor, *entry.pending->lid, false) == VehicleProjection::applied))
                    {
                        exhausted = true;
                        resident_wallet::detail::Flags flags;
                        const auto flag = detached_crate_flag(name, Unreal::FNAME_Find);
                        if (!flag.IsNone() && flags.bind(local.save) && flags.write(flag, {}))
                        {
                            queue_resident_junk(world, connection.driver, local.save, crate, visit, entry.pending->junk);
                            entry.pending.reset();
                        }
                    }
                    else if (adoption.starts_with("mutation_unverified_")) entry.pending->previous = crate;
                }
            }
            if (host && sampling && exhausted && entry.pending && !entry.pending->first_roll && entry.pending->previous.Get() != crate)
            {
                auto* save = entry.pending->save.Get();
                if (save != connection.pawns.front().save ||
                    streamed_crate_roll_status(world, save, name) != CrateReplenishment::retained)
                    entry.pending.reset();
                else if (!entry.pending->lid || project_vehicle_lid(world, crate, connection.pawns.front().actor,
                    *entry.pending->lid, false) == VehicleProjection::applied)
                {
                    queue_resident_junk(world, connection.driver, save, crate, visit, entry.pending->junk);
                    entry.pending.reset();
                }
            }
            frame.append("native-loot-crate-state\t").append(name)
                .append(exhausted ? "\texhausted\t0\t" : "\tready\t0\t");
            if (entry.vehicle)
            {
                const bool locked = read_bool(crate, STR("Locked"), true);
                frame.append(locked ? "1\t" : "0\t");
                if (const auto roll = exhausted && !locked ? observed_vehicle_lid(crate, *entry.vehicle) : std::nullopt)
                    frame.append(std::format("{:.6f}", *roll));
                else frame.push_back('-');
            }
            else frame.append("-\t-");
            if (!host && !exhausted && entry.timed) frame.append("\t").append(crate_occurrence(entry.actor));
            frame.push_back('\n');
        }
        for (const auto& name : registry.ended)
            frame.append("native-runtime-crate-ended\t").append(registry.area).append("\t").append(name).push_back('\n');
    }
